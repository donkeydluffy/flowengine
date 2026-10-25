// CUDA DeviceBackend (D16, FE_WITH_GPU_CUDA; docs/gpu-cuda-admission.md).
//
// The CUDA driver API is loaded at run time through src/platform/dynamic_library.h, so the
// build needs no CUDA toolkit: the few types, constants and entry points used are declared
// here from the toolkit's cuda.h. Entry points are resolved by their exported names, the
// `_v2` ones where cuda.h maps the API name to them; every one of them is exported by CUDA 11.0
// and newer drivers (cuDevicePrimaryCtxRelease_v2 is the newest), and older drivers are refused.
// All CUDA calls are in this file.
//
// Calls come from arbitrary threads (pools, transfer nodes, GPU nodes), so every entry point
// makes the device's primary context current for its duration (cuCtxPushCurrent /
// cuCtxPopCurrent) and leaves the calling thread's own context stack as it found it.
#include "flowengine/gpu/cuda_backend.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <unordered_set>
#include <utility>

#include "flowengine/device_backend.h"
#include "flowengine/status.h"

#include "gpu/cuda/cuda_backend_internal.h"
#include "platform/dynamic_library.h"

// The driver's opaque object types (cuda.h declares them the same way).
struct CUctx_st;     // NOLINT(readability-identifier-naming)
struct CUstream_st;  // NOLINT(readability-identifier-naming)
struct CUevent_st;   // NOLINT(readability-identifier-naming)

namespace fe {
namespace {

// The driver API's calling convention, CUDAAPI, is __stdcall on Windows, which x86-64 and
// AArch64 ignore: plain function pointers match it on 64-bit targets only.
static_assert(sizeof(void*) == 8, "the CUDA device backend supports 64-bit targets only");

// From cuda.h (CUDA 12.9), copied rather than included.
using CUresult = int;                    // enum cudaError_enum
using CUdevice = int;                    // CUdevice_v1
using CUdeviceptr = unsigned long long;  // CUdeviceptr_v2 on 64-bit targets
using CUcontext = CUctx_st*;
using CUstream = CUstream_st*;
using CUevent = CUevent_st*;
// enum cudaError_enum.
constexpr CUresult kSuccess = 0;           // CUDA_SUCCESS
constexpr CUresult kErrorOutOfMemory = 2;  // CUDA_ERROR_OUT_OF_MEMORY
constexpr CUresult kErrorNoDevice = 100;   // CUDA_ERROR_NO_DEVICE
// enum CUstream_flags_enum, CUevent_flags_enum.
constexpr unsigned kStreamNonBlocking = 0x1;   // CU_STREAM_NON_BLOCKING
constexpr unsigned kEventBlockingSync = 0x1;   // CU_EVENT_BLOCKING_SYNC
constexpr unsigned kEventDisableTiming = 0x2;  // CU_EVENT_DISABLE_TIMING
// enum CUdevice_attribute_enum.
constexpr int kAttributeIntegrated = 18;  // CU_DEVICE_ATTRIBUTE_INTEGRATED
// enum CUpointer_attribute_enum, CUmemorytype_enum.
constexpr int kPointerAttributeContext = 1;     // CU_POINTER_ATTRIBUTE_CONTEXT
constexpr int kPointerAttributeMemoryType = 2;  // CU_POINTER_ATTRIBUTE_MEMORY_TYPE
constexpr unsigned kMemoryTypeDevice = 2;       // CU_MEMORYTYPE_DEVICE
// cuDriverGetVersion() of CUDA 11.0.
constexpr int kMinimumDriverVersion = 11000;

#ifdef _WIN32
constexpr const char* kDriverLibrary = "nvcuda.dll";
#else
constexpr const char* kDriverLibrary = "libcuda.so.1";
#endif

// The driver API entry points used, resolved from the driver library.
struct Driver {
  Driver() = default;
  Driver(const Driver&) = delete;
  Driver& operator=(const Driver&) = delete;
  Driver(Driver&&) = delete;
  Driver& operator=(Driver&&) = delete;
  // Unloading the driver after cuInit() is not supported (it leaves threads and thread-local
  // state behind), so a loaded driver stays loaded for the rest of the process.
  ~Driver() { library.leak(); }

  platform::DynamicLibrary library;
  int version = 0;  // cuDriverGetVersion(): 1000 * major + 10 * minor.

  CUresult (*get_error_name)(CUresult, const char**) = nullptr;
  CUresult (*get_error_string)(CUresult, const char**) = nullptr;
  CUresult (*driver_get_version)(int*) = nullptr;
  CUresult (*init)(unsigned) = nullptr;
  CUresult (*device_get_count)(int*) = nullptr;
  CUresult (*device_get)(CUdevice*, int) = nullptr;
  CUresult (*device_get_name)(char*, int, CUdevice) = nullptr;
  CUresult (*device_get_attribute)(int*, int, CUdevice) = nullptr;
  CUresult (*device_total_mem)(std::size_t*, CUdevice) = nullptr;
  CUresult (*primary_ctx_retain)(CUcontext*, CUdevice) = nullptr;
  CUresult (*primary_ctx_release)(CUdevice) = nullptr;
  CUresult (*ctx_push_current)(CUcontext) = nullptr;
  CUresult (*ctx_pop_current)(CUcontext*) = nullptr;
  CUresult (*ctx_synchronize)() = nullptr;
  CUresult (*mem_alloc)(CUdeviceptr*, std::size_t) = nullptr;
  CUresult (*mem_free)(CUdeviceptr) = nullptr;
  CUresult (*mem_get_address_range)(CUdeviceptr*, std::size_t*, CUdeviceptr) = nullptr;
  CUresult (*pointer_get_attribute)(void*, int, CUdeviceptr) = nullptr;
  CUresult (*stream_create)(CUstream*, unsigned) = nullptr;
  CUresult (*stream_destroy)(CUstream) = nullptr;
  CUresult (*event_create)(CUevent*, unsigned) = nullptr;
  CUresult (*event_record)(CUevent, CUstream) = nullptr;
  CUresult (*event_synchronize)(CUevent) = nullptr;
  CUresult (*event_destroy)(CUevent) = nullptr;
  CUresult (*memcpy_htod_async)(CUdeviceptr, const void*, std::size_t, CUstream) = nullptr;
  CUresult (*memcpy_dtoh_async)(void*, CUdeviceptr, std::size_t, CUstream) = nullptr;

  // "CUDA_ERROR_OUT_OF_MEMORY (out of memory)", or the number when the driver has no name.
  std::string describe(CUresult result) const {
    const char* name = nullptr;
    const char* text = nullptr;
    if (get_error_name(result, &name) != kSuccess || name == nullptr) {
      return "CUDA error " + std::to_string(result);
    }
    std::string description = name;
    if (get_error_string(result, &text) == kSuccess && text != nullptr) {
      description += std::string(" (") + text + ")";
    }
    return description;
  }
};

Status unavailable(const std::string& reason) {
  return {StatusCode::Unavailable, "CUDA device backend: " + reason};
}

// "12.4" for cuDriverGetVersion()'s 12040.
std::string version_text(int version) {
  return std::to_string(version / 1000) + "." + std::to_string(version % 1000 / 10);
}

// Sets `function` to the exported symbol `name`; records the first missing one in `missing`.
template <typename Function>
void resolve(const platform::DynamicLibrary& library, const char* name, Function& function,
             std::string& missing) {
  void* address = library.symbol(name);
  if (address == nullptr) {
    if (missing.empty()) {
      missing = name;
    }
    return;
  }
  // Data and function pointers have the same representation on every supported platform.
  function = reinterpret_cast<Function>(address);  // NOLINT(*-reinterpret-cast)
}

// Loads the driver API from `library` and initializes it (cuInit). Unavailable when the
// library cannot be loaded, is not a CUDA driver of version 11.0 or newer, or cuInit() fails.
Result<std::shared_ptr<const Driver>> load_driver(const std::string& library) {
  Result<platform::DynamicLibrary> loaded = platform::DynamicLibrary::open_system(library);
  if (!loaded.ok()) {
    return unavailable("the CUDA driver is not installed: " + loaded.status().message());
  }
  auto driver = std::make_shared<Driver>();
  std::string missing;
  const platform::DynamicLibrary& lib = *loaded;
  resolve(lib, "cuGetErrorName", driver->get_error_name, missing);
  resolve(lib, "cuGetErrorString", driver->get_error_string, missing);
  resolve(lib, "cuDriverGetVersion", driver->driver_get_version, missing);
  resolve(lib, "cuInit", driver->init, missing);
  resolve(lib, "cuDeviceGetCount", driver->device_get_count, missing);
  resolve(lib, "cuDeviceGet", driver->device_get, missing);
  resolve(lib, "cuDeviceGetName", driver->device_get_name, missing);
  resolve(lib, "cuDeviceGetAttribute", driver->device_get_attribute, missing);
  resolve(lib, "cuDeviceTotalMem_v2", driver->device_total_mem, missing);
  resolve(lib, "cuDevicePrimaryCtxRetain", driver->primary_ctx_retain, missing);
  resolve(lib, "cuDevicePrimaryCtxRelease_v2", driver->primary_ctx_release, missing);
  resolve(lib, "cuCtxPushCurrent_v2", driver->ctx_push_current, missing);
  resolve(lib, "cuCtxPopCurrent_v2", driver->ctx_pop_current, missing);
  resolve(lib, "cuCtxSynchronize", driver->ctx_synchronize, missing);
  resolve(lib, "cuMemAlloc_v2", driver->mem_alloc, missing);
  resolve(lib, "cuMemFree_v2", driver->mem_free, missing);
  resolve(lib, "cuMemGetAddressRange_v2", driver->mem_get_address_range, missing);
  resolve(lib, "cuPointerGetAttribute", driver->pointer_get_attribute, missing);
  resolve(lib, "cuStreamCreate", driver->stream_create, missing);
  resolve(lib, "cuStreamDestroy_v2", driver->stream_destroy, missing);
  resolve(lib, "cuEventCreate", driver->event_create, missing);
  resolve(lib, "cuEventRecord", driver->event_record, missing);
  resolve(lib, "cuEventSynchronize", driver->event_synchronize, missing);
  resolve(lib, "cuEventDestroy_v2", driver->event_destroy, missing);
  resolve(lib, "cuMemcpyHtoDAsync_v2", driver->memcpy_htod_async, missing);
  resolve(lib, "cuMemcpyDtoHAsync_v2", driver->memcpy_dtoh_async, missing);
  // Nothing has been called yet, so a library that is not a usable driver is unloaded again
  // (the library stays empty in `driver`, whose destructor then leaks nothing).
  if (!missing.empty()) {
    return unavailable("'" + library + "' is not a CUDA 11.0 or newer driver: it exports no " +
                       missing);
  }
  const CUresult versioned = driver->driver_get_version(&driver->version);
  if (versioned != kSuccess) {
    return unavailable("cuDriverGetVersion failed in '" + library +
                       "': " + driver->describe(versioned));
  }
  if (driver->version < kMinimumDriverVersion) {
    return unavailable("the CUDA driver in '" + library + "' is version " +
                       version_text(driver->version) + "; 11.0 or newer is needed");
  }
  driver->library = std::move(loaded).value();
  const CUresult init = driver->init(0);
  if (init != kSuccess) {
    return unavailable("cuInit failed: " + driver->describe(init) +
                       (init == kErrorNoDevice ? " (no CUDA device)" : ""));
  }
  return std::shared_ptr<const Driver>(std::move(driver));
}

// Makes a context current on the calling thread for the scope's duration.
class CurrentContext {
 public:
  CurrentContext(const Driver& driver, CUcontext context)
      : driver_(driver), result_(driver.ctx_push_current(context)) {}
  ~CurrentContext() {
    if (result_ == kSuccess) {
      CUcontext popped = nullptr;
      (void)driver_.ctx_pop_current(&popped);
    }
  }
  CurrentContext(const CurrentContext&) = delete;
  CurrentContext& operator=(const CurrentContext&) = delete;
  CurrentContext(CurrentContext&&) = delete;
  CurrentContext& operator=(CurrentContext&&) = delete;

  CUresult result() const noexcept { return result_; }

 private:
  const Driver& driver_;
  CUresult result_;
};

std::uint64_t handle_of(const void* object) noexcept {
  return reinterpret_cast<std::uintptr_t>(object);  // NOLINT(*-reinterpret-cast)
}

template <typename T>
T* object_of(std::uint64_t handle) noexcept {
  // NOLINTNEXTLINE(*-reinterpret-cast, performance-no-int-to-ptr): the handle is a T*.
  return reinterpret_cast<T*>(static_cast<std::uintptr_t>(handle));
}

class CudaDeviceBackend final : public DeviceBackend {
 public:
  // Takes over the reference to `device`'s primary context `context` and the stream `stream`.
  CudaDeviceBackend(std::shared_ptr<const Driver> driver, CUdevice device, CUcontext context,
                    CUstream stream, DeviceInfo info)
      : driver_(std::move(driver)),
        device_(device),
        context_(context),
        stream_(stream),
        info_(std::move(info)) {}

  ~CudaDeviceBackend() override {
    // What callers did not give back (a leak on their side) is released rather than lost,
    // after the work still in flight completed.
    {
      const CurrentContext current(*driver_, context_);
      if (current.result() == kSuccess) {
        (void)driver_->ctx_synchronize();
        for (const std::uint64_t fence : fences_) {
          (void)driver_->event_destroy(object_of<CUevent_st>(fence));
        }
        for (const auto& [handle, allocation] : allocations_) {
          if (!allocation.imported) {
            (void)driver_->mem_free(handle);
          }
        }
        for (const std::uint64_t queue : queues_) {
          (void)driver_->stream_destroy(object_of<CUstream_st>(queue));
        }
        (void)driver_->stream_destroy(stream_);
      }
    }
    (void)driver_->primary_ctx_release(device_);
  }

  CudaDeviceBackend(const CudaDeviceBackend&) = delete;
  CudaDeviceBackend& operator=(const CudaDeviceBackend&) = delete;
  CudaDeviceBackend(CudaDeviceBackend&&) = delete;
  CudaDeviceBackend& operator=(CudaDeviceBackend&&) = delete;

  DeviceInfo info() const override { return info_; }

  Result<DeviceMemory> allocate(std::uint32_t device, std::size_t size) override {
    FE_RETURN_IF_ERROR(check_device(device));
    if (size > info_.max_allocation) {
      return resource_exhausted_error(info_.name + ": " + std::to_string(size) +
                                      " bytes exceed the device's memory (" +
                                      std::to_string(info_.max_allocation) + ")");
    }
    const CurrentContext current(*driver_, context_);
    FE_RETURN_IF_ERROR(check(current.result(), "cuCtxPushCurrent"));
    CUdeviceptr address = 0;
    // cuMemAlloc refuses empty allocations.
    FE_RETURN_IF_ERROR(check(driver_->mem_alloc(&address, size != 0 ? size : 1), "cuMemAlloc"));
    const std::scoped_lock lock(mutex_);
    allocations_[address] = Allocation{size, false};
    return DeviceMemory{address, size, device};
  }

  Result<DeviceMemory> import_external(const ExternalDeviceMemory& external) override {
    FE_RETURN_IF_ERROR(check_device(external.device));
    if (external.handle == 0) {
      return invalid_argument_error(info_.name + ": imported memory has no device pointer");
    }
    const CUdeviceptr address = external.handle;
    {
      const CurrentContext current(*driver_, context_);
      FE_RETURN_IF_ERROR(check(current.result(), "cuCtxPushCurrent"));
      unsigned memory_type = 0;
      CUcontext owner = nullptr;
      CUdeviceptr base = 0;
      std::size_t length = 0;
      if (driver_->pointer_get_attribute(&memory_type, kPointerAttributeMemoryType, address) !=
              kSuccess ||
          memory_type != kMemoryTypeDevice ||
          driver_->pointer_get_attribute(static_cast<void*>(&owner), kPointerAttributeContext,
                                         address) != kSuccess ||
          owner != context_ ||
          driver_->mem_get_address_range(&base, &length, address) != kSuccess) {
        return invalid_argument_error(
            info_.name + ": imported memory is not device memory of this device's primary context");
      }
      const std::size_t available = length - static_cast<std::size_t>(address - base);
      if (external.size > available) {
        return invalid_argument_error(info_.name + ": imported memory has " +
                                      std::to_string(available) + " bytes, fewer than " +
                                      std::to_string(external.size));
      }
    }
    const std::scoped_lock lock(mutex_);
    // Memory is released (and transfers deduplicate) by handle, and ranges are checked by
    // address: held ranges never overlap.
    if (overlaps(address, external.size != 0 ? external.size : 1)) {
      return invalid_argument_error(info_.name + ": imported memory overlaps memory already held");
    }
    allocations_[address] = Allocation{external.size, true};
    return DeviceMemory{address, external.size, 0};
  }

  void deallocate(const DeviceMemory& memory) noexcept override {
    bool imported = false;
    {
      const std::scoped_lock lock(mutex_);
      const auto it = allocations_.find(memory.handle);
      if (it == allocations_.end()) {
        return;
      }
      imported = it->second.imported;
      allocations_.erase(it);
    }
    if (!imported) {
      const CurrentContext current(*driver_, context_);
      if (current.result() == kSuccess) {
        (void)driver_->mem_free(memory.handle);
      }
    }
  }

  Result<DeviceQueue> create_queue(std::uint32_t device) override {
    FE_RETURN_IF_ERROR(check_device(device));
    const CurrentContext current(*driver_, context_);
    FE_RETURN_IF_ERROR(check(current.result(), "cuCtxPushCurrent"));
    CUstream stream = nullptr;
    FE_RETURN_IF_ERROR(
        check(driver_->stream_create(&stream, kStreamNonBlocking), "cuStreamCreate"));
    const std::scoped_lock lock(mutex_);
    queues_.insert(handle_of(stream));
    return DeviceQueue{handle_of(stream), device};
  }

  void destroy_queue(const DeviceQueue& queue) noexcept override {
    {
      const std::scoped_lock lock(mutex_);
      if (queues_.erase(queue.handle) == 0) {
        return;
      }
    }
    // The stream's resources are released once its work completed.
    const CurrentContext current(*driver_, context_);
    if (current.result() == kSuccess) {
      (void)driver_->stream_destroy(object_of<CUstream_st>(queue.handle));
    }
  }

  Result<DeviceFence> copy_to_device(const DeviceQueue& queue, const void* source,
                                     const DeviceMemory& target, std::size_t offset,
                                     std::size_t size) override {
    CUstream stream = nullptr;
    {
      const std::scoped_lock lock(mutex_);
      FE_ASSIGN_OR_RETURN(stream, stream_of(queue));
      FE_RETURN_IF_ERROR(check_range(target, offset, size));
    }
    const CurrentContext current(*driver_, context_);
    FE_RETURN_IF_ERROR(check(current.result(), "cuCtxPushCurrent"));
    FE_ASSIGN_OR_RETURN(CUevent event, create_event());
    if (size != 0) {
      const CUresult copied =
          driver_->memcpy_htod_async(target.handle + offset, source, size, stream);
      if (copied != kSuccess) {
        (void)driver_->event_destroy(event);
        return check(copied, "cuMemcpyHtoDAsync");
      }
    }
    return record(event, stream);
  }

  Result<DeviceFence> copy_to_host(const DeviceQueue& queue, const DeviceMemory& source,
                                   std::size_t offset, void* target, std::size_t size) override {
    CUstream stream = nullptr;
    {
      const std::scoped_lock lock(mutex_);
      FE_ASSIGN_OR_RETURN(stream, stream_of(queue));
      FE_RETURN_IF_ERROR(check_range(source, offset, size));
    }
    const CurrentContext current(*driver_, context_);
    FE_RETURN_IF_ERROR(check(current.result(), "cuCtxPushCurrent"));
    FE_ASSIGN_OR_RETURN(CUevent event, create_event());
    // Directly into the caller's memory, no staging buffer. To pageable memory the call
    // returns once the bytes are there (after the stream's earlier work); to page-locked memory
    // the copy completes in stream order, before any later event of the stream does. Either
    // way a fence of the stream that was waited for covers the bytes, so wait() has nothing to
    // finish.
    if (size != 0) {
      const CUresult copied =
          driver_->memcpy_dtoh_async(target, source.handle + offset, size, stream);
      if (copied != kSuccess) {
        (void)driver_->event_destroy(event);
        return check(copied, "cuMemcpyDtoHAsync");
      }
    }
    return record(event, stream);
  }

  Result<DeviceFence> signal(const DeviceQueue& queue) override {
    CUstream stream = nullptr;
    {
      const std::scoped_lock lock(mutex_);
      FE_ASSIGN_OR_RETURN(stream, stream_of(queue));
    }
    const CurrentContext current(*driver_, context_);
    FE_RETURN_IF_ERROR(check(current.result(), "cuCtxPushCurrent"));
    FE_ASSIGN_OR_RETURN(CUevent event, create_event());
    return record(event, stream);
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
    const CurrentContext current(*driver_, context_);
    FE_RETURN_IF_ERROR(check(current.result(), "cuCtxPushCurrent"));
    auto* event = object_of<CUevent_st>(fence.handle);
    // Reports the failure of the work before the event (a fault of an earlier copy or kernel).
    const CUresult synchronized = driver_->event_synchronize(event);
    (void)driver_->event_destroy(event);
    return check(synchronized, "cuEventSynchronize");
  }

 private:
  struct Allocation {
    std::size_t size = 0;
    bool imported = false;
  };

  // OK for kSuccess; otherwise the driver's error for `call` (ResourceExhausted when out of
  // memory, Internal for the rest).
  Status check(CUresult result, const char* call) const {
    if (result == kSuccess) {
      return {};
    }
    std::string message = info_.name + ": " + call + " failed: " + driver_->describe(result);
    return result == kErrorOutOfMemory ? resource_exhausted_error(std::move(message))
                                       : internal_error(std::move(message));
  }

  Status check_device(std::uint32_t device) const {
    if (device != 0) {
      return invalid_argument_error(info_.name + ": device " + std::to_string(device) +
                                    " does not exist");
    }
    return {};
  }

  // Under mutex_. The stream `queue` names (the backend's own for an empty one).
  Result<CUstream> stream_of(const DeviceQueue& queue) const {
    if (!queue.valid()) {
      return stream_;
    }
    if (queues_.count(queue.handle) == 0) {
      return invalid_argument_error(info_.name + ": unknown queue");
    }
    return object_of<CUstream_st>(queue.handle);
  }

  // Under mutex_. OK when [offset, offset + size) lies within the memory `memory` names.
  Status check_range(const DeviceMemory& memory, std::size_t offset, std::size_t size) const {
    const auto it = allocations_.find(memory.handle);
    if (it == allocations_.end()) {
      return invalid_argument_error(info_.name + ": unknown device memory");
    }
    if (offset > it->second.size || size > it->second.size - offset) {
      return out_of_range_error(info_.name + ": bytes [" + std::to_string(offset) + ", +" +
                                std::to_string(size) + ") outside device memory of " +
                                std::to_string(it->second.size));
    }
    return {};
  }

  // Under mutex_. Whether [address, address + size) overlaps memory the backend holds (an
  // empty allocation occupies its one allocated byte).
  bool overlaps(CUdeviceptr address, std::size_t size) const {
    const auto next = allocations_.lower_bound(address);
    if (next != allocations_.end() && next->first - address < size) {
      return true;
    }
    if (next == allocations_.begin()) {
      return false;
    }
    const auto& [base, allocation] = *std::prev(next);
    return address - base < (allocation.size != 0 ? allocation.size : 1);
  }

  // In the context. An event for a fence; blocking synchronization, so wait() sleeps rather
  // than spins.
  Result<CUevent> create_event() const {
    CUevent event = nullptr;
    FE_RETURN_IF_ERROR(check(
        driver_->event_create(&event, kEventBlockingSync | kEventDisableTiming), "cuEventCreate"));
    return event;
  }

  // In the context. Records `event` after the work submitted to `stream` so far; the fence.
  Result<DeviceFence> record(CUevent event, CUstream stream) {
    const CUresult recorded = driver_->event_record(event, stream);
    if (recorded != kSuccess) {
      // Without a fence the caller cannot know when a copy just enqueued stopped using its
      // host memory: let it finish first.
      (void)driver_->ctx_synchronize();
      (void)driver_->event_destroy(event);
      return check(recorded, "cuEventRecord");
    }
    const std::scoped_lock lock(mutex_);
    fences_.insert(handle_of(event));
    return DeviceFence{handle_of(event)};
  }

  std::shared_ptr<const Driver> driver_;
  CUdevice device_;
  CUcontext context_;  // The device's primary context (one reference retained).
  CUstream stream_;    // For the empty DeviceQueue.
  DeviceInfo info_;
  mutable std::mutex mutex_;
  std::map<CUdeviceptr, Allocation> allocations_;  // By address, for overlap checks.
  std::unordered_set<std::uint64_t> queues_;
  std::unordered_set<std::uint64_t> fences_;  // Events of fences not yet waited for.
};

// A backend on device `ordinal` of a loaded driver.
Result<std::shared_ptr<DeviceBackend>> create_backend(std::shared_ptr<const Driver> driver,
                                                      int ordinal) {
  const Driver& d = *driver;
  int count = 0;
  const CUresult counted = d.device_get_count(&count);
  if (counted != kSuccess || count == 0) {
    return unavailable(counted != kSuccess ? "cuDeviceGetCount failed: " + d.describe(counted)
                                           : "the system has no CUDA device");
  }
  if (ordinal >= count) {
    return invalid_argument_error("CUDA device backend: device " + std::to_string(ordinal) +
                                  " does not exist (" + std::to_string(count) + " devices)");
  }
  const auto failed = [&d](const char* call, CUresult result) {
    return unavailable(std::string(call) + " failed: " + d.describe(result));
  };
  CUdevice device = 0;
  CUresult result = d.device_get(&device, ordinal);
  if (result != kSuccess) {
    return failed("cuDeviceGet", result);
  }
  std::array<char, 256> name = {};
  int integrated = 0;
  std::size_t memory = 0;
  result = d.device_get_name(name.data(), static_cast<int>(name.size()), device);
  if (result != kSuccess) {
    return failed("cuDeviceGetName", result);
  }
  result = d.device_get_attribute(&integrated, kAttributeIntegrated, device);
  if (result != kSuccess) {
    return failed("cuDeviceGetAttribute", result);
  }
  result = d.device_total_mem(&memory, device);
  if (result != kSuccess) {
    return failed("cuDeviceTotalMem", result);
  }
  CUcontext context = nullptr;
  result = d.primary_ctx_retain(&context, device);
  if (result != kSuccess) {
    return failed("cuDevicePrimaryCtxRetain", result);
  }
  CUstream stream = nullptr;
  {
    const CurrentContext current(d, context);
    result = current.result() != kSuccess ? current.result()
                                          : d.stream_create(&stream, kStreamNonBlocking);
  }
  if (result != kSuccess) {
    (void)d.primary_ctx_release(device);
    return failed("cuStreamCreate", result);
  }
  DeviceInfo info;
  info.name = std::string("CUDA (") + name.data() + ", driver " + version_text(d.version) + ")";
  info.device_count = 1;
  // An integrated GPU (e.g. Jetson) uses host memory; managed memory is not used.
  info.unified_memory = integrated != 0;
  // CUDA has no per-allocation limit below the device's memory.
  info.max_allocation = memory;
  return std::shared_ptr<DeviceBackend>(std::make_shared<CudaDeviceBackend>(
      std::move(driver), device, context, stream, std::move(info)));
}

}  // namespace

namespace detail {

Result<std::shared_ptr<DeviceBackend>> cuda_device_backend_from(const std::string& library,
                                                                int device) {
  if (device < 0) {
    return invalid_argument_error("CUDA device backend: device " + std::to_string(device) +
                                  " does not exist");
  }
  FE_ASSIGN_OR_RETURN(std::shared_ptr<const Driver> driver, load_driver(library));
  return create_backend(std::move(driver), device);
}

}  // namespace detail

Result<std::shared_ptr<DeviceBackend>> cuda_device_backend(int device) {
  if (device < 0) {
    return invalid_argument_error("CUDA device backend: device " + std::to_string(device) +
                                  " does not exist");
  }
  // The driver is loaded and initialized once; a failed load is tried again by the next call.
  static std::mutex mutex;
  static std::shared_ptr<const Driver> loaded;
  std::shared_ptr<const Driver> driver;
  {
    const std::scoped_lock lock(mutex);
    if (loaded == nullptr) {
      FE_ASSIGN_OR_RETURN(loaded, load_driver(kDriverLibrary));
    }
    driver = loaded;
  }
  return create_backend(std::move(driver), device);
}

}  // namespace fe
