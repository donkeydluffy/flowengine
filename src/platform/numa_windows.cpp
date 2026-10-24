// Windows: QueryWorkingSetEx; its Node field is valid only for a page in the working set.
#include <cstdint>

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

}  // namespace fe::platform
