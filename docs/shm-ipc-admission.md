# Zero-copy IPC extension: PRD §24.3 admission report

Slice C13 (`docs/plan-milestone-c.md`), FR-IPC-004. Build option `FE_WITH_SHM_IPC`, **OFF by
default on every platform**. This report records what was checked for each admission item of
PRD §24.3 and what is still open. The extension stays off by default until the open items
below are closed on the target platforms and reference hardware.

## Verdict

| | |
|---|---|
| Recommendation | Keep `FE_WITH_SHM_IPC=OFF` by default. Functionally complete on macOS; Linux and Windows have not been built or run (CI is blocked), and the benchmark has not run on reference hardware. |
| Measured benefit | 3.4–5.8× the frames per second of the copy baseline and no payload copies, on a developer Mac (not reference hardware): see [Benchmark](#benchmark). |
| Open before a default change | Windows build and tests (`shm-ipc` CI job), Linux build and tests under the sanitizers (`sanitize (*, shm ON)` CI jobs), the benchmark on reference hardware, a packaging/license review sign-off. |

## What the extension does

- **Owner pools.** In a build with the option, `fe::BufferPool::create()` accepts
  `MemoryDomain::SharedMemory` (other builds keep refusing it with `Unimplemented`). The pool
  keeps the payload bytes of each size class in one shared memory segment, `block_size` (rounded
  up to the alignment) × `max_blocks` bytes, created with the pool and removed with it: POSIX
  shared memory (`shm_open`/`mmap`) on macOS and Linux, a pagefile-backed named file mapping on
  Windows. Block headers (reference counts, pool pointers) stay in private memory: a process
  that maps a segment never sees them. Payloads are filled in place, as from any pool.
- **Negotiation.** The engine sets the `kTransportSharedMemory` capability bit of its Hello
  (protocol version 2 and later, C1) when it was built with the option, the channel is local
  (Unix socket or named pipe; never TCP, so never for remote nodes) and the environment does
  not say `FLOWENGINE_SHM_IPC=0`. A plugin host with the same conditions answers with the bit;
  the engine keeps only bits both ends set. With the bit on both ends,
  `ProcessPluginInfo::capabilities` lists `"shared-memory"`. The protocol version is unchanged
  (3): an older or other peer neither sets nor reads the bit and everything is copied.
- **Transfer.** A payload whose buffer lies in a segment of a SharedMemory pool travels as a
  location (segment, buffer offset, payload offset) instead of its bytes; every other payload
  is copied as before. Per connection, the first payload of each segment is copied while the
  engine offers the segment (`ShmAttach`: ID, name, size); the host maps it read-only and
  answers `ShmAttached` (accepted or refused). A refused segment (it cannot be mapped, the host
  has 4096 already) keeps being copied on that connection. A frame with locations sets a flag
  in the frame header's reserved field and carries a location table in its head; lengths,
  limits and credit costs stay those of the logical payloads, so flow control and backpressure
  are identical whichever way a payload travels. The chunk checksums and payload sequence
  numbers of protocol version 6 (E3, FR-DATA-021; [plugin-sdk.md](plugin-sdk.md)) apply to the
  payloads that are copied, not to the ones that travel as locations: no bytes cross the
  channel for them, so nothing in transit can be damaged or reordered, and the receiver
  already checks every location (segment, offset, length) against what it attached. A frame
  with both kinds numbers and checksums only its inline payloads.
- **Leases.** For each location it sends, the engine holds a reference to the buffer until the
  host gives it back (`ShmRelease`, batched by a sender thread in the host as soon as the last
  local reference to the wrapped buffer goes). The buffer can therefore neither return to its
  pool nor be taken over by a `WritableLease` while the plugin may read it. On the host the
  bytes are wrapped as a buffer of the receive pool that reports `SharedMemory`, is never handed
  out as an exclusive lease (`CopyOnWrite` copies it into the receive pool, `RequireExclusive`
  fails) and lives on the mapping, which stays until the last wrapped buffer is gone.
- **Return path.** A payload the host sends that lies in a segment it attached (a plugin
  forwarding or annotating its input) goes back as a location in the engine's own segment: the
  engine resolves it to the buffer it holds a lease on and delivers that buffer, so a frame
  makes the round trip without a single copy.
- **Cleanup.** See [resource cleanup](#resource-cleanup).

Code: `src/platform/shm.h` (+ `shm_posix.cpp`, `shm_windows.cpp`), `src/internal/shared_memory.h`
(+ `src/shared_memory.cpp`, `src/buffer_pool.cpp`), `src/process_plugin/shm_link.h` (+ `.cpp`),
the frame changes in `src/process_plugin/protocol.{h,cpp}`. Tests: `tests/shm_ipc_test.cpp`
(built only with the option) and `tests/shm_helper.cpp` (the process the tests kill).

## §24.3 items

| §24.3 item | Status | Evidence |
|---|---|---|
| Built, packaged and license-reviewed on the target platforms | macOS: built and tested. Linux, Windows: not built (CI blocked); Windows code never compiled | [Platforms](#platforms) |
| Process crash | Pass (macOS) | [Process crash and abnormal exit](#process-crash-and-abnormal-exit) |
| Abnormal exit | Pass (macOS) | same |
| Version coexistence | Pass (macOS) | [Version coexistence](#version-coexistence) |
| Resource cleanup | Pass (macOS) | [Resource cleanup](#resource-cleanup) |
| Measurable benefit over the baseline (large frames, one to many) | Pass on a developer Mac; reference hardware pending | [Benchmark](#benchmark) |
| Can be turned off completely; no effect on the Core public API and the plugin ABI | Pass | [Off switch, API and ABI](#off-switch-api-and-abi) |
| No change to Execution Domain, cancellation, backpressure and state semantics | Pass | [Semantics](#semantics) |
| No extension concept leaks into the public graph model | Pass | [Semantics](#semantics) |
| Upgrade regression and rollback plan | Defined | [Upgrade and rollback](#upgrade-and-rollback) |

### Platforms

- macOS 26.3 (Apple M1, Apple clang): Debug, ThreadSanitizer and AddressSanitizer builds with the
  option ON pass the full test suite (counts in the PR); the new tests also passed 20 repeats
  under TSan and under parallel load.
- Linux: the POSIX code is shared with macOS (`shm_open` needs `-lrt` before glibc 2.34, which
  the build adds). CI covers it in `sanitize (thread|address|undefined, shm ON)` and
  `shm-ipc (ubuntu-latest)`; not run yet.
- Windows: `src/platform/shm_windows.cpp` mirrors the POSIX structure with
  `CreateFileMappingW`/`OpenFileMappingW`/`MapViewOfFile`; it has **never been compiled**. CI
  job `shm-ipc (windows-latest)` builds and tests it; the process-kill and owner-crash cases are
  POSIX-only (a Windows mapping dies with its last handle, so there is nothing to reap).
- Android, iOS: not offered (the option depends on process plugins, a desktop capability).
- Packaging and license: no third-party code (OS APIs only), no new installed artefact or
  public header; the repository has no install or packaging rules to change. A formal license
  review sign-off is still to be done by the project owner.

### Process crash and abnormal exit

| Case | Test (`tests/shm_ipc_test.cpp`) | Result |
|---|---|---|
| Plugin host killed (SIGKILL) while it holds a shared payload | "A plugin host killed while it holds shared payloads gives them back" | The run fails with the signal (FailRun); the engine drops the dead connection's leases; the source pool has no block in use afterwards |
| Plugin host aborts (`abort()`) on a shared payload | "A plugin host that aborts with a shared payload gives it back" | Restart policy: the packet is lost, the run continues on a new host; no block stays in use |
| Engine killed (SIGKILL) while its plugin host holds a payload | "The plugin host removes the segments of an engine killed while it held payloads" | The host sees the end of its channel, waits (at most 2 s) for the engine process to end, removes the engine's segments and registry files, and exits |
| Owner killed with live segments | "The segments of a killed owner are removed by the next one" | A live owner's segments are left alone; after the kill the next owner (or `reap_stale_segments()`) unlinks them |

A plugin host can never corrupt engine memory through the extension: segments are mapped
read-only in the host, and nothing the host sends is trusted: every location is checked
against the attached segment or the leases the engine holds, every shared memory message is
bounds-checked, and a violation ends the host like any other protocol violation (`DataLoss`).

### Version coexistence

| Engine | Plugin host | Result | Test |
|---|---|---|---|
| with the option | protocol version 1 (no transport fields) | copied | "Peers without shared memory get copies" (bad_host `old`) |
| with the option | current version, without the bit (a build without the option) | copied | same (bad_host default mode) |
| with the option, `FLOWENGINE_SHM_IPC=0` | with the option | copied, no `"shared-memory"` capability | same |
| without the bit (a build without the option, or version 1) | with the option | the host does not offer the bit | "The plugin host does not offer shared memory to an engine that does not"; `process_transport_test` "The plugin host answers each engine protocol version it speaks" |
| either | either, over TCP (remote nodes) | never offered | `shared_memory_offered()` accepts local transports only |

Frames with locations or shared memory messages on a connection that did not negotiate them
are protocol violations ("Shared memory frames are refused where it was not negotiated"). The
existing process plugin and transport suites pass unchanged with the option ON, except two
assertions that now expect the extra capability (`process_plugin_test`) and the bit in a
version 2+ HelloReply (`process_transport_test`).

### Resource cleanup

- **Normal paths.** A segment is unmapped and removed when its pool and the pool's last buffer
  are gone. A process that exits normally (`exit()`, return from `main`) also removes the
  segments of pools it never destroyed, and its registry lock, from an `atexit` handler
  ("An owner that exits without destroying its pool leaves no segment behind"). Leases end with
  the host's release, or all at once when the connection ends. When a pool ends, the engine's
  next frame on each connection that attached its segment (a heartbeat at the latest) is
  preceded by `ShmDetach`, and the host unmaps the segment, so a long-lived host does not keep
  the memory of pools that come and go ("The host unmaps the segments of pools that ended",
  "A segment withdrawn before the host answered its offer is forgotten"). Whatever is still
  mapped goes with the host's connection and its last wrapped buffer.
- **Crashes (POSIX).** A segment outlives a killed owner until it is unlinked, and macOS cannot
  list shared memory objects, so every owner registers itself in a private directory,
  `$TMPDIR/fe-shm-<uid>/` (mode 0700, checked to belong to the user): a lock file
  `fe<pid>_<random>.lock` it holds an exclusive `flock` on for its lifetime (created under a
  temporary name and renamed once locked, close-on-exec so children never inherit it), and a
  marker file per segment, written before the segment exists and removed after it was
  unlinked. Segment names are `/fe<pid>_<random>_<sequence>` (at most 31 bytes, the macOS
  limit), never reused. A lock that can be taken belongs to an owner that ended: its segments
  are unlinked by the first segment creation of any later owner, and by a plugin host whose
  engine connection ended without a Shutdown (once the lock is free, waiting at most 2 s for
  the kernel to release it). A live owner's segments are never touched.
- **Windows.** A file mapping is destroyed with its last handle or view; a crashed owner's
  segments disappear once its hosts unmapped them. Nothing to reap.
- **Leak check.** "No segment of this process outlives its pools" checks that no marker of the
  test process remains once its pools are gone; after the full test runs listed in the PR, the
  registry directory was empty and no `flowengine-plugin-host` or helper process remained.

### Benchmark

**Not reference hardware.** Measured on a developer MacBook (Apple M1, 8 cores, 16 GiB,
macOS 26.3), Release build, while other work ran on the machine: indicative only. The admission
needs the same command on the reference hardware the project designates.

Re-run (any desktop machine):

```bash
cmake -S . -B build-rel -G Ninja -DCMAKE_BUILD_TYPE=Release -DFE_WITH_SHM_IPC=ON
cmake --build build-rel --target fe_ipc_bench fe_example_plugin fe_plugin_host
./build-rel/tools/perf/flowengine-ipc-bench --label "<machine>" --report ipc-bench.json
```

Defaults: 200 frames per run from a pool of 8 blocks, unpaced; frame sizes 1, 4 and 16 MiB;
1, 2 and 4 `example.checksum` consumers (each reads every byte of the frame and forwards a
packet sharing it to a sink in the engine); median of 3 rounds. `copy` is the B8 baseline (the
frame crosses the process boundary by copy to each consumer and back); `shm` is the extension.
Delivered GiB/s = consumers × frames × frame size ÷ wall time (see
[benchmarking.md](benchmarking.md#flowengine-ipc-bench)).

| Frame | Consumers | copy frames/s | shm frames/s | shm ÷ copy | copy GiB/s delivered | shm GiB/s delivered | copies per frame (copy / shm) | p99 latency ms (copy / shm) |
|---|---|---|---|---|---|---|---|---|
| 1 MiB | 1 | 421.1 | 2422.9 | 5.8× | 0.41 | 2.37 | 2 / 0.01 | 23.1 / 6.8 |
| 1 MiB | 2 | 237.7 | 1285.8 | 5.4× | 0.46 | 2.51 | 4 / 0.01 | 144.0 / 10.5 |
| 1 MiB | 4 | 124.2 | 619.8 | 5.0× | 0.49 | 2.42 | 8 / 0.01 | 251.5 / 18.9 |
| 4 MiB | 1 | 129.9 | 604.8 | 4.7× | 0.51 | 2.36 | 2 / 0.01 | 100.7 / 23.1 |
| 4 MiB | 2 | 82.3 | 336.0 | 4.1× | 0.64 | 2.62 | 4 / 0.01 | 369.1 / 31.5 |
| 4 MiB | 4 | 45.5 | 152.8 | 3.4× | 0.71 | 2.39 | 8 / 0.01 | 604.0 / 92.3 |
| 16 MiB | 1 | 44.0 | 165.8 | 3.8× | 0.69 | 2.59 | 2 / 0.01 | 335.5 / 75.5 |
| 16 MiB | 2 | 21.7 | 83.4 | 3.8× | 0.68 | 2.61 | 4 / 0.01 | 1342.2 / 151.0 |
| 16 MiB | 4 | 8.1 | 30.1 | 3.7× | 0.51 | 1.88 | 8 / 0.01 | 4831.8 / 503.3 |

Reading: the copy baseline costs two copies per consumer per frame (to the host and back) and
tops out at about 0.4–0.7 GiB/s delivered, falling per consumer as consumers are added; with
shared memory no payload byte is copied (the 0.01 is the first frame of each run, copied while
the host attaches the pool's segment) and the delivered rate stays about 2.4–2.6 GiB/s, which is
the consumers' own byte-by-byte checksum on 4 host workers, not the transfer. Latency drops by
roughly an order of magnitude. The 16 MiB × 4 shm figure is the noisiest of the set (the
machine was shared).

### Off switch, API and ABI

- **Build switch.** `FE_WITH_SHM_IPC` (default OFF, needs `FE_WITH_PROCESS_PLUGINS`). Off, none
  of the new code is compiled except two inert pieces of the protocol layer (the location table
  and message decoding, which refuse everything without a negotiated link), and the defines are
  private to the libraries, as for `FE_DEBUG_BUFFER_TRACKING`.
- **Run-time switch.** `FLOWENGINE_SHM_IPC=0` (or `off`, `false`) in the environment of the
  engine or the host stops it from offering the capability: everything is copied.
- **Public API and ABI.** No public type, function or field was added; two public headers
  (`flowengine/buffer.h`, `flowengine/process_plugin.h`) changed in comments only. With the
  option OFF the preprocessed public headers are identical to `main`, and so are the exported
  symbols of the public libraries (the commands and their output are in the PR). The plugin C
  ABI (`flowengine/plugin/`) is untouched. With the option ON the API is still the same; what
  changes is behaviour: SharedMemory pools can be created, and `ProcessPluginInfo::capabilities`
  may list `"shared-memory"`.

### Semantics

- Execution domains, scheduling and cancellation are untouched: the extension only changes how
  payload bytes cross the channel. A cancelled or failed activation releases its inputs as
  before; the host's references go back with them, or with the connection.
- Backpressure: the credit window and the message limits count logical payload bytes on both
  sides whichever way a payload travels (a shared payload costs what a copied one does), so a
  slow host blocks the engine exactly as before. A shared payload additionally keeps its pool
  block in use while the host holds it, as an in-process consumer would.
- State, checkpoints and recordings never see the extension: buffers keep their bytes and
  `memory_domain()` reports `SharedMemory`, which the public enum already had.
- The graph model, documents, validation and Web Studio are unchanged; a SharedMemory pool is a
  node implementation's choice, invisible to the graph.

### Upgrade and rollback

- Upgrade: the protocol version stays 3; the extension is negotiated by a capability bit that
  peers of versions 2 and 3 already exchange and ignore, so engines and hosts of any mix of
  builds keep working (copy fallback).
- Rollback, from least to most invasive: set `FLOWENGINE_SHM_IPC=0`; rebuild with
  `FE_WITH_SHM_IPC=OFF` (the default); revert the C13 merge commit. A SharedMemory pool in
  application code then fails to be created (`Unimplemented`), exactly as before C13, so such
  code must keep a HostHeap fallback.

## Known limits

- Only the engine's SharedMemory pools travel without a copy. Buffers a plugin allocates in the
  host (its own pools are HostHeap) are copied back; a plugin that forwards its input returns it
  without a copy.
- One host per plugin library: the "one to many" consumers of the benchmark are node instances
  in one host process. Several hosts sharing one segment work the same way (each attaches it),
  but a benchmark with several host processes needs several plugin libraries.
- A SharedMemory pool reserves `block_size × max_blocks` bytes per size class when it is
  created. macOS and Linux give POSIX shared memory physical pages only when they are touched;
  Windows charges a pagefile-backed mapping's full size against the commit limit at once.
- A host keeps a segment mapped until its pool ends (the engine withdraws it with its next frame
  on the connection, a heartbeat at the latest) or the connection ends; at most 4096 at once.
- Segment names carry the owner's process ID (POSIX name length limit); the random part keeps
  them unpredictable to other users, who cannot open them anyway (mode 0600, private directory).
