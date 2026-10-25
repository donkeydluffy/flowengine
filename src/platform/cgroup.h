// Linux cgroup v2 limits of one child process (D12, FR-SEC-009): memory.max, pids.max and
// cpu.max in a cgroup of its own. The engine makes it next to its own cgroup, so the parent
// of the engine's cgroup must be delegated to it: writable, with the controllers enabled in
// its cgroup.subtree_control (the layout systemd's Delegate= and container runtimes give a
// process that moved itself into a leaf). Without that, processes and CPU bandwidth are
// reported unsupported; memory keeps RLIMIT_AS. The only place that touches /sys/fs/cgroup
// (cgroup_linux.cpp); other platforms compile cgroup_generic.cpp.
#pragma once

#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "platform/process.h"

namespace fe::platform {

// A cgroup made for one process, before the process joins it.
struct LimitCgroup {
  // Absolute directory; empty when none was made.
  std::string path;
  // The limits it sets: the limit's name ("processes") and the line reported once the
  // process joined ("processes 64 (cgroup pids.max, threads included)").
  std::vector<std::pair<std::string, std::string>> limits;
};

// Makes a cgroup with the limits of `limits` that need one (memory_bytes, processes,
// cpu_millicores). Adds to `report.unsupported` the processes and CPU bandwidth limits it
// cannot set, with the reason (memory is left to RLIMIT_AS).
LimitCgroup make_limit_cgroup(const ProcessLimits& limits, LimitReport& report);

// Moves process `pid` into `group` and adds its limits to `report.applied`; when that fails,
// removes the group and reports its limits unsupported with the reason.
void join_limit_cgroup(LimitCgroup& group, std::int64_t pid, LimitReport& report);

// Kills every process in the cgroup at `path` (cgroup.kill, Linux 5.14); no effect without it.
void kill_limit_cgroup(const std::string& path) noexcept;

// Removes the cgroup at `path` (empty: none) once its processes ended, and clears `path`.
void remove_limit_cgroup(std::string& path) noexcept;

}  // namespace fe::platform
