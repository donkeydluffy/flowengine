// Control packets (Watermark, End-of-Stream, Barrier), node phases and barriers of a graph
// instance (FR-QUEUE-005, FR-NODE-015/016). See internal/instance.h for the model.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/edge_queue.h"
#include "internal/input_group.h"
#include "internal/instance.h"

namespace fe::detail {

bool InstanceCore::barrier_aligned(const NodeRuntime& node) noexcept {
  return node.aligning_barrier != 0 &&
         (node.forced_end || node.aligned_edges >= node.open_input_edges);
}

bool InstanceCore::ingest_blocked(const NodeRuntime& node) noexcept {
  return node.pending_watermark != kNoWatermark || node.forced_end || barrier_aligned(node);
}

bool InstanceCore::control_phase(const NodeRuntime& node) noexcept {
  return ingest_blocked(node) || node.open_input_edges == 0;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
Result<bool> InstanceCore::take_control_heads_locked(std::size_t n, std::int64_t now) {
  const NodeRuntime& node = *nodes_[n];
  bool progressed = false;
  for (const auto& port : node.input_edges) {
    for (const std::size_t e : port) {
      EdgeQueue& edge = *edges_[e];
      while (!ingest_blocked(node) && !edge_control_[e].eos && edge_control_[e].barrier == 0 &&
             !edge.empty() && edge.at(0).control) {
        Result<PacketRef> packet = edge.take(0, now);
        mark_dirty_locked(edge_producer_[e]);
        if (!packet.ok()) {
          return packet.status();
        }
        FE_RETURN_IF_ERROR(handle_control_locked(n, e, *packet));
        progressed = true;
      }
    }
  }
  return progressed;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node, edge, packet.
Status InstanceCore::handle_control_locked(std::size_t n, std::size_t e, const PacketRef& packet) {
  NodeRuntime& node = *nodes_[n];
  EdgeControl& control = edge_control_[e];
  const std::size_t port = edge_consumer_port_[e];
  switch (control_kind(*packet)) {
    case ControlKind::Watermark:
      control.watermark = std::max(control.watermark, packet->header().event_time_ns);
      update_port_watermark_locked(n, port);
      maybe_fence_watermark_locked(n);
      break;
    case ControlKind::EndOfStream: {
      control.eos = true;
      --node.open_input_edges;
      const auto& edges = node.input_edges[port];
      if (std::all_of(edges.begin(), edges.end(),
                      [this](std::size_t edge) { return edge_control_[edge].eos; })) {
        for (const GroupPort& target : node.port_groups[port]) {
          node.groups[target.group]->close_port(target.local);
        }
      } else {
        update_port_watermark_locked(n, port);  // the remaining edges may be ahead
      }
      if (node.open_input_edges == 0) {
        // Unconnected ports never deliver End-of-Stream: the whole input ended.
        for (const auto& group : node.groups) {
          group->close();
        }
      } else {
        maybe_fence_watermark_locked(n);
      }
      break;
    }
    case ControlKind::Barrier: {
      const std::uint64_t id = packet->header().sequence;
      if (node.aligning_barrier == 0) {
        node.aligning_barrier = id;
        node.barrier_packet = packet;
        node.aligned_edges = 0;
        node.barrier_group = 0;
      } else if (id != node.aligning_barrier) {
        return internal_error("edge '" + edges_[e]->id() + "' delivered barrier " +
                              std::to_string(id) + " while barrier " +
                              std::to_string(node.aligning_barrier) + " is being aligned");
      }
      control.barrier = id;
      ++node.aligned_edges;
      break;
    }
    case ControlKind::None:
      return internal_error("not a control packet");
  }
  return {};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node, then port.
void InstanceCore::update_port_watermark_locked(std::size_t n, std::size_t port) {
  const NodeRuntime& node = *nodes_[n];
  std::int64_t watermark = kForever;
  bool open = false;
  for (const std::size_t e : node.input_edges[port]) {
    if (edge_control_[e].eos) {
      continue;
    }
    open = true;
    watermark = std::min(watermark, edge_control_[e].watermark);
  }
  if (!open || watermark == kNoWatermark) {
    return;
  }
  for (const GroupPort& target : node.port_groups[port]) {
    node.groups[target.group]->advance_watermark(target.local, watermark);
  }
}

void InstanceCore::maybe_fence_watermark_locked(std::size_t n) {
  NodeRuntime& node = *nodes_[n];
  std::int64_t watermark = kForever;
  bool open = false;
  for (const auto& port : node.input_edges) {
    for (const std::size_t e : port) {
      if (edge_control_[e].eos) {
        continue;
      }
      open = true;
      watermark = std::min(watermark, edge_control_[e].watermark);
    }
  }
  if (!open || watermark == kNoWatermark) {
    return;  // the end of input supersedes watermarks; an edge without one holds them back
  }
  if (watermark > node.forwarded_watermark && watermark > node.pending_watermark) {
    node.pending_watermark = watermark;
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
bool InstanceCore::try_settle_locked(std::size_t n, std::int64_t now) {
  NodeRuntime& node = *nodes_[n];
  // A forced node settles even with a bundle parked behind backpressure: its remaining input
  // is dropped (counted unconsumed) and it is flushed.
  if (node.in_flight != 0 || (node.parked != nullptr && !node.forced_end) ||
      node.phase == NodePhase::Finished) {
    return false;
  }
  if (node.is_source && !node.pending_barriers.empty()) {
    // A checkpoint barrier first captures the source's state (snapshot activation).
    if (!capture_checkpoint_locked(n, node.pending_barriers.front())) {
      inject_source_barrier_locked(n);
    }
    return true;
  }
  if (node.phase == NodePhase::Flushing) {
    finish_node_locked(n);
    return true;
  }
  if (barrier_aligned(node)) {
    if (node.forced_end) {
      // Its input was ended at quiescence: the barrier was aborted; just unblock.
      forward_barrier_locked(n, /*forward=*/false);
      return true;
    }
    if (park_barrier_bundle_locked(n)) {
      return true;
    }
    // Everything before the barrier was processed: a checkpoint captures the node now.
    if (capture_checkpoint_locked(n, node.aligning_barrier)) {
      return true;
    }
    forward_barrier_locked(n, /*forward=*/true);
    return true;
  }
  if (node.pending_watermark != kNoWatermark) {
    node.forwarded_watermark = node.pending_watermark;
    node.pending_watermark = kNoWatermark;
    forward_control_locked(
        n, std::make_shared<const Packet>(make_watermark(node.forwarded_watermark)));
    return true;
  }
  if (node.phase == NodePhase::Active) {
    const bool ended = node.is_source ? (node.source_done || stopping_ || node.forced_end)
                                      : (node.open_input_edges == 0 || node.forced_end);
    if (!ended) {
      return false;
    }
    node.phase = NodePhase::Finishing;
    return true;
  }
  return start_flush_locked(n, now);  // Finishing
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
bool InstanceCore::start_flush_locked(std::size_t n, std::int64_t now) {
  const NodeRuntime& node = *nodes_[n];
  if (node.role != NodeRole::User) {
    finish_node_locked(n);  // graph inputs/outputs have nothing to flush
    return true;
  }
  // The flush waits for room downstream like any activation, except at the forced end of
  // input, where nothing else can drain the outputs (what it cannot deliver is staged).
  if (!node.forced_end && !outputs_accept_locked(n, now)) {
    return false;
  }
  return dispatch_locked(n, Readiness::Flush, now);
}

void InstanceCore::finish_node_locked(std::size_t n) {
  NodeRuntime& node = *nodes_[n];
  node.phase = NodePhase::Finished;
  ++finished_nodes_;
  capture_finished_locked(n);
  forward_control_locked(n, end_of_stream_);
  if (node.is_sink) {
    sink_finished_locked(n);
  }
  if (finished_nodes_ == nodes_.size()) {
    notify_controller_locked();
  }
}

void InstanceCore::forward_control_locked(std::size_t n, const PacketRef& packet) {
  const std::int64_t now = monotonic_ns();
  for (const auto& port : nodes_[n]->output_edges) {
    for (const std::size_t e : port) {
      tap_locked(e, packet);
      Result<PushOutcome> outcome = edges_[e]->push(packet, now);
      if (!outcome.ok()) {
        fail_locked(Status(outcome.status().code(),
                           "graph '" + graph_.name() + "': " + outcome.status().message()));
        return;
      }
      if (*outcome == PushOutcome::Queued) {
        mark_dirty_locked(edge_consumer_[e]);
      }
    }
  }
}

bool InstanceCore::park_barrier_bundle_locked(std::size_t n) {
  NodeRuntime& node = *nodes_[n];
  // BarrierAll groups receive the aligned barrier as one activation each (in group order),
  // after everything formed from the data before it and before it moves downstream.
  while (node.barrier_group < node.groups.size()) {
    const InputGroupRuntime& group = *node.groups[node.barrier_group++];
    if (group.config().matcher != MatcherKind::BarrierAll) {
      continue;
    }
    auto bundle = std::make_unique<MatchBundle>();
    bundle->inputs.assign(node.descriptor.inputs.size(), {});
    bundle->info.group = group.index();
    bundle->info.group_id = group.id();
    bundle->info.matcher = MatcherKind::BarrierAll;
    bundle->info.reason = MatchReason::Complete;
    bundle->info.barrier_id = node.aligning_barrier;
    bool any_required = false;
    for (std::size_t local = 0; local < group.port_count(); ++local) {
      const PortRole role =
          group.config().role_of(node.descriptor.inputs[group.node_port(local)].id);
      any_required = any_required || role == PortRole::Required;
    }
    for (std::size_t local = 0; local < group.port_count(); ++local) {
      const std::size_t port = group.node_port(local);
      const PortRole role = group.config().role_of(node.descriptor.inputs[port].id);
      const bool aligned = any_required ? role == PortRole::Required
                                        : role == PortRole::Required || role == PortRole::Optional;
      if (!aligned) {
        continue;
      }
      const auto& edges = node.input_edges[port];
      const bool delivered = std::any_of(edges.begin(), edges.end(), [this, &node](std::size_t e) {
        return edge_control_[e].barrier == node.aligning_barrier;
      });
      if (delivered) {
        bundle->inputs[port].push_back(node.barrier_packet);
        bundle->info.trigger_port = port;
      } else {
        bundle->info.partial = true;  // every edge of the port ended before the barrier
      }
    }
    node.parked = std::move(bundle);
    return true;
  }
  return false;
}

void InstanceCore::forward_barrier_locked(std::size_t n, bool forward) {
  NodeRuntime& node = *nodes_[n];
  const std::uint64_t id = node.aligning_barrier;
  if (forward) {
    config_at_barrier_locked(n, id);
  }
  node.checkpoint_hold = false;
  if (!forward) {
    // Dropped (aborted barrier).
  } else if (node.is_sink) {
    barrier_reached_locked(id, n);
  } else {
    forward_control_locked(n, node.barrier_packet);
  }
  for (const auto& port : node.input_edges) {
    for (const std::size_t e : port) {
      if (edge_control_[e].barrier == id) {
        edge_control_[e].barrier = 0;
      }
    }
  }
  node.aligning_barrier = 0;
  node.barrier_packet.reset();
  node.aligned_edges = 0;
  node.barrier_group = 0;
}

void InstanceCore::inject_source_barrier_locked(std::size_t n) {
  NodeRuntime& node = *nodes_[n];
  const std::uint64_t id = node.pending_barriers.front();
  node.pending_barriers.pop_front();
  const auto it = barriers_.find(id);
  if (it == barriers_.end() || it->second.info.state != BarrierState::Pending) {
    return;  // aborted meanwhile
  }
  BarrierRecord& record = it->second;
  for (SourceCheckpoint& checkpoint : record.info.sources) {
    if (checkpoint.node == node.id) {
      checkpoint.has_position = node.has_position;
      checkpoint.position = node.position;
    }
  }
  // Packets the source emits after the barrier belong to the new configuration.
  config_at_barrier_locked(n, id);
  if (node.is_sink) {
    barrier_reached_locked(id, n);
  } else {
    forward_control_locked(n, record.packet);
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): barrier id, then node index.
void InstanceCore::barrier_reached_locked(std::uint64_t id, std::size_t n) {
  const auto it = barriers_.find(id);
  if (it == barriers_.end()) {
    return;
  }
  BarrierRecord& record = it->second;
  if (record.info.state != BarrierState::Pending || record.reached[n]) {
    return;
  }
  record.reached[n] = true;
  ++record.info.sinks_reached;
  if (record.info.sinks_reached >= record.info.sinks_total) {
    record.info.state = BarrierState::Completed;
    record.info.completed_ns = monotonic_ns();
    record.packet.reset();
    if (id == cutover_barrier_) {
      halt_for_cutover_locked();  // nothing past the barrier is formed from now on
    }
    state_cv_.notify_all();
  }
}

void InstanceCore::sink_finished_locked(std::size_t n) {
  // A finished sink can no longer receive barriers: it counts as reached for every
  // pending one (everything upstream of it was processed).
  std::vector<std::uint64_t> pending;
  for (const auto& entry : barriers_) {
    if (entry.second.info.state == BarrierState::Pending) {
      pending.push_back(entry.first);
    }
  }
  for (const std::uint64_t id : pending) {
    barrier_reached_locked(id, n);
  }
}

void InstanceCore::abort_barriers_locked(const std::string& reason) {
  for (auto& entry : barriers_) {
    if (entry.second.info.state == BarrierState::Pending) {
      entry.second.info.state = BarrierState::Aborted;
      entry.second.info.abort_reason = reason;
      entry.second.info.completed_ns = monotonic_ns();
      entry.second.packet.reset();
    }
  }
  for (const auto& node : nodes_) {
    node->pending_barriers.clear();
  }
  state_cv_.notify_all();
}

}  // namespace fe::detail
