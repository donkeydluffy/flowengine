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

#include "flowengine/device_backend.h"
#include "flowengine/hooks.h"
#include "flowengine/status.h"

namespace fe {

// Where buffer memory lives (FR-DATA-010). Moving data between incompatible domains is an
// explicit, visible transfer (FR-DATA-011, flowengine/memory_transfer.h). Pools in this release
// allocate HostHeap, SharedMemory in builds with the optional FE_WITH_SHM_IPC extension (shared
// with process plugin hosts without a copy; docs/shm-ipc-admission.md), and GpuDevice while a
// DeviceBackend is registered (flowengine/device_backend.h).
enum class MemoryDomain : std::uint8_t {
  HostHeap = 0,
  HostPinned = 1,
  SharedMemory = 2,
  MappedFile = 3,
  ExternalDevice = 4,
  RemoteBlob = 5,
  GpuDevice = 6,
};

std::string_view memory_domain_name(MemoryDomain domain) noexcept;

// Whether the bytes of buffers in `domain` are host memory that BufferHandle::data() exposes:
// HostHeap, HostPinned, SharedMemory and MappedFile. GpuDevice buffers are reached through their
// DeviceBackend instead (BufferHandle::device_memory()).
bool host_accessible(MemoryDomain domain) noexcept;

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

  // Read-only payload bytes; nullptr when empty and for GpuDevice buffers.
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
  // GpuDevice buffers: the device memory (DeviceMemory::size is capacity()) and the backend
  // that owns it, which every access to the bytes goes through. Empty / nullptr otherwise.
  DeviceMemory device_memory() const noexcept;
  DeviceBackend* device_backend() const noexcept;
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
  // follows `policy`; CopyOnWrite fails with FailedPrecondition for a GpuDevice buffer (the
  // copy would be device work: copy it on the node's queue). On success `handle` is reset; on
  // failure it is left unchanged.
  static Result<WritableLease> acquire(BufferHandle& handle, WritePolicy policy);

  bool valid() const noexcept { return block_ != nullptr; }
  explicit operator bool() const noexcept { return valid(); }

  // nullptr for GpuDevice buffers (fill them through device_backend()).
  std::byte* data() noexcept;
  const std::byte* data() const noexcept;
  std::size_t size() const noexcept;
  std::size_t capacity() const noexcept;
  MemoryDomain memory_domain() const noexcept;
  std::uint64_t buffer_id() const noexcept;
  // As BufferHandle::numa_node(), device_memory() and device_backend().
  std::int32_t numa_node() const noexcept;
  DeviceMemory device_memory() const noexcept;
  DeviceBackend* device_backend() const noexcept;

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

// NUMA placement of a pool's block memory (FR-DATA-012; PRD §12.3 Memory/NUMA Hints). The
// vocabulary follows CPU placement (flowengine/cpu.h): a request, a failure policy, and the
// Requested / Effective nodes with the reasons they differ.
//
//   Any           the default: blocks come from the pool's Allocator as before; no NUMA
//                 system call is added (D4's one node query per new block stays).
//   FollowDomain  the NUMA nodes of the CPUs the owning execution domain resolved to.
//                 LifecycleContext::numa_placement() (flowengine/node.h) fills `nodes` for
//                 the domain of the calling node (ExecutionDomainOptions::memory); a pool
//                 created outside an engine has none to follow.
//   Node          one explicit node.
//
// A pool with another policy than Any takes its blocks from the OS rather than from its
// Allocator (an allocator cannot be asked for node-local pages), page-aligned and placed
// before the first touch: Linux mbind() on an anonymous mapping, Windows VirtualAllocExNuma().
// Each new block's node is then read once (BufferHandle::numa_node()) and checked against the
// request: that query is the Effective node (FR-CPU-005's Effective, for memory).
//
// Failure policy (as CpuFailurePolicy). How blocks are placed follows it:
//   Fail               bound: Linux MPOL_BIND (pages only ever come from the nodes; the
//                      kernel OOM-kills rather than fall back), Windows the node as preferred
//                      node plus the check below (Windows has no strict binding).
//   DegradeToPrefer    preferred: Linux MPOL_PREFERRED on the first node, Windows the
//                      preferred node; the kernel falls back to other nodes under pressure.
//   IgnoreWithWarning  preferred, until the first block whose placement is refused or that
//                      lands elsewhere: the pool then stops placing (later blocks still come
//                      from the OS, unplaced).
// and decides what happens when the request cannot be honoured:
//                      at BufferPool::create()             for a new block (lazy or
//                      (no nodes to follow, a custom       preallocated): the OS refused
//                      Allocator, no placement API, the    the placement, or the block's
//                      OS refuses NUMA calls)              node is known and not requested
//   Fail               create() fails: Unimplemented       the block is released and
//                      without an API (macOS, iOS,         acquire() (create() when
//                      Android), FailedPrecondition        preallocating) fails with
//                      otherwise                           FailedPrecondition
//   DegradeToPrefer    the pool runs as Any                the block is kept and counted
//   IgnoreWithWarning  the pool runs as Any                the block is kept; placing stops
// A block whose node cannot be read (-1) is accepted unverified. Every degradation is logged
// (Warn, component "buffer_pool"; for a block, the first one) and reported in
// BufferPoolStats::numa; never silent (PRD §21.1). Linux in a container usually refuses NUMA
// calls (Docker's default seccomp profile allows them only with CAP_SYS_NICE) and a kernel
// without CONFIG_NUMA has none: both are a refusal at create(). macOS and iOS have no
// placement API; Android is treated as having none (an app's seccomp filter may kill the
// process on mbind). A pool's placement is fixed for its lifetime.
enum class NumaPolicy : std::uint8_t {
  Any = 0,
  FollowDomain = 1,
  Node = 2,
};

std::string_view numa_policy_name(NumaPolicy policy) noexcept;

enum class NumaFailurePolicy : std::uint8_t {
  Fail = 0,
  DegradeToPrefer = 1,
  IgnoreWithWarning = 2,
};

std::string_view numa_failure_policy_name(NumaFailurePolicy policy) noexcept;

// How a pool places new blocks (after the failure policy).
enum class NumaBinding : std::uint8_t {
  None = 0,
  Preferred = 1,
  Bound = 2,
};

std::string_view numa_binding_name(NumaBinding binding) noexcept;

// Highest NUMA node a request may name.
inline constexpr std::int32_t kMaxNumaNode = 1023;

struct NumaPlacement {
  NumaPolicy policy = NumaPolicy::Any;
  // Node: exactly one node. FollowDomain: the domain's nodes (any number; empty = none known).
  // Any: empty. Each in [0, kMaxNumaNode].
  std::vector<std::int32_t> nodes;
  NumaFailurePolicy on_failure = NumaFailurePolicy::Fail;
};

// Requested / Effective NUMA placement of a pool (BufferPoolStats::numa) or of an execution
// domain's memory hint (DomainMetrics::memory, flowengine/engine.h).
struct NumaMetrics {
  NumaPolicy policy = NumaPolicy::Any;
  NumaFailurePolicy on_failure = NumaFailurePolicy::Fail;
  // Requested nodes, increasing (for FollowDomain, the nodes followed).
  std::vector<std::int32_t> requested;
  // How new blocks are placed (for a domain: how its nodes' pools will place them).
  NumaBinding effective_binding = NumaBinding::None;
  // Pools other than Any: the nodes their blocks were found on, increasing; empty when no
  // block was allocated or no node could be read. Any pools and domains leave it empty (each
  // handle reports its own node).
  std::vector<std::int32_t> effective;
  // Blocks whose placement the OS refused or that were found on a node not requested.
  std::uint64_t mismatched_blocks = 0;
  // 1 when the request was degraded or ignored as a whole (at creation, or when an
  // IgnoreWithWarning pool stopped placing), else 0.
  std::uint64_t degradations = 0;
  // Why Effective differs from Requested, and every degradation.
  std::vector<std::string> reasons;
};

struct BufferPoolOptions {
  std::string name = "buffer_pool";
  std::vector<SizeClassOptions> size_classes;
  // Payload alignment in bytes (power of two, at least sizeof(void*); at most 4096 for a
  // NUMA-placed pool, whose blocks start on a page).
  std::size_t alignment = 64;
  MemoryDomain memory_domain = MemoryDomain::HostHeap;
  // HostHeap pools only (see NumaPolicy).
  NumaPlacement numa;
  RuntimeHooks hooks;
  // GpuDevice pools only: the device of the registered DeviceBackend the blocks are allocated
  // on (< DeviceInfo::device_count). Block headers still come from hooks.allocator.
  std::uint32_t device = 0;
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
  NumaMetrics numa;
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
  // Unimplemented for unsupported memory domains (GpuDevice without a registered
  // DeviceBackend), ResourceExhausted if preallocation fails, and as NumaPolicy describes for a
  // NUMA placement that cannot be honoured. A GpuDevice pool keeps the backend registered at
  // creation; its size classes must fit DeviceInfo::max_allocation.
  static Result<BufferPool> create(BufferPoolOptions options);

  bool valid() const noexcept { return core_ != nullptr; }

  // Acquires an exclusive buffer of `size` bytes for direct filling (FR-DATA-006). Fails
  // with ResourceExhausted when the size class is at max_blocks or the allocator fails,
  // with InvalidArgument when `size` exceeds the largest size class, and with
  // FailedPrecondition when a new block cannot be placed under NumaFailurePolicy::Fail.
  Result<WritableLease> acquire(std::size_t size) const;

  // GpuDevice pools: wraps memory another runtime owns (DeviceBackend::import_external()) in a
  // published buffer of external.size bytes, outside the size classes and never recycled; its
  // last release releases the import and calls external.deleter. FailedPrecondition for other
  // pools; the backend's error when it refuses the import (the deleter is then not called).
  Result<BufferHandle> import_device_memory(ExternalDeviceMemory external) const;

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
