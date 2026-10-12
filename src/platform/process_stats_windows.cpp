// Windows: GetProcessMemoryInfo for the working set, GetProcessHandleCount for the kernel
// handles, a Toolhelp thread snapshot for the thread count.
#include <cstdint>
#include <optional>

#include "platform/process_stats.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
// windows.h first: psapi.h and tlhelp32.h rely on its types.
#include <windows.h>
// (keep the include order)
#include <psapi.h>
#include <tlhelp32.h>

namespace fe::platform {
namespace {

std::optional<std::uint64_t> thread_count() noexcept {
  const HANDLE snapshot = CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0);
  if (snapshot == INVALID_HANDLE_VALUE) {
    return std::nullopt;
  }
  const DWORD pid = GetCurrentProcessId();
  THREADENTRY32 entry{};
  entry.dwSize = sizeof(entry);
  std::uint64_t count = 0;
  if (Thread32First(snapshot, &entry) != FALSE) {
    do {
      if (entry.th32OwnerProcessID == pid) {
        ++count;
      }
      entry.dwSize = sizeof(entry);
    } while (Thread32Next(snapshot, &entry) != FALSE);
  }
  CloseHandle(snapshot);
  return count;
}

}  // namespace

ProcessStats sample_process_stats() {
  ProcessStats stats;
  const HANDLE process = GetCurrentProcess();
  PROCESS_MEMORY_COUNTERS counters{};
  counters.cb = sizeof(counters);
  if (GetProcessMemoryInfo(process, &counters, sizeof(counters)) != FALSE) {
    stats.rss_bytes = counters.WorkingSetSize;
    stats.peak_rss_bytes = counters.PeakWorkingSetSize;
  }
  DWORD handles = 0;
  if (GetProcessHandleCount(process, &handles) != FALSE) {
    stats.open_handles = handles;
  }
  stats.threads = thread_count();
  return stats;
}

const char* handle_kind() noexcept {
  return "handles";
}

}  // namespace fe::platform
