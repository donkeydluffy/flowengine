// Linux and Android: sysfs topology, sched_setaffinity binding of the calling thread,
// sched_getcpu, per-thread nice values, pthread_setname_np.
#ifndef _GNU_SOURCE
#define _GNU_SOURCE  // NOLINT(bugprone-reserved-identifier): CPU_* macros, sched_getcpu
#endif

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/status.h"

#include "platform/cpu.h"
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>

namespace fe::platform {
namespace {

using CpuList = std::vector<std::uint32_t>;

// A dynamically sized cpu_set_t (CPU_ALLOC) for IDs below `cpus`.
class CpuMask {
 public:
  explicit CpuMask(std::uint32_t cpus)
      : cpus_(cpus), size_(CPU_ALLOC_SIZE(cpus)), set_(CPU_ALLOC(cpus)) {
    if (set_ != nullptr) {
      CPU_ZERO_S(size_, set_);  // NOLINT: libc macro
    }
  }
  CpuMask(const CpuMask&) = delete;
  CpuMask& operator=(const CpuMask&) = delete;
  CpuMask(CpuMask&&) = delete;
  CpuMask& operator=(CpuMask&&) = delete;
  ~CpuMask() {
    if (set_ != nullptr) {
      CPU_FREE(set_);  // NOLINT: libc macro
    }
  }

  bool valid() const noexcept { return set_ != nullptr; }
  std::size_t size() const noexcept { return size_; }
  cpu_set_t* get() noexcept { return set_; }

  void add(std::uint32_t id) noexcept {
    if (id < cpus_) {
      CPU_SET_S(id, size_, set_);  // NOLINT: libc macro
    }
  }
  CpuList ids() const {
    CpuList out;
    for (std::uint32_t id = 0; id < cpus_; ++id) {
      if (CPU_ISSET_S(id, size_, set_)) {  // NOLINT: libc macro
        out.push_back(id);
      }
    }
    return out;
  }

 private:
  std::uint32_t cpus_;
  std::size_t size_;
  cpu_set_t* set_;
};

std::string os_error(const char* what, int error) {
  return std::string(what) + " failed: " + std::strerror(error);  // NOLINT(concurrency-mt-unsafe)
}

// The calling thread's affinity; nullopt-like empty list on failure. Grows the mask until
// the kernel's fits.
CpuList thread_affinity() {
  for (std::uint32_t cpus = 1024; cpus <= kMaxCpuId; cpus *= 2) {
    CpuMask mask(cpus);
    if (!mask.valid()) {
      return {};
    }
    if (sched_getaffinity(0, mask.size(), mask.get()) == 0) {
      return mask.ids();
    }
    if (errno != EINVAL) {
      return {};
    }
  }
  return {};
}

Status set_affinity(const CpuList& cpus) {
  if (cpus.empty()) {
    return invalid_argument_error("empty CPU set");
  }
  CpuMask mask(cpus.back() + 1);
  if (!mask.valid()) {
    return resource_exhausted_error("cannot allocate a CPU mask");
  }
  for (const std::uint32_t id : cpus) {
    mask.add(id);
  }
  if (sched_setaffinity(0, mask.size(), mask.get()) != 0) {
    return {StatusCode::FailedPrecondition, os_error("sched_setaffinity", errno)};
  }
  return {};
}

}  // namespace

CpuSupport cpu_support() noexcept {
  CpuSupport support;
  support.exact_binding = true;
  support.cpu_hints = true;
  support.current_cpu = true;
  support.qos = true;
#ifdef __ANDROID__
  support.revocable = true;
  support.name = "android";
#else
  support.name = "linux";
#endif
  return support;
}

CpuTopology discover_cpu_topology() {
  const CpuList affinity = thread_affinity();
  CpuTopology topology = read_linux_topology("/", affinity.empty() ? nullptr : &affinity);
  if (affinity.empty()) {
    topology.notes.emplace_back("sched_getaffinity failed: the affinity mask is not known");
  }
  return topology;
}

Status bind_current_thread(const CpuList& cpus, std::uint32_t /*worker*/) {
  return set_affinity(cpus);
}

std::string hint_current_thread(const CpuList& cpus, std::uint32_t worker) {
  if (cpus.empty()) {
    return {};
  }
  // No soft affinity exists: move the thread onto its CPU, then widen the mask again so the
  // scheduler may migrate it (initial placement).
  const CpuList saved = thread_affinity();
  if (saved.empty()) {
    return "the affinity mask cannot be read: no initial placement";
  }
  const Status placed = set_affinity({cpus[worker % cpus.size()]});
  const Status restored = set_affinity(saved);
  if (!restored.ok()) {
    return "restoring the affinity mask after initial placement: " + restored.message();
  }
  return placed.ok() ? std::string() : "initial placement: " + placed.message();
}

Status unbind_current_thread(const CpuList& cpus) {
  return set_affinity(cpus);
}

CpuList current_thread_affinity() {
  return thread_affinity();
}

std::int32_t current_cpu() noexcept {
  return static_cast<std::int32_t>(sched_getcpu());
}

ThreadQos apply_current_thread_qos(ThreadQos qos, std::string& note) {
  int nice = 0;
  switch (qos) {
    case ThreadQos::Default:
      return qos;
    case ThreadQos::Background:
      nice = 19;
      break;
    case ThreadQos::Low:
      nice = 10;
      break;
    case ThreadQos::High:
      nice = -5;
      break;
  }
  // A thread's nice value applies to that thread only (its TID).
  const auto tid =
      static_cast<id_t>(syscall(SYS_gettid));  // NOLINT(cppcoreguidelines-pro-type-vararg)
  if (setpriority(PRIO_PROCESS, tid, nice) != 0) {
    const int error = errno;
    note = "QoS " + std::string(thread_qos_name(qos)) + " (nice " + std::to_string(nice) +
           ") refused: " + os_error("setpriority", error) +
           (nice < 0 ? " (raising priority needs CAP_SYS_NICE or RLIMIT_NICE)" : "") +
           "; the worker keeps the default priority";
    return ThreadQos::Default;
  }
  return qos;
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
bool set_current_thread_name(const std::string& name) noexcept {
  constexpr std::size_t kMaxName = 15;  // TASK_COMM_LEN - 1
  return pthread_setname_np(pthread_self(), name.substr(0, kMaxName).c_str()) == 0;
}

}  // namespace fe::platform
