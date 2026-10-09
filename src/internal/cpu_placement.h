// Placement planning of an execution domain: selector resolution plus failure policy for a
// platform (flowengine/cpu.h). Pure: the platform is passed in, so every platform's policy
// outcome can be tested on any host.
#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/status.h"

#include "platform/cpu.h"

namespace fe::detail {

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
};

// Plans `options` (already checked by validate_execution_domain()) on a platform with
// `support`. Under CpuFailurePolicy::Fail an unhonourable request fails: Unimplemented when
// the platform cannot express it, FailedPrecondition when the selector is not satisfied.
Result<PlacementPlan> plan_placement(const ExecutionDomainOptions& options,
                                     const CpuTopology& topology,
                                     const platform::CpuSupport& support);

// "Restrict placement of execution domain 'x'" etc. for messages.
std::string placement_subject(const ExecutionDomainOptions& options);

}  // namespace fe::detail
