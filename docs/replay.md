# Replay

Replay plays the packets of a recording (`docs/recording-format.md`) back into a graph
revision: the same revision that was recorded or a newer one, from its sources or into any
compatible input port. API: `include/flowengine/recording/replay.h` (module `fe_recording`,
`FE_WITH_RECORDING`); implementation: `src/recording/replay*.cpp`; CLI: `flowengine replay`.
Requirements: PRD §16.2 (FR-REPLAY-001..005), NFR-DET-003, §23.5, §24.1 #17.

## The replayed graph

Replay never modifies the graph it is given. `Replay::create()` derives a new revision of the
same name and instantiates it:

1. **Injections.** Each `ReplayInjection` names a recorded channel and the input port its
   packets enter. Without a port, the packets enter where they were recorded: for
   `OutputPort` / `Phase` / `Run` channels every consumer of the producer port
   (`from_node.from_port`; for a graph input `input:<name>`, the port it is bound to), for
   `InputPort` / `Edge` channels the destination port. Graph outputs bound to a replaced
   producer port are bound to the replay source. Without any injection, every channel of
   the graph's name whose producer is a source present in the graph (a node without inputs,
   or a graph input) is replayed from that source: one channel per producer port when a
   port-level point (OutputPort / Phase / Run) recorded it, else one per recorded edge of
   the port (the highest level first, then the latest graph revision, the lowest ID).
2. **Cut.** Every edge and graph input binding into a target port is removed: nothing
   upstream of an injection point feeds it any more.
3. **Prune.** Nodes that had a consumer (an edge or a graph output) and lost all of them are
   removed, repeatedly. This removes exactly the upstream subgraph that only fed injection
   points; branches that still feed something (for example a source that also feeds a node
   that is not replayed) stay and run live.
4. **Replay source.** One source node, ID `fe-replay` (`fe-replay-2`, ... when taken), type
   `fe.replay.source`, has one output port `c<channel>` per injection and is connected to the
   target ports with the queue options of the edges it replaces (the port's defaults when it
   was fed by nothing). Each port carries the data type and schema of the recorded port, so
   the graph builder validates the new edges like any other.
5. **Side effects.** Nodes whose type declares `NodeDescriptor::side_effect`
   (`DeviceWrite`, `ProductionSink`, `Irreversible`) are replaced by stubs with the same
   descriptor: they consume their inputs, emit nothing and refuse their operations with
   `PermissionDenied`, unless `ReplayOptions::allow_side_effects` is set (FR-REPLAY-005).
   `ReplayInfo::stubbed_nodes` lists them; the reference `fe.ref.file_sink` declares
   `ProductionSink`.

`ReplayInfo` reports the derived graph, the source node, each injection's targets and the
removed and stubbed nodes. Deployment and Run Config overrides of removed nodes are ignored.

### Compatibility checks

A channel can feed a port when the recorded port's data type and the target's are equal or
either is `*`, their schema IDs are equal when both are set, and the schema versions are
equal when both are set (the edge rules of `graph.h`); the target must take host memory,
where the reader restores payloads. A channel recorded below `FullPayload` (or a degraded
packet) is refused unless `allow_partial_packets` is set, in which case packets are emitted
with what was recorded. Errors name the channel, both port types and the target.

## Playback (FR-REPLAY-001)

The replay source is an `ExternalAsync` source. Each activation defers and hands its
completion handle to the session's driver thread, which reads the recording through a
`RecordingCursor` (packets of the injected channels within the interval), paces, emits one
packet through the handle and completes it. One packet per activation means edge
backpressure throttles the replay like any source, and the node never blocks an engine
thread. Recorded watermarks are replayed; recorded End-of-Stream and barrier packets are not
(the engine generates its own: the source ends after the last packet). Replayed packets carry
`PacketFlags::Replay`.

| Control | Behaviour |
|---|---|
| `speed` | Pacing against record times: 1 = recorded speed, 2 = twice as fast, 0 = as fast as the graph takes them |
| `pause()` / `resume()` | Hold / release the replay source only; the rest of the graph keeps processing what it received |
| `step()` | While paused: the next data packet (with the watermarks before it); returns once emitted. A step that times out is withdrawn |
| `step_frame()` | While paused: every data packet of the next frame, i.e. consecutive packets with the same `PacketHeader::sequence` (frame ID); a frame also ends with its pass and at a seek |
| `seek_time()` / `seek_sequence()` | Continue at the first packet at or after a record time / recording sequence within the interval |
| `from_*` / `to_*` | Inclusive interval of record times and recording sequences |
| `loops` | Passes over the interval (0 = until stopped); a pass that releases nothing ends the replay |
| `inject()` / `inject_sequence()` | Emit one given packet, or the recorded packet with that sequence, now (also while paused) |
| `stop()` / `cancel()` | End playback gracefully (the graph drains) / cancel the run |

The replay ends when the interval and its passes are exhausted, on `stop()`, `cancel()` or
an error; it cannot be seeked afterwards. End it through the session: a graceful
`GraphInstance::stop()` on the instance would wait for the replay source's deferred
activation.

## Time modes (FR-REPLAY-002)

| Mode | Event times (and watermarks) | Clock (`ReplayProgress::clock_ns`) |
|---|---|---|
| `OriginalEventTime` | as recorded (they repeat on every pass) | `now()` |
| `RemapToNow` | shifted so the first packet of each pass, and after each seek, carries `now()`; deltas kept | `now()` |
| `VirtualClock` | rebased onto a virtual timeline starting at `virtual_origin_ns` that advances by recorded deltas only and continues across passes and seeks | the virtual time of the last packet |
| `DeterministicStep` | as recorded | the event time of the last packet |

Pacing always follows record times (when the recorder saw each packet), not event times.

**Deterministic stepping (NFR-DET-003).** In `DeterministicStep` the driver injects a barrier
while it still holds the replay source's handle, so the barrier is inserted right after the
released packet; it completes the handle and waits until the barrier reached every sink
before releasing the next packet. Every packet is therefore processed through the whole
graph before the next one enters, and pacing is off: when the replay source is the graph's
only source, outputs do not depend on timing or worker counts (live sources that stay in the
graph keep running concurrently). Barrier alignment holds back joins whose inputs come from different sources
(see "Barriers" in `engine.h`); a graph that cannot absorb that may stall.

Engine timers (Input Group timeouts, activation timeouts) still use the real monotonic clock;
only event times are virtual.

## Version comparison (FR-REPLAY-004)

`compare_replays()` replays one recording into two graph revisions, each on its own engine
with a private `CopyStats`, one after the other, and compares the `PacketDigest` of every
graph output (`packet_hash()` of each packet in order: header content, metadata, payload
bytes; not the identity the engine stamps per run). The results also carry node latency
summaries and payload copy counts of both runs. `RemapToNow` is refused (event times differ
between runs); use `DeterministicStep` when the output order depends on timing.

Not compared in this release: numeric tolerances (NFR-DET-002 comparison tolerances), point
cloud distances and memory peaks.

## Node Test Harness (FR-DEBUG-001)

`include/flowengine/node_test_harness.h` (core) runs one node type in isolation with
constructed inputs, configuration layers and restored state, and `expect_packets()` compares
its outputs with expected packets by `packet_hash()`. Replay tests use it to compute the
expected output of a node fed with recorded packets.

## CLI

```
flowengine replay <recording> <graph-or-runplan.json>
    [--speed <factor> | --fast] [--from <ns>] [--to <ns>] [--loop <passes>]
    [--time-mode original|remap|virtual|deterministic]
    [--inject <channel>[=<node>.<port>]]... [--allow-side-effects]
    [--compare <graph-or-runplan.json>] [--profile ...] [--run-config ...] [--format json]
```

A run plan contributes its Main phase graph (else its first phase's); Prepare and Finalize
are not executed. `<channel>` is a channel ID (`flowengine recording info`) or the recorded
producer port `<node>.<port>`. `--compare` defaults to `deterministic` and exits with 1 when
an output differs.

## Limitations

- Plugin node types cannot declare side effects yet (the C ABI has no field for it); they
  replay as `None`.
- Side effects are declared per node type; individual irreversible operations of an
  otherwise side-effect-free node are not modelled.
- The harness restores node state records, not Input Group buffers.
