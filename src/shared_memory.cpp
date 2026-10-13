// The process-wide registry of SharedMemory pool segments (internal/shared_memory.h; built
// with FE_WITH_SHM_IPC only). adopt_external() is in buffer_pool.cpp, next to the pool.
#include "internal/shared_memory.h"

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <mutex>
#include <string>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"

#include "internal/immortal.h"

namespace fe::detail {
namespace {

struct Segment {
  std::uint32_t id = 0;
  std::uintptr_t base = 0;
  std::size_t size = 0;
  std::string name;
};

struct Registry {
  std::mutex mutex;
  std::uint32_t next = 1;
  // By base address, and the base address by ID.
  std::map<std::uintptr_t, Segment> by_base;
  std::map<std::uint32_t, std::uintptr_t> by_id;
  std::atomic<std::uint64_t> retired{0};
};

Registry& registry() noexcept {
  // Never destroyed: pools may be released during static destruction.
  static Immortal<Registry> instance;
  return instance.get();
}

std::uintptr_t address(const std::byte* pointer) noexcept {
  return reinterpret_cast<std::uintptr_t>(pointer);  // NOLINT(*-reinterpret-cast)
}

}  // namespace

std::uint32_t register_segment(const std::byte* base, std::size_t size, const std::string& name) {
  Registry& all = registry();
  const std::scoped_lock lock(all.mutex);
  const std::uint32_t id = all.next++;
  all.by_base[address(base)] = Segment{id, address(base), size, name};
  all.by_id[id] = address(base);
  return id;
}

void unregister_segment(std::uint32_t id) noexcept {
  Registry& all = registry();
  const std::scoped_lock lock(all.mutex);
  const auto it = all.by_id.find(id);
  if (it != all.by_id.end()) {
    all.by_base.erase(it->second);
    all.by_id.erase(it);
    all.retired.fetch_add(1);
  }
}

std::uint64_t retired_segments() noexcept {
  return registry().retired.load();
}

bool locate_shared(const BufferView& view, SharedLocation& location) {
  const BufferHandle& buffer = view.buffer();
  if (!buffer.valid() || buffer.memory_domain() != MemoryDomain::SharedMemory) {
    return false;
  }
  const std::uintptr_t block = address(buffer.data());
  const std::uintptr_t first = address(view.data());
  Registry& all = registry();
  const std::scoped_lock lock(all.mutex);
  auto it = all.by_base.upper_bound(block);
  if (it == all.by_base.begin()) {
    return false;
  }
  it = std::prev(it);
  const Segment& segment = it->second;
  // Buffers of borrowed segments (adopt_external()) are not registered: they miss here.
  if (block >= segment.base + segment.size || first < block ||
      first - segment.base > segment.size ||
      view.length() > segment.size - (first - segment.base)) {
    return false;
  }
  location.segment = segment.id;
  location.block = block - segment.base;
  location.offset = first - segment.base;
  return true;
}

bool shared_segment(std::uint32_t id, SharedSegmentInfo& info) {
  Registry& all = registry();
  const std::scoped_lock lock(all.mutex);
  const auto it = all.by_id.find(id);
  if (it == all.by_id.end()) {
    return false;
  }
  const Segment& segment = all.by_base.at(it->second);
  info.name = segment.name;
  info.size = segment.size;
  return true;
}

}  // namespace fe::detail
