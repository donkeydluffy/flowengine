// fe_service's engine manager: manifest, peer polling and forwarding (service/engines.h).
#include "service/engines.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/service/service.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "internal/endpoint.h"
#include "platform/socket.h"
#include "service/http.h"

namespace fe::service {

namespace {

using text::JsonValue;

// Rejects members of `object` other than `allowed`.
Status check_members(const JsonValue& object, std::initializer_list<std::string_view> allowed,
                     const std::string& where) {
  for (const auto& [key, value] : object.members()) {
    if (std::find(allowed.begin(), allowed.end(), key) == allowed.end()) {
      std::string message = where;
      message += ": unknown member \"" + key + "\"";
      return invalid_argument_error(message);
    }
  }
  return {};
}

Result<PeerEngine> parse_entry(const JsonValue& entry, const std::string& where) {
  if (!entry.is_object()) {
    return invalid_argument_error(where + ": must be an object");
  }
  FE_RETURN_IF_ERROR(check_members(entry, {"id", "name", "url", "token", "trustedNetwork"}, where));
  PeerEngine peer;
  for (const auto& [key, out] : {std::pair<std::string_view, std::string*>{"id", &peer.id},
                                 {"name", &peer.name},
                                 {"url", &peer.url}}) {
    const JsonValue* value = entry.find(key);
    if (value != nullptr && !value->is_string()) {
      return invalid_argument_error(where + ": \"" + std::string(key) + "\" must be a string");
    }
    if (value != nullptr) {
      *out = value->as_string();
    }
  }
  const JsonValue* token = entry.find("token");
  const JsonValue* secret = token != nullptr ? token->find("secretRef") : nullptr;
  if (token == nullptr || !token->is_object() || token->size() != 1 || secret == nullptr ||
      !secret->is_string() || secret->as_string().empty()) {
    return invalid_argument_error(
        where +
        ": \"token\" must be {\"secretRef\": \"<name>\"}; tokens are never written in "
        "plain text");
  }
  peer.token_secret = secret->as_string();
  if (const JsonValue* trusted = entry.find("trustedNetwork")) {
    if (!trusted->is_bool()) {
      return invalid_argument_error(where + ": \"trustedNetwork\" must be a boolean");
    }
    peer.trusted_network = trusted->as_bool();
  }
  return peer;
}

}  // namespace

Result<std::vector<PeerEngine>> parse_engine_manifest(std::string_view json) {
  FE_ASSIGN_OR_RETURN(const JsonValue document, text::parse_json(json));
  if (!document.is_object()) {
    return invalid_argument_error("engine manifest: must be an object");
  }
  FE_RETURN_IF_ERROR(check_members(document, {"engines"}, "engine manifest"));
  const JsonValue* engines = document.find("engines");
  if (engines == nullptr || !engines->is_array()) {
    return invalid_argument_error("engine manifest: \"engines\" must be an array");
  }
  std::vector<PeerEngine> peers;
  for (std::size_t i = 0; i < engines->items().size(); ++i) {
    FE_ASSIGN_OR_RETURN(PeerEngine peer,
                        parse_entry(engines->items()[i], "engines[" + std::to_string(i) + "]"));
    peers.push_back(std::move(peer));
  }
  // Ids and URLs as Service::start() checks them, so a bad manifest fails before tokens are
  // resolved.
  FE_RETURN_IF_ERROR(detail::check_peers(peers));
  return peers;
}

namespace detail {

namespace {

constexpr std::int64_t kReadSliceNs = 200'000'000;
constexpr std::size_t kReadBuffer = 8192;

std::int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::int64_t wall_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

// "http://<host>:<port>[/]": the host as written (brackets included) for the Host header,
// and the parts to connect to.
struct PeerAddress {
  std::string authority;
  std::string host;
  std::uint16_t port = 0;
};

Result<PeerAddress> parse_peer_url(const std::string& url) {
  constexpr std::string_view kScheme = "http://";
  if (url.compare(0, kScheme.size(), kScheme) != 0) {
    return invalid_argument_error(
        "url '" + url +
        "' must start with http:// (no TLS: put a TLS peer's gateway on a trusted network)");
  }
  std::string authority = url.substr(kScheme.size());
  if (!authority.empty() && authority.back() == '/') {
    authority.pop_back();
  }
  if (authority.find_first_of("/?#@") != std::string::npos) {
    return invalid_argument_error("url '" + url +
                                  "' must be http://<host>:<port> (no credentials, path or query)");
  }
  PeerAddress address;
  address.authority = authority;
  const Status split = fe::detail::split_endpoint(authority, false, address.host, address.port);
  if (!split.ok()) {
    return invalid_argument_error("url '" + url + "': " + split.message());
  }
  return address;
}

std::string role_of(const HttpResponse& response) {
  if (response.status != 200) {
    return {};
  }
  const Result<JsonValue> body = text::parse_json(response.body);
  const JsonValue* role = body.ok() ? body->find("role") : nullptr;
  return role != nullptr && role->is_string() ? role->as_string() : std::string();
}

// The error message of a peer's error body, or its HTTP status.
std::string error_of(const HttpResponse& response) {
  const Result<JsonValue> body = text::parse_json(response.body);
  const JsonValue* error = body.ok() ? body->find("error") : nullptr;
  const JsonValue* message = error != nullptr ? error->find("message") : nullptr;
  return message != nullptr && message->is_string()
             ? message->as_string()
             : "HTTP status " + std::to_string(response.status);
}

}  // namespace

Status check_peers(const std::vector<PeerEngine>& peers) {
  std::set<std::string> ids;
  for (const PeerEngine& peer : peers) {
    if (!valid_engine_id(peer.id) || peer.id == kLocalEngine) {
      return invalid_argument_error("engine id '" + peer.id +
                                    "' must be 1 to 64 letters, digits, '.', '_' and '-', and "
                                    "not 'local'");
    }
    if (!ids.insert(peer.id).second) {
      return invalid_argument_error("engine id '" + peer.id + "' appears twice");
    }
    FE_ASSIGN_OR_RETURN(const PeerAddress address, parse_peer_url(peer.url));
    if (!peer.trusted_network && !fe::detail::is_loopback_host(address.host)) {
      return invalid_argument_error(
          "engine '" + peer.id + "': '" + address.host +
          "' is not loopback; the token travels in plain text, so set trustedNetwork only "
          "for a trusted network");
    }
  }
  return {};
}

struct EngineManager::Peer {
  std::string id;
  std::string name;
  std::string url;
  std::string token;
  PeerAddress address;

  // Poll results, under `mutex`.
  mutable std::mutex mutex;
  // "unknown" (not polled yet), "online", "offline", "unauthorized".
  std::string status = "unknown";
  std::int64_t last_seen_ns = 0;
  std::string engine_id;
  std::string version;
  std::string role;
  std::string error;
};

namespace {

JsonValue string_or_null(const std::string& text) {
  return text.empty() ? JsonValue::null() : JsonValue::string(text);
}

}  // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the command, then its arguments.
Result<HttpResponse> EngineManager::post(const Peer& peer, std::string_view command,
                                         const std::string& body, std::int64_t timeout_ns) const {
  const PeerAddress& address = peer.address;
  const std::int64_t deadline = now_ns() + timeout_ns;
  FE_ASSIGN_OR_RETURN(const platform::TcpStream stream,
                      platform::TcpStream::connect(address.host, address.port,
                                                   std::min(limits_.poll_timeout_ns, timeout_ns)));
  std::string request = "POST /v1/";
  request += command;
  request +=
      " HTTP/1.1\r\nHost: " + address.authority + "\r\nAuthorization: Bearer " + peer.token +
      "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
      "\r\nConnection: close\r\n\r\n" + body;
  // Once bytes went out, the peer may have run the command whatever happens next.
  Result<HttpResponse> answer = exchange(stream, request, deadline);
  if (!answer.ok()) {
    return Status(answer.status().code() == StatusCode::DeadlineExceeded
                      ? StatusCode::DeadlineExceeded
                      : StatusCode::Aborted,
                  "request sent, no complete answer: " + answer.status().message());
  }
  return answer;
}

// Bounded by the deadline as a whole and by stop(), not per write or read.
Result<std::int64_t> EngineManager::slice(std::int64_t deadline) const {
  if (stopping_.load()) {
    return Status(StatusCode::Cancelled, "the service is stopping");
  }
  const std::int64_t remaining = deadline - now_ns();
  if (remaining <= 0) {
    return Status(StatusCode::DeadlineExceeded, "no answer in time");
  }
  return std::min(remaining, kReadSliceNs);
}

Status EngineManager::send(const platform::TcpStream& stream, const std::string& request,
                           std::int64_t deadline) const {
  for (std::size_t sent = 0; sent < request.size();) {
    FE_ASSIGN_OR_RETURN(const std::int64_t wait, slice(deadline));
    Result<std::size_t> wrote =
        stream.write_some(request.data() + sent, request.size() - sent, wait);
    if (!wrote.ok() && wrote.status().code() == StatusCode::DeadlineExceeded) {
      continue;
    }
    FE_RETURN_IF_ERROR(wrote.status());
    sent += *wrote;
  }
  return {};
}

Result<HttpResponse> EngineManager::exchange(const platform::TcpStream& stream,
                                             const std::string& request,
                                             std::int64_t deadline) const {
  FE_RETURN_IF_ERROR(send(stream, request, deadline));
  std::string raw;
  std::array<char, kReadBuffer> buffer{};
  for (;;) {
    FE_ASSIGN_OR_RETURN(const std::int64_t wait, slice(deadline));
    Result<std::size_t> got = stream.read_some(buffer.data(), buffer.size(), wait);
    if (!got.ok() && got.status().code() == StatusCode::DeadlineExceeded) {
      continue;
    }
    FE_RETURN_IF_ERROR(got.status());
    if (*got == 0) {
      break;
    }
    if (raw.size() + *got > limits_.max_response_bytes) {
      return Status(StatusCode::ResourceExhausted, "response over the size limit");
    }
    raw.append(buffer.data(), *got);
  }
  return parse_response(raw);
}

EngineManager::EngineManager(const std::vector<PeerEngine>& peers, Limits limits)
    : limits_(limits) {
  for (const PeerEngine& spec : peers) {
    auto peer = std::make_unique<Peer>();
    peer->id = spec.id;
    peer->name = spec.name;
    peer->url = spec.url;
    peer->token = spec.token;
    peer->address = parse_peer_url(spec.url).value();
    peers_.push_back(std::move(peer));
  }
}

EngineManager::~EngineManager() {
  stop();
}

void EngineManager::start() {
  for (const std::unique_ptr<Peer>& peer : peers_) {
    Peer* raw = peer.get();
    pollers_.emplace_back([this, raw] { poll_loop(*raw); });
  }
}

void EngineManager::stop() noexcept {
  {
    const std::scoped_lock lock(wake_mutex_);
    if (stopping_.exchange(true)) {
      return;
    }
  }
  wake_.notify_all();
  for (std::thread& poller : pollers_) {
    poller.join();
  }
}

const EngineManager::Peer* EngineManager::find(std::string_view id) const noexcept {
  for (const std::unique_ptr<Peer>& peer : peers_) {
    if (peer->id == id) {
      return peer.get();
    }
  }
  return nullptr;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the engine, then the command.
Result<HttpResponse> EngineManager::forward(std::string_view id, std::string_view command,
                                            const std::string& body,
                                            std::int64_t timeout_ns) const {
  const Peer* peer = find(id);
  if (peer == nullptr) {
    return not_found_error("unknown engine '" + std::string(id) + "'");
  }
  return post(*peer, command, body, timeout_ns);
}

void EngineManager::poll_loop(Peer& peer) {
  while (!stopping_.load()) {
    poll(peer);
    std::unique_lock lock(wake_mutex_);
    wake_.wait_for(lock, std::chrono::nanoseconds(limits_.poll_interval_ns),
                   [this] { return stopping_.load(); });
  }
}

void EngineManager::poll(Peer& peer) const {
  const Result<HttpResponse> info = post(peer, "engine.info", "{}", limits_.poll_timeout_ns);
  std::string status = "online";
  std::string error;
  std::string engine_id;
  std::string version;
  std::string role;
  if (!info.ok()) {
    status = "offline";
    error = info.status().message();
  } else if (info->status == 401) {
    status = "unauthorized";
    error = "the peer refused the manager's token";
  } else if (info->status != 200) {
    status = "offline";
    error = error_of(*info);
  } else {
    const Result<JsonValue> body = text::parse_json(info->body);
    const JsonValue* id = body.ok() ? body->find("engineId") : nullptr;
    const JsonValue* api = body.ok() ? body->find("apiVersion") : nullptr;
    engine_id = id != nullptr ? id->as_string() : std::string();
    version = api != nullptr ? api->as_string() : std::string();
    const Result<HttpResponse> session = post(peer, "session", "{}", limits_.poll_timeout_ns);
    if (session.ok()) {
      role = role_of(*session);
    }
  }
  const std::scoped_lock lock(peer.mutex);
  peer.status = std::move(status);
  peer.error = std::move(error);
  if (peer.status == "online") {
    peer.last_seen_ns = wall_ns();
    peer.engine_id = std::move(engine_id);
    peer.version = std::move(version);
    peer.role = std::move(role);
  }
}

JsonValue EngineManager::list_json() const {
  JsonValue out = JsonValue::array();
  for (const std::unique_ptr<Peer>& peer : peers_) {
    const std::scoped_lock lock(peer->mutex);
    JsonValue entry = JsonValue::object();
    entry.set("id", JsonValue::string(peer->id));
    entry.set("name", JsonValue::string(peer->name));
    entry.set("url", JsonValue::string(peer->url));
    entry.set("local", JsonValue::boolean(false));
    entry.set("engineId", string_or_null(peer->engine_id));
    entry.set("status", JsonValue::string(peer->status));
    entry.set("reachable", JsonValue::boolean(peer->status == "online"));
    entry.set("lastSeenNs", JsonValue::integer(peer->last_seen_ns));
    entry.set("version", string_or_null(peer->version));
    entry.set("role", string_or_null(peer->role));
    entry.set("error", string_or_null(peer->error));
    out.push_back(std::move(entry));
  }
  return out;
}

JsonValue EngineManager::health_json() const {
  JsonValue out = JsonValue::array();
  for (const std::unique_ptr<Peer>& peer : peers_) {
    const std::scoped_lock lock(peer->mutex);
    JsonValue entry = JsonValue::object();
    entry.set("id", JsonValue::string(peer->id));
    entry.set("status", JsonValue::string(peer->status));
    entry.set("lastSeenNs", JsonValue::integer(peer->last_seen_ns));
    entry.set("error", string_or_null(peer->error));
    out.push_back(std::move(entry));
  }
  return out;
}

}  // namespace detail

}  // namespace fe::service
