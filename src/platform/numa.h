// Platform NUMA node of memory (FR-DATA-012). The only place that calls the OS memory
// placement queries: get_mempolicy on Linux, QueryWorkingSetEx on Windows. One
// implementation per platform is compiled (numa_linux.cpp, numa_windows.cpp,
// numa_generic.cpp).
#pragma once

#include <cstdint>

namespace fe::platform {

// The NUMA node of the page holding `address`, -1 when unknown: the platform has no query,
// the query is refused (a seccomp filter, a kernel without NUMA support) or, on Windows, the
// page is not resident. Linux faults an absent page in to answer, so callers query pages they
// have written. One system call; never fails.
std::int32_t memory_numa_node(const void* address) noexcept;

}  // namespace fe::platform
