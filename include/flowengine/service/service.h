// fe_service: the Control API over HTTP/1.1 and Server-Sent Events (optional module, CMake
// option FE_WITH_SERVICE; docs/control-api.md). A thin transport: it authenticates the
// caller, turns POST /v1/<command> into flowengine/control/commands.h dispatch() and
// streams the engine's events on GET /v1/events; everything else is the ControlPlane's.
//
//   GET  /v1/health            200 {"status": "ok"}; no authentication.
//   POST /v1/<command>         JSON arguments in, JSON result out (Bearer token).
//   GET  /v1/events            text/event-stream of the event stream (Bearer token, or
//                              ?token= for clients that cannot set headers); resumes after
//                              the Last-Event-ID header or ?after=<sequence>.
//   GET  / and /<file>         Web Studio (docs/web-studio.md), embedded in the library; no
//                              authentication (it signs in with a token itself), served with
//                              a Content-Security-Policy that allows this origin only.
//
// Security (FR-SEC-001/003). Binds to the loopback interface by default; another address
// needs ServiceOptions::allow_remote, and then belongs behind a trusted gateway that
// terminates TLS: this service implements no TLS. Every request but the health check
// needs a token of the ControlPlane (Authorization: Bearer <token>); a missing or unknown
// token is answered 401 and audited. Requests and connections are bounded (header bytes,
// header count, body size, read timeout, connections, event streams); every response
// closes its connection.
//
// No third-party code: the HTTP parser is in src/service/http.cpp, sockets in
// src/platform/socket_*.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>

#include "flowengine/control/control.h"
#include "flowengine/status.h"

namespace fe::service {

struct ServiceOptions {
  // Numeric address or "localhost". A non-loopback address needs allow_remote.
  std::string host = "127.0.0.1";
  // 0 = any free port (Service::port()).
  std::uint16_t port = 8410;
  bool allow_remote = false;
  // Open connections (event streams included) and event streams; more are answered 503.
  std::size_t max_connections = 64;
  std::size_t max_event_streams = 16;
  // Request bounds: request line and headers, header count, body (413 / 431 beyond).
  std::size_t max_header_bytes = std::size_t{16} * 1024;
  std::size_t max_headers = 64;
  std::size_t max_body_bytes = std::size_t{16} * 1024 * 1024;
  // Time to receive a whole request (408 after it) and to send a response.
  std::int64_t request_timeout_ns = 10'000'000'000;
  // An event stream without events sends a comment this often (detects dead clients).
  std::int64_t keepalive_interval_ns = 15'000'000'000;
  // Events an event stream may queue before the oldest are dropped (a gap event follows).
  std::size_t event_queue = 1024;
  // Serves Web Studio at /; false answers 404 there.
  bool studio = true;
};

namespace detail {
class ServiceCore;
}  // namespace detail

class Service {
 public:
  // Listens and starts serving. InvalidArgument for bad options or a non-loopback host
  // without allow_remote, Unavailable when the address cannot be bound. `plane` must
  // outlive the service.
  static Result<std::unique_ptr<Service>> start(control::ControlPlane& plane,
                                                ServiceOptions options);

  Service(const Service&) = delete;
  Service& operator=(const Service&) = delete;
  Service(Service&&) = delete;
  Service& operator=(Service&&) = delete;
  // stop().
  ~Service();

  // The port being listened on.
  std::uint16_t port() const noexcept;
  // Stops accepting, ends open connections and event streams, and waits for their threads.
  void stop() noexcept;

 private:
  explicit Service(std::unique_ptr<detail::ServiceCore> core) noexcept;

  std::unique_ptr<detail::ServiceCore> core_;
};

}  // namespace fe::service
