// Internal nodes behind graph inputs (fed from a run's input packets) and graph outputs
// (collected, or handed to the run's output callback).
#pragma once

#include <cstddef>
#include <deque>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

namespace fe::detail {

// Feeds the packets of one SingleShot graph input, one per activation, so Block edges
// throttle it like any other source.
class GraphInputNode final : public Node {
 public:
  std::deque<Packet> pending;  // written by the controller only while no run is active

  Status process(ProcessContext& ctx) override {
    if (!pending.empty()) {
      Packet packet = std::move(pending.front());
      pending.pop_front();
      const Status status = ctx.emit(0, std::move(packet));
      if (!status.ok() && status.code() != StatusCode::Cancelled) {
        return status;
      }
    }
    if (pending.empty()) {
      ctx.source_done();
    }
    return {};
  }
};

// Collects the packets of one graph output, or hands them to the run's output callback.
class GraphOutputNode final : public Node {
 public:
  std::string name;
  std::size_t limit = 0;
  // Set by the controller while no run is active.
  const OutputCallback* callback = nullptr;
  std::vector<PacketRef> collected;  // InstanceSerial; read by the controller when idle

  Status process(ProcessContext& ctx) override {
    if (callback != nullptr && *callback) {
      (*callback)(name, ctx.input_ref(0));
      return {};
    }
    if (collected.size() >= limit) {
      return resource_exhausted_error("graph output '" + name + "' exceeded max_output_packets (" +
                                      std::to_string(limit) + ")");
    }
    collected.push_back(ctx.input_ref(0));
    return {};
  }
};

}  // namespace fe::detail
