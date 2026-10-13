// Comparator rules (flowengine/recording/compare.h), shared by the version comparison and the
// shadow run (flowengine/recording/shadow.h).
#pragma once

#include <string_view>
#include <vector>

#include "flowengine/recording/compare.h"
#include "flowengine/status.h"

namespace fe::recording::detail {

// The rule for `output`: the first naming the output, else its schema ID, else its data type;
// nullptr when none does (the exact comparator applies).
const ComparatorRule* find_comparator_rule(const std::vector<ComparatorRule>& rules,
                                           const OutputDescription& output);

// InvalidArgument (prefixed with `what`) for a rule that does not name exactly one of an output,
// a schema ID and a data type, or that has no factory.
Status check_comparator_rules(const std::vector<ComparatorRule>& rules, std::string_view what);

}  // namespace fe::recording::detail
