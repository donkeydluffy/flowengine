// Resource usage of the calling process, for the soak and benchmark tools (tools/perf). The
// only place that calls the OS process accounting APIs: Mach task_info and libproc on macOS,
// /proc/self on Linux and Android, psapi and Toolhelp on Windows. One implementation per
// platform is compiled (process_stats_darwin.cpp, process_stats_linux.cpp,
// process_stats_windows.cpp, process_stats_generic.cpp) into the tools only, never into the
// FlowEngine libraries.
#pragma once

#include <cstdint>
#include <optional>

namespace fe::platform {

// One sample. A metric the platform cannot measure is empty (never a made-up value).
struct ProcessStats {
  // Resident set size and its high-water mark (Linux VmRSS/VmHWM, Mach resident_size /
  // resident_size_max, Windows working set / peak working set).
  std::optional<std::uint64_t> rss_bytes;
  std::optional<std::uint64_t> peak_rss_bytes;
  // Open file descriptors (POSIX) or kernel handles (Windows); see handle_kind().
  std::optional<std::uint64_t> open_handles;
  std::optional<std::uint64_t> threads;
};

ProcessStats sample_process_stats();

// What open_handles counts on this platform: "fds", "handles" or "unsupported".
const char* handle_kind() noexcept;

}  // namespace fe::platform
