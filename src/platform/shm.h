// Shared memory segments for zero-copy payloads between an engine and its plugin hosts
// (C13, FE_WITH_SHM_IPC, FR-IPC-004): POSIX shared memory objects (shm_open/mmap; macOS,
// Linux) or pagefile-backed file mappings (Windows). The only place that calls those OS APIs.
//
// Naming and cleanup. A process that creates segments (the owner) names them after itself:
// POSIX "/fe<pid>_<random>_<sequence>" (at most 31 bytes, the macOS limit), Windows
// "Local\fe-<pid>-<random>-<sequence>". On POSIX a segment outlives a crashed owner until it
// is unlinked, and macOS cannot list shared memory objects, so every owner keeps a registry
// in a private (0700) directory, segment_directory(): a lock file "<prefix>.lock" it holds an
// exclusive flock() on for its lifetime, and a marker file "<prefix>_<sequence>.seg" per
// segment, written before the segment exists and removed after it was unlinked. A lock that
// can be taken belongs to an owner that ended; reap_stale_segments() then unlinks the
// segments its markers name. Windows destroys a file mapping with its last handle, so there
// is nothing to reap there.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "flowengine/status.h"

namespace fe::platform {

// A segment this process created, mapped read-write. Move-only; the destructor unmaps and
// removes it (unlink and marker on POSIX, the handle on Windows). Mappings other processes
// made stay valid until they unmap them.
class SharedSegment {
 public:
  SharedSegment() noexcept = default;
  SharedSegment(const SharedSegment&) = delete;
  SharedSegment& operator=(const SharedSegment&) = delete;
  SharedSegment(SharedSegment&& other) noexcept;
  SharedSegment& operator=(SharedSegment&& other) noexcept;
  ~SharedSegment();

  // A new segment of `size` bytes (> 0), zero-filled, accessible to the current user only.
  // Unavailable with the OS error when it cannot be created (the first call of a process
  // also reaps segments of ended owners).
  static Result<SharedSegment> create(std::size_t size);

  bool valid() const noexcept { return data_ != nullptr; }
  const std::string& name() const noexcept { return name_; }
  std::byte* data() const noexcept { return data_; }
  std::size_t size() const noexcept { return size_; }

 private:
  void release() noexcept;

  std::string name_;
  std::byte* data_ = nullptr;
  std::size_t size_ = 0;
  // Windows: the mapping handle.
  std::intptr_t handle_ = 0;
};

// Another process's segment, mapped read-only. Move-only; the destructor unmaps it.
class SharedMapping {
 public:
  SharedMapping() noexcept = default;
  SharedMapping(const SharedMapping&) = delete;
  SharedMapping& operator=(const SharedMapping&) = delete;
  SharedMapping(SharedMapping&& other) noexcept;
  SharedMapping& operator=(SharedMapping&& other) noexcept;
  ~SharedMapping();

  // Maps the first `size` bytes of segment `name` read-only. InvalidArgument for a name that
  // is not a segment name (valid_segment_name()), Unavailable when it cannot be opened or is
  // smaller than `size`.
  static Result<SharedMapping> open(const std::string& name, std::size_t size);

  const std::byte* data() const noexcept { return data_; }
  std::size_t size() const noexcept { return size_; }

 private:
  void release() noexcept;

  const std::byte* data_ = nullptr;
  std::size_t size_ = 0;
};

// Whether `name` has the form SharedSegment names have (checked before a peer's name is
// opened).
bool valid_segment_name(std::string_view name) noexcept;

// Whether segment `name` still exists (it can be opened). For tests and diagnostics.
bool segment_exists(const std::string& name) noexcept;

// The registry directory (POSIX); empty on Windows.
std::string segment_directory();

// Unlinks the segments of owners that ended without removing them (crashed or killed) and
// removes their registry files. Returns how many segments it unlinked. Never touches a live
// owner's segments.
std::size_t reap_stale_segments() noexcept;

// For a process that mapped segment `name` and lost its owner's connection: waits up to
// `timeout_ns` for the owner to end (its lock to become free), then reaps its segments.
// False when the owner is still running at the deadline (it only closed the connection).
bool reap_owner_of(const std::string& name, std::int64_t timeout_ns) noexcept;

}  // namespace fe::platform
