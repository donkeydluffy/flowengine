# Remote nodes

A remote node is a node type served by `flowengine-remote-host` on another machine, such as
a GPU host or an edge device (PRD §15.4). The remote host loads a plugin library with the same
C ABI as dynamic and process plugins ([plugin-sdk.md](plugin-sdk.md)). The engine registers
each node type it serves as an ordinary node, so graphs, Input Groups, checkpoints, freeze,
Operations, metrics and events treat it like a local type (FR-PLUGIN-001).

| File | Who uses it |
|---|---|
| `include/flowengine/remote_node.h` | engines: `fe::RemoteNodeLoader`, `fe::RemoteNodeOptions` (module `fe_remote`) |
| `tools/remote_host/`, `src/remote/remote_host.cpp` | `flowengine-remote-host` |
| `src/process_plugin/protocol.h` | the wire protocol, shared with process plugins |

Build option `FE_WITH_REMOTE` is ON by default. The engine side (`fe_remote`) builds on all
five platforms, because Android and iOS connect to remote hosts as well. The remote host
reuses the plugin host. It is built where process plugins are (Windows, macOS, Linux).
`EngineCapabilities::remote_nodes` is true when the loader is linked in.

## Running a remote host

```bash
flowengine-remote-host --listen 127.0.0.1:7000 --plugin ./libacme_vision.so
```

| Option | Meaning |
|---|---|
| `--listen <host>:<port>` | the endpoint to listen on; `[<IPv6 address>]:<port>` for IPv6; port 0 picks a free port |
| `--plugin <library>` | the plugin whose node types it serves; the host's operator chooses it, not the engine |
| `--plugin-sha256 <digest>` | only a library with this SHA-256 (64 hex digits; repeatable) loads |
| `--require-signed-plugin` | the library needs a valid code signature (macOS, Windows; Linux has none), see [plugin-sdk.md](plugin-sdk.md#signatures) |
| `--plugin-requirement <text>` | what the signature must meet (implies `--require-signed-plugin`): macOS a code requirement, Windows the signer certificate's SHA-256 |
| `--trusted-network` | allows a non-loopback address (see [Security](#security)) |
| `--max-protocol-version <n>` | the newest protocol version the host speaks (3 or later; default the newest, 8): `5` serves engines without the chunk checksums of version 6, `6` without the determinism declarations of version 7, `7` without the codecs of version 8, see [Session and protocol](#session-and-protocol) |
| `--max-sessions <n>` | exits with code 0 after `n` sessions (tests, supervised restarts) |
| `--max-concurrent-sessions <n>` | engine sessions served at once (default 1); see [Limits](#limits) |
| `--resume-window-ms <ms>` | how long a session whose connections were lost waits to be resumed (default 30000; 0 = never) |
| `--max-bandwidth <bytes/s>` | payload bytes per second per session, each direction |
| `--max-call-ms <ms>` | an activation running longer is cancelled and fails with `DeadlineExceeded` |
| `--idle-timeout-ms <ms>` | a session without calls this long ends (counted from its data connection) |
| `--max-memory <bytes>`, `--max-cpu-seconds <s>`, `--max-open-files <n>`, `--max-file-bytes <bytes>` | process limits of the whole host (as for plugin hosts) |

The host prints `flowengine-remote-host: listening on <host>:<port>` once it accepts engines.
Each engine session is one fixed peer (FR-REMOTE-002); the host serves up to
`--max-concurrent-sessions` of them at once and refuses more with `Unavailable`. The host
loads the plugin once at start (a library serves one loader at a time) and every session
creates its own node instances. If plugin code has not returned 10 seconds after its session
ended, the host exits with code 5, so that a supervisor can restart it. This is the only way
to stop code that ignores cancellation. Other exit codes: 2 for bad arguments, a plugin that
does not load, or an endpoint it may not or cannot listen on.

## Connecting an engine

```cpp
fe::NodeRegistry registry;
fe::RemoteNodeLoader remote(registry, engine.get());  // the engine receives the events
fe::RemoteNodeOptions options;
options.call_timeout_ns = 2'000'000'000;
auto peer = remote.connect("127.0.0.1:7000", options);  // registers the host's node types
```

The endpoint is explicit and point to point: there is no discovery and no routing. A
deployment profile can list the peers that serve the node types of its graphs:

```json
{ "schemaVersion": 1, "kind": "flowengine.deployment", "name": "lab",
  "remotePeers": [ {"endpoint": "10.0.0.5:7000", "trustedNetwork": true,
                    "callTimeoutNs": 2000000000, "maxInflightBytes": 268435456} ] }
```

`flowengine --profile <deployment.json>` and `flowengine-service --profile <deployment.json>`
connect these peers before they load any document. A profile published through the Control
API, deployed or used for a Run connects its peers too (peers connected already stay), with
the call's permission check and audit record ([control-api.md](control-api.md)). In
`flowengine-service`, such a profile may name non-loopback peers only from the service's
allow-list ([Remote peer allow-list](#remote-peer-allow-list)).
`maxBandwidthBytesPerS` sets `RemoteNodeOptions::max_bandwidth_bytes_per_s`, and the compile
report uses it as the expected rate across the boundary. Graphs name node types only, as they
name execution domains and never CPUs.
The deployment says where a type runs (FR-REMOTE-006: the graph model has no transport
concepts). `remotePeers` is optional. It was added without a `schemaVersion` change: documents
without it read and save as before. An older release refuses a document that has it, because
the field is unknown to it.

## Session and protocol

A session uses two TCP connections (FR-REMOTE-001). Both use the frame format of process
plugins (protocol version 8, `fe::kRemoteProtocolVersion`; a remote host speaks version 3,
which added the session fields, and later), so there is one protocol and one
set of credit and cancellation semantics:

| Connection | Carries |
|---|---|
| control | the handshake (protocol version, capabilities, message limit, node descriptors; FR-PLUGIN-002), lifecycle and configuration calls, Operations, parameter validation, heartbeats, cancellation, errors |
| data | activations: Process and Flush requests with packet header, metadata and payload chunks, and every frame of those calls (Emits and their acknowledgements, Log, SourceDone, Position, artifact reads, Reply) |

The engine opens the control connection first. Its `Hello` states the role `Control`, and the
host's `HelloReply` carries a random session token. The engine then opens the data connection
with a `Hello` that states the role `Data` and presents the token. The host binds it to the
session and echoes the token. A data connection with an unknown token is refused. If the data
connection does not arrive within 10 seconds, the host ends the session. The token binds the
two connections; it is not a credential.

Every frame of a call travels on the connection its request used, so the frames of one call
never overtake each other. A cancel travels on the control connection and does not wait
behind large payloads. Payloads are copied in chunks of `chunk_bytes`. Every payload the engine
sends or receives counts as one copy with `CopyReason::Ipc` (`copy_stats`).

**Sequence numbers and chunk checksums** (E3, FR-DATA-021, protocol version 6). On both
connections each payload has a sequence number and each chunk a 20-byte header with the
payload's sequence number, its own index, its length and a CRC32C. A corrupted, repeated,
skipped or reordered chunk, or a payload out of sequence, is a protocol violation: the engine
fails the run with `DataLoss` ("broke the protocol") and the host ends the session, as for a
malformed frame. TCP already checksums segments, but not what a relay, a gateway or a
sender's bug does to a stream, and a 16-bit segment checksum lets some link faults through.
The layout, cost and what the checksum does not cover (it is not authentication) are in
[plugin-sdk.md](plugin-sdk.md) (Sequence numbers and chunk checksums). Both ends use
the headers when the session's protocol version (`RemotePeerInfo::protocol_version`) is 6 or
later. A host of version 5 or 4 (down to 3) still serves an engine of this version, and an
engine of version 5 or older still connects to this host; neither side then writes or expects
chunk headers. `flowengine-remote-host --max-protocol-version <n>` (3 or later) keeps a
host on an older version, for instance to roll back.

**Transport metrics** (E5, FR-OBS-006). `RemotePeerInfo::transport` and the `transport` of the
peer's nodes in `deployments.metrics` report each of the two connections separately (`control`
and `data`): the round trip of the heartbeat, the measured send and receive bandwidth, bytes
and frames, and the time the engine spent serializing and deserializing frames and packets.
The round trip is measured on every session whatever its protocol version (the Ping's
sequence number rides in the frame header's call field and every host echoes it); the data
connection's figure includes the activations queued ahead of the heartbeat. Counters run
across reconnections; the round-trip and bandwidth windows start over with each session
connection. What each figure means and costs is in [plugin-sdk.md](plugin-sdk.md)
(Transport metrics).

**Determinism declarations** (E6, NFR-DET-002, protocol version 7). The host's `HelloReply` ends
with each node type's `NodeDescriptor::determinism` and default tolerance
([plugin-sdk.md](plugin-sdk.md#declared-non-determinism)). With a session of version 6 or
older they are not sent and the types read as deterministic.

**Codecs** (E10, FR-DATA-032, protocol version 8). The control connection's `Hello` offers the
codecs of the `RemoteNodeLoader`'s registry and the data types bound to them
(`NodeRegistry::codecs()`, `include/flowengine/codec.h`), as they are when the peer connects;
the host answers with those it has too (the SDK's `fe.lz`), listed in `RemotePeerInfo::codecs`
(`"fe.lz/1"`). The data connection then carries the payloads of bound data types encoded with
the shared codec, both ways, and `transport.data.bytes_sent` / `bytes_received` count the
encoded bytes. A new session settles the codecs again (a resumed one keeps those it had), and
an activation resent after a reconnection is encoded for the session it is resent on. With a host or engine of version 7 or older nothing is shared and
payloads cross as before. The details (the codec byte, the bounds, what is never encoded) are
in [plugin-sdk.md](plugin-sdk.md#codecs). Bind a codec for a slow link and data that repeats:
on dense float data `fe.lz` gains little ([benchmarking.md](benchmarking.md#payload-compression-felz-e10)).

**Artifact reads** (D8, FR-ART-005). During an activation the plugin can read a committed
artifact of the engine by its handle, `artifact://<engine>/<id>`, through the artifacts host
extension ([plugin-sdk.md](plugin-sdk.md#artifacts)). The reads travel on the data connection
under the activation's call. The engine serves them only from the catalog of the engine given
to `RemoteNodeLoader`, and only when both sides set the artifact capability bit in their
handshake (below). `flowengine-service`, `flowengine run` and `flowengine control` create
their loader with their engine (`ControlOptions::engine_ready`), so the peers of their profiles
read that engine's artifacts; the CLI's other commands create no engine. `flowengine replay`
connects the peers of `--profile` before it creates its engine (one per revision under
`--compare`, inside `fe_recording`), so remote nodes in a replay get no artifact reads
(`UNIMPLEMENTED`); see [replay.md](replay.md#limitations).
The artifact's policy must say `remote_readable`, and the artifact must
belong to the activation's Run or be shareable across Runs. No message carries a path. The
host verifies the content against the artifact's checksums. When the session is lost in the
middle of a read, the read fails with `UNAVAILABLE` and the run fails like any activation of a
lost session ("remote peer '…' disconnected"). The host's bandwidth limit also paces the
artifact bytes that its plugin takes.

**Capability bits** (`HelloReply` transport capabilities, protocol version 2 and later). A
capability is used only when both ends set it. Unknown bits are ignored, so a host or engine
of an older build simply does not use the capability:

| Bit | Name | Set by |
|---|---|---|
| `1 << 0` | shared memory (C13) | process plugin hosts and engines built with `FE_WITH_SHM_IPC`, over a local transport only; never for remote nodes |
| `1 << 1` | artifact read (D8) | every host of this version; an engine whose loader was given an engine (`ProcessPluginLoader` / `RemoteNodeLoader` with `engine`) |

With the artifact bit on both ends, `RemotePeerInfo::capabilities` (and
`ProcessPluginInfo::capabilities`) list `"artifact-read"`.

## Flow control, timeouts and failures

| Bound | Option | Behaviour |
|---|---|---|
| inputs per node instance | `credit_window_bytes` | an activation waits until the instance has room (one larger activation passes alone) |
| unacknowledged outputs per activation | `credit_window_bytes` | the host waits for the engine's `EmitAck` |
| inputs in flight per session | `max_inflight_bytes` | an activation waits until the session has room (one larger activation passes alone); `RemotePeerInfo::peak_inflight_bytes` reports the most it held |
| connecting | `connect_timeout_ns` | `DeadlineExceeded` |
| handshake | `handshake_timeout_ns` | `DeadlineExceeded` |
| each call | `call_timeout_ns` (0 = none) | the call fails with `DeadlineExceeded`; the node is cancelled until the next run starts (parameter validation just fails) |
| heartbeats | `heartbeat_interval_ns`, `heartbeat_timeout_ns` | both sides ping on both connections; silence on either one ends the session (`DeadlineExceeded`) |
| artifact reads per activation | fixed: 4 reads of at most 256 KiB (and `max_message_bytes`) unanswered at once, 16 artifacts open | the host reads ahead within this credit; more is a protocol violation. A read the engine does not answer within `heartbeat_timeout_ns` fails with `DEADLINE_EXCEEDED` |

If a cancelled call (a run cancel, an activation or lifecycle timeout, or a call timeout) has
not returned `heartbeat_timeout_ns` later, the engine ends the session. A remote host therefore
cannot hold a run.

Heartbeats are frames, so a peer is heard only between frames, and the engine also ends a
session whose frame write has not finished within `heartbeat_timeout_ns`. Over a slow link,
choose `max_message_bytes` and `heartbeat_timeout_ns` so that the largest message crosses the
link within the timeout. The defaults (64 MiB, 5 s) need about 13 MB/s.

When a session ends, the activation in flight and every later call of its nodes fail with
the reason, unless the session comes back (below). The reason is `Unavailable` for a lost
connection or a killed host ("remote peer '…' disconnected: …"), `DeadlineExceeded` for
missed heartbeats or an overdue call, and `DataLoss` for a protocol violation. Session
starts, ends, reconnections and failures are published as `EventKind::PluginProcess` events,
with log component `remote:<plugin>`.

## Reconnection and sessions (FR-REMOTE-003)

After a loss, the next call reconnects per `RemoteNodeOptions::reconnect`:

| Field | Default | Meaning |
|---|---|---|
| `max_attempts` | 5 | attempts per loss; 0 = never reconnect (C2 behaviour: `disconnect()`, then `connect()`) |
| `backoff_ns`, `max_backoff_ns` | 200 ms, 2 s | wait before the second attempt, doubled up to the maximum |
| `deadline_ns` | 10 s | no attempt starts later than this after the first |

The engine presents the session token of the lost session. The host decides:

- **Resumed:** the host still holds the session (it lost the connections too and keeps the
  session for `--resume-window-ms`, or the engine noticed the loss first). It answers with the
  same token once plugin code started for the lost connections has returned. Node instances
  and their state are kept; calls of the lost connections were stopped and their replies
  dropped.
- **New session:** the host restarted, the window passed, or the host keeps no window
  (`--resume-window-ms 0`; a session it still holds then ends). It answers with a new token. A
  `Stateless` node instance is created again and goes on; any other node fails the run in
  progress ("its state is gone"); a new run re-creates every instance.

`RemotePeerInfo` reports `reconnects`, `sessions_resumed`, `sessions_new`,
`reconnects_failed` and `last_reconnect` (`resumed`, `new` or `failed`), and each outcome is
an event ("reconnected and resumed its session", "reconnected with a new session", "gave up
reconnecting"). When the attempts run out, calls fail with `Unavailable` ("did not come back:
N reconnection attempt(s) … failed"), and the node's failure policy applies; the next run
starts a new round of attempts.

## Resend semantics (FR-REMOTE-004)

Nothing is exactly-once. For an activation in flight when the session is lost:

| Node type declares | Activation in flight | Delivery |
|---|---|---|
| `RecoveryCapability::TransactionalIdempotent` (a remote Source also a recoverable `source_recovery`) | resent after the reconnection, if the instance goes on (resumed session, or a new one for a `Stateless` node) and the run was not cancelled; at most `max_attempts` times | at-least-once: packets it emitted before the loss were delivered and are not taken back, so some may be delivered again |
| anything else (the default `None` included) | lost: not resent | at-most-once |

The engine still holds the inputs of the activation, so a resend needs nothing from upstream
sources. A lost activation is counted in `RemotePeerInfo::activations_lost` and
`packets_lost` (`activations_resent` counts resends), and `RemoteNodeOptions::on_failure`
decides: `FailRun` (default) fails the run with the loss ("… not resent: node type '…' does
not declare TransactionalIdempotent recovery; the activation of node '…' in flight was lost
with N input packet(s)"), `Continue` logs it and the run goes on without that activation's
outputs. Other calls in flight (lifecycle, Snapshot, Operations) fail with the loss.

## Limits

The remote host reports every limit it applies in `RemotePeerInfo::limits_applied`, each
marked per host or per session (FR-SEC-009):

| Limit | Scope | Option | Enforcement |
|---|---|---|---|
| sessions at once | per host | `--max-concurrent-sessions` | a further engine is refused with `Unavailable` ("serves at most N engine session(s) at once") |
| memory, CPU time, open files, file size | per host (all sessions share the process) | `--max-memory`, `--max-cpu-seconds`, `--max-open-files`, `--max-file-bytes` | the OS limits of plugin hosts (`setrlimit`; a write past the file size ends the host with `SIGXFSZ`); what the platform cannot apply is in `limits_unsupported` |
| processes, CPU bandwidth | per host | none: the operator's | the host starts no processes of its own to limit; run it in a cgroup (systemd `TasksMax=`, `CPUQuota=`) |
| bandwidth | per session, each direction | `--max-bandwidth` | the inputs an activation takes and the outputs it sends are paced; with the credit window this bounds what crosses the link |
| call time | per session, per activation | `--max-call-ms` | the activation is cancelled and fails with `DeadlineExceeded` |
| idle time | per session | `--idle-timeout-ms` | the session ends; the engine's next call gets a new session |
| resume window | per session | `--resume-window-ms` | a lost session ends after it |

The engine side has its own: `credit_window_bytes`, `max_inflight_bytes`, `call_timeout_ns`
and the heartbeats above, and `max_bandwidth_bytes_per_s` (paced by the engine, each way).
Engine process limits (`ProcessPluginOptions::max_memory_bytes` and the others) do not apply
to a remote host: its operator sets them. Nor does an engine's sandbox
(`ProcessPluginOptions::sandbox`, D13): a remote host listens on the network and runs its
plugin in its own process, so it runs under its operator's confinement (a container, a
systemd unit's `ProtectSystem=`, `RestrictAddressFamilies=`). `RemoteNodeOptions` has no
sandbox, and a remote host reports a sandbox in a session's handshake as unsupported. A deployment's `resourceBudget` counts a remote
peer's `maxBandwidthBytesPerS` against `bandwidthBytesPerS`
([plugin-sdk.md](plugin-sdk.md#process-plugins), Resource budget).

The remote host places its worker threads per `host_domain` against its own CPUs (FR-CPU-009).

## Security

The connections are neither encrypted nor authenticated. FlowEngine contains no cryptography
(FR-REMOTE-005: no self-written cryptography). Both sides therefore refuse a non-loopback
address unless they are told that the network is trusted:

- the engine: `RemoteNodeOptions::trusted_network` (`"trustedNetwork": true` in a profile);
  without it, `connect()` fails with `PermissionDenied` before it opens a socket;
- the host: `--trusted-network`; without it, the host exits with code 2.

Loopback means `localhost`, `127.0.0.0/8` and `::1`. Any other address, and any host name,
counts as non-loopback.

### Remote peer allow-list

A profile published through `flowengine-service` comes from a token holder with the
`publish` role (or is deployed or run by one with `publish` or `operate`). Its `remotePeers`
would otherwise choose which hosts the service connects to. The service therefore connects
a peer of such a profile only when its endpoint is loopback or is on the allow-list that the
operator gives on the command line:

```bash
flowengine-service --allow-remote-peer 10.0.0.5 --allow-remote-peer gpu.lab:7000 \
                   --allow-remote-peer '[fd00::5]:7000'
```

| Entry | Allows |
|---|---|
| `<host>` | that host on any port |
| `<host>:<port>` | that host on that port |
| `[<IPv6 address>]`, `[<IPv6 address>]:<port>` | the same for an IPv6 address |

Hosts compare as text, ignoring case: no wildcards, no address ranges, no name resolution
(`gpu.lab` does not allow the address it resolves to, and `10.0.0.5` does not allow
`10.0.0.50`). The service refuses a malformed entry while parsing its arguments: it prints
the entry and the accepted forms and exits with the usage exit code 2. The peers of the service's own
`--profile` are on the list too. A non-loopback peer needs both the allow-list and
`trustedNetwork`.

A refused peer fails `documents.publish`, `deployments.create` or `runs.start` with
`403 PermissionDenied` before anything is connected or published. The audit log gets an
`Access` record (the action, target `remote peer <endpoint>`) next to the call's own failed
record. At start, a stored profile with a refused peer is logged ("remote peers not
connected at start") and stays refused until its endpoint is listed.

The `flowengine` CLI does not apply an allow-list (`ControlOptions::restrict_remote_peers` is
false there). Its caller is the operator, who chooses the `--profile` file and the
repository, as when starting the service with `--profile`. Programs that embed the Control
API set `ControlOptions::restrict_remote_peers` and `allowed_remote_peers` themselves.

Across a network you do not trust, keep the remote host on loopback and let a gateway carry
the traffic:

- **WireGuard** (or another VPN): run the host with `--listen <wg address>:7000
  --trusted-network`, and connect the engine to that address with `trusted_network`. Only
  peers of the tunnel reach the port.
- **stunnel** (TLS): on the remote machine, `flowengine-remote-host --listen 127.0.0.1:7000`
  and a stunnel server with `accept = 0.0.0.0:7443` and `connect = 127.0.0.1:7000`, with a
  certificate and `verify = 2` with a CA to authenticate clients. On the engine machine, a
  stunnel client with `client = yes`, `accept = 127.0.0.1:7000` and
  `connect = <remote>:7443`, and the engine connects to `127.0.0.1:7000` (loopback, so no
  `trusted_network` is needed). Both connections of a session go through the tunnel.
- **SSH**: `ssh -N -L 7000:127.0.0.1:7000 <remote>` forwards a local port the same way.

## Not in this version

- Exactly-once delivery: resends are at-least-once and only for idempotent node types.
- Disk limits per session (a remote host has no per-session disk; its plugins' files are the
  operator's).
- Zero-copy transfer (`ExternalAsync` node types are not available, as for plugins).
- GPU device payloads: plugin ports, and so the remote protocol, stop at `RemoteBlob`. A
  plugin whose node type declares a `GpuDevice` port does not load, and the remote host exits
  with code 2 naming the node type and the port. A GPU output feeding a remote node gets a
  download transfer on the engine side, as for any host port.
- Artifacts of another engine for plugins (`artifact://<other engine>/…` is `NOT_FOUND`);
  a Run Plan of an engine manager binds them by handle instead
  ([control-api.md](control-api.md#cross-engine-artifacts)).
