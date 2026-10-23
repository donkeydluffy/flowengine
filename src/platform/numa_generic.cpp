// Other platforms (macOS, iOS, Android, ...): no NUMA placement query is used; every node is
// unknown.
#include <cstdint>

#include "platform/numa.h"

namespace fe::platform {

std::int32_t memory_numa_node(const void* /*address*/) noexcept {
  return -1;
}

}  // namespace fe::platform
