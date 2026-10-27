# Soak and benchmark tools

Two programs produce the evidence for long-run stability and reference throughput:
`flowengine-soak` (NFR-STAB-001, NFR-STAB-003, PRD §24.1 #20) and `flowengine-bench`
(NFR-PERF-001..005, §24.2). Sources: `tools/perf/`; process sampling:
`src/platform/process_stats*.cpp`. A 72-hour run and 960 MiB/s on reference hardware cannot
be CI gates, so CI runs short smokes with loose bounds and a manual workflow runs the real
thing on a machine the user provides (see [CI](#ci)).

## Building

The tools are built with `FE_BUILD_TOOLS` (default ON for top-level desktop builds, OFF on
Android and iOS). They need only `fe_core`; the optional modules that are built add features:

| Module | Adds |
|---|---|
| `fe_text` (`FE_WITH_TEXT`) | JSON reports; without it the report is CSV (`path,value` lines) |
| `fe_recording` (`FE_WITH_RECORDING`) | the soak records into a bounded pre-record ring |
| `fe_plugins` (`FE_WITH_PLUGINS`) | the soak can insert a plugin node (`--plugin`) |

```bash
cmake -S . -B build -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build build --target fe_soak fe_bench fe_example_plugin
./build/tools/perf/flowengine-soak --help
./build/tools/perf/flowengine-bench --help
```

Measure with a Release build; Debug and sanitizer builds are only good for checking that the
tools run. Neither tool is linked into a library, and `fe_core` does not depend on them.

## flowengine-soak

Runs a representative real-time graph as a ContinuousStream for `--duration` seconds:

```
cam_l (60 Hz, 256 KiB pooled payloads) ─┬─ left ─────────┐
                                        └─ pose_frame ───┤
cam_r (60 Hz, 256 KiB)                 ─┬─ right ────────┤  fusion: Input Groups
                                        └─ calib_frame ──┤    stereo       ExactKey (sequence)
imu (240 Hz)                           ──── imu ─────────┤    pose         NearestTimestamp
calib (10 Hz)                          ──── calib ───────┘    calibration  LatestBefore
fusion.frames ─┬─ [plugin node] ─ frame_sink (reads every page)
               ├─ preview (LatestOnly edge, drops by design)
               └─ (recording tap: Triggered, bounded ring)
fusion.poses ── accumulator (Checkpointable, Hot "gain") ── pose_sink
```

Sources are paced, camera-like nodes on their own threads: they fill a block of their bounded
pool in place and drop the frame when no block is free or when they were activated a whole
period late, as a camera would. Incomplete matches are dropped after a timeout, so a dropped
frame never holds the other inputs back. While the graph runs the tool:

- takes a checkpoint every `--checkpoint-interval` s (default 30) into an in-memory state
  store and deletes every record of all but the newest two (manifest, node records, Input
  Group buffers), so the store stays bounded;
- commits a Hot config transaction every `--config-interval` s (default 5), alternating the
  NextPacket and Immediate boundaries;
- drains an event subscription (capacity 256, DropOldest) on its own thread;
- with `fe_recording`, records `fusion.frames` at FullPayload in Triggered mode (ring of half
  the camera pool, 0.5 s pre/post window, capacity `--record-max-mib` with
  DropOldestSegment) and triggers it every `--trigger-interval` s (default 60); the
  recording goes to a new temporary directory, removed at the end unless `--record-dir` is
  given; `--no-record` turns it off;
- with `--plugin <library>` (and `--plugin-node`, default `example.checksum`), runs that
  plugin node between `fusion.frames` and `frame_sink`;
- samples every `--interval` s (default `max(1, duration / 4096)`, so a 72-hour run keeps
  about 4096 samples): process RSS and its high-water mark, open file descriptors (Windows:
  kernel handles), threads, buffer pool bytes and blocks in use, edge queue depths, Input
  Group buffers, edge / source / event / recording drop counters, frames and sink packets.

Stop the run early with Ctrl-C only if you do not need the report; the report is written
after a graceful stop at the end of `--duration`.

### Pass criteria

Exit code 0 when every check below passes, 1 when one fails, 2 for usage or setup errors.

**No sustained growth** of RSS, open handles and threads (NFR-STAB-001). For each metric,
over the samples taken after the warm-up (`--warmup`, default 10% of the duration clamped to
[2 s, 30 min]):

| Quantity | Definition |
|---|---|
| baseline | median of the first `max(3, n/10)` samples after the warm-up |
| growth | `max(samples after warm-up) − baseline`; fails above *max growth* |
| trend | least-squares slope over the second half of the post-warm-up samples, per hour; fails when it exceeds *max slope* **and** the rise it projects over the second half exceeds `max(noise floor, 3 × residual standard deviation)` |
| evaluated | fewer than 4 samples after the warm-up fail the metric |

The second trend condition keeps noise and one-off allocator steps of short runs from reading
as a trend; on long runs the slope bound dominates. With the RSS defaults, a 30-minute run
(warm-up 3 min) flags a leak by its trend from about 35 MiB/h (8 MiB over the 13.5-minute
second half) and by growth from about 140 MiB/h; a 72-hour run (warm-up 30 min) flags one by
its trend from 4 MiB/h and by growth from about 0.9 MiB/h (64 MiB over 71.5 hours).

| Metric | max growth | max slope | noise floor | Options |
|---|---|---|---|---|
| RSS | 64 MiB | 4 MiB/h | 8 MiB | `--max-rss-growth-mib`, `--max-rss-slope-mib-h`, `--rss-floor-mib` |
| open handles | 8 | 1/h | 2 | `--max-handle-growth`, `--max-handle-slope-h`, `--handle-floor` |
| threads | 4 | 1/h | 2 | `--max-thread-growth`, `--max-thread-slope-h`, `--thread-floor` |

A metric the platform cannot measure is reported as `unsupported` (and listed under
`unsupported`), never estimated, and is not judged: open file descriptors on iOS, every metric
on platforms without an implementation in `src/platform/process_stats_*.cpp`.

**Bounded resources** (NFR-STAB-003), checked at every sample: no edge queue above its
capacity (or staged packets above `max_staged_packets`), no Input Group buffer above its
`max_packets`, no pool above its block bound; and after each checkpoint is pruned, no state
store key of a pruned checkpoint is left (its manifest, node records and Input Group buffers).

**The run itself:** it completes (graceful stop → `Completed`), every checkpoint and every
config commit succeeds, the recording does not stop by itself, and packets keep reaching the
sinks in the second half of the run (a stalled graph would grow nothing).

### Reading the report

`--report` (default `flowengine-soak-report.json`, or `.csv` without `fe_text`) holds:

| Key | Content |
|---|---|
| `verdict`, `failures` | `pass` / `fail` and why |
| `host` | `--label`, OS, architecture, compiler, logical CPUs, what `openHandles` counts |
| `config` | the run's options |
| `metrics.<rss\|openHandles\|threads>` | `baseline`, `max`, `last`, `growth`, `slopePerHour`, `projectedRise`, `residualStddev`, the `bounds` applied, `verdict` and `reason`; `rss` in MiB |
| `observed` | peaks (RSS, pool bytes, queue depth, edge depth, group buffers), frames, drops, sink packets, matches per Input Group, events (delivered, gaps, dropped), checkpoints, config commits, recording counters |
| `bounds` | violations of the bounded-resource checks (edges, groups, pools, state store) |
| `run` | final run state and status |

`--samples <file.csv>` appends one row per sample while the run goes on (flushed each time),
so a run that dies at hour 60 still leaves its data. Columns: `t_s`, `rss_bytes`,
`peak_rss_bytes`, `open_handles`, `threads`, `pool_allocated_bytes`, `pool_in_use_blocks`,
`queue_depth`, `group_buffered`, `edge_dropped`, `source_drops`, `frames_emitted`,
`sink_packets`, `events_delivered`, `events_dropped`, `recording_dropped`, `recording_bytes`
(an unsupported metric is an empty field). Plot RSS against `t_s` to see the shape the
verdict summarizes.

The samples the tool keeps in memory are reserved up front, so its own bookkeeping does not
show up as growth.

## flowengine-bench

Four phases, each on a fresh engine. Defaults are the NFR-PERF-002 reference graph.

1. **Throughput** (NFR-PERF-001/002). `--channels` (8) paced sources, `--payload-kib` (4096)
   per frame at `--fps` (30) for `--duration` s (20), each with a pool of `--pool-frames` (8)
   blocks, feed a zero-copy forwarder whose output fans out to `--fanout` (2) read-only sinks.
   Forwarders and sinks run on a `work` domain of `--workers` threads. `--touch` decides how
   much of each payload the source writes and the sinks read: `stamp` (8 bytes), `pages` (one
   word per 4 KiB page, the default: every page is touched at little CPU cost) or `full`
   (every byte). `--fps 0` runs as fast as possible (`--frames` per source; backpressure and
   the pool bound the rate). Reported: achieved input rate (frames emitted × payload ÷ time
   from the first emit to the last delivery), the offered rate, the consumed rate, frame drops
   (late activations, no free pool block), lost deliveries, source→sink latency under load,
   payload copies, and peak RSS above the RSS at start against the static budget
   `channels × pool-frames × payload + --memory-overhead-mib` (128 MiB).
2. **Latency** (NFR-PERF-003). One source at `--latency-rate` Hz (1000) → one no-op node on
   its own one-worker domain, nothing else running, for `--latency-duration` s (5): the
   single-hop scheduling latency (source emit → the node's `process()`), P50/P95/P99/max,
   after `--warmup` s (1), against the initial 200 µs P99 target.
3. **Metrics overhead** (NFR-PERF-004). The throughput topology as fast as possible with 4 KiB
   stamped payloads (`--overhead-frames` per source, 2000), with every metric off
   (`node_latency_metrics = false`, `event_history = 0`) and with the defaults, interleaved for
   `--overhead-rounds` (3), best rate of each: the same setups as
   `tests/observability_overhead_test.cpp`. Reported against the 5% bound.
4. **Placement jitter** (NFR-PERF-005, §24.2). The latency probe while the throughput graph
   runs, for `--jitter-duration` s (10) per mode: first with every domain Automatic, then with
   the probe's domain Restrict to the last allowed CPU and the `work` domain Restrict to the
   others. The jitter is P99 − P50 of the hop latency; the verdict is `improved`, `not worse`
   (within 10%) or `worse (analyse ...)`. Where the platform cannot bind workers (macOS, iOS;
   `EngineCapabilities::placement_restrict` false) or fewer than two CPUs are allowed, the
   phase reports `applicable: false` with the reason instead of numbers. A `worse` verdict
   calls for an analysis (§24.2): look at what else runs on the probe CPU (interrupts, the
   sources' own threads, which are not placed), SMT siblings and frequency scaling.

Set `--latency-duration`, `--overhead-frames` or `--jitter-duration` to 0 to skip that phase;
the throughput phase always runs. With `--fps 0`, the jitter phase's load runs at 30 FPS (an
unpaced load would end long before the probe).

`--shadow` (needs `fe_recording`) attaches a shadow run of an identical graph, on an engine of
its own with 2 workers, to the throughput graph and to the latency probe
([shadow-run.md](shadow-run.md)); the report adds `throughput.shadow`, `latency.shadow` and
`jitter.shadow` (`fed`, `dropped`, `queuePeak`, `heldPeakBytes`). Compare the production
figures (single-hop P99, frame drops, achieved rate) of runs with and without `--shadow`,
alternating them several times on an otherwise idle machine. The shadow's queued packets keep
pool blocks of the production sources allocated, so with the default `--pool-frames` 8 a
shadow that falls behind can make paced sources drop frames: that is the pool sizing the
shadow-run documentation asks for, not a scheduling cost.

### Gates

Exit code 0 when the throughput run completes with every delivery made, zero payload bytes
were copied (the bench's own `CopyStats` and the global counter, NFR-PERF-001), peak memory
stays within the static budget, and, if `--min-throughput-fraction` is given, the achieved
rate reaches that fraction of the offered rate. 1 otherwise, 2 for usage or setup errors.
Latency, overhead and jitter are reported, never gated: they depend on the machine.

### Reading the report

`--report` (default `flowengine-bench-report.json`): `host`, `config`, `throughput`
(`achievedMiBps`, `offeredMiBps`, `consumedMiBps`, `framesPlanned`, `framesEmitted`,
`drops`, `deliveriesLost`, `pipelineLatency`), `copies`, `memory` (`budgetBytes`,
`peakAboveStartBytes`, `withinBudget`, `processHighWaterBytes`), `latency.singleHop`,
`overhead` (`throughputLoss`, `withinBound`), `jitter` (`applicable`, `automatic`,
`restrict`, `verdict`), `verdict`, `failures`. Latencies are in microseconds; histogram
percentiles are at most 12.5% above the true value (`flowengine/metrics.h`).

## flowengine-ipc-bench

Large frames from one engine source to N process plugin nodes, over the copy path of process
plugins (B8, FR-IPC-002) and, in builds with `FE_WITH_SHM_IPC`, through shared memory (C13,
FR-IPC-004): the "大帧一对多" benchmark of the PRD §24.3 admission
([shm-ipc-admission.md](shm-ipc-admission.md)). Built with the tools when process plugins are
(`fe_ipc_bench`); it loads the example plugin (`example.checksum`, which reads every payload
byte and forwards a packet sharing the payload) into one `flowengine-plugin-host`.

Per payload size (`--payload-kib`, default `1024,4096,16384`), consumer count (`--consumers`,
default `1,2,4`) and mode (`--modes`, default `copy,shm`): an unpaced source emits `--frames`
(200) frames from a pool of `--pool-frames` (8) blocks, HostHeap for `copy`, SharedMemory for
`shm`; each frame fans out to N checksum nodes, whose outputs go to one sink in the engine.
Each configuration runs `--rounds` (3) times; the median round is printed and written to
`--report`: source frames per second, delivered GiB/s (N × frames × size ÷ time from the first
frame emitted to the last packet the sink took), payload copies per source frame
(`CopyReason::Ipc`: 2N for `copy`, about 0 for `shm`; the first frame of a run is copied while
the host attaches the pool's segment) and source-to-sink latency P50/P99 in ms. `shm` is
skipped in builds without `FE_WITH_SHM_IPC`. Exit code 1 when a run fails, 2 for usage errors.

```bash
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DFE_WITH_SHM_IPC=ON
cmake --build build-rel --target fe_ipc_bench fe_example_plugin fe_plugin_host
./build-rel/tools/perf/flowengine-ipc-bench --label "<machine>" --report ipc-bench.json
```

### Chunk checksum overhead (E3, protocol version 6)

From protocol version 6 every copied payload chunk is summed with CRC32C on the sending and
the receiving side ([plugin-sdk.md](plugin-sdk.md), FR-DATA-021); payloads that travel through
shared memory are not. Measured on an Apple M-series laptop (macOS, arm64, Release, busy with
other builds, so absolute figures are low and noisy; not reference hardware): the CRC32C runs at
7.8 GB/s per core with the AArch64 hardware instructions and 1.1 to 1.8 GB/s with the table
fallback, so a copied GiB costs about 0.13 s (hardware) or 0.6 to 0.9 s (fallback) of CPU for
the checksum on each side. The x86-64 SSE4.2 path was checked for correctness only (under
Rosetta), not timed:

| Case | Without (version 5) | With (version 6) |
|---|---|---|
| One channel, Unix socket pair, 64 × 16 MiB payloads, 256 KiB chunks, best of 8 | 1.59 GiB/s, 0.65 CPU-s per GiB | 1.33 GiB/s, 0.85 CPU-s per GiB (wall +19%, CPU +31%) |
| The same with 64 KiB chunks | 1.62 GiB/s, 0.64 CPU-s per GiB | 1.33 GiB/s, 0.82 CPU-s per GiB (wall +22%, CPU +28%) |
| `flowengine-ipc-bench --modes copy`, 1 and 16 MiB × 1 and 4 consumers, best of three runs of the median of five | 0.84 / 0.84 / 0.65 / 0.70 GiB/s | 0.76 / 0.64 / 0.74 / 0.64 GiB/s |

On the bare channel the checksum is a visible cost, about a fifth of the copy path's
throughput; with a plugin that reads every byte (`example.checksum`) and the engine around it
the difference falls inside the run-to-run noise of a shared machine (the two builds swapped
places between runs). Build the commit before E3 next to this one and run the same command
on each, on a quiet machine, to measure it for a configuration. Shared memory (`--modes
shm`) is unaffected. The checksum loop is one dependent chain of CRC instructions; interleaving
several independent streams is the way to make it faster if a reference measurement shows the
cost to matter.

### Transport metrics overhead (E5)

The transport counters ([plugin-sdk.md](plugin-sdk.md), Transport metrics) cost relaxed atomic
adds per write call and two `steady_clock` reads (18 ns each here) per frame and per payload
chunk. Measured on an Apple M-series laptop (macOS, arm64, Release, `-O2`, a transport that
discards the bytes so that no system call hides the difference, chunk checksums on, best of 7
rounds of the mean per frame; busy machine, not reference hardware):

| Frame | Without counters | With counters |
|---|---|---|
| no payload (a Ping) | 175 ns | 199 ns (+24 ns) |
| 4 KiB payload | 691 ns | 750 ns (+58 ns) |
| 256 KiB payload (one chunk) | 32.8 µs | 31.9 µs (inside the noise) |
| 16 MiB payload (64 chunks) | 2.03 ms | 2.03 ms (+0.06%) |

A real write to a socket costs microseconds, so the counters stay below 1% of a small frame and
vanish for payloads. The reading side is symmetric (the same atomics and clock reads around the
header checks and the CRC32C check). The heartbeat thread adds one mutex-protected sample per
channel about every 100 ms; no data path takes that mutex.

## Payload compression (fe.lz, E10)

`flowengine-codec-bench` (built with the tools, `fe_codec_bench`) measures the SDK's `fe.lz`
codec ([recording-format.md](recording-format.md#codec-felz-version-1)) on generated payloads:
a lidar-like point cloud (1 Mi points of float32 x, y, z, intensity), 1920 × 1080 grey and
RGB camera frames with 1-2 levels of sensor noise, a 1280 × 720 16-bit depth image, JSON log
lines, zeros and random bytes. It encodes and decodes each `--rounds` (5) times, reports the
best round in MB/s of raw bytes and checks every round trip (exit code 1 when one differs).
`--scale` shrinks or grows the payloads.

```bash
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DFE_BUILD_TOOLS=ON
cmake --build build-rel --target fe_codec_bench
./build-rel/tools/perf/flowengine-codec-bench
```

Developer measurement (Apple M-series laptop, macOS, arm64, Release, one core, busy machine;
not reference hardware):

| Payload | Raw | Encoded | Ratio | Encode MB/s | Decode MB/s |
|---|---|---|---|---|---|
| point cloud (float32 xyzi) | 16 777 216 | 15 546 803 | 1.08× | 398 | 1375 |
| camera grey 8-bit | 2 073 600 | 1 398 533 | 1.48× | 313 | 521 |
| camera RGB 8-bit | 6 220 800 | 4 211 401 | 1.48× | 275 | 477 |
| depth 16-bit | 1 843 200 | 1 127 106 | 1.64× | 380 | 482 |
| JSON log text | 4 194 304 | 898 997 | 4.67× | 663 | 1388 |
| zeros | 4 194 304 | 16 462 | 254.8× | 16 497 | 24 636 |
| random | 4 194 304 | 4 194 313 | 1.00× | 18 193 | 43 710 |

What it says. A byte-oriented LZ77 finds little to repeat in dense floats or in the noisy low
bits of camera pixels; it does well on text, metadata, flat image regions and zero runs, and
it gives up quickly on random data (stored with a 9-byte header, at memory speed). A recording's
chunks are mostly headers, metadata and timeline entries: the CLI test recording of
`examples/basic_graph` (`run --record --record-level payload --record-compression fe.lz`)
stores 3 478 of its 95 481 raw chunk bytes (27×). Across a link, at about 300-400 MB/s encode
per core, compressing pays off where the link is slower than that and the data repeats; on a
local process plugin, or for point clouds, leave the data type unbound. A transform that
separates float bytes (byte shuffle) or a stronger entropy coder would compress point clouds
further; neither is in this release.

## CI

| Where | What |
|---|---|
| `ci.yml` → every ctest run | `perf_growth_test` (growth detection on synthetic series, the sampler on the runner's platform, the report writer); `perf_soak_smoke` (15 s, loose RSS bounds) and `perf_bench_smoke` (2 × 512 KiB × 30 FPS, 2 s), labelled `perf`: exclude them with `ctest -LE perf` |
| `ci.yml` → `perf-smoke` | Release build on ubuntu-latest: a 3-minute soak with the default criteria and the example plugin, a 4 × 1 MiB bench, a 1 MiB × {1, 2} IPC bench (copy baseline: the job builds without `FE_WITH_SHM_IPC`); reports uploaded as artifacts |
| `soak.yml` → `soak-30min` | nightly and on demand (`mode: smoke-30min`): a 30-minute soak on ubuntu-latest |
| `soak.yml` → `reference` | on demand only (`mode: reference`): the full bench and the 72-hour soak on a self-hosted runner |

### Running the reference workflow

The reference run needs the reference machine registered as a
[self-hosted runner](https://docs.github.com/actions/hosting-your-own-runners) of the
repository; GitHub-hosted jobs stop after 6 hours and are not reference hardware, and the job
refuses to run on one. The runner needs CMake ≥ 3.20, Ninja, a C++17 compiler and bash (Git
Bash on Windows). Give it a label (default `flowengine-reference`), then run *Soak and
reference benchmark* with `mode: reference`, `runner_labels` (a JSON array, default
`["self-hosted", "flowengine-reference"]`), `soak_hours` (72), `bench_seconds` (600) and
`label` (the hardware description written into the reports). Keep the machine otherwise idle
for the duration. The reports are uploaded as the `reference-reports` artifact.

## Results

Fill one table per machine from the reports. Label every result with the hardware; numbers
from anything but the reference machine are not acceptance evidence.

### Template

| | |
|---|---|
| Hardware label | `host.label` |
| CPU / cores / memory / OS | |
| Build | compiler (`host.compiler`), build type, commit |
| **Soak** duration / interval / warm-up | `config.durationS` / `config.intervalS` / `config.warmupS` |
| RSS baseline → max, growth, trend | `metrics.rss.*` |
| Open handles baseline → max | `metrics.openHandles.*` |
| Threads baseline → max | `metrics.threads.*` |
| Frames, source drops, checkpoints, config commits | `observed.*` |
| Soak verdict | `verdict` |
| **Bench** offered → achieved MiB/s | `throughput.offeredMiBps` → `throughput.achievedMiBps` |
| Frame drops (late / no buffer), lost deliveries | `throughput.drops.*`, `throughput.deliveriesLost` |
| Payload copies | `copies.payloadCopies` (must be 0) |
| Peak memory above start / budget | `memory.peakAboveStartBytes` / `memory.budgetBytes` |
| Single-hop P50 / P99 (target P99 ≤ 200 µs) | `latency.singleHop.*` |
| Default-metrics throughput loss (bound 5%) | `overhead.throughputLoss` |
| Jitter P99 − P50 Automatic / Restrict, verdict | `jitter.*` |
| Bench verdict | `verdict` |

### Developer measurements (not reference hardware)

Measured while developing B11 (the B11 PR's code; on macOS the default build without
`CMAKE_BUILD_TYPE`, i.e. unoptimized Apple clang 17; in the container RelWithDebInfo GCC 13). They show that the tools work end to end and
what the numbers look like; they are **not** acceptance evidence.

| | Developer Mac | Docker Linux VM on the same Mac |
|---|---|---|
| Hardware label | Apple Silicon, 8 logical CPUs, macOS 26 | Ubuntu 24.04 container, arm64, 8 CPUs, 16 GiB |
| Soak duration / interval / warm-up | 600 s / 1 s / 60 s | 180 s / 1 s / 18 s |
| RSS baseline → max, growth, trend | 20.0 → 24.3 MiB, +4.3 MiB, −7 MiB/h | 15.7 → 21.9 MiB, +6.2 MiB, +219 MiB/h (projected rise 4.9 MiB < 8 MiB floor: one step in a 3-minute run) |
| Open fds baseline → max | 5 → 5 | 4 → 4 |
| Threads baseline → max | 13 → 13 | 13 → 13 |
| Frames (source drops), checkpoints, config commits | 221 574 (431), 19, 119 (none failed) | 66 550 (52), 5, 35 (none failed) |
| Soak verdict | pass | pass |
| Bench offered → achieved | 960 → 960.5 MiB/s (60 s) | 960 → 961.0 MiB/s (30 s) |
| Frame drops, lost deliveries | 0 / 14 400, 0 | 0 / 7 200, 0 |
| Payload copies | 0 | 0 |
| Peak memory above start / budget | 34.3 / 384 MiB | 33.7 / 384 MiB |
| Single-hop P50 / P99 (idle, 1 kHz) | 74 / 492 µs | 82 / 328 µs |
| Default-metrics throughput loss | 0.3% | −4.6% (noise: defaults ran faster) |
| Jitter P99 − P50 Automatic / Restrict | not applicable (macOS cannot bind) | 594 / 340 µs: improved |
| Bench verdict | pass | pass |

The single-hop P99 is above the initial 200 µs target on both: neither is the reference
machine nor tuned for latency (no isolated CPUs, a VM, desktop power management); NFR-PERF-003
expects the threshold to be calibrated on the reference hardware.

## Footprint: core size increment and idle memory

`tools/perf/measure_footprint.py` measures NFR-LIGHT-004 (Embedded Core increment, target
<= 8 MiB on x86_64 Release) and NFR-LIGHT-005 (idle resident memory of a Core with no
graph, target <= 32 MiB). It runs on macOS and Linux and needs a Release build with
`fe_core` (and `fe_service_bin` for the service figure):

```sh
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DFE_BUILD_TESTS=OFF
cmake --build build-rel --target fe_core fe_service_bin
python3 tools/perf/measure_footprint.py --build-dir build-rel --label "<hardware>" --report footprint.json
```

Definitions, chosen to follow the PRD wording:

- **Core increment** = stripped size of `tools/perf/footprint/engine_probe.cpp` (links only
  `fe_core`, creates an `Engine`) minus the stripped size of `baseline_probe.cpp` (the same
  C++ runtime features, no FlowEngine). Both link with the linker's dead-strip option
  (`-dead_strip` / `--gc-sections`). The C++ runtime is linked dynamically, so it is in
  neither binary; optional modules are not linked. The static library is not the increment:
  the linker takes only the objects the probe references.
- **Idle RSS** = resident set size (`ps -o rss`) of `engine_probe` after 3 s holding an idle
  `Engine` (no graph instantiated, no run), median of 3 runs, next to the process floor
  (`baseline_probe`); and of `flowengine-service --port 0` idle (no client). NFR-LIGHT-005
  gives the Engine Service its own budget, not set yet, so the 32 MiB target is applied to
  the core only and the service number is reported without a verdict.

The CI `perf-smoke` job runs it on `ubuntu-latest` (x86_64) and uploads
`footprint-report.json` in `perf-smoke-reports`; that is the first x86_64 figure and, like
all CI numbers, not reference hardware (unverified until CI runs again).

### Developer measurements (not reference hardware)

| | Apple M1 Mac |
|---|---|
| Hardware | Apple M1, 8 logical CPUs, 16 GiB, macOS 26 (Darwin 25.3.0), arm64 |
| Build | Release (CMake default flags), Apple clang 17.0.0 |
| `libfe_core.a` | 4.50 MiB (all objects; not the increment) |
| **Core increment, stripped** | **0.40 MiB** (417 296 B; unstripped 0.48 MiB). Target <= 8 MiB: met on arm64; x86_64 not measured |
| Idle RSS, process floor / `Engine` without graph | 1.2 / 0.9 MiB (page-granular `ps` values; differences below 1 MiB are noise). Target <= 32 MiB: met |
| `flowengine-service` idle RSS | 6.7 MiB (no budget defined yet) |
| `flowengine-service` binary, stripped | 4.76 MiB (all enabled modules and the reference nodes; not the core increment) |

Caveats: arm64 rather than x86_64, and not the reference machine, so this run does not accept
NFR-LIGHT-004. The increment depends on what the probe references (an `Engine` with the
default options, no reference nodes, no JSON); a product that links more of the API
(`instantiate`, run plans, state services) pulls in more of `fe_core`, so the figure shows
the headroom (0.4 of 8 MiB), not the size of every product. Idle RSS is one `Engine` before
any graph: it is a floor, not the working set of a loaded system (that is `flowengine-soak`'s
RSS).
