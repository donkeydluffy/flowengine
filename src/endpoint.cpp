#include "internal/endpoint.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "flowengine/status.h"

namespace fe::detail {
namespace {

// A dotted IPv4 address as inet_pton() reads it: four decimal parts of 0..255 without
// leading zeros. `first` receives the first part.
bool dotted_ipv4(std::string_view text, std::uint32_t& first) noexcept {
  std::size_t parts = 0;
  for (std::size_t at = 0; at <= text.size(); ++parts) {
    std::size_t end = text.find('.', at);
    if (end == std::string_view::npos) {
      end = text.size();
    }
    const std::string_view part = text.substr(at, end - at);
    if (parts == 4 || part.empty() || part.size() > 3 || (part.size() > 1 && part.front() == '0')) {
      return false;
    }
    std::uint32_t value = 0;
    for (const char c : part) {
      if (c < '0' || c > '9') {
        return false;
      }
      value = (value * 10U) + static_cast<std::uint32_t>(c - '0');
    }
    if (value > 255) {
      return false;
    }
    if (parts == 0) {
      first = value;
    }
    at = end + 1;
  }
  return parts == 4;
}

}  // namespace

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

bool is_loopback_host(std::string_view host) noexcept {
  if (host == "localhost" || host == "::1") {
    return true;
  }
  std::uint32_t first = 0;
  return dotted_ipv4(host, first) && first == 127U;
}

}  // namespace fe::detail
