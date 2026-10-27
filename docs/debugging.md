# Debugging graph instances and Runs

Breakpoints, single-stepping, data inspection, packet intervention, minimal repro bundles and
the debug-tainted mark of a run (PRD §16.3, FR-DEBUG-002..007; FR-SEC-007 audit; FR-SEC-010
safe mode). API: `include/flowengine/debug.h`, `include/flowengine/control/repro.h`; Control
API commands `debug.*` ([control-api.md](control-api.md#debugging)); CLI `flowengine repro`.
The Web Studio debugger is the graph editor's 调试 mode ([web-studio.md](web-studio.md#debugger-and-version-comparison-fr-web-062)).

## Sessions and switches

A `DebugSession` is opened at run time (the debugger itself is a build option, see
[Build-time removal](#build-time-removal-fe_with_debug)):

- `GraphInstance::open_debug_session()`: breakpoints apply to every run of the instance
  until the session is closed (destroyed or `close()`).
- `Run::open_debug_session()`: attaches to the graph instance of the current phase and of
  every later phase (also retry attempts); Phase breakpoints and steps hold the Run's driver
  before a phase starts. Node and edge IDs are those of the plan's graphs.

One session per instance or Run at a time (`FailedPrecondition` for a second one).
`EngineOptions::debug` (`DebugPolicy`) decides what sessions may do:

| `DebugPolicy` | open a session | breakpoints, steps, resume | `inspect(stop)` | `inspect_node()` (read-only, never pauses) |
|---|---|---|---|---|
| `enabled = false` | `FailedPrecondition` | — | — | — |
| default (`enabled`, no safe mode) | yes | yes | yes | yes |
| `safe_mode = true` (production safe mode) | yes (read-only session) | `FailedPrecondition` naming safe mode (packet intervention too) | no stop can exist | yes |
| `safe_mode = true`, `inspect_in_safe_mode = false` | yes | `FailedPrecondition` | — | `FailedPrecondition` |

`flowengine-service --safe-mode` sets `safe_mode` (and requires signed or pinned plugins,
[plugin-sdk.md](plugin-sdk.md#signatures)); `--no-debug` clears `enabled`. Through
the Control API every debug command needs the `debug` permission on the deployment or Run
([control-api.md](control-api.md#per-resource-grants); `debug.status`: `read`; `debug.repro`,
which reads a recording: `record`); a
refusal for lack of permission is audited as `Access`, every other `debug.*` call except
`debug.status` and `debug.wait` (safe-mode refusals included) as `Debug`.

Cost without a session (`FE_WITH_DEBUG=ON`): the scheduler tests one pointer under the instance's scheduling lock
per activation dispatch, per finished activation and per pushed edge, and one integer of the
node record (next to fields it reads anyway) per scheduling pass. No lock, allocation or
atomic is added.

## Build-time removal (`FE_WITH_DEBUG`)

`FE_WITH_DEBUG` (CMake option, default ON; NFR-LIGHT-002) builds the debugger into `fe_core`.
With `-DFE_WITH_DEBUG=OFF`:

- Breakpoint matching, stop holds, the step state of nodes, packet capture and the edge
  interventions are compiled out of `fe_core` (`src/debug.cpp` keeps only the name tables and
  the stubs below, `src/instance_debug.cpp` is empty). The scheduler hot path (dispatch, finished
  activations, pushed edges, the node record) carries no debug test or field at all.
- `GraphInstance::open_debug_session()` and `Run::open_debug_session()` return `Unimplemented`
  (`this build has no debug support (FE_WITH_DEBUG=OFF)`), so no session exists. Through the
  Control API `debug.open` answers `501 Unimplemented` with the same message; the other `debug.*`
  commands fail with `FailedPrecondition` (no session is open) as without `debug.open`, and
  `debug.status` reports `open: false`. `check_debug_condition()` returns `Unimplemented` and
  `inspect_packet()` returns the header without a metadata or payload preview.
- `EngineCapabilities::debugger` (`engine.info` `capabilities.debugger`, `flowengine
  capabilities`) is false; the Web Studio then disables every debugger action with the reason.
- The public headers and the ABI are the same in both modes; `FE_HAVE_DEBUG` is a compile
  definition of `fe_core` only, never read by a public header.

## Breakpoints

| Kind | Hits when | Holds |
|---|---|---|
| `BeforeActivation` (`node`) | the node is about to start an activation: a source activation, or an input bundle the matcher formed | the node, with the bundle kept at the node |
| `AfterActivation` (`node`) | an activation of the node finished (its inputs and first 16 outputs are kept for inspection) | the node |
| `Edge` (`edge`) | a data packet was pushed into the edge (queued, staged or spilled; not one its queue-full policy dropped) | the edge's consumer, before it takes any further input (the packet stays in the edge) |
| `PacketId` (`packetId`, optional `edge` / `node`) | a data packet with that header `packet_id` was pushed into an edge (any edge, that edge, or an edge into that node) — it follows the packet downstream | the edge's consumer |
| `Phase` (optional `phase`) | a Run Plan phase is about to start its graph run (Run sessions) | the Run's driver |

Packet IDs are producer-defined: `PacketHeader::packet_id` is whatever the node (or plugin,
remote peer, `debug.inject` caller) that produced the packet set, and 0 means unset. The
engine never assigns one (at emit it fills in only an unset Config Epoch and Membership
Epoch), and the reference sources leave it 0 (`fe.ref.counter_source` numbers its packets in
`sequence`; `fe.ref.add` emits new packets without one). A `PacketId` breakpoint takes an ID other than 0, so it only hits packets whose
producer sets IDs; to stop at a frame of a source that does not, use an `Edge` breakpoint with
a condition (`frame == 100`).

Flush and checkpoint snapshot activations and control packets (watermarks, End-of-Stream,
barriers) never hit. A breakpoint keeps a hit count; a hit on a node that is already held
only counts.

Edge IDs are `from.port->to.port` as connected (`EdgeMetrics::id`). On an edge between memory
domains where the compiler inserted an `fe.transfer` node, that ID names the edge into the
transfer node, which carries the producer's packets in the producer's domain: an `Edge`
breakpoint on it holds the transfer node, and `debug.inject` into it needs a held transfer
node. The edge out of the node is `<transfer node>.out->to.port`.

### Conditions

A condition is a boolean expression evaluated against one packet; it has no loops, calls,
assignments or side effects, at most 1024 characters, 128 terms and 32 levels of nesting.

```
frame >= 100 && stream_key == 3
meta.label == "left" || not (event_time_ns < 0)
meta.gain > 1.5 and payload_bytes >= 4096
```

Fields: `packet_id`, `run_id`, `graph_revision`, `phase_id`, `config_epoch`,
`membership_epoch`, `stream_key`, `sequence` (alias `frame`), `event_time_ns`,
`ingest_time_ns`, `schema_id`, `schema_version`, `flags`, `payload_count`, `payload_bytes`,
`meta.<key>`. Operators `== != < <= > >=`, `&&`/`and`, `||`/`or`, `!`/`not`, parentheses.
Header fields compare as integers (a decimal literal compares as a number). `meta.<key>`
compares the metadata value with a literal of its type (integer or number with int and
double values, `"string"` lexically, `true`/`false` with `==` and `!=` only); a missing key or
a value of another type makes the comparison false. There is no error-code field in the
header: a node that reports errors per packet puts them in metadata (`meta.error_code == 3`).
Parse errors are `InvalidArgument` naming the problem and its offset
(`condition: unknown field 'seq' at offset 0`). `Edge` and `PacketId` breakpoints test the
pushed packet; node breakpoints hit when any input packet of the activation satisfies the
condition, so a conditional node breakpoint never hits a source activation.

## What pauses, and backpressure

A stop holds **one node** of the instance in the scheduler (never a worker thread):

- the held node starts no activation and takes no input (its Input Group timers are
  suspended); activations already in flight, of that node or any other, run to completion;
- every other node keeps running. Upstream, the held node's input edges fill; their
  queue-full policy then applies as always: `Block` stops activating the producers once the
  edge is full (upstream backpressure, `EdgeMetrics::backpressure_events`), the drop
  policies drop. Memory therefore stays bounded by the edges' `max_packets` / `max_bytes`
  (plus `max_staged_packets` per producer under `Block`);
- the run is not considered quiescent or stalled while a node is held (no forced end of
  input, no stall abort); timers of other nodes, activation timeouts and a graceful stop's
  deadline keep running.

A `Phase` stop holds the Run's driver before the phase's graph run starts (the phase's
instance is created and warmed up; nothing of it runs).

Stops never make a run hang:

- a graceful `stop()` releases every stop of the instance so the run can drain; an
  Immediate or Abort `stop()` and `cancel()` end the run at once (held nodes have nothing in
  flight) and its end releases the stops; no breakpoint hits once the run is stopping;
- `Run::cancel()` releases a Phase stop and no Phase stop opens afterwards (Cleanup included,
  also for a session opened after the cancel); `stop_phase()` releases the current phase's
  Phase stop, or keeps it from opening, so the phase can start and stop;
- closing the session removes its breakpoints and resumes its stops; `pause()`/`drain()`
  do not release stops (a drain waits for them).

## Stepping

| Step | From a stop of node N | Holds again |
|---|---|---|
| `Packet` | N runs until it pushes its next data packet into an edge | N, at that push (`PacketEmitted`, the packet kept); activations already started complete, no other one starts |
| `Bundle` | N starts its pending activation (if held before one) | N, before its next activation (`BeforeActivation`, the next bundle kept): one MatchBundle further |
| `Activation` | N runs exactly one activation (no other starts meanwhile, whatever its concurrency) | N, once that activation finished (`AfterActivation`) |
| `Phase` | every stop of the Run resumes | the Run's driver, before the next phase starts (Run sessions) |

`resume(stop)` lets the node continue (a bundle it was held before is dispatched without
hitting its breakpoint again); `resume(0)` resumes every stop. A breakpoint reached while a
step runs takes precedence and ends the step. A Phase stop resumes or steps by `Phase` only.

## Inspection

`inspect(stop)` returns what the stop holds and the node as it is now; `inspect_node(node)`
the node only, without pausing anything:

- the pushed packet (`EdgePush`, `PacketEmitted`);
- the activation's input bundle per port: the pending bundle, or the finished activation's
  inputs (`AfterActivation`), with its group, match reason and key; `AfterActivation` also
  its first outputs;
- matcher candidates: the packets buffered in the node's Input Groups (group, port, used);
- the input edges: depth, bytes, staged packets and the first queued packets.

Each packet shows its header, metadata and payload previews. `PreviewOptions` bounds what is
returned: `max_packets` per collection (≤ 256) and `max_bytes` per payload (≤ 4096), from the
start of the payload or (`sample`) at an even stride over it. Payload bytes are read only from
host-accessible buffers (`HostHeap`, `HostPinned`, `SharedMemory`, `MappedFile`) and never
copied beyond the preview; other domains report `readable: false` (a `GpuDevice` payload is
never copied to the host for a preview: Studio labels it a device buffer). Each preview carries the
payload's NUMA node (`numa_node`, JSON `numaNode`; FR-DATA-012): the node of the buffer's
first payload page, read once when the pool allocated the block, on Linux (`get_mempolicy`)
and Windows (`QueryWorkingSetEx`). It is -1 when unknown: always on macOS, iOS and Android,
where a seccomp filter or a kernel without NUMA support refuses the query, and for
`SharedMemory` buffers. Metadata values whose key
contains one of `DebugPolicy::redact_metadata_keys` (`secret`, `password`, `token`,
`credential`, `apikey`, ...) are `"[REDACTED]"`; the Control API additionally replaces every
known secret (resolved secrets, tokens) in metadata strings and payload bytes.

## Packet intervention

While a stop holds a node, the session can change what that node receives (FR-DEBUG-005):

| Call | Stop it needs | Effect |
|---|---|---|
| `inject(stop, edge, packet)` | any stop that holds a node | appends the data packet to `edge`, an input edge of the held node, as its producer would have pushed it: ahead of an End-of-Stream already queued; a zero `config_epoch` takes the producer's current Config Epoch |
| `replace(stop, packet)` | `EdgePush` (an `Edge` or `PacketId` breakpoint) | the held packet keeps its header and takes `packet`'s metadata and payloads; later calls and `inspect()` see the replacement |
| `drop(stop)` | `EdgePush` | removes the held packet from its edge (`EdgeMetrics::dropped` counts it); the node stays held |
| `duplicate(stop)` | `EdgePush` | queues a copy (same header, shared payloads) right behind the held packet |

- Interventions are intrusive: refused in safe mode like breakpoints, and with the Control API
  they need the `debug` permission and are audited `Debug` (refusals included).
- Packets are checked against the consuming port: data packets only (no control flags), a
  schema ID / version that the port takes by the rule of a compiled edge (equal IDs; equal
  versions when both are set, or an older version within the range of a registered schema,
  FR-DATA-030; the packet is the producer), payloads in the port's memory domain. The port's data type is not carried by a packet and is not checked. Violations are
  `InvalidArgument` naming the edge and port.
- No queue-full policy applies: an injection or duplicate that does not fit the edge's
  `max_packets` / `max_bytes`, or one that would overtake packets staged by backpressure or
  spilled to disk, is `ResourceExhausted`; nothing is dropped and the run never fails because
  of it. A replacement beyond `max_bytes` is `ResourceExhausted` as well.
- `replace`, `drop` and `duplicate` act on the packet while it is still queued in the edge of
  the stop: `FailedPrecondition` at other stop points (`BeforeActivation`, `AfterActivation`,
  `PacketEmitted`, whose consumers keep running) and once the packet was dropped, staged or
  spilled. Injecting into an edge whose End-of-Stream the node already took is
  `FailedPrecondition`.
- Packets an intervention puts into an edge (injected, replacement, duplicate) reach the
  engine's packet tap, so a recording observing that edge records them like pushed packets
  (a replaced packet therefore appears twice: as pushed and as replaced, with the same
  header; a dropped one stays recorded as pushed). A repro bundle taken from such a recording
  selects the first recorded packet with the ID, the original. They never hit breakpoints.
- The stop already marked the run debug-tainted. Each intervention publishes a `Debug` event
  (severity Warn) with action `Injected`, `Replaced`, `Dropped` or `Duplicated`, the stop, the
  edge and the packet (the injected one, or the held one), which an active recording writes
  as an Intervention entry (format 1.2, [recording-format.md](recording-format.md)).

## Minimal repro bundles

A repro bundle (FR-DEBUG-007) turns one problem packet of a recording into a self-contained
directory that the Node Test Harness runs: the node that failed alone, with its configuration
and the input packets it needed. Format: [recording-format.md](recording-format.md#repro-bundles).

```
flowengine run plan.json --record rec --record-level payload --record-capacity unbounded  # the failing run
flowengine repro create rec graph.json --packet 4211 --out repro-4211
flowengine repro run repro-4211                                      # exit 0: reproduced
```

- The problem packet is the first packet recorded going into the node with that header
  `packet_id` (and/or `sequence`, `--frame`). The node is the one named (`--node`), else the
  one the recording's first error event names (`node '<id>' (type <t>) ...`, recorded with a
  Timeline point), else the only node the packet was recorded going into.
- Per input edge of the node, the channel that recorded it is used (the highest level, then
  the latest graph revision): an edge-level channel of that edge or a port-level channel of
  its producer port. The bundle keeps, per input port, the `history` (default 1024) packets
  before the problem packet and the problem packet, and on the other input ports `lookahead`
  (default 16) packets after it (join partners still to come). Control packets are left out.
- Channels recorded below `FullPayload` are refused unless partial packets are allowed: the
  node would see packets without payloads.
- The expected outcome is the recording's error for that node (code, and the message after
  its `node '<id>' (type <t>) ` prefix), an explicit expectation, or success when the node did
  not fail. `run_repro_bundle()` / `flowengine repro run` reports `reproduced` when the
  harness run ends with the same code and its message (after the harness's own prefix)
  contains the expected one.
- The Graph-layer configuration comes with the node in `graph.json`; Deployment and Run
  Config layers are taken from `--profile` / `--run-config` (`ReproRequest::deployment`,
  `run_config`). Every string of `graph.json` and `repro.json` passes the Control API
  redaction (credential-named members replaced, known secrets removed); sensitive parameters
  are SecretRefs and are resolved again when the bundle runs.
- Through the Control API: `debug.repro` ([control-api.md](control-api.md#minimal-repro-bundles)),
  which loads the graph at the repository revision the recording was made with by default:
  a 1.5 recording names it in its Source records, so this also works after the service
  restarts over the same data directory.

## Debug-tainted runs

A breakpoint hit or a step changes live behaviour (timing, queue contents, drops), so the
first one in a graph run marks the run tainted:

- `RunProgress::debug_tainted` (and `debug_stops`, the nodes held now), `RunStats::
  debug_tainted` (in `RunResult`, `SingleShotResult` and `PhaseResult`), and
  `PlanRunResult::debug_tainted` for a Run; Control API `progress.debugTainted`,
  `runs.get` / `runs.wait` `debugTainted`;
- an `EventKind::Debug` event with `DebugAction::Tainted` (severity Warn), besides the
  `Stopped`, `Resumed`, `SessionOpened/Closed` and `BreakpointAdded/Removed` events (on the
  service's `/v1/events` stream as `event: Debug`, with a `debug` object);
- a recording records every Debug event as a Debug entry (format 1.1,
  [recording-format.md](recording-format.md)), whatever its recording points; 1.0 readers
  skip these entries (packet interventions: Intervention entries, format 1.2).

The mark resets with the next run of the instance.
