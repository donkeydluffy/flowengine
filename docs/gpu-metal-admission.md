# Metal device backend: PRD §24.3 admission report

Slice D15 (`docs/plan-milestone-d.md`), FR-DATA-010 and FR-DEP-002 on top of D6's
`DeviceBackend`. Build option `FE_WITH_GPU_METAL`, **OFF by default on every platform**. This
report records what was checked for each admission item of PRD §24.3 and what is still open.
The extension stays off by default until the open items below are closed.

## Verdict

| | |
|---|---|
| Recommendation | Keep `FE_WITH_GPU_METAL=OFF` by default. Functionally complete on one Apple silicon Mac (M1, macOS 26.3): the DeviceBackend contract, device pools and a Source → GPU node → Sink graph pass on the real GPU, under AddressSanitizer, ThreadSanitizer and Metal API validation, with no leaks. iOS, Intel Macs and discrete GPUs have not been built or run. |
| Measured benefit | None for transfers: an upload or download through the backend reaches 3–6 GiB/s, about a fifth of a host memcpy (25–57 GiB/s): see [Benchmark](#benchmark). What the extension adds is device memory a GPU node's own Metal code can use, on its own command queue, ordered with the transfers. The backend has no compute kernels, so no compute benefit was measured. |
| Open before a default change | iOS build and run; an Intel Mac with a discrete GPU (Private storage, blit alignment); a measured benefit from a real GPU node (a kernel), which needs either a node SDK for Metal kernels or a benchmark node with its own Metal code; the `gpu-metal (macos-latest)` CI job (whether hosted runners expose a Metal device); a transfer path without the staging copy on unified memory; a packaging review sign-off. |

## What the extension does

- **Library.** `fe_gpu_metal` (`flowengine::gpu_metal`), one source file,
  `src/gpu/metal/metal_backend.cpp`, and one public header,
  `include/flowengine/gpu/metal_backend.h`, which declares only
  `fe::metal_device_backend()` → `Result<std::shared_ptr<DeviceBackend>>`. The caller
  registers it with `register_device_backend()`; nothing registers it automatically.
- **No Objective-C.** Every Metal call goes through the Objective-C runtime from C++:
  `objc_msgSend` cast to each method's exact C signature in one helper, `objc_getClass`,
  `sel_registerName`, and `MTLCreateSystemDefaultDevice()` declared by hand (Metal's headers
  are Objective-C). No `.m`, `.mm` or Swift file, no metal-cpp, no third-party header. No
  method used returns a struct, so `objc_msgSend_stret` is never needed. Constants copied
  from the SDK headers (storage mode shift and values, command buffer status) name their
  header next to them.
- **Memory management** is manual (no ARC in C++): owned (+1) objects from
  `MTLCreateSystemDefaultDevice()` and `new...` methods are released; every entry point that
  calls a method returning an autoreleased object (`commandBuffer`, `blitCommandEncoder`,
  `name`, `error`) runs inside an `NSAutoreleasePool` and retains what it keeps.
- **Device.** The system default device only (`device_count` 1; iOS has no device list).
  `DeviceInfo`: `"Metal (<device name>)"`, `hasUnifiedMemory`, `maxBufferLength`.
- **Memory.** `DeviceMemory::handle` is an `id<MTLBuffer>`: storage mode Shared when the
  device has unified memory, Private otherwise. Allocations beyond `maxBufferLength` or that
  Metal refuses fail with `ResourceExhausted`.
- **Queues.** `DeviceQueue::handle` is an `id<MTLCommandQueue>`; the empty queue is the
  backend's own (used by the upload and download transfers).
- **Copies and fences.** Every copy is a blit between the device buffer and a Shared staging
  buffer (`newBufferWithBytes:` copies the host bytes for an upload), committed on the queue,
  so it runs after the queue's earlier work as the `DeviceBackend` contract requires; a
  download's bytes are copied from the staging buffer to host memory when its fence, or a
  later fence of the same queue (a `signal()` after it), is waited for. A fence is a
  heap record owning the committed command buffer; `wait()` waits for it
  (`waitUntilCompleted`), maps `MTLCommandBufferStatusError` to `Internal` with Metal's error
  text and frees the record. `signal()` commits an empty command buffer. A fence is accepted
  exactly once; an unknown or second wait is `InvalidArgument`.
- **Imports.** `ExternalDeviceMemory::handle` is an `id<MTLBuffer>` of the same device (any
  storage mode but Memoryless, at least `size` bytes, not already held by the backend:
  transfers deduplicate by handle). The backend retains it until the import is released; the
  pool calls the deleter after that. Host memory (`newBufferWithBytesNoCopy:`) is not
  imported: it needs page-aligned memory and lengths.
- **Validation** mirrors the emulated backend: unknown memory or queue and device ≠ 0 are
  `InvalidArgument`, ranges outside a buffer `OutOfRange`.
- **Thread safety.** The backend's tables (buffers, queues, fences) are under one mutex;
  Metal objects are used outside it (`MTLDevice` and `MTLCommandQueue` are thread-safe;
  command buffers and encoders are local to a call).
- **Without a device** (a virtual machine without GPU access), `metal_device_backend()`
  returns `Unavailable` with the reason; `metal_backend_test` prints it and its cases return.

## §24.3 items

| §24.3 item | Status | Evidence |
|---|---|---|
| Built, packaged and license-reviewed on the target platforms | macOS (Apple silicon): built, tested. iOS: not built. Intel Mac: not built | [Platforms](#platforms) |
| Process crash | Pass by construction; GPU faults not induced | [Crash, exit and errors](#crash-exit-and-errors) |
| Abnormal exit | Pass | same |
| Version coexistence | Pass (nothing persisted or exchanged) | [Version coexistence](#version-coexistence) |
| Resource cleanup | Pass: no leaks, device memory back to its baseline | [Resource cleanup](#resource-cleanup) |
| Measurable benefit over the baseline | Not for transfers (slower than a host copy); no kernel measured | [Benchmark](#benchmark) |
| Can be turned off completely; no effect on the Core public API and the plugin ABI | Pass | [Off switch, API and ABI](#off-switch-api-and-abi) |
| No change to Execution Domain, cancellation, backpressure and state semantics | Pass | [Semantics](#semantics) |
| No extension concept leaks into the public graph model | Pass | [Semantics](#semantics) |
| Upgrade regression and rollback plan | Defined | [Upgrade and rollback](#upgrade-and-rollback) |

### Platforms

- macOS 26.3 (Apple M1, unified memory; Apple clang 17, SDK 26.2): Debug build
  with the option ON passes the full suite (180 tests); with it OFF the suite is unchanged
  (179). `metal_backend_test` passes under AddressSanitizer and ThreadSanitizer (no reports,
  no suppressions) and with Metal API validation (`MTL_DEBUG_LAYER=1`). Counts and commits in
  the PR.
- Minimum OS: the backend calls `hasUnifiedMemory` and `maxBufferLength`, so macOS 10.15 and
  iOS 13; older systems have not been considered.
- iOS: not built or run. The code uses nothing macOS-only (no Managed storage, no device
  list), but the option has only been configured for macOS.
- Intel Macs and discrete GPUs: not built or run. They take the Private storage path, which
  was not exercised; blits there may need 4-byte aligned offsets and sizes (Apple silicon
  accepts unaligned ones under validation).
- CI: `gpu-metal (macos-latest)` builds with the option and runs the full suite; hosted
  runners may have no Metal device, in which case the Metal cases print the reason and pass.
  CI is still blocked by billing, so the job has never run. clang-tidy for the Metal file runs
  locally only (the lint job is on Linux, without the SDK).
- Packaging and license: system frameworks only (Metal, Foundation for `NSAutoreleasePool`,
  libobjc), linked into `fe_gpu_metal` and programs that link it; no third-party code, no new
  installed artefact. A packaging review sign-off is still to be done.

### Crash, exit and errors

- The backend runs in the engine's process; it adds no process or thread of its own (Metal's
  own threads excepted). A crash inside Metal is a crash of the process, as with any system
  framework; nothing on disk or in shared memory needs recovery afterwards.
- A command buffer that fails (GPU fault, timeout) makes `wait()` return `Internal` with
  Metal's error text; the transfer node or the GPU node fails the packet like any node error,
  and the run's failure policy applies. A GPU fault was not induced in tests.
- Exit with work in flight: buffers, queues and fences still held are released by the
  backend's destructor; command buffers still executing keep what they use alive until they
  complete. The cycle test leaves a fence, a buffer and a queue to the destructor in every
  cycle.

### Version coexistence

- Nothing is persisted or exchanged: device handles are process-local and never cross a
  process, remote or recording boundary (D6 materializes device payloads there: transfers are
  inserted before process and remote ports, recordings degrade device payloads).
- One backend per process (D6): another `DeviceBackend` (the emulated one, a future CUDA one)
  cannot be registered at the same time; `register_device_backend()` refuses a second one.

### Resource cleanup

- `leaks --atExit -- metal_backend_test` (all cases, including 200 create/destroy cycles):
  "0 leaks for 0 total leaked bytes".
- Device memory (`MTLDevice.currentAllocatedSize`, read by a scratch program linking
  `fe_gpu_metal`) over 500 cycles of: create a backend, a queue, a 1 MiB and a 4 MiB buffer,
  upload and download 4 MiB, release the 4 MiB buffer, leave an upload in flight and the
  1 MiB buffer and the queue to the destructor: 393 216 bytes before, 393 216 after (2.4 MiB
  during a cycle).
- Autorelease pools: with `OBJC_DEBUG_MISSING_POOLS=YES` the runtime reports no object
  autoreleased without a pool on any thread that calls the backend (the tests' main, node and
  worker threads). It still reports the device object autoreleased on Metal's own completion
  threads when a command buffer completes after its queue was released; a program of plain
  Metal calls without FlowEngine shows the same (commit, release the queue without waiting),
  and memory does not grow (above).
- AddressSanitizer: no errors. LeakSanitizer is not supported on Apple silicon, so the leak
  evidence is the `leaks` run above.

### Benchmark

`metal_backend_test --no-skip -tc='Benchmark*'`: upload then download of one buffer through
the `DeviceBackend` API, each waited for, on the backend's own queue; the emulated backend
(a memcpy into host memory) is the host copy baseline. Median of 21 rounds, GiB/s. Apple M1,
macOS 26.3, Debug build (the copies are memcpy and Metal work, not compiled code).

| Size | Emulated upload | Metal upload | Emulated download | Metal download |
|---|---|---|---|---|
| 1 MiB | 44.8 | 3.0 | 57.4 | 3.0 |
| 16 MiB | 28.0 | 5.9 | 33.6 | 5.4 |
| 64 MiB | 26.7 | 6.4 | 26.7 | 5.4 |
| 256 MiB | 25.5 | 5.6 | 25.0 | 4.7 |

A Metal transfer allocates a staging buffer, copies the bytes twice (host ↔ staging on the
CPU, staging ↔ buffer on the GPU) and waits for a command buffer; on unified memory a host
copy does one memcpy. That is the cost of the conservative design (one path for Shared and
Private storage, every copy ordered on its queue). A faster path for Shared buffers (copying
into `contents` after the queue's earlier work completed) is an open item. A benefit can only
come from GPU work in nodes, which this slice does not provide (open item).

### Off switch, API and ABI

- **Build switch.** `FE_WITH_GPU_METAL` (default OFF). On a non-Apple platform, ON is a
  configuration error rather than silently ignored. Off, `fe_gpu_metal` is not built and the
  tree is that of `main`: no core source, core header or test changed; the full suite passes
  unchanged.
- **Core does not link Metal.** Metal, Foundation and libobjc are private link dependencies of
  `fe_gpu_metal`; in the Metal build, test programs that do not link `fe_gpu_metal`
  (e.g. `device_backend_test`) link none of them (`otool -L`).
- **Public API.** One new header in a module directory, `flowengine/gpu/metal_backend.h`,
  with one function and no Metal or Objective-C type; core headers do not include it (public
  header check). `DeviceBackend` is unchanged.
- **ABI.** The plugin C ABI is unchanged; plugin and process ports still stop at RemoteBlob.

### Semantics

- Execution domains, scheduling, cancellation, backpressure, checkpoints and state are
  untouched: the backend implements D6's interface and nothing else. Transfers wait for their
  copies as with the emulated backend; a GPU node blocks in `wait()` on its own queue's
  fences.
- The graph model has no Metal concept: graphs name `MemoryDomain::GpuDevice` and the
  `GpuQueueBound` concurrency model (both D6); which backend is registered is a process
  choice made in code.

### Upgrade and rollback

- Rollback: build without the option, or do not register the backend (graphs with GpuDevice
  ports then fail to build, as before D15, unless another backend is registered). Reverting
  the slice removes one library, one header, one test, its CMake lines and a CI job.
- Upgrade: nothing is persisted. A future change of handle meaning (e.g. Private storage on
  unified memory) affects only GPU nodes that use the handles with their own Metal code; the
  header documents what the handles are.
