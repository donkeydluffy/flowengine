// Roles and permissions, tokens, secrets and the audit log (FR-SEC-001/002/004/007).
#include <algorithm>
#include <array>
#include <cctype>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <optional>
#include <random>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/control/control.h"
#include "flowengine/log.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "control/control_core.h"
#include "internal/endpoint.h"

namespace fe::control {

namespace {

constexpr std::array<std::string_view, kRoleCount> kRoleNames = {
    "read-only", "operate", "configure", "publish", "debug", "admin"};
constexpr std::array<std::string_view, kPermissionCount> kPermissionNames = {
    "read", "operate", "configure", "publish", "debug", "admin", "record"};
constexpr std::array<std::string_view, kResourceKindCount> kResourceKindNames = {
    "Graph", "Deployment", "Recording", "Artifact"};
constexpr std::array<std::string_view, kAuditClassCount> kAuditClassNames = {
    "Publish", "Rollback", "RunStart",   "RunStop", "Config",   "Operation",
    "Debug",   "Export",   "Permission", "Access",  "Artifact", "Proxy"};

constexpr unsigned bit(Permission permission) noexcept {
  return 1U << static_cast<unsigned>(permission);
}

// Permissions per role (see the header comment).
constexpr std::array<unsigned, kRoleCount> kGrants = {
    bit(Permission::Read),
    bit(Permission::Read) | bit(Permission::Operate),
    bit(Permission::Read) | bit(Permission::Operate) | bit(Permission::Configure),
    bit(Permission::Read) | bit(Permission::Operate) | bit(Permission::Configure) |
        bit(Permission::Publish),
    // The debug role keeps Record, split from Debug (E14): it authorizes what it did before.
    bit(Permission::Read) | bit(Permission::Debug) | bit(Permission::Record),
    (1U << kPermissionCount) - 1,
};

constexpr std::size_t kTokenBytes = 24;
constexpr std::string_view kRedacted = "[REDACTED]";

}  // namespace

std::string_view role_name(Role role) noexcept {
  const auto index = static_cast<std::size_t>(role);
  return index < kRoleNames.size() ? kRoleNames[index] : "unknown";
}

Result<Role> parse_role(std::string_view name) {
  for (std::size_t i = 0; i < kRoleNames.size(); ++i) {
    if (kRoleNames[i] == name) {
      return static_cast<Role>(i);
    }
  }
  return invalid_argument_error("unknown role '" + std::string(name) +
                                "' (read-only, operate, configure, publish, debug, admin)");
}

std::string_view permission_name(Permission permission) noexcept {
  const auto index = static_cast<std::size_t>(permission);
  return index < kPermissionNames.size() ? kPermissionNames[index] : "unknown";
}

Result<Permission> parse_permission(std::string_view name) {
  for (std::size_t i = 0; i < kPermissionNames.size(); ++i) {
    if (kPermissionNames[i] == name) {
      return static_cast<Permission>(i);
    }
  }
  return invalid_argument_error("unknown permission '" + std::string(name) +
                                "' (read, operate, configure, publish, debug, record, admin)");
}

bool role_allows(Role role, Permission permission) noexcept {
  const auto index = static_cast<std::size_t>(role);
  return index < kGrants.size() && (kGrants[index] & bit(permission)) != 0;
}

std::string_view resource_kind_name(ResourceKind kind) noexcept {
  const auto index = static_cast<std::size_t>(kind);
  return index < kResourceKindNames.size() ? kResourceKindNames[index] : "unknown";
}

Result<ResourceKind> parse_resource_kind(std::string_view name) {
  for (std::size_t i = 0; i < kResourceKindNames.size(); ++i) {
    if (kResourceKindNames[i] == name) {
      return static_cast<ResourceKind>(i);
    }
  }
  return invalid_argument_error("unknown resource kind '" + std::string(name) +
                                "' (Graph, Deployment, Recording, Artifact)");
}

bool resource_matches(const ResourcePattern& pattern, ResourceKind kind,
                      std::string_view name) noexcept {
  if (pattern.kind != kind || pattern.name.empty()) {
    return false;
  }
  const std::string& text = pattern.name;
  if (text.back() == '*') {
    const std::size_t prefix = text.size() - 1;
    return name.size() >= prefix &&
           std::equal(text.begin(), text.begin() + static_cast<std::ptrdiff_t>(prefix),
                      name.begin());
  }
  return std::string_view(text) == name;
}

namespace {

bool grant_has(const Grant& grant, Permission permission) noexcept {
  return std::find(grant.permissions.begin(), grant.permissions.end(), permission) !=
         grant.permissions.end();
}

}  // namespace

bool principal_allows(const Principal& caller, Permission permission, ResourceKind kind,
                      std::string_view name) noexcept {
  if (caller.grants.empty()) {
    return role_allows(caller.role, permission);
  }
  return std::any_of(caller.grants.begin(), caller.grants.end(), [&](const Grant& grant) {
    return grant_has(grant, permission) &&
           (grant.resources.empty() || std::any_of(grant.resources.begin(), grant.resources.end(),
                                                   [&](const ResourcePattern& pattern) {
                                                     return resource_matches(pattern, kind, name);
                                                   }));
  });
}

bool principal_allows(const Principal& caller, Permission permission) noexcept {
  if (caller.grants.empty()) {
    return role_allows(caller.role, permission);
  }
  return std::any_of(caller.grants.begin(), caller.grants.end(), [&](const Grant& grant) {
    return grant_has(grant, permission) && grant.resources.empty();
  });
}

bool principal_holds(const Principal& caller, Permission permission) noexcept {
  if (caller.grants.empty()) {
    return role_allows(caller.role, permission);
  }
  return std::any_of(caller.grants.begin(), caller.grants.end(),
                     [&](const Grant& grant) { return grant_has(grant, permission); });
}

std::string_view audit_class_name(AuditClass audit_class) noexcept {
  const auto index = static_cast<std::size_t>(audit_class);
  return index < kAuditClassNames.size() ? kAuditClassNames[index] : "unknown";
}

text::JsonValue audit_record_to_json(const AuditRecord& record) {
  using text::JsonValue;
  JsonValue out = JsonValue::object();
  out.set("sequence", JsonValue::unsigned_integer(record.sequence));
  out.set("wallTimeNs", JsonValue::integer(record.wall_time_ns));
  out.set("class", JsonValue::string(std::string(audit_class_name(record.audit_class))));
  out.set("action", JsonValue::string(record.action));
  out.set("principal", JsonValue::string(record.principal));
  // A caller whose grants decide (a gateway identity) has no single role.
  out.set("role", JsonValue::string(record.grants.empty() ? std::string(role_name(record.role))
                                                          : std::string("grants")));
  out.set("target", JsonValue::string(record.target));
  out.set("outcome", JsonValue::string(std::string(status_code_name(record.outcome))));
  out.set("detail", JsonValue::string(record.detail));
  out.set("grants", JsonValue::string(record.grants));
  JsonValue groups = JsonValue::array();
  for (const std::string& group : record.groups) {
    groups.push_back(JsonValue::string(group));
  }
  out.set("groups", std::move(groups));
  out.set("gateway", JsonValue::string(record.gateway));
  return out;
}

namespace detail {

std::string grants_summary(const std::vector<Grant>& grants) {
  std::string out;
  for (const Grant& grant : grants) {
    out += out.empty() ? "" : "; ";
    std::string permissions;
    for (const Permission permission : grant.permissions) {
      permissions += (permissions.empty() ? "" : ",") + std::string(permission_name(permission));
    }
    out += permissions.empty() ? "(none)" : permissions;
    std::string resources;
    for (const ResourcePattern& pattern : grant.resources) {
      resources += (resources.empty() ? " on " : ", ") +
                   std::string(resource_kind_name(pattern.kind)) + " " + pattern.name;
    }
    out += resources;
  }
  return out;
}

std::int64_t wall_ns() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

bool valid_name(std::string_view name) noexcept {
  constexpr std::size_t kMaxName = 128;
  if (name.empty() || name.size() > kMaxName || name.front() == '.') {
    return false;
  }
  return std::all_of(name.begin(), name.end(), [](char c) {
    return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_' ||
           c == '-' || c == '.';
  });
}

// ---- Remote peer allow-list ----

namespace {

std::string lower(std::string text) {
  std::transform(text.begin(), text.end(), text.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return text;
}

// An allow-list entry: the host as text (no brackets, lower case) and the port (0 = any).
struct PeerPattern {
  std::string host;
  std::uint16_t port = 0;
};

Result<PeerPattern> parse_peer_pattern(const std::string& pattern) {
  const auto bad = [&pattern]() {
    return invalid_argument_error("remote peer allow-list entry '" + pattern +
                                  "': expected <host>, <host>:<port>, [<IPv6 address>] or "
                                  "[<IPv6 address>]:<port>");
  };
  PeerPattern out;
  const bool bracketed = !pattern.empty() && pattern.front() == '[';
  const std::size_t close = pattern.rfind(']');
  const std::size_t colon = pattern.rfind(':');
  // A port follows the last ':' outside the brackets.
  if (colon != std::string::npos && (!bracketed || (close != std::string::npos && colon > close))) {
    if (!fe::detail::split_endpoint(pattern, false, out.host, out.port).ok()) {
      return bad();
    }
  } else if (bracketed) {
    if (close != pattern.size() - 1) {
      return bad();
    }
    out.host = pattern.substr(1, pattern.size() - 2);
  } else {
    out.host = pattern;
  }
  const bool odd = std::any_of(out.host.begin(), out.host.end(), [](unsigned char c) {
    return std::isspace(c) != 0 || c == '[' || c == ']' || c == '/';
  });
  if (out.host.empty() || odd) {
    return bad();
  }
  out.host = lower(std::move(out.host));
  return out;
}

}  // namespace

Status check_peer_pattern(const std::string& pattern) {
  return parse_peer_pattern(pattern).status();
}

Status remote_peer_allowed(const std::string& endpoint, const std::vector<std::string>& allowed) {
  std::string host;
  std::uint16_t port = 0;
  FE_RETURN_IF_ERROR(fe::detail::split_endpoint(endpoint, false, host, port));
  if (fe::detail::is_loopback_host(host)) {
    return {};
  }
  host = lower(std::move(host));
  for (const std::string& entry : allowed) {
    const Result<PeerPattern> pattern = parse_peer_pattern(entry);
    if (pattern.ok() && pattern->host == host && (pattern->port == 0 || pattern->port == port)) {
      return {};
    }
  }
  return {StatusCode::PermissionDenied,
          "remote peer '" + endpoint +
              "' is not loopback and not on the remote peer allow-list "
              "(flowengine-service --allow-remote-peer)"};
}

// ---- Secrets ----

void Secrets::add(std::string value) {
  if (value.size() < kMinSecretLength) {
    return;
  }
  const std::scoped_lock lock(mutex_);
  if (std::find(values_.begin(), values_.end(), value) != values_.end()) {
    return;
  }
  const auto at = std::find_if(values_.begin(), values_.end(), [&value](const std::string& other) {
    return other.size() < value.size();
  });
  values_.insert(at, std::move(value));
}

std::string Secrets::redact(std::string_view text) const {
  std::string out(text);
  const std::scoped_lock lock(mutex_);
  for (const std::string& value : values_) {
    for (std::size_t at = out.find(value); at != std::string::npos;
         at = out.find(value, at + kRedacted.size())) {
      out.replace(at, value.size(), kRedacted);
    }
  }
  return out;
}

// ---- Audit log ----

AuditLog::~AuditLog() {
  if (file_ != nullptr) {
    std::fclose(file_);  // NOLINT(cppcoreguidelines-owning-memory)
  }
}

namespace {

// The sequence of the last record of an existing audit log (0 = none), so sequences keep
// increasing across restarts.
struct AuditTail {
  // The highest sequence among the last complete lines (0 = none).
  std::uint64_t sequence = 0;
  // The file ends in a partial line (a write cut short): the next record starts a new line.
  bool torn = false;
};

AuditTail read_audit_tail(const std::string& path) {
  constexpr std::streamoff kTail = std::streamoff{64} * 1024;
  AuditTail out;
  std::ifstream in(path, std::ios::binary | std::ios::ate);
  if (!in) {
    return out;
  }
  const std::streamoff size = in.tellg();
  in.seekg(std::max<std::streamoff>(0, size - kTail));
  const std::string tail((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  out.torn = !tail.empty() && tail.back() != '\n';
  std::istringstream lines(tail);
  for (std::string line; std::getline(lines, line);) {
    const Result<text::JsonValue> record = text::parse_json(line);
    const text::JsonValue* sequence = record.ok() ? record->find("sequence") : nullptr;
    if (sequence != nullptr) {
      out.sequence = std::max(out.sequence, sequence->as_uint());
    }
  }
  return out;
}

// A line of the audit log back as the record audit_record_to_json() wrote; nullopt for a
// line that is not one (a line cut short by a crash).
std::optional<AuditRecord> audit_record_from_line(std::string_view line) {
  const Result<text::JsonValue> json = text::parse_json(line);
  const text::JsonValue* sequence = json.ok() ? json->find("sequence") : nullptr;
  if (sequence == nullptr || sequence->as_uint() == 0) {
    return std::nullopt;
  }
  const auto field = [&json](std::string_view key) {
    const text::JsonValue* value = json->find(key);
    return value != nullptr ? value->as_string() : std::string();
  };
  AuditRecord record;
  record.sequence = sequence->as_uint();
  if (const text::JsonValue* time = json->find("wallTimeNs"); time != nullptr) {
    record.wall_time_ns =
        time->as_uint() > 0 ? static_cast<std::int64_t>(time->as_uint()) : time->as_int();
  }
  const std::string audit_class = field("class");
  for (std::size_t i = 0; i < kAuditClassNames.size(); ++i) {
    if (kAuditClassNames[i] == audit_class) {
      record.audit_class = static_cast<AuditClass>(i);
    }
  }
  record.action = field("action");
  record.principal = field("principal");
  // "grants" stands for a caller whose grants decide: no role of its own.
  if (const Result<Role> role = parse_role(field("role")); role.ok()) {
    record.role = *role;
  }
  record.target = field("target");
  const std::string outcome = field("outcome");
  record.outcome = StatusCode::Unknown;
  for (auto code = static_cast<std::uint32_t>(StatusCode::Ok);
       code <= static_cast<std::uint32_t>(StatusCode::RequiresNewGraphRevision); ++code) {
    if (status_code_name(static_cast<StatusCode>(code)) == outcome) {
      record.outcome = static_cast<StatusCode>(code);
    }
  }
  record.detail = field("detail");
  record.grants = field("grants");
  if (const text::JsonValue* groups = json->find("groups"); groups != nullptr) {
    for (const text::JsonValue& group : groups->items()) {
      record.groups.push_back(group.as_string());
    }
  }
  record.gateway = field("gateway");
  return record;
}

}  // namespace

Status AuditLog::open(const std::string& path, std::size_t history) {
  const std::scoped_lock lock(mutex_);
  history_ = history;
  path_ = path;
  if (path.empty()) {
    return {};
  }
  const AuditTail tail = read_audit_tail(path);
  next_sequence_ = tail.sequence + 1;
  // NOLINTNEXTLINE(cppcoreguidelines-owning-memory): closed by the destructor.
  file_ = std::fopen(path.c_str(), "ab");
  if (file_ == nullptr) {
    return {StatusCode::Unavailable,
            "cannot open audit log '" + path + "': " + std::generic_category().message(errno)};
  }
  if (tail.torn) {
    std::fputc('\n', file_);
    std::fflush(file_);
  }
  return {};
}

void AuditLog::append(AuditRecord record, LogSink& sink) {
  const std::scoped_lock lock(mutex_);
  record.sequence = next_sequence_++;
  record.wall_time_ns = wall_ns();
  if (file_ != nullptr) {
    text::JsonWriteOptions one_line;
    one_line.indent = 0;
    const std::string line = text::write_json(audit_record_to_json(record), one_line) + "\n";
    if (std::fwrite(line.data(), 1, line.size(), file_) != line.size() || std::fflush(file_) != 0) {
      LogRecord failure;
      failure.level = LogLevel::Error;
      failure.component = "audit";
      const std::string message = "cannot write audit log '" + path_ + "'";
      failure.message = message;
      failure.code = StatusCode::DataLoss;
      sink.write(failure);
    }
  }
  if (history_ > 0) {
    if (records_.size() == history_) {
      records_.pop_front();
    }
    records_.push_back(std::move(record));
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): sequence, then count.
std::vector<AuditRecord> AuditLog::after(std::uint64_t after, std::size_t limit) const {
  const std::scoped_lock lock(mutex_);
  std::vector<AuditRecord> out;
  // Records older than those kept in memory (written before a restart, or evicted from the
  // history) are read back from the file.
  const std::uint64_t first_in_memory =
      records_.empty() ? next_sequence_ : records_.front().sequence;
  if (!path_.empty() && after + 1 < first_in_memory) {
    std::ifstream in(path_, std::ios::binary);
    for (std::string line; out.size() < limit && std::getline(in, line);) {
      std::optional<AuditRecord> record = audit_record_from_line(line);
      if (record && record->sequence > after && record->sequence < first_in_memory) {
        out.push_back(std::move(*record));
      }
    }
  }
  for (const AuditRecord& record : records_) {
    if (out.size() >= limit) {
      break;
    }
    if (record.sequence > after) {
      out.push_back(record);
    }
  }
  return out;
}

// ---- Tokens ----

namespace {

// Hex text of kTokenBytes bytes from the platform's random device.
std::string generate_token() {
  std::random_device device;
  constexpr std::string_view kHex = "0123456789abcdef";
  std::string token;
  token.reserve(kTokenBytes * 2);
  for (std::size_t i = 0; i < kTokenBytes; ++i) {
    const auto byte = static_cast<unsigned>(device() & 0xFFU);
    token.push_back(kHex[byte >> 4U]);
    token.push_back(kHex[byte & 0xFU]);
  }
  return token;
}

// Compares in time independent of where the texts differ (not of their lengths).
bool equal_constant_time(std::string_view a, std::string_view b) noexcept {
  unsigned diff = a.size() == b.size() ? 0U : 1U;
  const std::size_t n = std::min(a.size(), b.size());
  for (std::size_t i = 0; i < n; ++i) {
    diff |=
        static_cast<unsigned>(static_cast<unsigned char>(a[i]) ^ static_cast<unsigned char>(b[i]));
  }
  return diff == 0;
}

}  // namespace

std::string random_token() {
  return generate_token();
}

bool tokens_equal(std::string_view a, std::string_view b) noexcept {
  return equal_constant_time(a, b);
}

Status TokenStore::open(const std::string& path) {
  const std::scoped_lock lock(mutex_);
  path_ = path;
  if (path.empty()) {
    return {};
  }
  std::error_code error;
  if (!std::filesystem::exists(path, error)) {
    return save_locked();
  }
  std::ifstream in(path);
  if (!in) {
    return {StatusCode::Unavailable, "cannot read token file '" + path + "'"};
  }
  std::string line;
  std::size_t number = 0;
  while (std::getline(in, line)) {
    ++number;
    if (line.empty() || line.front() == '#') {
      continue;
    }
    std::istringstream fields(line);
    Entry entry;
    std::string role;
    std::string extra;
    if (!(fields >> entry.name >> role >> entry.token) || (fields >> extra) ||
        !valid_name(entry.name) || entry.token.size() < Secrets::kMinSecretLength) {
      return invalid_argument_error(path + ":" + std::to_string(number) +
                                    ": expected '<name> <role> <token>'");
    }
    FE_ASSIGN_OR_RETURN(entry.role, parse_role(role));
    entries_.push_back(std::move(entry));
  }
  return {};
}

Status TokenStore::save_locked() const {
  if (path_.empty()) {
    return {};
  }
  const std::string temporary = path_ + ".tmp";
  {
    std::ofstream out(temporary, std::ios::trunc);
    if (!out) {
      return {StatusCode::Unavailable, "cannot write token file '" + temporary + "'"};
    }
    std::error_code ignored;
    std::filesystem::permissions(
        temporary, std::filesystem::perms::owner_read | std::filesystem::perms::owner_write,
        std::filesystem::perm_options::replace, ignored);
    out << "# flowengine-service tokens: <name> <role> <token>\n";
    for (const Entry& entry : entries_) {
      out << entry.name << ' ' << role_name(entry.role) << ' ' << entry.token << '\n';
    }
    if (!out.flush()) {
      return {StatusCode::Unavailable, "cannot write token file '" + temporary + "'"};
    }
  }
  std::error_code error;
  std::filesystem::rename(temporary, path_, error);
  if (error) {
    return {StatusCode::Unavailable,
            "cannot replace token file '" + path_ + "': " + error.message()};
  }
  return {};
}

std::optional<Principal> TokenStore::authenticate(std::string_view token) const {
  const std::scoped_lock lock(mutex_);
  std::optional<Principal> found;
  // Every entry is compared, so the time does not tell which one matched.
  for (const Entry& entry : entries_) {
    if (equal_constant_time(entry.token, token) && !found.has_value()) {
      found = Principal{entry.name, entry.role};
    }
  }
  return found;
}

Result<std::string> TokenStore::create(const std::string& name, Role role) {
  if (!valid_name(name)) {
    return invalid_argument_error("bad token name '" + name + "'");
  }
  const std::scoped_lock lock(mutex_);
  for (const Entry& entry : entries_) {
    if (entry.name == name) {
      return Status(StatusCode::AlreadyExists, "a token named '" + name + "' exists");
    }
  }
  entries_.push_back(Entry{name, role, generate_token()});
  const Status saved = save_locked();
  if (!saved.ok()) {
    entries_.pop_back();
    return saved;
  }
  return entries_.back().token;
}

Status TokenStore::revoke(const std::string& name) {
  const std::scoped_lock lock(mutex_);
  const auto it = std::find_if(entries_.begin(), entries_.end(),
                               [&name](const Entry& entry) { return entry.name == name; });
  if (it == entries_.end()) {
    return not_found_error("no token named '" + name + "'");
  }
  Entry removed = std::move(*it);
  entries_.erase(it);
  const Status saved = save_locked();
  if (!saved.ok()) {
    entries_.push_back(std::move(removed));
  }
  return saved;
}

std::vector<TokenInfo> TokenStore::list() const {
  const std::scoped_lock lock(mutex_);
  std::vector<TokenInfo> out;
  out.reserve(entries_.size());
  for (const Entry& entry : entries_) {
    out.push_back(TokenInfo{entry.name, entry.role});
  }
  return out;
}

std::vector<std::string> TokenStore::values() const {
  const std::scoped_lock lock(mutex_);
  std::vector<std::string> out;
  out.reserve(entries_.size());
  for (const Entry& entry : entries_) {
    out.push_back(entry.token);
  }
  return out;
}

}  // namespace detail

Status check_remote_peer_pattern(const std::string& pattern) {
  return detail::check_peer_pattern(pattern);
}

}  // namespace fe::control
