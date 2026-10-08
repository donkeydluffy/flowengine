// Platform aligned allocation. The only place that calls OS/CRT-specific allocators.
#pragma once

#include <cstddef>

namespace fe::platform {

// Returns `size` bytes aligned to `alignment` (power of two, multiple of sizeof(void*)),
// or nullptr on failure. Never throws.
void* aligned_allocate(std::size_t size, std::size_t alignment) noexcept;
void aligned_free(void* ptr) noexcept;

}  // namespace fe::platform
