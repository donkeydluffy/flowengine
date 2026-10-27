// POSIX: posix_spawn, waitpid, kill, setrlimit; the Linux cgroup of a child through
// platform/cgroup.h.
#include <algorithm>
#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "internal/clock.h"
#include "platform/cgroup.h"
#include "platform/ipc.h"
#include "platform/process.h"
#include <fcntl.h>
#include <pthread.h>
#include <spawn.h>
#include <sys/resource.h>
#include <sys/wait.h>
#include <unistd.h>

#ifdef __APPLE__
#include <mach-o/dyld.h>
#endif

// POSIX declares it in no header.
extern char**
    environ;  // NOLINT(readability-redundant-declaration, *-avoid-non-const-global-variables)

namespace fe::platform {
namespace {

std::string os_error(const char* what, int code) {
  return std::string(what) + ": " + std::strerror(code);  // NOLINT(concurrency-mt-unsafe)
}

const char* signal_name(int signal) noexcept {
  switch (signal) {
    case SIGKILL:
      return "SIGKILL";
    case SIGSEGV:
      return "SIGSEGV";
    case SIGABRT:
      return "SIGABRT";
    case SIGBUS:
      return "SIGBUS";
    case SIGTERM:
      return "SIGTERM";
    case SIGXCPU:
      return "SIGXCPU";
    case SIGXFSZ:
      return "SIGXFSZ";
    case SIGSYS:
      return "SIGSYS";
    case SIGILL:
      return "SIGILL";
    case SIGFPE:
      return "SIGFPE";
    default:
      return nullptr;
  }
}

// A pipe whose ends are not inherited (posix_spawn's dup2 gives the child its copy).
bool make_pipe(std::array<int, 2>& fds) noexcept {
#ifdef __linux__
  // Atomic: a process spawned concurrently by another thread cannot inherit the ends.
  return pipe2(fds.data(), O_CLOEXEC) == 0;
#else
  if (pipe(fds.data()) != 0) {
    return false;
  }
  for (const int fd : fds) {
    fcntl(fd, F_SETFD, FD_CLOEXEC);  // NOLINT(cppcoreguidelines-pro-type-vararg): fcntl API
  }
  return true;
#endif
}

void close_fd(int& fd) noexcept {
  if (fd >= 0) {
    ::close(fd);
    fd = -1;
  }
}

std::string rlimit_text(std::uint64_t value) {
  return value == RLIM_INFINITY ? std::string("unlimited") : std::to_string(value);
}

// Whether apply_limits_to_self() blocked SIGXFSZ (see FileSizeSignalScope).
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): process-wide by nature.
std::atomic<bool> g_file_size_signal_blocked{false};

void change_file_size_signal_mask(int how) noexcept {
  sigset_t set{};
  sigemptyset(&set);
  sigaddset(&set, SIGXFSZ);
  pthread_sigmask(how, &set, nullptr);
}

// Sets soft and hard limit `resource` to `value` and reports it as "<what> <value><unit>
// (<name>)". False when the limit could not be set.
bool set_rlimit(int resource, const char* name, std::uint64_t value, const std::string& what,
                const std::string& unit, LimitReport& report) {
  rlimit limit{};
  limit.rlim_cur = limit.rlim_max = static_cast<rlim_t>(value);
  if (setrlimit(resource, &limit) == 0 && getrlimit(resource, &limit) == 0) {
    report.applied.push_back(what + " " + rlimit_text(limit.rlim_cur) + unit + " (" + name + ")");
    return true;
  }
  const int code = errno;
  report.unsupported.push_back(
      what + " limit: " + os_error((std::string("setrlimit(") + name + ")").c_str(), code));
  return false;
}

}  // namespace

std::string ExitStatus::to_string() const {
  if (signal != 0) {
    const char* name = signal_name(signal);
    return "signal " + std::to_string(signal) +
           (name != nullptr ? std::string(" (") + name + ")" : std::string());
  }
  return "exit code " + std::to_string(code);
}

LimitReport apply_limits_to_self(const ProcessLimits& limits) {
  LimitReport report;
  if (limits.memory_bytes != 0) {
#ifdef __APPLE__
    // Darwin accepts RLIMIT_AS but does not enforce it.
    report.unsupported.emplace_back("memory limit: macOS does not enforce address space limits");
#else
    rlimit limit{};
    limit.rlim_cur = limit.rlim_max = static_cast<rlim_t>(limits.memory_bytes);
    if (setrlimit(RLIMIT_AS, &limit) == 0 && getrlimit(RLIMIT_AS, &limit) == 0) {
      report.applied.push_back("memory " + rlimit_text(limit.rlim_cur) + " bytes (RLIMIT_AS)");
    } else {
      report.unsupported.push_back("memory limit: " + os_error("setrlimit(RLIMIT_AS)", errno));
    }
#endif
  }
  if (limits.cpu_time_ns != 0) {
    rlimit limit{};
    const std::uint64_t seconds = (limits.cpu_time_ns + 999'999'999) / 1'000'000'000;
    // The soft limit sends SIGXCPU (fatal by default); the hard limit one second later
    // kills a process that ignores it.
    limit.rlim_cur = static_cast<rlim_t>(seconds);
    limit.rlim_max = static_cast<rlim_t>(seconds + 1);
    if (setrlimit(RLIMIT_CPU, &limit) == 0 && getrlimit(RLIMIT_CPU, &limit) == 0) {
      report.applied.push_back("cpu time " + rlimit_text(limit.rlim_cur) + " s (RLIMIT_CPU)");
    } else {
      report.unsupported.push_back("cpu time limit: " + os_error("setrlimit(RLIMIT_CPU)", errno));
    }
  }
  if (limits.open_files != 0) {
    set_rlimit(RLIMIT_NOFILE, "RLIMIT_NOFILE", limits.open_files, "open files", "", report);
  }
  if (limits.file_bytes != 0) {
    // A write past it raises SIGXFSZ, which ends the process (the default action is kept).
    // Blocked on this thread and the ones it creates, so that the thread running plugin code
    // takes it (FileSizeSignalScope).
    if (set_rlimit(RLIMIT_FSIZE, "RLIMIT_FSIZE", limits.file_bytes, "file size", " bytes",
                   report)) {
      change_file_size_signal_mask(SIG_BLOCK);
      g_file_size_signal_blocked.store(true);
    }
  }
  // Processes and CPU bandwidth: the parent's (ChildProcess::spawn).
  return report;
}

FileSizeSignalScope::FileSizeSignalScope() noexcept
    : unblocked_(g_file_size_signal_blocked.load()) {
  if (unblocked_) {
    change_file_size_signal_mask(SIG_UNBLOCK);
  }
}

FileSizeSignalScope::~FileSizeSignalScope() {
  if (unblocked_) {
    change_file_size_signal_mask(SIG_BLOCK);
  }
}

ChildProcess::ChildProcess(ChildProcess&& other) noexcept
    : pid_(std::exchange(other.pid_, 0)),
      process_(other.process_),
      job_(other.job_),
      reaped_(other.reaped_),
      exit_(other.exit_),
      out_(std::move(other.out_)),
      err_(std::move(other.err_)),
      limits_(std::move(other.limits_)),
      cgroup_(std::exchange(other.cgroup_, std::string())) {}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
ChildProcess& ChildProcess::operator=(ChildProcess&& other) noexcept {
  if (this != &other) {
    if (pid_ > 0 && !reaped_) {
      kill();
      static_cast<void>(wait(-1));
    }
    remove_limit_cgroup(cgroup_);
    pid_ = std::exchange(other.pid_, 0);
    reaped_ = other.reaped_;
    exit_ = other.exit_;
    out_ = std::move(other.out_);
    err_ = std::move(other.err_);
    limits_ = std::move(other.limits_);
    cgroup_ = std::exchange(other.cgroup_, std::string());
  }
  return *this;
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
ChildProcess::~ChildProcess() {
  if (pid_ > 0 && !reaped_) {
    kill();
    static_cast<void>(wait(-1));
  }
  remove_limit_cgroup(cgroup_);
}

Result<ChildProcess> ChildProcess::spawn(const SpawnOptions& options) {
  std::array<int, 2> out{-1, -1};
  std::array<int, 2> err{-1, -1};
  if (!make_pipe(out)) {
    return Status(StatusCode::Unavailable, os_error("pipe", errno));
  }
  if (!make_pipe(err)) {
    const int code = errno;
    close_fd(out[0]);
    close_fd(out[1]);
    return Status(StatusCode::Unavailable, os_error("pipe", code));
  }
  posix_spawn_file_actions_t actions{};
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_addopen(&actions, 0, "/dev/null", O_RDONLY, 0);
  posix_spawn_file_actions_adddup2(&actions, out[1], 1);
  posix_spawn_file_actions_adddup2(&actions, err[1], 2);
  posix_spawnattr_t attributes{};
  posix_spawnattr_init(&attributes);
#ifdef POSIX_SPAWN_CLOEXEC_DEFAULT
  // Darwin: close every descriptor the file actions do not name.
  posix_spawnattr_setflags(&attributes, POSIX_SPAWN_CLOEXEC_DEFAULT);
#endif
  std::vector<std::string> words;
  words.reserve(options.args.size() + 1);
  words.emplace_back(options.executable);
  words.insert(words.end(), options.args.begin(), options.args.end());
  std::vector<char*> argv;
  argv.reserve(words.size() + 1);
  for (std::string& word : words) {
    argv.push_back(word.data());
  }
  argv.push_back(nullptr);
  // The child joins it before the engine says Hello, so before the plugin's code runs.
  LimitReport limits;
  LimitCgroup group = make_limit_cgroup(options.limits, limits);
  pid_t pid = 0;
  const int spawned =
      posix_spawn(&pid, options.executable.c_str(), &actions, &attributes, argv.data(), environ);
  posix_spawn_file_actions_destroy(&actions);
  posix_spawnattr_destroy(&attributes);
  close_fd(out[1]);
  close_fd(err[1]);
  if (spawned != 0) {
    close_fd(out[0]);
    close_fd(err[0]);
    remove_limit_cgroup(group.path);
    return Status(StatusCode::Unavailable,
                  os_error(("cannot start '" + options.executable + "'").c_str(), spawned));
  }
  join_limit_cgroup(group, pid, limits);
  ChildProcess child;
  child.pid_ = pid;
  child.limits_ = std::move(limits);
  child.cgroup_ = std::move(group.path);
  child.out_ = IpcStream::adopt(out[0], false);
  child.err_ = IpcStream::adopt(err[0], false);
  return child;
}

void ChildProcess::kill() const noexcept {
  if (pid_ > 0 && !reaped_) {
    ::kill(static_cast<pid_t>(pid_), SIGKILL);
    kill_limit_cgroup(cgroup_);
  }
}

Result<ExitStatus> ChildProcess::wait(std::int64_t timeout_ns) {
  if (pid_ <= 0) {
    return Status(StatusCode::FailedPrecondition, "no process");
  }
  const std::int64_t deadline =
      timeout_ns < 0 ? -1 : detail::saturating_add(detail::monotonic_ns(), timeout_ns);
  std::chrono::milliseconds pause(1);
  while (!reaped_) {
    int status = 0;
    const pid_t result = waitpid(static_cast<pid_t>(pid_), &status, WNOHANG);
    if (result == static_cast<pid_t>(pid_)) {
      reaped_ = true;
      if (WIFSIGNALED(status)) {
        exit_.code = -1;
        exit_.signal = WTERMSIG(status);
      } else {
        exit_.code = WIFEXITED(status) ? WEXITSTATUS(status) : -1;
      }
      remove_limit_cgroup(cgroup_);
      break;
    }
    if (result < 0 && errno != EINTR) {
      return Status(StatusCode::Unavailable, os_error("waitpid", errno));
    }
    if (deadline >= 0 && detail::monotonic_ns() >= deadline) {
      return Status(StatusCode::DeadlineExceeded,
                    "process " + std::to_string(pid_) + " is still running");
    }
    std::this_thread::sleep_for(pause);
    pause = std::min(pause * 2, std::chrono::milliseconds(20));
  }
  return exit_;
}

std::string executable_file_name(const std::string& stem) {
  return stem;
}

std::int64_t current_process_id() noexcept {
  return static_cast<std::int64_t>(getpid());
}

std::string current_executable_path() {
#ifdef __APPLE__
  std::uint32_t size = 0;
  _NSGetExecutablePath(nullptr, &size);
  std::string path(size, '\0');
  if (_NSGetExecutablePath(path.data(), &size) != 0) {
    return {};
  }
  path.resize(std::strlen(path.c_str()));
  std::array<char, PATH_MAX> resolved{};
  return realpath(path.c_str(), resolved.data()) != nullptr ? std::string(resolved.data()) : path;
#elif defined(__linux__)
  std::array<char, 4096> buffer{};
  const ssize_t n = readlink("/proc/self/exe", buffer.data(), buffer.size() - 1);
  return n > 0 ? std::string(buffer.data(), static_cast<std::size_t>(n)) : std::string();
#else
  return {};
#endif
}

}  // namespace fe::platform
