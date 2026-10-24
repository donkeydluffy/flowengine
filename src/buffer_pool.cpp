#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <new>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/allocator.h"
#include "flowengine/buffer.h"
#include "flowengine/copy_stats.h"
#include "flowengine/device_backend.h"
#include "flowengine/log.h"
#include "flowengine/status.h"

#include "internal/fixed_text.h"
#include "internal/pool_core.h"
#include "platform/numa.h"
#ifdef FE_WITH_SHM_IPC
#include "internal/shared_memory.h"
#include "platform/shm.h"
#endif

namespace fe {
namespace detail {
namespace {

std::int64_t now_ns() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

constexpr bool is_power_of_two(std::size_t value) noexcept {
  return value != 0 && (value & (value - 1)) == 0;
}

constexpr std::size_t round_up(std::size_t value, std::size_t alignment) noexcept {
  return (value + alignment - 1) & ~(alignment - 1);
}

// The largest payload alignment of a NUMA-placed pool: its blocks start on a page boundary.
constexpr std::size_t kMaxNumaAlignment = 4096;

#ifdef FE_WITH_SHM_IPC
// The largest payload alignment of a SharedMemory pool: segments start on a page boundary.
constexpr std::size_t kMaxSharedAlignment = 4096;

// An adoption in progress on this thread (adopt_external()): BufferPool::acquire() then
// wraps these bytes instead of taking a pooled block.
struct Adoption {
  const std::byte* data = nullptr;
  std::size_t size = 0;
  ExternalOwner* owner = nullptr;
  std::uint64_t key = 0;
};
thread_local const Adoption* t_adoption = nullptr;  // NOLINT(*-avoid-non-const-global-variables)

bool host_supported(MemoryDomain domain) noexcept {
  return domain == MemoryDomain::HostHeap || domain == MemoryDomain::SharedMemory;
}
#else
bool host_supported(MemoryDomain domain) noexcept {
  return domain == MemoryDomain::HostHeap;
}
#endif

// GpuDevice pools: the registered backend, checked against the options.
Result<std::shared_ptr<DeviceBackend>> device_backend_for(const BufferPoolOptions& options) {
  std::shared_ptr<DeviceBackend> backend = registered_device_backend();
  if (backend == nullptr) {
    return Status(StatusCode::Unimplemented,
                  "buffer pool '" + options.name +
                      "': memory domain 'GpuDevice' needs a registered DeviceBackend (none is "
                      "registered)");
  }
  const DeviceInfo info = backend->info();
  if (options.device >= info.device_count) {
    return invalid_argument_error("buffer pool '" + options.name + "': device " +
                                  std::to_string(options.device) + " does not exist (" + info.name +
                                  " has " + std::to_string(info.device_count) + ")");
  }
  if (info.max_allocation != 0 && options.size_classes.back().block_size > info.max_allocation) {
    return invalid_argument_error("buffer pool '" + options.name + "': block size " +
                                  std::to_string(options.size_classes.back().block_size) +
                                  " exceeds the device's largest allocation (" +
                                  std::to_string(info.max_allocation) + ")");
  }
  return backend;
}

Status validate(BufferPoolOptions& options) {
  FE_RETURN_IF_ERROR(normalize_numa_placement(options.numa, "pool '" + options.name + "'"));
  if (options.numa.policy != NumaPolicy::Any) {
    if (options.memory_domain != MemoryDomain::HostHeap) {
      return invalid_argument_error("pool '" + options.name +
                                    "': only HostHeap pools can be placed on NUMA nodes");
    }
    if (options.alignment > kMaxNumaAlignment) {
      return invalid_argument_error("a NUMA-placed pool's alignment must be at most " +
                                    std::to_string(kMaxNumaAlignment));
    }
  }
  if (options.memory_domain != MemoryDomain::GpuDevice && !host_supported(options.memory_domain)) {
    return {StatusCode::Unimplemented, "buffer pool memory domain '" +
                                           std::string(memory_domain_name(options.memory_domain)) +
                                           "' is not supported; only HostHeap"
#ifdef FE_WITH_SHM_IPC
                                           ", SharedMemory"
#endif
                                           " and GpuDevice (with a DeviceBackend)"};
  }
#ifdef FE_WITH_SHM_IPC
  if (options.memory_domain == MemoryDomain::SharedMemory &&
      options.alignment > kMaxSharedAlignment) {
    return invalid_argument_error("a SharedMemory pool's alignment must be at most " +
                                  std::to_string(kMaxSharedAlignment));
  }
#endif
  if (!is_power_of_two(options.alignment) || options.alignment < sizeof(void*)) {
    return invalid_argument_error("buffer pool alignment must be a power of two >= " +
                                  std::to_string(sizeof(void*)));
  }
  if (options.size_classes.empty()) {
    return invalid_argument_error("buffer pool needs at least one size class");
  }
  std::sort(options.size_classes.begin(), options.size_classes.end(),
            [](const SizeClassOptions& a, const SizeClassOptions& b) {
              return a.block_size < b.block_size;
            });
  for (std::size_t i = 0; i < options.size_classes.size(); ++i) {
    const SizeClassOptions& size_class = options.size_classes[i];
    if (size_class.block_size == 0 || size_class.max_blocks == 0) {
      return invalid_argument_error("size class block_size and max_blocks must be > 0");
    }
    if (size_class.preallocate > size_class.max_blocks) {
      return invalid_argument_error("size class preallocate exceeds max_blocks");
    }
    if (i > 0 && options.size_classes[i - 1].block_size == size_class.block_size) {
      return invalid_argument_error("duplicate size class block_size " +
                                    std::to_string(size_class.block_size));
    }
  }
  return {};
}

void warn(LogSink& log, std::string_view message) noexcept {
  LogRecord record;
  record.level = LogLevel::Warn;
  record.component = "buffer_pool";
  record.message = message;
  log.write(record);
}

std::string numa_subject(const BufferPoolOptions& options) {
  return "NUMA placement of pool '" + options.name + "' (" +
         std::string(numa_policy_name(options.numa.policy)) + ", node(s) " +
         numa_nodes_text(options.numa.nodes) + ")";
}

// The pool's NUMA state, or the error of a request that cannot be honoured under Fail.
Result<PoolNuma> plan_numa(const BufferPoolOptions& options) {
  PoolNuma state;
  state.request = options.numa;
  if (options.numa.policy == NumaPolicy::Any) {
    return state;
  }
  bool platform_gap = false;
  std::string problem = numa_problem(options.numa.nodes, platform_gap);
  if (problem.empty() && &options.hooks.allocator_or_default() != &default_allocator()) {
    problem = "the pool has a custom Allocator, which cannot place memory on NUMA nodes";
  }
  if (problem.empty()) {
    state.binding = numa_binding(options.numa.on_failure);
    state.os_blocks = true;
    return state;
  }
  const std::string what = numa_subject(options) + " cannot be honoured: " + problem;
  switch (options.numa.on_failure) {
    case NumaFailurePolicy::Fail:
      return Status(platform_gap ? StatusCode::Unimplemented : StatusCode::FailedPrecondition,
                    what);
    case NumaFailurePolicy::DegradeToPrefer:
      state.reason = what + "; degraded to Any (DegradeToPrefer)";
      break;
    case NumaFailurePolicy::IgnoreWithWarning:
      state.reason = what + "; ignored, running Any (IgnoreWithWarning)";
      break;
  }
  state.degradations = 1;
  warn(options.hooks.log_sink_or_default(), state.reason);
  return state;
}

}  // namespace

bool pool_domain_supported(MemoryDomain domain) noexcept {
  return host_supported(domain) ||
         (domain == MemoryDomain::GpuDevice && registered_device_backend() != nullptr);
}

Status normalize_numa_placement(NumaPlacement& placement, std::string_view subject) {
  std::vector<std::int32_t>& nodes = placement.nodes;
  for (const std::int32_t node : nodes) {
    if (node < 0 || node > kMaxNumaNode) {
      return invalid_argument_error(std::string(subject) + ": NUMA node " + std::to_string(node) +
                                    " is outside [0, " + std::to_string(kMaxNumaNode) + "]");
    }
  }
  std::sort(nodes.begin(), nodes.end());
  nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());
  if (placement.policy == NumaPolicy::Any && !nodes.empty()) {
    return invalid_argument_error(std::string(subject) + ": NUMA policy Any takes no nodes");
  }
  if (placement.policy == NumaPolicy::Node && nodes.size() != 1) {
    return invalid_argument_error(std::string(subject) +
                                  ": NUMA policy Node needs exactly one node");
  }
  return {};
}

std::string numa_problem(const std::vector<std::int32_t>& nodes, bool& platform_gap) {
  const platform::NumaSupport support = platform::numa_support();
  platform_gap = !support.api;
  if (!support.api) {
    return support.missing;
  }
  if (nodes.empty()) {
    return "there is no NUMA node to follow (no execution domain, or its CPUs have no known "
           "NUMA node)";
  }
  if (support.error != 0) {
    return "the OS refuses NUMA memory policy calls here: get_mempolicy failed with " +
           platform::numa_error_text(support.error);
  }
  return {};
}

NumaBinding numa_binding(NumaFailurePolicy policy) noexcept {
  return policy == NumaFailurePolicy::Fail ? NumaBinding::Bound : NumaBinding::Preferred;
}

std::string numa_nodes_text(const std::vector<std::int32_t>& nodes) {
  if (nodes.empty()) {
    return "none";
  }
  std::string text;
  for (const std::int32_t node : nodes) {
    text += (text.empty() ? "" : ",") + std::to_string(node);
  }
  return text;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): private, single call site.
PoolCore::PoolCore(BufferPoolOptions options, std::size_t alignment, std::size_t header_size,
                   PoolNuma numa)
    : name_(std::move(options.name)),
      domain_(options.memory_domain),
      allocator_(&options.hooks.allocator_or_default()),
      log_sink_(&options.hooks.log_sink_or_default()),
      copy_stats_(&options.hooks.copy_stats_or_default()),
      alignment_(alignment),
      header_size_(header_size),
      numa_(std::move(numa)),
      device_(options.device) {
  classes_.reserve(options.size_classes.size());
  for (const SizeClassOptions& size_class : options.size_classes) {
    SizeClass entry;
    entry.block_size = size_class.block_size;
    entry.max_blocks = size_class.max_blocks;
    classes_.push_back(entry);
  }
}

PoolCore::~PoolCore() {
  for (SizeClass& size_class : classes_) {
    while (size_class.free_list != nullptr) {
      BufferBlock* block = size_class.free_list;
      size_class.free_list = block->next_free;
      free_block(block);
    }
  }
#ifdef FE_WITH_SHM_IPC
  // Unregistered before the segments are unmapped and removed (member destruction).
  for (const std::uint32_t id : segment_ids_) {
    unregister_segment(id);
  }
#endif
}

Result<PoolCore*> PoolCore::create(BufferPoolOptions options) {
  FE_RETURN_IF_ERROR(validate(options));
  const std::size_t alignment = std::max(options.alignment, alignof(BufferBlock));
  const std::size_t header_size = round_up(sizeof(BufferBlock), alignment);
  const std::size_t largest = options.size_classes.back().block_size;
  if (largest > SIZE_MAX - header_size) {
    return invalid_argument_error("size class block_size too large");
  }
  FE_ASSIGN_OR_RETURN(PoolNuma numa, plan_numa(options));
  std::shared_ptr<DeviceBackend> backend;
  if (options.memory_domain == MemoryDomain::GpuDevice) {
    FE_ASSIGN_OR_RETURN(backend, device_backend_for(options));
  }

  Allocator& allocator = options.hooks.allocator_or_default();
  // Non-const pointee: placement new below constructs into it.
  void* memory =  // NOLINT(misc-const-correctness)
      allocator.allocate(sizeof(PoolCore), alignof(PoolCore));
  if (memory == nullptr) {
    return resource_exhausted_error("cannot allocate buffer pool '" + options.name + "'");
  }
  std::vector<std::uint32_t> preallocate;
  preallocate.reserve(options.size_classes.size());
  for (const SizeClassOptions& size_class : options.size_classes) {
    preallocate.push_back(size_class.preallocate);
  }
  auto* core = new (memory) PoolCore(std::move(options), alignment, header_size, std::move(numa));
  core->device_backend_ = std::move(backend);
#ifdef FE_WITH_SHM_IPC
  if (core->shared()) {
    const Status segments = core->create_segments();
    if (!segments.ok()) {
      core->release_facade();
      return segments;
    }
  }
#endif

  for (std::uint32_t index = 0; index < preallocate.size(); ++index) {
    for (std::uint32_t n = 0; n < preallocate[index]; ++n) {
      bool numa_refused = false;
      BufferBlock* block = core->allocate_block(index, numa_refused);
      if (block == nullptr) {
        Status error = numa_refused
                           ? failed_precondition_error(core->numa_failure_text())
                           : resource_exhausted_error("cannot preallocate buffers for pool '" +
                                                      core->name_ + "'");
        core->release_facade();
        return error;
      }
      const std::scoped_lock lock(core->mutex_);
      block->next_free = core->classes_[index].free_list;
      core->classes_[index].free_list = block;
    }
  }
  return core;
}

BufferBlock* PoolCore::allocate_block(std::uint32_t class_index, bool& numa_refused) noexcept {
  numa_refused = false;
#ifdef FE_WITH_SHM_IPC
  if (shared()) {
    return allocate_shared_block(class_index);
  }
#endif
  if (on_device()) {
    return allocate_device_block(class_index);
  }
  std::size_t block_size = 0;
  NumaBinding binding = NumaBinding::None;
  {
    const std::scoped_lock lock(mutex_);
    SizeClass& size_class = classes_[class_index];
    if (size_class.allocated >= size_class.max_blocks) {
      return nullptr;
    }
    ++size_class.allocated;  // Reserve the slot; the allocator runs without the lock.
    block_size = size_class.block_size;
    binding = numa_.binding;
  }
  const std::size_t bytes = allocation_size(block_size);
  int refused = 0;
  // NUMA-placed pools: placed before the header and the payload are first written.
  void* memory =
      !numa_.os_blocks
          ? allocator_->allocate(bytes, alignment_)
          : platform::numa_allocate(bytes, numa_.request.nodes.data(),
                                    binding == NumaBinding::None ? 0 : numa_.request.nodes.size(),
                                    binding == NumaBinding::Bound, refused);
  if (memory == nullptr) {
    const std::scoped_lock lock(mutex_);
    --classes_[class_index].allocated;
    return nullptr;
  }
  auto* block = new (memory) BufferBlock();
  block->size_class = class_index;
  block->capacity = block_size;
  block->data = static_cast<std::byte*>(memory) + header_size_;
  block->pool = this;
  block->id = next_block_id_.fetch_add(1, std::memory_order_relaxed);
  // First touch of the first payload page (FR-DATA-012): a page never written has no node
  // yet. Queried once per block, outside the lock; a reused block costs nothing.
  *static_cast<volatile std::byte*>(block->data) = std::byte{0};
  block->numa_node = platform::memory_numa_node(block->data);
  if (numa_.os_blocks && !check_numa_block(block, binding, refused)) {
    block->~BufferBlock();
    platform::numa_free(memory, bytes);
    const std::scoped_lock lock(mutex_);
    --classes_[class_index].allocated;
    numa_refused = true;
    return nullptr;
  }
  const std::scoped_lock lock(mutex_);
  allocated_bytes_ += bytes;
  return block;
}

bool PoolCore::check_numa_block(const BufferBlock* block, NumaBinding binding,
                                int refused) noexcept {
  const std::int32_t node = block->numa_node;
  const std::vector<std::int32_t>& nodes = numa_.request.nodes;
  const bool off_node = node >= 0 && !std::binary_search(nodes.begin(), nodes.end(), node);
  const bool mismatch = binding != NumaBinding::None && (refused != 0 || off_node);
  const NumaFailurePolicy policy = numa_.request.on_failure;
  bool first = false;
  bool stopped = false;
  {
    const std::scoped_lock lock(mutex_);
    if (mismatch) {
      first = numa_.mismatched_blocks == 0;
      ++numa_.mismatched_blocks;
      numa_.last_refusal = refused;
      numa_.last_off_node = refused != 0 ? -1 : node;
      if (policy == NumaFailurePolicy::Fail) {
        return false;
      }
      if (policy == NumaFailurePolicy::IgnoreWithWarning && numa_.binding != NumaBinding::None) {
        numa_.binding = NumaBinding::None;
        ++numa_.degradations;
        stopped = true;
      }
    }
    if (node >= 0 && node <= kMaxNumaNode) {
      numa_.effective[static_cast<std::size_t>(node)] = true;
    }
  }
  if (first || stopped) {
    FixedText<256> text;
    text.append("pool '").append(name_).append("': a block was not placed on its NUMA node(s): ");
    if (refused != 0) {
      text.append("the OS refused the placement (error ")
          .append(static_cast<std::uint64_t>(refused))
          .append(")");
    } else {
      text.append("found on node ").append(static_cast<std::uint64_t>(node));
    }
    text.append(stopped ? "; placement stopped, running Any (IgnoreWithWarning)"
                        : "; kept (DegradeToPrefer)");
    warn(*log_sink_, text.view());
  }
  return true;
}

std::string PoolCore::numa_failure_text() const {
  int refused = 0;
  std::int32_t node = -1;
  {
    const std::scoped_lock lock(mutex_);
    refused = numa_.last_refusal;
    node = numa_.last_off_node;
  }
  std::string text = "NUMA placement of pool '" + name_ + "' on node(s) " +
                     numa_nodes_text(numa_.request.nodes) + " failed: ";
  return text +
         (refused != 0 ? "the OS refused it: " + platform::numa_error_text(refused)
                       : "a new block was found on node " + std::to_string(node)) +
         " (NumaFailurePolicy Fail)";
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
BufferBlock* PoolCore::allocate_device_block(std::uint32_t class_index) noexcept {
  std::size_t block_size = 0;
  {
    const std::scoped_lock lock(mutex_);
    SizeClass& size_class = classes_[class_index];
    if (size_class.allocated >= size_class.max_blocks) {
      return nullptr;
    }
    ++size_class.allocated;  // Reserve the slot; the allocations run without the lock.
    block_size = size_class.block_size;
  }
  // Non-const pointee: placement new below constructs into it.
  void* memory =  // NOLINT(misc-const-correctness)
      allocator_->allocate(sizeof(BufferBlock), alignof(BufferBlock));
  Result<DeviceMemory> device = memory != nullptr
                                    ? device_backend_->allocate(device_, block_size)
                                    : Result<DeviceMemory>(resource_exhausted_error("header"));
  if (!device.ok() || !device->valid()) {
    if (memory != nullptr) {
      allocator_->deallocate(memory, sizeof(BufferBlock), alignof(BufferBlock));
    }
    const std::scoped_lock lock(mutex_);
    --classes_[class_index].allocated;
    return nullptr;
  }
  auto* block = new (memory) BufferBlock();
  block->size_class = class_index;
  block->capacity = block_size;
  block->device = *device;
  block->pool = this;
  block->id = next_block_id_.fetch_add(1, std::memory_order_relaxed);
  const std::scoped_lock lock(mutex_);
  allocated_bytes_ += block_size;
  return block;
}

Result<BufferBlock*> PoolCore::import_device(ExternalDeviceMemory external) {
  if (!on_device()) {
    return failed_precondition_error("pool '" + name_ + "' is not a GpuDevice pool; only those " +
                                     "import device memory");
  }
  // Non-const pointee: placement new below constructs into it.
  void* memory =  // NOLINT(misc-const-correctness)
      allocator_->allocate(sizeof(BufferBlock), alignof(BufferBlock));
  auto* deleter = memory != nullptr ? new (std::nothrow)
                                          std::function<void()>(std::move(external.deleter))
                                    : nullptr;
  if (deleter == nullptr) {
    if (memory != nullptr) {
      allocator_->deallocate(memory, sizeof(BufferBlock), alignof(BufferBlock));
    }
    return resource_exhausted_error("cannot allocate a buffer header in pool '" + name_ + "'");
  }
  Result<DeviceMemory> device = device_backend_->import_external(external);
  if (!device.ok() || !device->valid()) {
    delete deleter;
    allocator_->deallocate(memory, sizeof(BufferBlock), alignof(BufferBlock));
    return device.ok() ? internal_error("the device backend imported no memory") : device.status();
  }
  auto* block = new (memory) BufferBlock();
  block->capacity = external.size;
  block->size.store(external.size, std::memory_order_relaxed);
  block->device = *device;
  block->device_import = deleter;
  block->pool = this;
  block->id = next_block_id_.fetch_add(1, std::memory_order_relaxed);
  block->refs.store(1, std::memory_order_relaxed);
  if constexpr (kBufferTracking) {
    const std::scoped_lock lock(mutex_);
    block->acquired_at_ns = now_ns();
    block->live_next = live_head_;
    if (live_head_ != nullptr) {
      live_head_->live_prev = block;
    }
    live_head_ = block;
  }
  add_ref();  // Every imported block keeps the pool alive, as an in-use one does.
  return block;
}

// NOLINTNEXTLINE(bugprone-exception-escape): the deleter must not throw (no exceptions).
void PoolCore::release_import(BufferBlock* block) noexcept {
  if constexpr (kBufferTracking) {
    const std::scoped_lock lock(mutex_);
    if (block->live_prev != nullptr) {
      block->live_prev->live_next = block->live_next;
    } else {
      live_head_ = block->live_next;
    }
    if (block->live_next != nullptr) {
      block->live_next->live_prev = block->live_prev;
    }
  }
  const std::function<void()>* deleter = block->device_import;
  device_backend_->deallocate(block->device);
  block->~BufferBlock();
  allocator_->deallocate(block, sizeof(BufferBlock), alignof(BufferBlock));
  if (*deleter) {
    (*deleter)();
  }
  delete deleter;
  release_ref();
}

void PoolCore::free_block(BufferBlock* block) noexcept {
  if (on_device()) {
    device_backend_->deallocate(block->device);
    block->~BufferBlock();
    allocator_->deallocate(block, sizeof(BufferBlock), alignof(BufferBlock));
    return;
  }
#ifdef FE_WITH_SHM_IPC
  if (shared()) {
    // The payload bytes belong to the class's segment; only the header was allocated.
    block->~BufferBlock();
    allocator_->deallocate(block, sizeof(BufferBlock), alignof(BufferBlock));
    return;
  }
#endif
  const std::size_t bytes = allocation_size(block->capacity);
  block->~BufferBlock();
  if (numa_.os_blocks) {
    platform::numa_free(block, bytes);
    return;
  }
  allocator_->deallocate(block, bytes, alignment_);
}

Result<BufferBlock*> PoolCore::acquire(std::size_t size) {
#ifdef FE_WITH_SHM_IPC
  if (t_adoption != nullptr) {
    const Adoption& adoption = *t_adoption;
    return adopt(adoption.data, adoption.size, *adoption.owner, adoption.key);
  }
#endif
  std::uint32_t class_index = 0;
  while (class_index < classes_.size() && classes_[class_index].block_size < size) {
    ++class_index;
  }
  if (class_index == classes_.size()) {
    const std::scoped_lock lock(mutex_);
    ++acquire_failures_;
    return invalid_argument_error("buffer size " + std::to_string(size) +
                                  " exceeds the largest size class of pool '" + name_ + "'");
  }

  BufferBlock* block = nullptr;
  {
    const std::scoped_lock lock(mutex_);
    SizeClass& size_class = classes_[class_index];
    if (size_class.free_list != nullptr) {
      block = size_class.free_list;
      size_class.free_list = block->next_free;
      block->next_free = nullptr;
    }
  }
  bool numa_refused = false;
  if (block == nullptr) {
    block = allocate_block(class_index, numa_refused);
  }
  if (numa_refused) {
    std::string text = numa_failure_text();
    const std::scoped_lock lock(mutex_);
    ++acquire_failures_;
    return failed_precondition_error(std::move(text));
  }

  const std::scoped_lock lock(mutex_);
  if (block == nullptr) {
    ++acquire_failures_;
    const SizeClass& size_class = classes_[class_index];
    return resource_exhausted_error(
        "pool '" + name_ + "' size class " + std::to_string(size_class.block_size) +
        " exhausted (max_blocks " + std::to_string(size_class.max_blocks) + ")");
  }
  ++classes_[class_index].in_use;
  ++acquisitions_;
  block->size.store(size, std::memory_order_relaxed);
  block->refs.store(1, std::memory_order_relaxed);
  if constexpr (kBufferTracking) {
    block->acquired_at_ns = now_ns();
    block->live_prev = nullptr;
    block->live_next = live_head_;
    if (live_head_ != nullptr) {
      live_head_->live_prev = block;
    }
    live_head_ = block;
  }
  add_ref();  // Every in-use block keeps the pool alive.
  return block;
}

void PoolCore::retain(BufferBlock* block) noexcept {
  block->refs.fetch_add(1, std::memory_order_relaxed);
  if constexpr (kBufferTracking) {
    block->pool->retains_.fetch_add(1, std::memory_order_relaxed);
  }
}

void PoolCore::release(BufferBlock* block) noexcept {
  PoolCore* pool = block->pool;
  if constexpr (kBufferTracking) {
    pool->releases_.fetch_add(1, std::memory_order_relaxed);
  }
  // acq_rel: the final release must observe every write made through other references
  // before the block is reused.
  if (block->refs.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    pool->recycle(block);
  }
}

void PoolCore::recycle(BufferBlock* block) noexcept {
  if (block->device_import != nullptr) {
    release_import(block);
    return;
  }
#ifdef FE_WITH_SHM_IPC
  if (block->external != nullptr) {
    release_external(block);
    return;
  }
#endif
  {
    const std::scoped_lock lock(mutex_);
    SizeClass& size_class = classes_[block->size_class];
    --size_class.in_use;
    if constexpr (kBufferTracking) {
      if (block->live_prev != nullptr) {
        block->live_prev->live_next = block->live_next;
      } else {
        live_head_ = block->live_next;
      }
      if (block->live_next != nullptr) {
        block->live_next->live_prev = block->live_prev;
      }
      block->live_prev = nullptr;
      block->live_next = nullptr;
    }
    block->size.store(0, std::memory_order_relaxed);
    block->next_free = size_class.free_list;
    size_class.free_list = block;
  }
  release_ref();
}

#ifdef FE_WITH_SHM_IPC
Status PoolCore::create_segments() {
  segments_.reserve(classes_.size());
  segment_ids_.reserve(classes_.size());
  for (SizeClass& size_class : classes_) {
    size_class.stride = round_up(size_class.block_size, alignment_);
    if (size_class.stride > SIZE_MAX / size_class.max_blocks) {
      return invalid_argument_error("SharedMemory pool '" + name_ + "' is too large");
    }
    FE_ASSIGN_OR_RETURN(platform::SharedSegment segment,
                        platform::SharedSegment::create(size_class.stride * size_class.max_blocks));
    size_class.shared = segment.data();
    segment_ids_.push_back(register_segment(segment.data(), segment.size(), segment.name()));
    segments_.push_back(std::move(segment));
  }
  return {};
}

BufferBlock* PoolCore::allocate_shared_block(std::uint32_t class_index) noexcept {
  // The header first: a slot of the segment, once taken, is never given back (blocks live
  // until the pool ends), so a failed header allocation must not cost one.
  // Non-const pointee: placement new below constructs into it.
  void* memory =  // NOLINT(misc-const-correctness)
      allocator_->allocate(sizeof(BufferBlock), alignof(BufferBlock));
  if (memory == nullptr) {
    return nullptr;
  }
  const std::scoped_lock lock(mutex_);
  SizeClass& size_class = classes_[class_index];
  if (size_class.allocated >= size_class.max_blocks) {
    allocator_->deallocate(memory, sizeof(BufferBlock), alignof(BufferBlock));
    return nullptr;
  }
  ++size_class.allocated;
  allocated_bytes_ += size_class.stride;
  auto* block = new (memory) BufferBlock();
  block->size_class = class_index;
  block->capacity = size_class.block_size;
  block->data = size_class.shared + (size_class.stride * size_class.next_index++);
  block->pool = this;
  block->id = next_block_id_.fetch_add(1, std::memory_order_relaxed);
  return block;
}

Result<BufferBlock*> PoolCore::adopt(const std::byte* data, std::size_t size, ExternalOwner& owner,
                                     std::uint64_t key) {
  // Non-const pointee: placement new below constructs into it.
  void* memory =  // NOLINT(misc-const-correctness)
      allocator_->allocate(sizeof(BufferBlock), alignof(BufferBlock));
  if (memory == nullptr) {
    return resource_exhausted_error("cannot allocate a buffer header in pool '" + name_ + "'");
  }
  auto* block = new (memory) BufferBlock();
  block->capacity = size;
  block->size.store(size, std::memory_order_relaxed);
  // Never written through: an adopted block is never handed out as an exclusive lease.
  block->data = const_cast<std::byte*>(data);  // NOLINT(*-const-cast)
  block->pool = this;
  block->id = key;
  block->external = &owner;
  block->refs.store(1, std::memory_order_relaxed);
  if constexpr (kBufferTracking) {
    const std::scoped_lock lock(mutex_);
    block->acquired_at_ns = now_ns();
    block->live_next = live_head_;
    if (live_head_ != nullptr) {
      live_head_->live_prev = block;
    }
    live_head_ = block;
  }
  add_ref();  // Every adopted block keeps the pool alive, as an in-use one does.
  return block;
}

void PoolCore::release_external(BufferBlock* block) noexcept {
  if constexpr (kBufferTracking) {
    const std::scoped_lock lock(mutex_);
    if (block->live_prev != nullptr) {
      block->live_prev->live_next = block->live_next;
    } else {
      live_head_ = block->live_next;
    }
    if (block->live_next != nullptr) {
      block->live_next->live_prev = block->live_prev;
    }
  }
  ExternalOwner* owner = block->external;
  const std::uint64_t key = block->id;
  block->~BufferBlock();
  allocator_->deallocate(block, sizeof(BufferBlock), alignof(BufferBlock));
  owner->released(key);
  release_ref();
}

Result<BufferHandle> adopt_external(const BufferPool& pool, const std::byte* data, std::size_t size,
                                    ExternalOwner& owner, std::uint64_t key) {
  const Adoption adoption{data, size, &owner, key};
  t_adoption = &adoption;
  Result<WritableLease> lease = pool.acquire(size);
  t_adoption = nullptr;
  if (!lease.ok()) {
    return lease.status();
  }
  return std::move(lease).value().publish();
}
#endif

void PoolCore::add_ref() noexcept {
  refs_.fetch_add(1, std::memory_order_relaxed);
}

void PoolCore::release_ref() noexcept {
  if (refs_.fetch_sub(1, std::memory_order_acq_rel) == 1) {
    Allocator* allocator = allocator_;
    this->~PoolCore();
    allocator->deallocate(this, sizeof(PoolCore), alignof(PoolCore));
  }
}

void PoolCore::add_facade() noexcept {
  facades_.fetch_add(1, std::memory_order_relaxed);
  add_ref();
}

void PoolCore::release_facade() noexcept {
  if (facades_.fetch_sub(1, std::memory_order_acq_rel) == 1 && kBufferTracking) {
    report_leaks();
  }
  release_ref();
}

void PoolCore::report_leaks() const noexcept {
  // Runs from destructors: no allocation, no exceptions. Reports at most kMaxReported
  // buffers in detail.
  constexpr std::size_t kMaxReported = 8;
  std::array<OutstandingBuffer, kMaxReported> reported{};
  std::size_t total = 0;
  const std::int64_t now = now_ns();
  {
    const std::scoped_lock lock(mutex_);
    for (const BufferBlock* block = live_head_; block != nullptr; block = block->live_next) {
      if (total < kMaxReported) {
        OutstandingBuffer& entry = reported[total];
        entry.buffer_id = block->id;
        entry.size = block->size.load(std::memory_order_relaxed);
        entry.use_count = block->refs.load(std::memory_order_relaxed);
        entry.held_ns = now - block->acquired_at_ns;
      }
      ++total;
    }
  }
  if (total == 0) {
    return;
  }
  FixedText<1024> text;
  text.append("pool '").append(name_).append("' released with ").append(total);
  text.append(" outstanding buffer(s):");
  for (std::size_t i = 0; i < total && i < kMaxReported; ++i) {
    const OutstandingBuffer& entry = reported[i];
    text.append(" [id=").append(entry.buffer_id).append(" size=").append(entry.size);
    text.append(" refs=").append(entry.use_count).append(" held_ms=");
    text.append(static_cast<std::uint64_t>(entry.held_ns / 1'000'000)).append("]");
  }
  LogRecord record;
  record.level = LogLevel::Warn;
  record.component = "buffer_pool";
  record.message = text.view();
  record.code = StatusCode::FailedPrecondition;
  log_sink_->write(record);
}

BufferPoolStats PoolCore::stats() const {
  BufferPoolStats result;
  const std::scoped_lock lock(mutex_);
  for (const SizeClass& size_class : classes_) {
    result.capacity_blocks += size_class.max_blocks;
    result.allocated_blocks += size_class.allocated;
    result.in_use_blocks += size_class.in_use;
  }
  result.allocated_bytes = allocated_bytes_;
  result.acquisitions = acquisitions_;
  result.acquire_failures = acquire_failures_;
  NumaMetrics& numa = result.numa;
  numa.policy = numa_.request.policy;
  numa.on_failure = numa_.request.on_failure;
  numa.requested = numa_.request.nodes;
  numa.effective_binding = numa_.binding;
  for (std::size_t node = 0; node < numa_.effective.size(); ++node) {
    if (numa_.effective.test(node)) {
      numa.effective.push_back(static_cast<std::int32_t>(node));
    }
  }
  numa.mismatched_blocks = numa_.mismatched_blocks;
  numa.degradations = numa_.degradations;
  if (!numa_.reason.empty()) {
    numa.reasons.push_back(numa_.reason);
  }
  if (numa_.mismatched_blocks != 0) {
    numa.reasons.push_back(
        std::to_string(numa_.mismatched_blocks) + " block(s) not placed on node(s) " +
        numa_nodes_text(numa_.request.nodes) + ", the last one " +
        (numa_.last_refusal != 0
             ? "refused by the OS: " + platform::numa_error_text(numa_.last_refusal)
             : "found on node " + std::to_string(numa_.last_off_node)) +
        (numa_.binding == NumaBinding::None &&
                 numa_.request.on_failure == NumaFailurePolicy::IgnoreWithWarning
             ? "; placement stopped (IgnoreWithWarning)"
             : ""));
  }
  return result;
}

BufferTrackingReport PoolCore::tracking_report() const {
  BufferTrackingReport report;
  if constexpr (!kBufferTracking) {
    return report;
  }
  report.enabled = true;
  report.retains = retains_.load(std::memory_order_relaxed);
  report.releases = releases_.load(std::memory_order_relaxed);
  const std::int64_t now = now_ns();
  const std::scoped_lock lock(mutex_);
  report.acquisitions = acquisitions_;
  for (const BufferBlock* block = live_head_; block != nullptr; block = block->live_next) {
    OutstandingBuffer entry;
    entry.buffer_id = block->id;
    entry.size = block->size.load(std::memory_order_relaxed);
    entry.capacity = block->capacity;
    entry.use_count = block->refs.load(std::memory_order_relaxed);
    entry.held_ns = now - block->acquired_at_ns;
    entry.numa_node = block->numa_node;
    report.outstanding.push_back(entry);
  }
  return report;
}

}  // namespace detail

// ---- BufferPool facade ----

BufferPool::BufferPool(const BufferPool& other) noexcept : core_(other.core_) {
  if (core_ != nullptr) {
    core_->add_facade();
  }
}

BufferPool::BufferPool(BufferPool&& other) noexcept : core_(std::exchange(other.core_, nullptr)) {}

BufferPool& BufferPool::operator=(const BufferPool& other) noexcept {
  if (this != &other) {
    BufferPool copy(other);
    std::swap(core_, copy.core_);
  }
  return *this;
}

BufferPool& BufferPool::operator=(BufferPool&& other) noexcept {
  if (this != &other) {
    BufferPool moved(std::move(other));
    std::swap(core_, moved.core_);
  }
  return *this;
}

BufferPool::~BufferPool() {
  if (core_ != nullptr) {
    core_->release_facade();
  }
}

Result<BufferPool> BufferPool::create(BufferPoolOptions options) {
  FE_ASSIGN_OR_RETURN(detail::PoolCore * core, detail::PoolCore::create(std::move(options)));
  return BufferPool(core);
}

Result<WritableLease> BufferPool::acquire(std::size_t size) const {
  if (core_ == nullptr) {
    return failed_precondition_error("acquire on an empty BufferPool");
  }
  FE_ASSIGN_OR_RETURN(detail::BufferBlock * block, core_->acquire(size));
  return WritableLease(block);
}

Result<BufferHandle> BufferPool::import_device_memory(ExternalDeviceMemory external) const {
  if (core_ == nullptr) {
    return failed_precondition_error("import_device_memory on an empty BufferPool");
  }
  FE_ASSIGN_OR_RETURN(detail::BufferBlock * block, core_->import_device(std::move(external)));
  return WritableLease(block).publish();
}

BufferPoolStats BufferPool::stats() const {
  return core_ != nullptr ? core_->stats() : BufferPoolStats{};
}

BufferTrackingReport BufferPool::tracking_report() const {
  return core_ != nullptr ? core_->tracking_report() : BufferTrackingReport{};
}

const std::string& BufferPool::name() const noexcept {
  static const std::string kEmpty;
  return core_ != nullptr ? core_->name() : kEmpty;
}

MemoryDomain BufferPool::memory_domain() const noexcept {
  return core_ != nullptr ? core_->memory_domain() : MemoryDomain::HostHeap;
}

CopyStats& BufferPool::copy_stats() const noexcept {
  return core_ != nullptr ? core_->copy_stats() : global_copy_stats();
}

bool buffer_tracking_enabled() noexcept {
  return detail::kBufferTracking;
}

}  // namespace fe
