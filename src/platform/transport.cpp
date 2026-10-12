// Transport kinds and the TCP transport (platform/transport.h). Portable: the OS calls are in
// socket_posix.cpp and socket_windows.cpp.
#include "platform/transport.h"

#include <cstddef>
#include <cstdint>

#include "flowengine/status.h"

namespace fe::platform {
namespace {

// How long one TcpStream wait lasts before the transport checks for shutdown(). shutdown()
// of the socket normally wakes the wait at once; the slice bounds it where it does not.
constexpr std::int64_t kWaitSliceNs = 100'000'000;

Status shut_down() {
  return {StatusCode::Unavailable, "the transport was shut down"};
}

}  // namespace

const char* transport_kind_name(TransportKind kind) noexcept {
  switch (kind) {
    case TransportKind::Unknown:
      return "unknown";
    case TransportKind::UnixSocket:
      return "unix-socket";
    case TransportKind::NamedPipe:
      return "named-pipe";
    case TransportKind::Tcp:
      return "tcp";
  }
  return "unknown";
}

// ---- TcpTransport ----

Status TcpTransport::write_all(const void* data, std::size_t size) const {
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  while (size > 0) {
    if (shut_.load()) {
      return shut_down();
    }
    Result<std::size_t> sent = stream_.write_some(bytes, size, kWaitSliceNs);
    if (!sent.ok()) {
      if (sent.status().code() == StatusCode::DeadlineExceeded) {
        continue;
      }
      return shut_.load() ? shut_down() : sent.status();
    }
    bytes += *sent;
    size -= *sent;
  }
  return {};
}

Status TcpTransport::read_exact(void* data, std::size_t size) const {
  auto* bytes = static_cast<std::uint8_t*>(data);
  while (size > 0) {
    if (shut_.load()) {
      return shut_down();
    }
    Result<std::size_t> got = stream_.read_some(bytes, size, kWaitSliceNs);
    if (!got.ok()) {
      if (got.status().code() == StatusCode::DeadlineExceeded) {
        continue;
      }
      return shut_.load() ? shut_down() : got.status();
    }
    if (*got == 0) {
      return {StatusCode::Unavailable, "end of stream"};
    }
    bytes += *got;
    size -= *got;
  }
  return {};
}

void TcpTransport::shutdown() noexcept {
  shut_.store(true);
  stream_.shutdown();
}

}  // namespace fe::platform
