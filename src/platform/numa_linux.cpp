// Linux: get_mempolicy(MPOL_F_NODE | MPOL_F_ADDR) and mbind() through syscall(), so libnuma
// and <numaif.h> are not needed.
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>

#include "platform/numa.h"
#include <sys/mman.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace fe::platform {
namespace {

#if defined(SYS_get_mempolicy) && defined(SYS_mbind)
// <numaif.h> modes.
constexpr int kMpolPreferred = 1;
constexpr int kMpolBind = 2;
// Node mask of mbind(): one bit per node up to kMaxNumaNode (1023), the largest MAX_NUMNODES.
constexpr std::size_t kMaskBits = 1024;
constexpr std::size_t kWordBits = sizeof(unsigned long) * 8;  // NOLINT(google-runtime-int)

int probe() noexcept {
  int mode = 0;
  // The calling thread's policy: answers on any NUMA kernel that lets the process ask.
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  const long result = syscall(SYS_get_mempolicy, &mode, nullptr, 0UL, nullptr, 0UL);
  return result == 0 ? 0 : errno;
}
#endif

}  // namespace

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

bool numa_placement_api() noexcept {
#if defined(SYS_get_mempolicy) && defined(SYS_mbind)
  return true;
#else
  return false;
#endif
}

NumaSupport numa_support() noexcept {
  NumaSupport support;
#if defined(SYS_get_mempolicy) && defined(SYS_mbind)
  support.api = true;
  static const int kProbe = probe();
  support.error = kProbe;
#else
  support.missing = "this Linux build has no mbind system call";
#endif
  return support;
}

void* numa_allocate(std::size_t size, const std::int32_t* nodes, std::size_t count, bool bind,
                    int& refused) noexcept {
  refused = 0;
  void* memory = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  if (memory == MAP_FAILED) {
    return nullptr;
  }
#if defined(SYS_get_mempolicy) && defined(SYS_mbind)
  if (count == 0) {
    return memory;
  }
  std::array<unsigned long, kMaskBits / kWordBits> mask{};  // NOLINT(google-runtime-int)
  for (std::size_t i = 0; i < count; ++i) {
    const auto node = static_cast<std::size_t>(nodes[i]);
    if (node < kMaskBits) {
      mask.at(node / kWordBits) |= 1UL << (node % kWordBits);
    }
  }
  // The kernel reads maxnode - 1 bits (mm/mempolicy.c get_nodes()). MPOL_PREFERRED uses the
  // mask's first node. Untouched pages: the policy applies when they are first faulted in.
  const int mode = bind ? kMpolBind : kMpolPreferred;
  const unsigned long max_node = kMaskBits + 1;  // NOLINT(google-runtime-int)
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg)
  const long result = syscall(SYS_mbind, memory, size, mode, mask.data(), max_node, 0U);
  if (result != 0) {
    refused = errno;
  }
#else
  static_cast<void>(nodes);
  static_cast<void>(count);
  static_cast<void>(bind);
#endif
  return memory;
}

void numa_free(void* memory, std::size_t size) noexcept {
  if (memory != nullptr) {
    munmap(memory, size);
  }
}

std::string numa_error_text(int error) {
  const char* name = nullptr;
  switch (error) {
    case EPERM:
      name = "EPERM";
      break;
    case ENOSYS:
      name = "ENOSYS";
      break;
    case EINVAL:
      name = "EINVAL";
      break;
    case ENOMEM:
      name = "ENOMEM";
      break;
    case EFAULT:
      name = "EFAULT";
      break;
    default:
      break;
  }
  // Copied at once; a concurrent strerror() could only garble this diagnostic text.
  const std::string text = std::strerror(error);  // NOLINT(concurrency-mt-unsafe)
  return (name != nullptr ? std::string(name) : "errno " + std::to_string(error)) + " (" + text +
         ")";
}

}  // namespace fe::platform
