// macOS and iOS: Mach task_info for the resident size and thread count, libproc for the
// open file descriptors (macOS only: the iOS SDK has no libproc, so descriptors are reported
// as unsupported there).
#include <cstdint>
#include <vector>

#include "platform/process_stats.h"
#include <mach/mach.h>
#include <unistd.h>

#if __has_include(<libproc.h>)
#include <libproc.h>
#define FE_HAVE_LIBPROC 1
#endif

namespace fe::platform {
namespace {

std::optional<std::uint64_t> thread_count() noexcept {
  thread_act_array_t threads = nullptr;
  mach_msg_type_number_t count = 0;
  if (task_threads(mach_task_self(), &threads, &count) != KERN_SUCCESS) {
    return std::nullopt;
  }
  // The call hands out a send right per thread and the array itself.
  for (mach_msg_type_number_t i = 0; i < count; ++i) {
    mach_port_deallocate(mach_task_self(), threads[i]);
  }
  vm_deallocate(mach_task_self(), reinterpret_cast<vm_address_t>(threads),  // NOLINT
                sizeof(thread_act_t) * count);
  return count;
}

std::optional<std::uint64_t> open_fds() {
#ifdef FE_HAVE_LIBPROC
  const pid_t pid = getpid();
  // The first call returns the buffer size needed for the current table; the table may grow
  // between the calls, so a little headroom is kept.
  const int needed = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, nullptr, 0);
  if (needed <= 0) {
    return std::nullopt;
  }
  std::vector<proc_fdinfo> fds((static_cast<std::size_t>(needed) / sizeof(proc_fdinfo)) + 16);
  const int bytes = proc_pidinfo(pid, PROC_PIDLISTFDS, 0, fds.data(),
                                 static_cast<int>(fds.size() * sizeof(proc_fdinfo)));
  if (bytes < 0) {
    return std::nullopt;
  }
  return static_cast<std::uint64_t>(bytes) / sizeof(proc_fdinfo);
#else
  return std::nullopt;
#endif
}

}  // namespace

ProcessStats sample_process_stats() {
  ProcessStats stats;
  mach_task_basic_info_data_t info{};
  mach_msg_type_number_t count = MACH_TASK_BASIC_INFO_COUNT;
  if (task_info(mach_task_self(), MACH_TASK_BASIC_INFO,
                reinterpret_cast<task_info_t>(&info),  // NOLINT: Mach out-parameter idiom
                &count) == KERN_SUCCESS) {
    stats.rss_bytes = info.resident_size;
    stats.peak_rss_bytes = info.resident_size_max;
  }
  stats.threads = thread_count();
  stats.open_handles = open_fds();
  return stats;
}

const char* handle_kind() noexcept {
#ifdef FE_HAVE_LIBPROC
  return "fds";
#else
  return "unsupported";
#endif
}

}  // namespace fe::platform
