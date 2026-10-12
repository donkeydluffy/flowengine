// TCP endpoints as text ("<host>:<port>", "[<IPv6 address>]:<port>") and the loopback rule of
// remote nodes and the service (FR-REMOTE-005): plain text checks, no OS calls, so that the
// static validation (fe_text) applies the same rule as the code that connects.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>

#include "flowengine/status.h"

namespace fe::detail {

// Splits a TCP endpoint: a numeric address or a host name, IPv6 addresses in brackets
// ("[::1]:7000"). InvalidArgument for anything else or a port outside 1..65535 (0 too unless
// `any_port`, which lets a listener pick a free port).
Status split_endpoint(const std::string& endpoint, bool any_port, std::string& host,
                      std::uint16_t& port);

// Whether `host` names the loopback interface: "localhost", a dotted IPv4 address in
// 127.0.0.0/8, or "::1". Any other address and any other host name is not loopback.
bool is_loopback_host(std::string_view host) noexcept;

}  // namespace fe::detail
