// Process plugins (PRD §15.3; optional module fe_process_plugins, FE_WITH_PROCESS_PLUGINS).
//
// A process plugin is a dynamic library plugin (flowengine/plugin_loader.h, the same C ABI
// and the same node types) run in a separate plugin host process, flowengine-plugin-host,
// so that its crashes, leaks and dependencies stay out of the engine process (FR-SEC-006:
// untrusted plugins run out of process; NFR-STAB-002). The host loads the library with the
// B7 loader and its checks; the engine registers each node type it serves in a
// NodeRegistry as an ordinary fe::Node adapter, so scheduling, Input Groups, checkpoints,
// freeze, operations, metrics and events treat it like a local node type (FR-PLUGIN-001).
//
// Channel (FR-IPC-001): a Unix domain socket in a private directory (macOS, Linux) or a
// local-only named pipe (Windows), with a versioned handshake that negotiates the protocol
// version, capabilities (cancel, checkpoint, operations, config updates, freeze) and the
// message size limit (FR-PLUGIN-002), then configuration, Node calls, Operations,
// heartbeats both ways, cancellation and structured errors (Status code and message).
// Data (FR-IPC-002): packet header, metadata and payloads are copied through the channel,
// payload bytes in chunks of ProcessPluginOptions::chunk_bytes; every payload the engine
// sends or receives is counted as one copy with CopyReason::Ipc
// (ProcessPluginOptions::copy_stats). Zero-copy transfer (FR-IPC-004) is an optional
// extension, off by default (build option FE_WITH_SHM_IPC, docs/shm-ipc-admission.md): with
// it, payloads of MemoryDomain::SharedMemory pools reach a host that supports it without a
// copy ("shared-memory" in ProcessPluginInfo::capabilities); everything else is copied as
// above. Flow control is credit based: a node instance has at most max_inflight_bytes of
// input payloads in the host, and an activation at most the same of unacknowledged outputs, so a
// slow host makes the engine wait instead of buffering (NFR-STAB-003).
//
// Transport metrics (FR-OBS-006): ProcessPluginInfo::transport and NodeMetrics::transport
// report the heartbeat round-trip time, the measured bandwidth, the bytes and frames and the
// time spent serializing and deserializing, per connection (flowengine/transport_metrics.h,
// docs/plugin-sdk.md "Transport metrics").
//
// Process management (FR-IPC-003): the loader starts the host, detects its exit or crash
// (end of the channel, the exit status) and missed heartbeats (it then kills the host),
// captures its stdout/stderr into the log sink (component "plugin-host:<name>"), applies
// memory, CPU time, open files, file size, processes and CPU bandwidth limits where the OS
// can enforce them and reports the others, bounds each call's time (FR-SEC-009), and has the
// host place its worker threads per host_domain (FR-CPU-009). With the build option
// FE_WITH_SANDBOX (off by default; docs/sandbox-admission.md) it also confines the host with
// the OS sandbox (SandboxOptions; FR-SEC-006), before the plugin's code is loaded.
// Every start, exit, crash, restart and refusal is published as EventKind::PluginProcess
// on the event stream of the engine given to the loader.
//
// What happens to node instances when their host fails (PluginFailurePolicy):
//
//   policy    activation in flight         later calls in the run        host restart
//   FailRun   fails with why the host      fail (Unavailable)            at the next run's
//             ended (Unavailable; DeadlineExceeded for missed heartbeats or a call
//             overdue after a cancel; DataLoss for a protocol violation)
//                                                                         start
//   Restart   lost: returns OK without     run on the restarted host     at once (the next
//             outputs, logged as Error     (instances re-created fresh:  call), at most
//                                          state is not carried over)    max_restarts
//   Bypass    lost: returns OK without     return OK without outputs     at the next run's
//             outputs, logged as Error     (the node is bypassed)        start
//
// A host is restarted at most max_restarts times over the loader's lifetime; once none is
// left every policy behaves as FailRun. A call that has not returned the heartbeat timeout
// after its node was cancelled (run cancel, activation or lifecycle timeout) ends by
// killing the host: unlike in-process code, a process can be stopped. Validating
// parameters (graph builds) may restart a dead host under every policy. Restarted instances replay
// create, configure, prepare, initialize_state (with the records the instance was initialized
// with), warmup and, during a run, start. Buffers of an activation in flight are released when it
// ends, whatever the host did. Calls other than activations fail with Unavailable when the host is
// down, except stop(), abort_freeze() and abort_update(), which succeed (there is nothing left to
// undo in a dead host).
//
// Not supported out of process: ExternalAsync node types (as for dynamic plugins), and
// Node::export_artifact (dynamic plugins have none). A plugin's packet emit errors other
// than Cancelled surface when its activation completes, not from the emit call.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/log.h"
#include "flowengine/node_registry.h"
#include "flowengine/plugin_loader.h"
#include "flowengine/status.h"
#include "flowengine/transport_metrics.h"

namespace fe {

// Protocol version of the engine/host channel and the oldest one this build speaks.
inline constexpr std::uint32_t kProcessPluginProtocolVersion = 8;
inline constexpr std::uint32_t kOldestProcessPluginProtocolVersion = 1;

enum class PluginFailurePolicy : std::uint8_t {
  FailRun = 0,
  Restart = 1,
  Bypass = 2,
};

std::string_view plugin_failure_policy_name(PluginFailurePolicy policy) noexcept;

// OS sandbox of a plugin host (D13, FR-SEC-006). Only a build with FE_WITH_SANDBOX applies
// one; docs/plugin-sdk.md "Sandbox" lists what each platform enforces.
enum class SandboxLevel : std::uint8_t {
  // Nothing beyond the resource limits.
  None = 0,
  // The plugin's declared needs (SandboxOptions): the network it declared, writes only in its
  // scratch directory, no other program started (exec). A refused call fails with a
  // permission error the plugin sees.
  Standard = 1,
  // Standard, and reads only from the system's libraries, the plugin's and the host's
  // directories, read_paths and the scratch directory; no child processes. On Linux a system
  // call outside the allowlist ends the host (the failure policy then applies).
  Strict = 2,
};

// The network a sandboxed plugin needs: none (local IPC only), outbound connections, or any
// (listening too).
enum class SandboxNetwork : std::uint8_t {
  None = 0,
  Outbound = 1,
  Any = 2,
};

// What a load does when the platform or the build cannot enforce every restriction of the
// level: fail (nothing stays running), or run with what applied, reported in
// ProcessPluginInfo::sandbox_unsupported.
enum class SandboxFailurePolicy : std::uint8_t {
  Fail = 0,
  Degrade = 1,
};

// "none", "standard", "strict"; "none", "outbound", "any".
std::string_view sandbox_level_name(SandboxLevel level) noexcept;
std::string_view sandbox_network_name(SandboxNetwork network) noexcept;

struct SandboxOptions {
  SandboxLevel level = SandboxLevel::None;
  SandboxNetwork network = SandboxNetwork::None;
  // The one directory (with its subtree) the plugin may write in; empty = none. An existing
  // directory.
  std::string scratch_dir;
  // Strict: further files or directories the plugin reads (data, models).
  std::vector<std::string> read_paths;
  SandboxFailurePolicy on_unsupported = SandboxFailurePolicy::Fail;
};

struct ProcessPluginOptions {
  // The plugin host executable; empty = default_plugin_host_path().
  std::string host_executable;
  // Checks the host makes before it loads the library (safe mode, SHA-256 allowlist, build
  // mode; see flowengine/plugin_loader.h). Safe mode refuses in the engine process already;
  // the code signature (require_signature, signature_requirement) is checked in the engine
  // process before every start of a host, and only the allowlist makes a plugin trusted
  // (see `sandbox`).
  PluginLoaderOptions loader;
  PluginFailurePolicy on_failure = PluginFailurePolicy::FailRun;
  std::uint32_t max_restarts = 3;
  // Wait before restart attempt n: n x restart_backoff_ns.
  std::int64_t restart_backoff_ns = 50'000'000;
  // Both sides send a heartbeat every interval; a side that hears nothing for the timeout
  // gives up on the other (the engine kills the host, the host exits).
  std::int64_t heartbeat_interval_ns = 200'000'000;
  std::int64_t heartbeat_timeout_ns = 5'000'000'000;
  // From starting the host to the end of the handshake.
  std::int64_t start_timeout_ns = 10'000'000'000;
  // Largest message (head and payload bytes each); the host must accept it. 4 KiB to
  // 256 MiB. With codecs (protocol 8) the payload bytes that travel are the encoded ones, and
  // the decoded bytes of a frame stay within it too.
  std::size_t max_message_bytes = std::size_t{64} << 20U;
  // Payload bytes per write (>= 4 KiB).
  std::size_t chunk_bytes = std::size_t{256} << 10U;
  // Per node instance: input payload bytes in the host at once, and per activation the
  // emitted payload bytes not yet taken by the engine (a single larger packet still
  // passes alone).
  std::size_t max_inflight_bytes = std::size_t{64} << 20U;
  // Resource limits of the host process; 0 = none. See ProcessPluginInfo for what applied
  // and docs/plugin-sdk.md for where each is enforced.
  std::uint64_t max_memory_bytes = 0;
  std::int64_t max_cpu_time_ns = 0;
  // Open files (descriptors), and the size of any file the host writes: a write past it ends
  // the host (SIGXFSZ), which the failure policy handles.
  std::uint64_t max_open_files = 0;
  std::uint64_t max_file_bytes = 0;
  // Processes of the host (Linux: threads included, through a delegated cgroup; Windows: the
  // host included) and its CPU bandwidth in thousandths of a CPU (Linux, delegated cgroup).
  std::uint64_t max_processes = 0;
  std::uint64_t max_cpu_millicores = 0;
  // A call (activation, lifecycle step, operation) without its reply this long is cancelled
  // and fails with DeadlineExceeded; a host that has not returned heartbeat_timeout_ns later
  // is killed and on_failure applies. Enforced by the engine; 0 = no bound.
  std::int64_t call_timeout_ns = 0;
  // The OS sandbox of the host. In a build with FE_WITH_SANDBOX a plugin without a SHA-256
  // allowlist (loader.sha256_allowlist, which pins the library the host may load) is
  // untrusted and runs at least at SandboxLevel::Standard (FR-SEC-006); a build without it
  // applies none and reports the requested level unsupported.
  SandboxOptions sandbox;
  // The host's worker threads (`workers`, >= 1) and their CPU placement and QoS, applied in
  // the host exactly as for an execution domain (flowengine/cpu.h; FR-CPU-009). The
  // Restrict failure policy Fail makes the load fail. active_phases and use_released_cpus
  // must stay unset (InvalidArgument): the host's workers are always active.
  ExecutionDomainOptions host_domain = default_host_domain();
  // Receives the host's stdout/stderr lines and the loader's process messages; null = the
  // default sink.
  LogSink* log_sink = nullptr;
  // Counts the payloads the engine sends to the host (CopyReason::Ipc), and those it
  // receives when receive_pool is invalid; null = global_copy_stats().
  CopyStats* copy_stats = nullptr;
  // Pool the payloads received from the host are copied into; the copies count in its
  // CopyStats, as for every pool. If invalid, the loader creates one with lazily allocated
  // size classes up to 256 MiB per payload, counting in copy_stats. A payload the pool
  // cannot serve ends the host like a protocol violation (the stream cannot continue
  // mid-frame). Received outputs stay in the pool while anything downstream holds them
  // (queues after a node that forwards them, collected single-shot outputs), so unlike an
  // fe.transfer node's pool it is not backpressure: a full pool ends the host with
  // ResourceExhausted naming the pool. Size its max_blocks for what the consumers keep.
  BufferPool receive_pool;

  static ExecutionDomainOptions default_host_domain() {
    ExecutionDomainOptions domain;
    domain.name = "plugin-host";
    domain.workers = 4;
    return domain;
  }
};

struct ProcessPluginInfo {
  // As the host's loader reported it.
  PluginInfo plugin;
  std::string host_executable;
  // Process ID of the current host (0 while none runs).
  std::int64_t pid = 0;
  std::uint32_t protocol_version = 0;
  std::uint64_t max_message_bytes = 0;
  // Negotiated capabilities: "cancel", "checkpoint", "operations", "config-update",
  // "freeze", "shared-memory" when payloads may travel without a copy (FE_WITH_SHM_IPC), and
  // "artifact-read" when the plugin can read the engine's artifacts by handle (D8).
  std::vector<std::string> capabilities;
  // Codecs the engine and the host share (protocol 8, FR-DATA-032), "name/version"
  // ("fe.lz/1"): the payloads of data types bound to one of them (NodeRegistry::codecs() of
  // the loader's registry when the plugin was loaded) cross encoded. Empty with an older host.
  std::vector<std::string> codecs;
  // Resource limits in effect in the host, and requested ones the OS cannot enforce there.
  std::vector<std::string> limits_applied;
  std::vector<std::string> limits_unsupported;
  // The sandbox level the host runs at (None when nothing applied), the sandbox measures in
  // effect, and the requested ones the platform or the build cannot enforce, with the reason.
  SandboxLevel sandbox = SandboxLevel::None;
  std::vector<std::string> sandbox_applied;
  std::vector<std::string> sandbox_unsupported;
  // Placement of the host's workers (as DomainMetrics::cpu).
  CpuMetrics host_cpu;
  PluginFailurePolicy on_failure = PluginFailurePolicy::FailRun;
  // Restarts so far, and why the last host ended (empty while the first one runs).
  std::uint32_t restarts = 0;
  std::string last_failure;
  bool running = false;
  // The connection to the host (E5, FR-OBS-006): round-trip time of the heartbeats, measured
  // bandwidth, bytes, frames and serialization time. Counters run across restarts; the
  // round-trip and bandwidth windows start over with each host. See
  // flowengine/transport_metrics.h for what each figure measures.
  TransportMetrics transport;
};

// Starts plugin hosts and registers their node types into `registry`, which must outlive
// the loader. Thread-safe. Node instances and graph revisions may outlive the loader: a
// host keeps running until nothing references its plugin any more.
class ProcessPluginLoader {
 public:
  // `engine` (optional) receives EventKind::PluginProcess events, and its artifact catalog
  // serves the artifact reads of the plugins (docs/plugin-sdk.md "Artifacts"; none without
  // it). It may be destroyed before the loader (events are then dropped).
  explicit ProcessPluginLoader(NodeRegistry& registry, const Engine* engine = nullptr);
  ~ProcessPluginLoader();
  ProcessPluginLoader(const ProcessPluginLoader&) = delete;
  ProcessPluginLoader& operator=(const ProcessPluginLoader&) = delete;
  ProcessPluginLoader(ProcessPluginLoader&&) = delete;
  ProcessPluginLoader& operator=(ProcessPluginLoader&&) = delete;

  // Starts a host for the library at `path` and registers its node types. Fails with the
  // host's status for a library its loader refuses (the codes of PluginLoader::load()),
  // PermissionDenied in safe mode, InvalidArgument for bad options, NotFound when the host
  // executable does not exist, Unavailable when the host cannot be started or exits early,
  // DeadlineExceeded when the handshake takes longer than start_timeout_ns,
  // FailedPrecondition when the sandbox cannot be enforced under SandboxFailurePolicy::Fail,
  // FailedPrecondition for a protocol version mismatch, DataLoss for a host that breaks the
  // protocol, AlreadyExists for a plugin name or node type ID already registered. Nothing
  // stays registered or running when it fails.
  Result<ProcessPluginInfo> load(const std::string& path, ProcessPluginOptions options = {});
  // Unregisters the plugin's node types and stops its host. NotFound for an unknown name;
  // FailedPrecondition while node instances or graph revisions use it (it then stays).
  Status unload(std::string_view name);
  std::vector<ProcessPluginInfo> plugins() const;
  Result<ProcessPluginInfo> info(std::string_view name) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// flowengine-plugin-host next to the running executable (".exe" on Windows); empty when
// the executable's location is unknown.
std::string default_plugin_host_path();

}  // namespace fe
