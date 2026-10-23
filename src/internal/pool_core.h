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

#ifdef FE_WITH_SHM_IPC
#include "platform/shm.h"
#endif

namespace fe::detail {

#ifdef FE_WITH_SHM_IPC
class ExternalOwner;  // internal/shared_memory.h
#endif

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
  // NUMA node of the first payload page, read once when the block is allocated (-1 unknown).
  std::int32_t numa_node = -1;
  BufferBlock* next_free = nullptr;
  // Debug tracking: intrusive list of in-use blocks and acquisition time.
  BufferBlock* live_prev = nullptr;
  BufferBlock* live_next = nullptr;
  std::int64_t acquired_at_ns = 0;
#ifdef FE_WITH_SHM_IPC
  // Bytes of a peer's segment (adopt_external()): not pooled, never handed out as an
  // exclusive lease; its last release tells `external` instead of recycling the block.
  ExternalOwner* external = nullptr;
#endif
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

#ifdef FE_WITH_SHM_IPC
  // A block over `size` bytes at `data` that the pool does not own (adopt_external()).
  Result<BufferBlock*> adopt(const std::byte* data, std::size_t size, ExternalOwner& owner,
                             std::uint64_t key);
#endif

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
#ifdef FE_WITH_SHM_IPC
    // SharedMemory pools: the class's segment, block i at shared + i * stride.
    std::byte* shared = nullptr;
    std::size_t stride = 0;
    std::uint32_t next_index = 0;
#endif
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
#ifdef FE_WITH_SHM_IPC
  // SharedMemory pools: one segment per size class, registered for locate_shared().
  Status create_segments();
  BufferBlock* allocate_shared_block(std::uint32_t class_index) noexcept;
  void release_external(BufferBlock* block) noexcept;
  bool shared() const noexcept { return domain_ == MemoryDomain::SharedMemory; }
#endif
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
#ifdef FE_WITH_SHM_IPC
  std::vector<platform::SharedSegment> segments_;
  std::vector<std::uint32_t> segment_ids_;
#endif
};

// Whether BufferPool::create() accepts pools of `domain` in this build.
bool pool_domain_supported(MemoryDomain domain) noexcept;

}  // namespace fe::detail
