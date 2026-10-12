# Debugging graph instances and Runs

Breakpoints, single-stepping, data inspection and the debug-tainted mark of a run (PRD
§16.3, FR-DEBUG-002/003/004/006; FR-SEC-007 audit; FR-SEC-010 safe mode). API:
`include/flowengine/debug.h`; Control API commands `debug.*`
([control-api.md](control-api.md#debugging)). Packet injection, replacement, dropping and
duplication and minimal repro bundles (FR-DEBUG-005/007) come with C7; the Web debugger with
C9.

## Sessions and switches

There is no build switch. A `DebugSession` is opened at run time:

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
| `safe_mode = true` (production safe mode) | yes (read-only session) | `FailedPrecondition` naming safe mode | no stop can exist | yes |
| `safe_mode = true`, `inspect_in_safe_mode = false` | yes | `FailedPrecondition` | — | `FailedPrecondition` |

`flowengine-service --safe-mode` sets `safe_mode`; `--no-debug` clears `enabled`. Through
the Control API every debug command needs the `debug` permission (`debug.status`: `read`); a
refusal for lack of permission is audited as `Access`, every other `debug.*` call except
`debug.status` and `debug.wait` (safe-mode refusals included) as `Debug`.

Cost without a session: the scheduler tests one pointer under the instance's scheduling lock
per activation dispatch, per finished activation and per pushed edge, and one integer of the
node record (next to fields it reads anyway) per scheduling pass. No lock, allocation or
atomic is added.

## Breakpoints

| Kind | Hits when | Holds |
|---|---|---|
| `BeforeActivation` (`node`) | the node is about to start an activation: a source activation, or an input bundle the matcher formed | the node, with the bundle kept at the node |
| `AfterActivation` (`node`) | an activation of the node finished (its inputs and first 16 outputs are kept for inspection) | the node |
| `Edge` (`edge`) | a data packet was pushed into the edge (queued, staged or spilled; not one its queue-full policy dropped) | the edge's consumer, before it takes any further input (the packet stays in the edge) |
| `PacketId` (`packetId`, optional `edge` / `node`) | a data packet with that header `packet_id` was pushed into an edge (any edge, that edge, or an edge into that node) — it follows the packet downstream | the edge's consumer |
| `Phase` (optional `phase`) | a Run Plan phase is about to start its graph run (Run sessions) | the Run's driver |

Flush and checkpoint snapshot activations and control packets (watermarks, End-of-Stream,
barriers) never hit. A breakpoint keeps a hit count; a hit on a node that is already held
only counts.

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
copied beyond the preview; other domains report `readable: false`. Metadata values whose key
contains one of `DebugPolicy::redact_metadata_keys` (`secret`, `password`, `token`,
`credential`, `apikey`, ...) are `"[REDACTED]"`; the Control API additionally replaces every
known secret (resolved secrets, tokens) in metadata strings and payload bytes.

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
  skip these entries.

The mark resets with the next run of the instance.
