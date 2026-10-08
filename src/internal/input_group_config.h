// Input Group configuration: implicit groups, validation, per-instance resolution and
// budget arithmetic (shared by descriptor validation, GraphBuilder and the instance).
#pragma once

#include <string>
#include <vector>

#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/status.h"

namespace fe::detail {

// The implicit group of a node type without declared groups (kDefaultInputGroup).
InputGroupSpec implicit_input_group(const NodeDescriptor& descriptor);

// Checks group declarations of a descriptor (IDs, port membership, default configs).
Status validate_input_group_declarations(const NodeDescriptor& descriptor);

// Checks `config` for a group with `ports` of `descriptor`; `declared` is null for the
// implicit group. Messages carry no location prefix.
Status validate_group_config(const NodeDescriptor& descriptor, const InputGroupDescriptor* declared,
                             const std::vector<std::string>& ports, const InputGroupConfig& config);

// Effective groups of a node instance: declared defaults overridden by `options`.
// NotFound for an option naming an unknown group; InvalidArgument for invalid configs.
Result<std::vector<InputGroupSpec>> resolve_input_groups(const NodeDescriptor& descriptor,
                                                         const NodeOptions& options);

// Contribution of `spec` to node/graph/engine budgets.
MatcherBudget group_demand(const InputGroupSpec& spec) noexcept;
// Sum of two budgets (saturating).
MatcherBudget add_demand(const MatcherBudget& a, const MatcherBudget& b) noexcept;
// Empty when `demand` fits `budget`, otherwise a description of the excess.
std::string budget_excess(const MatcherBudget& demand, const MatcherBudget& budget);

}  // namespace fe::detail
