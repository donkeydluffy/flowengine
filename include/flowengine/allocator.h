// Injectable memory allocator used for buffer storage.
#pragma once

#include <cstddef>

namespace fe {

// Raw memory provider. Implementations must be thread-safe and must report failure by
// returning nullptr (never by throwing or aborting): callers turn it into a
// ResourceExhausted status.
class Allocator {
 public:
  Allocator() = default;
  virtual ~Allocator() = default;
  Allocator(const Allocator&) = delete;
  Allocator& operator=(const Allocator&) = delete;
  Allocator(Allocator&&) = delete;
  Allocator& operator=(Allocator&&) = delete;

  // Returns at least `size` bytes aligned to `alignment` (a power of two), or nullptr.
  virtual void* allocate(std::size_t size, std::size_t alignment) noexcept = 0;
  // Releases memory previously returned by allocate() with the same size and alignment.
  virtual void deallocate(void* ptr, std::size_t size, std::size_t alignment) noexcept = 0;
};

// Process-wide default allocator backed by the platform's aligned allocation. Lives for
// the whole program.
Allocator& default_allocator() noexcept;

}  // namespace fe
