// Byte-stream transports under the process plugin protocol (src/process_plugin/protocol.h):
// a Unix domain socket or a Windows named pipe to a local plugin host (IpcStream,
// platform/ipc.h), or a TCP connection (TcpTransport, over the TcpStream of
// platform/socket.h). The protocol's framing, chunking and flow control are the same over
// every kind (C1); only the byte stream underneath differs.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>

#include "flowengine/status.h"

#include "platform/socket.h"

namespace fe::platform {

// Sent as u8 in the handshake. Unknown: not stated (a peer of protocol version 1).
enum class TransportKind : std::uint8_t {
  Unknown = 0,
  UnixSocket = 1,
  NamedPipe = 2,
  Tcp = 3,
};

inline constexpr std::uint8_t kMaxTransportKind = 3;

// One connected byte stream. One thread may read while another writes; shutdown() may be
// called from any thread. Reads and writes block until they are done, the stream fails or
// shutdown() is called.
class Transport {
 public:
  Transport(const Transport&) = delete;
  Transport& operator=(const Transport&) = delete;
  virtual ~Transport() = default;

  virtual TransportKind kind() const noexcept = 0;
  // Writes all `size` bytes. Unavailable when the peer is gone or after shutdown().
  virtual Status write_all(const void* data, std::size_t size) const = 0;
  // Reads exactly `size` bytes. Unavailable at end of stream (the peer closed it), on an
  // error or after shutdown().
  virtual Status read_exact(void* data, std::size_t size) const = 0;
  // Wakes blocked reads and writes and makes later ones fail; the handle stays open until
  // the transport is destroyed so no other thread can see it reused.
  virtual void shutdown() noexcept = 0;

 protected:
  Transport() noexcept = default;
  Transport(Transport&&) noexcept = default;
  Transport& operator=(Transport&&) noexcept = default;
};

// A TCP connection as a transport. TcpStream waits are bounded; this waits in slices and
// gives up only when the stream fails or shutdown() was called, as the local transports do.
class TcpTransport final : public Transport {
 public:
  explicit TcpTransport(TcpStream stream) noexcept : stream_(std::move(stream)) {}

  TransportKind kind() const noexcept override { return TransportKind::Tcp; }
  Status write_all(const void* data, std::size_t size) const override;
  Status read_exact(void* data, std::size_t size) const override;
  void shutdown() noexcept override;

 private:
  TcpStream stream_;
  std::atomic<bool> shut_{false};
};

// A TCP endpoint: "<host>:<port>" with a numeric address or a host name, IPv6 addresses in
// brackets ("[::1]:7000"). InvalidArgument for anything else or a port outside 1..65535 (0
// too unless `any_port`, which lets a listener pick a free port).
Status split_endpoint(const std::string& endpoint, bool any_port, std::string& host,
                      std::uint16_t& port);

}  // namespace fe::platform
