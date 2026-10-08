// Semantic diff of two documents of the same kind (FR-GRAPH-006; optional module fe_text).
//
// Both documents are read into their text model and written back in canonical form with
// every default spelled out, so formatting, member order and omitted defaults never show
// as differences. Elements are matched by identity, not position: nodes by ID, edges by
// "<from>-><to>", graph inputs/outputs, graphs and execution domains by name, phases by kind,
// bindings by "<kind>:<to>:<target>", declared values by key and artifacts by name. Node
// types need not be registered.
//
// Each difference has a category: graph, node, edge, input, output, param (graph config,
// free-form params, deployment / run config layers), matcher (Input Groups and matcher
// budgets), domain (execution domain of a node, deployment domains), phase, binding or
// document. Plugins do not exist in this release.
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
};

// InvalidArgument when a document does not parse or decode, or the kinds differ.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): before, then after, as in diff(1).
Result<std::vector<DiffEntry>> diff_documents(std::string_view before, std::string_view after,
                                              const DiffOptions& options = {});

// One line per entry: "~ param nodes[source].config.count: 5 -> 10", "+ node nodes[x]: {...}".
std::string format_diff(const std::vector<DiffEntry>& entries);
JsonValue diff_to_json(const std::vector<DiffEntry>& entries);

}  // namespace fe::text
