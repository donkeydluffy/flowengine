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
};

struct GraphAccess {
  static GraphRevision make(std::shared_ptr<const GraphData> data) noexcept {
    return GraphRevision(std::move(data));
  }
  static const GraphData& data(const GraphRevision& revision) noexcept { return *revision.data_; }
};

}  // namespace fe::detail
