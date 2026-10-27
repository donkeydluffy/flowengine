# Plugin SDK: dynamic library plugins

A plugin is a shared library that provides node types to FlowEngine through a pure C ABI
(PRD §15.2). Plugin node types have the same descriptor and lifecycle as local C++ node
types (FR-PLUGIN-001): the engine wraps each one in an ordinary `fe::Node`, so scheduling,
Input Groups, checkpoints, freeze, operations, metrics and events treat it the same way.

| File | Who uses it |
|---|---|
| `include/flowengine/plugin/abi.h` | the ABI itself: C99, no C++ or third-party types, no exceptions |
| `include/flowengine/plugin_sdk.h` | plugin authors in C++ (header-only, links nothing from FlowEngine) |
| `include/flowengine/plugin_loader.h` | hosts: `fe::PluginLoader`, `fe::sha256_file` (module `fe_plugins`) |
| `include/flowengine/process_plugin.h` | hosts running plugins out of process: `fe::ProcessPluginLoader` (module `fe_process_plugins`) |
| `examples/plugin/` | an example plugin and a run plan that uses it |

Build option `FE_WITH_PLUGINS` is ON on Windows, macOS and Linux and OFF on Android and iOS
(PRD §21). `fe_core` never depends on it. `EngineCapabilities::dynamic_plugins` is true when
the loader is linked into the program.

## Writing a plugin

In C++, derive from `fe::plugin::Node`, describe the type in a static `describe()`, and
export the manifest:

```cpp
#include "flowengine/plugin_sdk.h"

class Gain : public fe::plugin::Node {
 public:
  static fe::plugin::Status describe(const fe_host_api& api, fe_descriptor_builder* b);
  fe::plugin::Status process(fe_process_ctx* ctx) override;
};

FE_PLUGIN_ENTRY { return fe::plugin::manifest<Gain>("acme.gain", "1.0.0", "Acme"); }
```

The helper fills in the compatibility fields (ABI version, platform, architecture, pointer
size, build mode, host table size) from the plugin's own build. It catches every C++
exception in every callback and returns it as `FE_STATUS_INTERNAL` with the exception's
message, so no exception reaches the host. Build the plugin with hidden symbol visibility
(see `examples/CMakeLists.txt`). A plugin can also be written in plain C against `abi.h`;
`tests/plugins/c_plugin.c` is a complete example.

Optional capabilities are negotiated by extension ID, like CLAP extensions. A node type
returns its tables from `get_extension()`: `FE_NODE_EXT_STATE` (required for stateful node
types), `FE_NODE_EXT_OPERATIONS` (required when the type declares operations),
`FE_NODE_EXT_FREEZE`, `FE_NODE_EXT_CONFIG_UPDATE` and `FE_NODE_EXT_PARAM_VALIDATOR`. A
plugin lists the host extensions it cannot work without in its manifest. The loader refuses
a plugin when a required extension is missing or when a descriptor and its extensions do
not agree.

Ports carry `schema_id` and `schema_version` in the descriptor. A plugin does not register
schemas: the host registers them in the `NodeRegistry` the plugin's types are loaded into
(`NodeRegistry::schemas()`), and an edge into a port of a registered schema reads older
producer versions down to the schema's oldest readable one (FR-DATA-030; the compile report
lists the match per edge). The plugin ABI is unchanged.

## Ownership and zero copy

Packets and buffers cross the boundary as opaque handles to the engine's
reference-counted objects. Payload bytes are never copied (FR-PLUGIN-011).

| Handle | Rule |
|---|---|
| received as a parameter, or returned by a `proc_`/`ctx_`/`op_`/`params_`/`packet_` query | borrowed: valid until the callback returns; never release it |
| returned by `*_retain`, `*_create`, `*_acquire`, `*_publish`, `*_finish`, `packet_payload_buffer` | owned: release it exactly once (`*_release` / `builder_destroy`) |
| passed to `lease_publish` or `builder_finish` | consumed: do not use it again |

`proc_emit` shares the packet and leaves the caller's handle untouched. The host counts
every owned handle per plugin. `fe::plugin::Owned<...>` releases a handle in its
destructor.

## Loading

`fe::PluginLoader::load(path)` makes these checks, in this order, before any plugin code
runs (`plugin_loader.h` lists the status code of each):

1. Safe mode (`allow_dynamic_loading = false`, FR-SEC-010).
2. SHA-256 allowlist, if configured (FR-SEC-005). The digest is computed before the library
   is opened, with the platform API: CommonCrypto on Apple, CNG (BCrypt) on Windows, and
   the kernel crypto API (`AF_ALG`) on Linux. FlowEngine has no cryptography of its own. If
   the platform cannot hash, a configured allowlist refuses every load with
   `Unimplemented`; it is never skipped.
3. Code signature, if required (FR-SEC-005, see [Signatures](#signatures)), also before the
   library is opened.
4. The OS loader, then the `fe_plugin_entry` export and the manifest: ABI version,
   platform, architecture, pointer size, build mode (debug or release, see
   `FE_PLUGIN_BUILD_CURRENT`), host table size and required host extensions (FR-PLUGIN-012).
5. `init()`, then every node type's descriptor, which is validated exactly like a local
   node type's.

The library is hashed and checked and then opened by path, so the allowlist and the signature
hold only while nobody
less trusted than the process can write the plugin directory. A library serves one
`PluginLoader` at a time: a second loader in the same process refuses it with
`AlreadyExists`, because every load of a library shares its static state.

The library's static initializers run when the OS loader opens it, before step 4. Dynamic
libraries are trusted in-process code (FR-SEC-006). Run untrusted plugins in a separate
process ([Process plugins](#process-plugins)).

### Signatures

`PluginLoaderOptions::require_signature` makes the loader verify the library's platform code
signature before it opens it (FR-SEC-005, FR-PLUGIN-012). `signature_requirement` names what the
signature must meet and implies the check. Nothing is checked by default
(`PluginInfo::signature` is then `Unchecked`).

| Platform | API | Default requirement | `signature_requirement` |
|---|---|---|---|
| macOS | Security.framework: `SecStaticCodeCheckValidityWithErrors`, all architectures, strict validation | `anchor apple generic` (a certificate issued by Apple: Developer ID, Apple Development) | a code requirement, e.g. `anchor apple generic and certificate leaf[subject.OU] = "ABCDE12345"` to pin a team ID |
| Windows | `WinVerifyTrust` (Authenticode, `WINTRUST_ACTION_GENERIC_VERIFY_V2`), no UI | a certificate chain to a trusted root | the SHA-256 of the signer certificate (64 hex digits, of the DER encoding, e.g. `certutil -hashfile signer.cer SHA256` on a DER `.cer`) |
| Linux, Android, iOS | none | — | — |

`PluginInfo::signature` reports the result: `signed` with the signer (macOS the certificate's
subject and team ID, Windows its subject and SHA-256), or the reason for a refusal
(`PermissionDenied`): `unsigned`; `invalid` (the file changed after signing, or a malformed
signature); `untrusted` (a valid signature that does not meet the requirement: an ad-hoc or
self-signed signature, an untrusted chain, another team or publisher). Rules:

- An ad-hoc signature (`codesign -s -`, and the signature the linker adds to every arm64
  binary) has no certificate and never passes, whatever the requirement says.
- Revocation is not checked over the network (macOS `kSecCSNoNetworkAccess`; Windows
  `WTD_REVOKE_NONE` with cached URL retrieval only), so a machine without network access
  verifies the same way. A revoked certificate passes until the platform learns of it offline.
- The allowlist and the signature are independent: when both are configured, both must pass.
- Linux, Android and iOS have no code signing API: a required signature refuses every load
  with `Unimplemented`; pin the library with `sha256_allowlist` instead.
- An invalid `signature_requirement` (macOS: not a code requirement; Windows: not 64 hex
  digits) fails the load with `InvalidArgument`.
- Process plugins: the engine checks the signature before every start of a plugin host
  (restarts too), since the platform's verification needs system services a sandboxed host may
  not reach; the host still checks the allowlist itself. Only the allowlist makes a process
  plugin trusted for the [sandbox](#process-plugins) rule; a signature does not.
- The compile report shows the result per plugin and plugin host (`signature` of the boundary:
  `unchecked`, `signed (<signer>)`).

`flowengine-service --safe-mode` (production safe mode, FR-SEC-010) requires signed plugins:
it sets `require_signature` unless `--plugin-sha256` pins the plugins, in which case the pin
governs (a pin names the exact library, and it is the only way on Linux). It does not set
`allow_dynamic_loading = false`. `--plugin-sha256 <digest>` (repeatable) sets the allowlist and
`--plugin-requirement <text>` the requirement. `flowengine-remote-host` takes
`--plugin-sha256`, `--require-signed-plugin` and `--plugin-requirement` for the library it
serves ([remote-nodes.md](remote-nodes.md#running-a-remote-host)); an engine does not see a
remote plugin's signature.

Upgrade note (D14): before D14, `--safe-mode` did not check signatures, so a service started
with `--safe-mode --plugin <library>` and no `--plugin-sha256` worked with unsigned plugins.
Now it fails to start (exit code 2) with `PermissionDenied` for an unsigned or untrusted
library, and on Linux, Android and iOS with `Unimplemented` for every library (no code signing
API). Fix it by pinning each plugin with `--plugin-sha256 <digest>` (the only way on Linux), or
by signing it so that it meets the requirement (macOS, Windows).

`unload(name)` refuses while node instances, graph revisions (they keep copies of the
node factories) or plugin-owned handles exist, and reports what remains (FR-PLUGIN-013).
The CLI loads plugins for `validate`, `report`, `diff`, `run` and `types` with
`--plugin <library>`. Documents refer to plugin node types by type ID, the same way as to
local types.

## Process plugins

The same library can run in a separate plugin host process instead (PRD §15.3): its crashes,
leaks and dependencies stay out of the engine process, which is how untrusted plugins must
run (FR-SEC-006). `fe::ProcessPluginLoader` (`include/flowengine/process_plugin.h`, module
`fe_process_plugins`, build option `FE_WITH_PROCESS_PLUGINS`) starts
`flowengine-plugin-host`, which loads the library with the loader above, with the same
checks (safe mode, allowlist, build mode), and registers its node types in the engine's
registry. Nothing changes for the plugin: the host drives it through the same C ABI and node
adapter, and the engine schedules the remote types like local ones (FR-PLUGIN-001).
`EngineCapabilities::process_plugins` is true when the loader is linked in. The option is
ON on Windows, macOS and Linux and OFF on Android and iOS (PRD §21: conditional on Android,
not a baseline on iOS).

```cpp
fe::NodeRegistry registry;
fe::ProcessPluginLoader loader(registry, engine.get());  // the engine receives the events
fe::ProcessPluginOptions options;
options.on_failure = fe::PluginFailurePolicy::Restart;
options.max_memory_bytes = 2ULL << 30;
auto info = loader.load("plugins/libacme_vision.so", options);
```

The CLI runs a plugin out of process with `--process-plugin <library>` (and
`--plugin-host <executable>` when the host is not next to the CLI).

**Channel and protocol** (FR-IPC-001, FR-PLUGIN-002). A Unix domain socket in a private
0700 directory (macOS, Linux) or a named pipe that refuses remote clients (Windows); the
engine accepts only the host process it started where the OS reports the peer's process
ID. The framing is self-written (`src/process_plugin/protocol.h`): a 32-byte header, the
message fields, then the payload bytes. The handshake negotiates the protocol version
(`fe::kProcessPluginProtocolVersion`, independent of the ABI version), the message size
limit, chunk size and credit window, and the capabilities the node types need (cancel,
checkpoint, operations, config updates, freeze), and reports the plugin, its descriptors,
the resource limits in effect and the host's CPU placement. From protocol version 2 both
sides also state the transport (Unix socket, named pipe or TCP), transport capability bits
(shared memory: offered only by builds with `FE_WITH_SHM_IPC`, see below; artifact reads, see
[Artifacts](#artifacts); the bit table is in [remote-nodes.md](remote-nodes.md#session-and-protocol))
and the message limit the host
accepts (for now the engine's). Protocol version 3 adds the session fields: the role of the
connection (control or data) and a session token, which bind the two connections of a
[remote node](remote-nodes.md) session. A plugin host has only one connection, so it states
the control role and token 0. A remote node's control connection that presents a token asks
the remote host to resume that session (C3). Protocol version 4 adds the further resource
limits to the engine's `Hello` (D12, below), 5 the sandbox (D13), 6 changes how payload
bytes are written: sequence numbers and chunk checksums (below), 7 appends the
[determinism declaration](#declared-non-determinism) of every node type to `HelloReply`, and 8
the [codecs](#codecs) both ends share. An older host or engine still connects and
omits the fields of the newer versions; the engine reports the limits an older host was not
told of in `limits_unsupported`. Then every `fe::Node` call is a
request with a reply carrying a Status code and message; heartbeats run both ways;
`on_cancel()` is a Cancel message the host serves at once. The engine checks every inbound
frame against the negotiated limits before allocating anything and decodes every field
with bounds checks: a host that breaks the protocol is killed (`DataLoss`).

**Data** (FR-IPC-002). Packet header, metadata and payloads are copied through the channel;
payload bytes are written in chunks (`chunk_bytes`) and land in buffers of the receiver's
pool (`receive_pool`). The engine counts every payload it sends or receives as one copy
with `CopyReason::Ipc` (`copy_stats`). Flow control is by credit: a node instance has at
most `max_inflight_bytes` of inputs in the host, and an activation at most as many
unacknowledged output bytes, so a slow host or a slow downstream makes the other side wait
instead of buffering (NFR-STAB-003). Credit does not cover what consumers keep: received
outputs stay in the engine's `receive_pool` while anything downstream holds them, and an
output the full pool cannot take ends the host (`ResourceExhausted` naming the pool and
`ProcessPluginOptions::receive_pool`), so size its `max_blocks` for what the consumers keep.
The same holds on the host's side: inputs land in the host's own receive pool (not
configurable: 4096 buffers up to 64 KiB, 1024 up to 1 MiB, fewer for larger payloads), and
credit bounds only the inputs in flight. A plugin node that keeps inputs past its activation
(in state or a cache) holds those buffers, and an input the full pool cannot take ends the
host.

**Sequence numbers and chunk checksums** (FR-DATA-021, protocol version 6). Each payload that
travels through the channel gets a sequence number (counted per connection and direction,
from 0, across frames), and each chunk it is written in carries a 20-byte header: the payload
sequence number, the chunk's index within the payload, its length and a CRC32C
(Castagnoli) of the header and the chunk's bytes. The receiver checks all four before it
uses the bytes. A flipped bit, a repeated, skipped or reordered chunk, and a payload or frame
that is lost, repeated or out of order are protocol violations like a malformed header:
`DataLoss`, the connection is unusable, and the engine kills the host (`EventKind::PluginProcess`
"broke the protocol") while a host ends with exit code 2 (a remote host ends the session).
A stream socket does not reorder or corrupt bytes by itself; the checks catch a bug in a
sender or a relay in between, and memory or link faults that slip past the transport's own
checksum, before a damaged payload reaches a node. The cost is 20 bytes per chunk (0.008% of
the default 256 KiB chunk) and one CRC32C pass over each payload on each side (hardware
instructions on AArch64 builds that have them and on x86-64 CPUs with SSE4.2, a table-driven
software loop elsewhere; [benchmarking.md](benchmarking.md#chunk-checksum-overhead-e3-protocol-version-6)
lists the measured overhead).
Negotiation is by version: both ends use the chunk headers when the `HelloReply` version is 6
or later (the host answers the smaller of the engine's `max_version` and its own). A host or
engine of version 5 or earlier neither writes nor expects them, so an older peer still
connects and runs, without the checks; `ProcessPluginInfo::protocol_version` (and
`RemotePeerInfo::protocol_version`) tells which one a session got, and
`flowengine-remote-host --max-protocol-version 5` keeps a remote host on the old layout. The
checksum protects the bytes between the two channel ends, not what a plugin does with them,
and a CRC32C detects accidents, not an attacker (it is not a MAC; the transport's trust model
is unchanged, see [remote-nodes.md](remote-nodes.md)).

<a id="codecs"></a>**Codecs** (E10, FR-DATA-032, FR-DATA-022, protocol version 8). Payloads can
cross the connection encoded by a codec bound to their data type: `NodeRegistry::codecs()`
(`include/flowengine/codec.h`) holds the codecs (the SDK ships `fe.lz`, a self-written LZ77
block compressor, [recording-format.md](recording-format.md#codec-felz-version-1)) and binds
schema IDs to them:

```cpp
fe::NodeRegistry registry;
registry.codecs().bind(kPointCloudSchema, fe::kLzCodecName);  // PacketHeader::schema_id
fe::ProcessPluginLoader loader(registry);                     // or fe::RemoteNodeLoader
auto info = loader.load(path, options);                        // info->codecs == {"fe.lz/1"}
```

The engine's `Hello` offers every codec of the loader's registry (name and version) and the
bindings in force when the plugin is loaded (a remote peer: connected; later `bind()` calls
apply to the next load). The host answers with the offered codecs it has too, same name and
version; `ProcessPluginInfo::codecs` and `RemotePeerInfo::codecs` list them (`"fe.lz/1"`). From
then on, on either side, a payload whose packet's `PacketHeader::schema_id` is bound to a shared
codec travels encoded, in both directions: the inputs the engine sends and the outputs the host
emits. Every payload of a packet carries one codec byte (0 = as it is); the payload's layout
keeps the decoded length, which bounds the decoder, and a payload that does not decode to
exactly that length is a protocol violation (`DataLoss`). The message limit bounds a frame's
decoded bytes too: a sender encodes no more payload bytes per frame than the limit, a receiver
refuses a frame whose coded payloads would decode to more, and it takes the buffer from its pool
before it decodes. Payloads sent as they are stay bounded by the frame's own size, so a frame
materializes at most about twice the limit, all of it through the receiver's pool. A payload is sent
as it is when its type is not bound, it is empty, encoding does not make it smaller (random
data), or encoding it would pass that limit. Payloads that travel through shared memory (`FE_WITH_SHM_IPC`) are
never encoded: a codec would defeat the zero copy.

What it costs and counts. Encoding happens while the engine serializes a request
(`serialize_ns`) and decoding while it reads an Emit (`deserialize_ns`); `bytes_sent` and
`bytes_received` count the encoded bytes, and so do the credit window and the bandwidth limit.
On the receiving side a decoded payload lands in the pool like a copied one and counts as one
more `CopyReason::Ipc` copy of its decoded length; the sender's encoding is not counted as a
copy. `fe.lz` pays off on a slow link and on data that
repeats (zeros, images with flat regions, text, metadata-like records); dense float data
compresses little ([benchmarking.md](benchmarking.md#payload-compression-felz-e10) has the
measured ratios and speeds), and on a local process plugin the CPU time is usually not worth
it. Plugin and remote hosts built from this SDK have the SDK's codecs only; a codec the
application registers is offered too, but shared only with a host that has it (none of this
SDK's), so it then simply does not apply.

Compatibility. A host or engine of version 7 or earlier neither sends nor reads the codec
fields: nothing is shared, there is no codec byte, and payloads travel as before. A version 8
host started with `flowengine-remote-host --max-protocol-version 7` behaves the same.

**Transport metrics** (E5, FR-OBS-006). The engine measures each connection to a host and
reports it in `ProcessPluginInfo::transport` (remote peers: `RemotePeerInfo::transport`, with
a second block for the data connection) and in `NodeMetrics::transport` of every node the host
serves (`deployments.metrics`, [control-api.md](control-api.md)). Per connection
(`TransportChannelMetrics`, `include/flowengine/transport_metrics.h`):

| Figure | Meaning |
|---|---|
| `rtt` | round trip of the heartbeat: the time from the engine writing a Ping to reading its Pong. `last`, `min`, `avg`, `max` (the latest 16) and `samples`; `known` is false until the first Pong of the current connection |
| `bytes_sent`, `bytes_received`, `frames_sent`, `frames_received` | what the engine wrote to and read from the connection since the plugin was loaded: frame headers, heads, payload bytes, chunk headers; payloads that travel through shared memory are not on the connection |
| `send_bytes_per_s`, `receive_bytes_per_s`, `bandwidth_window_ns` | measured bandwidth over the latest at most 5 s of the current connection. The heartbeat thread samples the byte counters about every 100 ms (or each heartbeat interval if longer); the rate is the bytes since the oldest sample at most 5 s old divided by the time since it, which is the reported window. A connection that goes quiet shows a rate that decays to 0 |
| `serialize_ns`, `deserialize_ns` | cumulative time the engine spent turning messages into bytes and back: frame headers, chunk headers with their CRC32C, and the packets (header, metadata, payload descriptions) it writes into requests or decodes from Emits. Divide by the frame counts for a per-frame mean (`serializeAvgNs` in the Control API). Not counted: copying payload bytes (`CopyStats`), waiting for the socket, and the fields of lifecycle messages. The host's own serialization time is in the host process and not reported |

The round trip needs no new message and no version: the engine's Ping carries a sequence
number in the frame header's call field and every host since protocol version 1 echoes that
field in its Pong, so hosts and engines of any version measure it. A peer that answers with
another call field, or not at all, leaves the round trip unknown. It is a loaded round trip
on one connection: the host answers on its reader thread, and a Pong waits behind a frame the
engine's reader is still receiving, so it grows with a busy connection and says nothing about
the propagation delay alone. A heartbeat is skipped while a large frame is being written, so
samples thin out during a big transfer. The counters belong to the plugin or peer, not to a
connection: they run across host restarts and reconnections, while the round-trip and
bandwidth windows start over with each new connection. Every node of one plugin reports the
same figures. Cost: relaxed atomic adds once per write or read call (never per byte), and two
clock reads per frame and per payload chunk, about 25 ns per small frame and no measurable
difference per 256 KiB chunk
([benchmarking.md](benchmarking.md#transport-metrics-overhead-e5)).

**Zero-copy extension** (FR-IPC-004, optional, build option `FE_WITH_SHM_IPC`, **OFF by
default** until it passes the PRD §24.3 admission on reference hardware:
[shm-ipc-admission.md](shm-ipc-admission.md)). In a build with it, `fe::BufferPool` also
accepts `MemoryDomain::SharedMemory`: the pool keeps its payload bytes in shared memory
segments (POSIX shared memory on macOS and Linux, file mappings on Windows). When the engine
and the plugin host both offer the shared memory capability bit (the same build, a local
channel; `FLOWENGINE_SHM_IPC=0` in the environment turns it off at run time), payloads of such
pools reach the host without a copy: the host maps the segment read-only and the engine keeps
each buffer the host holds alive (a lease) until the host gives it back or ends. A payload the
plugin forwards comes back as the engine's own buffer, again without a copy. Every other
payload, and every payload to a host without the capability (an older version, a remote
host), is copied as above; `ProcessPluginInfo::capabilities` then lacks `"shared-memory"`. A payload
that travels as a reference has no bytes in the channel, so it has neither a sequence number
nor a chunk checksum (nothing is copied that could be damaged; the segment is memory both
processes map, and the receiver checks the location and length of every reference); payloads
of the same frame that are copied keep both. The
plugin sees no difference except that `WritableLease::acquire()` never takes over such an input
(the engine shares it): `CopyOnWrite` copies it, `RequireExclusive` fails.

**Process management** (FR-IPC-003, FR-SEC-009, FR-CPU-009). The loader detects a host's
exit or crash (end of the channel, exit code or signal), missed heartbeats (it then kills the
host) and protocol violations, and publishes each as `EventKind::PluginProcess` with the
reason. The host's stdout and stderr go to the log sink line by line (component
`plugin-host:<plugin> stdout|stderr`); plugin log calls during a node call carry that node's
context. Resource limits are applied before the plugin's code runs, where the OS enforces
them, and listed in `ProcessPluginInfo::limits_applied`; the others are reported in
`limits_unsupported` with the reason, never silently dropped:

| Limit | Linux | macOS | Windows |
|---|---|---|---|
| memory (`max_memory_bytes`) | `RLIMIT_AS`, and cgroup `memory.max` when delegated | not enforced (reported) | Job Object, process memory |
| CPU time (`max_cpu_time_ns`) | `RLIMIT_CPU` | `RLIMIT_CPU` | Job Object, user time |
| open files (`max_open_files`) | `RLIMIT_NOFILE` | `RLIMIT_NOFILE` | unsupported (reported) |
| file size (`max_file_bytes`) | `RLIMIT_FSIZE` | `RLIMIT_FSIZE` | unsupported (reported) |
| processes (`max_processes`) | cgroup `pids.max` when delegated (threads count too); else reported | unsupported (reported) | Job Object, active processes (the host included) |
| CPU bandwidth (`max_cpu_millicores`, 1000 = one CPU) | cgroup `cpu.max` when delegated; else reported | unsupported (reported) | unsupported (reported) |
| call time (`call_timeout_ns`) | the engine | the engine | the engine |

- The host's own descriptors (channel, pipes, the library) count against `max_open_files`:
  allow a few dozen beyond what the plugin opens. An open past it fails in the plugin
  (`EMFILE`), which the plugin reports as its own error.
- A write past `max_file_bytes` raises `SIGXFSZ`, which ends the host; the failure policy
  below handles it like any crash (`last_failure`: "signal 25 (SIGXFSZ)"). It bounds each
  file, not the sum of all files; on Linux a shared memory segment the host creates
  (`FE_WITH_SHM_IPC`) counts as a file too. The write itself fails with `EFBIG` in the thread
  that made it. The host blocks `SIGXFSZ` on all its threads except the one running a call
  (macOS would hand the signal to another thread, and the plugin could report the failed write
  before the host ends), so plugin code that runs outside a call, such as the library's load
  and unload, sees `EFBIG` only.
- `RLIMIT_NPROC` is not used for `max_processes`: it counts every process of the user, not
  the host's.
- Linux cgroup v2: the engine puts each plugin host in a cgroup of its own,
  `flowengine-<engine pid>-<n>`, next to the engine's own cgroup, before the plugin's code
  runs, and removes it (killing what the host left running in it) when the host ends. The
  parent of the engine's cgroup must be delegated: writable by the engine, with the needed
  controllers (`memory`, `pids`, `cpu`) in its `cgroup.subtree_control`. This is the layout
  of a systemd unit with `Delegate=yes` whose process moved into a leaf, or of a container
  with a private, writable cgroup namespace after the same move:

  ```bash
  mkdir /sys/fs/cgroup/engine && echo $$ > /sys/fs/cgroup/engine/cgroup.procs
  echo "+memory +pids +cpu" > /sys/fs/cgroup/cgroup.subtree_control
  exec flowengine-service ...
  ```

  The engine never moves itself. Without delegation (a read-only `/sys/fs/cgroup`, the engine
  in the root of its tree, a missing controller), memory keeps `RLIMIT_AS` and the processes
  and CPU bandwidth limits are reported unsupported with the reason.
- `call_timeout_ns` bounds every call (activation, lifecycle step, Operation, parameter
  validation): one without its reply that long is cancelled and fails with
  `DeadlineExceeded`; a host that has not returned `heartbeat_timeout_ns` after that is
  killed, and the failure policy applies.

**Resource budget** (D12). A deployment profile may declare what the plugin hosts and remote
sessions may request together on the host:

```json
{ "schemaVersion": 1, "kind": "flowengine.deployment", "name": "lab",
  "resourceBudget": {"memoryBytes": 8589934592, "cpuMillicores": 4000, "processes": 512,
                     "bandwidthBytesPerS": 100000000} }
```

| Budget | Requests counted |
|---|---|
| `memoryBytes` | `max_memory_bytes` of every plugin host the engine runs |
| `cpuMillicores` | `max_cpu_millicores` of every plugin host |
| `processes` | `max_processes` of every plugin host |
| `bandwidthBytesPerS` | `maxBandwidthBytesPerS` of every remote peer of the profile (each way) |

Each key is optional; without `resourceBudget` nothing changes. Every plugin host loaded into
the engine's registry counts, whichever graphs use it, since it runs anyway. A request without
a limit cannot be added up: under a budget for its resource it is an error
(`budget.resource-unbounded`), as is a sum above the budget (`budget.resource-exceeded`). The
diagnostic lists every contributor with its request; validation and the compile report show
it, and the Control API refuses `deployments.create` and `runs.start` with such a profile
(`409 FailedPrecondition`, [control-api.md](control-api.md)). Disk is not budgeted:
`max_file_bytes` bounds each file, which cannot be summed.

**Sandbox** (D13, FR-SEC-006; build option `FE_WITH_SANDBOX`, off by default:
[sandbox-admission.md](sandbox-admission.md)). `ProcessPluginOptions::sandbox` confines the
host with the OS sandbox after the resource limits and before the plugin's library is loaded:

```cpp
fe::ProcessPluginOptions options;
options.sandbox.level = fe::SandboxLevel::Strict;        // None, Standard, Strict
options.sandbox.network = fe::SandboxNetwork::None;      // None, Outbound, Any
options.sandbox.scratch_dir = "/var/lib/acme/scratch";   // the one writable directory
options.sandbox.read_paths = {"/opt/acme/models"};       // strict: further reads
options.sandbox.on_unsupported = fe::SandboxFailurePolicy::Fail;  // or Degrade
```

| Level | Restricts |
|---|---|
| `None` | nothing beyond the resource limits |
| `Standard` | the network to the declared need (network none: no new socket at all, Unix sockets included); writes to the scratch directory (and the null device); no other program started (exec); Linux: no new namespaces for children, resource limits and priorities of the host itself only. A refused call fails with `EPERM` (Landlock: `EACCES`) in the plugin |
| `Strict` | Standard, and reads to the system's libraries, the plugin's and the host's directories, `read_paths` and the scratch directory; no child process; signals to the host itself only; on Linux a system call outside the allowlist ends the host (`SIGSYS`), which the failure policy handles like a crash |

In a build with the option, a plugin whose library no SHA-256 allowlist pins
(`loader.sha256_allowlist`) is untrusted and runs at least at `Standard`, with its declared
needs (FR-SEC-006); `sandbox_applied` then starts with a line that says so. What each platform
enforces, each measure listed in `ProcessPluginInfo::sandbox_applied`:

| Measure | Linux | macOS | Windows |
|---|---|---|---|
| network none | seccomp: no new socket (`AF_ALG` only when the library is pinned, for the host's SHA-256 check); Landlock (ABI 4): no TCP bind or connect; an empty network namespace when unprivileged user namespaces are available (an extra layer) | `sandbox_init`: IP sockets and new Unix socket connections denied | unsupported (needs an AppContainer or WFP) |
| network outbound | seccomp: no `listen`; Landlock: no TCP bind | IP bind and inbound denied | unsupported |
| writes only in the scratch directory | Landlock (Linux 5.13) | `sandbox_init`: `file-write*` denied elsewhere | low integrity: writes only to objects labelled low; the scratch directory needs `icacls <dir> /setintegritylevel (OI)(CI)low` |
| no program started | seccomp: `execve`/`execveat` fail with `EPERM`; Landlock: no file executed | `process-exec` denied | Job Object limited to one process |
| strict: reads | Landlock | `file-read-data` denied elsewhere | unsupported |
| strict: no child process | seccomp: `clone` only for threads | `process-fork` denied | Job Object limited to one process |
| strict: signals to itself only | seccomp: `kill`/`tkill` refused, `tgkill` only to itself; Landlock (ABI 6) signal scope | `signal` denied but to itself | not restricted |
| strict: other system calls | seccomp allowlist, others end the host | not restricted (the profile starts from `allow default`) | not restricted |
| privileges | `no_new_privs` | the sandbox cannot be left | restricted token (no privileges but `SeChangeNotifyPrivilege`) |

`SandboxFailurePolicy::Fail` (the default) makes a load fail with `FailedPrecondition` when any
restriction of the level cannot be enforced (an extra layer, such as the network namespace,
does not count); `Degrade` runs with what applied and lists the rest in
`sandbox_unsupported`. `ProcessPluginInfo::sandbox` is the level in force, and the compile
report shows it per plugin host (`sandbox` of a process boundary). A build without the option
applies nothing: a requested level is refused under `Fail` and reported unsupported
("built without FE_WITH_SANDBOX") under `Degrade`; so is a host that speaks a protocol version
older than 5. Paths are made canonical when the plugin loads (`/tmp` is `/private/tmp` on
macOS); the scratch directory and `read_paths` must exist.

- Linux applies it in this order, single-threaded: the user and network namespace,
  `no_new_privs`, Landlock, then the seccomp filter (x86_64 and little-endian aarch64; another
  architecture's calls and x32 calls end the host, and other architectures report the filter
  unsupported). Unprivileged user namespaces can be off (`kernel.unprivileged_userns_clone`,
  `user.max_user_namespaces`), restricted by AppArmor (Ubuntu 23.10 and later) or refused by
  a container's seccomp profile (Docker's default); the line in `sandbox_unsupported` names
  which.
- Network none refuses every new socket: the engine's channel is connected before the
  sandbox, and a Unix socket would reach local services (the D-Bus session bus, systemd's
  user manager, Docker) that start programs outside the sandbox. A pinned library keeps
  `AF_ALG` on Linux (the host computes its SHA-256 through the kernel crypto API after the
  sandbox is in place). With network `Outbound` or `Any` those local services stay
  reachable, so the sandbox no longer bounds what the plugin can start: give untrusted
  plugins network `None` (the default). UDP bind is not prevented under `Outbound`.
- Linux `Standard` still lets the plugin signal, and set the CPU affinity and scheduling
  policy of, other processes of the same user (the engine included); `Strict` limits
  signals to the host.
- The host maps the engine's shared memory segments read-only (`FE_WITH_SHM_IPC`); it cannot
  remove them after the engine crashed under the sandbox, which the next engine's start-up
  reaping does instead.
- macOS: `sandbox_init` is deprecated without a replacement; if a later macOS refuses it, a
  sandboxed load fails under `Fail` and runs with the limits only under `Degrade`.
- Windows has not been built or run in CI yet: the host starts with a restricted token at
  low integrity in a Job Object limited to one process with UI restrictions, and the engine's
  named pipe carries a low mandatory label so the host can write to it.

`host_domain` places the host's worker threads exactly as an execution domain's workers
(Prefer/Restrict, selector, failure policy, QoS; see `flowengine/cpu.h`); the result is
`ProcessPluginInfo::host_cpu`.

**Failures** (NFR-STAB-002). A host crash never touches engine memory: calls in flight end
with the host's exit status, and the buffers of the activation in flight are released when
it ends. What happens next is `on_failure`:

| Policy | Activation in flight | Later calls in the run | Host restart |
|---|---|---|---|
| `FailRun` | fails (`Unavailable`) | fail | at the next run's start |
| `Restart` | dropped, logged as Error | run on the restarted host, instances re-created (state starts over) | at once, at most `max_restarts` |
| `Bypass` | dropped, logged as Error | return without outputs | at the next run's start |

After `max_restarts` restarts every policy behaves as `FailRun`. A call that has not
returned `heartbeat_timeout_ns` after its node was cancelled (run cancel, activation or
lifecycle timeout) ends by killing the host, so a hung plugin cannot hold a run; a host that
stops reading its channel is killed the same way.

Not available out of process: `ExternalAsync` node types (as in process). A plugin's emit
errors other than `Cancelled` surface when its activation completes.

## Artifacts

A plugin in a plugin host process or a remote host can read a committed artifact of the
engine by its handle, `artifact://<engine>/<id>` (`include/flowengine/artifact.h`, FR-ART-005).
It gets the handle from a parameter or packet metadata; the engine's catalog lists it
(`ArtifactCatalog::handle()`, `handle` in the Control API). The reads use the host extension
`FE_HOST_EXT_ARTIFACTS` ("fe.host.artifacts.v1"), during `process()` or `flush()`:

```c
const fe_host_artifacts_ext* ext = api->get_extension(host, FE_HOST_EXT_ARTIFACTS);
fe_artifact_reader* reader = NULL;
fe_error error = {0};
if (ext != NULL && ext->open(ctx, handle, &reader, &error) == FE_STATUS_OK) {
  uint8_t chunk[65536];
  size_t got = 0;
  while (ext->read(reader, chunk, sizeof chunk, &got, &error) == FE_STATUS_OK && got != 0) {
    /* use chunk[0..got) */
  }
  ext->close(reader);
}
```

- The engine decides what can be read: the artifact's policy must say `remote_readable` (a
  plugin host is outside the engine's process, even on the same machine, FR-SEC-006), and the
  artifact must belong to the activation's Run or be `shareable_across_runs` (what a binding
  of that Run could bind). Otherwise `open()` returns `PERMISSION_DENIED`. It returns
  `NOT_FOUND` for an unknown artifact or another engine's handle, `FAILED_PRECONDITION` for
  a missing or damaged file and `INVALID_ARGUMENT` for a malformed handle. Messages name
  artifacts by id and name, never by path.
- The content comes through the data channel in chunks. The host reads ahead at most four
  reads of at most 256 KiB each (the credit), and the engine treats more as a protocol
  violation. When the plugin reaches the end, the host checks the 64-bit FNV-1a checksum and,
  where both sides have it, the SHA-256 of the content. A mismatch makes `read()` return
  `DATA_LOSS`.
- `read()` returns `UNAVAILABLE` when the activation was stopped or the engine went away, and
  `DEADLINE_EXCEEDED` when the engine does not answer a read within the heartbeat timeout.
- A reader is an owned handle. Close it with `close()` (the host counts it like the other
  owned handles). It reads only while the activation that opened it runs.
- Every host of this version offers the extension. `open()` returns `UNIMPLEMENTED` where the
  activation cannot read artifacts: a plugin loaded into the engine process (native code reads
  bound artifacts through `fe::PhaseContext`), or a host whose engine did not negotiate the
  artifact capability bit (an older engine, or a loader created without an engine).
  `flowengine run` and `flowengine control` create the loader of `--process-plugin` with
  their engine; `flowengine replay` cannot ([replay.md](replay.md#limitations)).
- Artifacts are not delivered as `MemoryDomain::RemoteBlob` buffers that load lazily; the
  plugin reads them explicitly. RemoteBlob stays unused.

## Warmup reports

A node that warms up for a long time (loading a model, filling a cache) can tell the engine
how long it expects to take and how far it got (FR-NODE-014). A plugin loaded into the engine
process uses the host extension `FE_HOST_EXT_WARMUP` ("fe.host.warmup.v1"), from `warmup()`;
the C++ helper has `sdk::report_warmup_estimate(ctx, estimated_ns)` and
`sdk::report_warmup_progress(ctx, done, total)`:

```c
const fe_host_warmup_ext* ext = api->get_extension(host, FE_HOST_EXT_WARMUP);
if (ext != NULL) {
  ext->report_estimate(ctx, 8000000000, &error);  /* the whole warmup() takes about 8 s */
  ext->report_progress(ctx, 3, 16, &error);       /* 3 of 16 work units done (total 0 = unknown) */
}
```

- The engine publishes the latest report as `WarmupProgress` events (at most one per node every
  250 ms) and keeps it in the node's metrics (`warmup` in `deployments.metrics`); see
  [control-api.md](control-api.md#events). A plugin that reports nothing is `Unknown`.
- Reports are accepted only while `warmup()` runs. A thread the plugin started may report
  with the `ctx` it received, until `warmup()` returns (the pointer is invalid afterwards).
  `FAILED_PRECONDITION` outside `warmup()`; `INVALID_ARGUMENT` for a negative estimate or `done`
  above a known `total`.
- The reports do not cross the process boundary: a plugin in a plugin host process
  (`--process-plugin`) or a remote node gets `FAILED_PRECONDITION` and stays `Unknown`. The
  protocol would need a new host-to-engine message, which this version does not add; a plugin
  should ignore the result of a report. A host without the extension returns NULL from
  `get_extension`.

## Versioning (NFR-COMP-002)

`FE_PLUGIN_ABI_VERSION` (`fe::kPluginAbiVersion`) is independent of the SDK version. The
policy is:

- Appending a member to a struct that carries `struct_size`, or adding an extension ID,
  is compatible. The reader checks `struct_size`, and the plugin's `host_api_size` tells
  the host which table the plugin expects.
- Any other change increments the ABI version. The new loader keeps accepting the
  previous version (`fe::kOldestPluginAbiVersion`) and adapts it until the next increment.
  Plugins older than that must be rebuilt against the new header. The loader names both
  versions when it refuses a plugin.
- `fe_plugin_entry` and the first two manifest members (`struct_size`, `abi_version`) never
  change. A loader can therefore always read a plugin's ABI version.

Version 1 is the first ABI, so there is no previous version yet. The host extensions
`fe.host.artifacts.v1` (D8), `fe.host.warmup.v1` (E2) and `fe.host.deadline.v1` (E13) were
added to version 1 under this policy: a plugin that uses it
checks for NULL, and a plugin that lists it in `required_host_extensions` is refused by older
hosts at load time.

## Not in ABI version 1

- `ExternalAsync` node types (deferred completion). The loader refuses them with
  `Unimplemented`.
- Custom matchers in plugin Input Groups (only the built-in matchers are available).
- Artifact export from plugin nodes during a Finalize freeze. `prepare_freeze` and
  `abort_freeze` are supported.
- State migrators for older state schema versions.
- The Thread Service (`LifecycleContext::start_thread()`, FR-NODE-023). A plugin node runs on
  the threads that call it; a plugin that starts threads of its own declares
  `thread_model` `NodeManaged` (1) or `ExternalRuntime` (2), and the Control API and Studio
  then report that CPU placement covers its entry thread only (`placementGuarantee`
  `EntryThread`). `EngineManaged` (0) promises that the plugin starts no threads.
- Code signing beyond the SHA-256 allowlist.
- An explicit calling convention: the ABI uses the platform's default C convention, so on
  32-bit Windows neither side may change it (`/Gz`, `/Gr`). x64 and ARM64 have only one
  convention.

**Recovery declaration and remote nodes.** A node type's `recovery` (`fe_node_info::recovery`,
`fe::RecoveryCapability`) also decides what happens to an activation in flight when a
[remote node](remote-nodes.md) session is lost: only `TransactionalIdempotent` (3) lets the
engine resend it after the reconnection (at-least-once); with any other value, the default
`None` included, it is lost and reported (at-most-once). Declare it only when processing the
same inputs again has no visible effect.

## Declared non-determinism

A node type whose output can differ between runs on the same inputs (NFR-DET-002)
declares it, so that a [replay comparison](replay.md#version-comparison-fr-replay-004)
judges its outputs by the right comparator. In C, set the members appended to
`fe_node_info`:

| Member | Value |
|---|---|
| `determinism` | `fe::Determinism`: 0 deterministic (the default), 1 order only, 2 numeric, 3 arbitrary |
| `abs_tolerance`, `rel_tolerance` | for 2 only: finite, >= 0, the default tolerance of the float comparator |

They were appended after ABI version 1 was fixed, under the [versioning policy](#versioning-nfr-comp-002): the ABI version is
unchanged. The host reads them only when `struct_size` covers them, so a plugin built against
the older header (or one that does not set them: `sdk::node_info()` zero-fills) is
deterministic. A tolerance on a kind other than numeric, a negative or non-finite tolerance
and a determinism above 3 are refused (`desc_set_info`, `validate_descriptor`).

Process and remote plugin hosts carry the same two values to the engine at the end of
`HelloReply` from protocol version 7 (`kDeterminismFieldsVersion`), one block per node type in
the order of the types. A host of version 6 or older cannot send them, and an engine of
version 6 or older does not read them (it never asked for version 7): in either pairing
the types are deterministic and everything else works as before. The declaration is
informational for the engine's run time; only replay comparison, `engine.info` and the compile
report read it.

## Deadline Hint

A node type can declare an expected latency (FR-QOS-003; the scheduling and miss semantics are
documented on `fe::DeadlineMissPolicy` in `flowengine/node.h`). In C, set the members appended
to `fe_node_info` after the determinism declaration:

| Member | Value |
|---|---|
| `deadline_budget_ns` | the type's default budget in nanoseconds, >= 0 (0 = none) |
| `deadline_miss_policy` | `fe::DeadlineMissPolicy`: 0 continue (the default), 1 drop, 2 degrade, 3 fail |

They follow the same [versioning policy](#versioning-nfr-comp-002): the ABI version is
unchanged and the host reads them only when `struct_size` covers them, so a plugin built
against an older header (or one that does not set them: `sdk::node_info()` zero-fills)
declares no deadline. A negative budget, a policy above 3, drop on a type without input ports
and, on such a type, a policy other than continue without a budget are refused
(`desc_set_info`, `validate_descriptor`). A graph overrides the declaration per node
(`NodeOptions::deadline`) and can set budgets on edges.

Under the degrade policy, a late activation runs and the node is told so. The host extension
`FE_HOST_EXT_DEADLINE` ("fe.host.deadline.v1") reports it from `process()`; the C++ helper is
`sdk::activation_deadline(ctx)`:

```c
const fe_host_deadline_ext* ext = api->get_extension(host, FE_HOST_EXT_DEADLINE);
uint32_t degraded = 0;
if (ext != NULL) {
  ext->activation(ctx, NULL, NULL, &degraded);
}
if (degraded) {
  /* late: take the cheaper path */
}
```

The deadline, its scheduling and the miss policy are applied by the engine around the
plugin's activations, so they work for in-process plugins, process plugins and remote nodes
alike. Neither the declaration nor the extension's answer crosses the process boundary: the
plugin protocol is unchanged, so a process plugin or remote node type declares no default
deadline (set `NodeOptions::deadline` in the graph instead), and a plugin in a plugin host
process always reads no deadline and not degraded (under degrade such a node runs late as under
continue).
