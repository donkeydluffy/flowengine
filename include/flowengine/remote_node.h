// Remote nodes (PRD §15.4; optional module fe_remote, FE_WITH_REMOTE).
//
// A remote node is a node type served by flowengine-remote-host on another machine (a GPU
// host, an edge device): the host loads a plugin library with the same C ABI as dynamic and
// process plugins, and the engine registers each node type it serves in a NodeRegistry as an
// ordinary fe::Node adapter, so scheduling, Input Groups, checkpoints, freeze, operations,
// metrics and events treat it like a local node type (FR-PLUGIN-001). The engine connects to
// an explicit endpoint ("host:port"), point to point, without discovery or routing (fixed
// peer, FR-REMOTE-002). Android and iOS connect to remote hosts like the desktop platforms;
// the remote host itself runs on Windows, macOS and Linux.
//
// Session (FR-REMOTE-001): two TCP connections bound by the session token of the
// handshake. The control connection carries the versioned handshake (protocol version,
// capabilities, message limit; FR-PLUGIN-002), the lifecycle and configuration calls,
// Operations, heartbeats, cancellation and structured errors; the data connection carries the
// activations: packet header, metadata and payloads in chunks of chunk_bytes, every payload
// counted as one copy with CopyReason::Ipc (copy_stats). Both use the frame format of process
// plugins (one protocol, one credit and cancellation semantics).
//
// Transport metrics (FR-OBS-006): RemotePeerInfo::transport and NodeMetrics::transport report
// the heartbeat round-trip time, the measured bandwidth, the bytes and frames and the time
// spent serializing and deserializing, for the control and the data connection separately
// (flowengine/transport_metrics.h, docs/plugin-sdk.md "Transport metrics").
//
// Flow control and timeouts (FR-REMOTE-003): each node instance has at most
// credit_window_bytes of inputs in the remote host and each activation at most as many
// unacknowledged outputs (credit); the whole session has at most max_inflight_bytes of inputs
// in flight (RemotePeerInfo::peak_inflight_bytes). Connecting, the handshake, every call
// (call_timeout_ns) and the heartbeats both ways have timeouts. Cancelling a run or a node is
// sent at once on the control connection; a call still running heartbeat_timeout_ns later
// ends the session, so a remote host cannot hold a run.
//
// Limits (FR-SEC-009): the remote host applies its operator's limits, per host (sessions at
// once, memory, CPU time) and per session (bandwidth, call time, idle time, resume window), and
// reports them in RemotePeerInfo::limits_applied; max_bandwidth_bytes_per_s paces the engine's
// side.
//
// Reconnection (FR-REMOTE-003): when the session is lost (the peer disconnects or is killed,
// misses its heartbeats, or a cancelled call does not return), the next call reconnects per
// RemoteReconnectPolicy and presents the session token. The host resumes the same session
// when it still holds it (node instances and their state are kept) or starts a new one (it
// restarted, or the session expired): the engine reports which (RemotePeerInfo, an
// EventKind::PluginProcess event). On a new session a Stateless node instance is created again
// and goes on; any other node fails the run in progress ("its state is gone"), like a process
// plugin restarted under FailRun. A protocol violation (DataLoss) is reconnected too. When the
// attempts are used up, calls fail with Unavailable; the next run tries again.
//
// Resend (FR-REMOTE-004): never exactly-once. An activation in flight when the session is
// lost is resent after the reconnection only if the node type declares
// RecoveryCapability::TransactionalIdempotent (a remote Source also needs a recoverable
// source_recovery, since its position lives in the remote host) and its instance goes on;
// the engine still holds its inputs. Packets it emitted before the loss were delivered and are
// not taken back, so a resend may deliver some again (at-least-once: the declaration says that
// is harmless). Any other activation in flight is lost: its inputs are not resent
// (at-most-once), RemotePeerInfo counts it, and on_failure decides: FailRun fails the run
// with the loss, Continue logs it and the run goes on. Session events are published as
// EventKind::PluginProcess.
//
// Security (FR-REMOTE-005): the connections are not encrypted and not authenticated. An
// endpoint outside the loopback interface is refused (PermissionDenied) unless
// trusted_network says the network is trusted or a gateway (WireGuard, stunnel, an SSH
// tunnel) encrypts it; see docs/remote-nodes.md.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/copy_stats.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/log.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/transport_metrics.h"

namespace fe {

// How a lost session is re-established (FR-REMOTE-003).
struct RemoteReconnectPolicy {
  // Attempts per loss; 0 = never reconnect (calls fail until disconnect() and connect()).
  std::uint32_t max_attempts = 5;
  // Wait before the second attempt, doubled before each later one up to max_backoff_ns.
  std::int64_t backoff_ns = 200'000'000;
  std::int64_t max_backoff_ns = 2'000'000'000;
  // No attempt starts later than this after the first one.
  std::int64_t deadline_ns = 10'000'000'000;
};

// What an activation lost with its session does to the run (FR-REMOTE-004).
enum class RemoteFailurePolicy : std::uint8_t {
  // The run fails with why the session was lost.
  FailRun = 0,
  // The loss is logged and counted (RemotePeerInfo::activations_lost); the activation returns
  // without outputs and the run goes on (at-most-once).
  Continue = 1,
};

// Protocol version of the engine/remote host session (the process plugin protocol) and the
// oldest one a remote host speaks (the one that gained the session fields).
inline constexpr std::uint32_t kRemoteProtocolVersion = 8;
inline constexpr std::uint32_t kOldestRemoteProtocolVersion = 3;

struct RemoteNodeOptions {
  // The endpoint may be outside the loopback interface: the network is trusted, or a gateway
  // encrypts the connection. Without it such an endpoint is refused.
  bool trusted_network = false;
  // Establishing each TCP connection, and the handshake of both.
  std::int64_t connect_timeout_ns = 5'000'000'000;
  std::int64_t handshake_timeout_ns = 10'000'000'000;
  // Both sides send a heartbeat every interval on both connections; a side that hears
  // nothing on one of them for the timeout ends the session. A cancelled call still running
  // the timeout later ends it too.
  std::int64_t heartbeat_interval_ns = 200'000'000;
  std::int64_t heartbeat_timeout_ns = 5'000'000'000;
  // A call without its reply after this long is cancelled and fails with DeadlineExceeded;
  // 0 = no bound (activation and lifecycle timeouts of the graph still apply).
  std::int64_t call_timeout_ns = 0;
  // Largest message (head and payload bytes each); the remote host must accept it. 4 KiB
  // to 256 MiB.
  std::size_t max_message_bytes = std::size_t{64} << 20U;
  // Payload bytes per write (>= 4 KiB).
  std::size_t chunk_bytes = std::size_t{256} << 10U;
  // Per node instance: input payload bytes in the remote host at once, and per activation
  // the emitted payload bytes not yet taken by the engine (a single larger packet still
  // passes alone).
  std::size_t credit_window_bytes = std::size_t{64} << 20U;
  // Per session: input payload bytes in flight across every node instance (a single larger
  // activation still passes alone); 0 = only the per-instance credit.
  std::size_t max_inflight_bytes = std::size_t{256} << 20U;
  // Reconnection after the session is lost, and what a lost activation does to the run.
  RemoteReconnectPolicy reconnect;
  RemoteFailurePolicy on_failure = RemoteFailurePolicy::FailRun;
  // Payload bytes per second each way that the engine sends and takes (FR-SEC-009); the remote
  // host may apply a lower limit of its own (RemotePeerInfo::limits_applied); 0 = unlimited.
  std::uint64_t max_bandwidth_bytes_per_s = 0;
  // The remote host's worker threads (`workers`, >= 1), placed by the remote host on its own
  // CPUs (FR-CPU-009: CPU selectors are resolved there, not here). active_phases and
  // use_released_cpus must stay unset (InvalidArgument): the host's workers are always active.
  ExecutionDomainOptions host_domain = default_host_domain();
  // Receives the session's messages and the remote host's log lines; null = the default sink.
  LogSink* log_sink = nullptr;
  // Counts the payloads the engine sends (CopyReason::Ipc), and those it receives when
  // receive_pool is invalid; null = global_copy_stats().
  CopyStats* copy_stats = nullptr;
  // Pool the received payloads are copied into; if invalid, the loader creates one with
  // lazily allocated size classes up to 256 MiB per payload.
  BufferPool receive_pool;

  static ExecutionDomainOptions default_host_domain() {
    ExecutionDomainOptions domain;
    domain.name = "remote-host";
    domain.workers = 4;
    return domain;
  }
};

struct RemotePeerInfo {
  // As given to connect().
  std::string endpoint;
  // The plugin the remote host serves, as its loader reported it.
  std::string plugin;
  std::string plugin_version;
  std::string vendor;
  std::uint32_t abi_version = 0;
  std::vector<std::string> node_types;
  // Process ID of the remote host (on its machine).
  std::int64_t pid = 0;
  std::uint32_t protocol_version = 0;
  // Negotiated capabilities: "cancel", "checkpoint", "operations", "config-update",
  // "freeze", and "artifact-read" when the plugin can read the engine's artifacts by handle
  // (D8).
  std::vector<std::string> capabilities;
  // Codecs the engine and the remote host share (protocol 8, FR-DATA-032), "name/version"
  // ("fe.lz/1"): the payloads of data types bound to one of them (NodeRegistry::codecs() of
  // the loader's registry when the peer connected) cross the data connection encoded. Empty
  // with an older host.
  std::vector<std::string> codecs;
  // The limits the remote host applies (FR-SEC-009), each with whether it holds per host or
  // per session ("bandwidth: 4194304 bytes/s each way (per session)"), and requested or
  // configured limits it could not apply.
  std::vector<std::string> limits_applied;
  std::vector<std::string> limits_unsupported;
  // Placement of the remote host's workers.
  CpuMetrics host_cpu;
  // Input payload bytes in flight now, and the most the session ever had.
  std::uint64_t inflight_bytes = 0;
  std::uint64_t peak_inflight_bytes = 0;
  // Why the session ended last (kept after a reconnection).
  std::string last_failure;
  bool connected = false;
  // Reconnections (FR-REMOTE-003): how many, how many resumed the session or started a new one
  // or gave up, and the outcome of the last: "resumed", "new", "failed" (empty: none yet).
  std::uint64_t reconnects = 0;
  std::uint64_t sessions_resumed = 0;
  std::uint64_t sessions_new = 0;
  std::uint64_t reconnects_failed = 0;
  std::string last_reconnect;
  // Activations in flight when a session was lost (FR-REMOTE-004): resent after a
  // reconnection, or lost with their input packets.
  std::uint64_t activations_resent = 0;
  std::uint64_t activations_lost = 0;
  std::uint64_t packets_lost = 0;
  // The control and data connections of the session (E5, FR-OBS-006): round-trip time of the
  // heartbeats, measured bandwidth, bytes, frames and serialization time. Counters run across
  // reconnections; the round-trip and bandwidth windows start over with each session
  // connection. See flowengine/transport_metrics.h for what each figure measures.
  TransportMetrics transport;
};

// Connects to remote hosts and registers the node types they serve into `registry`, which
// must outlive the loader. Thread-safe. Node instances and graph revisions may outlive the
// loader: a session lasts until nothing references its peer any more.
class RemoteNodeLoader {
 public:
  // `engine` (optional) receives EventKind::PluginProcess events, and its artifact catalog
  // serves the artifact reads of the remote hosts' plugins (docs/plugin-sdk.md "Artifacts";
  // none without it). It may be destroyed before the loader (events are then dropped).
  explicit RemoteNodeLoader(NodeRegistry& registry, const Engine* engine = nullptr);
  ~RemoteNodeLoader();
  RemoteNodeLoader(const RemoteNodeLoader&) = delete;
  RemoteNodeLoader& operator=(const RemoteNodeLoader&) = delete;
  RemoteNodeLoader(RemoteNodeLoader&&) = delete;
  RemoteNodeLoader& operator=(RemoteNodeLoader&&) = delete;

  // Opens a session with the remote host at `endpoint` ("host:port", "[v6 address]:port")
  // and registers its node types. Fails with InvalidArgument for a malformed endpoint or bad
  // options, PermissionDenied for a non-loopback endpoint without trusted_network,
  // Unavailable when the host cannot be reached or refuses the session (it serves as many
  // engines as its limit allows), DeadlineExceeded when connecting or the handshake takes too
  // long, FailedPrecondition for a protocol version mismatch, DataLoss for a host that breaks
  // the protocol, AlreadyExists for an endpoint already connected or a node type ID already
  // registered. Nothing stays registered or connected when it fails. The node types are
  // registered with NodeOrigin RemoteHost and the endpoint.
  Result<RemotePeerInfo> connect(const std::string& endpoint,
                                 const RemoteNodeOptions& options = {});
  // Unregisters the peer's node types and ends its session. NotFound for an unknown
  // endpoint; FailedPrecondition while node instances or graph revisions use it (it then
  // stays).
  Status disconnect(std::string_view endpoint);
  std::vector<RemotePeerInfo> peers() const;
  Result<RemotePeerInfo> info(std::string_view endpoint) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

}  // namespace fe
