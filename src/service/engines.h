// The engine manager of fe_service (flowengine/service/service.h, ServiceOptions::manage):
// the peer table, one poller thread per peer, the HTTP/1.1 client that forwards commands to
// a peer, and the fetcher of peers' artifacts (D11). One request per connection, like the
// service itself; no TLS.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "flowengine/artifact.h"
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
    // Artifact fetches: the time the export request may take, and the longest wait for the
    // next bytes of the content.
    std::int64_t request_timeout_ns = 0;
    // Artifact fetches as a whole: the export request and the download.
    std::int64_t fetch_timeout_ns = 0;
  };
  // True once the client of a forwarded request went away (its request is then abandoned).
  using Abandoned = std::function<bool()>;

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
  // not resolve) when no connection was made, at once while the last poll (until the next one
  // is due to end) could not connect either ("offline since its last poll"; the poller
  // notices the peer's return); once the request was sent, DeadlineExceeded when no complete answer
  // came in time and Aborted for any other failure (stop(), `abandoned` returning true, a
  // reset, an oversized or malformed response): the peer may have run the command.
  // `abandoned` (optional) is asked between waits of at most 200 ms.
  Result<HttpResponse> forward(std::string_view id, std::string_view command,
                               const std::string& body, std::int64_t timeout_ns,
                               const Abandoned& abandoned = {}) const;
  // The ArtifactFetcher of the manager's engine (flowengine/artifact.h): finds the peer whose
  // engine ID (learned by polling) the handle names, POSTs artifacts.export there and streams
  // the content from GET <path> into the destination file. The errors of ArtifactFetcher, each
  // naming the peer, and DeadlineExceeded once the fetch took Limits::fetch_timeout_ns.
  Result<ArtifactInfo> fetch_artifact(
      const ArtifactHandle& handle,
      const std::function<Result<std::string>(const ArtifactInfo&)>& destination) const;
  // The peers' entries of engines.list and engines.health, in manifest order.
  text::JsonValue list_json() const;
  text::JsonValue health_json() const;

 private:
  struct Peer;

  const Peer* find(std::string_view id) const noexcept;
  // Unavailable ("offline since its last poll") while the last poll of `peer`, at most a poll
  // interval and a poll timeout ago, could not connect; OK otherwise.
  Status check_reachable(const Peer& peer) const;
  // Connects to `peer` (at most the poll timeout, and `timeout_ns`); Unavailable (or
  // InvalidArgument for a host that does not resolve) when it fails.
  Result<platform::TcpStream> connect(const Peer& peer, std::int64_t timeout_ns) const;
  // One request: POST `body` to /v1/<command> of `peer` with its token, read until the peer
  // closes the connection.
  Result<HttpResponse> post(const Peer& peer, std::string_view command, const std::string& body,
                            std::int64_t timeout_ns, const Abandoned& abandoned = {}) const;
  // GET `path` of `peer` with its token, the body (`size` bytes) streamed into the new file
  // `file` until `deadline`; DataLoss when it ends early.
  Status download(const Peer& peer, const std::string& path, const std::string& file,
                  std::uint64_t size, std::int64_t deadline) const;
  // Reads what arrives (0 once the peer closed), waiting at most the request timeout for it,
  // and not past `deadline`; Cancelled after stop().
  Result<std::size_t> receive(const platform::TcpStream& stream, char* data, std::size_t size,
                              std::int64_t deadline) const;
  // Reads the head of a download answer: OK for 200 with a Content-Length of `size`; the
  // body bytes that came with it.
  Result<std::string> receive_head(const platform::TcpStream& stream, std::uint64_t size,
                                   std::int64_t deadline) const;
  // The next wait of a request ending at `deadline`: Cancelled after stop() or once
  // `abandoned` says so, DeadlineExceeded past the deadline.
  Result<std::int64_t> slice(std::int64_t deadline, const Abandoned& abandoned = {}) const;
  // Writes all of `request`.
  Status send(const platform::TcpStream& stream, const std::string& request,
              std::int64_t deadline) const;
  // Writes `request` and reads the response until the peer closes the connection.
  Result<HttpResponse> exchange(const platform::TcpStream& stream, const std::string& request,
                                std::int64_t deadline, const Abandoned& abandoned) const;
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
