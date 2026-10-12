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
| `--trusted-network` | allows a non-loopback address (see [Security](#security)) |
| `--max-sessions <n>` | exits with code 0 after `n` sessions (tests, supervised restarts) |

The host prints `flowengine-remote-host: listening on <host>:<port>` once it accepts engines.
It serves one engine session at a time (FR-REMOTE-002: one fixed peer). While a session runs,
other engines are refused with `Unavailable`. Each session loads the plugin, and unloads it
when the session ends. If plugin code has not returned 10 seconds after its session ended,
the host exits with code 5, so that a supervisor can restart it. This is the only way to stop
code that ignores cancellation. Other exit codes: 2 for bad arguments or an endpoint it may
not or cannot listen on.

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
connect these peers before they load any document. Profiles published through the Control API
do not connect peers. Their node types must already be registered by the program that runs
the Control API. Graphs name node types only, as they name execution domains and never CPUs.
The deployment says where a type runs (FR-REMOTE-006: the graph model has no transport
concepts). `remotePeers` is optional. It was added without a `schemaVersion` change: documents
without it read and save as before. An older release refuses a document that has it, because
the field is unknown to it.

## Session and protocol

A session uses two TCP connections (FR-REMOTE-001). Both use the frame format of process
plugins (protocol version 3, `fe::kRemoteProtocolVersion`), so there is one protocol and one
set of credit and cancellation semantics:

| Connection | Carries |
|---|---|
| control | the handshake (protocol version, capabilities, message limit, node descriptors; FR-PLUGIN-002), lifecycle and configuration calls, Operations, parameter validation, heartbeats, cancellation, errors |
| data | activations: Process and Flush requests with packet header, metadata and payload chunks, and every frame of those calls (Emits and their acknowledgements, Log, SourceDone, Position, Reply) |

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

If a cancelled call (a run cancel, an activation or lifecycle timeout, or a call timeout) has
not returned `heartbeat_timeout_ns` later, the engine ends the session. A remote host therefore
cannot hold a run.

Heartbeats are frames, so a peer is heard only between frames, and the engine also ends a
session whose frame write has not finished within `heartbeat_timeout_ns`. Over a slow link,
choose `max_message_bytes` and `heartbeat_timeout_ns` so that the largest message crosses the
link within the timeout. The defaults (64 MiB, 5 s) need about 13 MB/s.

When a session ends, the activation in flight and every later call of its nodes fail with the
reason. This is the `FailRun` policy of process plugins. The reason is `Unavailable` for a
lost connection or a killed host ("remote peer '…' disconnected: …"), `DeadlineExceeded` for
missed heartbeats or an overdue call, and `DataLoss` for a protocol violation. The engine does
not reconnect: call `disconnect()` and then `connect()` for a new session. Reconnection and
retransmission come in C3, and they will not claim exactly-once delivery (FR-REMOTE-004).
Session starts, ends and failures are published as `EventKind::PluginProcess` events, with log
component `remote:<plugin>`.

The remote host places its worker threads per `host_domain` against its own CPUs (FR-CPU-009).
It does not apply the engine's process limits. It reports them in
`RemotePeerInfo::limits_unsupported`. Session limits for bandwidth, concurrency and time
(FR-SEC-009) come in C3.

## Security

The connections are neither encrypted nor authenticated. FlowEngine contains no cryptography
(FR-REMOTE-005: no self-written cryptography). Both sides therefore refuse a non-loopback
address unless they are told that the network is trusted:

- the engine: `RemoteNodeOptions::trusted_network` (`"trustedNetwork": true` in a profile);
  without it, `connect()` fails with `PermissionDenied` before it opens a socket;
- the host: `--trusted-network`; without it, the host exits with code 2.

Loopback means `localhost`, `127.0.0.0/8` and `::1`. Any other address, and any host name,
counts as non-loopback.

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

- Reconnection, session resumption and retransmission (C3).
- Session limits for bandwidth, concurrency and time, and remote boundaries in validation, the
  compile report and the graph editor (C3).
- More than one engine session at a time per remote host.
- Zero-copy transfer (`ExternalAsync` node types are not available, as for plugins).
