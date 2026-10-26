// Platform CPU topology, thread affinity and QoS. The only place that calls OS scheduling
// and topology APIs (sched_*, sysfs, GetLogicalProcessorInformationEx, SetThreadGroupAffinity,
// sysctl, pthread QoS, thread names). One implementation per platform is compiled (cpu_linux.cpp,
// cpu_windows.cpp, cpu_darwin.cpp, cpu_generic.cpp); linux_topology.cpp is compiled
// everywhere so its parser can be tested on any host.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/status.h"

namespace fe::platform {

// What the platform can do with threads (see flowengine/cpu.h, "Modes").
struct CpuSupport {
  // Restrict: hard binding plus an effective-set query.
  bool exact_binding = false;
  // Prefer can name CPUs (initial placement / ideal processor).
  bool cpu_hints = false;
  // Prefer can name a core class only, expressed as a QoS class.
  bool class_hints = false;
  // The OS may revoke bindings at run time.
  bool revocable = false;
  // current_cpu() works.
  bool current_cpu = false;
  // apply_current_thread_qos() works.
  bool qos = false;
  // A CpuTopology::source value.
  const char* name = "generic";
};

CpuSupport cpu_support() noexcept;

// Topology of this machine as the process sees it (FR-CPU-001).
CpuTopology discover_cpu_topology();

// Binds the calling thread to `cpus` (Restrict). `worker` numbers the domain's workers, for
// sets a single thread cannot hold (Windows processor groups). Fails with the OS error.
Status bind_current_thread(const std::vector<std::uint32_t>& cpus, std::uint32_t worker);
// Prefer hint for the calling thread: a CPU of `cpus` picked by `worker` (never restricts
// migration). Returns a note when the hint could not be given ("" otherwise).
std::string hint_current_thread(const std::vector<std::uint32_t>& cpus, std::uint32_t worker);
// Lets the calling thread run on `cpus` again (undoes a failed binding).
Status unbind_current_thread(const std::vector<std::uint32_t>& cpus);
// The calling thread's affinity, increasing IDs; empty when it cannot be queried.
std::vector<std::uint32_t> current_thread_affinity();
// The CPU the calling thread runs on, -1 when unknown.
std::int32_t current_cpu() noexcept;
// Applies `qos` to the calling thread and returns the class in effect; `note` explains a
// difference.
ThreadQos apply_current_thread_qos(ThreadQos qos, std::string& note);
// Gives the calling thread `name` (ASCII) as its OS name, truncated to the platform's limit
// (15 characters on Linux/Android); false where threads cannot be named.
bool set_current_thread_name(const std::string& name) noexcept;

// ---- Linux sysfs / procfs parsing (linux_topology.cpp, every platform) ----

// Reads the topology below `root` ("/" on a live system; a fixture directory in tests):
// sys/devices/system/cpu/{possible,present,online}, cpuN/topology/{thread_siblings_list,
// physical_package_id}, cpuN/cache/indexK/{level,type,shared_cpu_list},
// cpuN/cpu_capacity, sys/devices/{cpu_core,cpu_atom}/cpus, sys/devices/system/node/
// {online,nodeK/cpulist}, proc/self/cgroup and the cgroup cpuset files below sys/fs/cgroup
// (v2 cpuset.cpus.effective, v1 cpuset/.../cpuset.effective_cpus or cpuset.cpus). Missing
// files are noted, never fatal. `affinity` is the process affinity mask (null = every CPU).
CpuTopology read_linux_topology(const std::string& root,
                                const std::vector<std::uint32_t>* affinity);

}  // namespace fe::platform
