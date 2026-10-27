// Debug hooks of a graph instance (flowengine/debug.h, internal/debug.h): stops hold one
// node in the scheduler (NodeRuntime::debug_stop), never a worker thread.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/debug.h"
#include "flowengine/event.h"
#include "flowengine/input_group.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/schema_registry.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/debug.h"
#include "internal/edge_queue.h"
#include "internal/input_group.h"
#include "internal/instance.h"

#ifdef FE_HAVE_DEBUG  // FE_WITH_DEBUG=OFF compiles this file to nothing

namespace fe::detail {
namespace {

// NodeRuntime::debug_step while the activation of an Activation step runs: no other
// activation of the node starts until it finished (and the node is held after it).
constexpr std::uint8_t kStepRunning = 0xFF;

constexpr std::uint8_t step_code(StepKind kind) noexcept {
  return static_cast<std::uint8_t>(static_cast<unsigned>(kind) + 1U);
}

const Packet* first_packet(const std::vector<std::vector<PacketRef>>& inputs) noexcept {
  for (const std::vector<PacketRef>& port : inputs) {
    for (const PacketRef& packet : port) {
      if (packet != nullptr) {
        return packet.get();
      }
    }
  }
  return nullptr;
}

std::string describe(const DebugStop& stop) {
  std::string text =
      "debug stop " + std::to_string(stop.id) + " at " + std::string(stop_point_name(stop.point));
  if (!stop.node.empty()) {
    text += " of node '" + stop.node + "'";
  }
  if (!stop.edge.empty()) {
    text += " (edge '" + stop.edge + "')";
  }
  if (stop.breakpoint != 0) {
    text += ": breakpoint " + std::to_string(stop.breakpoint);
  } else if (stop.step.has_value()) {
    text += ": " + std::string(step_kind_name(*stop.step)) + " step";
  }
  return text;
}

}  // namespace

// ---- Session side ----

Status InstanceCore::attach_debug(const std::shared_ptr<DebugCore>& core) {
  {
    const std::scoped_lock lock(mutex_);
    if (debug_ != nullptr && debug_ != core && !debug_->closed()) {
      return failed_precondition_error("graph '" + graph_.name() +
                                       "': a debug session is already open on this instance");
    }
    if (debug_ != nullptr && debug_ != core) {
      // A closed session whose close() has not detached yet: its stops end here, or they
      // would hold nodes no session knows.
      debug_release_all_locked();
      drain_locked();
    }
    debug_ = core;
  }
  core->add_instance(shared_from_this());
  if (core->closed()) {
    detach_debug(core.get());  // closed meanwhile: close() may have missed this instance
  }
  return {};
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void InstanceCore::detach_debug(const DebugCore* core) noexcept {
  const std::scoped_lock lock(mutex_);
  if (debug_ == nullptr || debug_.get() != core) {
    return;
  }
  debug_release_all_locked();
  debug_.reset();
  drain_locked();
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): core, stop, point, step.
Status InstanceCore::debug_resume(const DebugCore* core, std::uint64_t stop, StopPoint point,
                                  std::optional<StepKind> step) {
  const std::scoped_lock lock(mutex_);
  if (debug_ != nullptr && debug_.get() == core) {
    for (std::size_t n = 0; n < nodes_.size(); ++n) {
      NodeRuntime& node = *nodes_[n];
      if (node.debug_stop != stop) {
        continue;
      }
      node.debug_stop = 0;
      --debug_holds_;
      debug_->close_stop(stop);
      node.debug_step =
          step.has_value() && *step != StepKind::Phase ? step_code(*step) : std::uint8_t{0};
      // The bundle the node was held before goes without hitting its breakpoint again.
      node.debug_pass = point == StopPoint::BeforeActivation;
      mark_dirty_locked(n);
      drain_locked();
      notify_controller_locked();
      return {};
    }
  }
  return not_found_error("debug stop " + std::to_string(stop) + " has ended");
}

namespace {

void snapshot_bundle(const MatchBundle& bundle, std::size_t max_packets, NodeSnapshot& out) {
  for (const std::vector<PacketRef>& port : bundle.inputs) {
    std::vector<PacketRef> shown(port.begin(), port.begin() + static_cast<std::ptrdiff_t>(std::min(
                                                                  port.size(), max_packets)));
    out.truncated += port.size() - shown.size();
    out.bundle.push_back(std::move(shown));
  }
  out.bundle_group = std::string(bundle.info.group_id);
  out.bundle_reason = std::string(match_reason_name(bundle.info.reason));
  out.bundle_key = bundle.info.key;
}

void snapshot_group(const InputGroupRuntime& group, std::size_t max_packets, NodeSnapshot& out) {
  std::size_t shown = 0;
  group.visit_buffered([&](const std::string& port, const GroupPacket& packet) {
    if (shown < max_packets) {
      ++shown;
      out.candidates.push_back({group.id(), port, packet.used, packet.packet});
    } else {
      ++out.truncated;
    }
    return true;
  });
}

void snapshot_edge(const EdgeQueue& edge, std::size_t max_packets, NodeSnapshot& out) {
  NodeSnapshot::Input input;
  input.edge = edge.id();
  input.depth = edge.data_size();
  input.bytes = edge.bytes();
  input.staged = edge.staged();
  const std::size_t shown = std::min(edge.size(), max_packets);
  for (std::size_t i = 0; i < shown; ++i) {
    input.head.push_back(edge.at(i).packet);
  }
  out.truncated += edge.size() - shown;
  out.inputs.push_back(std::move(input));
}

}  // namespace

Result<NodeSnapshot> InstanceCore::debug_snapshot(std::string_view node,
                                                  std::size_t max_packets) const {
  const std::scoped_lock lock(mutex_);
  const auto found = std::find_if(nodes_.begin(), nodes_.end(),
                                  [node](const auto& runtime) { return runtime->id == node; });
  if (found == nodes_.end()) {
    return not_found_error("graph '" + graph_.name() + "' has no node '" + std::string(node) + "'");
  }
  const NodeRuntime& runtime = **found;
  NodeSnapshot out;
  out.node = runtime.id;
  if (runtime.parked != nullptr) {
    snapshot_bundle(*runtime.parked, max_packets, out);
  }
  for (const auto& group : runtime.groups) {
    snapshot_group(*group, max_packets, out);
  }
  for (const auto& port : runtime.input_edges) {
    for (const std::size_t e : port) {
      snapshot_edge(*edges_[e], max_packets, out);
    }
  }
  return out;
}

// ---- Packet intervention ----

namespace {

DebugAction intervention_action(Intervention kind) noexcept {
  switch (kind) {
    case Intervention::Inject:
      return DebugAction::Injected;
    case Intervention::Replace:
      return DebugAction::Replaced;
    case Intervention::Drop:
      return DebugAction::Dropped;
    case Intervention::Duplicate:
      return DebugAction::Duplicated;
  }
  return DebugAction::Injected;
}

std::string_view intervention_past(Intervention kind) noexcept {
  switch (kind) {
    case Intervention::Inject:
      return "injected";
    case Intervention::Replace:
      return "replaced";
    case Intervention::Drop:
      return "dropped";
    case Intervention::Duplicate:
      return "duplicated";
  }
  return "";
}

}  // namespace

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the stop, then the intervention.
Result<PacketRef> InstanceCore::debug_intervene(const DebugCore* core, const DebugStop& stop,
                                                const PacketRef& held, Intervention kind,
                                                std::string_view edge, Packet* packet) {
  const std::scoped_lock lock(mutex_);
  const auto node = std::find_if(nodes_.begin(), nodes_.end(), [&stop](const auto& runtime) {
    return runtime->debug_stop == stop.id;
  });
  if (debug_ == nullptr || debug_.get() != core || node == nodes_.end()) {
    return not_found_error("debug stop " + std::to_string(stop.id) + " has ended");
  }
  const auto n = static_cast<std::size_t>(node - nodes_.begin());
  FE_ASSIGN_OR_RETURN(const std::size_t e,
                      debug_input_edge_locked(n, kind == Intervention::Inject ? edge : stop.edge));
  const std::int64_t now = monotonic_ns();
  Result<PacketRef> result = kind == Intervention::Inject
                                 ? debug_inject_locked(e, *packet, now)
                                 : debug_edit_locked(kind, e, held, packet, now);
  FE_RETURN_IF_ERROR(result.status());
  const Packet& subject =
      kind == Intervention::Drop || kind == Intervention::Duplicate ? *held : **result;
  debug_intervened_locked(n, stop, kind, e, subject);
  mark_dirty_locked(n);
  mark_dirty_locked(edge_producer_[e]);
  drain_locked();
  notify_controller_locked();
  return kind == Intervention::Inject || kind == Intervention::Duplicate ? held : *result;
}

Result<std::size_t> InstanceCore::debug_input_edge_locked(std::size_t node,
                                                          std::string_view edge) const {
  const auto found = std::find_if(edges_.begin(), edges_.end(),
                                  [edge](const auto& queue) { return queue->id() == edge; });
  if (found == edges_.end()) {
    return not_found_error("graph '" + graph_.name() + "' has no edge '" + std::string(edge) + "'");
  }
  const auto e = static_cast<std::size_t>(found - edges_.begin());
  if (edge_consumer_[e] != node) {
    return invalid_argument_error("edge '" + std::string(edge) + "' does not feed the held node '" +
                                  nodes_[node]->id + "'");
  }
  return e;
}

Status InstanceCore::debug_check_packet_locked(std::size_t e, const Packet& packet) const {
  const NodeRuntime& consumer = *nodes_[edge_consumer_[e]];
  const PortDescriptor& port = consumer.descriptor.inputs[edge_consumer_port_[e]];
  const std::string where =
      "edge '" + edges_[e]->id() + "' (port '" + consumer.id + "." + port.id + "')";
  if (is_control(packet)) {
    return invalid_argument_error(where + ": only data packets can be injected, not " +
                                  std::string(control_kind_name(control_kind(packet))) +
                                  " packets");
  }
  const PacketHeader& header = packet.header();
  // The same rule as an edge into the port: the packet is the producer side.
  PortDescriptor packet_port;
  packet_port.schema_id = header.schema_id;
  packet_port.schema_version = header.schema_version;
  const Result<SchemaMatch> schema =
      match_schema(packet_port, port, graph_.find_schema(port.schema_id));
  if (!schema.ok()) {
    return invalid_argument_error(
        where + ": packet schema " + std::to_string(header.schema_id) + " v" +
        std::to_string(header.schema_version) + " does not match the port's schema " +
        std::to_string(port.schema_id) + " v" + std::to_string(port.schema_version) + ": " +
        schema.status().message());
  }
  for (std::size_t i = 0; i < packet.payload_count(); ++i) {
    const MemoryDomain domain = packet.payload(i).memory_domain();
    if (domain != port.memory_domain) {
      return invalid_argument_error(where + ": payload " + std::to_string(i) + " is in " +
                                    std::string(memory_domain_name(domain)) +
                                    " memory, the port takes " +
                                    std::string(memory_domain_name(port.memory_domain)));
    }
  }
  return {};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): edge, packet, then time.
Result<PacketRef> InstanceCore::debug_inject_locked(std::size_t e, Packet& packet,
                                                    std::int64_t now) {
  FE_RETURN_IF_ERROR(debug_check_packet_locked(e, packet));
  if (edge_control_[e].eos) {
    return failed_precondition_error("edge '" + edges_[e]->id() +
                                     "' has ended: its End-of-Stream was taken");
  }
  const NodeRuntime& producer = *nodes_[edge_producer_[e]];
  if (packet.header().config_epoch == 0 && producer.config != nullptr) {
    packet.header().config_epoch = producer.config->epoch;
  }
  if (packet.header().membership_epoch == 0) {
    packet.header().membership_epoch = membership_epoch_;
  }
  PacketRef shared = std::make_shared<const Packet>(std::move(packet));
  FE_RETURN_IF_ERROR(edges_[e]->debug_insert(edges_[e]->size(), shared, now));
  tap_locked(e, shared);
  return shared;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): kind, edge, then the packets.
Result<PacketRef> InstanceCore::debug_edit_locked(Intervention kind, std::size_t e,
                                                  const PacketRef& held, Packet* packet,
                                                  std::int64_t now) {
  EdgeQueue& queue = *edges_[e];
  const std::size_t position = held != nullptr ? queue.debug_find(held.get()) : queue.size();
  if (position == queue.size()) {
    return failed_precondition_error("the held packet is no longer queued in edge '" + queue.id() +
                                     "' (taken, dropped, staged or spilled)");
  }
  PacketRef shared;
  if (kind == Intervention::Drop) {
    const Status removed = queue.debug_remove(position, now);
    if (!removed.ok()) {
      fail_locked(removed);
      return removed;
    }
    return shared;
  }
  if (kind == Intervention::Replace) {
    FE_RETURN_IF_ERROR(debug_check_packet_locked(e, *packet));
    Packet replacement = std::move(*packet);
    replacement.header() = held->header();
    shared = std::make_shared<const Packet>(std::move(replacement));
    FE_RETURN_IF_ERROR(queue.debug_replace(position, shared));
  } else {
    shared = std::make_shared<const Packet>(*held);  // header copy, payloads shared
    FE_RETURN_IF_ERROR(queue.debug_insert(position + 1, shared, now));
  }
  tap_locked(e, shared);
  return shared;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node, stop, kind, edge, packet.
void InstanceCore::debug_intervened_locked(std::size_t n, const DebugStop& stop, Intervention kind,
                                           std::size_t e, const Packet& packet) {
  const PacketHeader& header = packet.header();
  Event event;
  event.kind = EventKind::Debug;
  event.severity = LogLevel::Warn;
  event.component = "debug";
  event.message =
      "debug stop " + std::to_string(stop.id) + ": " + std::string(intervention_past(kind)) +
      " packet " + std::to_string(header.packet_id) + " (sequence " +
      std::to_string(header.sequence) + ") " + (kind == Intervention::Inject ? "into" : "in") +
      " edge '" + edges_[e]->id() + "'";
  DebugEvent detail;
  detail.action = intervention_action(kind);
  detail.stop = stop.id;
  detail.breakpoint = stop.breakpoint;
  detail.point = stop.point;
  detail.step = stop.step;
  detail.edge = edges_[e]->id();
  event.debug = std::move(detail);
  event.has_packet = true;
  event.packet_id = header.packet_id;
  event.packet_sequence = header.sequence;
  event.trace_id_high = header.trace.trace_id_high;
  event.trace_id_low = header.trace.trace_id_low;
  publish(std::move(event), log_context(n, run_id_));
  debug_taint_locked();  // the stop tainted the run already: normally a no-op
}

// ---- Hooks (instance lock held, debug_ set) ----

bool InstanceCore::debug_hits_locked() const noexcept {
  return dispatching_ && !cancelled() && !stopping_;
}

bool InstanceCore::debug_hold_before_locked(std::size_t n) {
  NodeRuntime& node = *nodes_[n];
  if (node.debug_pass) {
    node.debug_pass = false;
    return false;
  }
  if (!debug_hits_locked()) {
    return false;
  }
  if (node.debug_step == kStepRunning) {
    return true;  // the Activation step's activation runs: no other one starts
  }
  const std::vector<std::vector<PacketRef>>* inputs =
      node.parked != nullptr ? &node.parked->inputs : nullptr;
  const bool step = node.debug_step == step_code(StepKind::Bundle);
  // Breakpoints count their hits even when a step stops here anyway.
  const std::uint64_t breakpoint =
      debug_->match_node(BreakpointKind::BeforeActivation, node.id, inputs);
  if (!step && breakpoint == 0) {
    return false;
  }
  DebugStop stop;
  stop.point = StopPoint::BeforeActivation;
  stop.breakpoint = breakpoint;
  if (step) {
    stop.step = StepKind::Bundle;
  }
  const Packet* first = inputs != nullptr ? first_packet(*inputs) : nullptr;
  if (first != nullptr) {
    stop.packet = first->header();
  }
  debug_hold_locked(n, std::move(stop), StopCapture{});
  return true;
}

void InstanceCore::debug_arm_locked(ActivationState& state) {
  if (state.kind != ActivationKind::Process) {
    return;
  }
  NodeRuntime& node = *nodes_[state.node];
  const bool step = node.debug_step == step_code(StepKind::Activation);
  if (step) {
    node.debug_step = kStepRunning;
  }
  if (step || debug_->wants_after(node.id)) {
    state.debug = std::make_unique<ActivationDebug>();
    state.debug->stop_after = step;
  }
}

void InstanceCore::debug_finished_locked(ActivationState& state) {
  NodeRuntime& node = *nodes_[state.node];
  const bool step = state.debug != nullptr && state.debug->stop_after;
  if (step && node.debug_step == kStepRunning) {
    node.debug_step = 0;
  }
  if (!debug_hits_locked()) {
    return;
  }
  const std::uint64_t breakpoint =
      debug_->match_node(BreakpointKind::AfterActivation, node.id, &state.inputs);
  if (!step && breakpoint == 0) {
    return;
  }
  DebugStop stop;
  stop.point = StopPoint::AfterActivation;
  stop.breakpoint = breakpoint;
  if (step) {
    stop.step = StepKind::Activation;
  }
  if (const Packet* first = first_packet(state.inputs)) {
    stop.packet = first->header();
  }
  StopCapture capture;
  capture.inputs = state.inputs;
  if (state.debug != nullptr) {
    capture.outputs = std::move(state.debug->outputs);
  }
  if (state.match.group != kNoInputGroup) {
    capture.group = std::string(state.match.group_id);
    capture.reason = std::string(match_reason_name(state.match.reason));
    capture.key = state.match.key;
  }
  debug_hold_locked(state.node, std::move(stop), std::move(capture));
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): state, port, packet.
void InstanceCore::debug_emitted_locked(ActivationState& state, std::size_t port,
                                        const PacketRef& packet) {
  if (is_control(*packet)) {
    return;
  }
  if (state.debug != nullptr && state.debug->outputs.size() < kMaxCapturedOutputs) {
    state.debug->outputs.push_back(packet);
  }
  const NodeRuntime& node = *nodes_[state.node];
  if (node.debug_step != step_code(StepKind::Packet) || !debug_hits_locked()) {
    return;
  }
  DebugStop stop;
  stop.point = StopPoint::PacketEmitted;
  stop.step = StepKind::Packet;
  if (!node.output_edges[port].empty()) {
    stop.edge = edges_[node.output_edges[port].front()]->id();
  }
  stop.packet = packet->header();
  StopCapture capture;
  capture.packet = packet;
  debug_hold_locked(state.node, std::move(stop), std::move(capture));
}

void InstanceCore::debug_pushed_locked(std::size_t e, const PacketRef& packet) {
  if (is_control(*packet) || !debug_hits_locked()) {
    return;
  }
  const std::size_t consumer = edge_consumer_[e];
  const std::uint64_t breakpoint =
      debug_->match_push(edges_[e]->id(), nodes_[consumer]->id, *packet);
  if (breakpoint == 0) {
    return;
  }
  DebugStop stop;
  stop.point = StopPoint::EdgePush;
  stop.breakpoint = breakpoint;
  stop.edge = edges_[e]->id();
  stop.packet = packet->header();
  StopCapture capture;
  capture.packet = packet;
  debug_hold_locked(consumer, std::move(stop), std::move(capture));
}

void InstanceCore::debug_hold_locked(std::size_t n, DebugStop stop, StopCapture capture) {
  NodeRuntime& node = *nodes_[n];
  // A pending pass survives: the bundle the node was held before still goes once resumed.
  node.debug_step = 0;
  if (node.debug_stop != 0) {
    return;  // held already: the hit was counted
  }
  const LogContext context = log_context(n, run_id_);
  stop.graph = graph_.name();
  stop.run_id = run_id_;
  stop.plan_run_id = context.plan_run_id;
  stop.phase = context.phase;
  stop.node = node.id;
  stop.time_ns = monotonic_ns();
  DebugEvent detail;
  detail.action = DebugAction::Stopped;
  detail.breakpoint = stop.breakpoint;
  detail.point = stop.point;
  detail.step = stop.step;
  detail.edge = stop.edge;
  const std::uint64_t id = debug_->open_stop(stop, weak_from_this(), n, std::move(capture));
  if (id == 0) {
    return;  // the session closed
  }
  stop.id = id;
  node.debug_stop = id;
  ++debug_holds_;
  set_deadline_locked(n, kNever);
  Event event;
  event.kind = EventKind::Debug;
  event.severity = LogLevel::Info;
  event.component = "debug";
  event.message = describe(stop);
  detail.stop = id;
  event.debug = std::move(detail);
  if (stop.packet.has_value()) {
    event.has_packet = true;
    event.packet_id = stop.packet->packet_id;
    event.packet_sequence = stop.packet->sequence;
    event.trace_id_high = stop.packet->trace.trace_id_high;
    event.trace_id_low = stop.packet->trace.trace_id_low;
  }
  publish(std::move(event), context);
  debug_taint_locked();
}

void InstanceCore::debug_release_all_locked() {
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    NodeRuntime& node = *nodes_[n];
    node.debug_step = 0;
    node.debug_pass = false;
    if (node.debug_stop != 0) {
      const std::uint64_t stop = node.debug_stop;
      node.debug_stop = 0;
      --debug_holds_;
      debug_->close_stop(stop);
      mark_dirty_locked(n);
    }
  }
  notify_controller_locked();
}

void InstanceCore::debug_taint_locked() {
  if (debug_tainted_) {
    return;
  }
  debug_tainted_ = true;
  debug_->note_tainted();
  Event event;
  event.kind = EventKind::Debug;
  event.severity = LogLevel::Warn;
  event.component = "debug";
  event.message = "graph run " + std::to_string(run_id_) + " of graph '" + graph_.name() +
                  "' is debug-tainted: a breakpoint or step changed its live behaviour";
  DebugEvent detail;
  detail.action = DebugAction::Tainted;
  event.debug = std::move(detail);
  publish(std::move(event), log_context(kNoIndex, run_id_));
}

}  // namespace fe::detail

#endif  // FE_HAVE_DEBUG
