// The documented promises of the transport, the coordinator and the worker pool.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <span>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "hgm/byteio.hpp"
#include "hgm/coordinator.hpp"
#include "hgm/frame.hpp"
#include "hgm/governor.hpp"
#include "hgm/limits.hpp"
#include "hgm/synthetic.hpp"
#include "hgm/transport.hpp"
#include "hgm/worker.hpp"
#include "process.hpp"
#include "tempdir.hpp"
#include "testing.hpp"

using namespace hgm;

namespace {

void pause_ms(int milliseconds) { std::this_thread::sleep_for(std::chrono::milliseconds(milliseconds)); }

// Polls for a state another thread brings about. The bound only turns a state
// that never comes into a failed check.
bool eventually(const std::function<bool()>& reached) {
  const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(15);
  while (!reached()) {
    if (std::chrono::steady_clock::now() > end) return false;
    pause_ms(2);
  }
  return true;
}

std::span<const std::byte> view(const std::vector<std::byte>& bytes) {
  return std::span<const std::byte>(bytes.data(), bytes.size());
}

// Two ends of one loopback connection.
struct Pair {
  Socket sender;
  Socket receiver;

  Pair() {
    Listener listener;
    HGM_CHECK(listener.bind_and_listen(Endpoint{"127.0.0.1", 0}).ok());
    Result<Socket> connected = connect_to(Endpoint{"127.0.0.1", listener.port()});
    HGM_CHECK(connected.ok());
    Result<Socket> accepted = listener.accept_one(10000);
    HGM_CHECK(accepted.ok());
    sender = std::move(connected).value();
    receiver = std::move(accepted).value();
  }
};

std::vector<std::byte> heartbeat_bytes(std::size_t payload) {
  Provenance provenance;
  provenance.publisher = PublisherId::from(5);
  provenance.sequence = 9;
  std::vector<std::byte> wire;
  HGM_CHECK(encode_frame(make_frame(MessageType::Heartbeat, provenance,
                                    std::vector<std::byte>(payload, std::byte{0x5A})),
                         wire)
                .ok());
  return wire;
}

struct Service {
  Governor governor;
  std::unique_ptr<Coordinator> coordinator;

  explicit Service(CoordinatorConfig config = CoordinatorConfig{},
                   GovernorConfig governor_config = GovernorConfig{})
      : governor(std::move(governor_config)) {
    HGM_CHECK(governor.recover(SystemClock{}.now_ms()).ok());
    config.endpoint = Endpoint{"127.0.0.1", 0};
    coordinator = std::make_unique<Coordinator>(std::move(config), governor);
    HGM_CHECK(coordinator->start().ok());
  }
};

struct Client {
  Socket socket;
  Provenance self;

  Client(const Coordinator& coordinator, std::uint64_t publisher, std::uint64_t incarnation,
         std::uint64_t boot) {
    Result<Socket> connected = connect_to(Endpoint{"127.0.0.1", coordinator.port()});
    HGM_CHECK(connected.ok());
    socket = std::move(connected).value();
    HGM_CHECK(socket.set_receive_timeout(10000).ok());
    self.publisher = PublisherId::from(publisher);
    self.incarnation = Incarnation::from(incarnation);
    self.boot = BootId::from(boot);
  }

  Frame hello() const {
    HelloPayload payload;
    payload.publisher = self.publisher;
    payload.incarnation = self.incarnation;
    payload.boot = self.boot;
    payload.name = "publisher";
    std::vector<std::byte> bytes;
    HGM_CHECK(encode_hello(payload, bytes).ok());
    return make_frame(MessageType::Hello, self, std::move(bytes));
  }

  void join() {
    HGM_CHECK(send_frame(socket, hello()).ok());
    const Result<Frame> reply = receive_frame(socket);
    HGM_CHECK(reply.ok());
    HGM_CHECK_EQ(reply.value().header.type, MessageType::Welcome);
    self.epoch = reply.value().header.epoch;
  }

  Frame heartbeat(std::uint64_t sequence) const {
    Provenance stamp = self;
    stamp.sequence = sequence;
    return make_frame(MessageType::Heartbeat, stamp, {});
  }

  // Reads the next frame, which has to be a refusal.
  RejectedPayload refusal() {
    const Result<Frame> reply = receive_frame(socket);
    HGM_CHECK_EQ(reply.status().text(), std::string("ok"));
    HGM_CHECK_EQ(reply.value().header.type, MessageType::Rejected);
    RejectedPayload rejected;
    HGM_CHECK(decode_rejected(view(reply.value().payload), rejected).ok());
    return rejected;
  }
};

}  // namespace

// --- transport --------------------------------------------------------------

HGM_TEST(contract_network, a_frame_interrupted_by_the_receive_timeout_is_continued) {
  // Once inside the header, once inside the payload.
  for (const std::size_t cut : {std::size_t{40}, kFrameHeaderBytes + 10}) {
    Pair pair;
    HGM_CHECK(pair.receiver.set_receive_timeout(100).ok());
    const std::vector<std::byte> wire = heartbeat_bytes(64);
    HGM_CHECK(send_bytes(pair.sender, view(wire).first(cut)).ok());
    HGM_CHECK_EQ(receive_frame(pair.receiver).status().code(), ErrorCode::Timeout);
    HGM_CHECK(send_bytes(pair.sender, view(wire).subspan(cut)).ok());
    HGM_CHECK(pair.receiver.set_receive_timeout(10000).ok());
    const Result<Frame> received = receive_frame(pair.receiver);
    HGM_CHECK_EQ(received.status().text(), std::string("ok"));
    HGM_CHECK_EQ(received.value().payload.size(), std::size_t{64});
    // The next frame starts where this one ended.
    HGM_CHECK(send_bytes(pair.sender, view(wire)).ok());
    HGM_CHECK(receive_frame(pair.receiver).ok());
  }
}

HGM_TEST(contract_network, the_receive_timeout_bounds_the_whole_header) {
  Pair pair;
  HGM_CHECK(pair.receiver.set_receive_timeout(200).ok());
  const std::vector<std::byte> wire = heartbeat_bytes(0);
  std::thread sender([&pair, &wire]() {
    for (const std::byte& value : wire) {
      if (!send_bytes(pair.sender, std::span<const std::byte>(&value, 1)).ok()) return;
      pause_ms(20);
    }
  });
  Result<Frame> received = receive_frame(pair.receiver);
  const ErrorCode first = received.status().code();
  for (int i = 0; i < 1000 && received.status().code() == ErrorCode::Timeout; ++i) {
    received = receive_frame(pair.receiver);
  }
  sender.join();
  HGM_CHECK_EQ(first, ErrorCode::Timeout);
  HGM_CHECK(received.ok());
}

HGM_TEST(contract_network, a_connection_that_ends_inside_a_frame_is_not_a_clean_close) {
  {
    Pair pair;
    HGM_CHECK(send_bytes(pair.sender, view(heartbeat_bytes(0)).first(30)).ok());
    pair.sender.close();
    HGM_CHECK_EQ(receive_frame(pair.receiver).status().code(), ErrorCode::TruncatedFrame);
  }
  Service service;
  Client client(*service.coordinator, 1, 1, 1);
  client.join();
  std::vector<std::byte> wire;
  HGM_CHECK(encode_frame(client.heartbeat(1), wire).ok());
  HGM_CHECK(send_bytes(client.socket, view(wire).first(30)).ok());
  client.socket.close();
  HGM_CHECK(eventually([&]() { return service.coordinator->connection_count() == 0; }));
  HGM_CHECK_EQ(service.coordinator->frames_refused(), 1ull);
}

HGM_TEST(contract_network, connecting_ends_with_its_window) {
  Listener listener;
  HGM_CHECK(listener.bind_and_listen(Endpoint{"127.0.0.1", 0}, 1).ok());
  // Nobody accepts: once the backlog is full the next attempt gets no answer.
  std::vector<Socket> waiting;
  std::string detail;
  for (int i = 0; i < 64 && detail.empty(); ++i) {
    Result<Socket> socket = connect_to(Endpoint{"127.0.0.1", listener.port()}, 300);
    if (socket.ok()) {
      waiting.push_back(std::move(socket).value());
    } else {
      HGM_CHECK_EQ(socket.status().code(), ErrorCode::NotConnected);
      detail = socket.status().detail();
    }
  }
  HGM_CHECK(detail.find("within 300 ms") != std::string::npos);
}

#if defined(HGM_COORDINATOR_EXE)
HGM_TEST(contract_network, a_child_process_does_not_hold_the_sockets_open) {
  hgmt::TempDir dir("network-child");
  Pair pair;
  HGM_CHECK(pair.receiver.set_receive_timeout(3000).ok());
  hgmt::ChildProcess child;
  HGM_CHECK(child.spawn(HGM_COORDINATOR_EXE, {"--port", "0"}, dir.file("child.log")));
  HGM_CHECK(hgmt::wait_for_line(dir.file("child.log"), "READY port="));
  pair.sender.close();
  const Result<Frame> received = receive_frame(pair.receiver);
  child.kill();
  HGM_CHECK_EQ(received.status().code(), ErrorCode::ConnectionClosed);
}
#endif

// --- payloads ---------------------------------------------------------------

HGM_TEST(contract_network, a_text_above_the_bound_is_not_sent) {
  std::vector<std::byte> bytes;
  HelloPayload hello;
  hello.name = std::string(Limits::kMaxTextBytes + 1, 'n');
  HGM_CHECK_EQ(encode_hello(hello, bytes).code(), ErrorCode::BoundExceeded);
  WelcomePayload welcome;
  welcome.name = hello.name;
  HGM_CHECK_EQ(encode_welcome(welcome, bytes).code(), ErrorCode::BoundExceeded);
  // A refusal still has to arrive; its reason is cut.
  RejectedPayload rejected;
  rejected.code = ErrorCode::StaleEpoch;
  rejected.reason = hello.name;
  HGM_CHECK(encode_rejected(rejected, bytes).ok());
  RejectedPayload decoded;
  HGM_CHECK(decode_rejected(view(bytes), decoded).ok());
  HGM_CHECK_EQ(decoded.code, ErrorCode::StaleEpoch);
  HGM_CHECK(decoded.reason == std::string(Limits::kMaxTextBytes, 'n'));
}

HGM_TEST(contract_network, undefined_values_in_a_payload_are_refused) {
  SyntheticFabric fabric;
  fabric.rebuild(1000, 5);
  std::vector<std::byte> bytes;

  // Without links the last entry ends with its kind, an empty name and the
  // link count.
  TopologySnapshot topology;
  topology.add_region(RegionId::from(1), "r", RegionId{});
  topology.add_resource(ResourceId::from(2), RegionId::from(1), ResourceKind::Switch, "");
  HGM_CHECK(topology.build().ok());
  HGM_CHECK(encode_topology_payload(topology, bytes).ok());
  TopologySnapshot topology_out;
  HGM_CHECK(decode_topology_payload(view(bytes), topology_out).ok());
  bytes[bytes.size() - 9] = std::byte{99};
  HGM_CHECK_EQ(decode_topology_payload(view(bytes), topology_out).code(), ErrorCode::MalformedFrame);

  // A signal record and a traffic record end with the quality and a time.
  HGM_CHECK(encode_signals_payload(fabric.signals(), bytes).ok());
  bytes[bytes.size() - 9] = std::byte{9};
  SignalSnapshot signals_out;
  HGM_CHECK_EQ(decode_signals_payload(view(bytes), signals_out).code(), ErrorCode::MalformedFrame);
  HGM_CHECK(encode_traffic_payload(fabric.traffic(), bytes).ok());
  bytes[bytes.size() - 9] = std::byte{9};
  TrafficSnapshot traffic_out;
  HGM_CHECK_EQ(decode_traffic_payload(view(bytes), traffic_out).code(), ErrorCode::MalformedFrame);

  // The usable flag is the last byte of a capacity payload.
  HGM_CHECK(encode_capacity_payload(fabric.capacity(), bytes).ok());
  bytes.back() = std::byte{2};
  CapacitySnapshot capacity_out;
  HGM_CHECK_EQ(decode_capacity_payload(view(bytes), capacity_out).code(), ErrorCode::MalformedFrame);

  // The seven policy flags precede the four severity bands.
  HGM_CHECK(encode_policy_payload(fabric.policy(1000), bytes).ok());
  bytes[bytes.size() - 17] = std::byte{2};
  PolicySnapshot policy_out;
  HGM_CHECK_EQ(decode_policy_payload(view(bytes), policy_out).code(), ErrorCode::MalformedFrame);

  // A refusal that says "ok", or something nobody knows, is no refusal.
  for (const std::uint32_t code : {0u, 12345u}) {
    bytes.clear();
    ByteWriter writer(bytes);
    writer.u32(code);
    writer.text_field("reason");
    RejectedPayload rejected;
    HGM_CHECK_EQ(decode_rejected(view(bytes), rejected).code(), ErrorCode::MalformedFrame);
  }
}

// --- sessions ---------------------------------------------------------------

HGM_TEST(contract_network, a_publisher_that_pauses_inside_a_frame_keeps_its_session) {
  CoordinatorConfig config;
  config.io_timeout_ms = 20;
  Service service(config);
  Client client(*service.coordinator, 1, 1, 1);
  client.join();
  std::vector<std::byte> wire;
  HGM_CHECK(encode_frame(client.heartbeat(1), wire).ok());
  HGM_CHECK(send_bytes(client.socket, view(wire).first(40)).ok());
  pause_ms(600);
  HGM_CHECK(send_bytes(client.socket, view(wire).subspan(40)).ok());
  // Without the kept bytes the rest is no frame: refused, or waited for in vain.
  HGM_CHECK(eventually([&]() {
    return service.coordinator->frames_admitted() + service.coordinator->frames_refused() != 0;
  }));
  HGM_CHECK_EQ(service.coordinator->frames_admitted(), 1ull);
}

HGM_TEST(contract_network, the_end_of_an_old_connection_leaves_a_newer_incarnation_alone) {
  Service service;
  Client old_client(*service.coordinator, 1, 1, 1);
  old_client.join();
  Client new_client(*service.coordinator, 1, 2, 2);
  new_client.join();
  old_client.socket.close();
  HGM_CHECK(eventually([&]() { return service.coordinator->connection_count() == 1; }));
  HGM_CHECK(send_frame(new_client.socket, new_client.heartbeat(1)).ok());
  HGM_CHECK(eventually([&]() { return service.coordinator->frames_admitted() == 1; }));
  HGM_CHECK_EQ(service.coordinator->publishers_lost(), 0ull);
}

HGM_TEST(contract_network, the_end_of_an_old_connection_leaves_a_reconnected_publisher_alone) {
  Service service;
  Client old_client(*service.coordinator, 1, 1, 1);
  old_client.join();
  Client new_client(*service.coordinator, 1, 1, 1);
  new_client.join();
  old_client.socket.close();
  HGM_CHECK(eventually([&]() { return service.coordinator->connection_count() == 1; }));
  HGM_CHECK(send_frame(new_client.socket, new_client.heartbeat(1)).ok());
  HGM_CHECK(eventually([&]() { return service.coordinator->frames_admitted() == 1; }));
  // Its own end is a loss.
  new_client.socket.close();
  HGM_CHECK(eventually([&]() { return service.coordinator->publishers_lost() == 1; }));
}

HGM_TEST(contract_network, a_fenced_incarnation_loses_its_session_while_it_is_silent) {
  Service service;
  Client old_client(*service.coordinator, 1, 1, 1);
  old_client.join();
  Client new_client(*service.coordinator, 1, 2, 2);
  new_client.join();
  HGM_CHECK_EQ(old_client.refusal().code, ErrorCode::StaleIncarnation);
  HGM_CHECK_EQ(receive_frame(old_client.socket).status().code(), ErrorCode::ConnectionClosed);
}

HGM_TEST(contract_network, a_new_epoch_ends_the_sessions_of_silent_publishers) {
  Service service;
  Client client(*service.coordinator, 1, 1, 1);
  client.join();
  HGM_CHECK(service.governor.install_epoch(service.governor.epoch().next(), service.governor.boot(),
                                           SystemClock{}.now_ms())
                .ok());
  HGM_CHECK_EQ(client.refusal().code, ErrorCode::StaleEpoch);
  HGM_CHECK_EQ(receive_frame(client.socket).status().code(), ErrorCode::ConnectionClosed);
}

HGM_TEST(contract_network, a_session_cannot_publish_as_another_publisher) {
  Service service;
  Client owner(*service.coordinator, 1, 1, 1);
  owner.join();
  Client other(*service.coordinator, 2, 1, 2);
  other.join();
  HGM_CHECK(send_frame(other.socket, owner.heartbeat(7)).ok());
  HGM_CHECK(eventually([&]() {
    return service.coordinator->frames_admitted() + service.coordinator->frames_refused() != 0;
  }));
  HGM_CHECK_EQ(service.coordinator->frames_admitted(), 0ull);
  HGM_CHECK_EQ(other.refusal().code, ErrorCode::UnknownPublisher);
  // The sequence of the owner has not moved.
  HGM_CHECK(send_frame(owner.socket, owner.heartbeat(1)).ok());
  HGM_CHECK(eventually([&]() { return service.coordinator->frames_admitted() == 1; }));
}

HGM_TEST(contract_network, a_refusal_reaches_a_publisher_that_has_already_sent_more) {
  Service service;
  Client current(*service.coordinator, 1, 5, 5);
  current.join();
  Client stale(*service.coordinator, 1, 1, 1);
  std::vector<std::byte> wire;
  HGM_CHECK(encode_frame(stale.hello(), wire).ok());
  const std::vector<std::byte> more = heartbeat_bytes(60000);
  wire.insert(wire.end(), more.begin(), more.end());
  HGM_CHECK(send_bytes(stale.socket, view(wire)).ok());
  // The refused connection no longer takes a place, and its answer is not lost.
  HGM_CHECK(eventually([&]() {
    return service.coordinator->frames_refused() == 1 && service.coordinator->connection_count() == 1;
  }));
  pause_ms(300);
  HGM_CHECK_EQ(stale.refusal().code, ErrorCode::StaleIncarnation);
  HGM_CHECK_EQ(receive_frame(stale.socket).status().code(), ErrorCode::ConnectionClosed);
}

HGM_TEST(contract_network, a_client_above_the_connection_limit_hears_why) {
  CoordinatorConfig config;
  config.max_connections = 1;
  Service service(config);
  Client first(*service.coordinator, 1, 1, 1);
  first.join();
  Client second(*service.coordinator, 2, 1, 1);
  HGM_CHECK(eventually([&]() { return service.coordinator->connections_refused() == 1; }));
  // The greeting arrives after the refusal has been written.
  pause_ms(300);
  HGM_CHECK(send_frame(second.socket, second.hello()).ok());
  pause_ms(300);
  HGM_CHECK_EQ(second.refusal().code, ErrorCode::QueueFull);
}

HGM_TEST(contract_network, malformed_input_is_answered_with_its_reason) {
  Service service;
  Client client(*service.coordinator, 1, 1, 1);
  const std::vector<std::byte> junk(kFrameHeaderBytes, std::byte{0x7F});
  HGM_CHECK(send_bytes(client.socket, view(junk)).ok());
  HGM_CHECK_EQ(client.refusal().code, ErrorCode::MalformedFrame);
  HGM_CHECK_EQ(service.coordinator->frames_refused(), 1ull);
}

HGM_TEST(contract_network, a_refused_greeting_is_counted) {
  Service service;
  Client early(*service.coordinator, 1, 1, 1);
  HGM_CHECK(send_frame(early.socket, early.heartbeat(1)).ok());
  HGM_CHECK_EQ(early.refusal().code, ErrorCode::MalformedFrame);
  HGM_CHECK_EQ(service.coordinator->frames_refused(), 1ull);

  Client broken(*service.coordinator, 1, 1, 1);
  HGM_CHECK(send_frame(broken.socket, make_frame(MessageType::Hello, broken.self, {})).ok());
  HGM_CHECK_EQ(broken.refusal().code, ErrorCode::TruncatedFrame);
  HGM_CHECK_EQ(service.coordinator->frames_refused(), 2ull);
}

HGM_TEST(contract_network, the_epoch_is_saved_with_the_time_of_the_start) {
  hgmt::TempDir dir("network-epoch");
  StoreConfig store;
  store.directory = dir.path;
  GovernorConfig config;
  config.store = store;
  const Millis before = SystemClock{}.now_ms();
  Service service(CoordinatorConfig{}, config);
  HGM_CHECK(service.governor.durable_state().written_at >= before);
}

// --- stopping ---------------------------------------------------------------

HGM_TEST(contract_network, several_callers_may_stop_the_coordinator) {
  for (int round = 0; round < 12; ++round) {
    Service service;
    Client client(*service.coordinator, 1, 1, 1);
    client.join();
    std::atomic<bool> go{false};
    std::atomic<int> stopped{0};
    std::vector<std::thread> callers;
    for (int i = 0; i < 6; ++i) {
      callers.emplace_back([&]() {
        while (!go.load()) std::this_thread::yield();
        // Whoever returns finds the coordinator stopped.
        if (service.coordinator->stop().ok() && service.coordinator->connection_count() == 0) ++stopped;
      });
    }
    go.store(true);
    for (std::thread& caller : callers) caller.join();
    HGM_CHECK_EQ(stopped.load(), 6);
    // And it can be started again.
    HGM_CHECK(service.coordinator->start().ok());
    HGM_CHECK(service.coordinator->port() != 0);
  }
}

HGM_TEST(contract_network, a_silent_peer_does_not_hold_up_the_stop) {
  CoordinatorConfig config;
  config.io_timeout_ms = 0;  // no receive timeout
  Service service(config);
  Client client(*service.coordinator, 1, 1, 1);
  client.join();
  pause_ms(300);
  HGM_CHECK(service.coordinator->stop().ok());
  HGM_CHECK_EQ(service.coordinator->connection_count(), std::size_t{0});
}

// --- worker pool ------------------------------------------------------------

HGM_TEST(contract_network, several_callers_may_stop_the_worker_pool) {
  for (int round = 0; round < 50; ++round) {
    WorkerPool pool(4, 64);
    HGM_CHECK(pool.start().ok());
    for (int i = 0; i < 16; ++i) HGM_CHECK(pool.submit([]() { std::this_thread::yield(); }).ok());
    std::atomic<bool> go{false};
    std::atomic<int> stopped{0};
    std::vector<std::thread> callers;
    for (int i = 0; i < 6; ++i) {
      callers.emplace_back([&, i]() {
        while (!go.load()) std::this_thread::yield();
        if (i % 2 == 0) {
          pool.drain_and_stop();
        } else {
          pool.cancel_and_stop();
        }
        if (!pool.started() && pool.live_threads() == 0) ++stopped;
      });
    }
    go.store(true);
    for (std::thread& caller : callers) caller.join();
    HGM_CHECK_EQ(stopped.load(), 6);
    HGM_CHECK_EQ(pool.completed() + pool.dropped(), 16ull);
  }
}

HGM_TEST(contract_network, a_task_may_stop_its_own_pool) {
  WorkerPool pool(2, 16);
  HGM_CHECK(pool.start().ok());
  std::atomic<bool> returned{false};
  HGM_CHECK(pool.submit([&]() {
    pool.cancel_and_stop();
    returned.store(true);
  }).ok());
  HGM_CHECK(eventually([&]() { return pool.completed() == 1; }));
  HGM_CHECK(returned.load());
  HGM_CHECK_EQ(pool.failed(), 0ull);
  HGM_CHECK_EQ(pool.submit([]() {}).code(), ErrorCode::ShuttingDown);
  pool.drain_and_stop();
  HGM_CHECK(!pool.started());
}

HGM_TEST(contract_network, dropping_the_queue_wakes_whoever_waits_for_idle) {
  constexpr int kRounds = 20000;
  WorkerPool pool(1, 4);
  HGM_CHECK(pool.start().ok());
  std::atomic<int> round{0};
  std::atomic<int> returned{0};
  std::thread waiter([&]() {
    for (int i = 1; i <= kRounds; ++i) {
      while (round.load() < i) std::this_thread::yield();
      pool.wait_until_idle();
      returned.store(i);
    }
  });
  bool woken = true;
  for (int i = 1; i <= kRounds && woken; ++i) {
    static_cast<void>(pool.submit([]() {}));
    round.store(i);
    std::atomic<int> spin{0};
    while (spin.load() < (i % 64) * 8) spin.fetch_add(1);
    static_cast<void>(pool.drop_pending());
    const auto end = std::chrono::steady_clock::now() + std::chrono::seconds(15);
    while (returned.load() < i && woken) {
      std::this_thread::yield();
      if (std::chrono::steady_clock::now() > end) woken = false;
    }
  }
  round.store(kRounds);
  pool.cancel_and_stop();
  waiter.join();
  HGM_CHECK(woken);
}

HGM_TEST(contract_network, an_idle_pool_has_released_its_tasks) {
  std::atomic<bool> released{false};
  struct Held {
    std::atomic<bool>* flag = nullptr;
    ~Held() {
      pause_ms(200);
      flag->store(true);
    }
  };
  WorkerPool pool(1, 4);
  HGM_CHECK(pool.start().ok());
  auto held = std::make_shared<Held>();
  held->flag = &released;
  HGM_CHECK(pool.submit([keep = std::move(held)]() { static_cast<void>(keep); }).ok());
  pool.wait_until_idle();
  const bool at_idle = released.load();
  pool.drain_and_stop();
  HGM_CHECK(at_idle);
}

HGM_TEST(contract_network, a_dropped_task_is_released_without_a_lock) {
  struct Held {
    WorkerPool* owner = nullptr;
    std::atomic<int>* seen = nullptr;
    ~Held() { seen->store(static_cast<int>(owner->pending()) + 1); }
  };
  std::atomic<int> observed{0};
  std::atomic<bool> release{false};
  WorkerPool pool(1, 4);
  HGM_CHECK(pool.start().ok());
  HGM_CHECK(pool.submit([&release]() {
    while (!release.load()) pause_ms(1);
  }).ok());
  HGM_CHECK(eventually([&]() { return pool.active() == 1; }));
  auto held = std::make_shared<Held>();
  held->owner = &pool;
  held->seen = &observed;
  HGM_CHECK(pool.submit([keep = std::move(held)]() { static_cast<void>(keep); }).ok());
  HGM_CHECK_EQ(pool.drop_pending(), std::size_t{1});
  release.store(true);
  pool.drain_and_stop();
  HGM_CHECK_EQ(observed.load(), 1);
}
