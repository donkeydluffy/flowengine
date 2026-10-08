// Internal buffer pool state shared by BufferPool, BufferHandle and WritableLease.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/hooks.h"
#include "flowengine/status.h"

namespace fe::detail {

// Header placed at the start of every pooled allocation; the payload follows it at
// `data`. Fields other than `refs` and `size` are owned by the pool and changed only under
// its mutex or while the block is exclusively held. `size` is atomic (relaxed) because a
// lease may resize while debug tracking reads it from another thread.
struct BufferBlock {
  std::atomic<std::uint32_t> refs{0};
  std::uint32_t size_class = 0;
  std::size_t capacity = 0;
  std::atomic<std::size_t> size{0};
  std::byte* data = nullptr;
  PoolCore* pool = nullptr;
  std::uint64_t id = 0;
  BufferBlock* next_free = nullptr;
  // Debug tracking: intrusive list of in-use blocks and acquisition time.
  BufferBlock* live_prev = nullptr;
  BufferBlock* live_next = nullptr;
  std::int64_t acquired_at_ns = 0;
};

inline constexpr bool kBufferTracking =
#ifdef FE_DEBUG_BUFFER_TRACKING
    true;
#else
    false;
#endif

class PoolCore {
 public:
  PoolCore(const PoolCore&) = delete;
  PoolCore& operator=(const PoolCore&) = delete;
  PoolCore(PoolCore&&) = delete;
  PoolCore& operator=(PoolCore&&) = delete;

  // Returns a core with one facade reference.
  static Result<PoolCore*> create(BufferPoolOptions options);

  void add_facade() noexcept;
  void release_facade() noexcept;

  // Returns an exclusively held block (refs == 1) whose logical size is `size`.
  Result<BufferBlock*> acquire(std::size_t size);

  // Buffer reference counting used by BufferHandle/WritableLease.
  static void retain(BufferBlock* block) noexcept;
  static void release(BufferBlock* block) noexcept;

  BufferPoolStats stats() const;
  BufferTrackingReport tracking_report() const;

  const std::string& name() const noexcept { return name_; }
  MemoryDomain memory_domain() const noexcept { return domain_; }
  CopyStats& copy_stats() const noexcept { return *copy_stats_; }

 private:
  struct SizeClass {
    std::size_t block_size = 0;
    std::uint32_t max_blocks = 0;
    std::uint32_t allocated = 0;
    std::uint32_t in_use = 0;
    BufferBlock* free_list = nullptr;
  };

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): private, single call site.
  PoolCore(BufferPoolOptions options, std::size_t alignment, std::size_t header_size);
  ~PoolCore();

  void add_ref() noexcept;
  void release_ref() noexcept;
  void recycle(BufferBlock* block) noexcept;
  BufferBlock* allocate_block(std::uint32_t class_index) noexcept;
  void free_block(BufferBlock* block) noexcept;
  void report_leaks() const noexcept;
  std::size_t allocation_size(std::size_t block_size) const noexcept {
    return header_size_ + block_size;
  }

  std::string name_;
  MemoryDomain domain_;
  Allocator* allocator_;
  LogSink* log_sink_;
  CopyStats* copy_stats_;
  std::size_t alignment_;
  std::size_t header_size_;

  std::atomic<std::uint32_t> refs_{1};
  std::atomic<std::uint32_t> facades_{1};
  std::atomic<std::uint64_t> next_block_id_{1};
  std::atomic<std::uint64_t> retains_{0};
  std::atomic<std::uint64_t> releases_{0};

  mutable std::mutex mutex_;
  std::vector<SizeClass> classes_;  // sorted by block_size; guarded by mutex_
  std::uint64_t acquisitions_ = 0;  // guarded by mutex_
  std::uint64_t acquire_failures_ = 0;
  std::uint64_t allocated_bytes_ = 0;
  BufferBlock* live_head_ = nullptr;
};

}  // namespace fe::detail
