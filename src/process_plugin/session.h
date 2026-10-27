// Engine side of a process plugin or a remote node: the connection to the process that
// serves the node types (Connection: a plugin host the engine started, process_connection.h,
// or a remote host reached over TCP, remote/remote_connection.h), and the record shared by the
// loader, the registry entries and every node adapter (Plugin), which restarts a failed host
// per its policy.
//
// Threads per connection: a reader per channel (takes every frame, routes it to the call it
// belongs to, never blocks on a consumer) and a heartbeat sender/checker, plus whatever the
// kind of connection needs (a plugin host's output readers). A call's frames (Emit, Log,
// SourceDone, Position, then its Reply) are handled by the thread that made the call, so
// packets reach the engine on the activation's own thread and a reader never waits for a slow
// downstream.
//
// A process plugin has one channel. A remote node session has two (FR-REMOTE-001): Control
// for the lifecycle, configuration, Operations, heartbeats, cancellation and errors, and Data
// for the activations (Process/Flush requests with their packets, and every frame of those
// calls). Every frame of a call travels on the channel its Request used.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/codec.h"
#include "flowengine/copy_stats.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/process_plugin.h"
#include "flowengine/status.h"
#include "flowengine/transport_metrics.h"

#include "internal/event_bus.h"
#include "process_plugin/protocol.h"
#include "process_plugin/rate_limiter.h"
#include "process_plugin/transport_stats.h"

namespace fe::process_plugin {

class Plugin;

// The CopyStats payload copies count in (ProcessPluginOptions::copy_stats or the global one).
CopyStats& copy_stats_of(const ProcessPluginOptions& options) noexcept;
// Checks a host's HelloReply against what the engine asked for (FR-PLUGIN-002): its status,
// the protocol version, the capabilities and node types. `who` names the host in messages
// ("plugin host for '<library>'").
Status check_reply(const HelloReply& reply, const std::string& who);

// One call in flight: the frames the host sent for it, consumed by the calling thread.
struct PendingCall {
  std::mutex mutex;
  std::condition_variable ready;
  std::deque<Incoming> inbox;
  // Cost (frame_cost()) of the frames in `inbox`: bounded by the Emit window plus one
  // largest message, whatever the host sends.
  std::uint64_t queued = 0;
  // Cost of the Emits received and not acknowledged yet (bounded by the window).
  std::uint64_t unacked = 0;
  // Log lines dropped because the inbox was full.
  std::uint64_t dropped_logs = 0;
  // Process/Flush: Emit, SourceDone, Position and the artifact reads are allowed.
  bool activation = false;
  // ArtifactReads received and not answered yet (at most kArtifactReadsInFlight).
  std::uint32_t artifact_reads = 0;
  // The Reply arrived (nothing more may come for this call).
  bool replied = false;
  // The connection ended before the Reply.
  bool ended = false;
};

// The connection to a host and its channels. Created and started by Plugin's launcher; dies
// once (die()). Subclasses establish the channels in start() and end the host in their
// destructor (close_channels() and the base's helpers below).
class Connection {
 public:
  // `plugin` outlives the connection (it owns it; callers holding a connection hold the
  // plugin too).
  Connection(Plugin& plugin, std::uint32_t generation) noexcept;
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;
  Connection(Connection&&) = delete;
  Connection& operator=(Connection&&) = delete;
  virtual ~Connection();

  // Opens the channels and runs the handshake; `reply` receives the host's answer. Then
  // serve() starts the readers and the heartbeat.
  virtual Status start(HelloReply& reply) = 0;
  // "plugin host 'acme' (pid 42)" or "remote peer '10.0.0.5:7000' ('acme')": who the
  // messages are about.
  virtual std::string describe() const = 0;

  // ResourceExhausted when `message` exceeds the negotiated message limit.
  Status check_size(const Outgoing& message) const { return check_limits(message, limits_); }
  // Registers a call and sends its request (an activation on the data channel when there is
  // one). Unavailable when the connection is dead.
  Result<std::shared_ptr<PendingCall>> begin(Outgoing& request, bool activation);
  // Forgets a call (after its Reply or the connection's end).
  void finish(std::uint64_t call) noexcept;
  // Sends a message outside of begin(): EmitAck and the answers to artifact reads on the data
  // channel when there is one, everything else on the control channel.
  Status send(const Outgoing& message);
  // Both ends offered kTransportArtifactRead: the host may read artifacts (D8).
  bool artifact_reads() const noexcept { return artifact_reads_; }
  // The pool received payloads are copied into; also holds the chunks of artifact reads.
  const BufferPool& pool() const noexcept { return pool_; }
  // The codecs the handshake settled on (E10; set by serve()).
  const PacketCoding& coding() const noexcept { return coding_; }
  // The transport counters of the control channel, or of the data channel when `data`.
  TransportCounters& counters(bool data) const noexcept;
  // The counters of the channel that carries the activations: the data channel of a remote
  // session, else the (only) control channel.
  TransportCounters& activation_counters() const noexcept;

  bool alive() const noexcept { return !dead_.load(); }
  // Why it died (OK while alive).
  Status failure() const;
  // The host's generation: node instances created on an older one are gone. A resumed
  // remote session keeps the generation of the connection it replaces (set_generation()
  // before the connection is published).
  std::uint32_t generation() const noexcept { return generation_.load(); }
  void set_generation(std::uint32_t generation) noexcept { generation_.store(generation); }
  std::int64_t pid() const noexcept { return pid_; }
  const ProcessPluginOptions& options() const noexcept;
  // Kills the host (or closes the session) and fails every call in flight with `reason`
  // (first call wins). With `notify` the plugin reports the death (not for a host that
  // failed to start).
  void die(const Status& reason, bool notify = true) noexcept;
  // The host broke the protocol: dies with DataLoss naming `what`.
  void violation(const std::string& what) noexcept;
  // What dying does to the host, for messages: "killed", "disconnected".
  virtual const char* dropped() const noexcept { return "killed"; }

  // Session-wide input credit (remote nodes, FR-REMOTE-003): at most the plugin's
  // session_inflight_bytes() of activation inputs in the host at once across every instance,
  // or one larger activation alone; no bound when it is 0. Waits while the connection lives.
  void acquire(std::uint64_t bytes);
  void release(std::uint64_t bytes);
  // Input bytes in the host now, and the most there ever were.
  std::uint64_t inflight_bytes() const;
  std::uint64_t peak_inflight_bytes() const;

 protected:
  // The kind's way of ending the host when the connection dies (a plugin host is killed; a
  // remote session needs nothing more than its closed channels).
  virtual void kill() noexcept {}
  // Why the channel broke (`cause`): the status the connection dies with.
  virtual Status loss(const std::string& cause) = 0;

  // Sends `hello` on `channel` and waits for the HelloReply until `deadline`; past it the
  // channel is shut down and the host killed (kill()). DeadlineExceeded then, the read's
  // status otherwise; `answered` tells whether a frame arrived (a DataLoss is then a
  // malformed HelloReply).
  Result<HelloReply> exchange_hello(Channel& channel, const Hello& hello, std::int64_t deadline,
                                    bool& answered);
  // Takes the channels (data may be null) and starts the readers and the heartbeat. Artifact
  // reads are allowed when `reply` (the negotiated HelloReply) has kTransportArtifactRead.
  void serve(std::unique_ptr<Channel> control, std::unique_ptr<Channel> data,
             const HelloReply& reply);
  // Destructor steps, in this order: stop_heartbeat(); say_shutdown() (true when the live
  // host was asked to end); close_channels(); join_readers().
  void stop_heartbeat() noexcept;
  bool say_shutdown() noexcept;
  void close_channels() noexcept;
  void join_readers() noexcept;

  Plugin& plugin() const noexcept { return plugin_; }
  void set_pid(std::int64_t pid) noexcept { pid_ = pid; }
  // The pool received payloads are copied into: the options' receive_pool, or a new one
  // named `name` counting in the options' copy stats.
  Status make_pool(const std::string& name);

 private:
  // The channel to the host broke (`cause`): dies with loss(cause).
  void lost(const std::string& cause);
  void reader(Channel& channel, std::atomic<std::int64_t>& heard);
  void heartbeat();
  // Pings `channel` without waiting and takes its bandwidth sample; false when the write
  // showed the connection lost (it is dead then).
  bool ping(Channel& channel);
  void route(Incoming message);
  const char* admit(PendingCall& call, Incoming& message) const;

  Plugin& plugin_;
  std::atomic<std::uint32_t> generation_;
  std::int64_t pid_ = 0;
  BufferPool pool_;
  PacketCoding coding_;
  FrameLimits limits_;
  std::uint64_t emit_window_ = 0;
  bool artifact_reads_ = false;
  std::unique_ptr<Channel> channel_;
  std::unique_ptr<Channel> data_;

  std::atomic<bool> dead_{false};
  mutable std::mutex mutex_;
  Status failure_;
  std::atomic<std::uint64_t> next_call_{1};
  std::map<std::uint64_t, std::shared_ptr<PendingCall>> calls_;
  std::atomic<std::int64_t> last_heard_ns_{0};
  std::atomic<std::int64_t> data_heard_ns_{0};

  mutable std::mutex credit_mutex_;
  std::condition_variable credit_cv_;
  std::uint64_t inflight_ = 0;
  std::uint64_t peak_inflight_ = 0;

  std::mutex beat_mutex_;
  std::condition_variable beat_wake_;
  bool stopping_ = false;
  std::thread reader_;
  std::thread data_reader_;
  std::thread heartbeat_;
};

// Remote settings of a Plugin (zero for a process plugin, except call_timeout_ns).
struct RemoteSettings {
  // A remote peer: a dead session is reconnected per the policy below, never restarted.
  bool remote = false;
  // A call without its Reply this long is cancelled (FR-REMOTE-003; a process plugin's
  // ProcessPluginOptions::call_timeout_ns); 0 = no bound.
  std::int64_t call_timeout_ns = 0;
  // Session-wide input credit (Connection::acquire()); 0 = no bound.
  std::uint64_t session_inflight_bytes = 0;
  // Reconnection (RemoteReconnectPolicy): attempts per loss (0 = none), the backoff before the
  // second attempt (doubling up to the maximum), and how long after the first attempt a new
  // one may start.
  std::uint32_t reconnect_attempts = 0;
  std::int64_t reconnect_backoff_ns = 0;
  std::int64_t reconnect_max_backoff_ns = 0;
  std::int64_t reconnect_deadline_ns = 0;
  // Payload bytes per second each way, paced by the engine; 0 = unlimited.
  std::uint64_t bandwidth_bytes_per_s = 0;
};

// What happened to a remote peer's sessions (RemotePeerInfo).
struct RemoteCounters {
  std::uint64_t reconnects = 0;
  std::uint64_t sessions_resumed = 0;
  std::uint64_t sessions_new = 0;
  std::uint64_t reconnects_failed = 0;
  std::uint64_t activations_resent = 0;
  std::uint64_t activations_lost = 0;
  std::uint64_t packets_lost = 0;
  // "resumed", "new", "failed" or empty (no reconnection yet).
  std::string last_reconnect;
};

// A loaded process plugin, or a connected remote peer.
class Plugin {
 public:
  // Creates and starts a connection of the plugin's kind (generation, the session token to
  // resume or 0, then the HelloReply).
  using Launcher = std::function<Result<std::shared_ptr<Connection>>(
      Plugin& plugin, std::uint32_t generation, std::uint64_t resume, HelloReply& reply)>;

  // Names in messages and logs: the kind of host ("plugin host", "remote peer"), this one
  // ("plugin host for '<library>'", "remote peer '<endpoint>'") and the prefix of log
  // components ("plugin-host", "remote").
  struct Labels {
    std::string noun;
    std::string who;
    std::string component;
  };

  // `library`: the plugin library (process plugins) or the endpoint (remote peers); `name`:
  // the name until the first handshake reports the plugin's.
  // `artifacts`: the catalog the plugin's hosts may read artifacts from (D8; the engine given
  // to the loader), none when absent.
  Plugin(std::string library, std::string name, ProcessPluginOptions options,
         std::shared_ptr<detail::EventBus> bus, Launcher launcher, Labels labels,
         RemoteSettings remote = {}, std::optional<ArtifactCatalog> artifacts = std::nullopt);
  Plugin(const Plugin&) = delete;
  Plugin& operator=(const Plugin&) = delete;
  Plugin(Plugin&&) = delete;
  Plugin& operator=(Plugin&&) = delete;
  ~Plugin();

  // The codecs and bindings every handshake offers (E10, the loader's registry when the plugin
  // was loaded or the peer connected). Before start().
  void set_codecs(const CodecRegistry& registry);
  // Adds them to a Control connection's Hello.
  void offer_codecs(Hello& hello) const;
  // The coding of a connection whose handshake ended with `reply`: InvalidArgument for a
  // reply that names a codec not offered.
  Result<PacketCoding> coding(const HelloReply& reply, const std::string& pool_name) const;
  // DataLoss naming `who` when the reply names a codec not offered (a broken handshake).
  Status check_codecs(const HelloReply& reply, const std::string& who) const;

  // Starts the first host (load(), connect()).
  Status start();
  // The live connection. A dead host is restarted when `restart` and the restart budget
  // allows (after the backoff); otherwise Unavailable with why it ended. A remote peer is
  // reconnected per its policy whatever `restart` says; once a reconnection gave up, only a
  // call with `restart` (a new run, a new instance) tries again.
  Result<std::shared_ptr<Connection>> connection(bool restart);
  // Whether a restart (a remote peer: a reconnection) is left.
  bool can_restart() const;
  // The live connection, if any (never waits for a restart).
  std::shared_ptr<Connection> current() const;
  // The latest connection, live or dead (null once stopped).
  std::shared_ptr<Connection> latest() const;
  // Stops the host (unload, destruction).
  void stop() noexcept;

  // Called by a dying connection.
  void on_death(const Connection& connection, const Status& reason) noexcept;
  // Log record (component "<component>:<name>") and EventKind::PluginProcess event.
  void report(LogLevel level, const std::string& message, const Status& error) noexcept;
  // A host's log line (stdout/stderr or a Log message outside of calls).
  void log_line(LogLevel level, std::string_view component,
                std::string_view message) const noexcept;

  const ProcessPluginOptions& options() const noexcept { return options_; }
  const RemoteSettings& remote() const noexcept { return remote_; }
  // The catalog artifact reads are served from; nullptr when the hosts may not read any.
  const ArtifactCatalog* artifacts() const noexcept {
    return artifacts_.has_value() ? &*artifacts_ : nullptr;
  }
  const std::string& library() const noexcept { return library_; }
  const std::string& host_executable() const noexcept { return host_; }
  const std::string& noun() const noexcept { return labels_.noun; }
  // "<component>:<name>".
  std::string component() const;
  // The plugin's manifest name (the library's file name, or the endpoint, before the first
  // handshake).
  std::string name() const;
  // The handshake of the first host: plugin info and node types.
  const HelloReply& first() const noexcept { return first_; }
  // The handshake of the current host.
  HelloReply current_reply() const;
  ProcessPluginInfo info() const;
  std::string last_failure() const;
  std::atomic<std::int64_t>& instances() noexcept { return instances_; }

  // Transport counters (E5), kept across connections: the control channel's and the data
  // channel's (remote peers). Channels count into them from their creation.
  TransportCounters& counters(bool data) noexcept {
    return data ? data_counters_ : control_counters_;
  }
  TransportMetrics transport_metrics() const;

  // Remote: paces `bytes` sent (`outbound`) or received to the bandwidth limit; false when
  // `connection` died while waiting.
  bool pace(std::uint64_t bytes, bool outbound, const Connection& connection);
  RemoteCounters counters() const;
  // Remote: an activation in flight was resent after a reconnection, or lost with `packets`
  // input packets.
  void count_resent() noexcept;
  void count_lost(std::uint64_t packets) noexcept;

 private:
  Result<std::shared_ptr<Connection>> launch(std::uint32_t generation, HelloReply& reply);
  // connection() of a remote peer whose session died, with mutex_ held by `lock`.
  Result<std::shared_ptr<Connection>> reconnect(std::unique_lock<std::mutex>& lock, bool restart);
  // Waits `ns` unless the plugin stops (false then), with mutex_ held by `lock`.
  bool pause(std::unique_lock<std::mutex>& lock, std::int64_t ns);

  const std::string library_;
  const ProcessPluginOptions options_;
  std::string host_;
  // Guarded by mutex_.
  std::string name_;
  std::shared_ptr<detail::EventBus> bus_;
  const Launcher launcher_;
  const Labels labels_;
  const RemoteSettings remote_;
  const std::optional<ArtifactCatalog> artifacts_;
  // Offered codecs and bindings (set_codecs()), at most kMaxCodecs.
  std::vector<std::shared_ptr<const Codec>> codecs_;
  std::vector<CodecBinding> bindings_;
  HelloReply first_;
  std::atomic<std::int64_t> instances_{0};

  mutable std::mutex mutex_;
  std::condition_variable restarted_;
  bool restarting_ = false;
  // stop() was called: a reconnection in progress gives up.
  bool stopping_ = false;
  std::shared_ptr<Connection> connection_;
  std::uint32_t generation_ = 0;
  std::uint32_t restarts_ = 0;
  std::string last_failure_;
  HelloReply current_;
  // Remote: the last reconnection gave up (why), and what happened to the sessions.
  bool gave_up_ = false;
  Status gave_up_status_;
  RemoteCounters counters_;
  TransportCounters control_counters_;
  TransportCounters data_counters_;
  std::unique_ptr<RateLimiter> send_rate_;
  std::unique_ptr<RateLimiter> receive_rate_;
};

}  // namespace fe::process_plugin
