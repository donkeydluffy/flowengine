// Windows: GetLogicalProcessorInformationEx topology, processor-group affinity of the calling
// thread, ideal processors, thread priorities, thread descriptions. CPU IDs are group x 64 + index
// in the group.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <string>
#include <thread>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/status.h"

#include "platform/cpu.h"
#include <windows.h>

namespace fe::platform {
namespace {

using CpuList = std::vector<std::uint32_t>;

constexpr std::uint32_t kGroupWidth = 64;

std::uint32_t cpu_id(WORD group, unsigned bit) {
  return static_cast<std::uint32_t>(group) * kGroupWidth + bit;
}

CpuList ids_of(const GROUP_AFFINITY& affinity) {
  CpuList ids;
  for (unsigned bit = 0; bit < sizeof(KAFFINITY) * 8; ++bit) {
    if ((affinity.Mask >> bit) & 1U) {
      ids.push_back(cpu_id(affinity.Group, bit));
    }
  }
  return ids;
}

std::string last_error(const char* what) {
  return std::string(what) + " failed (error " + std::to_string(GetLastError()) + ")";
}

// CPUs of `cpus` in processor group `group`, as a mask.
KAFFINITY mask_in_group(const CpuList& cpus, WORD group) {
  KAFFINITY mask = 0;
  for (const std::uint32_t id : cpus) {
    if (id / kGroupWidth == group && id % kGroupWidth < sizeof(KAFFINITY) * 8) {
      mask |= static_cast<KAFFINITY>(1) << (id % kGroupWidth);
    }
  }
  return mask;
}

std::vector<WORD> groups_of(const CpuList& cpus) {
  std::vector<WORD> groups;
  for (const std::uint32_t id : cpus) {
    const auto group = static_cast<WORD>(id / kGroupWidth);
    if (std::find(groups.begin(), groups.end(), group) == groups.end()) {
      groups.push_back(group);
    }
  }
  std::sort(groups.begin(), groups.end());
  return groups;
}

Status set_group_affinity(const CpuList& cpus, WORD group) {
  GROUP_AFFINITY affinity{};
  affinity.Group = group;
  affinity.Mask = mask_in_group(cpus, group);
  if (affinity.Mask == 0) {
    return invalid_argument_error("no CPU of the set in processor group " + std::to_string(group));
  }
  if (!SetThreadGroupAffinity(GetCurrentThread(), &affinity, nullptr)) {
    return {StatusCode::FailedPrecondition, last_error("SetThreadGroupAffinity")};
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
  support.name = "windows";
  return support;
}

CpuTopology discover_cpu_topology() {
  CpuTopology topology;
  topology.source = "windows";
  DWORD length = 0;
  GetLogicalProcessorInformationEx(RelationAll, nullptr, &length);
  std::vector<std::uint64_t> storage((length + sizeof(std::uint64_t) - 1) / sizeof(std::uint64_t));
  auto* first = reinterpret_cast<SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(storage.data());
  std::map<std::uint32_t, LogicalCpu> cpus;
  std::map<std::uint32_t, BYTE> efficiency;
  struct Cache {
    BYTE level;
    GROUP_AFFINITY mask;
  };
  std::vector<Cache> caches;
  if (length == 0 || !GetLogicalProcessorInformationEx(RelationAll, first, &length)) {
    topology.notes.push_back(last_error("GetLogicalProcessorInformationEx"));
  } else {
    std::uint32_t cores = 0;
    std::uint32_t packages = 0;
    const auto* bytes = reinterpret_cast<const unsigned char*>(storage.data());
    for (DWORD offset = 0; offset < length;) {
      const auto* info =
          reinterpret_cast<const SYSTEM_LOGICAL_PROCESSOR_INFORMATION_EX*>(bytes + offset);
      offset += info->Size;
      switch (info->Relationship) {
        case RelationProcessorCore: {
          const GROUP_AFFINITY* masks = info->Processor.GroupMask;
          for (WORD g = 0; g < info->Processor.GroupCount; ++g) {
            for (const std::uint32_t id : ids_of(masks[g])) {
              LogicalCpu& cpu = cpus[id];
              cpu.id = id;
              cpu.core = cores;
              efficiency[id] = info->Processor.EfficiencyClass;
            }
          }
          ++cores;
          break;
        }
        case RelationProcessorPackage: {
          const GROUP_AFFINITY* masks = info->Processor.GroupMask;
          for (WORD g = 0; g < info->Processor.GroupCount; ++g) {
            for (const std::uint32_t id : ids_of(masks[g])) {
              cpus[id].package = packages;
            }
          }
          ++packages;
          break;
        }
        case RelationNumaNode:
          for (const std::uint32_t id : ids_of(info->NumaNode.GroupMask)) {
            cpus[id].numa_node = static_cast<std::int32_t>(info->NumaNode.NodeNumber);
          }
          break;
        case RelationCache:
          if (info->Cache.Type != CacheInstruction) {
            caches.push_back({info->Cache.Level, info->Cache.GroupMask});
          }
          break;
        default:
          break;
      }
    }
  }
  BYTE llc_level = 0;
  for (const Cache& cache : caches) {
    llc_level = std::max(llc_level, cache.level);
  }
  std::int32_t llc = 0;
  for (const Cache& cache : caches) {
    if (cache.level != llc_level) {
      continue;
    }
    for (const std::uint32_t id : ids_of(cache.mask)) {
      cpus[id].llc = llc;
    }
    ++llc;
  }
  // EfficiencyClass: higher is faster; all equal on non-hybrid CPUs.
  BYTE top = 0;
  BYTE bottom = 0xFF;
  for (const auto& entry : efficiency) {
    top = std::max(top, entry.second);
    bottom = std::min(bottom, entry.second);
  }
  if (top != bottom) {
    for (const auto& entry : efficiency) {
      cpus[entry.first].core_class =
          entry.second == top ? CoreClass::Performance : CoreClass::Efficiency;
    }
  }
  // Allowed CPUs: a process confined to one processor group has an affinity mask there;
  // a multi-group process may run anywhere.
  USHORT group_count = 0;
  GetProcessGroupAffinity(GetCurrentProcess(), &group_count, nullptr);
  std::vector<USHORT> groups(group_count == 0 ? 1 : group_count);
  group_count = static_cast<USHORT>(groups.size());
  if (GetProcessGroupAffinity(GetCurrentProcess(), &group_count, groups.data()) &&
      group_count == 1) {
    DWORD_PTR process_mask = 0;
    DWORD_PTR system_mask = 0;
    if (GetProcessAffinityMask(GetCurrentProcess(), &process_mask, &system_mask)) {
      GROUP_AFFINITY affinity{};
      affinity.Group = groups[0];
      affinity.Mask = static_cast<KAFFINITY>(process_mask);
      const CpuList allowed = ids_of(affinity);
      for (auto& entry : cpus) {
        entry.second.in_affinity_mask =
            std::binary_search(allowed.begin(), allowed.end(), entry.first);
      }
    }
  }
  for (auto& entry : cpus) {
    topology.cpus.push_back(entry.second);
  }
  if (topology.cpus.empty()) {
    const unsigned count = std::max(1U, std::thread::hardware_concurrency());
    for (std::uint32_t id = 0; id < count; ++id) {
      LogicalCpu cpu;
      cpu.id = id;
      cpu.core = id;
      topology.cpus.push_back(cpu);
    }
  }
  return topology;
}

Status bind_current_thread(const CpuList& cpus, std::uint32_t worker) {
  // A thread holds one processor group: a set spanning several is split across workers.
  const std::vector<WORD> groups = groups_of(cpus);
  if (groups.empty()) {
    return invalid_argument_error("empty CPU set");
  }
  return set_group_affinity(cpus, groups[worker % groups.size()]);
}

std::string hint_current_thread(const CpuList& cpus, std::uint32_t worker) {
  if (cpus.empty()) {
    return {};
  }
  const std::uint32_t id = cpus[worker % cpus.size()];
  PROCESSOR_NUMBER number{};
  number.Group = static_cast<WORD>(id / kGroupWidth);
  number.Number = static_cast<BYTE>(id % kGroupWidth);
  if (!SetThreadIdealProcessorEx(GetCurrentThread(), &number, nullptr)) {
    return last_error("SetThreadIdealProcessorEx");
  }
  return {};
}

Status unbind_current_thread(const CpuList& cpus) {
  GROUP_AFFINITY current{};
  if (!GetThreadGroupAffinity(GetCurrentThread(), &current)) {
    return {StatusCode::FailedPrecondition, last_error("GetThreadGroupAffinity")};
  }
  return set_group_affinity(cpus, current.Group);
}

CpuList current_thread_affinity() {
  GROUP_AFFINITY current{};
  if (!GetThreadGroupAffinity(GetCurrentThread(), &current)) {
    return {};
  }
  return ids_of(current);
}

std::int32_t current_cpu() noexcept {
  PROCESSOR_NUMBER number{};
  GetCurrentProcessorNumberEx(&number);
  return static_cast<std::int32_t>(cpu_id(number.Group, number.Number));
}

ThreadQos apply_current_thread_qos(ThreadQos qos, std::string& note) {
  int priority = THREAD_PRIORITY_NORMAL;
  switch (qos) {
    case ThreadQos::Default:
      return qos;
    case ThreadQos::Background:
      priority = THREAD_PRIORITY_LOWEST;
      break;
    case ThreadQos::Low:
      priority = THREAD_PRIORITY_BELOW_NORMAL;
      break;
    case ThreadQos::High:
      priority = THREAD_PRIORITY_ABOVE_NORMAL;
      break;
  }
  // Thread priorities within the process's priority class need no privilege; the class
  // itself is never changed.
  if (!SetThreadPriority(GetCurrentThread(), priority)) {
    note = "QoS " + std::string(thread_qos_name(qos)) +
           " refused: " + last_error("SetThreadPriority") +
           "; the worker keeps the default priority";
    return ThreadQos::Default;
  }
  return qos;
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
bool set_current_thread_name(const std::string& name) noexcept {
  // SetThreadDescription exists from Windows 10 1607 on: looked up, so older systems load.
  using SetDescription = HRESULT(WINAPI*)(HANDLE, PCWSTR);
  const HMODULE kernel = GetModuleHandleW(L"kernel32.dll");
  const auto set =
      kernel != nullptr
          ? reinterpret_cast<SetDescription>(GetProcAddress(kernel, "SetThreadDescription"))
          : nullptr;
  if (set == nullptr) {
    return false;
  }
  const std::wstring wide(name.begin(), name.end());  // the name is ASCII
  return SUCCEEDED(set(GetCurrentThread(), wide.c_str()));
}

}  // namespace fe::platform
