// TCP sockets for fe_service (B9): the HTTP/SSE control endpoint, and for the TCP transport of
// the process plugin protocol (platform/transport.h, C1). The only place that
// calls the OS socket APIs for TCP: BSD sockets on POSIX (socket_posix.cpp), Winsock on
// Windows (socket_windows.cpp). Sockets are non-blocking; every wait is bounded by a
// timeout so callers can notice a shutdown.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "flowengine/status.h"

namespace fe::platform {

// Initializes the socket library once per process (WSAStartup on Windows; nothing
// elsewhere). Unavailable when it fails.
Status init_sockets();

// Whether `host` names the loopback interface: "localhost", 127.0.0.0/8 or ::1.
bool is_loopback_host(const std::string& host);

// One connection. Move-only. One thread may read while another writes; shutdown() may be
// called from any thread.
class TcpStream {
 public:
  TcpStream() noexcept = default;
  TcpStream(const TcpStream&) = delete;
  TcpStream& operator=(const TcpStream&) = delete;
  TcpStream(TcpStream&& other) noexcept;
  TcpStream& operator=(TcpStream&& other) noexcept;
  ~TcpStream();

  bool valid() const noexcept { return handle_ != kInvalid; }
  // Reads what is available, up to `size` bytes, waiting up to `timeout_ns` for at least
  // one: the count, 0 at end of stream. DeadlineExceeded on timeout, Unavailable on an
  // error or after shutdown().
  Result<std::size_t> read_some(void* data, std::size_t size, std::int64_t timeout_ns) const;
  // Writes what fits, up to `size` bytes, waiting up to `timeout_ns` for room for at least
  // one: the count. DeadlineExceeded on timeout, Unavailable when the peer is gone or after
  // shutdown().
  Result<std::size_t> write_some(const void* data, std::size_t size, std::int64_t timeout_ns) const;
  // Writes all `size` bytes, each wait for room bounded by `timeout_ns` (DeadlineExceeded).
  // Unavailable when the peer is gone or after shutdown().
  Status write_all(const void* data, std::size_t size, std::int64_t timeout_ns) const;
  // Ends both directions: blocked and later reads and writes fail. The handle stays open
  // until destruction.
  void shutdown() const noexcept;
  // "address:port" of the peer.
  const std::string& peer() const noexcept { return peer_; }

  // Connects to `host`:`port` (tests and tools), waiting up to `timeout_ns`.
  static Result<TcpStream> connect(const std::string& host, std::uint16_t port,
                                   std::int64_t timeout_ns);
  // Takes ownership of a connected OS socket.
  static TcpStream adopt(std::intptr_t handle, std::string peer) noexcept;

 private:
  static constexpr std::intptr_t kInvalid = -1;
  std::intptr_t handle_ = kInvalid;
  std::string peer_;
};

class TcpListener {
 public:
  TcpListener() noexcept = default;
  TcpListener(const TcpListener&) = delete;
  TcpListener& operator=(const TcpListener&) = delete;
  TcpListener(TcpListener&& other) noexcept;
  TcpListener& operator=(TcpListener&& other) noexcept;
  ~TcpListener();

  // Listens on `host` (a numeric address or "localhost") and `port` (0 = any free port).
  // InvalidArgument for a host that does not resolve, Unavailable when binding fails.
  static Result<TcpListener> listen(const std::string& host, std::uint16_t port, int backlog);

  // The bound port.
  std::uint16_t port() const noexcept { return port_; }
  // Waits up to `timeout_ns` for one connection; DeadlineExceeded when none arrived.
  Result<TcpStream> accept(std::int64_t timeout_ns) const;
  void close() noexcept;

 private:
  static constexpr std::intptr_t kInvalid = -1;
  std::intptr_t handle_ = kInvalid;
  std::uint16_t port_ = 0;
};

}  // namespace fe::platform
