// CUDA device backend (D16, FE_WITH_GPU_CUDA; docs/gpu-cuda-admission.md): a DeviceBackend on
// one NVIDIA GPU, Linux and Windows, for register_device_backend(). An optional extension
// (library fe_gpu_cuda), off by default; no CUDA type appears here (FR-DEP-002).
//
// The CUDA driver API is loaded when a backend is first created (libcuda.so.1 on Linux,
// nvcuda.dll from System32 on Windows), so building needs no CUDA toolkit and programs run on
// machines without one; the library stays loaded for the rest of the process. The driver must
// be CUDA 11.0 or newer.
//
// The backend drives one CUDA device, as its device 0, in that device's primary context (the
// one the CUDA runtime uses, so runtime and driver API code in GPU nodes shares its memory and
// streams). Its opaque handles are CUDA objects the backend owns, which a GPU node's own CUDA
// code can use (in the primary context, without destroying them):
//   - DeviceMemory::handle is a CUdeviceptr from cuMemAlloc. Offsets are from that address.
//   - DeviceQueue::handle is a CUstream created with CU_STREAM_NON_BLOCKING. Work a node
//     submits to it runs in order with the backend's copies on it; signal() returns a fence
//     after it.
//   - import_external() takes ExternalDeviceMemory::handle as a CUdeviceptr allocated in the
//     same device's primary context, with at least `size` bytes from that address to the end
//     of its allocation, not overlapping memory the backend holds. The backend never frees it.
// Copies are cuMemcpyHtoDAsync / cuMemcpyDtoHAsync on the queue, ordered after its earlier
// work. Fences are CUevents recorded on the queue. With pageable host memory a download
// returns only once its bytes are in host memory; with page-locked memory they are when its
// fence, or a later fence of the same queue, has been waited for.
#pragma once

#include <memory>

#include "flowengine/device_backend.h"
#include "flowengine/status.h"

namespace fe {

// A backend on CUDA device `device` (an ordinal of the CUDA driver). Unavailable, with the
// reason, when the CUDA driver cannot be loaded, is older than 11.0, fails to initialize or
// reports no device; InvalidArgument for a negative ordinal or one beyond the devices present.
Result<std::shared_ptr<DeviceBackend>> cuda_device_backend(int device = 0);

}  // namespace fe
