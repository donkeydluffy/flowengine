# CUDA device backend: PRD §24.3 admission report

Slice D16 (`docs/plan-milestone-d.md`), FR-DATA-010 and FR-DEP-002 on top of D6's
`DeviceBackend`. Build option `FE_WITH_GPU_CUDA`, **OFF by default on every platform**. This
report records what was checked for each admission item of PRD §24.3 and what is still open.

**The backend has never run on an NVIDIA GPU.** No machine available to this slice has one (the
plan's weakest assumption #1), so the slice lands as "code merged, option off, admission
pending", not as done. Everything below marked "not run" needs an NVIDIA machine.

## Verdict

| | |
|---|---|
| Recommendation | Keep `FE_WITH_GPU_CUDA=OFF` by default. The code builds on Linux (arm64 and x86-64, GCC 13) and passes a syntax check for Windows (MinGW-w64); without a CUDA driver it reports `Unavailable` with the reason, as intended. Its logic was exercised against a host-memory stand-in for the driver library (not committed, see [Platforms](#platforms)), which says nothing about CUDA's own behaviour. |
| Measured benefit | None measured: there is no GPU to measure on. The benchmark case is ready ([Benchmark](#benchmark)). |
| Open before a default change | A run of the full suite on a Linux machine and on a Windows machine with an NVIDIA GPU (and an MSVC build); the benchmark against the host copy; leak and error checks with `compute-sanitizer`; a driver version matrix (11.x and 12.x drivers, at least one integrated device); a measured benefit from a real GPU node (a kernel); a page-locked staging path for asynchronous downloads; confirming the test's assumption that `cuMemGetAddressRange` reports a 2 MiB allocation's requested size (the import range checks rely on it); a packaging and license review sign-off. |

## What the extension does

- **Library.** `fe_gpu_cuda` (`flowengine::gpu_cuda`), one source file,
  `src/gpu/cuda/cuda_backend.cpp`, and one public header,
  `include/flowengine/gpu/cuda_backend.h`, which declares only
  `fe::cuda_device_backend(int device = 0)` → `Result<std::shared_ptr<DeviceBackend>>`. The
  caller registers it with `register_device_backend()`; nothing registers it automatically.
- **No CUDA toolkit.** The driver API is loaded at run time through
  `src/platform/dynamic_library.h`: `libcuda.so.1` on Linux (the dynamic linker's search path),
  `nvcuda.dll` on Windows (System32 only, so no DLL from the current directory or `PATH` is
  picked up). The few types, constants and function signatures used are declared in the source
  file, copied from the toolkit's `cuda.h` (12.9) and named there. Entry points are resolved by
  their exported names, the `_v2` ones where `cuda.h` maps the API name to them
  (`cuMemAlloc_v2`, `cuMemcpyHtoDAsync_v2`, `cuCtxPushCurrent_v2`,
  `cuDevicePrimaryCtxRelease_v2`, ...); `cuGetProcAddress` (CUDA 11.3) is not used. A library
  missing any of them is refused, naming the symbol.
- **Driver floor: CUDA 11.0** (`cuDriverGetVersion` ≥ 11000), the first driver exporting
  `cuDevicePrimaryCtxRelease_v2`. Older drivers are `Unavailable` with their version. 64-bit
  targets only (on 32-bit Windows the driver API is `__stdcall`).
- **The driver stays loaded** for the rest of the process once `cuInit` was called (unloading
  it is not supported). A library that turns out not to be a usable driver is closed again
  before anything in it was called.
- **Device and context.** The backend drives one CUDA device (the ordinal given), as its
  device 0, in that device's **primary context** (`cuDevicePrimaryCtxRetain` / `Release`), the
  context the CUDA runtime uses, so a GPU node's runtime or driver API code shares memory and
  streams with it. Every entry point makes the context current for its duration
  (`cuCtxPushCurrent` / `cuCtxPopCurrent`), since calls come from any thread.
  `DeviceInfo`: `"CUDA (<device name>, driver <major.minor>)"`, `device_count` 1,
  `unified_memory` = `CU_DEVICE_ATTRIBUTE_INTEGRATED` (integrated GPUs such as Jetson; managed
  memory is not used), `max_allocation` = `cuDeviceTotalMem` (CUDA has no smaller
  per-allocation limit).
- **Memory.** `DeviceMemory::handle` is a `CUdeviceptr` from `cuMemAlloc` (one byte for an
  empty allocation). Allocations beyond the device's memory, or that fail with
  `CUDA_ERROR_OUT_OF_MEMORY`, are `ResourceExhausted`.
- **Queues.** `DeviceQueue::handle` is a `CUstream` created with `CU_STREAM_NON_BLOCKING`; the
  empty queue is a stream of the backend's own (not the legacy default stream, which
  synchronizes with other streams).
- **Copies and fences.** `cuMemcpyHtoDAsync` / `cuMemcpyDtoHAsync` on the queue's stream,
  directly between the caller's host memory and device memory (no staging buffer), then an
  event recorded on the stream: the fence. Stream order gives the `DeviceBackend` contract's
  ordering. A download into pageable memory returns only once its bytes are in host memory; into
  page-locked memory (registered by the application) its bytes are complete before any later
  event of the stream, so a later fence of the same queue covers them (the ordering D15's review
  found missing in the Metal backend; tested here too). Events are created with
  `CU_EVENT_BLOCKING_SYNC | CU_EVENT_DISABLE_TIMING`, so `wait()` sleeps rather than spins;
  `wait()` is `cuEventSynchronize`, then the event is destroyed. A fence is accepted exactly
  once; an unknown or second wait is `InvalidArgument`. Zero-byte copies record an event without
  a copy.
- **Imports.** `ExternalDeviceMemory::handle` is a `CUdeviceptr` of the same primary context
  (`cuPointerGetAttribute`: memory type device, context = the backend's), with at least `size`
  bytes from that address to the end of its allocation (`cuMemGetAddressRange`), not
  overlapping memory the backend holds. The backend never frees it; the pool calls the deleter
  after the import is released.
- **Errors.** Every failing driver call becomes a `Status` naming the call and the driver's
  `cuGetErrorName` / `cuGetErrorString` text: `ResourceExhausted` for out of memory, `Internal`
  otherwise (including a fault of earlier work reported by `cuEventSynchronize`). Validation
  mirrors the emulated backend: unknown memory or queue and device ≠ 0 are `InvalidArgument`,
  ranges outside the memory `OutOfRange`.
- **Thread safety.** The backend's tables (allocations, streams, events) are under one mutex;
  driver calls are made outside it (the driver API is thread-safe).
- **Without CUDA** `cuda_device_backend()` returns `Unavailable` with the reason (no driver
  library, a driver older than 11.0, `cuInit` failing, no device); `cuda_backend_test` prints it
  and its device cases return. A negative ordinal, or one beyond the devices present, is
  `InvalidArgument`.

## §24.3 items

| §24.3 item | Status | Evidence |
|---|---|---|
| Built, packaged and license-reviewed on the target platforms | Linux arm64 and x86-64: built. Windows: syntax check only. Never run on a GPU | [Platforms](#platforms) |
| Process crash | Not run (by construction as for Metal; no GPU fault induced) | [Crash, exit and errors](#crash-exit-and-errors) |
| Abnormal exit | Not run on a GPU | same |
| Version coexistence | Pass by construction (nothing persisted or exchanged); driver matrix open | [Version coexistence](#version-coexistence) |
| Resource cleanup | Not run on a GPU (`compute-sanitizer` open) | [Resource cleanup](#resource-cleanup) |
| Measurable benefit over the baseline | Not measured | [Benchmark](#benchmark) |
| Can be turned off completely; no effect on the Core public API and the plugin ABI | Pass | [Off switch, API and ABI](#off-switch-api-and-abi) |
| No change to Execution Domain, cancellation, backpressure and state semantics | Pass | [Semantics](#semantics) |
| No extension concept leaks into the public graph model | Pass | [Semantics](#semantics) |
| Upgrade regression and rollback plan | Defined | [Upgrade and rollback](#upgrade-and-rollback) |

### Platforms

- Linux arm64 (Ubuntu 24.04, GCC 13, Docker, no CUDA driver): with the option ON the full suite
  passes; `cuda_backend_test` runs its loader cases and reports
  `Unavailable: CUDA device backend: the CUDA driver is not installed: cannot load
  'libcuda.so.1': ...` for the device cases. With the option OFF the suite is unchanged.
- Linux x86-64 (same distribution and compiler, emulated under Docker): builds with the option
  ON (library and tools; tests not run under emulation).
- Windows: `src/gpu/cuda/cuda_backend.cpp` and the changed
  `src/platform/dynamic_library_windows.cpp` pass `x86_64-w64-mingw32-g++ -fsyntax-only -Wall
  -Wextra`. **No MSVC build and no Windows run.**
- macOS, iOS, Android: the option is a configuration error there (no CUDA driver).
- Logic check without a GPU: a host-memory stand-in for `libcuda.so.1` (a scratch library
  exporting the 26 entry points, not part of the repository) let every device case of
  `cuda_backend_test` run through the backend's code on Linux, also under AddressSanitizer and
  ThreadSanitizer, with no reports and every stream, event, allocation and context reference
  released at exit. It checks the backend's own bookkeeping, validation, context handling and
  error paths; it cannot check what the real driver does (asynchrony, page-locked memory,
  context rules, allocation granularity).
- CI: `gpu-cuda (ubuntu-latest)` builds with the option and runs the full suite (the device
  cases skip: hosted runners have no GPU); the lint job runs clang-tidy on `src/gpu/cuda/` in a
  build with the option. CI is blocked by billing, so neither has run yet. No self-hosted
  GPU runner is configured.
- Packaging and license: nothing from NVIDIA is linked or redistributed. `fe_gpu_cuda` links no
  CUDA library; it loads the driver library the NVIDIA driver installed on the user's system.
  The only CUDA-derived text in the repository is the handful of constants, type shapes and
  entry point names copied from `cuda.h` into the source file. A packaging and license review
  sign-off is still to be done.

### Crash, exit and errors

- The backend runs in the engine's process and adds no process or thread of its own (the
  driver's own threads excepted). A crash inside the driver is a crash of the process; nothing
  on disk or in shared memory needs recovery afterwards.
- A failed copy, or a fault of earlier work on the stream (a kernel of a GPU node), makes
  `wait()` return `Internal` with the driver's error text; the transfer node or GPU node fails
  the packet like any node error and the run's failure policy applies. CUDA errors of this kind
  are sticky for the context: every later call fails until the process restarts, which a real
  run must confirm and which the report should then describe. Not induced (no GPU).
- Exit with work in flight: the backend's destructor synchronizes the context, then destroys
  the events, allocations and streams callers did not give back, and releases its primary
  context reference. The cycle test leaves a fence, an allocation and a stream to the
  destructor in every cycle. Not run on a GPU.

### Version coexistence

- Nothing is persisted or exchanged: device handles are process-local and never cross a
  process, remote or recording boundary (D6 materializes device payloads there).
- One backend per process (D6): the Metal or emulated backend cannot be registered at the same
  time. Several CUDA backends may exist (the tests create two to test imports); they share the
  device's primary context.
- Driver versions: the floor is CUDA 11.0; the code calls no entry point newer than that.
  Which drivers it was run with: none (open item: a matrix of 11.x and 12.x drivers).

### Resource cleanup

- Not run on a GPU. Open: `compute-sanitizer --tool memcheck --leak-check full
  cuda_backend_test` (device memory leaks and invalid accesses), plus a device memory baseline
  (`cuMemGetInfo`) around repeated create/destroy cycles, as the Metal report did with
  `currentAllocatedSize`.
- Host side, with the stand-in driver: AddressSanitizer (with LeakSanitizer) reports nothing
  and the stand-in counts zero live streams, events, allocations and context references at exit.

### Benchmark

Not measured. On an NVIDIA machine:

```
cuda_backend_test --no-skip -tc='Benchmark*'
```

uploads and downloads 1–256 MiB through the `DeviceBackend` API, each waited for, on the
backend's stream and on the emulated backend (a memcpy into host memory: the host copy
baseline), and prints the median GiB/s of 21 rounds. With pageable host memory the driver
copies through its own staging buffers, so transfers are expected to be slower than a host copy,
as on Metal; page-locked staging (an open item) is what makes downloads asynchronous and faster.
A benefit can only come from GPU work in nodes, which this slice does not provide.

### Off switch, API and ABI

- **Build switch.** `FE_WITH_GPU_CUDA` (default OFF). On a platform other than Linux or
  Windows, ON is a configuration error rather than silently ignored. Off, `fe_gpu_cuda` is not
  built and no core source, core header or core test changed; the full suite passes unchanged.
  The minimal CI job passes `-DFE_WITH_GPU_CUDA=OFF` and checks that the library is not built.
- **Shared loader.** The platform loader (`src/platform/dynamic_library_*.cpp`) moved from
  `fe_plugins` into an internal static library, `fe_dynamic_library`, which `fe_plugins` and
  `fe_gpu_cuda` both link, so a program can link both. It gained
  `DynamicLibrary::open_system()`; `open()` is unchanged.
- **Core does not link CUDA**, in any configuration: `fe_gpu_cuda` links only `fe_core`, the
  loader and `libdl`.
- **Public API.** One new header in a module directory, `flowengine/gpu/cuda_backend.h`, with
  one function and no CUDA type; core headers do not include it (public header check).
  `DeviceBackend` is unchanged.
- **ABI.** The plugin C ABI is unchanged; plugin and process ports still stop at RemoteBlob.

### Semantics

- Execution domains, scheduling, cancellation, backpressure, checkpoints and state are
  untouched: the backend implements D6's interface and nothing else. Transfers wait for their
  copies as with the emulated backend; a GPU node blocks in `wait()` on its own stream's events.
- The graph model has no CUDA concept: graphs name `MemoryDomain::GpuDevice` and the
  `GpuQueueBound` concurrency model (both D6); which backend is registered is a process
  choice made in code.

### Upgrade and rollback

- Rollback: build without the option, or do not register the backend (graphs with GpuDevice
  ports then fail to build, as before D16, unless another backend is registered). Reverting the
  slice removes one library, one header, one test, its CMake lines, a CI job and a lint step,
  and moves the loader back into `fe_plugins`.
- Upgrade: nothing is persisted. A newer driver keeps exporting the entry points used (CUDA
  keeps old entry points for compatibility); moving to `cuGetProcAddress` or to newer `_v3`
  entry points would be a code change, tested against the driver matrix. A future change of
  handle meaning affects only GPU nodes that use the handles with their own CUDA code; the
  header documents what the handles are.
