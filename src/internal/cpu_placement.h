// Placement planning of an execution domain: selector resolution plus failure policy for a
// platform (flowengine/cpu.h). Pure: the platform is passed in, so every platform's policy
// outcome can be tested on any host.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/status.h"

#include "platform/cpu.h"

namespace fe::detail {

// The memory hint of a domain (ExecutionDomainOptions::memory), planned with its placement.
struct MemoryPlan {
  // What LifecycleContext::numa_placement() gives the domain's nodes (Any when dropped).
  NumaPlacement pools;
  NumaMetrics metrics;
};

struct PlacementPlan {
  // The mode the workers apply (after the failure policy).
  PlacementMode mode = PlacementMode::Automatic;
  CpuFailurePolicy policy = CpuFailurePolicy::Fail;
  std::vector<std::uint32_t> requested;
  std::vector<std::uint32_t> resolved;
  // CPUs a worker whose binding failed returns to.
  std::vector<std::uint32_t> allowed;
  // The QoS the workers apply (a core-class hint may turn Default into another class).
  ThreadQos qos = ThreadQos::Default;
  std::vector<std::string> reasons;
  std::uint64_t degradations = 0;
  MemoryPlan memory;
};

// Plans `options` (already checked by validate_execution_domain()) on a platform with
// `support`. Under CpuFailurePolicy::Fail an unhonourable request fails: Unimplemented when
// the platform cannot express it, FailedPrecondition when the selector is not satisfied.
Result<PlacementPlan> plan_placement(const ExecutionDomainOptions& options,
                                     const CpuTopology& topology,
                                     const platform::CpuSupport& support);

// Plans the memory hint of `options` into `plan` (its CPU placement, planned already):
// FollowDomain follows the NUMA nodes of `plan.resolved` in `topology`. The engine's pools
// would use `custom_allocator` (EngineOptions::hooks), which cannot place memory. Whether a
// named node is online is only learnt when a pool places a block. Under
// NumaFailurePolicy::Fail a hint that cannot be honoured fails (Unimplemented without a
// placement API, FailedPrecondition otherwise); the other policies drop it to Any with a
// reason in plan.memory.metrics. No system call for a domain without a hint.
Status plan_memory(const ExecutionDomainOptions& options, const CpuTopology& topology,
                   bool custom_allocator, PlacementPlan& plan);

// What a worker thread got when it applied a domain's placement.
struct WorkerPlacement {
  PlacementMode mode = PlacementMode::Automatic;
  ThreadQos qos = ThreadQos::Default;
  std::vector<std::uint32_t> effective;
  std::vector<std::string> reasons;
  std::uint64_t degradations = 0;
  std::uint64_t affinity_failures = 0;
  // A Restrict binding failed under CpuFailurePolicy::Fail.
  Status fatal;
};

// Applies `plan` (of the domain `options`) to the calling thread, worker `index` of the
// domain: binds or hints its CPUs, applies the QoS, and degrades per the failure policy when
// a Restrict binding fails or yields another set. Every worker of an execution domain (and
// of a plugin host process, FR-CPU-009) calls it once when it starts, and so does every
// Thread Service thread (`thread` names it in the reasons instead of "worker <index>").
WorkerPlacement apply_worker_placement(const PlacementPlan& plan,
                                       const ExecutionDomainOptions& options, std::uint32_t index,
                                       std::string_view thread = {});

// "Restrict placement of execution domain 'x'" etc. for messages.
std::string placement_subject(const ExecutionDomainOptions& options);

}  // namespace fe::detail
