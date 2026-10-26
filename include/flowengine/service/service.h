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
// Engine manager (flowengine-service --manage; docs/control-api.md, "Engine manager"). With
// ServiceOptions::manage the service also answers engines.list and engines.health, and a
// command whose arguments carry "engine": "<peer id>" is forwarded to that peer service
// with the manager's token for it, after the caller's own permission for the command was
// checked here; the peer's status and body come back as they are. A peer that cannot be
// reached is answered 502 (code Unavailable). Peers are polled (POST /v1/engine.info and
// /v1/session) each on its own thread, so an offline peer delays no other. The peer tokens
// appear in no response, log or audit record. Peers are reached over plain HTTP: a
// non-loopback peer needs PeerEngine::trusted_network.
//
// No third-party code: the HTTP parser and client are in src/service/, sockets in
// src/platform/socket_*.cpp.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/control/control.h"
#include "flowengine/status.h"

namespace fe::service {

// A peer service of an engine manager.
struct PeerEngine {
  // Names the peer in the "engine" member of command arguments: 1 to 64 letters, digits,
  // '.', '_' and '-'; unique; not "local" (the manager's own engine).
  std::string id;
  // Display name (optional).
  std::string name;
  // "http://<host>:<port>" (IPv6 addresses in brackets), optionally ending in "/"; no
  // credentials, path, query or TLS.
  std::string url;
  // The SecretRef name of the token (parse_engine_manifest()); the token itself is `token`.
  std::string token_secret;
  // A token of the peer, sent as its bearer token; never shown.
  std::string token;
  // The network to a non-loopback peer is trusted (the token travels in plain text).
  bool trusted_network = false;
};

// Parses an engine manifest (flowengine-service --manage):
//   {"engines": [{"id": "b", "name": "Line B", "url": "http://127.0.0.1:8411",
//                 "token": {"secretRef": "peers/b"}, "trustedNetwork": false}]}
// "name" and "trustedNetwork" are optional. Tokens are SecretRefs only, never plain text;
// the entries' `token` stays empty for the caller to resolve. InvalidArgument names the
// first problem (unknown members included).
Result<std::vector<PeerEngine>> parse_engine_manifest(std::string_view json);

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
  // Engine manager: engines.list, engines.health and the "engine" member of command
  // arguments naming `peers` (or "local"). Off: none of them exists.
  bool manage = false;
  std::vector<PeerEngine> peers;
  // How often each peer is polled, and the time a poll may take.
  std::int64_t peer_poll_interval_ns = 5'000'000'000;
  std::int64_t peer_poll_timeout_ns = 2'000'000'000;
  // The time a forwarded command may take; above the 30 s waits of long-polling commands.
  std::int64_t peer_request_timeout_ns = 40'000'000'000;
  // The time fetching a peer's artifact may take as a whole (docs/control-api.md "Cross-engine
  // artifacts"): the export request and the download, each wait of which is bounded by
  // peer_request_timeout_ns as well. 10 minutes (6 GB at 10 MB/s); raise it for larger
  // artifacts or slower links.
  std::int64_t peer_fetch_timeout_ns = 600'000'000'000;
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
