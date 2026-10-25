// Metal DeviceBackend (D15, FE_WITH_GPU_METAL; docs/gpu-metal-admission.md).
//
// Pure C++: every Metal call goes through the Objective-C runtime, objc_msgSend called with the
// method's exact C signature, so the build needs no Objective-C compiler, no Metal headers
// (they are Objective-C) and no wrapper library. All of these calls are in this file.
//
// Memory is managed by hand (a C++ translation unit has no ARC): MTLCreateSystemDefaultDevice()
// and new... methods return owned (+1) objects, released here; other methods return
// autoreleased objects, and Metal autoreleases objects of its own (releasing a buffer does), so
// every entry point that calls Metal runs inside an autorelease pool and retains what it keeps.
#include "flowengine/gpu/metal_backend.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_map>
#include <unordered_set>

#include "flowengine/device_backend.h"
#include "flowengine/status.h"

#include <objc/message.h>
#include <objc/objc.h>
#include <objc/runtime.h>

// Metal.framework's C entry point (declared in MTLDevice.h, an Objective-C header). Returns an
// owned id<MTLDevice>, or nil.
extern "C" id MTLCreateSystemDefaultDevice(void);  // NOLINT(readability-identifier-naming)

namespace fe {
namespace {

// NSUInteger on 64-bit Apple platforms (every target Metal runs on).
using ObjcUInteger = unsigned long;

// From the SDK's Metal headers (Objective-C, so copied rather than included).
// MTLResource.h: MTLResourceStorageModeShift and MTLStorageMode.
constexpr ObjcUInteger kStorageModeShift = 4;
constexpr ObjcUInteger kStorageModeShared = 0;
constexpr ObjcUInteger kStorageModePrivate = 2;
constexpr ObjcUInteger kStorageModeMemoryless = 3;
// MTLCommandBuffer.h: MTLCommandBufferStatus.
constexpr ObjcUInteger kCommandBufferStatusError = 5;

// Sends `selector` to `receiver` (an id or a Class) as a method returning R and taking `args`.
// objc_msgSend must be called through a pointer of the method's exact C type; no method used
// here returns a struct, so objc_msgSend_stret (x86_64 only) is never needed.
template <typename R, typename Receiver, typename... Args>
R send(Receiver receiver, const char* selector, Args... args) {
  using Method = R (*)(Receiver, SEL, Args...);
  // NOLINTNEXTLINE(*-reinterpret-cast): how objc_msgSend is called from C and C++.
  const auto method = reinterpret_cast<Method>(&objc_msgSend);
  return method(receiver, sel_registerName(selector), args...);
}

void release(id object) noexcept {
  if (object != nullptr) {
    send<void>(object, "release");
  }
}

std::uint64_t handle_of(id object) noexcept {
  return reinterpret_cast<std::uintptr_t>(object);  // NOLINT(*-reinterpret-cast)
}

id object_of(std::uint64_t handle) noexcept {
  // NOLINTNEXTLINE(*-reinterpret-cast, performance-no-int-to-ptr): the handle is an id.
  return reinterpret_cast<id>(static_cast<std::uintptr_t>(handle));
}

std::string utf8(id string) {
  const char* text = string != nullptr ? send<const char*>(string, "UTF8String") : nullptr;
  return text != nullptr ? text : "";
}

// An NSAutoreleasePool for the current scope: autoreleased objects are released at its end.
class AutoreleasePool {
 public:
  AutoreleasePool()
      : pool_(send<id>(send<id>(objc_getClass("NSAutoreleasePool"), "alloc"), "init")) {}
  ~AutoreleasePool() { send<void>(pool_, "drain"); }
  AutoreleasePool(const AutoreleasePool&) = delete;
  AutoreleasePool& operator=(const AutoreleasePool&) = delete;
  AutoreleasePool(AutoreleasePool&&) = delete;
  AutoreleasePool& operator=(AutoreleasePool&&) = delete;

 private:
  id pool_;
};

// What a DeviceFence handle points to.
struct Fence {
  id command_buffer = nullptr;  // Retained; nil for a copy of no bytes.
  id queue = nullptr;           // The command queue it was committed on (not retained).
  id staging = nullptr;         // copy_to_host(): the retained staging buffer, copied to
  void* target = nullptr;       // `target` once the command buffer completed.
  std::size_t size = 0;
  std::uint64_t sequence = 0;  // Order of issue.
};

class MetalDeviceBackend final : public DeviceBackend {
 public:
  // Takes over `device` and `queue` (owned references).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): a device and a queue of it.
  MetalDeviceBackend(id device, id queue)
      : device_(device), queue_(queue), max_length_(send<ObjcUInteger>(device, "maxBufferLength")) {
    const bool unified = send<BOOL>(device_, "hasUnifiedMemory");
    storage_ = (unified ? kStorageModeShared : kStorageModePrivate) << kStorageModeShift;
    info_.name = "Metal (" + utf8(send<id>(device_, "name")) + ")";
    info_.device_count = 1;
    info_.unified_memory = unified;
    info_.max_allocation = max_length_;
  }

  ~MetalDeviceBackend() override {
    // What callers did not give back (a leak on their side) is released rather than lost.
    const AutoreleasePool pool;
    for (const std::uint64_t fence : fences_) {
      const Fence* record = fence_of(fence);
      release(record->command_buffer);
      release(record->staging);
      delete record;
    }
    for (const auto& [handle, unused] : allocations_) {
      release(object_of(handle));
    }
    for (const std::uint64_t handle : queues_) {
      release(object_of(handle));
    }
    release(queue_);
    release(device_);
  }

  MetalDeviceBackend(const MetalDeviceBackend&) = delete;
  MetalDeviceBackend& operator=(const MetalDeviceBackend&) = delete;
  MetalDeviceBackend(MetalDeviceBackend&&) = delete;
  MetalDeviceBackend& operator=(MetalDeviceBackend&&) = delete;

  DeviceInfo info() const override { return info_; }

  Result<DeviceMemory> allocate(std::uint32_t device, std::size_t size) override {
    FE_RETURN_IF_ERROR(check_device(device));
    const AutoreleasePool pool;
    if (size > max_length_) {
      return resource_exhausted_error(info_.name + ": " + std::to_string(size) +
                                      " bytes exceed the largest buffer (" +
                                      std::to_string(max_length_) + ")");
    }
    // Metal has no empty buffers.
    const ObjcUInteger length = size != 0 ? size : 1;
    id buffer = send<id>(device_, "newBufferWithLength:options:", length, storage_);
    if (buffer == nullptr) {
      return resource_exhausted_error(info_.name + ": cannot allocate " + std::to_string(size) +
                                      " bytes");
    }
    const std::scoped_lock lock(mutex_);
    allocations_[handle_of(buffer)] = size;
    return DeviceMemory{handle_of(buffer), size, device};
  }

  Result<DeviceMemory> import_external(const ExternalDeviceMemory& external) override {
    FE_RETURN_IF_ERROR(check_device(external.device));
    const AutoreleasePool pool;
    id buffer = object_of(external.handle);
    if (buffer == nullptr) {
      return invalid_argument_error(info_.name + ": imported memory has no MTLBuffer");
    }
    if (!send<BOOL>(buffer, "respondsToSelector:", sel_registerName("storageMode")) ||
        !send<BOOL>(buffer, "respondsToSelector:", sel_registerName("length")) ||
        send<id>(buffer, "device") != device_) {
      return invalid_argument_error(info_.name +
                                    ": imported memory is not an MTLBuffer of this device");
    }
    if (send<ObjcUInteger>(buffer, "storageMode") == kStorageModeMemoryless) {
      return invalid_argument_error(info_.name + ": imported MTLBuffer is memoryless");
    }
    const auto length = send<ObjcUInteger>(buffer, "length");
    if (external.size > length) {
      return invalid_argument_error(info_.name + ": imported MTLBuffer has " +
                                    std::to_string(length) + " bytes, fewer than " +
                                    std::to_string(external.size));
    }
    const std::scoped_lock lock(mutex_);
    // Memory is released (and transfers deduplicate) by handle: one entry per buffer.
    if (allocations_.count(external.handle) != 0) {
      return invalid_argument_error(info_.name + ": imported MTLBuffer is already held");
    }
    send<id>(buffer, "retain");
    allocations_[external.handle] = external.size;
    return DeviceMemory{external.handle, external.size, 0};
  }

  void deallocate(const DeviceMemory& memory) noexcept override {
    {
      const std::scoped_lock lock(mutex_);
      if (allocations_.erase(memory.handle) == 0) {
        return;
      }
    }
    // A command buffer still using the buffer keeps it alive until it completes.
    const AutoreleasePool pool;
    release(object_of(memory.handle));
  }

  Result<DeviceQueue> create_queue(std::uint32_t device) override {
    FE_RETURN_IF_ERROR(check_device(device));
    const AutoreleasePool pool;
    id queue = send<id>(device_, "newCommandQueue");
    if (queue == nullptr) {
      return resource_exhausted_error(info_.name + ": cannot create a command queue");
    }
    const std::scoped_lock lock(mutex_);
    queues_.insert(handle_of(queue));
    return DeviceQueue{handle_of(queue), device};
  }

  void destroy_queue(const DeviceQueue& queue) noexcept override {
    {
      const std::scoped_lock lock(mutex_);
      if (queues_.erase(queue.handle) == 0) {
        return;
      }
    }
    const AutoreleasePool pool;
    release(object_of(queue.handle));
  }

  Result<DeviceFence> copy_to_device(const DeviceQueue& queue, const void* source,
                                     const DeviceMemory& target, std::size_t offset,
                                     std::size_t size) override {
    const AutoreleasePool pool;
    id command_queue = nullptr;
    {
      const std::scoped_lock lock(mutex_);
      FE_ASSIGN_OR_RETURN(command_queue, queue_of(queue));
      FE_RETURN_IF_ERROR(check_range(target, offset, size));
    }
    if (size == 0) {
      return add_fence(Fence{});
    }
    // newBufferWithBytes copies the host bytes now.
    id staging = send<id>(device_, "newBufferWithBytes:length:options:", source,
                          static_cast<ObjcUInteger>(size), kStorageModeShared << kStorageModeShift);
    if (staging == nullptr) {
      return resource_exhausted_error(info_.name + ": cannot allocate a staging buffer of " +
                                      std::to_string(size) + " bytes");
    }
    Result<id> command_buffer =
        blit(command_queue, staging, 0, object_of(target.handle), offset, size);
    // The command buffer retains the buffers it uses until it completed.
    release(staging);
    FE_RETURN_IF_ERROR(command_buffer.status());
    return add_fence(Fence{*command_buffer, command_queue});
  }

  Result<DeviceFence> copy_to_host(const DeviceQueue& queue, const DeviceMemory& source,
                                   std::size_t offset, void* target, std::size_t size) override {
    const AutoreleasePool pool;
    id command_queue = nullptr;
    {
      const std::scoped_lock lock(mutex_);
      FE_ASSIGN_OR_RETURN(command_queue, queue_of(queue));
      FE_RETURN_IF_ERROR(check_range(source, offset, size));
    }
    if (size == 0) {
      return add_fence(Fence{});
    }
    id staging = send<id>(device_, "newBufferWithLength:options:", static_cast<ObjcUInteger>(size),
                          kStorageModeShared << kStorageModeShift);
    if (staging == nullptr) {
      return resource_exhausted_error(info_.name + ": cannot allocate a staging buffer of " +
                                      std::to_string(size) + " bytes");
    }
    Result<id> command_buffer =
        blit(command_queue, object_of(source.handle), offset, staging, 0, size);
    if (!command_buffer.ok()) {
      release(staging);
      return command_buffer.status();
    }
    return add_fence(Fence{*command_buffer, command_queue, staging, target, size});
  }

  Result<DeviceFence> signal(const DeviceQueue& queue) override {
    const AutoreleasePool pool;
    id command_queue = nullptr;
    {
      const std::scoped_lock lock(mutex_);
      FE_ASSIGN_OR_RETURN(command_queue, queue_of(queue));
    }
    // An empty command buffer: a queue runs its command buffers in the order they were
    // committed, so it completes after the work committed before it.
    id command_buffer = send<id>(command_queue, "commandBuffer");
    if (command_buffer == nullptr) {
      return resource_exhausted_error(info_.name + ": cannot create a command buffer");
    }
    send<void>(command_buffer, "commit");
    return add_fence(Fence{send<id>(command_buffer, "retain"), command_queue});
  }

  Status wait(const DeviceFence& fence) override {
    if (fence.handle == 0) {
      return invalid_argument_error(info_.name + ": empty fence");
    }
    {
      const std::scoped_lock lock(mutex_);
      if (fences_.erase(fence.handle) == 0) {
        return invalid_argument_error(info_.name + ": unknown fence (or one already waited for)");
      }
    }
    const std::unique_ptr<Fence> record(fence_of(fence.handle));
    if (record->command_buffer == nullptr) {
      return {};
    }
    const AutoreleasePool pool;
    send<void>(record->command_buffer, "waitUntilCompleted");
    Status status;
    if (send<ObjcUInteger>(record->command_buffer, "status") == kCommandBufferStatusError) {
      id error = send<id>(record->command_buffer, "error");
      status = internal_error(
          info_.name + ": command buffer failed: " + utf8(send<id>(error, "localizedDescription")));
    }
    {
      // The fence also covers the queue's earlier work: downloads issued before it on the same
      // queue complete their host bytes now, before their own fences are waited for. Under the
      // lock, so such a fence's own wait() never sees a copy in progress; their command buffers
      // were committed before this one, so they have normally completed already.
      const std::scoped_lock lock(mutex_);
      for (const std::uint64_t handle : fences_) {
        Fence* earlier = fence_of(handle);
        if (earlier->staging != nullptr && earlier->queue == record->queue &&
            earlier->sequence < record->sequence) {
          finish_download(*earlier);
        }
      }
    }
    if (record->staging != nullptr) {
      finish_download(*record);
    }
    release(record->command_buffer);
    return status;
  }

 private:
  // Inside an autorelease pool. Waits for a download's command buffer, copies the staging
  // buffer to host memory unless the command buffer failed (its fence reports that), and
  // releases the staging buffer.
  static void finish_download(Fence& fence) {
    send<void>(fence.command_buffer, "waitUntilCompleted");
    if (send<ObjcUInteger>(fence.command_buffer, "status") != kCommandBufferStatusError) {
      std::memcpy(fence.target, send<void*>(fence.staging, "contents"), fence.size);
    }
    release(fence.staging);
    fence.staging = nullptr;
  }

  static Fence* fence_of(std::uint64_t handle) noexcept {
    // NOLINTNEXTLINE(*-reinterpret-cast, performance-no-int-to-ptr): the handle is a Fence*.
    return reinterpret_cast<Fence*>(static_cast<std::uintptr_t>(handle));
  }

  Status check_device(std::uint32_t device) const {
    if (device != 0) {
      return invalid_argument_error(info_.name + ": device " + std::to_string(device) +
                                    " does not exist");
    }
    return {};
  }

  // Under mutex_. The command queue `queue` names (the backend's own for an empty one).
  Result<id> queue_of(const DeviceQueue& queue) const {
    if (!queue.valid()) {
      return queue_;
    }
    if (queues_.count(queue.handle) == 0) {
      return invalid_argument_error(info_.name + ": unknown queue");
    }
    return object_of(queue.handle);
  }

  // Under mutex_. OK when [offset, offset + size) lies within the memory `memory` names.
  Status check_range(const DeviceMemory& memory, std::size_t offset, std::size_t size) const {
    const auto it = allocations_.find(memory.handle);
    if (it == allocations_.end()) {
      return invalid_argument_error(info_.name + ": unknown device memory");
    }
    if (offset > it->second || size > it->second - offset) {
      return out_of_range_error(info_.name + ": bytes [" + std::to_string(offset) + ", +" +
                                std::to_string(size) + ") outside a buffer of " +
                                std::to_string(it->second));
    }
    return {};
  }

  // Inside an autorelease pool. Commits a copy of `size` bytes from `from` to `to` on
  // `command_queue`; the retained command buffer.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): buffer, offset pairs as the blit.
  Result<id> blit(id command_queue, id from, std::size_t from_offset, id to, std::size_t to_offset,
                  std::size_t size) const {
    id command_buffer = send<id>(command_queue, "commandBuffer");
    id encoder =
        command_buffer != nullptr ? send<id>(command_buffer, "blitCommandEncoder") : nullptr;
    if (encoder == nullptr) {
      return resource_exhausted_error(info_.name + ": cannot create a blit command buffer");
    }
    send<void>(encoder, "copyFromBuffer:sourceOffset:toBuffer:destinationOffset:size:", from,
               static_cast<ObjcUInteger>(from_offset), to, static_cast<ObjcUInteger>(to_offset),
               static_cast<ObjcUInteger>(size));
    send<void>(encoder, "endEncoding");
    send<void>(command_buffer, "commit");
    return send<id>(command_buffer, "retain");
  }

  // Takes over the references `fence` holds.
  Result<DeviceFence> add_fence(const Fence& fence) {
    auto record = std::make_unique<Fence>(fence);
    const std::uint64_t handle =
        reinterpret_cast<std::uintptr_t>(record.get());  // NOLINT(*-reinterpret-cast)
    const std::scoped_lock lock(mutex_);
    record->sequence = ++next_sequence_;
    fences_.insert(handle);
    record.release();  // NOLINT(bugprone-unused-return-value): owned by fences_ now.
    return DeviceFence{handle};
  }

  id device_;
  id queue_;  // For the empty DeviceQueue.
  DeviceInfo info_;
  ObjcUInteger storage_ = 0;     // MTLResourceOptions of device buffers.
  ObjcUInteger max_length_ = 0;  // maxBufferLength.
  mutable std::mutex mutex_;
  std::unordered_map<std::uint64_t, std::size_t> allocations_;  // Buffer -> size.
  std::unordered_set<std::uint64_t> queues_;
  std::unordered_set<std::uint64_t> fences_;  // Fence* of fences not yet waited for.
  std::uint64_t next_sequence_ = 0;
};

}  // namespace

Result<std::shared_ptr<DeviceBackend>> metal_device_backend() {
  const AutoreleasePool pool;
  id device = MTLCreateSystemDefaultDevice();
  if (device == nullptr) {
    return Status(StatusCode::Unavailable,
                  "Metal device backend: the system has no Metal device "
                  "(MTLCreateSystemDefaultDevice returned nil)");
  }
  id queue = send<id>(device, "newCommandQueue");
  if (queue == nullptr) {
    release(device);
    return Status(StatusCode::Unavailable, "Metal device backend: cannot create a command queue");
  }
  return std::shared_ptr<DeviceBackend>(std::make_shared<MetalDeviceBackend>(device, queue));
}

}  // namespace fe
