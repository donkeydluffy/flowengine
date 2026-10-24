// fe_service: the HTTP/1.1 parser (strictness, limits, randomized malformed input) and the
// service over loopback (authentication, permission, commands, SSE, limits, shutdown).
#include "flowengine/service/service.h"

#include <algorithm>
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

#include "flowengine/control/control.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "control_support.h"
#include "doctest/doctest.h"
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

// Sends `raw` and reads the whole response (the service closes every connection).
std::string round_trip(std::uint16_t port, const std::string& raw) {
  fe::Result<fe::platform::TcpStream> stream =
      fe::platform::TcpStream::connect("127.0.0.1", port, 5 * kSecond);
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

  explicit Fixture(fe::service::ServiceOptions options = {}) {
    fe_test::register_control_types(registry);
    plane = fe_test::make_control(fe_test::control_options(registry));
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
