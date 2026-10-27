// CPU topology, placement and thread QoS of execution domains (PRD §12.4-§12.6).
//
// Topology (FR-CPU-001). cpu_topology() describes the CPUs as this process sees them, after
// hwloc's object model flattened to one record per logical CPU (processing unit): its
// physical core, package, NUMA node, last-level-cache group and core class. A CPU is
// allowed when it is online, in the process affinity mask and, on Linux, in the cgroup
// cpuset of the process. IDs are the OS numbering: "cpuN" on Linux/Android, processor group
// x 64 + index within the group on Windows. macOS and iOS expose no CPU numbering: their
// IDs are synthetic (performance cores first) and only count and core-class selectors are
// meaningful there.
//
// Placement (FR-CPU-002..006). An execution domain (ExecutionDomainOptions, flowengine/
// engine.h) carries a PlacementMode, a CpuSelector and a CpuFailurePolicy. They belong to
// the deployment (EngineOptions / the deployment document): graphs only name abstract
// domains (NodeOptions::domain), never CPU numbers. Resolution of a selector
// (resolve_cpu_selector()) is a pure function of the topology:
//   1. Candidates: `logical_cpus`, or every CPU when it is empty; kept when they match
//      `numa_node` and `core_class` (if set) and are not in `exclude`.
//   2. `avoid_smt_siblings` keeps the lowest-numbered candidate of each physical core.
//   3. `physical_cores` (if > 0) keeps the candidates of that many cores, lowest IDs first;
//      with `prefer_same_llc` cores are taken from the last-level-cache group with the most
//      candidate cores first. `prefer_same_llc` without a core count keeps the candidates
//      of that one group.
//   4. `include` is added (`exclude` wins).
// Requested is this resolution over every CPU of the machine, Resolved the same over the
// allowed CPUs only, and Effective the union of the CPU sets the domain's workers actually
// got from the OS (FR-CPU-005). Each difference carries a reason. A selector is satisfied
// when every explicitly named CPU (`logical_cpus`, `include`) is allowed, the core count is
// met, the NUMA node / core class filters could be evaluated and the resolved set is not
// empty; an empty selector requests every CPU and resolves to the allowed ones.
//
// Modes. Automatic leaves the workers to the OS scheduler (the selector must be empty).
// Prefer is a hint that never restricts migration: Linux/Android place each worker on one
// resolved CPU and then widen its affinity back (initial placement; the kernel offers no
// soft affinity), Windows sets the ideal processor, macOS/iOS express a core class as a QoS
// class (Performance -> High, Efficiency -> Background, when the domain's QoS is Default).
// Restrict binds every worker to the resolved set (FR-EXEC-002: persistent workers bound
// once, never re-pinned per activation); a set spanning several Windows processor groups
// binds each worker to one group's part, round-robin.
//
// Failure policy (FR-CPU-004) applies when a Prefer/Restrict request cannot be honoured: the
// selector is not satisfied, the platform cannot express it (Restrict on macOS/iOS, CPU
// numbers in a Prefer hint on macOS/iOS), or binding a worker fails or yields another set.
//   Fail               Engine::create() fails: Unimplemented when the platform cannot
//                      express the request, FailedPrecondition otherwise, naming the reason.
//   DegradeToPrefer    the domain runs with Prefer over what was resolved (Automatic when
//                      nothing was), and reports the degradation.
//   IgnoreWithWarning  the domain runs Automatic and reports the degradation.
// Degradations are logged (Warn, component "cpu") and reported in DomainMetrics::cpu
// (effective mode, reasons, counters); never silent (PRD §21.1). Android may revoke a
// binding at run time (FR-CPU platform table): a worker found running outside its
// Restrict set is rebound once and the event is reported as a degradation whatever the
// policy; workers whose rebinding fails continue unbound.
//
// Placement and worker counts are fixed for an engine's lifetime: changing them is a Cold
// change that needs a new Engine created from the new deployment (FR-CPU-007).
//
// Node threads (FR-CPU-008): the threads a node gets from the Thread Service
// (LifecycleContext::start_thread(), flowengine/node.h) apply the placement, failure policy
// and QoS of the node's domain exactly as its workers do, and report their own Effective set
// (NodeMetrics::threads). Threads a node creates itself are not placed: a node that does so
// declares ThreadModel::NodeManaged or ExternalRuntime, whose guarantee covers the entry
// thread only.
//
// Phase activation (FR-EXEC-004, ExecutionDomainOptions::active_phases): a domain that is
// active in some Run phases only is parked in the others, and its resolved CPUs count as
// released unless an active domain resolved to them too. A Restrict domain with
// use_released_cpus is bound to its resolved set plus the released CPUs while it is active:
// its persistent workers rebind themselves between activations when a phase change alters
// the released set (DomainMetrics::borrowed_cpus, cpu.effective). Where workers are not bound
// (macOS/iOS, a degraded placement) nothing is reassigned and the reason says so.
//
// QoS (FR-QOS-001/002) is independent of placement. Only classes that need no privilege are
// requested: Background / Low lower the priority (Linux nice, Windows thread priority,
// Darwin QoS class); High raises it where an unprivileged process may (Windows above-normal,
// Darwin user-initiated) and is attempted on Linux, where it needs CAP_SYS_NICE or
// RLIMIT_NICE: refused, it stays Default and the reason is reported. Real-time scheduling
// classes, process priority classes and machine-wide policies are never touched.
//
// Memory placement (PRD §12.3 Memory/NUMA Hints) uses the same vocabulary: a domain's
// ExecutionDomainOptions::memory and a pool's BufferPoolOptions::numa (NumaPolicy,
// flowengine/buffer.h), with their own failure policy and Requested / Effective nodes.
//
// CPU affinity is not hard real time (FR-CPU-010): scheduling priority, memory and NUMA
// placement, interrupts, frequency scaling and thermal throttling all affect latency.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/status.h"

namespace fe {

// CPU placement mode of an execution domain (FR-CPU-002).
enum class PlacementMode : std::uint8_t {
  Automatic = 0,
  Prefer = 1,
  Restrict = 2,
};

std::string_view placement_mode_name(PlacementMode mode) noexcept;

// Core class of hybrid CPUs. In a topology Any means the platform does not distinguish
// classes; in a selector it means no constraint.
enum class CoreClass : std::uint8_t {
  Any = 0,
  Performance = 1,
  Efficiency = 2,
};

std::string_view core_class_name(CoreClass core_class) noexcept;

enum class CpuFailurePolicy : std::uint8_t {
  Fail = 0,
  DegradeToPrefer = 1,
  IgnoreWithWarning = 2,
};

std::string_view cpu_failure_policy_name(CpuFailurePolicy policy) noexcept;

// Scheduling priority class of a domain's workers (FR-QOS-001; see above).
enum class ThreadQos : std::uint8_t {
  Default = 0,
  Background = 1,
  Low = 2,
  High = 3,
};

std::string_view thread_qos_name(ThreadQos qos) noexcept;

struct LogicalCpu {
  std::uint32_t id = 0;
  // Index of the physical core (SMT siblings share it), unique across packages.
  std::uint32_t core = 0;
  std::uint32_t package = 0;
  // -1 when unknown.
  std::int32_t numa_node = -1;
  // Index of the last-level-cache group (CPUs sharing that cache); -1 when unknown.
  std::int32_t llc = -1;
  CoreClass core_class = CoreClass::Any;
  bool online = true;
  bool in_affinity_mask = true;
  // In the cgroup cpuset of the process (Linux/Android; always true elsewhere).
  bool in_cpuset = true;

  bool allowed() const noexcept { return online && in_affinity_mask && in_cpuset; }
};

struct CpuTopology {
  // By increasing ID.
  std::vector<LogicalCpu> cpus;
  // "linux-sysfs", "windows", "darwin-sysctl" or "generic" (a CPU count only).
  std::string source;
  // What could not be read or was inferred ("no NUMA information", "cgroup cpuset 0-1").
  std::vector<std::string> notes;

  const LogicalCpu* find(std::uint32_t id) const noexcept;
  // IDs of the allowed CPUs, increasing.
  std::vector<std::uint32_t> allowed() const;
  std::size_t physical_cores() const;
  bool has_smt() const;
  bool has_numa() const;
  bool has_core_classes() const;
};

// Discovers the topology of this machine as the calling thread's process sees it. Never
// fails: what cannot be read is listed in `notes` (at worst every CPU of
// std::thread::hardware_concurrency() as its own core).
CpuTopology cpu_topology();

struct CpuSelector {
  // Explicit logical CPU IDs; empty = every CPU.
  std::vector<std::uint32_t> logical_cpus;
  // Number of physical cores to use; 0 = every candidate core.
  std::uint32_t physical_cores = 0;
  CoreClass core_class = CoreClass::Any;
  // NUMA node; -1 = any.
  std::int32_t numa_node = -1;
  bool avoid_smt_siblings = false;
  bool prefer_same_llc = false;
  std::vector<std::uint32_t> include;
  std::vector<std::uint32_t> exclude;

  bool empty() const noexcept;
};

// Checks a selector without a topology: InvalidArgument for duplicate IDs in a list, a CPU
// both included (or listed) and excluded, a NUMA node below -1 or IDs >= kMaxCpuId.
Status validate_cpu_selector(const CpuSelector& selector);

inline constexpr std::uint32_t kMaxCpuId = 65536;

struct CpuResolution {
  std::vector<std::uint32_t> requested;
  std::vector<std::uint32_t> resolved;
  // Why `resolved` differs from `requested` or from what the selector asked.
  std::vector<std::string> reasons;
  bool satisfied = true;
};

CpuResolution resolve_cpu_selector(const CpuSelector& selector, const CpuTopology& topology);

// "0-3,6": the Linux cpulist format, IDs increasing.
std::string format_cpu_list(const std::vector<std::uint32_t>& cpus);
// Parses the Linux cpulist format ("0-3,6", whitespace around items allowed, "" = empty
// list) into increasing unique IDs; InvalidArgument when malformed or an ID >= kMaxCpuId.
Result<std::vector<std::uint32_t>> parse_cpu_list(std::string_view text);

}  // namespace fe
