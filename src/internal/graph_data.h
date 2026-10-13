// Storage behind GraphRevision.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/graph.h"
#include "flowengine/node_registry.h"

namespace fe::detail {

struct GraphData {
  std::string name;
  std::uint64_t revision = 0;
  std::vector<GraphNode> nodes;
  // Parallel to `nodes`.
  std::vector<NodeFactory> factories;
  std::vector<GraphEdge> edges;
  std::vector<GraphPortBinding> inputs;
  std::vector<GraphPortBinding> outputs;
  std::vector<std::size_t> topological_order;
  MatcherBudget matcher_budget;
  // The canonical text document a graph with subgraph instances was loaded from (fe_text,
  // flowengine/text/documents.h), which saving writes back instead of the flat graph; empty
  // otherwise. GraphBuilder(revision) does not copy it: a graph derived from a revision is
  // flat.
  std::string document;
};

struct GraphAccess {
  static GraphRevision make(std::shared_ptr<const GraphData> data) noexcept {
    return GraphRevision(std::move(data));
  }
  static const GraphData& data(const GraphRevision& revision) noexcept { return *revision.data_; }
  // The same revision (same revision number) with GraphData::document set.
  static GraphRevision with_document(const GraphRevision& revision, std::string document) {
    auto data = std::make_shared<GraphData>(*revision.data_);
    data->document = std::move(document);
    return GraphRevision(std::move(data));
  }
};

}  // namespace fe::detail
