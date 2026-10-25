# Shadow runs

A shadow run validates a graph revision against live production data without touching
production: a second graph instance in the same process receives the packets a running
production instance pushes, and its graph outputs are compared online with the production
outputs. API: `include/flowengine/recording/shadow.h` (optional module `fe_recording`); Control
API: `shadow.start`, `shadow.status`, `shadow.stop` ([control-api.md](control-api.md#shadow-runs)).

> **Cost.** The shadowed segment runs twice. Count on roughly **twice its CPU and twice its
> memory**, plus the production packets the shadow holds (bounded, see [Memory](#memory)).
> Give the shadow engine its own workers (and, where the platform can bind, its own CPUs) so it
> competes with production as little as possible.

```cpp
#include "flowengine/recording/shadow.h"

fe::recording::FloatToleranceOptions tolerance;
tolerance.abs_tolerance = 1e-4;
fe::recording::ShadowOptions options;
options.comparators.push_back(fe::recording::ComparatorRule::for_output(
    "depth", fe::recording::float_tolerance_comparator(tolerance)));
options.engine.default_domain_workers = 2;   // the shadow's own workers

auto shadow = fe::recording::ShadowRun::start(*production, candidate, options).value();
// ... production keeps running ...
fe::recording::ShadowReport live = shadow->report();       // drops, pairs, differences
fe::recording::ShadowReport last = shadow->stop().value();  // final report
```

## What the shadow receives

`ShadowRun::start()` attaches a tap to the production `GraphInstance`. The tap sees each packet
as the production instance pushes it into an edge, under the production instance's scheduling
lock, and does only this: it takes the shadow's lock, appends the `PacketRef` to a bounded
queue (or counts a drop) and returns. It never allocates payloads, never calls into the shadow
engine, never wakes a thread (that would be a system call on the production thread) and never
waits. While no shadow is attached the production path pays one null test per pushed edge.

The shadow's driver thread polls the queue every millisecond (so a shadow lags production by
up to 1 ms more) and feeds the queued packets to the shadow source node, which emits
the very same `PacketRef`: **payload bytes are never copied** (`CopyStats` stays at 0). One
packet is emitted per activation of the shadow source, so a slow shadow fills its own edges,
then the queue; from then on packets are **dropped for the shadow** and counted
(`ShadowReport::dropped`, `dropped_bytes`). Production never sees backpressure from the shadow.

Data packets and watermarks are fed; End-of-Stream and barriers are not. The shadow source
ends once every injected production port has sent End-of-Stream and the queue is empty, or at
`stop()`. The shadow itself ends when the production run has ended too (or at `stop()`): the
production outputs downstream of the fed ports may still be on their way when those ports end,
and they are compared, not counted unpaired. A shadow covers at most one production run: the
running one, or the first run of an instance that never ran. A run that ends without
End-of-Stream on every fed port (an immediate stop, a cancellation, a failure) ends the shadow
too: it notices within 10 ms and ends once it has fed what it queued.

## The shadow graph

The shadow graph is derived from the given revision exactly as a replay derives its graph
([replay.md](replay.md)), with the production instance's output ports in place of recorded
channels:

| Option | Effect |
|---|---|
| `injections` empty | every source of the production graph (a node without inputs, or a graph input) that the shadow graph also has feeds the same consumers in the shadow graph; those sources are removed from the shadow |
| `injections[i]` = `{from_node, from_port}` | that production output port feeds the consumers of the same port in the shadow graph (the "segment" from there on); upstream nodes that only fed it are removed |
| `injections[i]` with `node`, `port` | that production port feeds this shadow input port |

Then:

- **Side effects are isolated by the replay rules** (FR-REPLAY-005): every node that declares
  `NodeDescriptor::side_effect` (device writes, production sinks, irreversible actions) is
  replaced by an inert stub that consumes its inputs, emits nothing and refuses its
  Operations, unless `allow_side_effects` is set (the Control API never sets it).
  `ShadowInfo::stubbed_nodes` lists them.
- **Its own engine.** The shadow runs on an engine of its own (`ShadowOptions::engine`), so on
  workers of its own; every node is placed on `ShadowOptions::domain` (empty: that engine's
  default domain). Null hooks take the production engine's allocator, log sink and copy stats;
  the packet tap is never used. Leave `engine.artifact_directory` and `engine.state_store`
  empty (the defaults) so the shadow's artifacts and checkpoints never mix with production's.
- Debug sessions, recordings and checkpoints of the production instance are unaffected; a
  shadow does not mark production runs debug-tainted (it changes nothing the production run
  computes).

## Online comparison

Every graph output that both graphs have (by name) is compared. The production side is what
the production instance pushes into the output's edge; the shadow side is what reaches the
shadow's output. Packets are paired by:

| `pairing` | Pairs |
|---|---|
| `StreamFrame` (default) | the k-th production and k-th shadow packet with the same `(stream_key, sequence)` |
| `Order` | the i-th production and the i-th shadow packet. Only meaningful while nothing is dropped: after the first drop every later pair is misaligned |

Each pair is judged on its own by a fresh comparator of the output's rule
(`ComparatorRule`, the C5 comparators of [replay.md](replay.md#version-comparison-fr-replay-004)):
`exact_comparator()` by default (packet digests: header content, metadata and payload bytes;
per-run fields such as packet IDs and Config Epochs are left out), `float_tolerance_comparator()`
or `point_cloud_comparator()`. An output a comparator cannot read is refused by `start()`
(`InvalidArgument`). A failing verdict is a **difference**: counted per output
(`ShadowOutputReport::differences`), kept among the last `max_differences`
(`ShadowReport::recent_differences`: output, frame, stream key, production and shadow packet
IDs, comparator metrics, detail), written to the log and published on the production engine as
an `Alert` event with component `shadow` (at most one per output and second).

Packets waiting for their partner are bounded per output and side (`max_pending`); the oldest
beyond it, and whatever is left when the shadow ends, are counted **unpaired**
(`unpaired_production`, `unpaired_shadow`), not as differences. Unpaired packets are expected:
a production output whose input the shadow dropped never gets a partner, nor do the outputs of
frames that were in flight when the shadow was attached. Keep `max_pending` above
`queue_packets` plus what the shadow graph holds in flight, or a lagging shadow pairs nothing.

The comparison runs on the shadow's driver thread, never on a production thread; a slow
comparator (large point clouds) slows the shadow, which then drops more.

## Memory

Everything the shadow holds is bounded:

| What | Bound |
|---|---|
| production packets queued for the shadow | `queue_packets` packets and `max_held_bytes` payload bytes (together with the next row) |
| production outputs waiting for a partner | `max_pending` per output, and `max_held_bytes` |
| shadow outputs waiting for a partner | `max_pending` per output |
| packets inside the shadow graph | its edges' queue limits, as in any graph |
| kept differences | `max_differences` |

`ShadowReport` shows `queue_peak`, `held_bytes` and `held_peak_bytes`. Payloads the shadow
holds stay allocated in **production pools** until it releases them: size production pools
for `queue_packets` + `max_pending` x outputs + the shadow graph's edge capacities more frames,
or a camera-like source that drops frames when its pool is empty will drop some in
production. A production node that turns a held input buffer back into a writable lease
(`WritableLease::acquire`) finds it shared and its `WritePolicy` applies (a copy, or a
failure under a policy that refuses one), exactly as with a recording tap.

## Lifetime

- One shadow (one runtime tap) per production instance: a second `start()` fails with
  `FailedPrecondition`. So does a `start()` on an instance whose run already ended
  (`Completed`, `Cancelled`, `Aborted`, `Failed`); start the next run first.
- `stop()` detaches the tap, lets the shadow process what it was fed (up to
  `stop_timeout_ns`, then cancels it), compares its last outputs and returns the final report.
  Destroying the `ShadowRun` detaches and cancels at once.
- The production instance may be destroyed first; the shadow then receives nothing more. The
  production engine's hooks (allocator, log sink) must outlive the shadow.
- A shadow run that fails (a node error) ends in state `Failed` with its status, logged and
  published as an `Error` alert; production is unaffected.

## Measuring the production cost

`flowengine-bench --shadow` runs the throughput graph and the latency probe with a shadow of an
identical graph attached ([benchmarking.md](benchmarking.md)); compare its report with a run
without `--shadow`, on the same machine, several times in alternation.
