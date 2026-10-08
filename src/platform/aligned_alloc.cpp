#include "platform/aligned_alloc.h"

#include <cstddef>

#ifdef _WIN32
#include <malloc.h>
#else
#include <cstdlib>
#endif

namespace fe::platform {

void* aligned_allocate(std::size_t size, std::size_t alignment) noexcept {
  if (size == 0) {
    size = 1;
  }
#ifdef _WIN32
  return _aligned_malloc(size, alignment);
#else
  void* ptr = nullptr;
  if (posix_memalign(&ptr, alignment, size) != 0) {
    return nullptr;
  }
  return ptr;
#endif
}

void aligned_free(void* ptr) noexcept {
#ifdef _WIN32
  _aligned_free(ptr);
#else
  std::free(ptr);  // NOLINT(cppcoreguidelines-no-malloc): pairs with posix_memalign
#endif
}

}  // namespace fe::platform
