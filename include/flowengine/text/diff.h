// Semantic diff of two documents of the same kind (FR-GRAPH-006; optional module fe_text).
//
// Both documents are read into their text model and written back in canonical form with
// every default spelled out, so formatting, member order and omitted defaults never show
// as differences. Graphs with subgraph instances (flowengine/text/documents.h) are compared
// as their expansion results: the flat graphs plus one element per instance or template item
// ("instances[cams[dev2]]": subgraph, version, item, effective parameters, nodes). An instance
// that only one side has is one Added / Removed "instance" entry, not one entry per node and
// edge it contributed; differences inside an instance both sides have name it as their
// origin. Elements are matched by identity, not position: nodes by ID, edges by
// "<from>-><to>", graph inputs/outputs, graphs and execution domains by name, phases by kind,
// bindings by "<kind>:<to>:<target>", declared values by key, artifacts by name, instances by
// ID and subgraph parameters, Operations and domains by name. Node types need not be
// registered.
//
// Each difference has a category: graph, node, edge, input, output, param (graph config,
// free-form params, deployment / run config layers, subgraph parameters), matcher (Input
// Groups and matcher budgets), domain (execution domain of a node, deployment domains,
// subgraph resources), instance, operation (subgraph Operations), phase, binding or document.
// Plugins do not exist in this release.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

namespace fe::text {

enum class DiffChange : std::uint8_t {
  Added = 0,
  Removed = 1,
  Changed = 2,
};

std::string_view diff_change_name(DiffChange change) noexcept;

struct DiffEntry {
  DiffChange change = DiffChange::Changed;
  std::string category;
  // Identity path: "nodes[source].config.count", "edges[a.out->b.in].options.policy".
  std::string path;
  // Null when Added / Removed respectively.
  JsonValue before;
  JsonValue after;
  // The instance or template item ("cams[dev1]") whose expansion the element belongs to;
  // empty for the graph's own elements.
  std::string origin;
};

struct DiffOptions {
  // Optional: node types whose declared parameter types convert graph values (as when
  // loading). Without it values are compared as written.
  const NodeRegistry* registry = nullptr;
  // Resolve {"file": ...} graph references of Run Plans in the first and second document
  // (read_file_after empty = read_file for both).
  FileReader read_file;
  FileReader read_file_after;
  JsonParseOptions json;
  // Resolve the subgraphs of instances that a document does not define inline, in the first
  // and second document (resolve_subgraph_after empty = resolve_subgraph for both).
  SubgraphResolver resolve_subgraph;
  SubgraphResolver resolve_subgraph_after;
};

// InvalidArgument when a document does not parse or decode, or the kinds differ.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): before, then after, as in diff(1).
Result<std::vector<DiffEntry>> diff_documents(std::string_view before, std::string_view after,
                                              const DiffOptions& options = {});

// One line per entry: "~ param nodes[source].config.count: 5 -> 10", "+ node nodes[x]: {...}";
// an origin is appended: " (cams[dev1])".
std::string format_diff(const std::vector<DiffEntry>& entries);
JsonValue diff_to_json(const std::vector<DiffEntry>& entries);

}  // namespace fe::text
