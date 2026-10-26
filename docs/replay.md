# Replay

Replay plays the packets of a recording (`docs/recording-format.md`) back into a graph
revision: the same revision that was recorded or a newer one, from its sources or into any
compatible input port. API: `include/flowengine/recording/replay.h` (module `fe_recording`,
`FE_WITH_RECORDING`); implementation: `src/recording/replay*.cpp`; CLI: `flowengine replay`.
Requirements: PRD §16.2 (FR-REPLAY-001..005), NFR-DET-002, NFR-DET-003, §23.5, §24.1 #17.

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
equal when both are set or, for a schema registered when the graph was built, within its
readable range (the edge rules of `graph.h`, FR-DATA-030); the target must take host memory,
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

`compare_revisions()` (`include/flowengine/recording/compare.h`) replays one recording into a
base revision and N candidate revisions, one after the other, each on its own engine created
from `CompareOptions::engine` with a private `CopyStats` and an allocator that tracks its
peak, and compares every graph output of each candidate with the base's. `RemapToNow` is
refused (event times differ between runs); use `DeterministicStep` when the output order
depends on timing. `ReplayOptions::loops = 0` and `start_paused` are refused too
(`InvalidArgument`, before any replay runs), whatever `timeout_ns` is: nothing inside a
comparison stops a loop or resumes a paused replay, so such a replay could only end at the
deadline with `DeadlineExceeded`, never with a result. The two-revision `compare_replays()` of
`replay.h` forwards to it (exact digests only) and keeps its result type.

**Comparators.** Each output is compared by an `OutputComparator`, chosen by the first
`ComparatorRule` that names the output, else the first that names the schema ID of the port
the output is bound to, else the first that names its data type, else the comparator the
node type behind the output declares ([Declared non-determinism](#declared-non-determinism-nfr-det-002)),
else `exact_comparator()`.
A comparator sees the output's port type in both replayed graphs (`OutputDescription`) and
may refuse it in `begin()`: every comparator is resolved and begun before any replay runs, so
an unknown payload layout fails the call at once with `InvalidArgument` naming the output, its
data type and schema. Built-ins:

| Comparator | Payload layout | Pass | Metrics |
|---|---|---|---|
| `exact_comparator()` | any (keeps no packets) | equal `PacketDigest`s (header content, metadata, payload bytes) | — |
| `float_tolerance_comparator()` | every payload a packed float32 / float64 array in host byte order: data type `fe.float32[]` / `fe.float64[]`, or `FloatToleranceOptions::element` declared | every element within `abs_tolerance` or `rel_tolerance × max(|a|, |b|)`; NaN only equals NaN, an infinity the same infinity; equal payload and element counts | `elements`, `max_abs_error`, `max_rel_error` (finite elements), `over_tolerance`, `mismatched_packets` |
| `unordered_comparator()` | any (keeps packets) | the packets (header content, metadata, payload bytes) form the same multiset in the base and the candidate, in any order | `packets`, `unmatched` |
| `header_only_comparator()` | any (payload bytes are not read) | every pair has equal header content and metadata | `packets`, `mismatched_packets` |
| `point_cloud_comparator()` | xyz float32 points, all payloads of a packet concatenated (each a whole number of 12-byte points): data type `fe.points.xyz_f32`, or `PointCloudOptions::declared_layout` | per packet, Chamfer ≤ `max_chamfer` and Hausdorff ≤ `max_hausdorff`; no non-finite coordinate; both clouds empty or both not | `points`, `max_chamfer`, `mean_chamfer`, `max_hausdorff`, `over_threshold`, `mismatched_packets` |

The float and point cloud comparators also require each pair's header content and metadata
(the `packet_hash()` fields other than payloads) to be equal unless
`compare_header_and_metadata` is off. With `d(p, S)` the distance from `p` to the nearest
point of `S`, Chamfer(A, B) = (mean over A of d(a, B) + mean over B of d(b, A)) / 2 and
Hausdorff(A, B) = the larger of the two maxima.

**Declared non-determinism (NFR-DET-002).** A node that runs concurrently or uses threads,
floating-point reductions or randomness can make a replay differ from the original without
being wrong. Its node type says so in `NodeDescriptor::determinism` (default `Deterministic`)
and, for `Numeric`, `NodeDescriptor::tolerance` (`abs`, `rel`, as `FloatToleranceOptions`
reads them; zero for any other kind):

| `determinism` | Comparator when no rule names the output | Meaning |
|---|---|---|
| `Deterministic` | `exact_comparator()` | the same inputs give the same bytes |
| `OrderOnly` | `unordered_comparator()` | the same packets, in any order |
| `Numeric` | `float_tolerance_comparator()` with the declared `abs` / `rel` | float payloads agree within the tolerance (the output needs a float layout, as for the rule) |
| `Arbitrary` | `header_only_comparator()` | payload bytes are not reproducible; the packet count, header content and metadata are still compared |

The node type consulted is the one a graph output is bound to. When the base's declares
something other than `Deterministic` it applies, else the candidate's does. A rule of
`CompareOptions::comparators` always wins, so a caller can tighten or relax a declaration.
`OutputDiff::source` says which applied (`default`, `rule` or `declared`), and for `declared`
`declared_by` (the node type), `determinism` and `tolerance` say what was applied; the table
of `flowengine replay --compare`, its JSON (`comparatorSource`, `declared`) and
`replay.compare` show the same. A declaration the output cannot be compared by (a `Numeric`
output of an unknown payload layout) fails the call with `InvalidArgument` naming the node type
before any replay runs, as an unreadable rule does. Limits: only the node bound to the output
is consulted (a deterministic node downstream of a non-deterministic one is not inferred
non-deterministic: declare it, or give a rule); the node must actually run in the replay (a
replayed graph's sources are replaced by the recording, so a source's declaration never applies);
an output compared by its digests because it exceeded `max_compared_packets` or
`max_compared_bytes` cannot use a tolerance, an `OrderOnly` one then fails if the order differs;
shadow runs ([shadow-run.md](shadow-run.md)) do not read declarations yet. The compile report
(`documents.report` `placements`, `flowengine report`) and `engine.info` `nodeTypes`
list each node's declaration. The declaration travels the plugin C ABI and protocol version 7 as
described in [plugin-sdk.md](plugin-sdk.md#declared-non-determinism).

**Nearest neighbours.** Clouds with |A| × |B| ≤ `kPointCloudBruteForcePairs` (2²² ≈ 4.2 M
point pairs, a few milliseconds) are compared by brute force, O(|A| |B|). Larger ones use a
uniform grid over each target cloud: cells sized for about one point each over the axes the
cloud extends along (at most 4 cells per point, built in O(n) as sorted index ranges); a query
visits rings of cells of growing Chebyshev distance around its cell and stops once the best
distance found is within the nearest unvisited ring, so the result is exact. For evenly spread
clouds a query visits O(1) cells; for strongly clustered clouds, or queries far outside the
target's bounding box, it degrades towards O(cells) = O(n) per query: two flat clouds offset
by d visit about (d / cell)² cells per query, so a shifted calibration on large clouds can
cost as much as brute force. A query farther from the grid than the grid's extent along an
axis scans the target cloud directly (O(n)). No third-party spatial index is used.

**Pairing.** Packet comparators get the packets of an output in pairs: `PacketPairing::Order`
(the i-th base packet with the i-th candidate packet, as the digest compares) or
`StreamFrame` (by stream key and `PacketHeader::sequence`, the k-th occurrence of a key with
the k-th, in base order). Packets without a partner (different counts, or keys only one side
has) are counted per side (`unpaired_base`, `unpaired_candidate`) and fail the output,
whatever the comparator says; the exact comparator reports the difference of the packet
counts the same way. An output only one side has fails with comparator `missing`.

**Packets kept.** Only outputs with a packet comparator are kept, up to
`max_compared_packets` (default 100 000) per output and replay, as copies in a buffer pool of
the comparison's own: the replay's buffers are released at once, so kept packets neither pin
blocks of bounded pools (the reader's restore pool, node pools) across replays nor count in
the replay's allocator peak. An output with more packets is compared by its digests only
(equal digests pass) with a detail saying so. The base's copies are kept until the last
candidate ran; each candidate's are released after its comparison. `max_compared_bytes`
(default `kDefaultMaxComparedBytes`, 1 GiB) bounds the bytes those copies take at once,
across every output and replay of the comparison: a payload takes the smallest pool block
that holds it (256 B, 4 KiB, 64 KiB, 1 MiB, 16 MiB or 256 MiB), so the bound is on the pool's
memory, not on payload bytes. An output whose next packet would exceed it releases what it
kept and is compared by its digests only, with a detail naming `max_compared_bytes`. With
several packet-comparator outputs, which one reaches the limit first can depend on the order
the replays emit their packets. Results hold digests, not packets.
`ReplayOptions::on_output` still receives every output packet of every replay.

**Cost.** Per replay (`ReplayCost`): node latency p50 / p99 summed over nodes, payload copies
and bytes, the allocator peak (high-water mark of bytes held from the engine's
`RuntimeHooks::allocator`, i.e. the buffer pools of the engine and of the nodes that create
them from their context's hooks; not the reader's restore pool, nor memory nodes allocate
otherwise) and the queue peak (the sum of every edge's `EdgeMetrics::peak_bytes`, an upper
bound of the payload bytes queued at once; a payload shared by several edges counts once per
edge). Each candidate carries its delta against the base (`ReplayCostDelta`).

`CompareOptions::timeout_ns` bounds the whole comparison: the replay running at the deadline
is cancelled, comparators stop between pairs (the point cloud comparator also between query
points of one pair), and the call returns `DeadlineExceeded`.

The same comparators judge a candidate revision online against live production data in a
shadow run ([shadow-run.md](shadow-run.md)): its graph is derived by these rules, with the
production instance's output ports in place of recorded channels.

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
    [--compare <graph-or-runplan.json>]... [--comparator <output>=<spec>]... [--pairing order|frame]
    [--profile ...] [--run-config ...] [--format json]
```

A run plan contributes its Main phase graph (else its first phase's); Prepare and Finalize
are not executed. `<channel>` is a channel ID (`flowengine recording info`) or the recorded
producer port `<node>.<port>`. `--compare` (repeatable: one candidate each) defaults to
`deterministic`, refuses `--loop 0` (usage error), prints a table of every candidate's outputs (comparator, packet counts,
pairs, result, detail and metrics) and a cost table (latency, copies, allocator and queue
peaks, deltas against the base), and exits with 1 when an output differs. `--comparator`
selects an output's comparator: `exact`, `float[:abs=<x>,rel=<x>,element=f32|f64]` or
`pointcloud[:chamfer=<x>,hausdorff=<x>,declared]`. `--format json` gives
`{recording, timeMode, pairing, pass, base, candidates}` with the fields of the C++ result.
The Control API offers the same as `replay.compare` (`docs/control-api.md`).

## Limitations

- Plugin node types cannot declare side effects yet (the C ABI has no field for it); they
  replay as `None`.
- Side effects are declared per node type; individual irreversible operations of an
  otherwise side-effect-free node are not modelled.
- The harness restores node state records, not Input Group buffers.
- `packet_hash()` hashes a GPU device payload's length but not its bytes, which stay on the
  device: two device payloads of the same length compare equal in the harness and in digests.
  Graph outputs bind host ports only, so their payloads are host bytes unless a node emits a
  device buffer on a host port: nothing checks at emit time that a payload's memory domain
  matches its port's.
- Remote nodes (`--profile` peers) and process plugins (`--process-plugin`) in a `flowengine
  replay` cannot read artifacts: their loaders exist before the replay creates its engine, and
  `--compare` creates one engine per revision inside `fe_recording`, so no loader can be given
  the engine. Their reads return `UNIMPLEMENTED`. A recorded handle names the recording's
  engine, whose artifacts the replay's engine does not hold anyway.
- Version comparison replays the revisions one after the other, not concurrently; the
  allocator peak covers buffer pools created with the engine's hooks only (not heap memory
  nodes allocate otherwise, nor the reader's restore pool). Float and point cloud payloads
  are read in host byte order. The Web Studio runs comparisons in its 版本对比 view ([web-studio.md](web-studio.md#debugger-and-version-comparison-fr-web-062)).
