// Internal buffer pool state shared by BufferPool, BufferHandle and WritableLease.
#pragma once

#include <atomic>
#include <bitset>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/device_backend.h"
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
  // GpuDevice pools: the block's device memory (`data` stays null). Imported memory
  // (BufferPool::import_device_memory()) is not pooled: `device_import` holds the deleter its
  // last release calls instead of recycling the block.
  DeviceMemory device;
  std::function<void()>* device_import = nullptr;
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

// NUMA placement of the pool's blocks (flowengine/buffer.h, NumaPolicy). Fixed at create(),
// except that an IgnoreWithWarning pool may stop placing (`binding` -> None).
struct PoolNuma {
  NumaPlacement request;
  // Applied to new blocks; guarded by the pool's mutex, as the counters below.
  NumaBinding binding = NumaBinding::None;
  // Blocks come from platform::numa_allocate() instead of the Allocator.
  bool os_blocks = false;
  // The create-time degradation, if any.
  std::string reason;
  std::uint64_t degradations = 0;
  std::uint64_t mismatched_blocks = 0;
  // The last refused placement (OS error) or the last block found off the request (its
  // node), for reasons.
  int last_refusal = 0;
  std::int32_t last_off_node = -1;
  // Nodes the placed blocks were found on (kMaxNumaNode + 1 bits).
  std::bitset<static_cast<std::size_t>(kMaxNumaNode) + 1> effective;
};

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

  // GpuDevice pools: a block over imported device memory (BufferPool::import_device_memory()).
  Result<BufferBlock*> import_device(ExternalDeviceMemory external);
  DeviceBackend* device_backend() const noexcept { return device_backend_.get(); }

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
  PoolCore(BufferPoolOptions options, std::size_t alignment, std::size_t header_size,
           PoolNuma numa);
  ~PoolCore();

  void add_ref() noexcept;
  void release_ref() noexcept;
  void recycle(BufferBlock* block) noexcept;
  // nullptr when the class is full, the allocator fails or (`numa_refused` set) a NUMA Fail
  // pool cannot place the block.
  BufferBlock* allocate_block(std::uint32_t class_index, bool& numa_refused) noexcept;
  // A placed block's node against the request (outside the lock); false when a Fail pool
  // must not keep it.
  bool check_numa_block(const BufferBlock* block, NumaBinding binding, int refused) noexcept;
  std::string numa_failure_text() const;
  // GpuDevice pools: a header from the allocator over device memory from the backend.
  BufferBlock* allocate_device_block(std::uint32_t class_index) noexcept;
  void release_import(BufferBlock* block) noexcept;
  bool on_device() const noexcept { return device_backend_ != nullptr; }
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
  PoolNuma numa_;
  // GpuDevice pools: the backend registered at create() and the device blocks come from.
  std::shared_ptr<DeviceBackend> device_backend_;
  std::uint32_t device_ = 0;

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

// Whether BufferPool::create() accepts pools of `domain` in this build (GpuDevice: while a
// DeviceBackend is registered).
bool pool_domain_supported(MemoryDomain domain) noexcept;

// NUMA requests, shared by pools and execution domains (ExecutionDomainOptions::memory).
// InvalidArgument when `placement` breaks NumaPlacement's rules (`subject` names its owner);
// sorts its nodes and removes duplicates.
Status normalize_numa_placement(NumaPlacement& placement, std::string_view subject);
// Why a request for `nodes` cannot be honoured in this process, empty when it can.
// `platform_gap` is set when the platform has no placement API.
std::string numa_problem(const std::vector<std::int32_t>& nodes, bool& platform_gap);
// How blocks are placed under `policy` when the request can be honoured.
NumaBinding numa_binding(NumaFailurePolicy policy) noexcept;
// "0,2", "none".
std::string numa_nodes_text(const std::vector<std::int32_t>& nodes);

}  // namespace fe::detail
