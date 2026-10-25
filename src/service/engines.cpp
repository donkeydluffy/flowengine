// fe_service's engine manager: manifest, peer polling, forwarding and the fetcher of peers'
// artifacts (service/engines.h).
#include "service/engines.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <initializer_list>
#include <memory>
#include <mutex>
#include <optional>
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

#include "internal/clock.h"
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
  // The last poll could not connect (nothing was sent), at `polled_ns` (steady clock).
  bool unreachable = false;
  std::int64_t polled_ns = 0;
};

namespace {

JsonValue string_or_null(const std::string& text) {
  return text.empty() ? JsonValue::null() : JsonValue::string(text);
}

}  // namespace

// Trusted until the next poll should have ended; the poller notices the peer's return.
Status EngineManager::check_reachable(const Peer& peer) const {
  const std::scoped_lock lock(peer.mutex);
  if (peer.unreachable &&
      now_ns() - peer.polled_ns < limits_.poll_interval_ns + limits_.poll_timeout_ns) {
    return {StatusCode::Unavailable, "offline since its last poll: " + peer.error};
  }
  return {};
}

Result<platform::TcpStream> EngineManager::connect(const Peer& peer,
                                                   std::int64_t timeout_ns) const {
  Result<platform::TcpStream> stream = platform::TcpStream::connect(
      peer.address.host, peer.address.port, std::min(limits_.poll_timeout_ns, timeout_ns));
  if (!stream.ok() && stream.status().code() != StatusCode::InvalidArgument) {
    // A connect that timed out sent nothing either.
    return Status(StatusCode::Unavailable, "cannot connect: " + stream.status().message());
  }
  return stream;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the command, then its arguments.
Result<HttpResponse> EngineManager::post(const Peer& peer, std::string_view command,
                                         const std::string& body, std::int64_t timeout_ns,
                                         const Abandoned& abandoned) const {
  const PeerAddress& address = peer.address;
  const std::int64_t deadline = now_ns() + timeout_ns;
  FE_ASSIGN_OR_RETURN(const platform::TcpStream stream, connect(peer, timeout_ns));
  std::string request = "POST /v1/";
  request += command;
  request +=
      " HTTP/1.1\r\nHost: " + address.authority + "\r\nAuthorization: Bearer " + peer.token +
      "\r\nContent-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
      "\r\nConnection: close\r\n\r\n" + body;
  // Once bytes went out, the peer may have run the command whatever happens next.
  Result<HttpResponse> answer = exchange(stream, request, deadline, abandoned);
  if (!answer.ok()) {
    return Status(answer.status().code() == StatusCode::DeadlineExceeded
                      ? StatusCode::DeadlineExceeded
                      : StatusCode::Aborted,
                  "request sent, no complete answer: " + answer.status().message());
  }
  return answer;
}

// Bounded by the deadline as a whole, by stop() and by the client, not per write or read.
Result<std::int64_t> EngineManager::slice(std::int64_t deadline, const Abandoned& abandoned) const {
  if (stopping_.load()) {
    return Status(StatusCode::Cancelled, "the service is stopping");
  }
  if (abandoned && abandoned()) {
    return Status(StatusCode::Cancelled, "the client went away");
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
                                             const std::string& request, std::int64_t deadline,
                                             const Abandoned& abandoned) const {
  FE_RETURN_IF_ERROR(send(stream, request, deadline));
  std::string raw;
  std::array<char, kReadBuffer> buffer{};
  for (;;) {
    FE_ASSIGN_OR_RETURN(const std::int64_t wait, slice(deadline, abandoned));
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
                                            const std::string& body, std::int64_t timeout_ns,
                                            const Abandoned& abandoned) const {
  const Peer* peer = find(id);
  if (peer == nullptr) {
    return not_found_error("unknown engine '" + std::string(id) + "'");
  }
  FE_RETURN_IF_ERROR(check_reachable(*peer));
  return post(*peer, command, body, timeout_ns, abandoned);
}

namespace {

// The value of `name` among `count` enumerators named by `name_of`; nullopt when none is.
template <typename E>
std::optional<E> enumerator(const JsonValue* value, std::size_t count,
                            std::string_view (*name_of)(E) noexcept) {
  for (std::size_t i = 0; value != nullptr && value->is_string() && i < count; ++i) {
    if (name_of(static_cast<E>(i)) == value->as_string()) {
      return static_cast<E>(i);
    }
  }
  return std::nullopt;
}

// An artifact as a peer's artifacts.export lists it (docs/control-api.md "Artifacts").
Result<ArtifactInfo> artifact_of(const JsonValue& json) {
  const auto text = [&json](std::string_view key) {
    const JsonValue* value = json.find(key);
    return value != nullptr && value->is_string() ? value->as_string() : std::string();
  };
  const auto number = [&json](std::string_view key) -> std::uint64_t {
    const JsonValue* value = json.find(key);
    return value != nullptr && value->is_integer() ? value->as_uint() : 0;
  };
  ArtifactInfo info;
  info.id = number("id");
  info.name = text("name");
  info.type = text("type");
  info.schema_version = static_cast<std::uint32_t>(number("schemaVersion"));
  info.run_id = number("runId");
  info.attempt = static_cast<std::uint32_t>(number("attempt"));
  info.producer_node = text("producer");
  info.size = number("size");
  info.checksum = number("checksum");
  info.sha256 = text("sha256");
  info.config_epoch = number("configEpoch");
  const std::optional<PhaseKind> phase =
      enumerator(json.find("phase"), kPhaseCount, phase_kind_name);
  const std::optional<StorageDomain> storage =
      enumerator(json.find("storage"), 2, storage_domain_name);
  const std::optional<ArtifactState> state = enumerator(json.find("state"), 3, artifact_state_name);
  const JsonValue* policy = json.find("policy");
  if (info.id == 0 || !phase || !storage || !state || policy == nullptr || !policy->is_object()) {
    return Status(StatusCode::DataLoss, "the peer's export lists a malformed artifact");
  }
  info.phase = *phase;
  info.storage = *storage;
  info.state = *state;
  const JsonValue* remote = policy->find("remoteReadable");
  const JsonValue* shareable = policy->find("shareableAcrossRuns");
  info.policy.remote_readable = remote != nullptr && remote->is_bool() && remote->as_bool();
  info.policy.shareable_across_runs =
      shareable != nullptr && shareable->is_bool() && shareable->as_bool();
  return info;
}

}  // namespace

// NOLINTBEGIN(bugprone-easily-swappable-parameters): the buffer's size, then the deadline.
Result<std::size_t> EngineManager::receive(const platform::TcpStream& stream, char* data,
                                           std::size_t size, std::int64_t deadline) const {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  const std::int64_t idle_deadline = std::min(now_ns() + limits_.request_timeout_ns, deadline);
  for (;;) {
    FE_ASSIGN_OR_RETURN(const std::int64_t wait, slice(idle_deadline));
    Result<std::size_t> got = stream.read_some(data, size, wait);
    if (got.ok() || got.status().code() != StatusCode::DeadlineExceeded) {
      return got;
    }
  }
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters): the content's size, then the deadline.
Result<std::string> EngineManager::receive_head(const platform::TcpStream& stream,
                                                std::uint64_t size, std::int64_t deadline) const {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  std::string head;
  std::array<char, kReadBuffer> buffer{};
  std::size_t end = std::string::npos;
  while (end == std::string::npos) {
    FE_ASSIGN_OR_RETURN(const std::size_t got,
                        receive(stream, buffer.data(), buffer.size(), deadline));
    if (got == 0 || head.size() > kReadBuffer * 2) {
      return Status(StatusCode::DataLoss, "no complete answer head");
    }
    head.append(buffer.data(), got);
    end = head.find("\r\n\r\n");
  }
  const Result<HttpResponse> response = parse_response_head(head);
  if (!response.ok()) {
    return Status(StatusCode::DataLoss, "malformed answer: " + response.status().message());
  }
  if (response->status != 200) {
    // Its error body may not be complete: the status alone tells what happened.
    // 404: the token expired or was used, or the artifact went away since the export.
    return Status(StatusCode::Unavailable,
                  "the download was refused with HTTP status " + std::to_string(response->status));
  }
  if (response->content_length != size) {
    return Status(StatusCode::DataLoss, "the download's length differs from the artifact's");
  }
  return head.substr(end + 4);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the token's path, then the file.
Status EngineManager::download(const Peer& peer, const std::string& path, const std::string& file,
                               std::uint64_t size, std::int64_t deadline) const {
  const std::int64_t remaining = deadline - now_ns();
  if (remaining <= 0) {
    return {StatusCode::DeadlineExceeded, "no time left for the download"};
  }
  FE_ASSIGN_OR_RETURN(const platform::TcpStream stream,
                      connect(peer, std::min(limits_.request_timeout_ns, remaining)));
  const std::string request = "GET " + path + " HTTP/1.1\r\nHost: " + peer.address.authority +
                              "\r\nAuthorization: Bearer " + peer.token +
                              "\r\nConnection: close\r\n\r\n";
  FE_RETURN_IF_ERROR(
      send(stream, request, std::min(now_ns() + limits_.request_timeout_ns, deadline)));
  FE_ASSIGN_OR_RETURN(const std::string first, receive_head(stream, size, deadline));
  std::ofstream out(file, std::ios::binary | std::ios::trunc);
  std::uint64_t written = std::min<std::uint64_t>(first.size(), size);
  out.write(first.data(), static_cast<std::streamsize>(written));
  std::array<char, kReadBuffer> buffer{};
  while (out && written < size) {
    FE_ASSIGN_OR_RETURN(const std::size_t got,
                        receive(stream, buffer.data(), buffer.size(), deadline));
    if (got == 0) {
      return {StatusCode::DataLoss, "the content ended early (" + std::to_string(written) + " of " +
                                        std::to_string(size) + " bytes)"};
    }
    const auto take = static_cast<std::size_t>(std::min<std::uint64_t>(got, size - written));
    out.write(buffer.data(), static_cast<std::streamsize>(take));
    written += take;
  }
  out.close();
  return out ? Status() : internal_error("cannot write the fetched copy");
}

Result<ArtifactInfo> EngineManager::fetch_artifact(
    const ArtifactHandle& handle,
    const std::function<Result<std::string>(const ArtifactInfo&)>& destination) const {
  const Peer* peer = nullptr;
  for (const std::unique_ptr<Peer>& candidate : peers_) {
    const std::scoped_lock lock(candidate->mutex);
    if (candidate->engine_id != handle.engine) {
      continue;
    }
    if (peer != nullptr) {
      return failed_precondition_error("engines '" + peer->id + "' and '" + candidate->id +
                                       "' both have engine id '" + handle.engine + "'");
    }
    peer = candidate.get();
  }
  if (peer == nullptr) {
    return not_found_error("no peer engine of this engine manager has engine id '" + handle.engine +
                           "' (learned when a peer is reached)");
  }
  const std::string name = "engine '" + peer->id + "'";
  // The whole fetch, not only each wait: a peer that keeps sending slowly ends here too.
  const std::int64_t deadline = fe::detail::saturating_add(now_ns(), limits_.fetch_timeout_ns);
  const auto failed = [&](const Status& status) {
    if (now_ns() >= deadline) {
      return Status(StatusCode::DeadlineExceeded,
                    name + ": the fetch did not finish within " +
                        std::to_string(limits_.fetch_timeout_ns / 1'000'000) +
                        " ms: " + status.message());
    }
    return Status(status.code(), name + ": " + status.message());
  };
  const Status reachable = check_reachable(*peer);
  if (!reachable.ok()) {
    return failed(reachable);
  }
  JsonValue args = JsonValue::object();
  args.set("id", JsonValue::unsigned_integer(handle.id));
  Result<HttpResponse> answer = post(*peer, "artifacts.export", text::write_json(args),
                                     std::min(limits_.request_timeout_ns, deadline - now_ns()));
  if (!answer.ok()) {
    return failed(Status(StatusCode::Unavailable, answer.status().message()));
  }
  if (answer->status == 401) {
    return failed(Status(StatusCode::Unavailable, "it refused the manager's token"));
  }
  if (answer->status != 200) {
    return failed(response_status(*answer));
  }
  const Result<JsonValue> body = text::parse_json(answer->body);
  const JsonValue* path = body.ok() ? body->find("path") : nullptr;
  const JsonValue* listed = body.ok() ? body->find("artifact") : nullptr;
  if (path == nullptr || !path->is_string() || listed == nullptr || !listed->is_object()) {
    return failed(Status(StatusCode::DataLoss, "malformed artifacts.export answer"));
  }
  const Result<ArtifactInfo> parsed = artifact_of(*listed);
  if (!parsed.ok()) {
    return failed(parsed.status());
  }
  const ArtifactInfo& info = *parsed;
  // A cached copy (empty path) leaves the token unused: it expires with its lease.
  FE_ASSIGN_OR_RETURN(const std::string file, destination(info));
  if (!file.empty()) {
    const Status fetched = download(*peer, path->as_string(), file, info.size, deadline);
    if (!fetched.ok()) {
      return failed(fetched);
    }
  }
  return info;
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
  // Unavailable / InvalidArgument: no connection was made (forwards then fail at once).
  const bool unreachable = !info.ok() && (info.status().code() == StatusCode::Unavailable ||
                                          info.status().code() == StatusCode::InvalidArgument);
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
  peer.unreachable = unreachable;
  peer.polled_ns = now_ns();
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
