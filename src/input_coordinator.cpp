#include "internal/input_coordinator.h"

#include <cstddef>
#include <memory>

#include "internal/edge_queue.h"

namespace fe::detail {
namespace {

class AllPortsCoordinator final : public InputCoordinator {
 public:
  bool plan(const InputQueuesView& queues, InputPlan& plan) override {
    plan.picks.clear();
    for (std::size_t port = 0; port < queues.port_count(); ++port) {
      if (queues.edge_count(port) == 0) {
        continue;  // unconnected optional port
      }
      const EdgeQueue* best = nullptr;
      std::size_t best_index = 0;
      for (std::size_t i = 0; i < queues.edge_count(port); ++i) {
        const std::size_t index = queues.edge_index(port, i);
        const EdgeQueue& edge = queues.edge(index);
        if (!edge.empty() && (best == nullptr || edge.at(0).arrival < best->at(0).arrival)) {
          best = &edge;
          best_index = index;
        }
      }
      if (best == nullptr) {
        if (queues.port(port).required) {
          return false;
        }
        continue;
      }
      plan.picks.push_back(InputPick{port, best_index, 0});
    }
    if (plan.picks.empty()) {
      return false;
    }
    const InputPick& first = plan.picks.front();
    plan.key = queues.edge(first.edge).at(first.position).packet->header().stream_key;
    return true;
  }
};

}  // namespace

std::unique_ptr<InputCoordinator> make_all_ports_coordinator() {
  return std::make_unique<AllPortsCoordinator>();
}

}  // namespace fe::detail
