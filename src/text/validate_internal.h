// Validation results shared with the compile report.
#pragma once

#include <vector>

#include "flowengine/graph.h"
#include "flowengine/run_plan.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"
#include "flowengine/text/validation.h"

namespace fe::text::detail {

struct ValidatedGraph {
  GraphRevision graph;
  // Phases running it (Run Plans).
  std::vector<PhaseKind> phases;
  // What its instances expanded to.
  std::vector<InstanceExpansion> instances;
};

struct Validated {
  ValidationReport report;
  // The graphs of the document, built (only when the report has no errors).
  std::vector<ValidatedGraph> graphs;
};

Validated validate(const JsonValue& document, const ValidationOptions& options);

}  // namespace fe::text::detail
