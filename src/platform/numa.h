// Platform NUMA node of memory (FR-DATA-012) and NUMA placement of new memory (D5). The only
// place that calls the OS memory placement APIs: get_mempolicy / mbind on Linux,
// QueryWorkingSetEx / VirtualAllocExNuma on Windows. One implementation per platform is
// compiled (numa_linux.cpp, numa_windows.cpp, numa_generic.cpp).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>

namespace fe::platform {

// The NUMA node of the page holding `address`, -1 when unknown: the platform has no query,
// the query is refused (a seccomp filter, a kernel without NUMA support) or, on Windows, the
// page is not resident. Linux faults an absent page in to answer, so callers query pages they
// have written. One system call; never fails.
std::int32_t memory_numa_node(const void* address) noexcept;

struct NumaSupport {
  // The platform has a placement API (Linux, Windows).
  bool api = false;
  // With an API: 0 when the OS accepts NUMA calls here, else the error of a probe (errno,
  // GetLastError()). ENOSYS: a Linux kernel without CONFIG_NUMA; EPERM: a seccomp filter.
  int error = 0;
  // Without an API: what the platform is missing, for messages.
  const char* missing = "";
};

// Whether this build has a placement API (NumaSupport::api), without any system call.
bool numa_placement_api() noexcept;

// Whether NUMA placement can work in this process. Linux probes get_mempolicy once (the first
// call); other platforms make no system call.
NumaSupport numa_support() noexcept;

// `size` bytes of page-aligned memory straight from the OS, not yet touched, with a placement
// request on `nodes` (`count` > 0, increasing): `bind` restricts the pages to those nodes,
// otherwise the first node is preferred (Windows can only prefer one node). `count` = 0 asks
// for no placement. Returns nullptr when the OS has no memory. A refused request leaves the
// memory unplaced and sets `refused` to the OS error (0 when the request was applied).
// Only on platforms with an API (numa_support().api).
void* numa_allocate(std::size_t size, const std::int32_t* nodes, std::size_t count, bool bind,
                    int& refused) noexcept;
// Releases memory of numa_allocate() of the same `size`.
void numa_free(void* memory, std::size_t size) noexcept;

// "EINVAL (Invalid argument)", "Windows error 87": an error of numa_support() or
// numa_allocate().
std::string numa_error_text(int error);

}  // namespace fe::platform
