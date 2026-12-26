// Publisher process: generates SYNTHETIC fabric evidence and sends it to a
// coordinator over a real socket using the framed protocol.
// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdlib>
#include <iostream>
#include <span>
#include <string>
#include <thread>
#include <vector>

#include "hgm/frame.hpp"
#include "hgm/limits.hpp"
#include "hgm/synthetic.hpp"
#include "hgm/transport.hpp"
#include "hgm/version.hpp"
#include "options.hpp"

namespace {

using namespace hgm;
using hgm_tools::OptionKind;

// Capacity and paths are only believed for 30 seconds and topology and policy
// for 60, so a longer run has to renew them.
constexpr Millis kRenewAfterMs = 20000;

void print_usage() {
  std::cerr << "usage:\n"
            << "  hgm_publisher --port N [--host ADDRESS] [--name NAME] [--incarnation N] [--boot N]\n"
               "                [--rounds N] [--interval-ms N] [--mode localized|global]\n"
               "                [--evidence fresh|stale] [--force-epoch N] [--start-generation N]\n"
               "                [--regions N] [--resources N] [--hotspots N] [--fan-in N]\n";
}

std::string arg_value(const std::vector<std::string>& args, const std::string& flag,
                      const std::string& fallback) {
  for (std::size_t i = 0; i + 1 < args.size(); ++i) {
    if (args[i] == flag) return args[i + 1];
  }
  return fallback;
}

std::uint64_t parse_u64(const std::string& text, std::uint64_t fallback) {
  try {
    return static_cast<std::uint64_t>(std::stoull(text));
  } catch (...) {
    return fallback;
  }
}

}  // namespace

int main(int argc, char** argv) {
  std::vector<std::string> args;
  for (int i = 1; i < argc; ++i) args.emplace_back(argv[i]);

  std::string wrong = hgm_tools::check_options(
      args, 0,
      {{"--host", OptionKind::Text},
       {"--port", OptionKind::Number, 1, UINT16_MAX},
       {"--name", OptionKind::Text},
       {"--incarnation", OptionKind::Number, 1},
       {"--boot", OptionKind::Number, 1},
       {"--rounds", OptionKind::Number},
       {"--interval-ms", OptionKind::Number, 0, UINT32_MAX},
       {"--mode", OptionKind::Choice, 0, 0, "localized", "global"},
       {"--evidence", OptionKind::Choice, 0, 0, "fresh", "stale"},
       {"--force-epoch", OptionKind::Number, 1},
       {"--start-generation", OptionKind::Number, 1},
       {"--regions", OptionKind::Number, 1, Limits::kMaxRegions},
       {"--resources", OptionKind::Number, 1, Limits::kMaxResources},
       {"--hotspots", OptionKind::Number, 0, Limits::kMaxResources},
       {"--fan-in", OptionKind::Number, 1, Limits::kMaxPaths}});
  if (wrong.empty() && std::find(args.begin(), args.end(), "--port") == args.end()) {
    wrong = "option missing: --port";
  }
  if (!wrong.empty()) {
    std::cerr << wrong << "\n";
    print_usage();
    return 2;
  }

  const std::string host = arg_value(args, "--host", "127.0.0.1");
  const std::uint16_t port = static_cast<std::uint16_t>(parse_u64(arg_value(args, "--port", "0"), 0));
  const std::string name = arg_value(args, "--name", "hgm-publisher");
  const std::uint64_t incarnation = parse_u64(arg_value(args, "--incarnation", "1"), 1);
  const std::uint64_t boot = parse_u64(arg_value(args, "--boot", "1"), 1);
  const std::uint64_t rounds = parse_u64(arg_value(args, "--rounds", "4"), 4);
  const std::uint64_t interval_ms = parse_u64(arg_value(args, "--interval-ms", "0"), 0);
  const std::uint64_t forced_epoch = parse_u64(arg_value(args, "--force-epoch", "0"), 0);
  // Without --start-generation the generations follow the clock: a coordinator
  // refuses a topology that is not newer than the one an earlier publisher left.
  const std::uint64_t start_generation = parse_u64(
      arg_value(args, "--start-generation", ""),
      static_cast<std::uint64_t>(std::max<Millis>(SystemClock{}.now_ms(), 1)));
  if (rounds > UINT64_MAX - start_generation) {
    std::cerr << "--rounds does not fit: the generations would wrap\n";
    return 2;
  }

  SyntheticConfig synthetic;
  synthetic.region_count = static_cast<std::uint32_t>(parse_u64(arg_value(args, "--regions", "4"), 4));
  synthetic.resources_per_region =
      static_cast<std::uint32_t>(parse_u64(arg_value(args, "--resources", "6"), 6));
  synthetic.hotspot_count = static_cast<std::uint32_t>(parse_u64(arg_value(args, "--hotspots", "1"), 1));
  synthetic.path_fan_in = static_cast<std::uint32_t>(parse_u64(arg_value(args, "--fan-in", "3"), 3));
  synthetic.global_congestion = arg_value(args, "--mode", "localized") == "global";
  synthetic.stale_evidence = arg_value(args, "--evidence", "fresh") == "stale";

  SyntheticFabric fabric(synthetic);
  if (!fabric.build_ok()) {
    std::cerr << "population cannot be built: " << fabric.build_status().text() << "\n";
    return 2;
  }
  if (!synthetic.global_congestion && fabric.saturated_resources().size() < synthetic.hotspot_count) {
    std::cerr << "population cannot be built: only " << fabric.saturated_resources().size()
              << " hotspots fit\n";
    return 2;
  }

  Result<Socket> connected = connect_to(Endpoint{host, port}, 5000);
  if (!connected.ok()) {
    std::cerr << "connect failed: " << connected.status().text() << "\n";
    return 1;
  }
  Socket socket = std::move(connected).value();
  const auto now = []() { return SystemClock{}.now_ms(); };

  Provenance provenance;
  provenance.publisher = PublisherId::from_name(name);
  provenance.incarnation = Incarnation::from(incarnation);
  provenance.boot = BootId::from(boot);
  provenance.emitted_at = now();

  // --- handshake ------------------------------------------------------------
  HelloPayload hello;
  hello.publisher = provenance.publisher;
  hello.incarnation = provenance.incarnation;
  hello.boot = provenance.boot;
  hello.protocol_version = kFrameProtocolVersion;
  hello.name = name;
  std::vector<std::byte> payload;
  if (!encode_hello(hello, payload).ok()) {
    std::cerr << "encode hello failed\n";
    return 1;
  }
  Status status = send_frame(socket, make_frame(MessageType::Hello, provenance, std::move(payload)));
  if (!status.ok()) {
    std::cerr << "hello send failed: " << status.text() << "\n";
    return 1;
  }
  static_cast<void>(socket.set_receive_timeout(5000));
  Result<Frame> reply = receive_frame(socket);
  if (!reply.ok() || reply.value().header.type != MessageType::Welcome) {
    std::cerr << "handshake rejected: "
              << (reply.ok() ? std::string("unexpected reply") : reply.status().text()) << "\n";
    if (reply.ok() && reply.value().header.type == MessageType::Rejected) {
      RejectedPayload rejected;
      if (decode_rejected(std::span<const std::byte>(reply.value().payload.data(),
                                                      reply.value().payload.size()),
                          rejected)
              .ok()) {
        std::cerr << "reason: " << rejected.reason << "\n";
      }
    }
    return 1;
  }
  WelcomePayload welcome;
  status = decode_welcome(std::span<const std::byte>(reply.value().payload.data(),
                                                    reply.value().payload.size()),
                          welcome);
  if (!status.ok()) {
    std::cerr << "welcome decode failed: " << status.text() << "\n";
    return 1;
  }

  provenance.epoch = forced_epoch != 0 ? CoordinatorEpoch::from(forced_epoch) : welcome.epoch;

  std::cout << "WELCOME epoch=" << provenance.epoch.hex() << " coordinator=" << welcome.name
            << std::endl;

  // --- publish --------------------------------------------------------------
  // The coordinator answers only what it refuses. The answers are read while
  // publishing, so that a refusal is heard before the connection ends and
  // unread answers never block the coordinator.
  static_cast<void>(socket.set_receive_timeout(1000));
  std::atomic<bool> finished{false};
  std::atomic<bool> ended{false};
  std::uint64_t refused = 0;  // this and "end" are read after the join
  Status end = Status::success();
  std::thread answers([&]() {
    std::string last;
    unsigned quiet = 0;
    for (;;) {
      Result<Frame> answer = receive_frame(socket);
      if (!answer.ok()) {
        if (answer.status().code() == ErrorCode::Timeout && (!finished.load() || ++quiet < 60)) continue;
        end = answer.status();
        break;
      }
      if (answer.value().header.type != MessageType::Rejected) continue;
      ++refused;
      RejectedPayload rejected;
      const std::vector<std::byte>& bytes = answer.value().payload;
      const Status decoded =
          decode_rejected(std::span<const std::byte>(bytes.data(), bytes.size()), rejected);
      const std::string reason = decoded.ok() ? rejected.reason : decoded.text();
      if (reason != last) std::cerr << "frame refused: " << reason << "\n";
      last = reason;
    }
    ended.store(true);
  });

  std::uint64_t sequence = 1;
  std::uint64_t published = 0;
  const auto publish = [&](MessageType type, const Status& encoded, std::vector<std::byte> body,
                           std::uint64_t generation, Millis at) -> bool {
    if (!encoded.ok()) {
      std::cerr << "encode failed: " << encoded.text() << "\n";
      return false;
    }
    if (ended.load()) return false;
    Provenance stamp = provenance;
    stamp.sequence = sequence++;
    stamp.generation = StreamGeneration{stream_of(type), generation};
    stamp.emitted_at = at;
    Status send_status = send_frame(socket, make_frame(type, stamp, std::move(body)));
    if (!send_status.ok()) {
      std::cerr << "send failed: " << send_status.text() << "\n";
      return false;
    }
    ++published;
    return true;
  };

  // Generation and time of the topology, capacity, paths and policy that are
  // live at the coordinator. Signals and traffic of every round bind to them.
  std::uint64_t live_generation = 0;
  Millis renewed_at = 0;
  const auto publish_round = [&](std::uint64_t generation) -> bool {
    const Millis at = now();
    fabric.rebuild(at, generation);
    std::vector<std::byte> body;
    Status encoded = Status::success();
    if (live_generation == 0 || at < renewed_at || at - renewed_at >= kRenewAfterMs) {
      encoded = encode_topology_payload(fabric.topology(), body);
      if (!publish(MessageType::Topology, encoded, body, generation, at)) return false;
      encoded = encode_capacity_payload(fabric.capacity(), body);
      if (!publish(MessageType::Capacity, encoded, body, generation, at)) return false;
      encoded = encode_paths_payload(fabric.paths(), body);
      if (!publish(MessageType::Paths, encoded, body, generation, at)) return false;
      encoded = encode_policy_payload(fabric.policy(at), body);
      if (!publish(MessageType::Policy, encoded, body, generation, at)) return false;
      live_generation = generation;
      renewed_at = at;
    }
    SignalSnapshot signals = fabric.signals();
    signals.set_topology_generation(TopologyGeneration::from(live_generation));
    signals.set_capacity_generation(CapacityGeneration::from(live_generation));
    encoded = encode_signals_payload(signals, body);
    if (!publish(MessageType::Signals, encoded, body, generation, at)) return false;
    TrafficSnapshot traffic = fabric.traffic();
    traffic.set_path_generation(PathGeneration::from(live_generation));
    encoded = encode_traffic_payload(traffic, body);
    return publish(MessageType::Traffic, encoded, body, generation, at);
  };

  bool complete = true;
  for (std::uint64_t round = 0; complete && round < rounds; ++round) {
    complete = publish_round(start_generation + round);
    if (complete && interval_ms > 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(interval_ms));
    }
  }
  if (complete) {
    // The coordinator closes the connection when it has read everything up to
    // the goodbye, so its refusals are all in by then.
    Provenance stamp = provenance;
    stamp.sequence = sequence++;
    stamp.emitted_at = now();
    static_cast<void>(send_frame(socket, make_frame(MessageType::Goodbye, stamp, {})));
  } else {
    socket.shutdown_both();
  }
  finished.store(true);
  answers.join();
  socket.close();

  const bool lost = !complete || end.code() != ErrorCode::ConnectionClosed;
  if (lost) std::cerr << "the connection ended early: " << end.text() << "\n";
  std::cout << "PUBLISHED " << published << " refused=" << refused << std::endl;
  return !lost && refused == 0 && hgm_tools::output_arrived() ? 0 : 1;
}
