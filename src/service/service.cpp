// fe_service: HTTP/1.1 + SSE transport of the Control API (flowengine/service/service.h).
//
// Threads: one acceptor, and one thread per connection (bounded by max_connections) that
// reads one request, answers it and closes the connection, or streams events until the
// client goes away or the service stops. stop() shuts every connection's socket down, which
// ends its reads and writes, and joins the threads.
#include "flowengine/service/service.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cctype>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <list>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer_view.h"
#include "flowengine/control/commands.h"
#include "flowengine/control/control.h"
#include "flowengine/event.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "internal/endpoint.h"
#include "platform/socket.h"
#include "service/http.h"
#include "service/studio_assets.h"

namespace fe::service {

namespace detail {

namespace {

using text::JsonValue;

constexpr std::int64_t kPollSliceNs = 200'000'000;
constexpr std::size_t kReadBuffer = 8192;
constexpr int kBacklog = 64;
constexpr std::string_view kJson = "application/json";
// GET <prefix><token>: the content of an artifact (ControlPlane::download_artifact()).
constexpr std::string_view kDownloadPath = "/v1/artifacts/download/";
constexpr std::size_t kDownloadChunk = std::size_t{64} * 1024;

std::int64_t now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

std::string compact(const JsonValue& value) {
  text::JsonWriteOptions options;
  options.indent = 0;
  return text::write_json(value, options) + "\n";
}

// {"error": {"code": ..., "message": ...}} with the HTTP status of `status`.
std::string error_response(int http_status, std::string_view code, const std::string& message,
                           std::string_view extra_headers = {}) {
  JsonValue error = JsonValue::object();
  error.set("code", JsonValue::string(std::string(code)));
  error.set("message", JsonValue::string(message));
  JsonValue body = JsonValue::object();
  body.set("error", std::move(error));
  return http_response(http_status, kJson, compact(body), extra_headers);
}

std::string status_response(const Status& status) {
  return error_response(http_status(status.code()), status_code_name(status.code()),
                        status.message());
}

// The StatusCode name of an HTTP-level refusal.
std::string_view code_of(int http_status) {
  switch (http_status) {
    case 408:
      return "DeadlineExceeded";
    case 413:
    case 431:
      return "ResourceExhausted";
    case 501:
    case 505:
      return "Unimplemented";
    default:
      return "InvalidArgument";
  }
}

bool starts_with(std::string_view text, std::string_view prefix) {
  return text.substr(0, prefix.size()) == prefix;
}

bool ends_with(std::string_view text, std::string_view suffix) {
  return text.size() >= suffix.size() && text.substr(text.size() - suffix.size()) == suffix;
}

// Web Studio's response headers (PRD §18.8): scripts, styles and requests from this origin
// only (no inline script or style), no framing, no referrer.
constexpr std::string_view kStudioHeaders =
    "Content-Security-Policy: default-src 'none'; script-src 'self'; style-src 'self'; "
    "img-src 'self'; connect-src 'self'; base-uri 'none'; form-action 'none'; "
    "frame-ancestors 'none'\r\n"
    "X-Frame-Options: DENY\r\n"
    "Referrer-Policy: no-referrer\r\n"
    "Cross-Origin-Opener-Policy: same-origin\r\n"
    "Cross-Origin-Resource-Policy: same-origin\r\n";

std::string_view content_type_of(std::string_view name) {
  if (ends_with(name, ".html")) {
    return "text/html; charset=utf-8";
  }
  if (ends_with(name, ".css")) {
    return "text/css; charset=utf-8";
  }
  if (ends_with(name, ".js")) {
    return "text/javascript; charset=utf-8";
  }
  if (ends_with(name, ".svg")) {
    return "image/svg+xml";
  }
  return "application/octet-stream";
}

// The embedded file "/" or "/<name>" names exactly; nullptr otherwise. Nothing is decoded
// or normalized, so "..", "%2e" or "//" never match.
const StudioAsset* find_studio_asset(std::string_view path) {
  if (!starts_with(path, "/")) {
    return nullptr;
  }
  const std::string_view name = path == "/" ? std::string_view("index.html") : path.substr(1);
  for (const StudioAsset& asset : studio_assets()) {
    if (asset.name == name) {
      return &asset;
    }
  }
  return nullptr;
}

// Parses a decimal sequence; nullopt when `text` is not one.
std::optional<std::uint64_t> parse_sequence(const std::string& text) {
  constexpr std::size_t kMaxDigits = 19;
  if (text.empty() || text.size() > kMaxDigits ||
      !std::all_of(text.begin(), text.end(), [](char c) { return c >= '0' && c <= '9'; })) {
    return std::nullopt;
  }
  std::uint64_t value = 0;
  for (const char c : text) {
    value = (value * 10) + static_cast<std::uint64_t>(c - '0');
  }
  return value;
}

}  // namespace

class ServiceCore {
 public:
  ServiceCore(control::ControlPlane& plane, ServiceOptions options, platform::TcpListener listener)
      : plane_(plane), options_(std::move(options)), listener_(std::move(listener)) {}
  ServiceCore(const ServiceCore&) = delete;
  ServiceCore& operator=(const ServiceCore&) = delete;
  ServiceCore(ServiceCore&&) = delete;
  ServiceCore& operator=(ServiceCore&&) = delete;
  ~ServiceCore() { stop(); }

  void start() {
    acceptor_ = std::thread([this] { accept_loop(); });
  }
  std::uint16_t port() const noexcept { return listener_.port(); }
  void stop() noexcept;

 private:
  struct Connection {
    std::shared_ptr<platform::TcpStream> stream;
    std::thread thread;
    std::atomic<bool> done{false};
  };

  void accept_loop();
  // Joins finished connection threads; returns the open connections.
  std::size_t reap();
  void serve(platform::TcpStream& stream);
  // Answers `request`; `caller` is set for every path that needs authentication.
  // After a read: authenticates once the headers are in and answers Expect: 100-continue.
  // False when the connection must end (401 sent).
  struct Admission {
    bool checked = false;
    bool continued = false;
    std::optional<control::Principal> caller;
  };
  bool admit(const RequestParser& parser, platform::TcpStream& stream, Admission& admission);
  void handle(const HttpRequest& request, const std::optional<control::Principal>& caller,
              platform::TcpStream& stream);
  void send(platform::TcpStream& stream, const std::string& response) const;
  // The caller of `request` (Authorization: Bearer, or ?token= when `allow_query`); answers
  // 401 and audits when there is none.
  std::optional<control::Principal> authenticate(const HttpRequest& request,
                                                 platform::TcpStream& stream, bool allow_query);
  void studio(const HttpRequest& request, platform::TcpStream& stream);
  void command(const HttpRequest& request, const control::Principal& caller,
               const std::string& name, platform::TcpStream& stream);
  void events(const HttpRequest& request, const control::Principal& caller,
              platform::TcpStream& stream);
  // Streams the artifact a download token grants (Content-Length, then the bytes).
  void download(const control::Principal& caller, const std::string& token,
                platform::TcpStream& stream);
  // Streams `subscription` until the client or the service goes away.
  // Ends when the token stops authenticating `caller` (revoked).
  void stream_events(EventSubscription& subscription, const control::Principal& caller,
                     const std::string& token, platform::TcpStream& stream);

  control::ControlPlane& plane_;
  const ServiceOptions options_;
  platform::TcpListener listener_;
  std::atomic<bool> stopping_{false};
  std::atomic<std::size_t> event_streams_{0};
  std::mutex mutex_;
  std::list<std::unique_ptr<Connection>> connections_;
  std::thread acceptor_;
};

void ServiceCore::stop() noexcept {
  if (stopping_.exchange(true)) {
    return;
  }
  if (acceptor_.joinable()) {
    acceptor_.join();
  }
  listener_.close();
  std::list<std::unique_ptr<Connection>> connections;
  {
    const std::scoped_lock lock(mutex_);
    connections.swap(connections_);
  }
  for (const auto& connection : connections) {
    connection->stream->shutdown();
  }
  for (const auto& connection : connections) {
    connection->thread.join();
  }
}

std::size_t ServiceCore::reap() {
  std::list<std::unique_ptr<Connection>> finished;
  std::size_t open = 0;
  {
    const std::scoped_lock lock(mutex_);
    for (auto it = connections_.begin(); it != connections_.end();) {
      if ((*it)->done.load()) {
        finished.push_back(std::move(*it));
        it = connections_.erase(it);
      } else {
        ++it;
      }
    }
    open = connections_.size();
  }
  for (const auto& connection : finished) {
    connection->thread.join();
  }
  return open;
}

void ServiceCore::accept_loop() {
  while (!stopping_.load()) {
    Result<platform::TcpStream> accepted = listener_.accept(kPollSliceNs);
    const std::size_t open = reap();
    if (!accepted.ok()) {
      if (accepted.status().code() != StatusCode::DeadlineExceeded) {
        std::this_thread::sleep_for(std::chrono::nanoseconds(kPollSliceNs));
      }
      continue;
    }
    if (open >= options_.max_connections) {
      send(*accepted, error_response(503, "Unavailable", "too many connections"));
      continue;
    }
    auto connection = std::make_unique<Connection>();
    connection->stream = std::make_shared<platform::TcpStream>(std::move(accepted).value());
    Connection* raw = connection.get();
    const std::scoped_lock lock(mutex_);
    connection->thread = std::thread([this, raw] {
      serve(*raw->stream);
      raw->stream->shutdown();
      raw->done.store(true);
    });
    connections_.push_back(std::move(connection));
  }
}

void ServiceCore::send(platform::TcpStream& stream, const std::string& response) const {
  (void)stream.write_all(response.data(), response.size(), options_.request_timeout_ns);
}

void ServiceCore::serve(platform::TcpStream& stream) {
  HttpLimits limits;
  limits.max_header_bytes = options_.max_header_bytes;
  limits.max_headers = options_.max_headers;
  limits.max_body_bytes = options_.max_body_bytes;
  RequestParser parser(limits);
  const std::int64_t deadline = now_ns() + options_.request_timeout_ns;
  std::array<char, kReadBuffer> buffer{};
  Admission admission;
  while (parser.state() == RequestParser::State::NeedMore) {
    const std::int64_t remaining = deadline - now_ns();
    if (stopping_.load()) {
      return;
    }
    if (remaining <= 0) {
      send(stream, error_response(408, code_of(408), "request not received in time"));
      return;
    }
    Result<std::size_t> got =
        stream.read_some(buffer.data(), buffer.size(), std::min(remaining, kPollSliceNs));
    if (!got.ok()) {
      if (got.status().code() == StatusCode::DeadlineExceeded) {
        continue;
      }
      return;
    }
    if (*got == 0) {
      return;
    }
    parser.feed(std::string_view(buffer.data(), *got));
    if (!admit(parser, stream, admission)) {
      return;
    }
  }
  if (parser.state() == RequestParser::State::Error) {
    send(stream, error_response(parser.error_status(), code_of(parser.error_status()),
                                parser.error_message()));
    return;
  }
  handle(parser.request(), admission.caller, stream);
}

bool ServiceCore::admit(const RequestParser& parser, platform::TcpStream& stream,
                        Admission& admission) {
  if (parser.state() == RequestParser::State::Error || !parser.headers_complete()) {
    return true;
  }
  // Authenticate as soon as the headers are in: an unknown caller never gets to send a body.
  if (!admission.checked) {
    admission.checked = true;
    const std::string& path = parser.request().path;
    if (path != "/v1/health" && starts_with(path, "/v1/")) {
      admission.caller = authenticate(parser.request(), stream, path == "/v1/events");
      if (!admission.caller.has_value()) {
        return false;
      }
    }
  }
  if (parser.state() == RequestParser::State::NeedMore && parser.expects_continue() &&
      !admission.continued) {
    admission.continued = true;
    send(stream, "HTTP/1.1 100 Continue\r\n\r\n");
  }
  return true;
}

void ServiceCore::handle(const HttpRequest& request,
                         const std::optional<control::Principal>& caller,
                         platform::TcpStream& stream) {
  const std::string& path = request.path;
  if (path == "/v1/health") {
    if (request.method != "GET") {
      send(stream, error_response(405, "InvalidArgument", "use GET", "Allow: GET\r\n"));
      return;
    }
    send(stream, http_response(200, kJson, "{\"status\":\"ok\"}\n"));
    return;
  }
  if (!starts_with(path, "/v1/")) {
    studio(request, stream);
    return;
  }
  if (!caller.has_value()) {
    return;  // serve() answered 401.
  }
  if (path == "/v1/events") {
    if (request.method != "GET") {
      send(stream, error_response(405, "InvalidArgument", "use GET", "Allow: GET\r\n"));
      return;
    }
    events(request, *caller, stream);
    return;
  }
  if (starts_with(path, kDownloadPath)) {
    if (request.method != "GET") {
      send(stream, error_response(405, "InvalidArgument", "use GET", "Allow: GET\r\n"));
      return;
    }
    download(*caller, path.substr(kDownloadPath.size()), stream);
    return;
  }
  const std::string name = path.substr(4);
  if (control::find_command(name) == nullptr) {
    send(stream, error_response(404, "NotFound", "unknown command '" + name + "'"));
    return;
  }
  if (request.method != "POST") {
    send(stream, error_response(405, "InvalidArgument", "use POST", "Allow: POST\r\n"));
    return;
  }
  command(request, *caller, name, stream);
}

void ServiceCore::studio(const HttpRequest& request, platform::TcpStream& stream) {
  const StudioAsset* asset = options_.studio ? find_studio_asset(request.path) : nullptr;
  if (asset == nullptr) {
    send(stream, error_response(404, "NotFound", "no such resource"));
    return;
  }
  if (request.method != "GET") {
    send(stream, error_response(405, "InvalidArgument", "use GET", "Allow: GET\r\n"));
    return;
  }
  // NOLINTNEXTLINE(*-reinterpret-cast): the embedded bytes are the file's text.
  const std::string_view body(reinterpret_cast<const char*>(asset->data), asset->size);
  send(stream, http_response(200, content_type_of(asset->name), body, kStudioHeaders));
}

namespace {

// Authorization: Bearer <token>, else ?token= when `allow_query`; empty when neither.
std::string bearer_token(const HttpRequest& request, bool allow_query) {
  if (const std::string* header = request.header("authorization")) {
    constexpr std::size_t kScheme = 7;  // "Bearer "
    std::string scheme = header->substr(0, kScheme);
    std::transform(scheme.begin(), scheme.end(), scheme.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return scheme == "bearer " ? header->substr(kScheme) : std::string();
  }
  return allow_query ? request.query_parameter("token") : std::string();
}

}  // namespace

std::optional<control::Principal> ServiceCore::authenticate(const HttpRequest& request,
                                                            platform::TcpStream& stream,
                                                            bool allow_query) {
  const std::string token = bearer_token(request, allow_query);
  std::optional<control::Principal> caller;
  if (!token.empty()) {
    caller = plane_.authenticate(token);
  }
  if (!caller.has_value()) {
    plane_.audit_authentication_failure(
        stream.peer(), token.empty() ? "missing bearer token" : "unknown bearer token");
    send(stream, error_response(401, "Unauthenticated", "a valid bearer token is required",
                                "WWW-Authenticate: Bearer\r\n"));
  }
  return caller;
}

void ServiceCore::command(const HttpRequest& request, const control::Principal& caller,
                          const std::string& name, platform::TcpStream& stream) {
  JsonValue args;
  if (!request.body.empty()) {
    text::JsonParseOptions parse;
    parse.max_bytes = options_.max_body_bytes;
    parse.max_depth = 64;
    Result<JsonValue> parsed = text::parse_json(request.body, parse);
    if (!parsed.ok()) {
      send(stream, status_response(parsed.status()));
      return;
    }
    args = std::move(parsed).value();
  }
  const Result<JsonValue> result = control::dispatch(plane_, caller, name, args);
  send(stream, result.ok() ? http_response(200, kJson, compact(*result))
                           : status_response(result.status()));
}

void ServiceCore::download(const control::Principal& caller, const std::string& token,
                           platform::TcpStream& stream) {
  const Result<Artifact> artifact = plane_.redeem_download(caller, token, stream.peer());
  if (!artifact.ok()) {
    send(stream, status_response(artifact.status()));
    return;
  }
  const ArtifactInfo& info = artifact->info();
  std::ifstream file;
  if (info.storage == StorageDomain::File) {
    file.open(info.uri, std::ios::binary);
    if (!file) {
      // Named by id: no response carries a path.
      send(stream, status_response(Status(StatusCode::FailedPrecondition,
                                          "cannot read artifact " + std::to_string(info.id))));
      return;
    }
  }
  // Artifact names are letters, digits, '_' and '-' (ArtifactDecl); anything else is dropped.
  std::string filename;
  for (const char c : info.name) {
    if (std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_' || c == '-' || c == '.') {
      filename.push_back(c);
    }
  }
  std::string head =
      "HTTP/1.1 200 OK\r\nContent-Type: application/octet-stream\r\nContent-Length: " +
      std::to_string(info.size) + "\r\nContent-Disposition: attachment; filename=\"" +
      (filename.empty() ? std::string("artifact") : filename) + "\"\r\n";
  if (!info.sha256.empty()) {
    head += "X-Content-SHA256: " + info.sha256 + "\r\n";
  }
  head += "Cache-Control: no-store\r\nX-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\n";
  if (!stream.write_all(head.data(), head.size(), options_.request_timeout_ns).ok()) {
    return;
  }
  // A failure after the head ends the connection: the client sees fewer bytes than
  // Content-Length (and can check X-Content-SHA256).
  if (info.storage == StorageDomain::Memory) {
    const BufferView& data = artifact->data();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes as chars.
    const auto* bytes = reinterpret_cast<const char*>(data.data());
    for (std::size_t at = 0; at < data.length() && !stopping_.load(); at += kDownloadChunk) {
      const std::size_t n = std::min(kDownloadChunk, data.length() - at);
      if (!stream.write_all(bytes + at, n, options_.request_timeout_ns).ok()) {
        return;
      }
    }
    return;
  }
  std::vector<char> buffer(kDownloadChunk);
  std::uint64_t left = info.size;
  while (left > 0 && !stopping_.load()) {
    const auto n = static_cast<std::streamsize>(std::min<std::uint64_t>(left, buffer.size()));
    file.read(buffer.data(), n);
    const std::streamsize got = file.gcount();
    if (got <= 0 ||
        !stream.write_all(buffer.data(), static_cast<std::size_t>(got), options_.request_timeout_ns)
             .ok()) {
      return;
    }
    left -= static_cast<std::uint64_t>(got);
  }
}

void ServiceCore::events(const HttpRequest& request, const control::Principal& caller,
                         platform::TcpStream& stream) {
  SubscribeOptions options;
  options.capacity = options_.event_queue;
  const std::string* last_id = request.header("last-event-id");
  const std::string after = last_id != nullptr ? *last_id : request.query_parameter("after");
  if (!after.empty()) {
    const std::optional<std::uint64_t> sequence = parse_sequence(after);
    if (!sequence.has_value()) {
      send(stream, error_response(400, "InvalidArgument", "bad event sequence '" + after + "'"));
      return;
    }
    options.replay = true;
    options.replay_after = *sequence;
  }
  const std::string kinds = request.query_parameter("kinds");
  if (!kinds.empty()) {
    options.kinds = 0;
    for (std::size_t start = 0; start <= kinds.size();) {
      const std::size_t end = std::min(kinds.find(',', start), kinds.size());
      const std::string kind = kinds.substr(start, end - start);
      bool known = false;
      for (std::size_t i = 0; i < kEventKindCount; ++i) {
        if (event_kind_name(static_cast<EventKind>(i)) == kind) {
          options.kinds |= event_kind_bit(static_cast<EventKind>(i));
          known = true;
        }
      }
      if (!known) {
        send(stream, error_response(400, "InvalidArgument", "unknown event kind '" + kind + "'"));
        return;
      }
      start = end + 1;
    }
  }
  if (event_streams_.fetch_add(1) >= options_.max_event_streams) {
    event_streams_.fetch_sub(1);
    send(stream, error_response(503, "Unavailable", "too many event streams"));
    return;
  }
  Result<std::unique_ptr<EventSubscription>> subscription =
      plane_.subscribe(caller, std::move(options));
  if (!subscription.ok()) {
    send(stream, status_response(subscription.status()));
  } else {
    stream_events(**subscription, caller, bearer_token(request, true), stream);
  }
  event_streams_.fetch_sub(1);
}

void ServiceCore::stream_events(EventSubscription& subscription, const control::Principal& caller,
                                const std::string& token, platform::TcpStream& stream) {
  const std::string head =
      "HTTP/1.1 200 OK\r\nContent-Type: text/event-stream\r\nCache-Control: no-store\r\n"
      "X-Content-Type-Options: nosniff\r\nConnection: close\r\n\r\nretry: 3000\n\n";
  if (!stream.write_all(head.data(), head.size(), options_.request_timeout_ns).ok()) {
    return;
  }
  std::int64_t quiet_since = now_ns();
  while (!stopping_.load()) {
    const std::optional<control::Principal> still = plane_.authenticate(token);
    if (!still.has_value() || still->name != caller.name || still->role != caller.role) {
      return;  // The token was revoked.
    }
    Result<Event> event = subscription.poll(kPollSliceNs);
    std::string frame;
    if (event.ok() && event->kind == EventKind::Gap) {
      frame = "event: gap\ndata: " + compact(control::event_to_json(plane_, *event)) + "\n";
    } else if (event.ok()) {
      frame = "id: " + std::to_string(event->sequence) +
              "\nevent: " + std::string(event_kind_name(event->kind)) +
              "\ndata: " + compact(control::event_to_json(plane_, *event)) + "\n";
    } else if (event.status().code() != StatusCode::DeadlineExceeded) {
      return;  // The engine is gone.
    } else if (now_ns() - quiet_since >= options_.keepalive_interval_ns) {
      frame = ": keepalive\n\n";
    } else {
      continue;
    }
    if (!stream.write_all(frame.data(), frame.size(), options_.request_timeout_ns).ok()) {
      return;
    }
    quiet_since = now_ns();
  }
}

}  // namespace detail

Service::Service(std::unique_ptr<detail::ServiceCore> core) noexcept : core_(std::move(core)) {}

Service::~Service() {
  stop();
}

Result<std::unique_ptr<Service>> Service::start(control::ControlPlane& plane,
                                                ServiceOptions options) {
  if (options.max_connections == 0 || options.max_event_streams == 0 ||
      options.max_header_bytes == 0 || options.max_headers == 0 ||
      options.request_timeout_ns <= 0 || options.keepalive_interval_ns <= 0 ||
      options.event_queue == 0) {
    return invalid_argument_error("service: limits and timeouts must be positive");
  }
  if (!options.allow_remote && !fe::detail::is_loopback_host(options.host)) {
    return invalid_argument_error(
        "service: '" + options.host +
        "' is not a loopback address; remote access needs allow_remote and a trusted gateway "
        "that terminates TLS");
  }
  FE_RETURN_IF_ERROR(platform::init_sockets());
  FE_ASSIGN_OR_RETURN(platform::TcpListener listener,
                      platform::TcpListener::listen(options.host, options.port, detail::kBacklog));
  auto core = std::make_unique<detail::ServiceCore>(plane, std::move(options), std::move(listener));
  core->start();
  return std::unique_ptr<Service>(new Service(std::move(core)));
}

std::uint16_t Service::port() const noexcept {
  return core_->port();
}

void Service::stop() noexcept {
  core_->stop();
}

}  // namespace fe::service
