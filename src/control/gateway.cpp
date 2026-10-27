// Gateway identity (FR-SEC-001): trusted gateway addresses, the user and group headers a
// gateway asserts, and their grants (flowengine/control/control.h "Gateway identity"). Plain
// text checks, no OS calls and no cryptography: the gateway authenticates, this code only
// decides whether the connection's peer is one.
#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/control/control.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "control/control_core.h"
#include "internal/endpoint.h"

namespace fe::control {

namespace detail {

namespace {

constexpr std::size_t kMaxHeaderName = 64;
// Headers the service reads itself: never identity headers.
constexpr std::array<std::string_view, 7> kReservedHeaders = {
    "authorization", "host",       "content-length", "transfer-encoding",
    "expect",        "connection", "last-event-id"};

std::string lower(std::string_view text) {
  std::string out(text);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

// A dotted IPv4 address: four decimal parts of 0..255 without leading zeros.
bool parse_ipv4(std::string_view text, std::array<std::uint8_t, 4>& out) {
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
    unsigned value = 0;
    for (const char c : part) {
      if (c < '0' || c > '9') {
        return false;
      }
      value = (value * 10U) + static_cast<unsigned>(c - '0');
    }
    if (value > 255) {
      return false;
    }
    out.at(parts) = static_cast<std::uint8_t>(value);
    at = end + 1;
  }
  return parts == 4;
}

// 1..4 hex digits.
bool parse_hex_group(std::string_view group, std::uint16_t& out) {
  if (group.empty() || group.size() > 4) {
    return false;
  }
  unsigned value = 0;
  for (const char c : group) {
    const auto byte = static_cast<unsigned char>(c);
    if (std::isxdigit(byte) == 0) {
      return false;
    }
    const int digit = std::isdigit(byte) != 0 ? c - '0' : (std::tolower(byte) - 'a') + 10;
    value = (value << 4U) | static_cast<unsigned>(digit);
  }
  out = static_cast<std::uint16_t>(value);
  return true;
}

// Colon-separated groups of 1..4 hex digits; the last may be a dotted IPv4 address (two
// groups) when `v4_last`. An empty `text` has no groups.
bool parse_groups(std::string_view text, bool v4_last, std::vector<std::uint16_t>& groups) {
  if (text.empty()) {
    return true;
  }
  for (std::size_t at = 0;;) {
    const std::size_t end = text.find(':', at);
    const std::string_view group =
        text.substr(at, end == std::string_view::npos ? std::string_view::npos : end - at);
    if (end == std::string_view::npos && v4_last && group.find('.') != std::string_view::npos) {
      std::array<std::uint8_t, 4> v4{};
      if (!parse_ipv4(group, v4)) {
        return false;
      }
      groups.push_back(static_cast<std::uint16_t>((v4[0] << 8U) | v4[1]));
      groups.push_back(static_cast<std::uint16_t>((v4[2] << 8U) | v4[3]));
      return true;
    }
    std::uint16_t value = 0;
    if (!parse_hex_group(group, value)) {
      return false;
    }
    groups.push_back(value);
    if (end == std::string_view::npos) {
      return true;
    }
    at = end + 1;
  }
}

// An IPv6 address in text form (RFC 4291 section 2.2, "::" once, an IPv4 tail allowed).
bool parse_ipv6(std::string_view text, IpAddress& out) {
  std::vector<std::uint16_t> head;
  std::vector<std::uint16_t> tail;
  const std::size_t gap = text.find("::");
  if (gap == std::string_view::npos) {
    if (!parse_groups(text, true, head) || head.size() != 8) {
      return false;
    }
  } else {
    if (text.find("::", gap + 1) != std::string_view::npos ||
        !parse_groups(text.substr(0, gap), false, head) ||
        !parse_groups(text.substr(gap + 2), true, tail) || head.size() + tail.size() > 7) {
      return false;
    }
  }
  out = {};
  std::size_t at = 0;
  const auto put = [&out, &at](std::uint16_t group) {
    out.at(at++) = static_cast<std::uint8_t>(group >> 8U);
    out.at(at++) = static_cast<std::uint8_t>(group & 0xFFU);
  };
  for (const std::uint16_t group : head) {
    put(group);
  }
  at = 16 - (tail.size() * 2);
  for (const std::uint16_t group : tail) {
    put(group);
  }
  return true;
}

}  // namespace

bool parse_ip_address(std::string_view text, IpAddress& out, bool& v4) {
  std::array<std::uint8_t, 4> four{};
  if (parse_ipv4(text, four)) {
    // IPv4 as the IPv4-mapped IPv6 address ::ffff:a.b.c.d, so a v4 peer seen through a
    // dual-stack socket matches the same entries.
    out = {};
    out[10] = 0xFF;
    out[11] = 0xFF;
    std::copy(four.begin(), four.end(), out.begin() + 12);
    v4 = true;
    return true;
  }
  v4 = false;
  return parse_ipv6(text, out);
}

Result<IpNetwork> parse_ip_network(const std::string& text) {
  const auto bad = [&text](const std::string& why) {
    return invalid_argument_error("gateway address '" + text + "': " + why +
                                  " (expected an IPv4 or IPv6 address, or a CIDR block such as "
                                  "10.0.0.0/8 or fd00::/8; no host names)");
  };
  const std::size_t slash = text.find('/');
  IpNetwork network;
  bool v4 = false;
  if (!parse_ip_address(std::string_view(text).substr(0, slash), network.address, v4)) {
    return bad("not a numeric address");
  }
  const unsigned bits = v4 ? 32 : 128;
  unsigned prefix = bits;
  if (slash != std::string::npos) {
    const std::string digits = text.substr(slash + 1);
    if (digits.empty() || digits.size() > 3 ||
        digits.find_first_not_of("0123456789") != std::string::npos ||
        (digits.size() > 1 && digits.front() == '0')) {
      return bad("the prefix length is not a number");
    }
    prefix = static_cast<unsigned>(std::stoul(digits));
    if (prefix > bits) {
      return bad("the prefix length is above " + std::to_string(bits));
    }
  }
  network.prefix = v4 ? prefix + 96U : prefix;
  // No address bits beyond the prefix: "10.0.0.1/8" is a typo, not a network.
  for (unsigned bit = network.prefix; bit < 128; ++bit) {
    if ((network.address.at(bit / 8) & (0x80U >> (bit % 8))) != 0) {
      return bad("address bits are set beyond the /" + std::to_string(prefix) + " prefix");
    }
  }
  return network;
}

bool network_contains(const IpNetwork& network, const IpAddress& address) noexcept {
  for (unsigned bit = 0; bit < network.prefix; ++bit) {
    const unsigned mask = 0x80U >> (bit % 8);
    if ((network.address[bit / 8] & mask) != (address[bit / 8] & mask)) {
      return false;
    }
  }
  return true;
}

Result<std::vector<IpNetwork>> gateway_networks(const GatewayOptions& options) {
  FE_RETURN_IF_ERROR(check_gateway_options(options));
  std::vector<IpNetwork> out;
  for (const std::string& address : options.addresses) {
    FE_ASSIGN_OR_RETURN(IpNetwork network, parse_ip_network(address));
    out.push_back(network);
  }
  return out;
}

bool peer_in(std::string_view peer, const std::vector<IpNetwork>& networks) {
  std::string host;
  std::uint16_t port = 0;
  if (!fe::detail::split_endpoint(std::string(peer), true, host, port).ok()) {
    return false;
  }
  IpAddress address{};
  bool v4 = false;
  if (!parse_ip_address(host, address, v4)) {
    return false;
  }
  return std::any_of(networks.begin(), networks.end(), [&address](const IpNetwork& network) {
    return network_contains(network, address);
  });
}

bool valid_identity_name(std::string_view name) noexcept {
  if (name.empty() || name.size() > kMaxIdentityName) {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
           c == '_' || c == '-' || c == '@' || c == '+' || c == ':' || c == '/';
  });
}

Status split_identity_groups(std::string_view value, std::vector<std::string>& groups) {
  groups.clear();
  const auto trim = [](std::string_view text) {
    const std::size_t first = text.find_first_not_of(" \t");
    if (first == std::string_view::npos) {
      return std::string_view();
    }
    return text.substr(first, text.find_last_not_of(" \t") - first + 1);
  };
  if (trim(value).empty()) {
    return {};
  }
  std::set<std::string> seen;
  for (std::size_t at = 0; at <= value.size();) {
    std::size_t end = value.find(',', at);
    if (end == std::string_view::npos) {
      end = value.size();
    }
    const std::string_view group = trim(value.substr(at, end - at));
    if (group.empty()) {
      return invalid_argument_error("an empty group in the list");
    }
    if (!valid_identity_name(group)) {
      return invalid_argument_error(
          "a group name that is too long or has characters other than "
          "letters, digits and . _ - @ + : /");
    }
    if (seen.insert(std::string(group)).second) {
      if (groups.size() == kMaxIdentityGroups) {
        return invalid_argument_error("more than " + std::to_string(kMaxIdentityGroups) +
                                      " groups");
      }
      groups.emplace_back(group);
    }
    at = end + 1;
  }
  return {};
}

namespace {

Status check_header_name(const std::string& name, std::string_view what) {
  const bool token = !name.empty() && name.size() <= kMaxHeaderName &&
                     std::all_of(name.begin(), name.end(), [](char c) {
                       return std::isalnum(static_cast<unsigned char>(c)) != 0 ||
                              std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
                     });
  if (!token) {
    return invalid_argument_error("gateway " + std::string(what) + " '" + name +
                                  "' is not an HTTP header name");
  }
  if (std::find(kReservedHeaders.begin(), kReservedHeaders.end(), lower(name)) !=
      kReservedHeaders.end()) {
    return invalid_argument_error("gateway " + std::string(what) + " '" + name +
                                  "' is a header the service reads itself");
  }
  return {};
}

}  // namespace

}  // namespace detail

namespace {

Status check_grant_entry(const GatewayGrant& entry, const std::string& where) {
  if (entry.user.empty() == entry.group.empty()) {
    return invalid_argument_error(where + R"(: name exactly one of "user" and "group")");
  }
  if (!entry.user.empty() && entry.user != "*" && !detail::valid_identity_name(entry.user)) {
    return invalid_argument_error(where + ": bad user name '" + entry.user + "'");
  }
  if (!entry.group.empty() && !detail::valid_identity_name(entry.group)) {
    return invalid_argument_error(where + ": bad group name '" + entry.group + "'");
  }
  if (entry.grant.permissions.empty()) {
    return invalid_argument_error(where + ": grants no permission");
  }
  const bool known = std::all_of(entry.grant.permissions.begin(), entry.grant.permissions.end(),
                                 [](Permission permission) {
                                   return static_cast<std::size_t>(permission) < kPermissionCount;
                                 });
  if (!known) {
    return invalid_argument_error(where + ": unknown permission");
  }
  for (const ResourcePattern& pattern : entry.grant.resources) {
    const std::size_t star = pattern.name.find('*');
    if (static_cast<std::size_t>(pattern.kind) >= kResourceKindCount || pattern.name.empty() ||
        (star != std::string::npos && star != pattern.name.size() - 1)) {
      return invalid_argument_error(where + ": resource '" + pattern.name +
                                    "' must be a name, a prefix ending in '*', or '*'");
    }
  }
  return {};
}

}  // namespace

Status check_gateway_options(const GatewayOptions& options) {
  for (const std::string& address : options.addresses) {
    FE_RETURN_IF_ERROR(detail::parse_ip_network(address).status());
  }
  FE_RETURN_IF_ERROR(detail::check_header_name(options.user_header, "userHeader"));
  FE_RETURN_IF_ERROR(detail::check_header_name(options.groups_header, "groupsHeader"));
  if (detail::lower(options.user_header) == detail::lower(options.groups_header)) {
    return invalid_argument_error("gateway userHeader and groupsHeader must differ");
  }
  for (std::size_t i = 0; i < options.grants.size(); ++i) {
    FE_RETURN_IF_ERROR(
        check_grant_entry(options.grants[i], "gateway grants[" + std::to_string(i) + "]"));
  }
  return {};
}

namespace {

using text::JsonValue;

Status check_members(const JsonValue& object, std::initializer_list<std::string_view> allowed,
                     const std::string& where) {
  if (!object.is_object()) {
    return invalid_argument_error(where + ": must be an object");
  }
  for (const auto& [key, value] : object.members()) {
    if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) {
      std::string message = where;
      message += ": unknown member \"" + key + "\"";
      return invalid_argument_error(message);
    }
  }
  return {};
}

Result<std::string> string_member(const JsonValue& object, std::string_view key,
                                  const std::string& where) {
  const JsonValue* value = object.find(key);
  if (value == nullptr) {
    return std::string();
  }
  if (!value->is_string()) {
    return invalid_argument_error(where + ": \"" + std::string(key) + "\" must be a string");
  }
  return value->as_string();
}

// A grant's "role" (its permissions) or "permissions" into `grant`.
Status parse_permissions(const JsonValue& entry, const std::string& where, Grant& grant) {
  const JsonValue* role = entry.find("role");
  const JsonValue* permissions = entry.find("permissions");
  if ((role == nullptr) == (permissions == nullptr)) {
    return invalid_argument_error(where + R"(: name exactly one of "role" and "permissions")");
  }
  if (role != nullptr) {
    if (!role->is_string()) {
      return invalid_argument_error(where + R"(: "role" must be a string)");
    }
    FE_ASSIGN_OR_RETURN(const Role parsed, parse_role(role->as_string()));
    for (std::size_t p = 0; p < kPermissionCount; ++p) {
      if (role_allows(parsed, static_cast<Permission>(p))) {
        grant.permissions.push_back(static_cast<Permission>(p));
      }
    }
    return {};
  }
  if (!permissions->is_array()) {
    return invalid_argument_error(where + R"(: "permissions" must be an array of names)");
  }
  for (const JsonValue& item : permissions->items()) {
    if (!item.is_string()) {
      return invalid_argument_error(where + R"(: "permissions" must be an array of names)");
    }
    FE_ASSIGN_OR_RETURN(const Permission permission, parse_permission(item.as_string()));
    grant.permissions.push_back(permission);
  }
  return {};
}

// A grant's "resources" (optional; not empty when given) into `grant`.
Status parse_resources(const JsonValue& entry, const std::string& where, Grant& grant) {
  const JsonValue* resources = entry.find("resources");
  if (resources == nullptr) {
    return {};
  }
  if (!resources->is_array() || resources->items().empty()) {
    return invalid_argument_error(
        where + R"(: "resources" must be a non-empty array (leave it out for every resource))");
  }
  for (std::size_t i = 0; i < resources->items().size(); ++i) {
    const JsonValue& item = resources->items()[i];
    const std::string at = where + ".resources[" + std::to_string(i) + "]";
    FE_RETURN_IF_ERROR(check_members(item, {"kind", "name"}, at));
    FE_ASSIGN_OR_RETURN(const std::string kind, string_member(item, "kind", at));
    ResourcePattern pattern;
    FE_ASSIGN_OR_RETURN(pattern.kind, parse_resource_kind(kind));
    FE_ASSIGN_OR_RETURN(pattern.name, string_member(item, "name", at));
    grant.resources.push_back(std::move(pattern));
  }
  return {};
}

Result<GatewayGrant> parse_grant_entry(const JsonValue& item, const std::string& where) {
  FE_RETURN_IF_ERROR(
      check_members(item, {"user", "group", "role", "permissions", "resources"}, where));
  GatewayGrant entry;
  FE_ASSIGN_OR_RETURN(entry.user, string_member(item, "user", where));
  FE_ASSIGN_OR_RETURN(entry.group, string_member(item, "group", where));
  FE_RETURN_IF_ERROR(parse_permissions(item, where, entry.grant));
  FE_RETURN_IF_ERROR(parse_resources(item, where, entry.grant));
  return entry;
}

}  // namespace

Result<GatewayOptions> parse_gateway_options(std::string_view json) {
  FE_ASSIGN_OR_RETURN(const JsonValue document, text::parse_json(json));
  FE_RETURN_IF_ERROR(
      check_members(document, {"addresses", "userHeader", "groupsHeader", "grants"}, "gateway"));
  GatewayOptions options;
  const JsonValue* addresses = document.find("addresses");
  const bool strings = addresses != nullptr && addresses->is_array() &&
                       std::all_of(addresses->items().begin(), addresses->items().end(),
                                   [](const JsonValue& address) { return address.is_string(); });
  if (!strings) {
    return invalid_argument_error(R"(gateway: "addresses" must be an array of addresses)");
  }
  for (const JsonValue& address : addresses->items()) {
    options.addresses.push_back(address.as_string());
  }
  for (const auto& [key, out] :
       {std::pair<std::string_view, std::string*>{"userHeader", &options.user_header},
        {"groupsHeader", &options.groups_header}}) {
    if (document.find(key) != nullptr) {
      FE_ASSIGN_OR_RETURN(*out, string_member(document, key, "gateway"));
    }
  }
  const JsonValue* grants = document.find("grants");
  if (grants != nullptr && !grants->is_array()) {
    return invalid_argument_error(R"(gateway: "grants" must be an array)");
  }
  for (std::size_t i = 0; grants != nullptr && i < grants->items().size(); ++i) {
    FE_ASSIGN_OR_RETURN(
        GatewayGrant entry,
        parse_grant_entry(grants->items()[i], "gateway grants[" + std::to_string(i) + "]"));
    options.grants.push_back(std::move(entry));
  }
  FE_RETURN_IF_ERROR(check_gateway_options(options));
  return options;
}

const GatewayOptions& ControlPlane::gateway_options() const noexcept {
  return core_->options_.gateway;
}

bool ControlPlane::trusted_gateway(std::string_view peer) const {
  return detail::peer_in(peer, core_->gateway_networks_);
}

namespace {

// The values of every header named `name` (any case; `headers` has lowercase names).
std::vector<const std::string*> header_values(
    const std::vector<std::pair<std::string, std::string>>& headers, const std::string& name) {
  const std::string wanted = detail::lower(name);
  std::vector<const std::string*> out;
  for (const auto& [key, value] : headers) {
    if (key == wanted) {
      out.push_back(&value);
    }
  }
  return out;
}

// The grants of the entries that name `user`, "*" or one of `groups`.
std::vector<Grant> grants_of(const std::vector<GatewayGrant>& entries, const std::string& user,
                             const std::vector<std::string>& groups) {
  std::vector<Grant> out;
  for (const GatewayGrant& entry : entries) {
    const bool by_user = !entry.user.empty() && (entry.user == "*" || entry.user == user);
    const bool by_group = !entry.group.empty() &&
                          std::find(groups.begin(), groups.end(), entry.group) != groups.end();
    if (by_user || by_group) {
      out.push_back(entry.grant);
    }
  }
  return out;
}

}  // namespace

GatewayAuthentication ControlPlane::authenticate_gateway(
    std::string_view peer, const std::vector<std::pair<std::string, std::string>>& headers) {
  const GatewayOptions& options = core_->options_.gateway;
  const std::vector<const std::string*> users = header_values(headers, options.user_header);
  const std::vector<const std::string*> group_lists = header_values(headers, options.groups_header);
  GatewayAuthentication out;
  const bool gateway = detail::peer_in(peer, core_->gateway_networks_);
  if (!gateway && users.empty() && group_lists.empty()) {
    return out;  // NotGateway: the token decides.
  }
  // Recorded in the audit as far as the assertion is valid.
  Principal asserted{"(unauthenticated)", Role::ReadOnly};
  asserted.gateway = std::string(peer);
  if (users.size() == 1 && detail::valid_identity_name(*users.front())) {
    asserted.name = *users.front();
  }
  std::vector<std::string> groups;
  const Status split = group_lists.size() == 1
                           ? detail::split_identity_groups(*group_lists.front(), groups)
                           : Status();
  if (split.ok()) {
    asserted.groups = groups;
  }
  const auto refuse = [&](GatewayVerdict verdict, std::string reason) {
    out.verdict = verdict;
    out.reason = std::move(reason);
    (void)core_->audit(asserted, AuditClass::Access, "authenticate", std::string(peer),
                       Status(StatusCode::PermissionDenied, out.reason));
    return out;
  };
  if (!gateway) {
    // Never ignored: a request that asserts an identity from elsewhere is a spoofing attempt
    // or a misconfigured gateway, and both should be seen.
    return refuse(GatewayVerdict::Refused,
                  "identity headers (" + options.user_header + ", " + options.groups_header +
                      ") from " + std::string(peer) + ", which is not a trusted gateway");
  }
  if (users.size() > 1 || group_lists.size() > 1) {
    return refuse(GatewayVerdict::Refused,
                  "duplicate " + (users.size() > 1 ? options.user_header : options.groups_header) +
                      " header");
  }
  if (users.empty() || users.front()->empty()) {
    return refuse(GatewayVerdict::Unauthenticated, "the gateway sent no " + options.user_header);
  }
  if (!detail::valid_identity_name(*users.front())) {
    return refuse(GatewayVerdict::Refused,
                  options.user_header + " is longer than " + std::to_string(kMaxIdentityName) +
                      " characters or has characters other than letters, digits and . _ - @ "
                      "+ : /");
  }
  if (!split.ok()) {
    return refuse(GatewayVerdict::Refused, options.groups_header + ": " + split.message());
  }
  Principal principal = asserted;
  principal.grants = grants_of(options.grants, principal.name, groups);
  if (principal.grants.empty()) {
    return refuse(GatewayVerdict::Refused,
                  "gateway user '" + principal.name + "' maps to no grant");
  }
  out.verdict = GatewayVerdict::Accepted;
  out.principal = std::move(principal);
  return out;
}

}  // namespace fe::control
