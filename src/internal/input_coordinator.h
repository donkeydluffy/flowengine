// Input coordination seam between edge queues and the scheduler.
//
// The scheduler asks a node's coordinator, with the scheduling lock held, whether the
// node's queued inputs can form an activation. The coordinator only inspects the queues
// and returns a plan (which queued packets to consume); the scheduler applies it, so queue
// accounting, backpressure release and metrics stay in one place. A2 provides the
// "all ports" rule; A3 replaces it per node with Input Groups and Matchers (which may
// pick non-head packets, consume several packets per port, and keep their own bounded
// state) without changing the scheduler.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <vector>

#include "flowengine/node.h"

#include "internal/edge_queue.h"

namespace fe::detail {

// Read-only view of one node's input queues.
class InputQueuesView {
 public:
  InputQueuesView(const NodeDescriptor& descriptor,
                  const std::vector<std::vector<std::size_t>>& port_edges,
                  const std::vector<std::unique_ptr<EdgeQueue>>& edges) noexcept
      : descriptor_(&descriptor), port_edges_(&port_edges), edges_(&edges) {}

  std::size_t port_count() const noexcept { return port_edges_->size(); }
  const PortDescriptor& port(std::size_t port) const noexcept { return descriptor_->inputs[port]; }
  std::size_t edge_count(std::size_t port) const noexcept { return (*port_edges_)[port].size(); }
  // Index of the `i`-th upstream edge of `port` (as used in InputPick::edge).
  std::size_t edge_index(std::size_t port, std::size_t i) const noexcept {
    return (*port_edges_)[port][i];
  }
  const EdgeQueue& edge(std::size_t edge_index) const noexcept { return *(*edges_)[edge_index]; }

 private:
  const NodeDescriptor* descriptor_;
  const std::vector<std::vector<std::size_t>>* port_edges_;
  const std::vector<std::unique_ptr<EdgeQueue>>* edges_;
};

struct InputPick {
  std::size_t port = 0;
  std::size_t edge = 0;
  // Position in the edge queue; picks on one edge must be in decreasing position order
  // when there are several, so earlier removals do not shift later ones.
  std::size_t position = 0;
};

struct InputPlan {
  std::vector<InputPick> picks;
  // KeySerial key of the activation.
  std::uint64_t key = 0;
};

class InputCoordinator {
 public:
  InputCoordinator() = default;
  virtual ~InputCoordinator() = default;
  InputCoordinator(const InputCoordinator&) = delete;
  InputCoordinator& operator=(const InputCoordinator&) = delete;
  InputCoordinator(InputCoordinator&&) = delete;
  InputCoordinator& operator=(InputCoordinator&&) = delete;

  // Fills `plan` and returns true when an activation can be formed now.
  virtual bool plan(const InputQueuesView& queues, InputPlan& plan) = 0;
};

// A2 rule (documented on fe::ProcessContext): every connected required port must have a
// packet; take the oldest packet of each connected port that has one (merging fan-in
// edges by arrival order). The key is the stream_key of the first picked packet.
std::unique_ptr<InputCoordinator> make_all_ports_coordinator();

}  // namespace fe::detail
