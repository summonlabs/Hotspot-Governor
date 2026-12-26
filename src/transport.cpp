// Copyright 2026 Summon Software Labs.
// SPDX-License-Identifier: Apache-2.0
#include "hgm/transport.hpp"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#if defined(_WIN32)
  #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
  #endif
  #ifndef NOMINMAX
    #define NOMINMAX
  #endif
  #include <winsock2.h>
  #include <ws2tcpip.h>
#else
  #include <arpa/inet.h>
  #include <errno.h>
  #include <fcntl.h>
  #include <netdb.h>
  #include <netinet/in.h>
  #include <netinet/tcp.h>
  #include <poll.h>
  #include <sys/socket.h>
  #include <sys/time.h>
  #include <sys/types.h>
  #include <unistd.h>
#endif

#include "hgm/digest.hpp"
#include "hgm/limits.hpp"

namespace hgm {
namespace {

#if defined(_WIN32)
using NativeSocket = SOCKET;
using AddressLength = int;
constexpr NativeSocket kInvalidNative = INVALID_SOCKET;
#else
using NativeSocket = int;
using AddressLength = socklen_t;
constexpr NativeSocket kInvalidNative = -1;
#endif

NativeSocket to_native(std::intptr_t handle) noexcept { return static_cast<NativeSocket>(handle); }
std::intptr_t from_native(NativeSocket handle) noexcept { return static_cast<std::intptr_t>(handle); }

void close_native(NativeSocket handle) noexcept {
  if (handle == kInvalidNative) return;
#if defined(_WIN32)
  ::closesocket(handle);
#else
  ::close(handle);
#endif
}

int last_socket_error() noexcept {
#if defined(_WIN32)
  return ::WSAGetLastError();
#else
  return errno;
#endif
}

bool is_would_block(int error) noexcept {
#if defined(_WIN32)
  return error == WSAEWOULDBLOCK;
#else
  return error == EWOULDBLOCK || error == EAGAIN;
#endif
}

bool is_timeout(int error) noexcept {
#if defined(_WIN32)
  return error == WSAETIMEDOUT;
#else
  return error == EAGAIN || error == EWOULDBLOCK;
#endif
}

// A call that a signal interrupted has not failed.
bool is_interrupted(int error) noexcept {
#if defined(_WIN32)
  return error == WSAEINTR;
#else
  return error == EINTR;
#endif
}

#if defined(MSG_NOSIGNAL)
// A peer that is gone is an error of this call, not a signal that ends the process.
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

// A child process must not inherit the socket: the port would stay taken and the
// peer would never see the connection end.
void keep_in_process(NativeSocket handle) noexcept {
#if defined(_WIN32)
  static_cast<void>(::SetHandleInformation(reinterpret_cast<HANDLE>(handle), HANDLE_FLAG_INHERIT, 0));
#else
  const int flags = ::fcntl(handle, F_GETFD);
  if (flags >= 0) static_cast<void>(::fcntl(handle, F_SETFD, flags | FD_CLOEXEC));
#if defined(SO_NOSIGPIPE)
  const int enabled = 1;
  static_cast<void>(::setsockopt(handle, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled)));
#endif
#endif
}

void set_blocking(NativeSocket handle, bool blocking) noexcept {
#if defined(_WIN32)
  u_long value = blocking ? 0u : 1u;
  static_cast<void>(::ioctlsocket(handle, static_cast<long>(FIONBIO), &value));
#else
  const int flags = ::fcntl(handle, F_GETFL);
  if (flags >= 0) {
    static_cast<void>(::fcntl(handle, F_SETFL, blocking ? (flags & ~O_NONBLOCK) : (flags | O_NONBLOCK)));
  }
#endif
}

// Waits until the socket can be read (or, for a connect, has an outcome).
// Positive when it is ready, 0 when timeout_ms elapsed, negative on an error.
// A negative timeout waits without a bound.
int wait_ready(NativeSocket handle, bool for_connect, std::int64_t timeout_ms) noexcept {
#if defined(_WIN32)
  fd_set ready;
  fd_set failed;
  FD_ZERO(&ready);
  FD_ZERO(&failed);
  FD_SET(handle, &ready);
  FD_SET(handle, &failed);
  timeval timeout{};
  timeout.tv_sec = static_cast<long>(timeout_ms / 1000);
  timeout.tv_usec = static_cast<long>((timeout_ms % 1000) * 1000);
  return ::select(0, for_connect ? nullptr : &ready, for_connect ? &ready : nullptr,
                  for_connect ? &failed : nullptr, timeout_ms < 0 ? nullptr : &timeout);
#else
  const auto start = std::chrono::steady_clock::now();
  std::int64_t remaining = timeout_ms;
  for (;;) {
    pollfd entry{};
    entry.fd = handle;
    entry.events = static_cast<short>(for_connect ? POLLOUT : POLLIN);
    const int wait = timeout_ms < 0 ? -1 : static_cast<int>(std::min<std::int64_t>(remaining, 1000000000));
    const int result = ::poll(&entry, 1, wait);
    if (result >= 0 || !is_interrupted(last_socket_error())) return result;
    if (timeout_ms < 0) continue;
    const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
        std::chrono::steady_clock::now() - start).count();
    remaining = std::max<std::int64_t>(0, timeout_ms - static_cast<std::int64_t>(elapsed));
  }
#endif
}

std::once_flag g_network_once;

void initialize_network() {
#if defined(_WIN32)
  WSADATA data{};
  static_cast<void>(::WSAStartup(MAKEWORD(2, 2), &data));
#endif
}

}  // namespace

void ensure_network_initialized() { std::call_once(g_network_once, initialize_network); }

// --- Socket -----------------------------------------------------------------

Socket::~Socket() { close(); }

Socket::Socket(Socket&& other) noexcept
    : handle_(std::exchange(other.handle_, -1)),
      receive_timeout_ms_(std::exchange(other.receive_timeout_ms_, 0u)),
      partial_(std::exchange(other.partial_, PartialFrame{})) {}

Socket& Socket::operator=(Socket&& other) noexcept {
  if (this != &other) {
    close();
    handle_ = std::exchange(other.handle_, -1);
    receive_timeout_ms_ = std::exchange(other.receive_timeout_ms_, 0u);
    partial_ = std::exchange(other.partial_, PartialFrame{});
  }
  return *this;
}

bool Socket::valid() const noexcept { return handle_ != -1; }

void Socket::close() noexcept {
  if (!valid()) return;
  close_native(to_native(handle_));
  handle_ = -1;
  partial_ = PartialFrame{};
}

void Socket::shutdown_both() noexcept {
  if (!valid()) return;
#if defined(_WIN32)
  ::shutdown(to_native(handle_), SD_BOTH);
  // shutdown alone does not wake every call that already waits on the socket.
  static_cast<void>(::CancelIoEx(reinterpret_cast<HANDLE>(to_native(handle_)), nullptr));
#else
  ::shutdown(to_native(handle_), SHUT_RDWR);
#endif
}

void Socket::finish_sending() noexcept {
  if (!valid()) return;
#if defined(_WIN32)
  ::shutdown(to_native(handle_), SD_SEND);
#else
  ::shutdown(to_native(handle_), SHUT_WR);
#endif
}

bool Socket::discard_received(std::size_t& budget) noexcept {
  if (!valid()) return false;
  constexpr int kChunk = 4096;
  std::array<char, kChunk> scratch;
  while (wait_ready(to_native(handle_), false, 0) > 0) {
    const auto read = ::recv(to_native(handle_), scratch.data(), kChunk, 0);
    if (read < 0 && is_interrupted(last_socket_error())) continue;
    if (read <= 0) return false;
    const auto amount = static_cast<std::size_t>(read);
    if (amount >= budget) return false;
    budget -= amount;
  }
  return true;
}

Status Socket::set_receive_timeout(std::uint32_t milliseconds) {
  if (!valid()) return Status::failure(ErrorCode::NotConnected, "socket is not open");
#if defined(_WIN32)
  DWORD value = static_cast<DWORD>(milliseconds);
  if (::setsockopt(to_native(handle_), SOL_SOCKET, SO_RCVTIMEO,
                   reinterpret_cast<const char*>(&value), sizeof(value)) != 0) {
    return Status::failure(ErrorCode::IoError, "SO_RCVTIMEO could not be set");
  }
#else
  timeval value{};
  value.tv_sec = static_cast<long>(milliseconds / 1000u);
  value.tv_usec = static_cast<long>((milliseconds % 1000u) * 1000u);
  if (::setsockopt(to_native(handle_), SOL_SOCKET, SO_RCVTIMEO, &value, sizeof(value)) != 0) {
    return Status::failure(ErrorCode::IoError, "SO_RCVTIMEO could not be set");
  }
#endif
  receive_timeout_ms_ = milliseconds;
  return Status::success();
}

Status Socket::set_send_timeout(std::uint32_t milliseconds) {
  if (!valid()) return Status::failure(ErrorCode::NotConnected, "socket is not open");
#if defined(_WIN32)
  DWORD value = static_cast<DWORD>(milliseconds);
  if (::setsockopt(to_native(handle_), SOL_SOCKET, SO_SNDTIMEO,
                   reinterpret_cast<const char*>(&value), sizeof(value)) != 0) {
    return Status::failure(ErrorCode::IoError, "SO_SNDTIMEO could not be set");
  }
#else
  timeval value{};
  value.tv_sec = static_cast<long>(milliseconds / 1000u);
  value.tv_usec = static_cast<long>((milliseconds % 1000u) * 1000u);
  if (::setsockopt(to_native(handle_), SOL_SOCKET, SO_SNDTIMEO, &value, sizeof(value)) != 0) {
    return Status::failure(ErrorCode::IoError, "SO_SNDTIMEO could not be set");
  }
#endif
  return Status::success();
}

Status Socket::set_no_delay(bool enabled) {
  if (!valid()) return Status::failure(ErrorCode::NotConnected, "socket is not open");
  const int value = enabled ? 1 : 0;
#if defined(_WIN32)
  if (::setsockopt(to_native(handle_), IPPROTO_TCP, TCP_NODELAY,
                   reinterpret_cast<const char*>(&value), sizeof(value)) != 0) {
    return Status::failure(ErrorCode::IoError, "TCP_NODELAY could not be set");
  }
#else
  if (::setsockopt(to_native(handle_), IPPROTO_TCP, TCP_NODELAY, &value, sizeof(value)) != 0) {
    return Status::failure(ErrorCode::IoError, "TCP_NODELAY could not be set");
  }
#endif
  return Status::success();
}

std::string Socket::peer_text() const {
  if (!valid()) return std::string();
  sockaddr_storage storage{};
#if defined(_WIN32)
  int length = sizeof(storage);
#else
  socklen_t length = sizeof(storage);
#endif
  if (::getpeername(to_native(handle_), reinterpret_cast<sockaddr*>(&storage), &length) != 0) {
    return std::string();
  }
  char host[64] = {0};
  std::uint16_t port = 0;
  if (storage.ss_family == AF_INET) {
    const auto* address = reinterpret_cast<const sockaddr_in*>(&storage);
    static_cast<void>(::inet_ntop(AF_INET, &address->sin_addr, host, sizeof(host)));
    port = ntohs(address->sin_port);
  } else if (storage.ss_family == AF_INET6) {
    const auto* address = reinterpret_cast<const sockaddr_in6*>(&storage);
    static_cast<void>(::inet_ntop(AF_INET6, &address->sin6_addr, host, sizeof(host)));
    port = ntohs(address->sin6_port);
  } else {
    return std::string();
  }
  std::string text = host;
  text.push_back(':');
  text.append(std::to_string(port));
  return text;
}

// --- Listener ---------------------------------------------------------------

Listener::~Listener() { close(); }

Listener::Listener(Listener&& other) noexcept
    : handle_(other.handle_), bound_port_(other.bound_port_) {
  other.handle_ = -1;
  other.bound_port_ = 0;
}

Listener& Listener::operator=(Listener&& other) noexcept {
  if (this != &other) {
    close();
    handle_ = other.handle_;
    bound_port_ = other.bound_port_;
    other.handle_ = -1;
    other.bound_port_ = 0;
  }
  return *this;
}

bool Listener::valid() const noexcept { return handle_ != -1; }

void Listener::close() noexcept {
  if (!valid()) return;
  close_native(to_native(handle_));
  handle_ = -1;
  bound_port_ = 0;
}

Status Listener::bind_and_listen(const Endpoint& endpoint, std::uint32_t backlog) {
  ensure_network_initialized();
  if (valid()) return Status::failure(ErrorCode::AlreadyStarted, "listener is already bound");

  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  hints.ai_flags = AI_PASSIVE;
  addrinfo* results = nullptr;
  const std::string service = std::to_string(endpoint.port);
  const char* host = endpoint.host.empty() ? nullptr : endpoint.host.c_str();
  if (::getaddrinfo(host, service.c_str(), &hints, &results) != 0 || results == nullptr) {
    return Status::failure(ErrorCode::IoError, "listener address could not be resolved");
  }

  NativeSocket handle = kInvalidNative;
  for (addrinfo* candidate = results; candidate != nullptr; candidate = candidate->ai_next) {
    handle = ::socket(candidate->ai_family, candidate->ai_socktype, candidate->ai_protocol);
    if (handle == kInvalidNative) continue;
    keep_in_process(handle);
    const int reuse = 1;
#if defined(_WIN32)
    // SO_REUSEADDR on Windows lets a second socket bind a port that is still
    // listening; exclusive use makes that second bind fail instead.
    static_cast<void>(::setsockopt(handle, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                                   reinterpret_cast<const char*>(&reuse), sizeof(reuse)));
#else
    static_cast<void>(::setsockopt(handle, SOL_SOCKET, SO_REUSEADDR, &reuse, sizeof(reuse)));
#endif
    if (::bind(handle, candidate->ai_addr, static_cast<AddressLength>(candidate->ai_addrlen)) == 0 &&
        ::listen(handle, static_cast<int>(backlog)) == 0) {
      break;
    }
    close_native(handle);
    handle = kInvalidNative;
  }
  ::freeaddrinfo(results);

  if (handle == kInvalidNative) {
    return Status::failure(ErrorCode::IoError, "listener could not bind or listen");
  }

  sockaddr_storage storage{};
#if defined(_WIN32)
  int length = sizeof(storage);
#else
  socklen_t length = sizeof(storage);
#endif
  if (::getsockname(handle, reinterpret_cast<sockaddr*>(&storage), &length) == 0 &&
      storage.ss_family == AF_INET) {
    bound_port_ = ntohs(reinterpret_cast<const sockaddr_in*>(&storage)->sin_port);
  }
  handle_ = from_native(handle);
  return Status::success();
}

Result<Socket> Listener::accept_one(std::uint32_t timeout_ms) {
  if (!valid()) return Status::failure(ErrorCode::NotStarted, "listener is not bound");

  const NativeSocket native = to_native(handle_);
  const int ready = wait_ready(native, false, static_cast<std::int64_t>(timeout_ms));
  if (ready == 0) return Status::failure(ErrorCode::Timeout, "no inbound connection within the window");
  if (ready < 0) return Status::failure(ErrorCode::IoError, "waiting on the listener failed");

  sockaddr_storage storage{};
#if defined(_WIN32)
  int length = sizeof(storage);
#else
  socklen_t length = sizeof(storage);
#endif
  const NativeSocket accepted =
      ::accept(native, reinterpret_cast<sockaddr*>(&storage), &length);
  if (accepted == kInvalidNative) {
    const int error = last_socket_error();
    if (is_would_block(error) || is_timeout(error) || is_interrupted(error)) {
      return Status::failure(ErrorCode::Timeout, "accept timed out");
    }
    return Status::failure(ErrorCode::IoError, "accept failed");
  }
  keep_in_process(accepted);
  Socket socket(from_native(accepted));
  static_cast<void>(socket.set_no_delay(true));
  return socket;
}

// --- connect ----------------------------------------------------------------

Result<Socket> connect_to(const Endpoint& endpoint, std::uint32_t timeout_ms) {
  ensure_network_initialized();
  addrinfo hints{};
  hints.ai_family = AF_INET;
  hints.ai_socktype = SOCK_STREAM;
  hints.ai_protocol = IPPROTO_TCP;
  addrinfo* results = nullptr;
  const std::string service = std::to_string(endpoint.port);
  const char* host = endpoint.host.empty() ? "127.0.0.1" : endpoint.host.c_str();
  if (::getaddrinfo(host, service.c_str(), &hints, &results) != 0 || results == nullptr) {
    return Status::failure(ErrorCode::NotConnected, "coordinator address could not be resolved");
  }

  // One bound for the whole call, whatever number of addresses the name has.
  const auto start = std::chrono::steady_clock::now();
  bool timed_out = false;
  NativeSocket handle = kInvalidNative;
  for (addrinfo* candidate = results; candidate != nullptr && !timed_out; candidate = candidate->ai_next) {
    handle = ::socket(candidate->ai_family, candidate->ai_socktype, candidate->ai_protocol);
    if (handle == kInvalidNative) continue;
    keep_in_process(handle);
    set_blocking(handle, false);
    int error = 0;
    if (::connect(handle, candidate->ai_addr, static_cast<AddressLength>(candidate->ai_addrlen)) != 0) {
      error = last_socket_error();
#if defined(_WIN32)
      const bool in_progress = is_would_block(error);
#else
      const bool in_progress = error == EINPROGRESS || is_interrupted(error);
#endif
      if (in_progress) {
        std::int64_t remaining = -1;
        if (timeout_ms != 0) {
          const auto elapsed = std::chrono::duration_cast<std::chrono::milliseconds>(
              std::chrono::steady_clock::now() - start).count();
          remaining = std::max<std::int64_t>(
              0, static_cast<std::int64_t>(timeout_ms) - static_cast<std::int64_t>(elapsed));
        }
        const int ready = wait_ready(handle, true, remaining);
        timed_out = ready == 0;
        if (ready > 0) {
          AddressLength length = sizeof(error);
#if defined(_WIN32)
          char* const value = reinterpret_cast<char*>(&error);
#else
          int* const value = &error;
#endif
          if (::getsockopt(handle, SOL_SOCKET, SO_ERROR, value, &length) != 0) error = last_socket_error();
        }
      }
    }
    if (error == 0) {
      set_blocking(handle, true);
      break;
    }
    close_native(handle);
    handle = kInvalidNative;
  }
  ::freeaddrinfo(results);

  if (handle == kInvalidNative) {
    std::string detail = "could not connect to " + endpoint.host + ":" + service;
    if (timed_out) detail += " within " + std::to_string(timeout_ms) + " ms";
    return Status::failure(ErrorCode::NotConnected, std::move(detail));
  }
  Socket socket(from_native(handle));
  static_cast<void>(socket.set_no_delay(true));
  return socket;
}

// --- framing over sockets ---------------------------------------------------

Status send_bytes(Socket& socket, std::span<const std::byte> bytes) {
  if (!socket.valid()) return Status::failure(ErrorCode::NotConnected, "socket is not open");
  std::size_t sent = 0;
  const NativeSocket native = to_native(socket.native_handle());
  while (sent < bytes.size()) {
    const std::size_t chunk = bytes.size() - sent;
    const int amount = static_cast<int>(std::min<std::size_t>(chunk, 1u << 20));
#if defined(_WIN32)
    const int written = ::send(native, reinterpret_cast<const char*>(bytes.data() + sent), amount, kSendFlags);
#else
    const int written = static_cast<int>(
        ::send(native, reinterpret_cast<const char*>(bytes.data() + sent), static_cast<std::size_t>(amount), kSendFlags));
#endif
    if (written <= 0) {
      const int error = last_socket_error();
      if (written < 0 && is_interrupted(error)) continue;
      if (is_would_block(error) || is_timeout(error)) {
        return Status::failure(ErrorCode::Timeout, "send timed out");
      }
      return Status::failure(ErrorCode::ConnectionClosed, "send failed: peer is gone");
    }
    sent += static_cast<std::size_t>(written);
  }
  return Status::success();
}

Status send_frame(Socket& socket, const Frame& frame) {
  std::vector<std::byte> bytes;
  Status status = encode_frame(frame, bytes);
  if (!status.ok()) return status;
  return send_bytes(socket, std::span<const std::byte>(bytes.data(), bytes.size()));
}

namespace {

// Fills the buffer from "received" on. received counts the bytes of the whole
// frame, offset the frame bytes that precede this buffer. In the header the
// timeout bounds all reads together; a payload only has to keep arriving.
Status recv_rest(Socket& socket, std::span<std::byte> buffer, std::size_t offset, std::size_t& received,
                 std::uint32_t timeout_ms) {
  const NativeSocket native = to_native(socket.native_handle());
  const auto start = std::chrono::steady_clock::now();
  while (received - offset < buffer.size()) {
    const std::size_t filled = received - offset;
    const int amount = static_cast<int>(std::min<std::size_t>(buffer.size() - filled, 1u << 20));
#if defined(_WIN32)
    const int read = ::recv(native, reinterpret_cast<char*>(buffer.data() + filled), amount, 0);
#else
    const int read = static_cast<int>(
        ::recv(native, reinterpret_cast<char*>(buffer.data() + filled), static_cast<std::size_t>(amount), 0));
#endif
    if (read < 0) {
      const int error = last_socket_error();
      if (is_interrupted(error)) continue;
      if (is_would_block(error) || is_timeout(error)) {
        return Status::failure(ErrorCode::Timeout, "receive timed out");
      }
    }
    if (read <= 0) {
      if (received != 0) {
        return Status::failure(ErrorCode::TruncatedFrame, "the connection ended inside a frame");
      }
      if (read == 0) return Status::failure(ErrorCode::ConnectionClosed, "peer closed the connection");
      return Status::failure(ErrorCode::IoError, "receive failed");
    }
    received += static_cast<std::size_t>(read);
    if (timeout_ms != 0 && received - offset < buffer.size() &&
        std::chrono::steady_clock::now() - start >= std::chrono::milliseconds(timeout_ms)) {
      return Status::failure(ErrorCode::Timeout, "receive timed out");
    }
  }
  return Status::success();
}

}  // namespace

Result<Frame> receive_frame(Socket& socket) {
  if (!socket.valid()) return Status::failure(ErrorCode::NotConnected, "socket is not open");

  Socket::PartialFrame& partial = socket.partial_;
  if (partial.received < kFrameHeaderBytes) {
    partial.header.resize(kFrameHeaderBytes);
    const std::span<std::byte> bytes(partial.header.data(), partial.header.size());
    Status status = recv_rest(socket, bytes, 0, partial.received, socket.receive_timeout_ms_);
    if (!status.ok()) {
      if (status.code() != ErrorCode::Timeout) partial = Socket::PartialFrame{};
      return status;
    }
    Result<FrameHeader> header = decode_header(bytes);
    if (!header.ok()) {
      partial = Socket::PartialFrame{};
      return header.status();
    }
    partial.frame.header = header.value();
    partial.frame.payload.resize(partial.frame.header.payload_length);
  }

  std::vector<std::byte>& payload = partial.frame.payload;
  Status status = recv_rest(socket, std::span<std::byte>(payload.data(), payload.size()), kFrameHeaderBytes,
                            partial.received, 0);
  if (status.code() == ErrorCode::Timeout) return status;
  Frame frame = std::move(partial.frame);
  partial = Socket::PartialFrame{};
  if (!status.ok()) return status;
  status = verify_payload(frame.header, std::span<const std::byte>(frame.payload.data(), frame.payload.size()));
  if (!status.ok()) return status;
  return frame;
}

}  // namespace hgm
