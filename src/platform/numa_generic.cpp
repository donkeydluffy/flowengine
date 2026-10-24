// Other platforms (macOS, iOS, Android, ...): no NUMA placement query or API is used; every
// node is unknown and placement requests degrade (flowengine/buffer.h, NumaPolicy).
#include <cstddef>
#include <cstdint>
#include <string>

#include "platform/numa.h"

namespace fe::platform {

std::int32_t memory_numa_node(const void* /*address*/) noexcept {
  return -1;
}

bool numa_placement_api() noexcept {
  return false;
}

NumaSupport numa_support() noexcept {
  NumaSupport support;
#ifdef __APPLE__
  support.missing = "macOS and iOS have no NUMA memory placement API";
#elif defined(__ANDROID__)
  support.missing =
      "NUMA memory placement is not used on Android (an app's seccomp filter may kill the "
      "process on mbind)";
#else
  support.missing = "this platform has no NUMA memory placement API in this build";
#endif
  return support;
}

void* numa_allocate(std::size_t /*size*/, const std::int32_t* /*nodes*/, std::size_t /*count*/,
                    bool /*bind*/, int& refused) noexcept {
  refused = 0;
  return nullptr;
}

void numa_free(void* /*memory*/, std::size_t /*size*/) noexcept {}

std::string numa_error_text(int error) {
  return "error " + std::to_string(error);
}

}  // namespace fe::platform
