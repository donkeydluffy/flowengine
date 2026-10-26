// Windows: CreateProcessW in a Job Object (limits, and the child dies with the parent); with
// FE_WITH_SANDBOX, a sandboxed child starts with a restricted low integrity token.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <new>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "platform/ipc.h"
#include "platform/process.h"
#include <windows.h>

namespace fe::platform {
namespace {

std::wstring widen(const std::string& text) {
  if (text.empty()) {
    return {};
  }
  const int size =
      MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  std::wstring wide(static_cast<std::size_t>(size > 0 ? size : 0), L'\0');
  if (size > 0) {
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), size);
  }
  return wide;
}

std::string narrow(const std::wstring& text) {
  if (text.empty()) {
    return {};
  }
  const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()),
                                       nullptr, 0, nullptr, nullptr);
  std::string out(static_cast<std::size_t>(size > 0 ? size : 0), '\0');
  if (size > 0) {
    WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), out.data(), size,
                        nullptr, nullptr);
  }
  return out;
}

std::string os_error(const std::string& what, DWORD code) {
  return what + ": Windows error " + std::to_string(code);
}

HANDLE as_handle(std::intptr_t handle) noexcept {
  return reinterpret_cast<HANDLE>(handle);  // NOLINT(*-reinterpret-cast, *-int-to-ptr)
}

std::intptr_t as_int(HANDLE handle) noexcept {
  return reinterpret_cast<std::intptr_t>(handle);  // NOLINT(*-reinterpret-cast)
}

// One argument quoted for CommandLineToArgvW / the C runtime.
void append_argument(std::wstring& line, const std::wstring& arg) {
  if (!line.empty()) {
    line.push_back(L' ');
  }
  if (!arg.empty() && arg.find_first_of(L" \t\n\v\"") == std::wstring::npos) {
    line += arg;
    return;
  }
  line.push_back(L'"');
  std::size_t backslashes = 0;
  for (const wchar_t c : arg) {
    if (c == L'\\') {
      ++backslashes;
      continue;
    }
    if (c == L'"') {
      line.append(backslashes * 2 + 1, L'\\');
    } else {
      line.append(backslashes, L'\\');
    }
    backslashes = 0;
    line.push_back(c);
  }
  line.append(backslashes * 2, L'\\');
  line.push_back(L'"');
}

void close_handle(HANDLE& handle) noexcept {
  if (handle != nullptr && handle != INVALID_HANDLE_VALUE) {
    CloseHandle(handle);
  }
  handle = nullptr;
}

#ifdef FE_WITH_SANDBOX
// A primary token for a sandboxed child (D13): this process's token without its privileges
// (SeChangeNotifyPrivilege stays) at low integrity. A restricted copy of the caller's own
// token needs no privilege to start a process with. Null with the error in GetLastError().
HANDLE restricted_low_token() {
  HANDLE token = nullptr;
  if (OpenProcessToken(GetCurrentProcess(),
                       TOKEN_DUPLICATE | TOKEN_ASSIGN_PRIMARY | TOKEN_QUERY | TOKEN_ADJUST_DEFAULT,
                       &token) == FALSE) {
    return nullptr;
  }
  HANDLE restricted = nullptr;
  const BOOL made = CreateRestrictedToken(token, DISABLE_MAX_PRIVILEGE, 0, nullptr, 0, nullptr, 0,
                                          nullptr, &restricted);
  CloseHandle(token);
  if (made == FALSE) {
    return nullptr;
  }
  SID_IDENTIFIER_AUTHORITY authority = SECURITY_MANDATORY_LABEL_AUTHORITY;
  PSID low = nullptr;
  if (AllocateAndInitializeSid(&authority, 1, SECURITY_MANDATORY_LOW_RID, 0, 0, 0, 0, 0, 0, 0,
                               &low) == FALSE) {
    CloseHandle(restricted);
    return nullptr;
  }
  TOKEN_MANDATORY_LABEL label{};
  label.Label.Attributes = SE_GROUP_INTEGRITY;
  label.Label.Sid = low;
  const BOOL set = SetTokenInformation(restricted, TokenIntegrityLevel, &label,
                                       sizeof(label) + GetLengthSid(low));
  const DWORD error = GetLastError();
  FreeSid(low);
  if (set == FALSE) {
    CloseHandle(restricted);
    SetLastError(error);
    return nullptr;
  }
  return restricted;
}
#endif

}  // namespace

std::string ExitStatus::to_string() const {
  return "exit code " + std::to_string(code);
}

LimitReport apply_limits_to_self(const ProcessLimits& limits) {
  // The engine applied the limits with the Job Object it started this process in: report
  // what the job enforces.
  LimitReport report;
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
  const bool known = QueryInformationJobObject(nullptr, JobObjectExtendedLimitInformation, &info,
                                               sizeof(info), nullptr) != FALSE;
  const DWORD flags = known ? info.BasicLimitInformation.LimitFlags : 0;
  if (limits.memory_bytes != 0) {
    if ((flags & JOB_OBJECT_LIMIT_PROCESS_MEMORY) != 0) {
      report.applied.push_back("memory " + std::to_string(info.ProcessMemoryLimit) +
                               " bytes (Job Object)");
    } else {
      report.unsupported.push_back("memory limit: the process is not in a limiting Job Object");
    }
  }
  if (limits.cpu_time_ns != 0) {
    if ((flags & JOB_OBJECT_LIMIT_PROCESS_TIME) != 0) {
      report.applied.push_back(
          "cpu time " +
          std::to_string(info.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart / 10'000'000) +
          " s (Job Object)");
    } else {
      report.unsupported.push_back("cpu time limit: the process is not in a limiting Job Object");
    }
  }
  if (limits.processes != 0) {
    if ((flags & JOB_OBJECT_LIMIT_ACTIVE_PROCESS) != 0) {
      report.applied.push_back("processes " +
                               std::to_string(info.BasicLimitInformation.ActiveProcessLimit) +
                               " (Job Object, this process included)");
    } else {
      report.unsupported.push_back("processes limit: the process is not in a limiting Job Object");
    }
  }
  if (limits.open_files != 0) {
    report.unsupported.emplace_back("open files limit: Windows has no limit on open handles");
  }
  if (limits.file_bytes != 0) {
    report.unsupported.emplace_back("file size limit: Windows has no limit on file sizes");
  }
  if (limits.cpu_millicores != 0) {
    report.unsupported.emplace_back("cpu bandwidth limit: not applied on Windows");
  }
  return report;
}

FileSizeSignalScope::FileSizeSignalScope() noexcept = default;

FileSizeSignalScope::~FileSizeSignalScope() = default;

ChildProcess::ChildProcess(ChildProcess&& other) noexcept
    : pid_(std::exchange(other.pid_, 0)),
      process_(std::exchange(other.process_, -1)),
      job_(std::exchange(other.job_, -1)),
      reaped_(other.reaped_),
      exit_(other.exit_),
      out_(std::move(other.out_)),
      err_(std::move(other.err_)),
      limits_(std::move(other.limits_)) {}

ChildProcess& ChildProcess::operator=(ChildProcess&& other) noexcept {
  if (this != &other) {
    this->~ChildProcess();
    new (this) ChildProcess(std::move(other));
  }
  return *this;
}

ChildProcess::~ChildProcess() {
  if (pid_ > 0 && !reaped_) {
    kill();
    static_cast<void>(wait(-1));
  }
  if (process_ != -1) {
    CloseHandle(as_handle(std::exchange(process_, -1)));
  }
  if (job_ != -1) {
    CloseHandle(as_handle(std::exchange(job_, -1)));
  }
}

Result<ChildProcess> ChildProcess::spawn(const SpawnOptions& options) {
  SECURITY_ATTRIBUTES inherit{sizeof(SECURITY_ATTRIBUTES), nullptr, TRUE};
  HANDLE out_read = nullptr;
  HANDLE out_write = nullptr;
  HANDLE err_read = nullptr;
  HANDLE err_write = nullptr;
  if (!CreatePipe(&out_read, &out_write, &inherit, 0) ||
      !CreatePipe(&err_read, &err_write, &inherit, 0)) {
    const DWORD error = GetLastError();
    close_handle(out_read);
    close_handle(out_write);
    return Status(StatusCode::Unavailable, os_error("CreatePipe", error));
  }
  // The parent's ends are not inherited.
  SetHandleInformation(out_read, HANDLE_FLAG_INHERIT, 0);
  SetHandleInformation(err_read, HANDLE_FLAG_INHERIT, 0);
  HANDLE null_in = CreateFileW(L"NUL", GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                               OPEN_EXISTING, 0, nullptr);

  HANDLE job = CreateJobObjectW(nullptr, nullptr);
  if (job == nullptr) {
    const DWORD error = GetLastError();
    close_handle(out_read);
    close_handle(out_write);
    close_handle(err_read);
    close_handle(err_write);
    close_handle(null_in);
    return Status(StatusCode::Unavailable, os_error("CreateJobObjectW", error));
  }
  JOBOBJECT_EXTENDED_LIMIT_INFORMATION info{};
  info.BasicLimitInformation.LimitFlags = JOB_OBJECT_LIMIT_KILL_ON_JOB_CLOSE;
  if (options.limits.memory_bytes != 0) {
    info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_MEMORY;
    info.ProcessMemoryLimit = static_cast<SIZE_T>(options.limits.memory_bytes);
  }
  if (options.limits.cpu_time_ns != 0) {
    info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_PROCESS_TIME;
    info.BasicLimitInformation.PerProcessUserTimeLimit.QuadPart =
        static_cast<LONGLONG>(options.limits.cpu_time_ns / 100);
  }
  if (options.limits.processes != 0) {
    info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    info.BasicLimitInformation.ActiveProcessLimit =
        static_cast<DWORD>(std::min<std::uint64_t>(options.limits.processes, 0xffffffffULL));
  }
#ifdef FE_WITH_SANDBOX
  const bool sandboxed = options.sandbox.level != SandboxLevel::None;
  HANDLE token = nullptr;
  if (sandboxed) {
    // No other program or child process: the host is the job's only process.
    info.BasicLimitInformation.LimitFlags |= JOB_OBJECT_LIMIT_ACTIVE_PROCESS;
    info.BasicLimitInformation.ActiveProcessLimit = 1;
    JOBOBJECT_BASIC_UI_RESTRICTIONS ui{JOB_OBJECT_UILIMIT_ALL};
    SetInformationJobObject(job, JobObjectBasicUIRestrictions, &ui, sizeof(ui));
    token = restricted_low_token();
    if (token == nullptr) {
      const DWORD error = GetLastError();
      close_handle(out_read);
      close_handle(out_write);
      close_handle(err_read);
      close_handle(err_write);
      close_handle(null_in);
      CloseHandle(job);
      return Status(StatusCode::Unavailable, os_error("restricted low integrity token", error));
    }
  }
#endif
  SetInformationJobObject(job, JobObjectExtendedLimitInformation, &info, sizeof(info));

  // Only the three standard handles are inherited.
  std::vector<HANDLE> handles{null_in, out_write, err_write};
  SIZE_T size = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &size);
  std::vector<std::uint8_t> storage(size);
  auto* attributes =
      reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.data());  // NOLINT(*-reinterpret-cast)
  InitializeProcThreadAttributeList(attributes, 1, 0, &size);
  UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, handles.data(),
                            handles.size() * sizeof(HANDLE), nullptr, nullptr);
  STARTUPINFOEXW startup{};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = null_in;
  startup.StartupInfo.hStdOutput = out_write;
  startup.StartupInfo.hStdError = err_write;
  startup.lpAttributeList = attributes;

  const std::wstring executable = widen(options.executable);
  std::wstring line;
  append_argument(line, executable);
  for (const std::string& arg : options.args) {
    append_argument(line, widen(arg));
  }
  PROCESS_INFORMATION process{};
  const DWORD flags = CREATE_SUSPENDED | CREATE_NO_WINDOW | EXTENDED_STARTUPINFO_PRESENT;
#ifdef FE_WITH_SANDBOX
  const BOOL created =
      token != nullptr
          ? CreateProcessAsUserW(token, executable.c_str(), line.data(), nullptr, nullptr, TRUE,
                                 flags, nullptr, nullptr, &startup.StartupInfo, &process)
          : CreateProcessW(executable.c_str(), line.data(), nullptr, nullptr, TRUE, flags, nullptr,
                           nullptr, &startup.StartupInfo, &process);
  const DWORD create_error = GetLastError();
  close_handle(token);
#else
  const BOOL created = CreateProcessW(executable.c_str(), line.data(), nullptr, nullptr, TRUE,
                                      flags, nullptr, nullptr, &startup.StartupInfo, &process);
  const DWORD create_error = GetLastError();
#endif
  DeleteProcThreadAttributeList(attributes);
  close_handle(out_write);
  close_handle(err_write);
  close_handle(null_in);
  if (!created) {
    close_handle(out_read);
    close_handle(err_read);
    CloseHandle(job);
    return Status(StatusCode::Unavailable,
                  os_error("cannot start '" + options.executable + "'", create_error));
  }
  if (!AssignProcessToJobObject(job, process.hProcess)) {
    const DWORD error = GetLastError();
    TerminateProcess(process.hProcess, 1);
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    close_handle(out_read);
    close_handle(err_read);
    CloseHandle(job);
    return Status(StatusCode::Unavailable, os_error("AssignProcessToJobObject", error));
  }
  ResumeThread(process.hThread);
  CloseHandle(process.hThread);
  ChildProcess child;
  child.pid_ = process.dwProcessId;
  child.process_ = as_int(process.hProcess);
  child.job_ = as_int(job);
  child.out_ = IpcStream::adopt(as_int(out_read), false);
  child.err_ = IpcStream::adopt(as_int(err_read), false);
  return child;
}

void ChildProcess::kill() const noexcept {
  if (pid_ > 0 && !reaped_ && job_ != -1) {
    TerminateJobObject(as_handle(job_), 1);
  }
}

Result<ExitStatus> ChildProcess::wait(std::int64_t timeout_ns) {
  if (pid_ <= 0) {
    return Status(StatusCode::FailedPrecondition, "no process");
  }
  if (!reaped_) {
    const DWORD ms = timeout_ns < 0 ? INFINITE
                                    : static_cast<DWORD>(std::min<std::int64_t>(
                                          (timeout_ns + 999'999) / 1'000'000, 0x7ffffffe));
    if (WaitForSingleObject(as_handle(process_), ms) != WAIT_OBJECT_0) {
      return Status(StatusCode::DeadlineExceeded,
                    "process " + std::to_string(pid_) + " is still running");
    }
    DWORD code = 0;
    GetExitCodeProcess(as_handle(process_), &code);
    exit_.code = static_cast<int>(code);
    reaped_ = true;
  }
  return exit_;
}

std::string executable_file_name(const std::string& stem) {
  return stem + ".exe";
}

std::int64_t current_process_id() noexcept {
  return static_cast<std::int64_t>(GetCurrentProcessId());
}

std::string current_executable_path() {
  std::wstring path(32768, L'\0');
  const DWORD n = GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
  if (n == 0 || n >= path.size()) {
    return {};
  }
  path.resize(n);
  return narrow(path);
}

}  // namespace fe::platform
