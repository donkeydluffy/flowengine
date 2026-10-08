#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <new>
#include <string>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/copy_stats.h"
#include "flowengine/log.h"
#include "flowengine/status.h"

#include "internal/fixed_text.h"
#include "internal/pool_core.h"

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

Status validate(BufferPoolOptions& options) {
  if (options.memory_domain != MemoryDomain::HostHeap) {
    return {StatusCode::Unimplemented, "buffer pool memory domain '" +
                                           std::string(memory_domain_name(options.memory_domain)) +
                                           "' is not supported; only HostHeap"};
  }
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

}  // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): private, single call site.
PoolCore::PoolCore(BufferPoolOptions options, std::size_t alignment, std::size_t header_size)
    : name_(std::move(options.name)),
      domain_(options.memory_domain),
      allocator_(&options.hooks.allocator_or_default()),
      log_sink_(&options.hooks.log_sink_or_default()),
      copy_stats_(&options.hooks.copy_stats_or_default()),
      alignment_(alignment),
      header_size_(header_size) {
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
}

Result<PoolCore*> PoolCore::create(BufferPoolOptions options) {
  FE_RETURN_IF_ERROR(validate(options));
  const std::size_t alignment = std::max(options.alignment, alignof(BufferBlock));
  const std::size_t header_size = round_up(sizeof(BufferBlock), alignment);
  const std::size_t largest = options.size_classes.back().block_size;
  if (largest > SIZE_MAX - header_size) {
    return invalid_argument_error("size class block_size too large");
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
  auto* core = new (memory) PoolCore(std::move(options), alignment, header_size);

  for (std::uint32_t index = 0; index < preallocate.size(); ++index) {
    for (std::uint32_t n = 0; n < preallocate[index]; ++n) {
      BufferBlock* block = core->allocate_block(index);
      if (block == nullptr) {
        Status error =
            resource_exhausted_error("cannot preallocate buffers for pool '" + core->name_ + "'");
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

BufferBlock* PoolCore::allocate_block(std::uint32_t class_index) noexcept {
  std::size_t block_size = 0;
  {
    const std::scoped_lock lock(mutex_);
    SizeClass& size_class = classes_[class_index];
    if (size_class.allocated >= size_class.max_blocks) {
      return nullptr;
    }
    ++size_class.allocated;  // Reserve the slot; the allocator runs without the lock.
    block_size = size_class.block_size;
  }
  const std::size_t bytes = allocation_size(block_size);
  void* memory = allocator_->allocate(bytes, alignment_);
  const std::scoped_lock lock(mutex_);
  if (memory == nullptr) {
    --classes_[class_index].allocated;
    return nullptr;
  }
  allocated_bytes_ += bytes;
  auto* block = new (memory) BufferBlock();
  block->size_class = class_index;
  block->capacity = block_size;
  block->data = static_cast<std::byte*>(memory) + header_size_;
  block->pool = this;
  block->id = next_block_id_.fetch_add(1, std::memory_order_relaxed);
  return block;
}

void PoolCore::free_block(BufferBlock* block) noexcept {
  const std::size_t bytes = allocation_size(block->capacity);
  block->~BufferBlock();
  allocator_->deallocate(block, bytes, alignment_);
}

Result<BufferBlock*> PoolCore::acquire(std::size_t size) {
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
  if (block == nullptr) {
    block = allocate_block(class_index);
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
