// Other POSIX platforms (macOS, iOS, Android): no cgroups, so processes and CPU bandwidth
// limits are unsupported. Windows has neither file: its Job Object applies the processes
// limit (process_windows.cpp).
#include <cstdint>
#include <string>

#include "platform/cgroup.h"
#include "platform/process.h"

namespace fe::platform {

LimitCgroup make_limit_cgroup(const ProcessLimits& limits, LimitReport& report) {
#ifdef __APPLE__
  const std::string platform = "macOS";
#else
  const std::string platform = "this platform";
#endif
  if (limits.processes != 0) {
    report.unsupported.push_back("processes limit: " + platform +
                                 " has no per-process limit (RLIMIT_NPROC counts every process "
                                 "of the user)");
  }
  if (limits.cpu_millicores != 0) {
    report.unsupported.push_back("cpu bandwidth limit: " + platform +
                                 " has no CPU bandwidth limit for a process");
  }
  return {};
}

void join_limit_cgroup(LimitCgroup& /*group*/, std::int64_t /*pid*/, LimitReport& /*report*/) {}

void kill_limit_cgroup(const std::string& /*path*/) noexcept {}

void remove_limit_cgroup(std::string& path) noexcept {
  path.clear();
}

}  // namespace fe::platform
