// Linux: get_mempolicy(MPOL_F_NODE | MPOL_F_ADDR) through syscall(), so libnuma and
// <numaif.h> are not needed.
#include <cstdint>

#include "platform/numa.h"
#include <sys/syscall.h>
#include <unistd.h>

namespace fe::platform {

std::int32_t memory_numa_node(const void* address) noexcept {
#ifdef SYS_get_mempolicy
  if (address == nullptr) {
    return -1;
  }
  // <numaif.h>: MPOL_F_NODE (return a node, not a policy) | MPOL_F_ADDR (of this address).
  constexpr unsigned long kNodeOfAddress = 1U | 2U;
  int node = -1;
  // The kernel faults an absent page in to answer (an untouched anonymous page reads as the
  // zero page): callers query pages they have written. EPERM (seccomp) or ENOSYS (no
  // CONFIG_NUMA) leave the node unknown.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  const long result = syscall(SYS_get_mempolicy, &node, nullptr, 0UL, address, kNodeOfAddress);
  return result == 0 && node >= 0 ? static_cast<std::int32_t>(node) : -1;
#else
  static_cast<void>(address);
  return -1;
#endif
}

}  // namespace fe::platform
