#include "flowengine/device_backend.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "flowengine/allocator.h"
#include "flowengine/buffer.h"
#include "flowengine/memory_transfer.h"
#include "flowengine/status.h"

#include "internal/immortal.h"

namespace fe {
namespace {

constexpr std::size_t kEmulatedAlignment = 64;

// An emulated device handle is the host address of the memory.
std::byte* address(std::uint64_t handle) noexcept {
  // NOLINTNEXTLINE(*-reinterpret-cast, performance-no-int-to-ptr): the handle is an address.
  return reinterpret_cast<std::byte*>(static_cast<std::uintptr_t>(handle));
}

std::uint64_t handle_of(const void* memory) noexcept {
  return reinterpret_cast<std::uintptr_t>(memory);  // NOLINT(*-reinterpret-cast)
}

// The registered backend. `registration` serializes register/unregister (which call into the
// converter registry, whose checks read `backend` under `mutex`).
struct Registration {
  std::mutex registration;
  std::mutex mutex;
  std::shared_ptr<DeviceBackend> backend;
};

Registration& registration() {
  // Never destroyed: pools created late in shutdown may still look the backend up.
  static detail::Immortal<Registration> instance;
  return instance.get();
}

Status copy_status(const char* what, std::size_t size, const DeviceBackend& backend,
                   const Status& status) {
  return {status.code(), std::string(what) + " of " + std::to_string(size) + " bytes on " +
                             backend.info().name + " failed: " + status.message()};
}

// HostHeap -> GpuDevice: copies host bytes into a buffer of the target (device) pool.
class UploadConverter final : public MemoryDomainConverter {
 public:
  MemoryDomain from() const noexcept override { return MemoryDomain::HostHeap; }
  MemoryDomain to() const noexcept override { return MemoryDomain::GpuDevice; }

  Result<BufferHandle> convert(const BufferHandle& source,
                               const BufferPool& target) const override {
    if (!host_accessible(source.memory_domain())) {
      return failed_precondition_error("upload of a " +
                                       std::string(memory_domain_name(source.memory_domain())) +
                                       " buffer: its bytes are not host memory");
    }
    FE_ASSIGN_OR_RETURN(WritableLease lease, target.acquire(source.size()));
    DeviceBackend* backend = lease.device_backend();
    if (backend == nullptr) {
      return failed_precondition_error("upload into pool '" + target.name() +
                                       "', which is not a GpuDevice pool");
    }
    if (source.size() != 0) {
      Result<DeviceFence> fence =
          backend->copy_to_device({}, source.data(), lease.device_memory(), 0, source.size());
      Status done = fence.ok() ? backend->wait(*fence) : fence.status();
      if (!done.ok()) {
        return copy_status("upload", source.size(), *backend, done);
      }
    }
    return std::move(lease).publish();
  }
};

// GpuDevice -> HostHeap: copies a device buffer into a buffer of the target (host) pool.
class DownloadConverter final : public MemoryDomainConverter {
 public:
  MemoryDomain from() const noexcept override { return MemoryDomain::GpuDevice; }
  MemoryDomain to() const noexcept override { return MemoryDomain::HostHeap; }

  Result<BufferHandle> convert(const BufferHandle& source,
                               const BufferPool& target) const override {
    DeviceBackend* backend = source.device_backend();
    if (backend == nullptr) {
      return failed_precondition_error("download of a " +
                                       std::string(memory_domain_name(source.memory_domain())) +
                                       " buffer, which is not device memory");
    }
    FE_ASSIGN_OR_RETURN(WritableLease lease, target.acquire(source.size()));
    if (source.size() != 0) {
      Result<DeviceFence> fence =
          backend->copy_to_host({}, source.device_memory(), 0, lease.data(), source.size());
      Status done = fence.ok() ? backend->wait(*fence) : fence.status();
      if (!done.ok()) {
        return copy_status("download", source.size(), *backend, done);
      }
    }
    return std::move(lease).publish();
  }
};

}  // namespace

// ---- Registration ----

Status register_device_backend(std::shared_ptr<DeviceBackend> backend) {
  if (backend == nullptr) {
    return invalid_argument_error("device backend is null");
  }
  if (backend->info().device_count == 0) {
    return invalid_argument_error("device backend '" + backend->info().name +
                                  "' reports no device");
  }
  const std::string name = backend->info().name;
  Registration& state = registration();
  const std::scoped_lock serial(state.registration);
  MemoryDomainConverterRegistry& converters = MemoryDomainConverterRegistry::global();
  for (const auto& [from, to] : {std::pair{MemoryDomain::HostHeap, MemoryDomain::GpuDevice},
                                 std::pair{MemoryDomain::GpuDevice, MemoryDomain::HostHeap}}) {
    if (converters.find(from, to) != nullptr) {
      return {StatusCode::AlreadyExists,
              "device backend '" + name + "' not registered: a memory domain converter " +
                  std::string(memory_domain_name(from)) + " -> " +
                  std::string(memory_domain_name(to)) + " is already registered"};
    }
  }
  {
    const std::scoped_lock lock(state.mutex);
    if (state.backend != nullptr) {
      return {StatusCode::AlreadyExists,
              "device backend '" + state.backend->info().name + "' is already registered"};
    }
    // First: the converters' target check asks whether a pool can allocate GpuDevice.
    state.backend = std::move(backend);
  }
  // Fails only when another thread registered one of the pairs meanwhile.
  Status status = converters.register_converter(std::make_shared<UploadConverter>());
  if (status.ok()) {
    status = converters.register_converter(std::make_shared<DownloadConverter>());
    if (!status.ok()) {
      (void)converters.unregister_converter(MemoryDomain::HostHeap, MemoryDomain::GpuDevice);
    }
  }
  if (!status.ok()) {
    const std::scoped_lock lock(state.mutex);
    state.backend.reset();
    return {status.code(), "device backend '" + name + "' not registered: " + status.message()};
  }
  return {};
}

Status unregister_device_backend() {
  Registration& state = registration();
  const std::scoped_lock serial(state.registration);
  {
    const std::scoped_lock lock(state.mutex);
    if (state.backend == nullptr) {
      return not_found_error("no device backend is registered");
    }
  }
  MemoryDomainConverterRegistry& converters = MemoryDomainConverterRegistry::global();
  (void)converters.unregister_converter(MemoryDomain::HostHeap, MemoryDomain::GpuDevice);
  (void)converters.unregister_converter(MemoryDomain::GpuDevice, MemoryDomain::HostHeap);
  const std::scoped_lock lock(state.mutex);
  state.backend.reset();
  return {};
}

std::shared_ptr<DeviceBackend> registered_device_backend() {
  Registration& state = registration();
  const std::scoped_lock lock(state.mutex);
  return state.backend;
}

// ---- EmulatedDeviceBackend ----

EmulatedDeviceBackend::~EmulatedDeviceBackend() {
  // Memory still allocated is a caller's leak; give it back rather than lose it.
  for (const Allocation& allocation : allocations_) {
    if (!allocation.imported) {
      default_allocator().deallocate(address(allocation.handle),
                                     std::max<std::size_t>(allocation.size, 1), kEmulatedAlignment);
    }
  }
}

DeviceInfo EmulatedDeviceBackend::info() const {
  DeviceInfo info;
  info.name = "emulated (host memory, not a GPU)";
  info.device_count = 1;
  info.unified_memory = true;
  info.max_allocation = options_.capacity;
  return info;
}

Result<DeviceMemory> EmulatedDeviceBackend::allocate(std::uint32_t device, std::size_t size) {
  if (device != 0) {
    return invalid_argument_error("emulated device backend: device " + std::to_string(device) +
                                  " does not exist");
  }
  {
    // Reserved under the lock, so concurrent allocations stay within the capacity.
    const std::scoped_lock lock(mutex_);
    if (options_.capacity != 0 &&
        size >
            options_.capacity - std::min<std::size_t>(options_.capacity, stats_.allocated_bytes)) {
      return resource_exhausted_error("emulated device backend: " + std::to_string(size) +
                                      " bytes exceed the remaining capacity");
    }
    stats_.allocated_bytes += size;
  }
  const void* memory =
      default_allocator().allocate(std::max<std::size_t>(size, 1), kEmulatedAlignment);
  const std::scoped_lock lock(mutex_);
  if (memory == nullptr) {
    stats_.allocated_bytes -= size;
    return resource_exhausted_error("emulated device backend: cannot allocate " +
                                    std::to_string(size) + " bytes");
  }
  const std::uint64_t handle = handle_of(memory);
  allocations_.push_back(Allocation{handle, size, false});
  ++stats_.allocations;
  return DeviceMemory{handle, size, device};
}

Result<DeviceMemory> EmulatedDeviceBackend::import_external(const ExternalDeviceMemory& external) {
  if (external.device != 0) {
    return invalid_argument_error("emulated device backend: device " +
                                  std::to_string(external.device) + " does not exist");
  }
  if (external.handle == 0) {
    return invalid_argument_error("emulated device backend: imported memory has no address");
  }
  const std::scoped_lock lock(mutex_);
  for (const Allocation& allocation : allocations_) {
    // Memory is released by handle: two entries over the same bytes would be ambiguous.
    if (external.handle < allocation.handle + std::max<std::size_t>(allocation.size, 1) &&
        allocation.handle < external.handle + std::max<std::size_t>(external.size, 1)) {
      return invalid_argument_error(
          "emulated device backend: imported memory overlaps device memory it already holds");
    }
  }
  allocations_.push_back(Allocation{external.handle, external.size, true});
  ++stats_.imports;
  return DeviceMemory{external.handle, external.size, 0};
}

void EmulatedDeviceBackend::deallocate(const DeviceMemory& memory) noexcept {
  Allocation found;
  {
    const std::scoped_lock lock(mutex_);
    const auto it = std::find_if(allocations_.begin(), allocations_.end(),
                                 [&](const Allocation& a) { return a.handle == memory.handle; });
    if (it == allocations_.end()) {
      return;
    }
    found = *it;
    allocations_.erase(it);
    if (!found.imported) {
      ++stats_.deallocations;
      stats_.allocated_bytes -= found.size;
    }
  }
  if (!found.imported) {
    default_allocator().deallocate(address(found.handle), std::max<std::size_t>(found.size, 1),
                                   kEmulatedAlignment);
  }
}

Result<DeviceQueue> EmulatedDeviceBackend::create_queue(std::uint32_t device) {
  if (device != 0) {
    return invalid_argument_error("emulated device backend: device " + std::to_string(device) +
                                  " does not exist");
  }
  const std::scoped_lock lock(mutex_);
  const std::uint64_t handle = next_queue_++;
  queues_.push_back(handle);
  ++stats_.queues_created;
  return DeviceQueue{handle, device};
}

void EmulatedDeviceBackend::destroy_queue(const DeviceQueue& queue) noexcept {
  const std::scoped_lock lock(mutex_);
  const auto it = std::find(queues_.begin(), queues_.end(), queue.handle);
  if (it != queues_.end()) {
    queues_.erase(it);
    ++stats_.queues_destroyed;
  }
}

Status EmulatedDeviceBackend::check_range(const DeviceMemory& memory, std::size_t offset,
                                          std::size_t size) const {
  for (const Allocation& allocation : allocations_) {
    if (allocation.handle == memory.handle) {
      if (offset > allocation.size || size > allocation.size - offset) {
        return out_of_range_error("emulated device backend: bytes [" + std::to_string(offset) +
                                  ", +" + std::to_string(size) + ") outside an allocation of " +
                                  std::to_string(allocation.size));
      }
      return {};
    }
  }
  return invalid_argument_error("emulated device backend: unknown device memory");
}

Status EmulatedDeviceBackend::check_queue(const DeviceQueue& queue) const {
  if (queue.valid() && std::find(queues_.begin(), queues_.end(), queue.handle) == queues_.end()) {
    return invalid_argument_error("emulated device backend: unknown queue");
  }
  return {};
}

DeviceFence EmulatedDeviceBackend::next_fence() {
  ++stats_.fences;
  return DeviceFence{next_fence_.fetch_add(1, std::memory_order_relaxed)};
}

Result<DeviceFence> EmulatedDeviceBackend::copy_to_device(const DeviceQueue& queue,
                                                          const void* source,
                                                          const DeviceMemory& target,
                                                          std::size_t offset, std::size_t size) {
  const std::scoped_lock lock(mutex_);
  FE_RETURN_IF_ERROR(check_queue(queue));
  FE_RETURN_IF_ERROR(check_range(target, offset, size));
  if (size != 0) {
    std::memcpy(address(target.handle) + offset, source, size);
  }
  ++stats_.uploads;
  stats_.upload_bytes += size;
  return next_fence();
}

Result<DeviceFence> EmulatedDeviceBackend::copy_to_host(const DeviceQueue& queue,
                                                        const DeviceMemory& source,
                                                        std::size_t offset, void* target,
                                                        std::size_t size) {
  const std::scoped_lock lock(mutex_);
  FE_RETURN_IF_ERROR(check_queue(queue));
  FE_RETURN_IF_ERROR(check_range(source, offset, size));
  if (size != 0) {
    std::memcpy(target, address(source.handle) + offset, size);
  }
  ++stats_.downloads;
  stats_.download_bytes += size;
  return next_fence();
}

Result<DeviceFence> EmulatedDeviceBackend::signal(const DeviceQueue& queue) {
  const std::scoped_lock lock(mutex_);
  FE_RETURN_IF_ERROR(check_queue(queue));
  return next_fence();
}

Status EmulatedDeviceBackend::wait(const DeviceFence& fence) {
  if (fence.handle == 0) {
    return invalid_argument_error("emulated device backend: empty fence");
  }
  const std::scoped_lock lock(mutex_);
  ++stats_.waits;  // Every emulated copy completed before its fence was returned.
  return {};
}

EmulatedDeviceStats EmulatedDeviceBackend::stats() const {
  const std::scoped_lock lock(mutex_);
  return stats_;
}

std::shared_ptr<EmulatedDeviceBackend> emulated_device_backend(
    EmulatedDeviceBackend::Options options) {
  return std::make_shared<EmulatedDeviceBackend>(options);
}

}  // namespace fe
