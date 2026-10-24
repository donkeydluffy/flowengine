#include "flowengine/buffer.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

#include "flowengine/copy_stats.h"
#include "flowengine/device_backend.h"
#include "flowengine/status.h"

#include "internal/pool_core.h"

namespace fe {
namespace {

MemoryDomain domain_of(const detail::BufferBlock* block) noexcept {
  if (block == nullptr) {
    return MemoryDomain::HostHeap;
  }
#ifdef FE_WITH_SHM_IPC
  // Bytes of a peer's segment adopted into a local pool.
  if (block->external != nullptr) {
    return MemoryDomain::SharedMemory;
  }
#endif
  return block->pool->memory_domain();
}

// Whether the only reference may take the block over for writing: not for bytes another
// process shares (FE_WITH_SHM_IPC).
bool exclusive_capable(const detail::BufferBlock* block) noexcept {
#ifdef FE_WITH_SHM_IPC
  return block->external == nullptr;
#else
  static_cast<void>(block);
  return true;
#endif
}

}  // namespace

std::string_view memory_domain_name(MemoryDomain domain) noexcept {
  switch (domain) {
    case MemoryDomain::HostHeap:
      return "HostHeap";
    case MemoryDomain::HostPinned:
      return "HostPinned";
    case MemoryDomain::SharedMemory:
      return "SharedMemory";
    case MemoryDomain::MappedFile:
      return "MappedFile";
    case MemoryDomain::ExternalDevice:
      return "ExternalDevice";
    case MemoryDomain::RemoteBlob:
      return "RemoteBlob";
    case MemoryDomain::GpuDevice:
      return "GpuDevice";
  }
  return "Unknown";
}

bool host_accessible(MemoryDomain domain) noexcept {
  switch (domain) {
    case MemoryDomain::HostHeap:
    case MemoryDomain::HostPinned:
    case MemoryDomain::SharedMemory:
    case MemoryDomain::MappedFile:
      return true;
    case MemoryDomain::ExternalDevice:
    case MemoryDomain::RemoteBlob:
    case MemoryDomain::GpuDevice:
      break;
  }
  return false;
}

std::string_view numa_policy_name(NumaPolicy policy) noexcept {
  switch (policy) {
    case NumaPolicy::Any:
      return "Any";
    case NumaPolicy::FollowDomain:
      return "FollowDomain";
    case NumaPolicy::Node:
      return "Node";
  }
  return "Unknown";
}

std::string_view numa_failure_policy_name(NumaFailurePolicy policy) noexcept {
  switch (policy) {
    case NumaFailurePolicy::Fail:
      return "Fail";
    case NumaFailurePolicy::DegradeToPrefer:
      return "DegradeToPrefer";
    case NumaFailurePolicy::IgnoreWithWarning:
      return "IgnoreWithWarning";
  }
  return "Unknown";
}

std::string_view numa_binding_name(NumaBinding binding) noexcept {
  switch (binding) {
    case NumaBinding::None:
      return "None";
    case NumaBinding::Preferred:
      return "Preferred";
    case NumaBinding::Bound:
      return "Bound";
  }
  return "Unknown";
}

// ---- BufferHandle ----

BufferHandle::BufferHandle(const BufferHandle& other) noexcept : block_(other.block_) {
  if (block_ != nullptr) {
    detail::PoolCore::retain(block_);
  }
}

BufferHandle::BufferHandle(BufferHandle&& other) noexcept
    : block_(std::exchange(other.block_, nullptr)) {}

BufferHandle& BufferHandle::operator=(const BufferHandle& other) noexcept {
  if (this != &other) {
    BufferHandle copy(other);
    std::swap(block_, copy.block_);
  }
  return *this;
}

BufferHandle& BufferHandle::operator=(BufferHandle&& other) noexcept {
  if (this != &other) {
    BufferHandle moved(std::move(other));
    std::swap(block_, moved.block_);
  }
  return *this;
}

BufferHandle::~BufferHandle() {
  reset();
}

void BufferHandle::reset() noexcept {
  if (block_ != nullptr) {
    detail::PoolCore::release(std::exchange(block_, nullptr));
  }
}

const std::byte* BufferHandle::data() const noexcept {
  return block_ != nullptr ? block_->data : nullptr;
}

std::size_t BufferHandle::size() const noexcept {
  return block_ != nullptr ? block_->size.load(std::memory_order_relaxed) : 0;
}

std::size_t BufferHandle::capacity() const noexcept {
  return block_ != nullptr ? block_->capacity : 0;
}

MemoryDomain BufferHandle::memory_domain() const noexcept {
  return domain_of(block_);
}

std::uint64_t BufferHandle::buffer_id() const noexcept {
  return block_ != nullptr ? block_->id : 0;
}

std::int32_t BufferHandle::numa_node() const noexcept {
  return block_ != nullptr ? block_->numa_node : -1;
}

DeviceMemory BufferHandle::device_memory() const noexcept {
  return block_ != nullptr ? block_->device : DeviceMemory{};
}

DeviceBackend* BufferHandle::device_backend() const noexcept {
  return block_ != nullptr ? block_->pool->device_backend() : nullptr;
}

std::uint32_t BufferHandle::use_count() const noexcept {
  return block_ != nullptr ? block_->refs.load(std::memory_order_acquire) : 0;
}

// ---- WritableLease ----

WritableLease::WritableLease(WritableLease&& other) noexcept
    : block_(std::exchange(other.block_, nullptr)) {}

WritableLease& WritableLease::operator=(WritableLease&& other) noexcept {
  if (this != &other) {
    WritableLease moved(std::move(other));
    std::swap(block_, moved.block_);
  }
  return *this;
}

WritableLease::~WritableLease() {
  if (block_ != nullptr) {
    detail::PoolCore::release(std::exchange(block_, nullptr));
  }
}

Result<WritableLease> WritableLease::acquire(BufferHandle& handle, WritePolicy policy) {
  detail::BufferBlock* source = handle.block_;
  if (source == nullptr) {
    return invalid_argument_error("write access requested on an empty BufferHandle");
  }
  // The caller's handle is one of the references, so nobody else can add a reference once
  // the count is 1: the check cannot race with new sharers. The acquire load pairs with the
  // acq_rel decrement of the last other holder so its reads happen-before our writes.
  if (source->refs.load(std::memory_order_acquire) == 1 && exclusive_capable(source)) {
    handle.block_ = nullptr;
    return WritableLease(source);
  }
  if (policy == WritePolicy::RequireExclusive) {
    return failed_precondition_error("buffer " + std::to_string(source->id) +
                                     " is shared; exclusive write access denied");
  }
  detail::PoolCore* pool = source->pool;
  if (pool->device_backend() != nullptr) {
    return failed_precondition_error("buffer " + std::to_string(source->id) +
                                     " is a shared GpuDevice buffer; copy-on-write does not copy "
                                     "device memory (copy it on the node's device queue)");
  }
  const std::size_t size = source->size.load(std::memory_order_relaxed);
  FE_ASSIGN_OR_RETURN(detail::BufferBlock * copy, pool->acquire(size));
  if (size != 0) {
    std::memcpy(copy->data, source->data, size);
  }
  pool->copy_stats().record(CopyReason::CopyOnWrite, size);
  handle.reset();
  return WritableLease(copy);
}

std::byte* WritableLease::data() noexcept {
  return block_ != nullptr ? block_->data : nullptr;
}

const std::byte* WritableLease::data() const noexcept {
  return block_ != nullptr ? block_->data : nullptr;
}

std::size_t WritableLease::size() const noexcept {
  return block_ != nullptr ? block_->size.load(std::memory_order_relaxed) : 0;
}

std::size_t WritableLease::capacity() const noexcept {
  return block_ != nullptr ? block_->capacity : 0;
}

MemoryDomain WritableLease::memory_domain() const noexcept {
  return domain_of(block_);
}

std::uint64_t WritableLease::buffer_id() const noexcept {
  return block_ != nullptr ? block_->id : 0;
}

std::int32_t WritableLease::numa_node() const noexcept {
  return block_ != nullptr ? block_->numa_node : -1;
}

DeviceMemory WritableLease::device_memory() const noexcept {
  return block_ != nullptr ? block_->device : DeviceMemory{};
}

DeviceBackend* WritableLease::device_backend() const noexcept {
  return block_ != nullptr ? block_->pool->device_backend() : nullptr;
}

Status WritableLease::resize(std::size_t size) {
  if (block_ == nullptr) {
    return failed_precondition_error("resize on an empty WritableLease");
  }
  if (size > block_->capacity) {
    return out_of_range_error("resize to " + std::to_string(size) + " exceeds capacity " +
                              std::to_string(block_->capacity));
  }
  block_->size.store(size, std::memory_order_relaxed);
  return {};
}

BufferHandle WritableLease::publish() && noexcept {
  return BufferHandle(std::exchange(block_, nullptr));
}

}  // namespace fe
