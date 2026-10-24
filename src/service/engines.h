// The engine manager of fe_service (flowengine/service/service.h, ServiceOptions::manage):
// the peer table, one poller thread per peer, and the HTTP/1.1 client that forwards
// commands to a peer. One request per connection, like the service itself; no TLS.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "flowengine/service/service.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "platform/socket.h"
#include "service/http.h"

namespace fe::service::detail {

// The "engine" member value naming the manager's own engine.
inline constexpr std::string_view kLocalEngine = "local";

// Ok when the ids and URLs of `peers` are valid (trusted_network for a non-loopback host),
// InvalidArgument naming the first problem otherwise. Tokens are not looked at.
Status check_peers(const std::vector<PeerEngine>& peers);

class EngineManager {
 public:
  struct Limits {
    std::int64_t poll_interval_ns = 0;
    std::int64_t poll_timeout_ns = 0;
    std::size_t max_response_bytes = 0;
  };

  // `peers` passed check_peers().
  EngineManager(const std::vector<PeerEngine>& peers, Limits limits);
  EngineManager(const EngineManager&) = delete;
  EngineManager& operator=(const EngineManager&) = delete;
  EngineManager(EngineManager&&) = delete;
  EngineManager& operator=(EngineManager&&) = delete;
  // stop().
  ~EngineManager();

  // Starts polling every peer.
  void start();
  // Ends the polls and forwarded requests in progress and joins the pollers.
  void stop() noexcept;

  bool has_peer(std::string_view id) const noexcept { return find(id) != nullptr; }
  // POSTs `body` to /v1/<command> of peer `id` with the peer's token, waiting up to
  // `timeout_ns` for the whole response. Unavailable (or InvalidArgument for a host that does
  // not resolve) when no connection was made; once the request was sent, DeadlineExceeded
  // when no complete answer came in time and Aborted for any other failure (stop(), a reset,
  // an oversized or malformed response): the peer may have run the command.
  Result<HttpResponse> forward(std::string_view id, std::string_view command,
                               const std::string& body, std::int64_t timeout_ns) const;
  // The peers' entries of engines.list and engines.health, in manifest order.
  text::JsonValue list_json() const;
  text::JsonValue health_json() const;

 private:
  struct Peer;

  const Peer* find(std::string_view id) const noexcept;
  // One request: POST `body` to /v1/<command> of `peer` with its token, read until the peer
  // closes the connection (connecting takes at most the poll timeout).
  Result<HttpResponse> post(const Peer& peer, std::string_view command, const std::string& body,
                            std::int64_t timeout_ns) const;
  // The next wait of a request ending at `deadline`: Cancelled after stop(),
  // DeadlineExceeded past the deadline.
  Result<std::int64_t> slice(std::int64_t deadline) const;
  // Writes all of `request`.
  Status send(const platform::TcpStream& stream, const std::string& request,
              std::int64_t deadline) const;
  // Writes `request` and reads the response until the peer closes the connection.
  Result<HttpResponse> exchange(const platform::TcpStream& stream, const std::string& request,
                                std::int64_t deadline) const;
  void poll_loop(Peer& peer);
  void poll(Peer& peer) const;

  const Limits limits_;
  std::vector<std::unique_ptr<Peer>> peers_;
  std::atomic<bool> stopping_{false};
  std::mutex wake_mutex_;
  std::condition_variable wake_;
  std::vector<std::thread> pollers_;
};

}  // namespace fe::service::detail
