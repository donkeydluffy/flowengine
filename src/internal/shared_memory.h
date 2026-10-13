// Shared memory payloads inside fe_core (C13, FE_WITH_SHM_IPC; defined only in builds with
// the option). Two sides:
//
// Owner. A BufferPool created with MemoryDomain::SharedMemory keeps the payload bytes of
// each size class in one shared memory segment (platform/shm.h; block headers stay in
// private memory, so a peer that maps the segment never sees reference counts or pointers).
// Its segments are registered process-wide: locate_shared() tells where a payload lies, so
// the process plugin protocol can send a reference instead of the bytes.
//
// Borrower. adopt_external() wraps bytes of a peer's segment (mapped read-only) as a
// BufferHandle of a local pool: it reports MemoryDomain::SharedMemory, its buffer_id() is
// the caller's key, it is never handed out as an exclusive WritableLease (the peer shares
// it; WritePolicy::CopyOnWrite copies it into the pool, RequireExclusive fails), and when its
// last reference goes the owner object hears about it (to tell the peer).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/status.h"

namespace fe::detail {

// Where the bytes of a view lie in a segment of this process (offsets from its start).
struct SharedLocation {
  // Process-unique segment ID (never 0, never reused).
  std::uint32_t segment = 0;
  // First byte of the view's buffer (BufferHandle::data()): identifies the buffer.
  std::uint64_t block = 0;
  // First byte of the view.
  std::uint64_t offset = 0;
};

// True when `view` lies in a segment of a SharedMemory pool of this process.
bool locate_shared(const BufferView& view, SharedLocation& location);

struct SharedSegmentInfo {
  std::string name;
  std::uint64_t size = 0;
};

// The segment with ID `id`, while its pool lives.
bool shared_segment(std::uint32_t id, SharedSegmentInfo& info);

// Registers a segment of a SharedMemory pool (PoolCore); returns its ID.
std::uint32_t register_segment(const std::byte* base, std::size_t size, const std::string& name);
void unregister_segment(std::uint32_t id) noexcept;
// How many segments were unregistered so far: a peer that attached some may check which ended.
std::uint64_t retired_segments() noexcept;

// Told when the last reference to an adopted buffer goes. Called from the thread that
// released it, inside noexcept destructors: must not block for long.
class ExternalOwner {
 public:
  ExternalOwner() = default;
  ExternalOwner(const ExternalOwner&) = delete;
  ExternalOwner& operator=(const ExternalOwner&) = delete;
  ExternalOwner(ExternalOwner&&) = delete;
  ExternalOwner& operator=(ExternalOwner&&) = delete;

  virtual void released(std::uint64_t key) noexcept = 0;

 protected:
  ~ExternalOwner() = default;
};

// A handle on the `size` bytes at `data`, which `pool` does not own (see above). `owner`
// must stay alive until it heard released(key). ResourceExhausted when no block header can
// be allocated.
Result<BufferHandle> adopt_external(const BufferPool& pool, const std::byte* data, std::size_t size,
                                    ExternalOwner& owner, std::uint64_t key);

}  // namespace fe::detail
