// Windows: QueryWorkingSetEx, whose Node field is valid only for a page in the working set,
// and VirtualAllocExNuma, which takes one preferred node (there is no strict binding).
#include <cstddef>
#include <cstdint>
#include <string>

#include "platform/numa.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// K32QueryWorkingSetEx in kernel32: no psapi.lib to link.
#ifndef PSAPI_VERSION
#define PSAPI_VERSION 2
#endif
// windows.h first: psapi.h relies on its types.
#include <windows.h>
// (keep the include order)
#include <psapi.h>

namespace fe::platform {

std::int32_t memory_numa_node(const void* address) noexcept {
  if (address == nullptr) {
    return -1;
  }
  PSAPI_WORKING_SET_EX_INFORMATION info{};
  info.VirtualAddress = const_cast<void*>(address);  // NOLINT(*-const-cast): only read
  if (QueryWorkingSetEx(GetCurrentProcess(), &info, sizeof(info)) == FALSE ||
      info.VirtualAttributes.Valid == 0) {
    return -1;
  }
  return static_cast<std::int32_t>(info.VirtualAttributes.Node);
}

bool numa_placement_api() noexcept {
  return true;
}

NumaSupport numa_support() noexcept {
  NumaSupport support;
  support.api = true;
  ULONG highest = 0;
  if (GetNumaHighestNodeNumber(&highest) == FALSE) {
    support.error = static_cast<int>(GetLastError());
  }
  return support;
}

void* numa_allocate(std::size_t size, const std::int32_t* nodes, std::size_t count, bool /*bind*/,
                    int& refused) noexcept {
  refused = 0;
  constexpr DWORD kType = MEM_RESERVE | MEM_COMMIT;
  if (count > 0) {
    // Committed pages get physical memory on first touch, from the preferred node when it has
    // free pages.
    void* memory = VirtualAllocExNuma(GetCurrentProcess(), nullptr, size, kType, PAGE_READWRITE,
                                      static_cast<DWORD>(nodes[0]));
    if (memory != nullptr) {
      return memory;
    }
    refused = static_cast<int>(GetLastError());
  }
  return VirtualAlloc(nullptr, size, kType, PAGE_READWRITE);
}

void numa_free(void* memory, std::size_t /*size*/) noexcept {
  if (memory != nullptr) {
    VirtualFree(memory, 0, MEM_RELEASE);
  }
}

std::string numa_error_text(int error) {
  return "Windows error " + std::to_string(error);
}

}  // namespace fe::platform
