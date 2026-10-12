// The TCP transport (platform/transport.h). Portable: the OS calls are in
// socket_posix.cpp and socket_windows.cpp.
#include "platform/transport.h"

#include <cstddef>
#include <cstdint>
#include <string>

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

// ---- Endpoints ----

Status split_endpoint(const std::string& endpoint, bool any_port, std::string& host,
                      std::uint16_t& port) {
  const auto bad = [&](const char* why) {
    return invalid_argument_error("endpoint '" + endpoint + "': " + why +
                                  " (expected <host>:<port> or [<IPv6 address>]:<port>)");
  };
  const std::size_t colon = endpoint.rfind(':');
  if (colon == std::string::npos || colon == 0) {
    return bad("no host or port");
  }
  std::string name = endpoint.substr(0, colon);
  if (name.front() == '[') {
    if (name.size() < 3 || name.back() != ']') {
      return bad("unbalanced brackets");
    }
    name = name.substr(1, name.size() - 2);
  } else if (name.find(':') != std::string::npos) {
    return bad("an IPv6 address needs brackets");
  }
  const std::string digits = endpoint.substr(colon + 1);
  if (digits.empty() || digits.size() > 5 ||
      digits.find_first_not_of("0123456789") != std::string::npos) {
    return bad("the port is not a number");
  }
  std::uint32_t value = 0;
  for (const char digit : digits) {
    value = (value * 10U) + static_cast<std::uint32_t>(digit - '0');
  }
  if (value > 65535 || (value == 0 && !any_port)) {
    return bad("the port is out of range");
  }
  host = std::move(name);
  port = static_cast<std::uint16_t>(value);
  return {};
}

}  // namespace fe::platform
