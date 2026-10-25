// Metal device backend (D15, FE_WITH_GPU_METAL; docs/gpu-metal-admission.md): a DeviceBackend
// on the system's default Metal device, macOS and iOS, for register_device_backend(). An
// optional extension (library fe_gpu_metal), off by default; no Metal or Objective-C type
// appears here (FR-DEP-002).
//
// The backend drives one device (index 0). Its opaque handles are Metal objects the backend
// owns, so a GPU node's own Metal code can use them (bridged, without taking ownership):
//   - DeviceMemory::handle is an id<MTLBuffer>: storage mode Shared when the device has unified
//     memory (Apple silicon), Private otherwise. Offsets are from the start of the buffer.
//   - DeviceQueue::handle is an id<MTLCommandQueue>. Command buffers committed to it run in
//     order with the backend's copies on it; signal() returns a fence after them.
//   - import_external() takes ExternalDeviceMemory::handle as an id<MTLBuffer> of the same
//     device (any storage mode but Memoryless, at least `size` bytes long, not already held by
//     the backend). The backend retains it until the import is released.
// Copies are blits between the device buffer and a Shared staging buffer, committed on the
// queue: they run after the queue's earlier work. copy_to_host() writes the host bytes when
// its fence, or a later fence of the same queue (e.g. from signal()), is waited for. Fences are
// command buffers.
#pragma once

#include <memory>

#include "flowengine/device_backend.h"
#include "flowengine/status.h"

namespace fe {

// A backend on the system's default Metal device. Unavailable when the system has none (e.g.
// a virtual machine without GPU access); the message says so.
Result<std::shared_ptr<DeviceBackend>> metal_device_backend();

}  // namespace fe
