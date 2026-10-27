// fe_service: the HTTP/1.1 parser (strictness, limits, randomized malformed input) and the
// service over loopback (authentication, permission, commands, SSE, limits, shutdown).
#include "flowengine/service/service.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <random>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/control/control.h"
#include "flowengine/engine.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "artifact_read_support.h"
#include "control_support.h"
#include "doctest/doctest.h"
#include "internal/artifact_catalog.h"
#include "internal/endpoint.h"
#include "platform/socket.h"
#include "service/http.h"

namespace {

using fe::service::detail::HttpLimits;
using fe::service::detail::RequestParser;
using State = RequestParser::State;

constexpr std::int64_t kMs = 1'000'000;
constexpr std::int64_t kSecond = 1'000 * kMs;

RequestParser parse_all(std::string_view raw, HttpLimits limits = {}) {
  RequestParser parser(limits);
  parser.feed(raw);
  return parser;
}

int error_of(std::string_view raw, HttpLimits limits = {}) {
  const RequestParser parser = parse_all(raw, limits);
  return parser.state() == State::Error ? parser.error_status() : 0;
}

// ---- Loopback client ----

// Sends `raw` to `host` and reads the whole response (the service closes every connection).
std::string round_trip_on(const std::string& host, std::uint16_t port, const std::string& raw) {
  fe::Result<fe::platform::TcpStream> stream =
      fe::platform::TcpStream::connect(host, port, 5 * kSecond);
  REQUIRE(stream.ok());
  REQUIRE(stream->write_all(raw.data(), raw.size(), 5 * kSecond).ok());
  std::string response;
  std::vector<char> buffer(4096);
  for (;;) {
    const fe::Result<std::size_t> got =
        stream->read_some(buffer.data(), buffer.size(), 10 * kSecond);
    if (!got.ok() || *got == 0) {
      break;
    }
    response.append(buffer.data(), *got);
  }
  return response;
}

std::string round_trip(std::uint16_t port, const std::string& raw) {
  return round_trip_on("127.0.0.1", port, raw);
}

int status_of(const std::string& response) {
  REQUIRE(response.size() > 12);
  return std::stoi(response.substr(9, 3));
}

std::string body_of(const std::string& response) {
  const std::size_t end = response.find("\r\n\r\n");
  REQUIRE(end != std::string::npos);
  return response.substr(end + 4);
}

std::string post(std::uint16_t port, const std::string& command, const std::string& token,
                 const std::string& body = "{}") {
  std::string raw = "POST /v1/" + command + " HTTP/1.1\r\nHost: localhost\r\n";
  if (!token.empty()) {
    raw += "Authorization: Bearer " + token + "\r\n";
  }
  raw += "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) +
         "\r\n\r\n" + body;
  return round_trip(port, raw);
}

struct Fixture {
  fe::NodeRegistry registry;
  std::unique_ptr<fe::control::ControlPlane> plane;
  std::unique_ptr<fe::service::Service> service;
  std::string admin;
  std::string viewer;

  explicit Fixture(fe::service::ServiceOptions options = {},
                   std::vector<std::string> known_secrets = {},
                   fe::control::GatewayOptions gateway = {}) {
    fe_test::register_control_types(registry);
    fe::control::ControlOptions control = fe_test::control_options(registry);
    control.known_secrets = std::move(known_secrets);
    control.gateway = std::move(gateway);
    plane = fe_test::make_control(std::move(control));
    fe_test::publish_control_documents(*plane);
    admin = *plane->create_token(fe_test::kAdmin, "root", fe::control::Role::Admin);
    viewer = *plane->create_token(fe_test::kAdmin, "viewer", fe::control::Role::ReadOnly);
    options.port = 0;
    fe::Result<std::unique_ptr<fe::service::Service>> started =
        fe::service::Service::start(*plane, std::move(options));
    INFO(started.status().to_string());
    REQUIRE(started.ok());
    service = std::move(started).value();
  }
  std::uint16_t port() const { return service->port(); }
};

}  // namespace

TEST_CASE("A well-formed request parses in any split") {
  const std::string raw =
      "POST /v1/snapshot?x=1&token=a%20b HTTP/1.1\r\nHost: localhost\r\n"
      "Authorization:  Bearer abc \r\nContent-Length: 5\r\n\r\n{\"a\":";
  for (std::size_t chunk = 1; chunk <= raw.size(); chunk += 7) {
    RequestParser parser(HttpLimits{});
    for (std::size_t at = 0; at < raw.size(); at += chunk) {
      parser.feed(std::string_view(raw).substr(at, chunk));
    }
    REQUIRE(parser.state() == State::Complete);
    const auto& request = parser.request();
    CHECK(request.method == "POST");
    CHECK(request.path == "/v1/snapshot");
    CHECK(request.query_parameter("token") == "a b");
    CHECK(request.query_parameter("x") == "1");
    CHECK(request.query_parameter("y").empty());
    REQUIRE(request.header("authorization") != nullptr);
    CHECK(*request.header("authorization") == "Bearer abc");
    CHECK(request.body == "{\"a\":");
  }
  // Bytes after the request are ignored; a body-less request completes at the blank line.
  CHECK(parse_all("GET /v1/health HTTP/1.1\r\nHost: x\r\n\r\nGARBAGE").state() == State::Complete);
  CHECK(parse_all("GET / HTTP/1.0\r\n\r\n").state() == State::Complete);
  const RequestParser waiting = parse_all(
      "POST /v1/x HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\nContent-Length: 3\r\n\r\n");
  CHECK(waiting.state() == State::NeedMore);
  CHECK(waiting.expects_continue());
}

TEST_CASE("Malformed or oversized requests are refused with the right status") {
  CHECK(error_of("GET /v1/health HTTP/1.1\nHost: x\n\n") == 400);  // bare LF
  CHECK(error_of(std::string("GET / HTTP/1.1\r\nHost: x\r\nX: a") + '\0' + "b\r\n\r\n") == 400);
  CHECK(error_of("GET / HTTP/1.1\r\nHost: x\r\nX: a\x01\r\n\r\n") == 400);
  CHECK(error_of("GET / HTTP/1.1\r\nHost: x\r\n folded\r\n\r\n") == 400);
  CHECK(error_of("GET / HTTP/1.1\r\nHost : x\r\n\r\n") == 400);
  CHECK(error_of("GET / HTTP/1.1\r\n: x\r\n\r\n") == 400);
  CHECK(error_of("get / HTTP/1.1\r\nHost: x\r\n\r\n") == 400);
  CHECK(error_of("GET  / HTTP/1.1\r\nHost: x\r\n\r\n") == 400);
  CHECK(error_of("GET http://x/ HTTP/1.1\r\nHost: x\r\n\r\n") == 400);
  CHECK(error_of("GET / HTTP/2.0\r\nHost: x\r\n\r\n") == 505);
  CHECK(error_of("GET / FTP/1.1\r\nHost: x\r\n\r\n") == 400);
  CHECK(error_of("GET / HTTP/1.1\r\n\r\n") == 400);  // no Host
  CHECK(error_of("POST / HTTP/1.1\r\nHost: x\r\nTransfer-Encoding: chunked\r\n\r\n") == 501);
  CHECK(error_of("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: -1\r\n\r\n") == 400);
  CHECK(error_of("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 1x\r\n\r\n") == 400);
  CHECK(error_of("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 99999999999999999999\r\n\r\n") ==
        400);
  CHECK(error_of("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 1\r\nContent-Length: 2\r\n\r\n") ==
        400);
  CHECK(error_of("POST / HTTP/1.1\r\nHost: x\r\nExpect: something\r\n\r\n") == 417);
  HttpLimits small;
  small.max_header_bytes = 64;
  small.max_headers = 2;
  small.max_body_bytes = 10;
  CHECK(error_of("GET / HTTP/1.1\r\nHost: x\r\nA: " + std::string(100, 'a') + "\r\n\r\n", small) ==
        431);
  CHECK(error_of("GET / HTTP/1.1\r\nHost: x\r\nA: 1\r\nB: 2\r\n\r\n", small) == 431);
  CHECK(error_of("POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 11\r\n\r\n", small) == 413);
  // A header section that never ends is cut at the limit, not buffered.
  RequestParser endless(small);
  for (int i = 0; i < 100 && endless.state() == State::NeedMore; ++i) {
    endless.feed("GET / HTTP/1.1\r\nX: aaaaaaaa");
  }
  CHECK(endless.state() == State::Error);
  CHECK(endless.error_status() == 431);
}

TEST_CASE("Randomly corrupted requests never crash the parser or exceed its limits") {
  const std::vector<std::string> seeds = {
      "POST /v1/documents.put HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer x\r\n"
      "Content-Length: 12\r\n\r\n{\"kind\":\"g\"}",
      "GET /v1/events?token=abc&after=12 HTTP/1.1\r\nHost: localhost\r\nLast-Event-ID: 7\r\n\r\n",
      "POST /v1/x HTTP/1.1\r\nHost: a\r\nExpect: 100-continue\r\nContent-Length: 2\r\n\r\n{}",
  };
  HttpLimits limits;
  limits.max_header_bytes = 256;
  limits.max_headers = 8;
  limits.max_body_bytes = 64;
  std::mt19937 random(20261012U);  // Fixed seed: reproducible in CI.
  std::size_t complete = 0;
  std::size_t errors = 0;
  for (int iteration = 0; iteration < 20000; ++iteration) {
    std::string raw = seeds[random() % seeds.size()];
    const int mutations = 1 + static_cast<int>(random() % 6);
    for (int m = 0; m < mutations && !raw.empty(); ++m) {
      const std::size_t at = random() % raw.size();
      switch (random() % 6) {
        case 0:
          raw[at] = static_cast<char>(random() % 256);
          break;
        case 1:
          raw.erase(at, 1 + random() % 8);
          break;
        case 2:
          raw.insert(at, 1 + random() % 4, static_cast<char>(random() % 256));
          break;
        case 3:
          raw.insert(at, random() % 2 == 0 ? "\r\n" : "\n");
          break;
        case 4:
          raw.insert(at, std::string(random() % 400, 'a'));
          break;
        default:
          raw.resize(at);
          break;
      }
    }
    RequestParser parser(limits);
    for (std::size_t at = 0; at < raw.size();) {
      const std::size_t chunk = 1 + random() % 64;
      parser.feed(std::string_view(raw).substr(at, chunk));
      at += chunk;
    }
    if (parser.state() == State::Complete) {
      ++complete;
      CHECK(parser.request().body.size() <= limits.max_body_bytes);
      CHECK(parser.request().headers.size() <= limits.max_headers);
    } else if (parser.state() == State::Error) {
      ++errors;
      const int status = parser.error_status();
      const bool known = status == 400 || status == 413 || status == 417 || status == 431 ||
                         status == 501 || status == 505;
      CHECK(known);
    }
  }
  CHECK(complete > 0);
  CHECK(errors > 0);
}

TEST_CASE("The service authenticates, authorizes and dispatches commands") {
  Fixture fixture;
  const std::uint16_t port = fixture.port();
  const std::string health = round_trip(port, "GET /v1/health HTTP/1.1\r\nHost: x\r\n\r\n");
  CHECK(status_of(health) == 200);
  CHECK(body_of(health) == "{\"status\":\"ok\"}\n");

  const std::string anonymous = post(port, "snapshot", "");
  CHECK(status_of(anonymous) == 401);
  CHECK(anonymous.find("WWW-Authenticate: Bearer") != std::string::npos);
  CHECK(status_of(post(port, "snapshot", "not-a-token")) == 401);

  const std::string snapshot = post(port, "snapshot", fixture.viewer);
  CHECK(status_of(snapshot) == 200);
  CHECK(body_of(snapshot).find("\"eventSequence\"") != std::string::npos);
  const std::string denied =
      post(port, "documents.publish", fixture.viewer, R"({"kind": "graph", "name": "scan"})");
  CHECK(status_of(denied) == 403);
  CHECK(body_of(denied).find("PermissionDenied") != std::string::npos);

  const std::string created =
      post(port, "deployments.create", fixture.admin, R"({"graph": "scan"})");
  REQUIRE(status_of(created) == 200);
  CHECK(body_of(created) == "{\"id\":1}\n");
  CHECK(status_of(post(port, "deployments.get", fixture.admin, R"({"id": 7})")) == 404);
  CHECK(status_of(post(port, "deployments.get", fixture.admin, R"({"id": "x"})")) == 400);
  CHECK(status_of(post(port, "deployments.get", fixture.admin, R"({"id": )")) == 400);
  CHECK(status_of(post(port, "deployments.pause", fixture.admin, R"({"id": 1})")) == 409);
  CHECK(status_of(post(port, "no.such", fixture.admin)) == 404);
  CHECK(
      status_of(round_trip(port, "GET /v1/snapshot HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer " +
                                     fixture.admin + "\r\n\r\n")) == 405);
  CHECK(status_of(round_trip(port, "GET /elsewhere HTTP/1.1\r\nHost: x\r\n\r\n")) == 404);
  CHECK(status_of(round_trip(port, "garbage\r\n\r\n")) == 400);
  CHECK(status_of(round_trip(port,
                             "POST /v1/snapshot HTTP/1.1\r\nHost: x\r\nContent-Length: "
                             "999999999999\r\n\r\n")) == 413);
  // Expect: 100-continue is answered before the body is sent.
  {
    fe::Result<fe::platform::TcpStream> stream =
        fe::platform::TcpStream::connect("127.0.0.1", port, 5 * kSecond);
    REQUIRE(stream.ok());
    const std::string head = "POST /v1/snapshot HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer " +
                             fixture.viewer +
                             "\r\nExpect: 100-continue\r\nContent-Length: 2\r\n\r\n";
    REQUIRE(stream->write_all(head.data(), head.size(), 5 * kSecond).ok());
    std::vector<char> buffer(256);
    const fe::Result<std::size_t> got =
        stream->read_some(buffer.data(), buffer.size(), 5 * kSecond);
    REQUIRE(got.ok());
    CHECK(std::string(buffer.data(), *got).rfind("HTTP/1.1 100 Continue", 0) == 0);
  }
  // Failed authentications and refusals are audited.
  const fe::Result<std::vector<fe::control::AuditRecord>> audit =
      fixture.plane->audit(fe_test::kAdmin, 0, 1000);
  REQUIRE(audit.ok());
  const auto failures = std::count_if(audit->begin(), audit->end(), [](const auto& record) {
    return record.action == "authenticate";
  });
  CHECK(failures == 2);
  for (const auto& record : *audit) {
    CHECK(record.detail.find(fixture.admin) == std::string::npos);
  }
}

namespace {

// A request with extra header lines ("Name: value\r\n"...).
std::string request_with(const std::string& method, const std::string& target,
                         const std::string& headers, const std::string& body = "") {
  std::string raw = method + " " + target + " HTTP/1.1\r\nHost: localhost\r\n" + headers;
  if (method == "POST") {
    raw +=
        "Content-Type: application/json\r\nContent-Length: " + std::to_string(body.size()) + "\r\n";
  }
  return raw + "\r\n" + body;
}

fe::control::GatewayOptions gateway_of(const std::string& json) {
  fe::Result<fe::control::GatewayOptions> options = fe::control::parse_gateway_options(json);
  INFO(options.status().to_string());
  REQUIRE(options.ok());
  return std::move(options).value();
}

}  // namespace

TEST_CASE("Identity headers from a peer that is not a trusted gateway are refused and audited") {
  // The gateway is elsewhere: loopback, where the test connects from, is not trusted.
  Fixture fixture({}, {}, gateway_of(R"({"addresses": ["10.0.0.0/8"],
                                 "grants": [{"user": "*", "role": "admin"}]})"));
  const std::uint16_t port = fixture.port();
  const std::string token = "Authorization: Bearer " + fixture.admin + "\r\n";
  // Even with a valid token: the assertion is never ignored.
  const std::string spoofed = round_trip(
      port, request_with("POST", "/v1/session", token + "X-Forwarded-User: mallory\r\n", "{}"));
  CHECK(status_of(spoofed) == 403);
  CHECK(body_of(spoofed).find("not a trusted gateway") != std::string::npos);
  CHECK(status_of(round_trip(port, request_with("POST", "/v1/snapshot",
                                                token + "x-forwarded-groups: admins\r\n", "{}"))) ==
        403);
  CHECK(status_of(round_trip(port, request_with("GET", "/v1/events",
                                                token + "X-Forwarded-User: mallory\r\n"))) == 403);
  // Paths that need no authentication refuse the assertion too.
  CHECK(status_of(round_trip(
            port, request_with("GET", "/v1/health", "X-Forwarded-User: mallory\r\n"))) == 403);
  CHECK(status_of(round_trip(port, request_with("GET", "/", "X-Forwarded-User: mallory\r\n"))) ==
        403);
  // Without identity headers the token decides, as before.
  CHECK(status_of(post(port, "session", fixture.admin)) == 200);
  CHECK(status_of(round_trip(port, "GET /v1/health HTTP/1.1\r\nHost: x\r\n\r\n")) == 200);

  const fe::Result<std::vector<fe::control::AuditRecord>> audit =
      fixture.plane->audit(fe_test::kAdmin, 0, 1000);
  REQUIRE(audit.ok());
  std::size_t refusals = 0;
  for (const fe::control::AuditRecord& record : *audit) {
    if (record.action != "authenticate") {
      continue;
    }
    ++refusals;
    CHECK(record.audit_class == fe::control::AuditClass::Access);
    CHECK(record.outcome == fe::StatusCode::PermissionDenied);
    CHECK(record.gateway.rfind("127.0.0.1:", 0) == 0);
    CHECK(record.detail.find("not a trusted gateway") != std::string::npos);
    CHECK((record.principal == "mallory" || record.principal == "(unauthenticated)"));
  }
  CHECK(refusals == 5);
  const auto mallory = std::find_if(audit->begin(), audit->end(), [](const auto& record) {
    return record.principal == "mallory";
  });
  REQUIRE(mallory != audit->end());
  const fe::text::JsonValue line = fe::control::audit_record_to_json(*mallory);
  CHECK(line.find("gateway")->as_string() == mallory->gateway);
  REQUIRE(line.find("groups") != nullptr);
}

TEST_CASE("A trusted gateway's assertion is mapped to grants; malformed assertions are refused") {
  Fixture fixture({}, {}, gateway_of(R"({
      "addresses": ["127.0.0.1"],
      "grants": [
        {"user": "alice", "role": "read-only"},
        {"group": "ops", "permissions": ["operate"],
         "resources": [{"kind": "Deployment", "name": "scan"}]}]})"));
  const std::uint16_t port = fixture.port();
  const std::string alice = "X-Forwarded-User: alice\r\nX-Forwarded-Groups: ops, viewers ,ops\r\n";
  const std::string session = round_trip(port, request_with("POST", "/v1/session", alice, "{}"));
  REQUIRE(status_of(session) == 200);
  const fe::text::JsonValue who = *fe::text::parse_json(body_of(session));
  CHECK(who.find("name")->as_string() == "alice");
  CHECK(who.find("role")->as_string() == "grants");
  CHECK(who.find("gateway")->as_string().rfind("127.0.0.1:", 0) == 0);
  REQUIRE(who.find("groups")->items().size() == 2);
  CHECK(who.find("groups")->items()[0].as_string() == "ops");
  CHECK(who.find("groups")->items()[1].as_string() == "viewers");
  CHECK(who.find("grants")->items().size() == 2);
  std::set<std::string> permissions;
  for (const fe::text::JsonValue& permission : who.find("permissions")->items()) {
    permissions.insert(permission.as_string());
  }
  CHECK(permissions == std::set<std::string>{"read", "operate"});

  // On a gateway connection the token is not consulted: no user header is unauthenticated.
  CHECK(status_of(post(port, "session", fixture.admin)) == 401);
  CHECK(status_of(round_trip(port, request_with("POST", "/v1/session",
                                                "X-Forwarded-Groups: ops\r\n", "{}"))) == 401);
  CHECK(status_of(round_trip(
            port, request_with("POST", "/v1/session", "X-Forwarded-User:\r\n", "{}"))) == 401);
  // Health checks and Web Studio need no assertion from the gateway.
  CHECK(status_of(round_trip(port, "GET /v1/health HTTP/1.1\r\nHost: x\r\n\r\n")) == 200);
  // Duplicate, oversized and malformed headers; a user that maps to no grant.
  for (const std::string& bad :
       {std::string("X-Forwarded-User: alice\r\nX-Forwarded-User: root\r\n"),
        std::string("X-Forwarded-User: alice\r\nX-Forwarded-Groups: ops\r\n"
                    "x-forwarded-groups: admins\r\n"),
        "X-Forwarded-User: " + std::string(fe::control::kMaxIdentityName + 1, 'a') + "\r\n",
        std::string("X-Forwarded-User: al ice\r\n"),
        std::string("X-Forwarded-User: alice\r\nX-Forwarded-Groups: ops,,viewers\r\n"),
        std::string("X-Forwarded-User: bob\r\n")}) {
    CAPTURE(bad);
    CHECK(status_of(round_trip(port, request_with("POST", "/v1/session", bad, "{}"))) == 403);
  }
  // The grants apply: read everywhere, operate on deployments of graph "scan" only.
  CHECK(status_of(round_trip(port, request_with("POST", "/v1/documents.publish", alice,
                                                R"({"kind": "graph", "name": "scan"})"))) == 403);
  CHECK(status_of(round_trip(port, request_with("POST", "/v1/deployments.create", alice,
                                                R"({"graph": "scan"})"))) == 403);
  REQUIRE(fixture.plane->deploy(fe_test::kAdmin, {"scan", 0, {}, {}}).ok());
  CHECK(status_of(round_trip(port, request_with("POST", "/v1/deployments.pause", alice,
                                                R"({"id": 1})"))) == 409);  // allowed, not running
  // Every audit record of the gateway user carries its groups and the gateway.
  const fe::Result<std::vector<fe::control::AuditRecord>> audit =
      fixture.plane->audit(fe_test::kAdmin, 0, 1000);
  REQUIRE(audit.ok());
  std::size_t alices = 0;
  for (const fe::control::AuditRecord& record : *audit) {
    if (record.principal != "alice" || record.action == "authenticate") {
      continue;  // refused assertions record what was valid of them
    }
    ++alices;
    CHECK(record.gateway.rfind("127.0.0.1:", 0) == 0);
    CHECK(record.groups == std::vector<std::string>{"ops", "viewers"});
    CHECK(record.grants.find("operate on Deployment scan") != std::string::npos);
    CHECK(fe::control::audit_record_to_json(record).find("role")->as_string() == "grants");
  }
  CHECK(alices >= 2);  // the refused publish and the pause

  // A gateway identity's event stream has no token to be revoked: it stays open.
  fe::Result<fe::platform::TcpStream> stream =
      fe::platform::TcpStream::connect("127.0.0.1", port, 5 * kSecond);
  REQUIRE(stream.ok());
  const std::string events = request_with("GET", "/v1/events", alice);
  REQUIRE(stream->write_all(events.data(), events.size(), 5 * kSecond).ok());
  std::string received;
  std::vector<char> buffer(1024);
  bool ended = false;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(1500);
  while (!ended && std::chrono::steady_clock::now() < deadline) {
    const fe::Result<std::size_t> got = stream->read_some(buffer.data(), buffer.size(), 200 * kMs);
    if (got.ok() && *got == 0) {
      ended = true;
    } else if (got.ok()) {
      received.append(buffer.data(), *got);
    }
  }
  CHECK(received.rfind("HTTP/1.1 200", 0) == 0);
  CHECK_FALSE(ended);
}

TEST_CASE("Gateway addresses match IPv6 peers; loopback is trusted only when listed") {
  const auto start_on = [](const std::string& addresses) {
    fe::service::ServiceOptions options;
    options.host = "::1";
    return std::make_unique<Fixture>(
        options, std::vector<std::string>{},
        gateway_of(R"({"addresses": )" + addresses +
                   R"(, "grants": [{"user": "*", "role": "read-only"}]})"));
  };
  // A host without IPv6 loopback cannot run this part.
  {
    fe::NodeRegistry registry;
    auto plane = fe_test::make_control(fe_test::control_options(registry));
    fe::service::ServiceOptions probe;
    probe.host = "::1";
    probe.port = 0;
    if (!fe::service::Service::start(*plane, probe).ok()) {
      MESSAGE("no IPv6 loopback: skipped");
      return;
    }
  }
  const std::string alice = "X-Forwarded-User: alice\r\n";
  {
    auto fixture = start_on(R"(["fd00::/8", "::1"])");
    const std::string session =
        round_trip_on("::1", fixture->port(), request_with("POST", "/v1/session", alice, "{}"));
    REQUIRE(status_of(session) == 200);
    CHECK(body_of(session).find("\"gateway\":\"[::1]:") != std::string::npos);
  }
  {
    // 127.0.0.1 is not ::1, and loopback is not implied.
    auto fixture = start_on(R"(["127.0.0.1", "::2/128"])");
    CHECK(status_of(round_trip_on("::1", fixture->port(),
                                  request_with("POST", "/v1/session", alice, "{}"))) == 403);
  }
}

TEST_CASE("Events stream over SSE and resume after a sequence") {
  Fixture fixture;
  const std::uint16_t port = fixture.port();
  fe::Result<fe::platform::TcpStream> stream =
      fe::platform::TcpStream::connect("127.0.0.1", port, 5 * kSecond);
  REQUIRE(stream.ok());
  const std::string request = "GET /v1/events?token=" + fixture.viewer +
                              "&kinds=RunStateChanged,Operation HTTP/1.1\r\nHost: x\r\n\r\n";
  REQUIRE(stream->write_all(request.data(), request.size(), 5 * kSecond).ok());
  std::string received;
  std::vector<char> buffer(4096);
  const auto read_until = [&](std::string_view needle) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (received.find(needle) == std::string::npos &&
           std::chrono::steady_clock::now() < deadline) {
      const fe::Result<std::size_t> got =
          stream->read_some(buffer.data(), buffer.size(), 200 * kMs);
      if (got.ok() && *got == 0) {
        break;
      }
      if (got.ok()) {
        received.append(buffer.data(), *got);
      }
    }
    return received.find(needle) != std::string::npos;
  };
  REQUIRE(read_until("retry: 3000"));
  CHECK(received.find("Content-Type: text/event-stream") != std::string::npos);
  const fe::Result<std::uint64_t> id = fixture.plane->deploy(fe_test::kAdmin, {"scan", 0, {}, {}});
  REQUIRE(id.ok());
  REQUIRE(fixture.plane->start(fe_test::kAdmin, *id, fe::RunMode::ContinuousStream).ok());
  REQUIRE(read_until("event: RunStateChanged"));
  CHECK(read_until("\"runState\":\"Running\""));
  REQUIRE(fixture.plane
              ->invoke_operation(fe_test::kAdmin, *id,
                                 fe::OperationRequest{"source", "reset", {}, {}, {}, {}})
              .ok());
  REQUIRE(read_until("event: Operation"));
  const std::size_t id_line = received.find("\nid: ");
  REQUIRE(id_line != std::string::npos);
  CHECK(received.find("event: Alert") == std::string::npos);  // Filtered out.

  // A second client resumes after the first event: replayed from the retained history.
  const std::string first_sequence =
      received.substr(id_line + 5, received.find('\n', id_line + 5) - id_line - 5);
  const std::string resumed = [&] {
    fe::Result<fe::platform::TcpStream> again =
        fe::platform::TcpStream::connect("127.0.0.1", port, 5 * kSecond);
    REQUIRE(again.ok());
    const std::string raw = "GET /v1/events HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer " +
                            fixture.viewer + "\r\nLast-Event-ID: " + first_sequence + "\r\n\r\n";
    REQUIRE(again->write_all(raw.data(), raw.size(), 5 * kSecond).ok());
    std::string text;
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    while (text.find("event: Operation") == std::string::npos &&
           std::chrono::steady_clock::now() < deadline) {
      const fe::Result<std::size_t> got = again->read_some(buffer.data(), buffer.size(), 200 * kMs);
      if (got.ok() && *got > 0) {
        text.append(buffer.data(), *got);
      }
    }
    return text;
  }();
  CHECK(resumed.find("event: Operation") != std::string::npos);
  CHECK(resumed.find("id: " + first_sequence + "\n") == std::string::npos);
  CHECK(status_of(round_trip(
            port, "GET /v1/events?after=x HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer " +
                      fixture.viewer + "\r\n\r\n")) == 400);
  CHECK(status_of(round_trip(
            port, "GET /v1/events?kinds=Nope HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer " +
                      fixture.viewer + "\r\n\r\n")) == 400);
  // Stopping ends open streams promptly.
  const auto before = std::chrono::steady_clock::now();
  fixture.service->stop();
  CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(5));
  REQUIRE(fixture.plane->stop(fe_test::kAdmin, *id, fe::StopRequest::immediate()).ok());
}

TEST_CASE("Connections and request time are bounded") {
  fe::service::ServiceOptions options;
  options.max_connections = 2;
  options.request_timeout_ns = 1 * kSecond;
  Fixture fixture(options);
  const std::uint16_t port = fixture.port();
  std::vector<fe::platform::TcpStream> idle;
  for (int i = 0; i < 2; ++i) {
    fe::Result<fe::platform::TcpStream> stream =
        fe::platform::TcpStream::connect("127.0.0.1", port, 5 * kSecond);
    REQUIRE(stream.ok());
    idle.push_back(std::move(stream).value());
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  CHECK(status_of(round_trip(port, "GET /v1/health HTTP/1.1\r\nHost: x\r\n\r\n")) == 503);
  // The idle connections time out with 408 and free their slots.
  std::vector<char> buffer(512);
  const fe::Result<std::size_t> got = idle[0].read_some(buffer.data(), buffer.size(), 5 * kSecond);
  REQUIRE(got.ok());
  CHECK(std::string(buffer.data(), *got).rfind("HTTP/1.1 408", 0) == 0);
  std::this_thread::sleep_for(std::chrono::milliseconds(500));
  CHECK(status_of(round_trip(port, "GET /v1/health HTTP/1.1\r\nHost: x\r\n\r\n")) == 200);
}

TEST_CASE("Only loopback addresses are served unless remote access is allowed") {
  fe::NodeRegistry registry;
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  fe::service::ServiceOptions options;
  options.host = "0.0.0.0";
  options.port = 0;
  CHECK(fe::service::Service::start(*plane, options).status().code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(fe::detail::is_loopback_host("127.0.0.1"));
  CHECK(fe::detail::is_loopback_host("127.8.9.10"));
  CHECK(fe::detail::is_loopback_host("::1"));
  CHECK(fe::detail::is_loopback_host("localhost"));
  CHECK_FALSE(fe::detail::is_loopback_host("10.0.0.1"));
  CHECK_FALSE(fe::detail::is_loopback_host("0.0.0.0"));
  for (const char* other :
       {"127.0.0.1.", "127.0.0", "127.00.0.1", "127.0.0.256", "127.a.0.1", "gpu-host", "::2", ""}) {
    CAPTURE(other);
    CHECK_FALSE(fe::detail::is_loopback_host(other));
  }
  options.max_connections = 0;
  options.host = "127.0.0.1";
  CHECK(fe::service::Service::start(*plane, options).status().code() ==
        fe::StatusCode::InvalidArgument);
}

TEST_CASE("Unauthenticated bodies are refused before 100 Continue, revoked streams end") {
  Fixture fixture;
  const std::uint16_t port = fixture.port();
  const std::string refused =
      round_trip(port,
                 "POST /v1/snapshot HTTP/1.1\r\nHost: x\r\nExpect: 100-continue\r\n"
                 "Content-Length: 1000000\r\n\r\n");
  CHECK(refused.rfind("HTTP/1.1 401", 0) == 0);

  fe::Result<fe::platform::TcpStream> stream =
      fe::platform::TcpStream::connect("127.0.0.1", port, 5 * kSecond);
  REQUIRE(stream.ok());
  const std::string request =
      "GET /v1/events HTTP/1.1\r\nHost: x\r\nAuthorization: Bearer " + fixture.viewer + "\r\n\r\n";
  REQUIRE(stream->write_all(request.data(), request.size(), 5 * kSecond).ok());
  std::string received;
  std::vector<char> buffer(1024);
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  bool revoked = false;
  bool ended = false;
  while (!ended && std::chrono::steady_clock::now() < deadline) {
    const fe::Result<std::size_t> got = stream->read_some(buffer.data(), buffer.size(), 200 * kMs);
    if (got.ok() && *got == 0) {
      ended = true;
    } else if (got.ok()) {
      received.append(buffer.data(), *got);
    }
    if (!revoked && received.find("retry: 3000") != std::string::npos) {
      REQUIRE(fixture.plane->revoke_token(fe_test::kAdmin, "viewer").ok());
      revoked = true;
    }
  }
  CHECK(revoked);
  CHECK(ended);
}

namespace {

std::string get(std::uint16_t port, const std::string& target) {
  return round_trip(port, "GET " + target + " HTTP/1.1\r\nHost: localhost\r\n\r\n");
}

// The value of response header `name` (as the service writes it), empty when absent.
std::string header_of(const std::string& response, const std::string& name) {
  const std::size_t end = response.find("\r\n\r\n");
  const std::size_t at = response.find("\r\n" + name + ": ");
  if (at == std::string::npos || at > end) {
    return {};
  }
  const std::size_t start = at + name.size() + 4;
  return response.substr(start, response.find("\r\n", start) - start);
}

}  // namespace

TEST_CASE("Web Studio is served from the embedded files only, with security headers") {
  Fixture fixture;
  const std::uint16_t port = fixture.port();
  const std::vector<std::pair<std::string, std::string>> files = {
      {"/", "text/html; charset=utf-8"},
      {"/index.html", "text/html; charset=utf-8"},
      {"/studio.css", "text/css; charset=utf-8"},
      {"/studio.js", "text/javascript; charset=utf-8"},
  };
  for (const auto& file : files) {
    const std::string& target = file.first;
    const std::string& type = file.second;
    INFO(target);
    // No token: the page signs in itself.
    const std::string response = get(port, target);
    REQUIRE(status_of(response) == 200);
    CHECK(header_of(response, "Content-Type") == type);
    CHECK(header_of(response, "X-Content-Type-Options") == "nosniff");
    CHECK(header_of(response, "X-Frame-Options") == "DENY");
    CHECK(header_of(response, "Referrer-Policy") == "no-referrer");
    const std::string policy = header_of(response, "Content-Security-Policy");
    CHECK(policy.find("default-src 'none'") != std::string::npos);
    CHECK(policy.find("script-src 'self'") != std::string::npos);
    CHECK(policy.find("frame-ancestors 'none'") != std::string::npos);
    CHECK(policy.find("unsafe") == std::string::npos);
    CHECK(std::to_string(body_of(response).size()) == header_of(response, "Content-Length"));
  }
  CHECK(body_of(get(port, "/")) == body_of(get(port, "/index.html")));
  CHECK(body_of(get(port, "/")).find("studio.js") != std::string::npos);
  // The boundary legend sets `display: flex`; without this rule its `hidden` attribute is
  // ignored and the legend shows on graphs without boundaries.
  CHECK(body_of(get(port, "/studio.css")).find(".legend[hidden] { display: none; }") !=
        std::string::npos);

  // Only the embedded names: nothing is decoded, normalized or read from disk.
  for (const char* target :
       {"/../tokens", "/..%2ftokens", "/%2e%2e/%2e%2e/etc/passwd", "//etc/passwd", "/./index.html",
        "/index.html/", "/index.html/../studio.js", "/studio.js%00", "/STUDIO.JS",
        "/web/studio/index.html", "/tokens", "/audit.jsonl", "/repository/", "/.git/config",
        "/index.html%20", "/%69ndex.html"}) {
    INFO(target);
    CHECK(status_of(get(port, target)) == 404);
  }
  // Paths under /v1/ stay API paths (authenticated), never files.
  CHECK(status_of(get(port, "/v1/../index.html")) == 401);
  const std::string posted =
      round_trip(port, "POST / HTTP/1.1\r\nHost: x\r\nContent-Length: 0\r\n\r\n");
  CHECK(status_of(posted) == 405);
  CHECK(header_of(posted, "Allow") == "GET");

  fe::service::ServiceOptions off;
  off.studio = false;
  Fixture without(off);
  CHECK(status_of(get(without.port(), "/")) == 404);
  CHECK(status_of(get(without.port(), "/studio.js")) == 404);
}

#ifdef FE_HAVE_DEBUG
TEST_CASE("Debug commands work over HTTP and their stops stream as Debug events") {
  Fixture fixture;
  const std::uint16_t port = fixture.port();
  const std::string debugger =
      *fixture.plane->create_token(fe_test::kAdmin, "debugger", fe::control::Role::Debug);
  fe::Result<fe::platform::TcpStream> stream =
      fe::platform::TcpStream::connect("127.0.0.1", port, 5 * kSecond);
  REQUIRE(stream.ok());
  const std::string request =
      "GET /v1/events?token=" + fixture.viewer + "&kinds=Debug HTTP/1.1\r\nHost: x\r\n\r\n";
  REQUIRE(stream->write_all(request.data(), request.size(), 5 * kSecond).ok());
  std::string received;
  std::vector<char> buffer(4096);
  const auto read_until = [&](std::string_view needle) {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(20);
    while (received.find(needle) == std::string::npos &&
           std::chrono::steady_clock::now() < deadline) {
      const fe::Result<std::size_t> got =
          stream->read_some(buffer.data(), buffer.size(), 200 * kMs);
      if (got.ok() && *got == 0) {
        break;
      }
      if (got.ok()) {
        received.append(buffer.data(), *got);
      }
    }
    return received.find(needle) != std::string::npos;
  };
  REQUIRE(read_until("retry: 3000"));

  REQUIRE(status_of(post(port, "deployments.create", fixture.admin, R"({"graph": "scan"})")) ==
          200);
  CHECK(status_of(post(port, "debug.open", fixture.viewer, R"({"deployment": 1})")) == 403);
  REQUIRE(status_of(post(port, "debug.open", debugger, R"({"deployment": 1})")) == 200);
  const std::string added = post(
      port, "debug.break", debugger,
      R"({"deployment": 1, "kind": "Edge", "edge": "source.out->sink.in", "condition": "frame == 2"})");
  REQUIRE(status_of(added) == 200);
  const std::string bad = post(port, "debug.break", debugger,
                               R"({"deployment": 1, "kind": "Edge", "edge": "source.out->sink.in",
                                   "condition": "frame =="})");
  CHECK(status_of(bad) == 400);
  CHECK(body_of(bad).find("offset") != std::string::npos);
  REQUIRE(status_of(post(port, "deployments.start", fixture.admin, R"({"id": 1})")) == 200);
  REQUIRE(read_until("event: Debug"));
  REQUIRE(read_until("\"action\":\"Stopped\""));
  CHECK(read_until("\"action\":\"Tainted\""));
  const std::string waited =
      post(port, "debug.wait", debugger, R"({"deployment": 1, "timeoutNs": 1000000000})");
  REQUIRE(status_of(waited) == 200);
  CHECK(body_of(waited).find("\"point\":\"EdgePush\"") != std::string::npos);
  const std::string inspected = post(port, "debug.inspect", debugger, R"({"deployment": 1})");
  REQUIRE(status_of(inspected) == 200);
  CHECK(body_of(inspected).find("\"frame\":2") != std::string::npos);
  REQUIRE(status_of(post(port, "debug.resume", debugger, R"({"deployment": 1})")) == 200);
  CHECK(read_until("\"action\":\"Resumed\""));
  REQUIRE(status_of(post(port, "debug.close", debugger, R"({"deployment": 1})")) == 200);
  REQUIRE(status_of(post(port, "deployments.stop", fixture.admin,
                         R"({"id": 1, "mode": "Immediate"})")) == 200);
}
#else

TEST_CASE("FE_WITH_DEBUG=OFF: debug.open over HTTP is refused as not implemented") {
  Fixture fixture;
  const std::uint16_t port = fixture.port();
  const std::string debugger =
      *fixture.plane->create_token(fe_test::kAdmin, "debugger", fe::control::Role::Debug);
  REQUIRE(status_of(post(port, "deployments.create", fixture.admin, R"({"graph": "scan"})")) ==
          200);
  const std::string opened = post(port, "debug.open", debugger, R"({"deployment": 1})");
  CHECK(status_of(opened) == 501);
  CHECK(body_of(opened).find("FE_WITH_DEBUG=OFF") != std::string::npos);
}
#endif

namespace {

// 64-bit FNV-1a, the catalog's checksum of file artifacts.
std::string fnv_hex(const std::string& text) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (const char c : text) {
    hash ^= static_cast<unsigned char>(c);
    hash *= 1099511628211ULL;
  }
  std::ostringstream out;
  out << std::hex << hash;
  return out.str();
}

std::string get_with(std::uint16_t port, const std::string& target, const std::string& token) {
  std::string raw = "GET " + target + " HTTP/1.1\r\nHost: localhost\r\n";
  if (!token.empty()) {
    raw += "Authorization: Bearer " + token + "\r\n";
  }
  return round_trip(port, raw + "\r\n");
}

std::string json_string(const std::string& body, const char* key) {
  const fe::Result<fe::text::JsonValue> parsed = fe::text::parse_json(body);
  REQUIRE(parsed.ok());
  const fe::text::JsonValue* value = parsed->find(key);
  REQUIRE(value != nullptr);
  return value->as_string();
}

}  // namespace

TEST_CASE("Artifact downloads: a single-use token that expires, is revoked by deletion, audited") {
  // A persistent catalog as an engine writes it: artifact 3 is a file of several chunks.
  std::error_code error;
  const std::filesystem::path root =
      std::filesystem::temp_directory_path() /
      ("fe-service-download-" +
       std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
  std::filesystem::create_directories(root / "artifacts" / "run-7" / "main", error);
  REQUIRE_FALSE(error);
  std::string content(200'000, '\0');
  for (std::size_t i = 0; i < content.size(); ++i) {
    content[i] = static_cast<char>(i % 253);
  }
  {
    std::ofstream file(root / "artifacts" / "run-7" / "main" / "model", std::ios::binary);
    file << content;
    std::ofstream index(root / "artifacts" / ".catalog", std::ios::binary);
    index << "flowengine-artifact-catalog 1 next_id=4\n"
          << "id=3 name=model type=acme.model schema=1 run=7 phase=Main storage=File "
             "path=run-7/main/model size="
          << content.size() << " fnv=" << fnv_hex(content) << "\n";
  }
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.repository_directory = (root / "repository").string();
  options.audit_log = (root / "audit.jsonl").string();
  options.engine.artifact_directory = (root / "artifacts").string();
  options.engine.persist_artifact_catalog = true;
  auto plane = fe_test::make_control(std::move(options));
  const std::string debugger =
      *plane->create_token(fe_test::kAdmin, "debugger", fe::control::Role::Debug);
  const std::string operate =
      *plane->create_token(fe_test::kAdmin, "operator", fe::control::Role::Operate);
  const std::string admin = *plane->create_token(fe_test::kAdmin, "root", fe::control::Role::Admin);
  fe::service::ServiceOptions service_options;
  service_options.port = 0;
  auto service = fe::service::Service::start(*plane, std::move(service_options));
  REQUIRE(service.ok());
  const std::uint16_t port = (*service)->port();
  std::vector<std::string> responses;
  const auto issue = [&](const std::string& body) {
    const std::string response = post(port, "artifacts.download", debugger, body);
    responses.push_back(response);
    INFO(response);
    REQUIRE(status_of(response) == 200);
    return json_string(body_of(response), "path");
  };

  // Data export needs the debug permission.
  CHECK(status_of(post(port, "artifacts.download", operate, R"({"id": 3})")) == 403);
  const std::string issued = post(port, "artifacts.download", debugger, R"({"id": 3})");
  responses.push_back(issued);
  REQUIRE(status_of(issued) == 200);
  const fe::Result<fe::text::JsonValue> parsed = fe::text::parse_json(body_of(issued));
  REQUIRE(parsed.ok());
  const std::string path = parsed->find("path")->as_string();
  const std::string token = parsed->find("token")->as_string();
  CHECK(path == "/v1/artifacts/download/" + token);
  CHECK(parsed->find("expiresInNs")->as_int() == fe::control::kDefaultDownloadTtlNs);
  const std::string handle = parsed->find("artifact")->find("handle")->as_string();
  CHECK(handle.rfind("artifact://", 0) == 0);
  CHECK(handle.substr(handle.size() - 2) == "/3");

  // The token is the download's credential, the bearer token the caller's: both are needed.
  const std::string anonymous = get_with(port, path, "");
  responses.push_back(anonymous);
  CHECK(status_of(anonymous) == 401);
  const std::string other = get_with(port, path, admin);
  responses.push_back(other);
  CHECK(status_of(other) == 404);
  const std::string fetched = get_with(port, path, debugger);
  responses.push_back(fetched);
  REQUIRE(status_of(fetched) == 200);
  CHECK(header_of(fetched, "Content-Type") == "application/octet-stream");
  CHECK(header_of(fetched, "Content-Length") == std::to_string(content.size()));
  CHECK(header_of(fetched, "Content-Disposition") == "attachment; filename=\"model\"");
  CHECK(header_of(fetched, "Cache-Control") == "no-store");
  CHECK(body_of(fetched) == content);
  // Single use.
  const std::string again = get_with(port, path, debugger);
  responses.push_back(again);
  CHECK(status_of(again) == 404);
  CHECK(status_of(post(port, "artifacts.download", debugger, R"({"id": 3, "ttlNs": 0})")) == 400);
  CHECK(status_of(post(port, "artifacts.download", debugger, R"({"id": 99})")) == 404);

  // Expired.
  const std::string brief = issue(R"({"id": 3, "ttlNs": 1000000})");
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  const std::string expired = get_with(port, brief, debugger);
  responses.push_back(expired);
  CHECK(status_of(expired) == 404);

  // Revoked when the artifact is deleted.
  const std::string pending = issue(R"({"id": 3})");
  REQUIRE(status_of(post(port, "artifacts.delete", operate, R"({"id": 3})")) == 200);
  const std::string revoked = get_with(port, pending, debugger);
  responses.push_back(revoked);
  CHECK(status_of(revoked) == 404);

  // No response carries the artifact directory.
  for (const std::string& response : responses) {
    INFO(response.substr(0, 300));
    CHECK(response.find(root.string()) == std::string::npos);
    CHECK(response.find(root.generic_string()) == std::string::npos);
  }
  // Audited as data export, issues and fetches with their outcome; tokens stay out of it.
  std::multiset<std::string> actions;
  const std::vector<fe::control::AuditRecord> records =
      plane->audit(fe_test::kAdmin, 0, 1000).value();
  for (const fe::control::AuditRecord& record : records) {
    CHECK(record.detail.find(token) == std::string::npos);
    CHECK(record.target.find(token) == std::string::npos);
    CHECK(record.detail.find(root.string()) == std::string::npos);
    if (record.audit_class == fe::control::AuditClass::Export) {
      actions.insert(record.action + " " + std::string(fe::status_code_name(record.outcome)));
    }
  }
  CHECK(actions == std::multiset<std::string>{
                       "artifacts.download Ok", "artifacts.download Ok", "artifacts.download Ok",
                       "artifacts.download InvalidArgument", "artifacts.download NotFound",
                       "artifacts.fetch Ok", "artifacts.fetch NotFound", "artifacts.fetch NotFound",
                       "artifacts.fetch NotFound", "artifacts.fetch NotFound"});
  (*service)->stop();
  service->reset();
  plane.reset();
  std::filesystem::remove_all(root, error);
}

// ---- Engine manager (ServiceOptions::manage) ----

namespace {

fe::text::JsonValue json_of(const std::string& response) {
  fe::Result<fe::text::JsonValue> parsed = fe::text::parse_json(body_of(response));
  INFO(response);
  REQUIRE(parsed.ok());
  return std::move(parsed).value();
}

// The engines.list entry `id` of the manager on `port`.
fe::text::JsonValue engine_entry(std::uint16_t port, const std::string& token,
                                 const std::string& id) {
  const fe::text::JsonValue list = json_of(post(port, "engines.list", token));
  for (const fe::text::JsonValue& entry : list.find("engines")->items()) {
    if (entry.find("id")->as_string() == id) {
      return entry;
    }
  }
  return {};
}

// Waits until the manager reports engine `id` with `status`.
bool wait_status(std::uint16_t port, const std::string& token, const std::string& id,
                 const std::string& status) {
  for (int attempt = 0; attempt < 200; ++attempt) {
    const fe::text::JsonValue entry = engine_entry(port, token, id);
    if (entry.find("status") != nullptr && entry.find("status")->as_string() == status) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  }
  return false;
}

std::string engine_id_of(std::uint16_t port, const std::string& token) {
  return json_of(post(port, "engine.info", token)).find("engineId")->as_string();
}

}  // namespace

TEST_CASE("Engine manifests take SecretRef tokens and loopback or trusted http peers") {
  const fe::Result<std::vector<fe::service::PeerEngine>> parsed =
      fe::service::parse_engine_manifest(R"({"engines": [
        {"id": "b", "name": "Line B", "url": "http://127.0.0.1:8411/",
         "token": {"secretRef": "peers/b"}},
        {"id": "c", "url": "http://10.0.0.7:8410", "token": {"secretRef": "peers/c"},
         "trustedNetwork": true}]})");
  INFO(parsed.status().to_string());
  REQUIRE(parsed.ok());
  REQUIRE(parsed->size() == 2);
  CHECK((*parsed)[0].id == "b");
  CHECK((*parsed)[0].name == "Line B");
  CHECK((*parsed)[0].token_secret == "peers/b");
  CHECK((*parsed)[0].token.empty());
  CHECK((*parsed)[1].trusted_network);
  CHECK(fe::service::parse_engine_manifest(R"({"engines": []})").ok());

  const auto refused = [](const std::string& entry, const std::string& message) {
    const fe::Result<std::vector<fe::service::PeerEngine>> result =
        fe::service::parse_engine_manifest(R"({"engines": [)" + entry + "]}");
    INFO(entry);
    INFO(result.status().to_string());
    REQUIRE_FALSE(result.ok());
    CHECK(result.status().code() == fe::StatusCode::InvalidArgument);
    CHECK(result.status().message().find(message) != std::string::npos);
  };
  refused(R"({"id": "b", "url": "http://127.0.0.1:1", "token": "plain"})", "plain text");
  refused(R"({"id": "b", "url": "http://127.0.0.1:1"})", "secretRef");
  refused(R"({"id": "b", "url": "http://127.0.0.1:1", "token": {"secretRef": "x"}, "x": 1})",
          "unknown member \"x\"");
  refused(R"({"id": "local", "url": "http://127.0.0.1:1", "token": {"secretRef": "x"}})",
          "not 'local'");
  refused(R"({"id": "a b", "url": "http://127.0.0.1:1", "token": {"secretRef": "x"}})",
          "engine id");
  refused(R"({"id": "b", "url": "https://127.0.0.1:1", "token": {"secretRef": "x"}})", "TLS");
  refused(R"({"id": "b", "url": "http://u:p@127.0.0.1:1", "token": {"secretRef": "x"}})",
          "credentials");
  refused(R"({"id": "b", "url": "http://127.0.0.1:1/api", "token": {"secretRef": "x"}})", "path");
  refused(R"({"id": "b", "url": "http://127.0.0.1", "token": {"secretRef": "x"}})", "url");
  refused(R"({"id": "b", "url": "http://10.0.0.7:1", "token": {"secretRef": "x"}})",
          "trustedNetwork");
  refused(R"({"id": "b", "url": "http://127.0.0.1:1", "token": {"secretRef": "x"}},
             {"id": "b", "url": "http://127.0.0.1:2", "token": {"secretRef": "y"}})",
          "twice");
  CHECK_FALSE(fe::service::parse_engine_manifest(R"({"peers": []})").ok());

  // Service::start() checks the peers too, and needs their tokens.
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  const std::unique_ptr<fe::control::ControlPlane> plane =
      fe_test::make_control(fe_test::control_options(registry));
  fe::service::ServiceOptions options;
  options.port = 0;
  options.manage = true;
  options.peers = *parsed;
  CHECK(fe::service::Service::start(*plane, options).status().code() ==
        fe::StatusCode::InvalidArgument);
  options.peers = {(*parsed)[0]};
  options.peers[0].token = "abcd\r\nX-Injected: 1";
  CHECK(fe::service::Service::start(*plane, options).status().code() ==
        fe::StatusCode::InvalidArgument);
}

TEST_CASE("HTTP responses of peer services parse with their Content-Length") {
  using fe::service::detail::parse_response;
  const fe::Result<fe::service::detail::HttpResponse> ok = parse_response(
      "HTTP/1.1 409 Conflict\r\nContent-Type: application/json\r\nContent-Length: 4\r\n\r\n"
      "{}\n\nextra");
  REQUIRE(ok.ok());
  CHECK(ok->status == 409);
  CHECK(*ok->header("content-type") == "application/json");
  CHECK(ok->body == "{}\n\n");
  CHECK(parse_response("HTTP/1.1 200 OK\r\n\r\nall").value().body == "all");
  CHECK_FALSE(parse_response("HTTP/1.1 200 OK\r\nContent-Length: 9\r\n\r\nshort").ok());
  CHECK_FALSE(parse_response("HTTP/1.1 200 OK\r\nContent-Length: x\r\n\r\n").ok());
  CHECK_FALSE(parse_response("HTTP/1.1 200 OK\r\nTransfer-Encoding: chunked\r\n\r\n").ok());
  CHECK_FALSE(parse_response("SSH-2.0\r\n\r\n").ok());
  // A lone LF or CR would let a peer add header lines to the manager's response.
  CHECK_FALSE(parse_response("HTTP/1.1 200 OK\r\nContent-Type: a\nSet-Cookie: x\r\n\r\n").ok());
  CHECK_FALSE(parse_response("HTTP/1.1 200 OK\r\nContent-Type: a\rX: y\r\n\r\n").ok());
  CHECK_FALSE(parse_response("HTTP/1.1 200 OK\r\n").ok());
}

TEST_CASE("Without manage, engines.* and the engine member do not exist") {
  Fixture fixture;
  CHECK(status_of(post(fixture.port(), "engines.list", fixture.admin)) == 404);
  CHECK(status_of(post(fixture.port(), "engines.health", fixture.admin)) == 404);
  const std::string engine =
      post(fixture.port(), "deployments.list", fixture.admin, R"({"engine": "local"})");
  CHECK(status_of(engine) == 400);
  CHECK(body_of(engine).find("engine") != std::string::npos);
}

TEST_CASE("An engine manager lists, polls and forwards commands to peer services") {
  Fixture b;
  Fixture c;
  const std::string b_token =
      *b.plane->create_token(fe_test::kAdmin, "manager", fe::control::Role::Publish);
  const std::string c_token =
      *c.plane->create_token(fe_test::kAdmin, "manager", fe::control::Role::Admin);
  fe::service::ServiceOptions options;
  options.manage = true;
  options.peer_poll_interval_ns = 50 * kMs;
  options.peer_poll_timeout_ns = 2 * kSecond;
  const auto peer = [](const std::string& id, std::uint16_t port, const std::string& token) {
    fe::service::PeerEngine engine;
    engine.id = id;
    engine.name = "Line " + id;
    engine.url = "http://127.0.0.1:" + std::to_string(port);
    engine.token = token;
    return engine;
  };
  options.peers = {peer("b", b.port(), b_token), peer("c", c.port(), c_token)};
  Fixture manager(options, {b_token, c_token});
  const std::uint16_t port = manager.port();
  std::vector<std::string> responses;
  const auto call = [&](const std::string& command, const std::string& token,
                        const std::string& body = "{}") {
    responses.push_back(post(port, command, token, body));
    return responses.back();
  };

  REQUIRE(wait_status(port, manager.admin, "b", "online"));
  REQUIRE(wait_status(port, manager.admin, "c", "online"));
  const std::string listed = call("engines.list", manager.viewer);
  REQUIRE(status_of(listed) == 200);
  const fe::text::JsonValue engines = *json_of(listed).find("engines");
  REQUIRE(engines.size() == 3);
  const fe::text::JsonValue& local = engines.items()[0];
  CHECK(local.find("id")->as_string() == "local");
  CHECK(local.find("local")->as_bool());
  CHECK(local.find("engineId")->as_string() == engine_id_of(port, manager.admin));
  CHECK(local.find("role")->as_string() == "read-only");
  const fe::text::JsonValue& listed_b = engines.items()[1];
  CHECK(listed_b.find("id")->as_string() == "b");
  CHECK(listed_b.find("name")->as_string() == "Line b");
  CHECK(listed_b.find("url")->as_string() == "http://127.0.0.1:" + std::to_string(b.port()));
  CHECK(listed_b.find("engineId")->as_string() == engine_id_of(b.port(), b.admin));
  CHECK(listed_b.find("engineId")->as_string() != local.find("engineId")->as_string());
  CHECK(listed_b.find("reachable")->as_bool());
  CHECK(listed_b.find("lastSeenNs")->as_int() > 0);
  CHECK_FALSE(listed_b.find("version")->as_string().empty());
  CHECK(listed_b.find("role")->as_string() == "publish");
  CHECK(engines.items()[2].find("role")->as_string() == "admin");
  const fe::text::JsonValue health = json_of(call("engines.health", manager.viewer));
  CHECK(health.find("status")->as_string() == "ok");
  CHECK(health.find("online")->as_uint() == 3);
  CHECK(status_of(call("engines.list", manager.viewer, R"({"x": 1})")) == 400);
  CHECK(status_of(call("engines.list", "")) == 401);

  // Deploy, start and stop on b through the manager; the manager's engine is untouched.
  const std::string created =
      call("deployments.create", manager.admin, R"({"engine": "b", "graph": "scan"})");
  REQUIRE(status_of(created) == 200);
  CHECK(body_of(created) == "{\"id\":1}\n");
  CHECK(json_of(post(b.port(), "deployments.list", b.admin)).size() == 1);
  CHECK(json_of(call("deployments.list", manager.admin)).size() == 0);
  CHECK(json_of(call("deployments.list", manager.admin, R"({"engine": "local"})")).size() == 0);
  CHECK(json_of(call("deployments.list", manager.admin, R"({"engine": "b"})")).size() == 1);
  REQUIRE(status_of(call("deployments.start", manager.admin, R"({"engine": "b", "id": 1})")) ==
          200);
  REQUIRE(status_of(call("deployments.stop", manager.admin,
                         R"({"engine": "b", "id": 1, "mode": "Immediate"})")) == 200);
  // The peer's own errors come back as they are.
  const std::string missing = call("deployments.get", manager.admin, R"({"engine": "b", "id": 9})");
  CHECK(status_of(missing) == 404);
  CHECK(body_of(missing).find("NotFound") != std::string::npos);
  // The manager checks the caller's permission first; the peer checks the manager's token.
  CHECK(status_of(call("deployments.create", manager.viewer,
                       R"({"engine": "b", "graph": "scan"})")) == 403);
  CHECK(status_of(call("tokens.create", manager.admin,
                       R"({"engine": "c", "name": "x", "role": "admin"})")) == 400);
  CHECK(status_of(call("artifacts.download", manager.admin, R"({"engine": "b", "id": 1})")) == 400);
  CHECK(status_of(call("deployments.list", manager.admin, R"({"engine": "z"})")) == 404);
  CHECK(status_of(call("deployments.list", manager.admin, R"({"engine": 7})")) == 400);
  CHECK(status_of(round_trip(port,
                             "GET /v1/events?engine=b HTTP/1.1\r\nHost: x\r\n"
                             "Authorization: Bearer " +
                                 manager.admin + "\r\n\r\n")) == 501);
  CHECK(json_of(post(b.port(), "deployments.list", b.admin)).size() == 1);

  // c goes away: marked offline, b unaffected, calls to c answered 502.
  c.service->stop();
  REQUIRE(wait_status(port, manager.admin, "c", "offline"));
  CHECK(engine_entry(port, manager.admin, "b").find("status")->as_string() == "online");
  const fe::text::JsonValue degraded = json_of(call("engines.health", manager.viewer));
  CHECK(degraded.find("status")->as_string() == "degraded");
  CHECK(degraded.find("online")->as_uint() == 2);
  const std::string unreachable =
      call("deployments.create", manager.admin, R"({"engine": "c", "graph": "scan"})");
  CHECK(status_of(unreachable) == 502);
  CHECK(body_of(unreachable).find("\"code\":\"Unavailable\"") != std::string::npos);
  CHECK(body_of(unreachable).find("engine 'c'") != std::string::npos);
  CHECK(status_of(call("deployments.list", manager.admin, R"({"engine": "b"})")) == 200);

  // b revokes the manager's token: "unauthorized", and 502 rather than the peer's 401.
  REQUIRE(b.plane->revoke_token(fe_test::kAdmin, "manager").ok());
  REQUIRE(wait_status(port, manager.admin, "b", "unauthorized"));
  const std::string refused = call("deployments.list", manager.admin, R"({"engine": "b"})");
  CHECK(status_of(refused) == 502);
  CHECK(body_of(refused).find("refused") != std::string::npos);

  // Audited on both sides: the manager names the caller and the peer, the peer the manager.
  std::multiset<std::string> proxied;
  const std::vector<fe::control::AuditRecord> manager_audit =
      manager.plane->audit(fe_test::kAdmin, 0, 1000).value();
  for (const fe::control::AuditRecord& record : manager_audit) {
    if (record.audit_class == fe::control::AuditClass::Proxy) {
      proxied.insert(record.principal + " " + record.action + " " + record.target + " " +
                     std::string(fe::status_code_name(record.outcome)));
    }
  }
  CHECK(proxied == std::multiset<std::string>{
                       "root deployments.create engine b Ok",
                       "root deployments.start engine b Ok",
                       "root deployments.stop engine b Ok",
                       "root deployments.create engine c Unavailable",
                       "root deployments.list engine b Unavailable",
                   });
  bool peer_audited = false;
  const std::vector<fe::control::AuditRecord> peer_audit =
      b.plane->audit(fe_test::kAdmin, 0, 1000).value();
  for (const fe::control::AuditRecord& record : peer_audit) {
    peer_audited |= record.action == "deployments.create" && record.principal == "manager";
  }
  CHECK(peer_audited);

  // No response, audit record or log of the manager carries a peer token.
  responses.push_back(call("diagnostics.export", manager.admin));
  responses.push_back(call("audit.list", manager.admin, R"({"limit": 1000})"));
  for (const std::string& response : responses) {
    INFO(response.substr(0, 300));
    CHECK(response.find(b_token) == std::string::npos);
    CHECK(response.find(c_token) == std::string::npos);
  }
  for (const fe::control::AuditRecord& record : manager_audit) {
    for (const std::string* text : {&record.detail, &record.target, &record.principal}) {
      CHECK(text->find(b_token) == std::string::npos);
      CHECK(text->find(c_token) == std::string::npos);
    }
  }
  manager.service->stop();
}

TEST_CASE("A peer that takes the request but never answers is a 502 that may have run") {
  fe::Result<fe::platform::TcpListener> listener =
      fe::platform::TcpListener::listen("127.0.0.1", 0, 4);
  REQUIRE(listener.ok());
  std::atomic<bool> done{false};
  std::thread silent([&] {
    std::vector<fe::platform::TcpStream> held;
    while (!done.load()) {
      fe::Result<fe::platform::TcpStream> accepted = listener->accept(50 * kMs);
      if (accepted.ok()) {
        held.push_back(std::move(accepted).value());
      }
    }
  });
  fe::service::ServiceOptions options;
  options.manage = true;
  options.peer_poll_interval_ns = kSecond;
  options.peer_poll_timeout_ns = 200 * kMs;
  options.peer_request_timeout_ns = 300 * kMs;
  fe::service::PeerEngine peer;
  peer.id = "silent";
  peer.url = "http://127.0.0.1:" + std::to_string(listener->port());
  peer.token = "silent-peer-token";
  options.peers = {peer};
  {
    Fixture manager(options, {peer.token});
    const std::string answer = post(manager.port(), "deployments.create", manager.admin,
                                    R"({"engine": "silent", "graph": "scan"})");
    CHECK(status_of(answer) == 502);
    CHECK(body_of(answer).find("may have run") != std::string::npos);
    CHECK(answer.find(peer.token) == std::string::npos);
    const auto started = std::chrono::steady_clock::now();
    manager.service->stop();
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(3));
  }
  done.store(true);
  silent.join();
}

// ---- Artifacts of peer engines (D11) and forwarding follow-ups ----

namespace {

// A service over a persistent artifact catalog seeded with file artifacts as an engine writes
// them, with its engine (ControlOptions::engine_ready).
struct EngineService {
  fe_test::ScratchDir dir;
  fe::NodeRegistry registry;
  fe::Engine* engine = nullptr;
  std::unique_ptr<fe::control::ControlPlane> plane;
  std::unique_ptr<fe::service::Service> service;
  std::string admin;
  std::string index;
  std::uint16_t port = 0;

  // Artifact `id`: "model" (test.model v1, File) with `content`, committed now; `policy`
  // holds index tokens ("remote=1 shareable=1 keepFor=..."). The SHA-256 (empty without one
  // on this platform).
  std::string seed(std::uint64_t id, const std::string& content, const std::string& policy) {
    const std::filesystem::path root = std::filesystem::path(dir.path()) / "artifacts";
    std::error_code error;
    std::filesystem::create_directories(root / "run-7" / "main", error);
    REQUIRE_FALSE(error);
    const std::string relative = "run-7/main/a" + std::to_string(id);
    fe_test::write_file((root / relative).string(), content);
    const fe::Result<fe::detail::FileDigest> digest =
        fe::detail::digest_file((root / relative).string());
    REQUIRE(digest.ok());
    index += "id=" + std::to_string(id) +
             " name=model type=test.model schema=1 run=7 phase=Main storage=File path=" + relative +
             " size=" + std::to_string(content.size()) + " fnv=" + fnv_hex(content) +
             " sha256=" + digest->sha256 + " committed=" +
             std::to_string(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                std::chrono::system_clock::now().time_since_epoch())
                                .count()) +
             " " + policy + "\n";
    return digest->sha256;
  }

  void start(fe::service::ServiceOptions options = {}, std::vector<std::string> secrets = {}) {
    const std::filesystem::path root = std::filesystem::path(dir.path()) / "artifacts";
    if (!index.empty()) {
      std::ofstream out(root / ".catalog", std::ios::binary);
      out << "flowengine-artifact-catalog 1 next_id=100\n" << index;
    }
    fe_test::register_control_types(registry);
    fe::control::ControlOptions control = fe_test::control_options(registry);
    control.repository_directory = (std::filesystem::path(dir.path()) / "repository").string();
    control.engine.artifact_directory = root.string();
    control.engine.persist_artifact_catalog = true;
    control.known_secrets = std::move(secrets);
    control.engine_ready = [this](fe::Engine& ready) {
      engine = &ready;
      return fe::Status();
    };
    plane = fe_test::make_control(std::move(control));
    REQUIRE(engine != nullptr);
    admin = *plane->create_token(fe_test::kAdmin, "root", fe::control::Role::Admin);
    restart(std::move(options));
  }
  // Starts the service (again) on the same port.
  void restart(fe::service::ServiceOptions options = {}) {
    options.port = port;
    fe::Result<std::unique_ptr<fe::service::Service>> started =
        fe::service::Service::start(*plane, std::move(options));
    INFO(started.status().to_string());
    REQUIRE(started.ok());
    service = std::move(started).value();
    port = service->port();
  }
  std::string artifacts_dir() const {
    return (std::filesystem::path(dir.path()) / "artifacts").string();
  }
};

// A Run Plan whose Finalize reads the artifact bound by `handle` as "model".
struct HandleConsumer {
  fe::NodeRegistry registry;
  std::string content;

  HandleConsumer() {
    fe_test::add_step_type(registry, "t.main", [](fe::ProcessContext&) { return fe::Status(); });
    fe_test::add_step_type(registry, "t.read", [this](fe::ProcessContext& ctx) {
      const fe::Artifact artifact = ctx.phase().input_artifact("model");
      content = artifact.valid() ? fe_test::read_file(artifact.info().uri) : std::string();
      return fe::Status();
    });
  }

  fe::PlanRunResult run(fe::Engine& engine, const std::string& handle) {
    fe::ArtifactDecl model;
    model.name = "model";
    model.type = "test.model";
    model.storage = fe::StorageDomain::File;
    fe::PhaseBinding binding = fe::PhaseBinding::previous_run_artifact(
        fe::PhaseKind::Main, "model", fe::PhaseKind::Finalize, "model", model);
    binding.handle = handle;
    fe::RunPlanBuilder builder("consumer");
    builder.set_phase(fe::PhaseKind::Main, fe_test::step_graph(registry, "m", "t.main"))
        .set_phase(fe::PhaseKind::Finalize, fe_test::step_graph(registry, "f", "t.read"))
        .add_binding(binding);
    content.clear();
    return fe_test::run_to_end(engine, fe_test::build_plan(builder));
  }
};

std::multiset<std::string> export_audit(fe::control::ControlPlane& plane) {
  std::multiset<std::string> out;
  const std::vector<fe::control::AuditRecord> records = *plane.audit(fe_test::kAdmin, 0, 1000);
  for (const fe::control::AuditRecord& record : records) {
    if (record.audit_class == fe::control::AuditClass::Export) {
      out.insert(record.action + " " + std::string(fe::status_code_name(record.outcome)));
    }
  }
  return out;
}

}  // namespace

TEST_CASE("An engine manager's Finalize binds a peer's artifact by handle: verified and cached") {
  EngineService b;
  const std::string content = fe_test::artifact_content(700'000);
  const std::string sha256 = b.seed(3, content, "remote=1 shareable=1");
  b.seed(4, "kept on b", "shareable=1");
  if (sha256.empty()) {
    MESSAGE("no SHA-256 on this platform: artifacts of other engines cannot be verified");
    return;
  }
  b.start();
  const std::string b_token =
      *b.plane->create_token(fe_test::kAdmin, "manager", fe::control::Role::Debug);
  fe::service::ServiceOptions options;
  options.manage = true;
  options.peer_poll_interval_ns = 50 * kMs;
  fe::service::PeerEngine peer;
  peer.id = "b";
  peer.url = "http://127.0.0.1:" + std::to_string(b.port);
  peer.token = b_token;
  options.peers = {peer};
  EngineService a;
  a.start(options, {b_token});
  REQUIRE(wait_status(a.port, a.admin, "b", "online"));
  const std::string engine_b = engine_id_of(b.port, b.admin);
  const std::string handle = "artifact://" + engine_b + "/3";
  HandleConsumer consumer;

  const fe::PlanRunResult first = consumer.run(*a.engine, handle);
  INFO(first.status.to_string());
  REQUIRE(first.outcome == fe::RunOutcome::Succeeded);
  CHECK(consumer.content == content);
  std::vector<fe::CatalogEntry> copies;
  for (const fe::CatalogEntry& entry : a.engine->artifacts().entries()) {
    if (entry.info.origin == handle) {
      copies.push_back(entry);
    }
  }
  REQUIRE(copies.size() == 1);
  CHECK(copies[0].info.sha256 == sha256);
  CHECK(copies[0].info.size == content.size());
  // The listing shows where it came from.
  const fe::text::JsonValue listed = json_of(post(
      a.port, "artifacts.get", a.admin, "{\"id\": " + std::to_string(copies[0].info.id) + "}"));
  CHECK(listed.find("origin")->as_string() == handle);
  // b leases its artifact for the export's token (the lease shows in retains).
  CHECK(
      json_of(post(b.port, "artifacts.get", b.admin, R"({"id": 3})")).find("retains")->as_uint() >=
      1);

  // The second use takes the cached copy: exported (listed) again, not fetched.
  REQUIRE(consumer.run(*a.engine, handle).outcome == fe::RunOutcome::Succeeded);
  CHECK(consumer.content == content);
  CHECK(export_audit(*b.plane) == std::multiset<std::string>{"artifacts.export Ok",
                                                             "artifacts.export Ok",
                                                             "artifacts.fetch Ok"});

  // b refuses to export an artifact that is not remote readable.
  const fe::PlanRunResult hidden = consumer.run(*a.engine, "artifact://" + engine_b + "/4");
  CHECK(hidden.outcome == fe::RunOutcome::MainSucceededFinalizeFailed);
  CHECK(hidden.status.message().find("not exported") != std::string::npos);
  CHECK(hidden.status.message().find("engine 'b'") != std::string::npos);
  // The manager forwards neither export nor download (their tokens are the manager's).
  CHECK(status_of(post(a.port, "artifacts.export", a.admin, R"({"engine": "b", "id": 3})")) == 400);

  // b goes away: the Run fails with the reason, nothing cached.
  b.service->stop();
  REQUIRE(wait_status(a.port, a.admin, "b", "offline"));
  const fe::PlanRunResult offline = consumer.run(*a.engine, "artifact://" + engine_b + "/5");
  INFO(offline.status.to_string());
  CHECK(offline.outcome == fe::RunOutcome::MainSucceededFinalizeFailed);
  CHECK(offline.status.message().find("engine 'b'") != std::string::npos);
  // Refused at once once a poll could not connect either.
  CHECK((offline.status.message().find("offline since its last poll") != std::string::npos ||
         offline.status.message().find("cannot connect") != std::string::npos));
  CHECK(offline.status.message().find(a.dir.path()) == std::string::npos);
  CHECK(a.engine->artifacts().size() == 1);
  a.service->stop();
}

TEST_CASE(
    "An export leases the artifact on its engine until the token expires and while it streams") {
  EngineService b;
  // Larger than the socket buffers: the stream is still going while the reader pauses.
  const std::string content = fe_test::artifact_content(std::size_t{32} << 20U);
  // Kept for 5 s after its commit: long enough to survive a slow (sanitized) start.
  const std::string sha256 = b.seed(3, content, "remote=1 shareable=1 keepFor=5000000000");
  const auto expires = std::chrono::steady_clock::now() + std::chrono::seconds(5);
  b.start();
  const std::string debugger =
      *b.plane->create_token(fe_test::kAdmin, "debugger", fe::control::Role::Debug);
  const auto retains = [&] {
    return json_of(post(b.port, "artifacts.get", b.admin, R"({"id": 3})"))
        .find("retains")
        ->as_uint();
  };
  // The token's lease lapses after 200 ms, then the artifact's keep-for: the stream keeps it
  // while it lasts.
  const std::string exported =
      post(b.port, "artifacts.export", debugger, R"({"id": 3, "ttlNs": 200000000})");
  REQUIRE(status_of(exported) == 200);
  const std::string path = json_string(body_of(exported), "path");
  fe::Result<fe::platform::TcpStream> stream =
      fe::platform::TcpStream::connect("127.0.0.1", b.port, 5 * kSecond);
  REQUIRE(stream.ok());
  const std::string request = "GET " + path +
                              " HTTP/1.1\r\nHost: localhost\r\nAuthorization: Bearer " + debugger +
                              "\r\n\r\n";
  REQUIRE(stream->write_all(request.data(), request.size(), 5 * kSecond).ok());
  std::string received;
  std::vector<char> buffer(64 * 1024);
  while (received.size() < buffer.size()) {
    const fe::Result<std::size_t> got =
        stream->read_some(buffer.data(), buffer.size(), 5 * kSecond);
    REQUIRE(got.ok());
    REQUIRE(*got > 0);
    received.append(buffer.data(), *got);
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(300));
  std::this_thread::sleep_until(expires + std::chrono::milliseconds(100));
  CHECK(b.engine->artifacts().sweep().empty());
  CHECK(retains() == 1);
  for (;;) {
    const fe::Result<std::size_t> got =
        stream->read_some(buffer.data(), buffer.size(), 5 * kSecond);
    if (!got.ok() || *got == 0) {
      break;
    }
    received.append(buffer.data(), *got);
  }
  CHECK(body_of(received) == content);
  CHECK(header_of(received, "X-Content-SHA256") == sha256);
  // Released once streamed.
  for (int i = 0; i < 100 && retains() != 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(retains() == 0);

  // A new export leases it again: neither the sweep nor a delete removes it until the token
  // expires (unused).
  REQUIRE(status_of(post(b.port, "artifacts.export", debugger,
                         R"({"id": 3, "ttlNs": 300000000})")) == 200);
  CHECK(b.engine->artifacts().sweep().empty());
  const std::string refused = post(b.port, "artifacts.delete", b.admin, R"({"id": 3})");
  CHECK(status_of(refused) != 200);
  CHECK(body_of(refused).find("still referenced") != std::string::npos);
  std::this_thread::sleep_for(std::chrono::milliseconds(400));
  CHECK(b.engine->artifacts().sweep() == std::vector<std::uint64_t>{3});

  // Only remote readable, shareable artifacts are exported.
  EngineService c;
  c.seed(5, "local only", "shareable=1");
  c.start();
  const std::string c_debugger =
      *c.plane->create_token(fe_test::kAdmin, "debugger", fe::control::Role::Debug);
  const std::string hidden = post(c.port, "artifacts.export", c_debugger, R"({"id": 5})");
  CHECK(status_of(hidden) == 403);
  CHECK(body_of(hidden).find("not exported") != std::string::npos);
}

namespace {

// A peer service of engine "slow-engine" that answers polls and lists artifact 3 for export,
// then sends its download's head and one byte every 20 ms; with `silent_export`, it never
// answers the export.
class StallingPeer {
 public:
  explicit StallingPeer(bool silent_export) : silent_export_(silent_export) {
    fe::Result<fe::platform::TcpListener> listener =
        fe::platform::TcpListener::listen("127.0.0.1", 0, 16);
    REQUIRE(listener.ok());
    listener_ = std::move(listener).value();
    accepting_ = std::thread([this] { serve(); });
  }
  StallingPeer(const StallingPeer&) = delete;
  StallingPeer& operator=(const StallingPeer&) = delete;
  StallingPeer(StallingPeer&&) = delete;
  StallingPeer& operator=(StallingPeer&&) = delete;
  ~StallingPeer() {
    done_.store(true);
    accepting_.join();
  }

  std::uint16_t port() const { return listener_.port(); }

 private:
  void serve() {
    std::vector<std::thread> connections;
    while (!done_.load()) {
      fe::Result<fe::platform::TcpStream> accepted = listener_.accept(50 * kMs);
      if (accepted.ok()) {
        connections.emplace_back(
            [this, stream = std::move(accepted).value()]() { answer(stream); });
      }
    }
    for (std::thread& connection : connections) {
      connection.join();
    }
  }

  void respond(const fe::platform::TcpStream& stream, const std::string& body) const {
    const std::string response =
        "HTTP/1.1 200 OK\r\nContent-Type: application/json\r\n"
        "Content-Length: " +
        std::to_string(body.size()) + "\r\nConnection: close\r\n\r\n" + body;
    (void)stream.write_all(response.data(), response.size(), kSecond);
  }

  void answer(const fe::platform::TcpStream& stream) const {
    std::string request;
    std::array<char, 4096> buffer{};
    std::size_t end = std::string::npos;
    while (end == std::string::npos && !done_.load()) {
      const fe::Result<std::size_t> got = stream.read_some(buffer.data(), buffer.size(), 50 * kMs);
      if (got.ok() && *got == 0) {
        return;
      }
      if (got.ok()) {
        request.append(buffer.data(), *got);
        end = request.find("\r\n\r\n");
      }
    }
    if (request.rfind("POST /v1/engine.info ", 0) == 0) {
      respond(stream, R"({"engineId": "slow-engine", "apiVersion": "1"})");
    } else if (request.rfind("POST /v1/session ", 0) == 0) {
      respond(stream, R"({"name": "manager", "role": "debug", "permissions": ["read"]})");
    } else if (request.rfind("POST /v1/artifacts.export ", 0) == 0) {
      if (silent_export_) {
        while (!done_.load()) {
          std::this_thread::sleep_for(std::chrono::milliseconds(20));
        }
        return;
      }
      respond(stream, R"({"path": "/v1/artifacts/download/t", "expiresInNs": 1000000000,
        "artifact": {"id": 3, "name": "model", "type": "test.model", "schemaVersion": 1,
          "runId": 7, "phase": "Main", "attempt": 0, "producer": "step", "storage": "File",
          "size": 1000000, "checksum": 1, "sha256": ")" +
                          std::string(64, 'a') + R"(", "configEpoch": 0, "state": "Ok",
          "policy": {"remoteReadable": true, "shareableAcrossRuns": true}}})");
    } else if (request.rfind("GET /v1/artifacts/download/t ", 0) == 0) {
      const std::string head = "HTTP/1.1 200 OK\r\nContent-Length: 1000000\r\n\r\n";
      if (!stream.write_all(head.data(), head.size(), kSecond).ok()) {
        return;
      }
      while (!done_.load() && stream.write_all("x", 1, kSecond).ok()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
      }
    }
  }

  const bool silent_export_;
  fe::platform::TcpListener listener_;
  std::atomic<bool> done_{false};
  std::thread accepting_;
};

}  // namespace

TEST_CASE("Fetching a peer's artifact has an overall deadline; the partial copy is deleted") {
  for (const bool silent_export : {false, true}) {
    CAPTURE(silent_export);
    StallingPeer slow(silent_export);
    fe::service::ServiceOptions options;
    options.manage = true;
    options.peer_poll_interval_ns = 50 * kMs;
    // Each wait for the peer is far longer than the fetch may take as a whole.
    options.peer_request_timeout_ns = 10 * kSecond;
    options.peer_fetch_timeout_ns = 500 * kMs;
    fe::service::PeerEngine peer;
    peer.id = "slow";
    peer.url = "http://127.0.0.1:" + std::to_string(slow.port());
    peer.token = "slow-peer-token";
    options.peers = {peer};
    EngineService a;
    a.start(options, {peer.token});
    REQUIRE(wait_status(a.port, a.admin, "slow", "online"));
    const std::string handle = "artifact://slow-engine/3";

    // The catalog sees the fetcher's DeadlineExceeded.
    fe::ArtifactDecl model;
    model.name = "model";
    model.type = "test.model";
    model.storage = fe::StorageDomain::File;
    fe::PhaseBinding binding = fe::PhaseBinding::previous_run_artifact(
        fe::PhaseKind::Main, "model", fe::PhaseKind::Finalize, "model", model);
    binding.handle = handle;
    const auto started = std::chrono::steady_clock::now();
    const fe::Result<fe::Artifact> bound =
        fe::detail::ArtifactAccess::core(a.engine->artifacts()).bind_handle(binding);
    CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
    INFO(bound.status().to_string());
    CHECK(bound.status().code() == fe::StatusCode::DeadlineExceeded);
    CHECK(bound.status().message().find("engine 'slow': the fetch did not finish within 500 ms") !=
          std::string::npos);

    // A Run's binding fails with it; nothing is cached, no partial copy is left.
    HandleConsumer consumer;
    const fe::PlanRunResult run = consumer.run(*a.engine, handle);
    CHECK(run.outcome == fe::RunOutcome::MainSucceededFinalizeFailed);
    CHECK(run.status.message().find("did not finish within 500 ms") != std::string::npos);
    CHECK(a.engine->artifacts().size() == 0);
    std::error_code error;
    for (const auto& file : std::filesystem::directory_iterator(
             std::filesystem::path(a.artifacts_dir()) / ".staging", error)) {
      FAIL_CHECK("partial copy left: " << file.path().filename().string());
    }
    a.service->stop();
  }
}

TEST_CASE(
    "Forwards to a peer the last poll could not reach fail at once; the peer's return is noticed") {
  EngineService b;
  b.start();
  const std::string b_token =
      *b.plane->create_token(fe_test::kAdmin, "manager", fe::control::Role::Admin);
  fe::service::ServiceOptions options;
  options.manage = true;
  options.peer_poll_interval_ns = 100 * kMs;
  fe::service::PeerEngine peer;
  peer.id = "b";
  peer.url = "http://127.0.0.1:" + std::to_string(b.port);
  peer.token = b_token;
  options.peers = {peer};
  Fixture manager(options, {b_token});
  REQUIRE(wait_status(manager.port(), manager.admin, "b", "online"));
  b.service->stop();
  REQUIRE(wait_status(manager.port(), manager.admin, "b", "offline"));
  // The poll that saw it go may still have connected (its listener closing): the next one
  // cannot connect.
  const auto refused_fast = [&] {
    return body_of(post(manager.port(), "deployments.list", manager.admin, R"({"engine": "b"})"))
               .find("offline since its last poll") != std::string::npos;
  };
  for (int i = 0; i < 100 && !refused_fast(); ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  const auto started = std::chrono::steady_clock::now();
  const std::string answer =
      post(manager.port(), "deployments.list", manager.admin, R"({"engine": "b"})");
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::milliseconds(500));
  CHECK(status_of(answer) == 502);
  INFO(answer);
  CHECK(body_of(answer).find("offline since its last poll") != std::string::npos);
  // Back on the same port: the next poll finds it and forwards work again.
  b.restart();
  REQUIRE(wait_status(manager.port(), manager.admin, "b", "online"));
  CHECK(status_of(post(manager.port(), "deployments.list", manager.admin, R"({"engine": "b"})")) ==
        200);
}

TEST_CASE("A client that aborts a forwarded request releases the peer connection at once") {
  fe::Result<fe::platform::TcpListener> listener =
      fe::platform::TcpListener::listen("127.0.0.1", 0, 8);
  REQUIRE(listener.ok());
  // Holds every connection without answering; notes when the forwarded one is closed.
  std::atomic<bool> done{false};
  std::atomic<bool> forwarded{false};
  std::atomic<std::int64_t> closed_after_ns{-1};
  std::thread silent([&] {
    struct Held {
      fe::platform::TcpStream stream;
      std::string request;
      bool open = true;
    };
    std::vector<Held> held;
    std::chrono::steady_clock::time_point seen;
    std::vector<char> buffer(4096);
    while (!done.load()) {
      fe::Result<fe::platform::TcpStream> accepted = listener->accept(10 * kMs);
      if (accepted.ok()) {
        held.push_back({std::move(accepted).value(), {}, true});
      }
      for (Held& connection : held) {
        if (!connection.open) {
          continue;
        }
        const fe::Result<std::size_t> got =
            connection.stream.read_some(buffer.data(), buffer.size(), 0);
        if (got.ok() && *got > 0) {
          connection.request.append(buffer.data(), *got);
          if (connection.request.find("deployments.list") != std::string::npos &&
              !forwarded.exchange(true)) {
            seen = std::chrono::steady_clock::now();
          }
          continue;
        }
        if (got.ok() || got.status().code() != fe::StatusCode::DeadlineExceeded) {
          connection.open = false;
          if (connection.request.find("deployments.list") != std::string::npos) {
            closed_after_ns.store(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - seen)
                                      .count());
          }
        }
      }
    }
  });
  fe::service::ServiceOptions options;
  options.manage = true;
  options.peer_poll_interval_ns = 60 * kSecond;
  options.peer_poll_timeout_ns = 200 * kMs;
  options.peer_request_timeout_ns = 20 * kSecond;
  fe::service::PeerEngine peer;
  peer.id = "silent";
  peer.url = "http://127.0.0.1:" + std::to_string(listener->port());
  peer.token = "silent-peer-token";
  options.peers = {peer};
  {
    Fixture manager(options, {peer.token});
    const std::string body = R"({"engine": "silent"})";
    const std::string raw =
        "POST /v1/deployments.list HTTP/1.1\r\nHost: localhost\r\n"
        "Authorization: Bearer " +
        manager.admin + "\r\nContent-Length: " + std::to_string(body.size()) + "\r\n\r\n" + body;
    {
      fe::Result<fe::platform::TcpStream> client =
          fe::platform::TcpStream::connect("127.0.0.1", manager.port(), 5 * kSecond);
      REQUIRE(client.ok());
      REQUIRE(client->write_all(raw.data(), raw.size(), 5 * kSecond).ok());
      REQUIRE(fe_test::eventually([&] { return forwarded.load(); }));
    }  // The client goes away.
    REQUIRE(fe_test::eventually([&] { return closed_after_ns.load() >= 0; }));
    CHECK(closed_after_ns.load() < 2 * kSecond);
    manager.service->stop();
  }
  done.store(true);
  silent.join();
}
