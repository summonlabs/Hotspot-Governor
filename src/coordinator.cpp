// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include "hgm/coordinator.hpp"

#include <algorithm>
#include <chrono>
#include <exception>
#include <system_error>
#include <utility>

#include "hgm/checked.hpp"
#include "hgm/limits.hpp"
#include "hgm/version.hpp"

namespace hgm {
namespace {

// Longest wait before a thread looks again whether it has to stop and whether
// the authority of its session is still current.
constexpr std::uint32_t kPollMs = 200;
// Answered connections whose peer has not closed yet. Beyond this the oldest is
// closed, so that peers which never close cannot collect sockets here.
constexpr std::size_t kMaxAnswered = 64;

struct Answered {
  Socket socket;
  // Enough for the rest of the largest frame that was under way.
  std::size_t budget = kFrameHeaderBytes + Limits::kMaxFrameBytes;
};

}  // namespace

Coordinator::Coordinator(CoordinatorConfig config, Governor& governor)
    : config_(std::move(config)), governor_(&governor) {}

Coordinator::~Coordinator() { static_cast<void>(stop()); }

Status Coordinator::start() {
  {
    std::unique_lock<std::mutex> lock(mutex_);
    progress_.wait(lock, [this]() { return !transition_; });
    if (running_) return Status::failure(ErrorCode::AlreadyStarted, "coordinator is already running");
    transition_ = true;
  }
  Status status = listener_.bind_and_listen(config_.endpoint, 32);
  if (status.ok()) {
    status = governor_->install_epoch(governor_->epoch(), governor_->boot(), SystemClock{}.now_ms());
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (status.ok()) {
      try {
        // The new thread begins with this mutex, so it sees everything below.
        accept_thread_ = std::thread([this]() { accept_loop(); });
        running_ = true;
        port_ = listener_.port();
      } catch (const std::system_error&) {
        status = Status::failure(ErrorCode::WorkerFailed, "the accept thread could not be created");
      }
    }
    if (!status.ok()) listener_.close();
    transition_ = false;
  }
  progress_.notify_all();
  return status;
}

Status Coordinator::run() {
  // Blocks until stop() is called from another thread.
  std::unique_lock<std::mutex> lock(mutex_);
  progress_.wait(lock, [this]() { return !running_; });
  return Status::success();
}

Status Coordinator::stop() {
  std::thread accept_thread;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    // One caller joins the threads; a second one returns when that is done.
    progress_.wait(lock, [this]() { return !transition_; });
    if (!running_) return Status::success();
    transition_ = true;
    running_ = false;
    accept_thread.swap(accept_thread_);
  }
  progress_.notify_all();
  // The accept thread is the only user of the listener and closes it.
  if (accept_thread.joinable()) accept_thread.join();

  std::vector<std::shared_ptr<Connection>> connections;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    connections.swap(connections_);
    answered_.clear();
    port_ = 0;
  }
  for (const std::shared_ptr<Connection>& connection : connections) {
    connection->stopping = true;
    connection->socket.shutdown_both();
  }
  for (const std::shared_ptr<Connection>& connection : connections) {
    if (connection->thread.joinable()) connection->thread.join();
    connection->socket.close();
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    transition_ = false;
  }
  progress_.notify_all();
  return Status::success();
}

void Coordinator::accept_loop() {
  std::vector<Answered> answered;
  const std::uint32_t window = std::clamp<std::uint32_t>(config_.accept_timeout_ms, 1u, kPollMs);
  for (;;) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!running_) break;
      for (Socket& socket : answered_) answered.push_back(Answered{std::move(socket)});
      answered_.clear();
    }
    // Closing a socket with unread bytes resets the connection, and the peer
    // loses the answer. So read on until the peer has closed.
    std::erase_if(answered, [](Answered& entry) { return !entry.socket.discard_received(entry.budget); });
    if (answered.size() > kMaxAnswered) {
      answered.erase(answered.begin(),
                     answered.begin() + static_cast<std::ptrdiff_t>(answered.size() - kMaxAnswered));
    }

    Result<Socket> accepted = listener_.accept_one(window);
    if (!accepted.ok()) {
      if (accepted.status().code() == ErrorCode::Timeout) continue;
      // A peer that has already gone, or a moment without a free descriptor, is
      // not the end of the service. The pause keeps a lasting error from
      // spinning; stop() ends it.
      std::unique_lock<std::mutex> lock(mutex_);
      progress_.wait_for(lock, std::chrono::milliseconds(kPollMs), [this]() { return !running_; });
      continue;
    }

    Socket socket = std::move(accepted).value();
    static_cast<void>(socket.set_receive_timeout(
        config_.io_timeout_ms == 0 ? kPollMs : std::min(config_.io_timeout_ms, kPollMs)));
    static_cast<void>(socket.set_send_timeout(config_.io_timeout_ms * 10u));

    const char* refusal = nullptr;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!running_) break;
      if (connections_.size() >= std::min<std::size_t>(config_.max_connections, Limits::kMaxConnections)) {
        refusal = "connection limit reached";
      } else {
        auto connection = std::make_shared<Connection>();
        connection->socket = std::move(socket);
        connections_.push_back(connection);
        try {
          // Stored under the lock: a connection that ends at once finds its own
          // handle in forget().
          connection->thread = std::thread([this, connection]() { connection_loop(connection); });
          ++connections_accepted_;
        } catch (const std::system_error&) {
          connections_.pop_back();
          socket = std::move(connection->socket);
          refusal = "no thread is available for another connection";
        }
      }
      if (refusal != nullptr) ++connections_refused_;
    }
    notify_progress();
    if (refusal != nullptr && send_rejected(socket, ErrorCode::QueueFull, refusal)) {
      socket.finish_sending();
      answered.push_back(Answered{std::move(socket)});
    }
  }
  listener_.close();
}

bool Coordinator::send_rejected(Socket& socket, ErrorCode code, const std::string& detail) {
  Frame reply;
  reply.header.type = MessageType::Rejected;
  reply.header.epoch = governor_->epoch();
  if (!encode_rejected(RejectedPayload{code, detail}, reply.payload).ok()) return false;
  return send_frame(socket, reply).ok();
}

// Counts a refusal and tells the peer why. False when the answer could not be
// sent completely: whatever followed would no longer be a frame for the peer.
bool Coordinator::refuse(Connection& connection, ErrorCode code, const std::string& detail) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    ++frames_refused_;
  }
  notify_progress();
  return send_rejected(connection.socket, code, detail);
}

void Coordinator::refuse_and_end(Connection& connection, ErrorCode code, const std::string& detail) {
  connection.answered = refuse(connection, code, detail);
}

// Registration and loss of one publisher reach the governor one after the other,
// so that the end of an old connection cannot take the authority of a newer one.
void Coordinator::wait_for_turn(std::unique_lock<std::mutex>& lock, const Connection& connection) {
  progress_.wait(lock, [this, &connection]() {
    return std::none_of(connections_.begin(), connections_.end(),
                        [&connection](const std::shared_ptr<Connection>& other) {
                          return other.get() != &connection && other->changing &&
                                 other->publisher == connection.publisher;
                        });
  });
}

// Handles the first frame. False ends the session.
bool Coordinator::greet(Connection& connection, const Frame& frame) {
  if (frame.header.type != MessageType::Hello) {
    refuse_and_end(connection, ErrorCode::MalformedFrame, "first frame must be a hello");
    return false;
  }
  HelloPayload hello;
  Status status = decode_hello(std::span<const std::byte>(frame.payload.data(), frame.payload.size()), hello);
  if (!status.ok()) {
    refuse_and_end(connection, status.code(), status.detail());
    return false;
  }

  {
    std::unique_lock<std::mutex> lock(mutex_);
    connection.publisher = hello.publisher;
    wait_for_turn(lock, connection);
    connection.changing = true;
  }
  WelcomePayload welcome;
  // Called with no coordinator lock held.
  try {
    status = governor_->register_publisher(hello, SystemClock{}.now_ms(), welcome);
  } catch (const std::exception&) {
    status = Status::failure(ErrorCode::Internal, "the publisher could not be registered");
  }
  {
    std::lock_guard<std::mutex> lock(mutex_);
    connection.changing = false;
    if (status.ok()) {
      for (const std::shared_ptr<Connection>& other : connections_) {
        if (other.get() != &connection && other->registered && other->publisher == hello.publisher) {
          other->replaced = true;
        }
      }
      connection.incarnation = hello.incarnation;
      connection.boot = hello.boot;
      connection.epoch = welcome.epoch;
      connection.registered = true;
      // Counted before the answer: whoever holds the Welcome finds it counted.
      ++hellos_;
    } else {
      connection.publisher = PublisherId{};
    }
  }
  notify_progress();
  if (!status.ok()) {
    refuse_and_end(connection, status.code(), status.detail());
    return false;
  }

  Frame reply;
  reply.header.type = MessageType::Welcome;
  reply.header.epoch = welcome.epoch;
  return encode_welcome(welcome, reply.payload).ok() && send_frame(connection.socket, reply).ok();
}

void Coordinator::serve(Connection& connection) {
  while (!connection.stopping) {
    if (connection.registered) {
      // Asked before every wait, so that a fenced publisher that sends nothing
      // does not keep its session either.
      bool replaced = false;
      {
        std::lock_guard<std::mutex> lock(mutex_);
        replaced = connection.replaced;
      }
      if (replaced) {
        refuse_and_end(connection, ErrorCode::StaleIncarnation,
                       "a newer connection has registered this publisher");
        return;
      }
      const CoordinatorEpoch current = governor_->epoch();
      if (current != connection.epoch) {
        refuse_and_end(connection, ErrorCode::StaleEpoch,
                       "session epoch " + connection.epoch.hex() + " is older than " + current.hex());
        return;
      }
    }

    Result<Frame> received = receive_frame(connection.socket);
    if (!received.ok()) {
      const ErrorCode code = received.status().code();
      if (code == ErrorCode::Timeout) continue;
      // Malformed, truncated, oversized or integrity-failing input is a refusal
      // and must be accounted as one. A connection that just ends is none.
      if (is_integrity(code) && !connection.stopping) {
        refuse_and_end(connection, code, received.status().detail());
      }
      return;
    }
    const Frame frame = std::move(received).value();

    if (!connection.registered) {
      if (!greet(connection, frame)) return;
      continue;
    }

    if (frame.header.type == MessageType::Goodbye) {
      connection.answered = true;
      return;
    }

    // A session speaks for the publisher it registered and for no other.
    Status status;
    if (frame.header.publisher != connection.publisher) {
      status = Status::failure(ErrorCode::UnknownPublisher,
                               "frame names a publisher that this session has not registered");
    } else if (frame.header.incarnation != connection.incarnation || frame.header.boot != connection.boot) {
      status = Status::failure(ErrorCode::StaleIncarnation,
                               "frame incarnation or boot id does not match the session");
    } else {
      // Called with no coordinator lock held.
      status = governor_->admit(frame, SystemClock{}.now_ms()).status();
    }
    if (status.ok()) {
      {
        std::lock_guard<std::mutex> lock(mutex_);
        ++frames_admitted_;
      }
      notify_progress();
      continue;
    }

    // A stale epoch or a fenced incarnation ends the session; the publisher
    // must re-handshake against the current authority.
    const ErrorCode code = status.code();
    if (code == ErrorCode::StaleEpoch || code == ErrorCode::UnknownEpoch ||
        code == ErrorCode::StaleIncarnation || code == ErrorCode::UnknownPublisher ||
        code == ErrorCode::PublisherFenced) {
      refuse_and_end(connection, code, status.detail());
      return;
    }
    if (!refuse(connection, code, status.detail())) return;
  }
}

void Coordinator::connection_loop(const std::shared_ptr<Connection>& connection) {
  try {
    serve(*connection);
  } catch (const std::exception&) {
    // An exception that left this thread would end the process.
    std::lock_guard<std::mutex> lock(mutex_);
    ++frames_refused_;
  }

  bool lost = false;
  {
    std::unique_lock<std::mutex> lock(mutex_);
    wait_for_turn(lock, *connection);
    lost = connection->registered && !connection->replaced;
    connection->changing = lost;
  }
  if (lost) {
    try {
      static_cast<void>(governor_->note_publisher_death(connection->publisher, connection->incarnation,
                                                        connection->boot, SystemClock{}.now_ms()));
    } catch (const std::exception&) {
      // The session is over either way; its thread still has to be retired.
    }
    std::lock_guard<std::mutex> lock(mutex_);
    connection->changing = false;
    ++publishers_lost_;
  }
  notify_progress();
  if (connection->answered) connection->socket.finish_sending();
  forget(connection);
}

void Coordinator::forget(const std::shared_ptr<Connection>& connection) {
  std::lock_guard<std::mutex> lock(mutex_);
  const auto it = std::find(connections_.begin(), connections_.end(), connection);
  // When stop() got there first the connection is no longer in the list: stop()
  // shuts the socket down, joins this thread and closes the socket.
  if (it == connections_.end()) return;
  connections_.erase(it);
  // This runs on the connection's own thread. A connection that has retired
  // itself is no longer visible to stop(), so its thread handle must be
  // detached here: leaving it joinable would make destroying the handle call
  // std::terminate. Exactly one of the two paths owns the handle and the socket.
  connection->thread.detach();
  if (connection->answered) {
    answered_.push_back(std::move(connection->socket));
  } else {
    connection->socket.close();
  }
  progress_.notify_all();
}

void Coordinator::notify_progress() { progress_.notify_all(); }

std::uint16_t Coordinator::port() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return port_;
}

CoordinatorEpoch Coordinator::epoch() const { return governor_->epoch(); }

BootId Coordinator::boot() const { return governor_->boot(); }

std::size_t Coordinator::connection_count() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return connections_.size();
}

std::uint64_t Coordinator::connections_accepted() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return connections_accepted_;
}

std::uint64_t Coordinator::connections_refused() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return connections_refused_;
}

std::uint64_t Coordinator::hellos() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return hellos_;
}

std::uint64_t Coordinator::frames_admitted() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return frames_admitted_;
}

std::uint64_t Coordinator::frames_refused() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return frames_refused_;
}

std::uint64_t Coordinator::publishers_lost() const {
  std::lock_guard<std::mutex> lock(mutex_);
  return publishers_lost_;
}

std::string Coordinator::render() const {
  std::lock_guard<std::mutex> lock(mutex_);
  std::string out;
  out.reserve(256);
  out.append("coordinator port=");
  out.append(std::to_string(port_));
  out.append(" connections=");
  out.append(std::to_string(connections_.size()));
  out.append(" accepted=");
  out.append(std::to_string(connections_accepted_));
  out.append(" refused=");
  out.append(std::to_string(connections_refused_));
  out.append(" hellos=");
  out.append(std::to_string(hellos_));
  out.append(" frames_admitted=");
  out.append(std::to_string(frames_admitted_));
  out.append(" frames_refused=");
  out.append(std::to_string(frames_refused_));
  out.append(" publishers_lost=");
  out.append(std::to_string(publishers_lost_));
  return out;
}

void Coordinator::wait_for_publishers(std::size_t count) {
  std::unique_lock<std::mutex> lock(mutex_);
  progress_.wait(lock, [this, count]() { return hellos_ >= count || !running_; });
}

void Coordinator::wait_for_admissions(std::uint64_t count) {
  std::unique_lock<std::mutex> lock(mutex_);
  progress_.wait(lock, [this, count]() { return frames_admitted_ >= count || !running_; });
}

}  // namespace hgm
