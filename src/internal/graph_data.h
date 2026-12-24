// Storage behind GraphRevision.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/graph.h"
#include "flowengine/memory_transfer.h"
#include "flowengine/node_registry.h"

namespace fe::detail {

// The options of an edge (or graph output binding, `from` as both ends) connected without
// options out of a node of type `from_type`:
// EdgeOptions::defaults_for(from, to), except out of a transfer node (inserted or named by
// the graph), Block with one packet: the edge into the node decides the queueing, and the
// node holds no more converted buffers than its consumer takes.
inline EdgeOptions default_edge_options(std::string_view from_type, const PortDescriptor& from,
                                        const PortDescriptor& to) {
  return from_type == kTransferNodeType ? EdgeOptions::with_policy(QueueFullPolicy::Block, 1)
                                        : EdgeOptions::defaults_for(from, to);
}

struct GraphData {
  std::string name;
  std::uint64_t revision = 0;
  std::vector<GraphNode> nodes;
  // Parallel to `nodes`.
  std::vector<NodeFactory> factories;
  std::vector<GraphEdge> edges;
  std::vector<GraphPortBinding> inputs;
  std::vector<GraphPortBinding> outputs;
  // Transfer nodes inserted on edges between memory domains (their nodes and edges are in
  // `nodes` and `edges`).
  std::vector<GraphTransfer> transfers;
  // GraphRevision::schemas().
  std::vector<SchemaInfo> schemas;
  std::vector<std::size_t> topological_order;
  MatcherBudget matcher_budget;
  // The canonical text document a graph with subgraph instances was loaded from (fe_text,
  // flowengine/text/documents.h), which saving writes back instead of the flat graph; empty
  // otherwise. GraphBuilder(revision) does not copy it: a graph derived from a revision is
  // flat.
  std::string document;
  // The device templates (instance IDs of instances with "items") of `document`.
  std::vector<std::string> device_templates;
};

struct GraphAccess {
  static GraphRevision make(std::shared_ptr<const GraphData> data) noexcept {
    return GraphRevision(std::move(data));
  }
  static const GraphData& data(const GraphRevision& revision) noexcept { return *revision.data_; }
  // Releases `revision`'s GraphData reference (returning it so the caller can drop it outside
  // of locks). Do not call methods on `revision` afterwards.
  static std::shared_ptr<const GraphData> release(GraphRevision& revision) noexcept {
    return std::exchange(revision.data_, nullptr);
  }
  // The same revision (same revision number) with GraphData::document and device_templates
  // set.
  static GraphRevision with_document(const GraphRevision& revision, std::string document,
                                     std::vector<std::string> device_templates) {
    auto data = std::make_shared<GraphData>(*revision.data_);
    data->document = std::move(document);
    data->device_templates = std::move(device_templates);
    return GraphRevision(std::move(data));
  }
};

}  // namespace fe::detail
