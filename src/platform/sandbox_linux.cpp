// Linux (FE_WITH_SANDBOX), applied in this order by a single-threaded process:
//   1. Network none: unshare(CLONE_NEWUSER | CLONE_NEWNET), an empty network namespace with
//      this process's user and group mapped onto themselves. Needs unprivileged user
//      namespaces, which kernel.unprivileged_userns_clone, user.max_user_namespaces,
//      AppArmor's restriction (Ubuntu 23.10 and later) and container seccomp profiles
//      (Docker's default) can refuse. An extra layer: the seccomp socket filter (4) enforces
//      the need without it.
//   2. prctl(PR_SET_NO_NEW_PRIVS): nothing the process starts gains privileges, and it may
//      then install 3 and 4 unprivileged.
//   3. Landlock (Linux 5.13; the ABI version decides which rights exist): writes only in the
//      scratch directory and /dev/null, no file executed; strict: reads only from the
//      system's directories and the allowed paths, no signal to processes outside the
//      sandbox (ABI 6). Network none: no TCP bind or connect (ABI 4) and no abstract Unix
//      socket outside the sandbox (ABI 6); outbound: no TCP bind.
//   4. A seccomp-bpf allowlist written by hand (no libseccomp): another architecture than
//      the one built for, and x32 calls, end the process; exec and, below Any, listen fail
//      with EPERM, as do the terminal ioctls TIOCSTI and TIOCLINUX, prlimit64 and
//      setpriority on other processes; network none: no new socket (the engine's channel is
//      connected already; a Unix socket would reach local services that start programs),
//      but AF_ALG when the host checks a pinned library's SHA-256 through it; clone3 fails
//      with ENOSYS so the C library falls back to clone, which standard allows without new
//      namespaces and strict only for threads; strict signals only this process. A system
//      call outside the allowlist fails with EPERM (standard) or ends the process with SIGSYS
//      (strict).
// 3 and 4 enforce the level; 1 is reported, not required.
#include <array>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <fstream>
#include <initializer_list>
#include <string>
#include <utility>
#include <vector>

#include "platform/sandbox.h"
#include <fcntl.h>
#include <linux/audit.h>
#include <linux/filter.h>
#include <linux/seccomp.h>
#include <sched.h>
#include <sys/ioctl.h>
#include <sys/prctl.h>
#include <sys/resource.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace fe::platform {
namespace {

std::string os_error(const std::string& what, int code) {
  return what + ": " + std::strerror(code);  // NOLINT(concurrency-mt-unsafe)
}

// ---- 1. User and network namespace ----

// The first line of `path`; empty when it cannot be read.
std::string first_line(const char* path) {
  std::ifstream in(path);
  std::string line;
  std::getline(in, line);
  return line;
}

bool write_text(const char* path, const std::string& text) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, *-signed-bitwise): the open API.
  const int fd = ::open(path, O_WRONLY | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  const bool ok = ::write(fd, text.data(), text.size()) == static_cast<ssize_t>(text.size());
  ::close(fd);
  return ok;
}

// Why unshare(CLONE_NEWUSER) failed with `code`, from the settings that refuse it.
std::string userns_refusal(int code) {
  if (code == EINVAL) {
    return "the process already runs more than one thread (a sanitizer runtime's, for one)";
  }
  if (first_line("/proc/sys/kernel/unprivileged_userns_clone") == "0") {
    return "unprivileged user namespaces are disabled (kernel.unprivileged_userns_clone = 0)";
  }
  if (first_line("/proc/sys/user/max_user_namespaces") == "0") {
    return "user namespaces are disabled (user.max_user_namespaces = 0)";
  }
  if (first_line("/proc/sys/kernel/apparmor_restrict_unprivileged_userns") == "1") {
    return "AppArmor restricts unprivileged user namespaces "
           "(kernel.apparmor_restrict_unprivileged_userns = 1)";
  }
  return os_error("unshare(CLONE_NEWUSER | CLONE_NEWNET)", code) +
         " (refused by the container's seccomp profile or a security module)";
}

void isolate_network(SandboxReport& report) {
  const uid_t uid = getuid();
  const gid_t gid = getgid();
  if (unshare(CLONE_NEWUSER | CLONE_NEWNET) != 0) {
    report.unsupported.push_back("network namespace: " + userns_refusal(errno) +
                                 "; the seccomp socket filter still keeps the network closed");
    return;
  }
  // Without a mapping the process would be the overflow user and could not create files.
  const bool mapped =
      write_text("/proc/self/setgroups", "deny") &&
      write_text("/proc/self/uid_map", std::to_string(uid) + " " + std::to_string(uid) + " 1") &&
      write_text("/proc/self/gid_map", std::to_string(gid) + " " + std::to_string(gid) + " 1");
  report.applied.emplace_back("network namespace: empty (unprivileged user namespace)");
  if (!mapped) {
    report.unsupported.push_back(
        os_error("user namespace id mapping", errno) +
        "; the process runs as the overflow user and may not create files");
  }
}

// ---- 3. Landlock ----

// The Landlock ABI (linux/landlock.h; defined here so that older kernel headers build).
constexpr long kLandlockCreateRuleset = 444;
constexpr long kLandlockAddRule = 445;
constexpr long kLandlockRestrictSelf = 446;
constexpr std::uint32_t kCreateRulesetVersion = 1U << 0U;
constexpr int kRulePathBeneath = 1;
constexpr std::uint64_t kFsExecute = 1ULL << 0U;
constexpr std::uint64_t kFsWriteFile = 1ULL << 1U;
constexpr std::uint64_t kFsReadFile = 1ULL << 2U;
constexpr std::uint64_t kFsReadDir = 1ULL << 3U;
constexpr std::uint64_t kFsRemoveDir = 1ULL << 4U;
constexpr std::uint64_t kFsRemoveFile = 1ULL << 5U;
constexpr std::uint64_t kFsMakeChar = 1ULL << 6U;
constexpr std::uint64_t kFsMakeDir = 1ULL << 7U;
constexpr std::uint64_t kFsMakeReg = 1ULL << 8U;
constexpr std::uint64_t kFsMakeSock = 1ULL << 9U;
constexpr std::uint64_t kFsMakeFifo = 1ULL << 10U;
constexpr std::uint64_t kFsMakeBlock = 1ULL << 11U;
constexpr std::uint64_t kFsMakeSym = 1ULL << 12U;
constexpr std::uint64_t kFsRefer = 1ULL << 13U;           // ABI 2
constexpr std::uint64_t kFsTruncate = 1ULL << 14U;        // ABI 3
constexpr std::uint64_t kNetBindTcp = 1ULL << 0U;         // ABI 4
constexpr std::uint64_t kNetConnectTcp = 1ULL << 1U;      // ABI 4
constexpr std::uint64_t kScopeAbstractUnix = 1ULL << 0U;  // ABI 6
constexpr std::uint64_t kScopeSignal = 1ULL << 1U;        // ABI 6
// Rights a rule on a file (not a directory) may grant.
constexpr std::uint64_t kFileRights = kFsExecute | kFsWriteFile | kFsReadFile | kFsTruncate;

struct RulesetAttr {
  std::uint64_t handled_access_fs = 0;
  std::uint64_t handled_access_net = 0;
  std::uint64_t scoped = 0;
};

struct __attribute__((packed)) PathBeneathAttr {
  std::uint64_t allowed_access = 0;
  std::int32_t parent_fd = -1;
};

// What strict reads besides the allowed paths: the dynamic loader's and the C library's
// files, this process's /proc entries, the CPU and NUMA topology the host's workers are
// placed by, and the shared memory segments of the engine (FE_WITH_SHM_IPC).
constexpr std::array kSystemReads = {
    "/usr",
    "/lib",
    "/lib64",
    "/lib32",
    "/etc/ld.so.cache",
    "/etc/localtime",
    "/proc/self",
    "/sys/devices/system/cpu",
    "/sys/devices/system/node",
    "/dev/urandom",
    "/dev/random",
    "/dev/zero",
    "/dev/shm",
};

// Adds a rule granting `rights` (as far as `handled` covers them) beneath `path`. False
// when the path does not exist or the rule is refused.
bool allow_path(int ruleset, const std::string& path, std::uint64_t rights, std::uint64_t handled) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, *-signed-bitwise): the open API.
  const int fd = ::open(path.c_str(), O_PATH | O_CLOEXEC);
  if (fd < 0) {
    return false;
  }
  struct stat info{};
  PathBeneathAttr rule;
  rule.allowed_access = rights & handled;
  // NOLINTNEXTLINE(*-signed-bitwise): the st_mode bits.
  if (fstat(fd, &info) == 0 && !S_ISDIR(info.st_mode)) {
    rule.allowed_access &= kFileRights;
  }
  rule.parent_fd = fd;
  const bool added = rule.allowed_access == 0 ||
                     // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the syscall API.
                     syscall(kLandlockAddRule, ruleset, kRulePathBeneath, &rule, 0) == 0;
  ::close(fd);
  return added;
}

// Bytes of RulesetAttr the kernel of Landlock ABI `abi` knows.
std::size_t ruleset_size(long abi) {
  if (abi >= 6) {
    return sizeof(RulesetAttr);
  }
  return abi >= 4 ? offsetof(RulesetAttr, scoped) : offsetof(RulesetAttr, handled_access_net);
}

// The write rights Landlock ABI `abi` has.
std::uint64_t write_rights(long abi) {
  std::uint64_t writes = kFsWriteFile | kFsRemoveDir | kFsRemoveFile | kFsMakeChar | kFsMakeDir |
                         kFsMakeReg | kFsMakeSock | kFsMakeFifo | kFsMakeBlock | kFsMakeSym;
  if (abi >= 2) {
    writes |= kFsRefer;
  }
  if (abi >= 3) {
    writes |= kFsTruncate;
  }
  return writes;
}

// What the ruleset of `policy` handles (refuses unless a rule grants it).
RulesetAttr ruleset_for(const SandboxPolicy& policy, long abi) {
  const bool strict = policy.level == SandboxLevel::Strict;
  RulesetAttr attr;
  attr.handled_access_fs = write_rights(abi) | kFsExecute;
  if (strict) {
    attr.handled_access_fs |= kFsReadFile | kFsReadDir;
  }
  if (abi >= 4 && policy.network != SandboxNetwork::Any) {
    attr.handled_access_net =
        policy.network == SandboxNetwork::None ? kNetBindTcp | kNetConnectTcp : kNetBindTcp;
  }
  if (abi >= 6 && policy.network == SandboxNetwork::None) {
    attr.scoped |= kScopeAbstractUnix;
  }
  if (abi >= 6 && strict) {
    attr.scoped |= kScopeSignal;
  }
  return attr;
}

// The rules of `policy`: /dev/null and the scratch directory writable, and for strict the
// system's directories and the read paths readable. False when one cannot be added.
bool add_rules(int ruleset, const SandboxPolicy& policy, long abi, std::uint64_t handled) {
  const std::uint64_t reads = kFsReadFile | kFsReadDir;
  bool ok = allow_path(ruleset, "/dev/null", reads | kFsWriteFile | kFsTruncate, handled);
  if (!policy.scratch_dir.empty()) {
    ok = allow_path(ruleset, policy.scratch_dir, reads | write_rights(abi), handled) && ok;
  }
  if (policy.level != SandboxLevel::Strict) {
    return ok;
  }
  for (const char* path : kSystemReads) {
    allow_path(ruleset, path, reads, handled);  // Absent on this system: nothing to read.
  }
  for (const std::string& path : policy.read_paths) {
    ok = allow_path(ruleset, path, reads, handled) && ok;
  }
  return ok;
}

void report_paths(const SandboxPolicy& policy, const RulesetAttr& attr, long abi,
                  SandboxReport& report) {
  const std::string version = " (Landlock ABI " + std::to_string(abi) + ")";
  report.applied.push_back("writes only in " +
                           (policy.scratch_dir.empty() ? std::string("/dev/null")
                                                       : policy.scratch_dir + " and /dev/null") +
                           ", no file executed" + version);
  if (policy.level == SandboxLevel::Strict) {
    report.applied.push_back("reads only from the system's directories and the allowed paths" +
                             version);
  }
  if (attr.handled_access_net != 0) {
    report.applied.push_back(policy.network == SandboxNetwork::None
                                 ? "no TCP bind or connect" + version
                                 : "no TCP bind" + version);
  }
  if ((attr.scoped & kScopeAbstractUnix) != 0) {
    report.applied.push_back("no abstract Unix socket outside the sandbox" + version);
  }
  if ((attr.scoped & kScopeSignal) != 0) {
    report.applied.push_back("no signal to processes outside the sandbox" + version);
  }
}

// Returns whether the filesystem restrictions are in effect.
bool restrict_paths(const SandboxPolicy& policy, SandboxReport& report) {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the syscall API.
  const long abi = syscall(kLandlockCreateRuleset, nullptr, 0, kCreateRulesetVersion);
  if (abi < 1) {
    report.unsupported.push_back(
        "Landlock: " +
        (errno == ENOSYS || errno == EOPNOTSUPP
             ? std::string("not available (kernel before 5.13, or Landlock not enabled in lsm=)")
             : os_error("landlock_create_ruleset", errno)) +
        "; writes outside the scratch directory are not prevented");
    return false;
  }
  const RulesetAttr attr = ruleset_for(policy, abi);
  const int ruleset =
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the syscall API.
      static_cast<int>(syscall(kLandlockCreateRuleset, &attr, ruleset_size(abi), 0));
  if (ruleset < 0) {
    report.unsupported.push_back(os_error("Landlock: landlock_create_ruleset", errno) +
                                 "; writes outside the scratch directory are not prevented");
    return false;
  }
  if (!add_rules(ruleset, policy, abi, attr.handled_access_fs)) {
    const int code = errno;
    ::close(ruleset);
    report.unsupported.push_back(os_error("Landlock: an allowed path cannot be added", code));
    return false;
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the syscall API.
  if (syscall(kLandlockRestrictSelf, ruleset, 0) != 0) {
    const int code = errno;
    ::close(ruleset);
    report.unsupported.push_back(os_error("Landlock: landlock_restrict_self", code));
    return false;
  }
  ::close(ruleset);
  report_paths(policy, attr, abi, report);
  return true;
}

// ---- 4. seccomp-bpf ----

#ifdef __x86_64__
constexpr std::uint32_t kAuditArch = AUDIT_ARCH_X86_64;
constexpr const char* kArchName = "x86_64";
#define FE_SECCOMP_ARCH 1
#elif defined(__aarch64__) && __BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__
constexpr std::uint32_t kAuditArch = AUDIT_ARCH_AARCH64;
constexpr const char* kArchName = "aarch64";
#define FE_SECCOMP_ARCH 1
#endif

#ifdef FE_SECCOMP_ARCH

#ifndef SECCOMP_RET_KILL_PROCESS
#define SECCOMP_RET_KILL_PROCESS 0x80000000U
#endif
#ifndef SECCOMP_FILTER_FLAG_TSYNC
#define SECCOMP_FILTER_FLAG_TSYNC 1U
#endif

// System calls both levels allow, those of this architecture: what the host (its channel,
// heartbeats, worker threads and their placement, the dynamic loader) and ordinary plugin
// code use. The frequent ones first: the filter compares in order.
constexpr std::array kAllowed = {
    __NR_futex,
    __NR_read,
    __NR_write,
    __NR_readv,
    __NR_writev,
    __NR_recvmsg,
    __NR_sendmsg,
    __NR_recvfrom,
    __NR_sendto,
    __NR_ppoll,
    __NR_pselect6,
    __NR_clock_gettime,
    __NR_clock_nanosleep,
    __NR_nanosleep,
    __NR_sched_yield,
    __NR_epoll_pwait,
    __NR_epoll_ctl,
    __NR_epoll_create1,
    __NR_mmap,
    __NR_munmap,
    __NR_mprotect,
    __NR_mremap,
    __NR_madvise,
    __NR_brk,
    __NR_mlock,
    __NR_munlock,
    __NR_mincore,
    __NR_msync,
    __NR_membarrier,
    __NR_get_mempolicy,
    __NR_set_mempolicy,
    __NR_mbind,
    __NR_openat,
    __NR_close,
    __NR_lseek,
    __NR_pread64,
    __NR_pwrite64,
    __NR_preadv,
    __NR_pwritev,
    __NR_fstat,
    __NR_newfstatat,
    __NR_fstatfs,
    __NR_statfs,
    __NR_faccessat,
    __NR_readlinkat,
    __NR_getcwd,
    __NR_chdir,
    __NR_fchdir,
    __NR_getdents64,
    __NR_fcntl,
    __NR_dup,
    __NR_dup3,
    __NR_pipe2,
    __NR_flock,
    __NR_fsync,
    __NR_fdatasync,
    __NR_ftruncate,
    __NR_truncate,
    __NR_fallocate,
    __NR_mkdirat,
    __NR_unlinkat,
    __NR_renameat,
    __NR_linkat,
    __NR_symlinkat,
    __NR_fchmod,
    __NR_fchmodat,
    __NR_utimensat,
    __NR_umask,
    __NR_fadvise64,
    __NR_sendfile,
    __NR_copy_file_range,
    __NR_sync_file_range,
    __NR_set_robust_list,
    __NR_get_robust_list,
    __NR_set_tid_address,
    __NR_exit,
    __NR_exit_group,
    __NR_gettid,
    __NR_getpid,
    __NR_getppid,
    __NR_getuid,
    __NR_geteuid,
    __NR_getgid,
    __NR_getegid,
    __NR_getgroups,
    __NR_getresuid,
    __NR_getresgid,
    __NR_getpgid,
    __NR_getsid,
    __NR_getcpu,
    __NR_rt_sigaction,
    __NR_rt_sigprocmask,
    __NR_rt_sigreturn,
    __NR_rt_sigsuspend,
    __NR_rt_sigtimedwait,
    __NR_sigaltstack,
    __NR_clock_getres,
    __NR_gettimeofday,
    __NR_times,
    __NR_getrusage,
    __NR_sched_getaffinity,
    __NR_sched_setaffinity,
    __NR_sched_getparam,
    __NR_sched_setparam,
    __NR_sched_getscheduler,
    __NR_sched_setscheduler,
    __NR_sched_get_priority_max,
    __NR_sched_get_priority_min,
    __NR_sched_getattr,
    __NR_sched_setattr,
    __NR_getpriority,
    __NR_ioprio_get,
    __NR_getrandom,
    __NR_uname,
    __NR_sysinfo,
    __NR_prctl,
    __NR_getrlimit,
    __NR_eventfd2,
    __NR_timerfd_create,
    __NR_timerfd_settime,
    __NR_timerfd_gettime,
    __NR_signalfd4,
    __NR_timer_create,
    __NR_timer_settime,
    __NR_timer_gettime,
    __NR_timer_delete,
    __NR_getitimer,
    __NR_setitimer,
    __NR_socketpair,
    __NR_connect,
    __NR_bind,
    __NR_accept4,
    __NR_sendmmsg,
    __NR_recvmmsg,
    __NR_shutdown,
    __NR_getsockname,
    __NR_getpeername,
    __NR_getsockopt,
    __NR_setsockopt,
    __NR_restart_syscall,
    __NR_seccomp,
    __NR_memfd_create,
    __NR_mlock2,
    __NR_statx,
    __NR_renameat2,
#ifdef __NR_rseq
    __NR_rseq,
#endif
#ifdef __NR_close_range
    __NR_close_range,
#endif
#ifdef __NR_faccessat2
    __NR_faccessat2,
#endif
#ifdef __NR_openat2
    __NR_openat2,
#endif
#ifdef __NR_epoll_pwait2
    __NR_epoll_pwait2,
#endif
#ifdef __NR_futex_waitv
    __NR_futex_waitv,
#endif
// The older calls x86_64 keeps besides the generic ones.
#ifdef __NR_open
    __NR_open,
    __NR_stat,
    __NR_lstat,
    __NR_access,
    __NR_pipe,
    __NR_dup2,
    __NR_poll,
    __NR_select,
    __NR_readlink,
    __NR_mkdir,
    __NR_rmdir,
    __NR_unlink,
    __NR_rename,
    __NR_link,
    __NR_symlink,
    __NR_chmod,
    __NR_getdents,
    __NR_epoll_create,
    __NR_epoll_wait,
    __NR_eventfd,
    __NR_signalfd,
    __NR_alarm,
    __NR_pause,
    __NR_time,
    __NR_arch_prctl,
    __NR_getpgrp,
    __NR_setrlimit,
    __NR_accept,
#endif
};

// What standard allows besides: child processes (without exec they can only run the same
// program), waiting for them and signalling processes of the same user. Strict refuses them
// with EPERM, and signals only this process (tgkill, rt_sigqueueinfo).
constexpr std::array kStandardOnly = {
    __NR_wait4, __NR_waitid, __NR_kill, __NR_tkill,
#ifdef __NR_fork
    __NR_fork,  __NR_vfork,
#endif
};

// Namespaces a child would get (CLONE_NEWUSER would give it capabilities there, and with them
// kernel interfaces such as nf_tables): standard refuses them.
constexpr std::uint32_t kNamespaceFlags = CLONE_NEWUSER | CLONE_NEWNET | CLONE_NEWNS |
                                          CLONE_NEWPID | CLONE_NEWIPC | CLONE_NEWUTS |
                                          CLONE_NEWCGROUP;

// Instructions of the filter.
class Program {
 public:
  void load_arch() { add(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, arch))); }
  void load_nr() { add(BPF_STMT(BPF_LD | BPF_W | BPF_ABS, offsetof(seccomp_data, nr))); }
  // The low 32 bits of argument `index` (little endian).
  void load_arg(int index) {
    add(BPF_STMT(BPF_LD | BPF_W | BPF_ABS,
                 static_cast<std::uint32_t>(offsetof(seccomp_data, args) +
                                            (static_cast<std::size_t>(index) * 8U))));
  }
  void ret(std::uint32_t action) { add(BPF_STMT(BPF_RET | BPF_K, action)); }
  // The accumulator equal to `value`: return `action`; otherwise go on.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): a value, then what it returns.
  void when(std::uint32_t value, std::uint32_t action) {
    add(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, value, 0, 1));
    ret(action);
  }
  // System call `nr`: `on_match` when the low 32 bits of argument `index` are one of
  // `values`, else `otherwise`. The accumulator must hold the call number.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): a call, its argument, two actions.
  void by_arg(std::uint32_t nr, int index, std::initializer_list<std::uint32_t> values,
              std::uint32_t on_match, std::uint32_t otherwise) {
    const auto count = static_cast<std::uint8_t>(values.size());
    add(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, nr, 0, static_cast<std::uint8_t>(count + 3)));
    load_arg(index);
    std::uint8_t left = count;
    for (const std::uint32_t value : values) {
      add(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, value, left, 0));
      --left;
    }
    ret(otherwise);
    ret(on_match);
  }
  // System call `nr`: `on_set` when argument `index` has a bit of `mask`, else `otherwise`.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): a call, its argument, two actions.
  void by_flags(std::uint32_t nr, int index, std::uint32_t mask, std::uint32_t on_set,
                std::uint32_t otherwise) {
    add(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, nr, 0, 4));
    load_arg(index);
    add(BPF_JUMP(BPF_JMP | BPF_JSET | BPF_K, mask, 1, 0));
    ret(otherwise);
    ret(on_set);
  }
  void add(sock_filter instruction) { code_.push_back(instruction); }
  std::vector<sock_filter>& code() noexcept { return code_; }

 private:
  std::vector<sock_filter> code_;
};

constexpr std::uint32_t errno_action(int code) {
  return SECCOMP_RET_ERRNO | (static_cast<std::uint32_t>(code) & SECCOMP_RET_DATA);
}

std::vector<sock_filter> build_filter(const SandboxPolicy& policy) {
  const bool strict = policy.level == SandboxLevel::Strict;
  const std::uint32_t refuse = errno_action(EPERM);
  Program p;
  // Another architecture's calls (numbers mean other calls there) end the process.
  p.load_arch();
  p.add(BPF_JUMP(BPF_JMP | BPF_JEQ | BPF_K, kAuditArch, 1, 0));
  p.ret(SECCOMP_RET_KILL_PROCESS);
  p.load_nr();
#ifdef __x86_64__
  // x32 calls: the same numbers with bit 30 set.
  p.add(BPF_JUMP(BPF_JMP | BPF_JGE | BPF_K, 0x40000000U, 0, 1));
  p.ret(SECCOMP_RET_KILL_PROCESS);
#endif
  p.when(__NR_execve, refuse);
  p.when(__NR_execveat, refuse);
  if (policy.network != SandboxNetwork::Any) {
    p.when(__NR_listen, refuse);
  }
  if (strict && policy.network == SandboxNetwork::None) {
    // No connection to a Unix socket other than the engine's, already connected.
    p.when(__NR_connect, refuse);
  }
  // The C library falls back to clone (inspectable: its flags are an argument).
  p.when(__NR_clone3, errno_action(ENOSYS));
  const std::uint32_t allow = SECCOMP_RET_ALLOW;
  if (policy.network == SandboxNetwork::None) {
    // No new socket but AF_ALG for the host's own SHA-256 check of a pinned library; Unix
    // sockets would reach local services (D-Bus, systemd, Docker) that start programs.
    if (policy.kernel_crypto) {
      p.by_arg(__NR_socket, 0, {AF_ALG}, allow, refuse);
    } else {
      p.when(__NR_socket, refuse);
    }
  } else {
    p.when(__NR_socket, allow);
  }
  // No input pushed into a terminal the process can read (TIOCSTI, TIOCLINUX).
  p.by_arg(__NR_ioctl, 1, {TIOCSTI, TIOCLINUX}, refuse, allow);
  // Resource limits and priorities of this process only (0 = itself, or its own ID): not the
  // engine's or another process's of the user.
  const auto self = static_cast<std::uint32_t>(getpid());
  p.by_arg(__NR_prlimit64, 0, {0, self}, allow, refuse);
  p.by_arg(__NR_setpriority, 0, {PRIO_PROCESS}, allow, refuse);
  if (strict) {
    // Threads only; signals to this process only.
    p.by_flags(__NR_clone, 0, CLONE_THREAD, allow, refuse);
    p.by_arg(__NR_tgkill, 0, {self}, allow, refuse);
    p.by_arg(__NR_rt_sigqueueinfo, 0, {self}, allow, refuse);
    for (const auto nr : kStandardOnly) {
      p.when(static_cast<std::uint32_t>(nr), refuse);
    }
  } else {
    p.by_flags(__NR_clone, 0, kNamespaceFlags, refuse, allow);
    p.when(__NR_tgkill, allow);
    p.when(__NR_rt_sigqueueinfo, allow);
    for (const auto nr : kStandardOnly) {
      p.when(static_cast<std::uint32_t>(nr), allow);
    }
  }
  for (const auto nr : kAllowed) {
    p.when(static_cast<std::uint32_t>(nr), SECCOMP_RET_ALLOW);
  }
  p.ret(strict ? SECCOMP_RET_KILL_PROCESS : refuse);
  return std::move(p.code());
}

bool install_filter(const SandboxPolicy& policy, SandboxReport& report) {
  std::vector<sock_filter> code = build_filter(policy);
  sock_fprog program{};
  program.len = static_cast<unsigned short>(code.size());
  program.filter = code.data();
  const long installed =
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the syscall API.
      syscall(SYS_seccomp, SECCOMP_SET_MODE_FILTER, SECCOMP_FILTER_FLAG_TSYNC, &program);
  if (installed != 0) {
    // TSYNC: a positive result is a thread that could not take the filter.
    report.unsupported.push_back(
        (installed > 0
             ? "seccomp-bpf: thread " + std::to_string(installed) + " could not be synchronized"
             : os_error("seccomp-bpf: seccomp(SECCOMP_SET_MODE_FILTER)", errno)) +
        "; exec and the network are not filtered");
    return false;
  }
  const bool strict = policy.level == SandboxLevel::Strict;
  const std::string arch = std::string(" (seccomp-bpf, ") + kArchName + ")";
  if (!strict) {
    report.applied.push_back("no new namespace for a child (clone with CLONE_NEW*: EPERM)" + arch);
  }
  report.applied.push_back(std::string("system call allowlist: others ") +
                           (strict ? "end the process" : "fail with EPERM") + arch);
  report.applied.push_back("no program started (execve, execveat: EPERM)" + arch);
  if (policy.network == SandboxNetwork::None) {
    report.applied.push_back(std::string("network none: no new socket") +
                             (policy.kernel_crypto ? " but AF_ALG (SHA-256 check)" : "") + arch);
  }
  report.applied.push_back(
      "resource limits and priorities of this process only (prlimit64, setpriority)" + arch);
  if (policy.network != SandboxNetwork::Any) {
    report.applied.push_back("no listening socket (listen: EPERM)" + arch);
  }
  if (strict) {
    report.applied.push_back("threads only, no child process (clone without CLONE_THREAD: EPERM)" +
                             arch);
    report.applied.push_back("signals to this process only (kill, tkill: EPERM)" + arch);
    if (policy.network == SandboxNetwork::None) {
      report.applied.push_back("no new connection, Unix sockets included (connect: EPERM)" + arch);
    }
  }
  return true;
}

#else

bool install_filter(const SandboxPolicy& /*policy*/, SandboxReport& report) {
  report.unsupported.emplace_back(
      "seccomp-bpf: no allowlist for this architecture (x86_64 and little-endian aarch64 "
      "only); exec and the network are not filtered");
  return false;
}

#endif

}  // namespace

SandboxReport apply_sandbox_to_self(const SandboxPolicy& policy) {
  SandboxReport report;
  if (policy.level == SandboxLevel::None) {
    report.enforced = true;
    return report;
  }
  if (policy.network == SandboxNetwork::None) {
    isolate_network(report);
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the prctl API.
  if (prctl(PR_SET_NO_NEW_PRIVS, 1, 0, 0, 0) != 0) {
    report.unsupported.push_back(os_error("no_new_privs: prctl(PR_SET_NO_NEW_PRIVS)", errno));
    return report;
  }
  report.applied.emplace_back("no privilege gain (no_new_privs)");
  const bool paths = restrict_paths(policy, report);
  const bool filtered = install_filter(policy, report);
  report.enforced = paths && filtered;
  return report;
}

}  // namespace fe::platform
