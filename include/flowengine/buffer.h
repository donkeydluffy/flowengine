// Pooled, reference-counted payload buffers (FR-DATA-001/002/005/006/008/010).
//
// Ownership model:
//   BufferPool::acquire() -> WritableLease   exclusive, mutable; fill it in place (source
//                                            direct-fill path), then publish().
//   WritableLease::publish() -> BufferHandle immutable, shared; copies only bump a refcount.
//   WritableLease::acquire(handle, policy)   turn a handle back into an exclusive lease when
//                                            it is the only reference, otherwise fail or
//                                            copy-on-write, as the caller chooses.
// When the last handle or lease goes away the storage returns to its pool.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/hooks.h"
#include "flowengine/status.h"

namespace fe {

// Where buffer memory lives (FR-DATA-010). Moving data between incompatible domains is an
// explicit, visible transfer (FR-DATA-011, flowengine/memory_transfer.h). Pools in this release
// allocate HostHeap, and SharedMemory in builds with the optional FE_WITH_SHM_IPC extension (shared
// with process plugin hosts without a copy; docs/shm-ipc-admission.md).
enum class MemoryDomain : std::uint8_t {
  HostHeap = 0,
  HostPinned = 1,
  SharedMemory = 2,
  MappedFile = 3,
  ExternalDevice = 4,
  RemoteBlob = 5,
};

std::string_view memory_domain_name(MemoryDomain domain) noexcept;

namespace detail {
struct BufferBlock;
class PoolCore;
}  // namespace detail

class WritableLease;

// Shared, immutable reference to pooled buffer storage. Copying is a thread-safe refcount
// increment; the bytes are never copied. A default-constructed handle is empty.
class BufferHandle {
 public:
  BufferHandle() noexcept = default;
  BufferHandle(const BufferHandle& other) noexcept;
  BufferHandle(BufferHandle&& other) noexcept;
  BufferHandle& operator=(const BufferHandle& other) noexcept;
  BufferHandle& operator=(BufferHandle&& other) noexcept;
  ~BufferHandle();

  bool valid() const noexcept { return block_ != nullptr; }
  explicit operator bool() const noexcept { return valid(); }

  // Read-only payload bytes; nullptr when empty.
  const std::byte* data() const noexcept;
  // Logical payload size in bytes (0 when empty).
  std::size_t size() const noexcept;
  // Usable storage size in bytes (>= size()).
  std::size_t capacity() const noexcept;
  MemoryDomain memory_domain() const noexcept;
  // Diagnostic identifier of the underlying storage block, stable while the block is pooled.
  std::uint64_t buffer_id() const noexcept;
  // NUMA node of the payload memory (FR-DATA-012), -1 when unknown. The pool touches the
  // first payload page when it allocates the block and reads that page's node once (Linux
  // get_mempolicy, Windows QueryWorkingSetEx); later pages and kernel page migration are not
  // tracked. -1 on other platforms (macOS, iOS, Android), when the query is refused (a
  // seccomp filter, a kernel without NUMA support), for SharedMemory pools and for bytes
  // adopted from a peer's segment. Reading it costs no system call.
  std::int32_t numa_node() const noexcept;
  // Number of handles/leases sharing the storage. Exact when it is 1 for the caller's own
  // handle; otherwise a snapshot that may change concurrently.
  std::uint32_t use_count() const noexcept;
  bool unique() const noexcept { return use_count() == 1; }

  void reset() noexcept;

 private:
  friend class WritableLease;
  explicit BufferHandle(detail::BufferBlock* adopted) noexcept : block_(adopted) {}

  detail::BufferBlock* block_ = nullptr;
};

// What to do when write access is requested on a buffer that other holders share.
enum class WritePolicy : std::uint8_t {
  // Fail with FailedPrecondition and leave the handle untouched.
  RequireExclusive = 0,
  // Copy the payload into a new buffer from the same pool (counted in CopyStats).
  CopyOnWrite = 1,
};

// Exclusive, mutable access to one buffer. Move-only. Destroying a lease that was not
// published returns the storage to its pool.
class WritableLease {
 public:
  WritableLease() noexcept = default;
  WritableLease(const WritableLease&) = delete;
  WritableLease& operator=(const WritableLease&) = delete;
  WritableLease(WritableLease&& other) noexcept;
  WritableLease& operator=(WritableLease&& other) noexcept;
  ~WritableLease();

  // Obtains write access to the buffer referenced by `handle` (FR-DATA-005). If `handle` is
  // the only reference, the lease takes it over without copying. Otherwise the result
  // follows `policy`. On success `handle` is reset; on failure it is left unchanged.
  static Result<WritableLease> acquire(BufferHandle& handle, WritePolicy policy);

  bool valid() const noexcept { return block_ != nullptr; }
  explicit operator bool() const noexcept { return valid(); }

  std::byte* data() noexcept;
  const std::byte* data() const noexcept;
  std::size_t size() const noexcept;
  std::size_t capacity() const noexcept;
  MemoryDomain memory_domain() const noexcept;
  std::uint64_t buffer_id() const noexcept;
  // As BufferHandle::numa_node().
  std::int32_t numa_node() const noexcept;

  // Sets the logical payload size; fails with OutOfRange above capacity().
  Status resize(std::size_t size);

  // Ends write access and returns an immutable shared handle to the same storage.
  BufferHandle publish() && noexcept;

 private:
  friend class BufferPool;
  explicit WritableLease(detail::BufferBlock* adopted) noexcept : block_(adopted) {}

  detail::BufferBlock* block_ = nullptr;
};

// One size class: requests are served by the smallest class whose block_size fits.
struct SizeClassOptions {
  std::size_t block_size = 0;
  // Upper bound of blocks of this class alive at once (pooled or in use).
  std::uint32_t max_blocks = 0;
  // Blocks allocated eagerly by BufferPool::create().
  std::uint32_t preallocate = 0;
};

struct BufferPoolOptions {
  std::string name = "buffer_pool";
  std::vector<SizeClassOptions> size_classes;
  // Payload alignment in bytes (power of two, at least sizeof(void*)).
  std::size_t alignment = 64;
  MemoryDomain memory_domain = MemoryDomain::HostHeap;
  RuntimeHooks hooks;
};

struct BufferPoolStats {
  // Sum of max_blocks over all size classes.
  std::uint64_t capacity_blocks = 0;
  // Blocks currently allocated from the allocator (pooled + in use).
  std::uint64_t allocated_blocks = 0;
  std::uint64_t in_use_blocks = 0;
  std::uint64_t allocated_bytes = 0;
  std::uint64_t acquisitions = 0;
  std::uint64_t acquire_failures = 0;
};

// A buffer that is still referenced, as reported by debug tracking.
struct OutstandingBuffer {
  std::uint64_t buffer_id = 0;
  std::size_t size = 0;
  std::size_t capacity = 0;
  std::uint32_t use_count = 0;
  // Time since the buffer was acquired from the pool.
  std::int64_t held_ns = 0;
  // BufferHandle::numa_node().
  std::int32_t numa_node = -1;
};

struct BufferTrackingReport {
  // False when the library was built without FE_DEBUG_BUFFER_TRACKING; all other fields
  // are then empty.
  bool enabled = false;
  std::uint64_t acquisitions = 0;
  std::uint64_t retains = 0;
  std::uint64_t releases = 0;
  std::vector<OutstandingBuffer> outstanding;
};

// True when the library was built with FE_DEBUG_BUFFER_TRACKING.
bool buffer_tracking_enabled() noexcept;

// Bounded pool of buffers grouped into size classes. BufferPool is a shared handle:
// copies refer to the same pool. The pool's storage stays alive until the last BufferPool
// copy and the last buffer acquired from it are gone. Thread-safe.
class BufferPool {
 public:
  BufferPool() noexcept = default;
  BufferPool(const BufferPool& other) noexcept;
  BufferPool(BufferPool&& other) noexcept;
  BufferPool& operator=(const BufferPool& other) noexcept;
  BufferPool& operator=(BufferPool&& other) noexcept;
  ~BufferPool();

  // Validates options and creates the pool. Fails with InvalidArgument for bad options,
  // Unimplemented for unsupported memory domains, ResourceExhausted if preallocation fails.
  static Result<BufferPool> create(BufferPoolOptions options);

  bool valid() const noexcept { return core_ != nullptr; }

  // Acquires an exclusive buffer of `size` bytes for direct filling (FR-DATA-006). Fails
  // with ResourceExhausted when the size class is at max_blocks or the allocator fails,
  // and with InvalidArgument when `size` exceeds the largest size class.
  Result<WritableLease> acquire(std::size_t size) const;

  BufferPoolStats stats() const;
  // Outstanding buffers and reference activity; empty unless buffer_tracking_enabled().
  BufferTrackingReport tracking_report() const;

  const std::string& name() const noexcept;
  MemoryDomain memory_domain() const noexcept;
  // Copy counter that copies into this pool record to (global_copy_stats() if invalid).
  CopyStats& copy_stats() const noexcept;

 private:
  explicit BufferPool(detail::PoolCore* adopted) noexcept : core_(adopted) {}

  detail::PoolCore* core_ = nullptr;
};

}  // namespace fe
