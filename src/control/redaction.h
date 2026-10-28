// What a caller sees of a stored graph or Run Plan document: a published graph inlines every
// subgraph its instances use and a published plan every graph it runs, so a caller that may
// read the document but not one of those (by name, ResourceKind::Graph) gets it without that
// body. A caller that reads every resource gets the stored text unchanged. Leaving something
// out is not a refusal: nothing is audited.
#pragma once

#include <string>
#include <utility>
#include <vector>

#include "flowengine/control/control.h"
#include "flowengine/text/diff.h"
#include "flowengine/text/documents.h"

namespace fe::control::detail {

// documents.get: each inlined subgraph the caller may not read becomes {"schemaVersion",
// "kind", "name", "version", "redacted": true}, each graph of a plan it may not read
// {"schemaVersion", "kind", "name", "redacted": true}; "instances" and the plan's phases stay.
// `json` comes back unchanged when nothing is left out or it does not parse.
std::string redact_document(const Principal& caller, text::DocumentKind kind, std::string json);

// documents.validate / documents.report: the inlined subgraphs the caller may not read are
// removed and the plan graphs it may not read become {"file": "<name>"} references, so that
// they resolve as the caller's own draft naming them would (they do not: "subgraph 'x' has no
// published version N", "no published graph for reference 'x'", whether or not they exist).
std::string strip_document(const Principal& caller, text::DocumentKind kind, std::string json);
// `read` (graph references of a plan) with strip_document() applied to what it reads.
text::FileReader strip_reader(const Principal& caller, text::FileReader read);

// documents.diff: which instances (by graph) use a subgraph the caller may not read, and which
// plan graphs it may not read, collected from both documents and the graphs their references
// read (through reader(), which wraps the diff's reader).
class DiffRedaction {
 public:
  explicit DiffRedaction(const Principal& caller) : caller_(&caller) {}
  void add_document(text::DocumentKind kind, const std::string& json);
  text::FileReader reader(text::FileReader read);
  // The entries of a hidden instance (its own, the flat nodes and edges it contributed or that
  // name one of its flat nodes) or of a hidden plan graph become one entry at
  // "[graphs[<g>].]instances[<id>]" (category "instance") or "graphs[<g>]" (category "graph"):
  // changed (or added / removed when every folded entry was), with {"redacted": true} for the
  // side(s) that have it.
  std::vector<text::DiffEntry> apply(text::DocumentKind kind,
                                     std::vector<text::DiffEntry> entries) const;

 private:
  void add_graph(const std::string& prefix, const text::JsonValue& graph);
  // The group `entry` folds into ("" = none) and its category.
  std::pair<std::string, std::string> group_of(text::DocumentKind kind,
                                               const text::DiffEntry& entry) const;

  const Principal* caller_;
  // Graph path prefix ("" or "graphs[<g>].") -> hidden instance IDs.
  std::vector<std::pair<std::string, std::string>> instances_;
  std::vector<std::string> graphs_;
};

}  // namespace fe::control::detail
