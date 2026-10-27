// Child processes for plugin hosts (B8, FR-IPC-003): spawn with captured stdout/stderr, exit
// detection, kill, and the resource limits a process can be given (FR-SEC-009). The only
// place that calls the OS process APIs (posix_spawn / waitpid / setrlimit, CreateProcessW /
// Job Objects); Linux cgroups are in platform/cgroup.h.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "flowengine/status.h"

#include "platform/ipc.h"
#include "platform/sandbox.h"

namespace fe::platform {

// Limits of a plugin host process; 0 = none.
struct ProcessLimits {
  // Address space (POSIX RLIMIT_AS) or committed memory (Windows Job Object).
  std::uint64_t memory_bytes = 0;
  // CPU time (POSIX RLIMIT_CPU, whole seconds rounded up; Windows Job Object).
  std::uint64_t cpu_time_ns = 0;
  // Open file descriptors (POSIX RLIMIT_NOFILE; Windows has no such limit).
  std::uint64_t open_files = 0;
  // Size of any file the process writes (POSIX RLIMIT_FSIZE: a write past it raises SIGXFSZ,
  // which ends the process; Windows has no such limit).
  std::uint64_t file_bytes = 0;
  // Processes: Linux cgroup pids.max, which counts threads too; Windows Job Object active
  // processes, the process itself included. Not RLIMIT_NPROC: it counts every process of the
  // user.
  std::uint64_t processes = 0;
  // CPU bandwidth in thousandths of a CPU (Linux cgroup cpu.max).
  std::uint64_t cpu_millicores = 0;
};

// Which limits are in effect for a process, as it observes them.
struct LimitReport {
  // "memory 268435456 bytes (RLIMIT_AS)", ...
  std::vector<std::string> applied;
  // Requested limits this platform cannot enforce, with the reason.
  std::vector<std::string> unsupported;
};

// Applies `limits` to the calling process where the platform lets a process limit itself
// (POSIX setrlimit: memory, CPU time, open files, file size) and reports what is in effect.
// The parent applies the others when it spawns the process (ChildProcess::spawn) and reports
// them there (POSIX: processes, CPU bandwidth); this skips them. On Windows the parent
// applies every limit with a Job Object, and this reports the job's limits and the ones
// Windows lacks.
//
// POSIX, with a file size limit: also blocks SIGXFSZ on the calling thread, and so on every
// thread it creates afterwards. See FileSizeSignalScope.
LimitReport apply_limits_to_self(const ProcessLimits& limits);

// While alive, the calling thread is the one that takes SIGXFSZ, the signal of a write past the
// file size limit. POSIX: a write past the limit returns EFBIG to the writing thread and sends
// SIGXFSZ to the process. Linux directs it at the writing thread, which dies before it runs any
// more code. macOS hands it to the first thread that does not block it, which is usually not the
// writer: the writer would see EFBIG and could report it to the engine before the process ends.
// So apply_limits_to_self() makes every thread block SIGXFSZ, and the thread that runs plugin
// code unblocks it for the time of the call. Plugin code on a blocked thread (loading and
// unloading the library) sees EFBIG only, with the signal left pending. Does nothing where no
// file size limit was applied (the scope costs nothing then), and on Windows.
class FileSizeSignalScope {
 public:
  FileSizeSignalScope() noexcept;
  FileSizeSignalScope(const FileSizeSignalScope&) = delete;
  FileSizeSignalScope& operator=(const FileSizeSignalScope&) = delete;
  FileSizeSignalScope(FileSizeSignalScope&&) = delete;
  FileSizeSignalScope& operator=(FileSizeSignalScope&&) = delete;
  ~FileSizeSignalScope();

 private:
  bool unblocked_ = false;
};

// How a process ended.
struct ExitStatus {
  // Exit code when it exited; the signal (POSIX) when it was killed by one (code is then
  // -1).
  int code = 0;
  int signal = 0;

  // "exit code 3", "signal 9 (SIGKILL)".
  std::string to_string() const;
};

struct SpawnOptions {
  // Absolute path of the executable and its arguments (without argv[0]).
  std::string executable;
  std::vector<std::string> args;
  // Windows: applied through a Job Object (that also kills the process when the parent
  // goes away). POSIX: the child applies its own (apply_limits_to_self()); Linux puts the
  // process in a cgroup of its own for memory, processes and CPU bandwidth when the
  // engine's cgroup subtree is delegated (platform/cgroup.h).
  ProcessLimits limits;
  // Windows, in a build with FE_WITH_SANDBOX and a level above None: the process starts
  // with a restricted token at low integrity, in a Job Object that refuses child processes
  // and UI access (the processes limit becomes 1). POSIX: ignored, the child confines
  // itself (apply_sandbox_to_self()).
  SandboxPolicy sandbox;
};

// A spawned child: stdin is the null device, stdout and stderr are pipes the parent reads.
// The destructor kills a child that is still running and reaps it.
class ChildProcess {
 public:
  ChildProcess() noexcept = default;
  ChildProcess(const ChildProcess&) = delete;
  ChildProcess& operator=(const ChildProcess&) = delete;
  ChildProcess(ChildProcess&& other) noexcept;
  ChildProcess& operator=(ChildProcess&& other) noexcept;
  ~ChildProcess();

  // Unavailable with the OS error when the process cannot be started (a missing executable
  // included).
  static Result<ChildProcess> spawn(const SpawnOptions& options);

  bool valid() const noexcept { return pid_ > 0; }
  std::int64_t pid() const noexcept { return pid_; }
  // The read ends of the child's stdout and stderr (end of stream once it exits).
  IpcStream& stdout_pipe() noexcept { return out_; }
  IpcStream& stderr_pipe() noexcept { return err_; }
  // The limits spawn() applied in the parent (POSIX: processes, CPU bandwidth and the cgroup
  // memory limit) and the ones it could not; empty on Windows, where the child reports the
  // job's.
  const LimitReport& limits() const noexcept { return limits_; }

  // Kills the process and, on Linux, the rest of its cgroup (SIGKILL, cgroup.kill /
  // TerminateJobObject); no effect once it was reaped.
  void kill() const noexcept;
  // Waits up to `timeout_ns` (0 = just check, negative = until it ends) for the process to
  // end and reaps it.
  // DeadlineExceeded while it is still running; the same status on later calls once reaped.
  Result<ExitStatus> wait(std::int64_t timeout_ns);

 private:
  std::int64_t pid_ = 0;
  // Windows: process and job handles.
  std::intptr_t process_ = -1;
  std::intptr_t job_ = -1;
  bool reaped_ = false;
  ExitStatus exit_;
  IpcStream out_;
  IpcStream err_;
  LimitReport limits_;
  // Linux: the process's cgroup (removed once it was reaped); empty without one.
  std::string cgroup_;
};

// ID of the calling process.
std::int64_t current_process_id() noexcept;

// Absolute path of the running executable; empty when the platform cannot tell.
std::string current_executable_path();

// The file name of executable `stem` on this platform ("<stem>.exe" on Windows).
std::string executable_file_name(const std::string& stem);

}  // namespace fe::platform
