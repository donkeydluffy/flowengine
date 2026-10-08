#include "flowengine/allocator.h"

#include <cstddef>

#include "internal/immortal.h"
#include "platform/aligned_alloc.h"

namespace fe {
namespace {

class PlatformAllocator final : public Allocator {
 public:
  void* allocate(std::size_t size, std::size_t alignment) noexcept override {
    return platform::aligned_allocate(size, alignment);
  }
  void deallocate(void* ptr, std::size_t /*size*/, std::size_t /*alignment*/) noexcept override {
    platform::aligned_free(ptr);
  }
};

}  // namespace

Allocator& default_allocator() noexcept {
  // Never destroyed: buffers released during static destruction may still return memory
  // through it.
  static detail::Immortal<PlatformAllocator> instance;
  return instance.get();
}

}  // namespace fe
