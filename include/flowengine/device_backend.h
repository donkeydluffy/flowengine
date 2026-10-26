// GPU device memory (MemoryDomain::GpuDevice) behind an opaque backend (FR-DATA-010, FR-DEP-002).
//
// A DeviceBackend allocates device memory, copies between host and device memory, gives
// GpuQueueBound nodes a queue and imports memory other runtimes own. Every device object is an
// opaque handle (a CUDA device pointer or stream, a Metal buffer or command queue, ...): no
// vendor type appears in this header. Vendor backends are optional extensions; this core ships
// only EmulatedDeviceBackend, which keeps "device" memory in host memory so GPU graphs can be
// tested on every platform.
//
// One backend is registered per process (register_device_backend()). While it is
// registered:
//   - BufferPool::create() accepts MemoryDomain::GpuDevice (BufferPoolOptions::device). A
//     device buffer keeps BufferHandle's semantics (refcounted, immutable once published,
//     fan-out shares it) but its bytes are not host memory: BufferHandle::data() is nullptr and
//     the memory is reached through BufferHandle::device_memory() and device_backend().
//   - HostHeap -> GpuDevice (upload) and GpuDevice -> HostHeap (download) converters are in
//     MemoryDomainConverterRegistry::global(), so GraphBuilder inserts fe.transfer nodes on
//     edges between host and device ports (flowengine/memory_transfer.h).
//   - Each GpuQueueBound node instance gets a queue of its own, created on device 0 before the
//     node is created and destroyed after it (LifecycleContext / ProcessContext::device_queue()).
// Without a backend, graphs whose nodes declare GpuDevice ports fail to build. Graph inputs and
// outputs never bind a GpuDevice port (their packets are host packets that callers, replay
// digests and comparisons read).
//
// Device payloads never reach code that reads payload bytes on the host: process plugin and
// remote ports cannot declare GpuDevice (the plugin ABI and the process protocol stop at
// RemoteBlob), so a transfer is inserted before them; SpillToDisk requires HostHeap edges; a
// recording keeps a packet with a device payload at RecordLevel::HeaderMetadata (degraded);
// payload previews show device payloads as unreadable; checkpointing queued device packets,
// sending one over a process connection and copy_payload() fail with FailedPrecondition.
//
// Limitations: emit() does not check that a payload's memory domain matches its output
// port's (a node that emits a host buffer on a GpuDevice port, or the reverse, is not caught
// there; DebugSession::inject() and replace() do check). packet_hash() covers a device
// payload's length but not its bytes, which stay on the device, so two device payloads of
// the same length hash the same (node test comparisons and replay digests included).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "flowengine/status.h"

namespace fe {

// Device memory: what DeviceBackend::allocate() or import_external() returned. `handle` is the
// backend's own (0 = none).
struct DeviceMemory {
  std::uint64_t handle = 0;
  std::size_t size = 0;
  std::uint32_t device = 0;

  bool valid() const noexcept { return handle != 0; }
};

// A queue of device work (a CUDA stream, a Metal command queue). Work on one queue runs in
// submission order. An empty queue (handle 0) selects the backend's own queue.
struct DeviceQueue {
  std::uint64_t handle = 0;
  std::uint32_t device = 0;

  bool valid() const noexcept { return handle != 0; }
};

// A point in a queue's work (a CUDA event, a Metal command buffer or shared event value). Each
// fence a backend returns must be passed to DeviceBackend::wait() exactly once.
struct DeviceFence {
  std::uint64_t handle = 0;
};

// Memory another runtime owns, to be wrapped in a GpuDevice buffer
// (BufferPool::import_device_memory()). `handle` is backend-specific (e.g. an exported memory
// handle). `deleter` (optional) is called once, after the buffer's last reference is gone and
// the backend released its import, from the thread that dropped that reference.
struct ExternalDeviceMemory {
  std::uint64_t handle = 0;
  std::size_t size = 0;
  std::uint32_t device = 0;
  std::function<void()> deleter;
};

struct DeviceInfo {
  // Backend and device name, for reports ("emulated (host memory, not a GPU)").
  std::string name;
  // Devices this backend drives (indices 0 .. device_count - 1); at least 1.
  std::uint32_t device_count = 1;
  // Device memory is also host memory (Apple silicon, integrated GPUs). Buffers are still
  // reached only through the backend: BufferHandle::data() stays nullptr.
  bool unified_memory = false;
  // Largest single allocation, in bytes (0 = unknown).
  std::size_t max_allocation = 0;
};

// A GPU runtime. Implementations must be thread-safe: pools, transfer nodes and GPU nodes call
// it concurrently. Statuses, not exceptions, report failure.
//
// Copies are asynchronous on a queue: the call enqueues the copy and returns a fence that
// completes when it (and the queue's earlier work) is done. Host memory passed to a copy must
// stay valid, and unchanged for copy_to_device() / unread for copy_to_host(), until that fence
// completed. Offsets and sizes must lie within the device memory.
class DeviceBackend {
 public:
  DeviceBackend() = default;
  DeviceBackend(const DeviceBackend&) = delete;
  DeviceBackend& operator=(const DeviceBackend&) = delete;
  DeviceBackend(DeviceBackend&&) = delete;
  DeviceBackend& operator=(DeviceBackend&&) = delete;
  virtual ~DeviceBackend() = default;

  virtual DeviceInfo info() const = 0;

  // `size` bytes of device memory on `device`; ResourceExhausted when there is none left.
  virtual Result<DeviceMemory> allocate(std::uint32_t device, std::size_t size) = 0;
  // Makes memory another runtime owns usable as device memory (size and device as given).
  virtual Result<DeviceMemory> import_external(const ExternalDeviceMemory& external) = 0;
  // Releases memory from allocate() or import_external() (an import is released, not freed).
  virtual void deallocate(const DeviceMemory& memory) noexcept = 0;

  virtual Result<DeviceQueue> create_queue(std::uint32_t device) = 0;
  // After its work completed.
  virtual void destroy_queue(const DeviceQueue& queue) noexcept = 0;

  // NOLINTBEGIN(bugprone-easily-swappable-parameters): offset, then size, as memcpy.
  virtual Result<DeviceFence> copy_to_device(const DeviceQueue& queue, const void* source,
                                             const DeviceMemory& target, std::size_t offset,
                                             std::size_t size) = 0;
  virtual Result<DeviceFence> copy_to_host(const DeviceQueue& queue, const DeviceMemory& source,
                                           std::size_t offset, void* target, std::size_t size) = 0;
  // NOLINTEND(bugprone-easily-swappable-parameters)
  // A fence after the work submitted to `queue` so far (e.g. a GPU node's kernels).
  virtual Result<DeviceFence> signal(const DeviceQueue& queue) = 0;
  // Blocks until `fence` completed, then releases it; the status of the work it covers.
  virtual Status wait(const DeviceFence& fence) = 0;
};

// The process's device backend (none at start). Thread-safe. Pools and transfer nodes keep the
// backend they were created with alive, so unregistering affects only pools created and graphs
// built later.
//
// Registers `backend` and, in MemoryDomainConverterRegistry::global(), its HostHeap <->
// GpuDevice converters. InvalidArgument for a null backend or one reporting no device;
// AlreadyExists when a backend, or a converter for either pair, is registered (nothing is then
// registered).
Status register_device_backend(std::shared_ptr<DeviceBackend> backend);
// Removes the backend and its converters. NotFound when none is registered.
Status unregister_device_backend();
// nullptr when none is registered.
std::shared_ptr<DeviceBackend> registered_device_backend();

// Counters of an EmulatedDeviceBackend.
struct EmulatedDeviceStats {
  std::uint64_t allocations = 0;
  std::uint64_t deallocations = 0;
  // Device memory currently allocated (imports excluded), in bytes.
  std::uint64_t allocated_bytes = 0;
  std::uint64_t imports = 0;
  std::uint64_t uploads = 0;  // copy_to_device()
  std::uint64_t upload_bytes = 0;
  std::uint64_t downloads = 0;  // copy_to_host()
  std::uint64_t download_bytes = 0;
  std::uint64_t queues_created = 0;
  std::uint64_t queues_destroyed = 0;
  std::uint64_t fences = 0;
  std::uint64_t waits = 0;
};

// A DeviceBackend that is not a GPU: "device" memory is host memory behind the opaque handle,
// copies are memcpy and complete before they return, fences are complete when issued. For
// tests and for running GPU graphs where no GPU backend is built; it counts what it is asked
// to do. One device. import_external() takes `handle` as the address of `size` host bytes that
// stay valid until the import is released (InvalidArgument when they overlap memory the backend
// already holds).
class EmulatedDeviceBackend final : public DeviceBackend {
 public:
  struct Options {
    // Device memory available, in bytes; allocations beyond it fail (0 = unlimited).
    std::size_t capacity = 0;
  };

  EmulatedDeviceBackend() noexcept : EmulatedDeviceBackend(Options{}) {}
  explicit EmulatedDeviceBackend(Options options) noexcept : options_(options) {}
  ~EmulatedDeviceBackend() override;
  EmulatedDeviceBackend(const EmulatedDeviceBackend&) = delete;
  EmulatedDeviceBackend& operator=(const EmulatedDeviceBackend&) = delete;
  EmulatedDeviceBackend(EmulatedDeviceBackend&&) = delete;
  EmulatedDeviceBackend& operator=(EmulatedDeviceBackend&&) = delete;

  DeviceInfo info() const override;
  Result<DeviceMemory> allocate(std::uint32_t device, std::size_t size) override;
  Result<DeviceMemory> import_external(const ExternalDeviceMemory& external) override;
  void deallocate(const DeviceMemory& memory) noexcept override;
  Result<DeviceQueue> create_queue(std::uint32_t device) override;
  void destroy_queue(const DeviceQueue& queue) noexcept override;
  Result<DeviceFence> copy_to_device(const DeviceQueue& queue, const void* source,
                                     const DeviceMemory& target, std::size_t offset,
                                     std::size_t size) override;
  Result<DeviceFence> copy_to_host(const DeviceQueue& queue, const DeviceMemory& source,
                                   std::size_t offset, void* target, std::size_t size) override;
  Result<DeviceFence> signal(const DeviceQueue& queue) override;
  Status wait(const DeviceFence& fence) override;

  EmulatedDeviceStats stats() const;

 private:
  struct Allocation {
    std::uint64_t handle = 0;
    std::size_t size = 0;
    bool imported = false;
  };

  // The allocation `memory` names when [offset, offset + size) lies within it.
  Status check_range(const DeviceMemory& memory, std::size_t offset, std::size_t size) const;
  Status check_queue(const DeviceQueue& queue) const;
  DeviceFence next_fence();

  Options options_;
  mutable std::mutex mutex_;
  std::vector<Allocation> allocations_;
  std::vector<std::uint64_t> queues_;
  std::uint64_t next_queue_ = 1;
  std::atomic<std::uint64_t> next_fence_{1};
  EmulatedDeviceStats stats_;
};

// A new EmulatedDeviceBackend, for register_device_backend().
std::shared_ptr<EmulatedDeviceBackend> emulated_device_backend(
    EmulatedDeviceBackend::Options options = {});

}  // namespace fe
