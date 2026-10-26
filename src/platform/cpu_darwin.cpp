// macOS and iOS: sysctl topology (synthetic CPU IDs, performance levels as core classes) and
// pthread QoS classes and thread names. Darwin offers no thread-to-CPU binding and no CPU
// numbering.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/status.h"

#include "platform/cpu.h"
#include <TargetConditionals.h>
#include <pthread.h>
#include <pthread/qos.h>
#include <sys/sysctl.h>
#include <sys/types.h>

namespace fe::platform {
namespace {

using CpuList = std::vector<std::uint32_t>;

int read_int(const std::string& name, int fallback) {
  int value = 0;
  std::size_t length = sizeof(value);
  if (sysctlbyname(name.c_str(), &value, &length, nullptr, 0) != 0 || value <= 0) {
    return fallback;
  }
  return value;
}

}  // namespace

CpuSupport cpu_support() noexcept {
  CpuSupport support;
  support.class_hints = true;
  support.qos = true;
#if defined(TARGET_OS_IPHONE) && TARGET_OS_IPHONE
  support.name = "ios";
#else
  support.name = "macos";
#endif
  return support;
}

CpuTopology discover_cpu_topology() {
  CpuTopology topology;
  topology.source = "darwin-sysctl";
  topology.notes.emplace_back(
      "CPU IDs are synthetic (performance cores first): macOS/iOS expose no CPU numbering");
  const int fallback = static_cast<int>(std::max(1U, std::thread::hardware_concurrency()));
  const int logical = read_int("hw.logicalcpu", fallback);
  const int levels = read_int("hw.nperflevels", 0);
  std::uint32_t next_id = 0;
  std::uint32_t next_core = 0;
  std::int32_t next_llc = 0;
  // Adds `cores` cores of `threads` logical CPUs each, `per_llc` logical CPUs per cache.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): cores, threads per core, per cache.
  const auto add = [&](int cores, int threads, int per_llc, CoreClass core_class) {
    for (int core = 0; core < cores; ++core) {
      for (int thread = 0; thread < threads; ++thread) {
        LogicalCpu cpu;
        cpu.id = next_id;
        cpu.core = next_core;
        const int index = (core * threads) + thread;
        cpu.llc = next_llc + (index / std::max(1, per_llc));
        cpu.core_class = core_class;
        topology.cpus.push_back(cpu);
        ++next_id;
      }
      ++next_core;
    }
    const int group = std::max(1, per_llc);
    next_llc += ((cores * threads) + group - 1) / group;
  };
  if (levels >= 1) {
    for (int level = 0; level < levels; ++level) {
      const std::string prefix = "hw.perflevel" + std::to_string(level) + ".";
      const int level_logical = read_int(prefix + "logicalcpu", 0);
      const int level_physical = read_int(prefix + "physicalcpu", level_logical);
      if (level_logical == 0 || level_physical == 0) {
        continue;
      }
      const int per_l2 = read_int(prefix + "cpusperl2", level_logical);
      CoreClass core_class = CoreClass::Any;
      if (levels > 1) {
        core_class = level == 0 ? CoreClass::Performance : CoreClass::Efficiency;
      }
      add(level_physical, std::max(1, level_logical / level_physical), per_l2, core_class);
    }
  }
  if (topology.cpus.empty()) {
    const int physical = read_int("hw.physicalcpu", logical);
    add(physical, std::max(1, logical / std::max(1, physical)), logical, CoreClass::Any);
    topology.notes.emplace_back("no performance levels reported: core classes are unknown");
  }
  topology.notes.emplace_back("no NUMA information");
  return topology;
}

Status bind_current_thread(const CpuList& /*cpus*/, std::uint32_t /*worker*/) {
  return {StatusCode::Unimplemented, "macOS/iOS cannot bind threads to CPUs"};
}

std::string hint_current_thread(const CpuList& /*cpus*/, std::uint32_t /*worker*/) {
  return {};  // core classes are hinted through the QoS class
}

Status unbind_current_thread(const CpuList& /*cpus*/) {
  return {};
}

CpuList current_thread_affinity() {
  return {};
}

std::int32_t current_cpu() noexcept {
  return -1;
}

ThreadQos apply_current_thread_qos(ThreadQos qos, std::string& note) {
  qos_class_t qos_class = QOS_CLASS_DEFAULT;
  switch (qos) {
    case ThreadQos::Default:
      return qos;
    case ThreadQos::Background:
      qos_class = QOS_CLASS_BACKGROUND;
      break;
    case ThreadQos::Low:
      qos_class = QOS_CLASS_UTILITY;
      break;
    case ThreadQos::High:
      qos_class = QOS_CLASS_USER_INITIATED;
      break;
  }
  const int error = pthread_set_qos_class_self_np(qos_class, 0);
  if (error != 0) {
    note = "QoS " + std::string(thread_qos_name(qos)) +
           " refused (pthread_set_qos_class_self_np error " + std::to_string(error) +
           "); the worker keeps the default QoS";
    return ThreadQos::Default;
  }
  return qos;
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
bool set_current_thread_name(const std::string& name) noexcept {
  constexpr std::size_t kMaxName = 63;  // MAXTHREADNAMESIZE - 1
  return pthread_setname_np(name.substr(0, kMaxName).c_str()) == 0;
}

}  // namespace fe::platform
