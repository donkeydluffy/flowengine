// Linux: cgroup v2 through its file system at /sys/fs/cgroup (mkdir, rmdir, writes of the
// interface files).
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "platform/cgroup.h"
#include "platform/process.h"
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

namespace fe::platform {
namespace {

constexpr const char* kRoot = "/sys/fs/cgroup";
// cpu.max period (µs) and the smallest quota the kernel accepts.
constexpr std::uint64_t kCpuPeriodUs = 100'000;
constexpr std::uint64_t kMinCpuQuotaUs = 1'000;

// Numbers the groups this process makes.
std::atomic<std::uint64_t> next_group{1};  // NOLINT(*-avoid-non-const-global-variables)

std::string error_text(int code) {
  return std::strerror(code);  // NOLINT(concurrency-mt-unsafe)
}

// The whole file (small interface files); false when it cannot be read.
bool read_file(const std::string& path, std::string& out) {
  const int fd = ::open(path.c_str(), O_RDONLY | O_CLOEXEC);  // NOLINT(*-vararg)
  if (fd < 0) {
    return false;
  }
  out.clear();
  std::array<char, 4096> buffer{};
  for (;;) {
    const ssize_t n = ::read(fd, buffer.data(), buffer.size());
    if (n < 0 && errno == EINTR) {
      continue;
    }
    if (n <= 0) {
      ::close(fd);
      return n == 0;
    }
    out.append(buffer.data(), static_cast<std::size_t>(n));
  }
}

// 0, or the errno of opening or writing the interface file at `path`.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): path, then content.
int write_file(const std::string& path, const std::string& text) {
  const int fd = ::open(path.c_str(), O_WRONLY | O_CLOEXEC);  // NOLINT(*-vararg)
  if (fd < 0) {
    return errno;
  }
  const ssize_t n = ::write(fd, text.data(), text.size());
  int code = 0;
  if (n < 0) {
    code = errno;
  } else if (n != static_cast<ssize_t>(text.size())) {
    code = EIO;
  }
  ::close(fd);
  return code;
}

// The calling process's cgroup v2 path ("/a/b"), from the "0::" line of /proc/self/cgroup.
bool own_cgroup(std::string& path) {
  std::string text;
  if (!read_file("/proc/self/cgroup", text)) {
    return false;
  }
  std::istringstream lines(text);
  std::string line;
  while (std::getline(lines, line)) {
    if (line.rfind("0::", 0) == 0) {
      path = line.substr(3);
      return !path.empty() && path.front() == '/';
    }
  }
  return false;
}

// Where the engine may make cgroups: the parent of its own, when that parent is delegated.
// Empty with `why` set otherwise.
std::string delegated_parent(std::string& why) {
  std::string controllers;
  if (!read_file(std::string(kRoot) + "/cgroup.controllers", controllers)) {
    why = "no cgroup v2 file system at /sys/fs/cgroup";
    return {};
  }
  std::string own;
  if (!own_cgroup(own)) {
    why = "the process is in no cgroup v2 group (/proc/self/cgroup)";
    return {};
  }
  if (own == "/") {
    why =
        "the engine runs in the root cgroup of its tree, which cannot delegate controllers "
        "while it holds processes; run the engine in a leaf of a delegated subtree";
    return {};
  }
  const std::size_t slash = own.find_last_of('/');
  return std::string(kRoot) + own.substr(0, slash);
}

// Whether the controller list `enabled` (cgroup.subtree_control) names `controller`.
bool enables(const std::string& enabled, std::string_view controller) {
  std::istringstream words(enabled);
  std::string each;
  while (words >> each) {
    if (each == controller) {
      return true;
    }
  }
  return false;
}

// A requested limit that needs a cgroup.
struct Wanted {
  std::uint64_t value = 0;
  const char* name = "";
  const char* controller = "";
  // Memory stays limited by RLIMIT_AS without a cgroup: not reported unsupported.
  bool has_fallback = false;
};

// The interface file, its content and the line reported once applied.
struct Setting {
  std::string file;
  std::string value;
  std::string line;
};

Setting setting_of(const Wanted& wanted) {
  Setting s;
  const std::string value = std::to_string(wanted.value);
  if (std::string_view(wanted.controller) == "memory") {
    s.file = "memory.max";
    s.value = value;
    s.line = "memory " + value + " bytes (cgroup memory.max)";
  } else if (std::string_view(wanted.controller) == "pids") {
    s.file = "pids.max";
    s.value = value;
    s.line = "processes " + value + " (cgroup pids.max, threads included)";
  } else {
    // Saturates instead of wrapping for an absurd request.
    const std::uint64_t per_period = wanted.value > UINT64_MAX / kCpuPeriodUs
                                         ? UINT64_MAX / 1000
                                         : wanted.value * kCpuPeriodUs / 1000;
    const std::uint64_t quota = std::max(kMinCpuQuotaUs, per_period);
    s.file = "cpu.max";
    s.value = std::to_string(quota) + " " + std::to_string(kCpuPeriodUs);
    s.line = "cpu bandwidth " + value + " millicores (cgroup cpu.max " + s.value + ")";
  }
  return s;
}

void refuse(const Wanted& wanted, const std::string& why, LimitReport& report) {
  if (wanted.value != 0 && !wanted.has_fallback) {
    report.unsupported.push_back(std::string(wanted.name) + " limit: " + why);
  }
}

// A new directory under `parent`; empty with `made` set to the errno when none can be made.
std::string make_directory(const std::string& parent, int& made) {
  std::string path;
  made = EEXIST;
  // A crashed engine with the same pid may have left groups behind.
  for (int attempt = 0; attempt < 8 && made == EEXIST; ++attempt) {
    path = parent + "/flowengine-" + std::to_string(::getpid()) + "-" +
           std::to_string(next_group.fetch_add(1));
    made = ::mkdir(path.c_str(), 0755) == 0 ? 0 : errno;
  }
  return made == 0 ? path : std::string();
}

}  // namespace

LimitCgroup make_limit_cgroup(const ProcessLimits& limits, LimitReport& report) {
  LimitCgroup group;
  const std::array<Wanted, 3> wanted{{{limits.memory_bytes, "memory", "memory", true},
                                      {limits.processes, "processes", "pids", false},
                                      {limits.cpu_millicores, "cpu bandwidth", "cpu", false}}};
  if (std::none_of(wanted.begin(), wanted.end(), [](const Wanted& w) { return w.value != 0; })) {
    return group;
  }
  const std::string prefix = "needs a delegated cgroup v2 subtree: ";
  std::string why;
  const std::string parent = delegated_parent(why);
  if (parent.empty()) {
    for (const Wanted& w : wanted) {
      refuse(w, prefix + why, report);
    }
    return group;
  }
  std::string enabled;
  static_cast<void>(read_file(parent + "/cgroup.subtree_control", enabled));
  std::vector<const Wanted*> usable;
  for (const Wanted& w : wanted) {
    if (w.value != 0 && enables(enabled, w.controller)) {
      usable.push_back(&w);
    } else {
      refuse(w,
             prefix + parent + "/cgroup.subtree_control does not enable the " + w.controller +
                 " controller",
             report);
    }
  }
  if (usable.empty()) {
    return group;
  }
  int made = 0;
  std::string path = make_directory(parent, made);
  if (path.empty()) {
    std::string failed = prefix + "cannot create a cgroup in " + parent;
    failed.append(": ").append(error_text(made));
    for (const Wanted* w : usable) {
      refuse(*w, failed, report);
    }
    return group;
  }
  for (const Wanted* w : usable) {
    Setting s = setting_of(*w);
    const std::string file = path + "/" + s.file;
    const int code = write_file(file, s.value);
    if (code == 0) {
      group.limits.emplace_back(w->name, std::move(s.line));
    } else {
      refuse(*w, "cannot write " + file + ": " + error_text(code), report);
    }
  }
  if (group.limits.empty()) {
    ::rmdir(path.c_str());
    return group;
  }
  group.path = std::move(path);
  return group;
}

void join_limit_cgroup(LimitCgroup& group, std::int64_t pid, LimitReport& report) {
  if (group.path.empty()) {
    return;
  }
  const int code = write_file(group.path + "/cgroup.procs", std::to_string(pid));
  for (auto& [name, line] : group.limits) {
    if (code == 0) {
      report.applied.push_back(std::move(line));
    } else {
      report.unsupported.push_back(name + " limit (cgroup): cannot move the process into " +
                                   group.path + ": " + error_text(code));
    }
  }
  group.limits.clear();
  if (code != 0) {
    remove_limit_cgroup(group.path);
  }
}

void kill_limit_cgroup(const std::string& path) noexcept {
  if (!path.empty()) {
    static_cast<void>(write_file(path + "/cgroup.kill", "1"));
  }
}

void remove_limit_cgroup(std::string& path) noexcept {
  if (path.empty()) {
    return;
  }
  // Processes the plugin host started may outlive it: they end with the group.
  kill_limit_cgroup(path);
  // The kernel removes a killed task from the group shortly after it exits.
  for (int attempt = 0; attempt < 50; ++attempt) {
    if (::rmdir(path.c_str()) == 0 || errno != EBUSY) {
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  path.clear();
}

}  // namespace fe::platform
