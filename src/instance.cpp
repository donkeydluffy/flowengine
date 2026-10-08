#include "internal/instance.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/domain.h"
#include "internal/edge_queue.h"
#include "internal/graph_data.h"
#include "internal/input_group.h"
#include "internal/input_group_config.h"

namespace fe::detail {

// ---- Internal nodes for graph inputs and outputs ----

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

// Collects the packets of one graph output.
class GraphOutputNode final : public Node {
 public:
  std::string name;
  std::size_t limit = 0;
  std::vector<PacketRef> collected;  // InstanceSerial; read by the controller when idle

  Status process(ProcessContext& ctx) override {
    if (collected.size() >= limit) {
      return resource_exhausted_error("graph output '" + name + "' exceeded max_output_packets (" +
                                      std::to_string(limit) + ")");
    }
    collected.push_back(ctx.input_ref(0));
    return {};
  }
};

namespace {

std::uint64_t next_run_id() noexcept {
  static std::atomic<std::uint64_t> counter{1};
  return counter.fetch_add(1, std::memory_order_relaxed);
}

std::uint64_t next_instance_serial() noexcept {
  static std::atomic<std::uint64_t> counter{1};
  return counter.fetch_add(1, std::memory_order_relaxed);
}

NodeDescriptor internal_descriptor(NodeRole role) {
  NodeDescriptor descriptor;
  descriptor.concurrency = Concurrency::instance_serial();
  if (role == NodeRole::GraphInput) {
    descriptor.type_id = "fe.internal.graph_input";
    descriptor.outputs.push_back(PortDescriptor::of("out"));
  } else {
    descriptor.type_id = "fe.internal.graph_output";
    descriptor.inputs.push_back(PortDescriptor::of("in"));
  }
  return descriptor;
}

std::uint32_t slot_limit_for(const Concurrency& concurrency, const Domain& domain) {
  switch (concurrency.model) {
    case ConcurrencyModel::Reentrant:
    case ConcurrencyModel::KeySerial:
      return domain.max_inflight_per_node();
    case ConcurrencyModel::MaxConcurrency:
    case ConcurrencyModel::ExternalAsync:
      return concurrency.limit;
    case ConcurrencyModel::InstanceSerial:
    case ConcurrencyModel::DedicatedThread:
    case ConcurrencyModel::GpuQueueBound:
      return 1;
  }
  return 1;
}

}  // namespace

// ---- Matcher budget ----

Status MatcherBudgetPool::reserve(const MatcherBudget& demand, const std::string& graph_name) {
  const std::scoped_lock lock(mutex_);
  const MatcherBudget total = add_demand(used_, demand);
  const std::string excess = budget_excess(total, limit_);
  if (!excess.empty()) {
    return resource_exhausted_error("graph '" + graph_name +
                                    "': the engine's matcher budget is exhausted: with the "
                                    "graph instances already created, " +
                                    excess);
  }
  used_ = total;
  return {};
}

void MatcherBudgetPool::release(const MatcherBudget& demand) noexcept {
  const std::scoped_lock lock(mutex_);
  used_.max_packets -= std::min(used_.max_packets, demand.max_packets);
  used_.max_bytes -= std::min(used_.max_bytes, demand.max_bytes);
}

void execute_activation(const std::shared_ptr<ActivationState>& state) {
  const std::shared_ptr<InstanceCore> instance = state->instance;
  instance->execute(state);
}

// ---- Construction ----

InstanceCore::InstanceCore(GraphRevision graph, EngineEnvironment environment)
    : graph_(std::move(graph)),
      environment_(std::move(environment)),
      serial_(next_instance_serial()) {}

InstanceCore::~InstanceCore() {
  if (environment_.matcher_budget != nullptr) {
    environment_.matcher_budget->release(reserved_);
  }
}

Result<std::shared_ptr<InstanceCore>> InstanceCore::create(const GraphRevision& graph,
                                                           EngineEnvironment environment) {
  std::shared_ptr<InstanceCore> core(new InstanceCore(graph, std::move(environment)));
  const GraphData& data = GraphAccess::data(graph);
  FE_RETURN_IF_ERROR(core->reserve_matcher_budget());
  for (std::size_t i = 0; i < data.nodes.size(); ++i) {
    FE_RETURN_IF_ERROR(core->add_user_node(data.nodes[i], data.factories[i]));
  }
  for (const GraphPortBinding& binding : data.inputs) {
    core->input_nodes_.push_back(core->nodes_.size());
    core->add_internal_node(NodeRole::GraphInput, binding.name);
  }
  for (const GraphPortBinding& binding : data.outputs) {
    core->output_nodes_.push_back(core->nodes_.size());
    core->add_internal_node(NodeRole::GraphOutput, binding.name);
  }

  core->wire_edges(data);
  FE_RETURN_IF_ERROR(core->finish_nodes(data));
  core->order_ = core->input_nodes_;
  core->order_.insert(core->order_.end(), data.topological_order.begin(),
                      data.topological_order.end());
  core->order_.insert(core->order_.end(), core->output_nodes_.begin(), core->output_nodes_.end());

  FE_RETURN_IF_ERROR(core->run_lifecycle_setup());
  for (const auto& node : core->nodes_) {
    if (node->dedicated) {
      node->domain->start();
    }
  }
  return core;
}

void InstanceCore::wire_edges(const GraphData& data) {
  const auto index_of = [&data](const std::string& id) {
    for (std::size_t i = 0; i < data.nodes.size(); ++i) {
      if (data.nodes[i].id == id) {
        return i;
      }
    }
    return std::size_t{0};  // unreachable: the revision is validated
  };
  for (const GraphEdge& edge : data.edges) {
    const std::size_t from = index_of(edge.from.node);
    const std::size_t to = index_of(edge.to.node);
    add_edge(edge.id, from, data.nodes[from].descriptor.output_index(edge.from.port), to,
             data.nodes[to].descriptor.input_index(edge.to.port), edge.options);
  }
  for (std::size_t i = 0; i < data.inputs.size(); ++i) {
    const GraphPortBinding& binding = data.inputs[i];
    const std::size_t to = index_of(binding.node);
    add_edge("input:" + binding.name + "->" + binding.node + "." + binding.port, input_nodes_[i], 0,
             to, data.nodes[to].descriptor.input_index(binding.port), binding.options);
  }
  for (std::size_t i = 0; i < data.outputs.size(); ++i) {
    const GraphPortBinding& binding = data.outputs[i];
    const std::size_t from = index_of(binding.node);
    add_edge(binding.node + "." + binding.port + "->output:" + binding.name, from,
             data.nodes[from].descriptor.output_index(binding.port), output_nodes_[i], 0,
             binding.options);
  }
}

Status InstanceCore::reserve_matcher_budget() {
  if (environment_.matcher_budget == nullptr) {
    return {};
  }
  const MatcherBudget demand = graph_.matcher_demand();
  FE_RETURN_IF_ERROR(environment_.matcher_budget->reserve(demand, graph_.name()));
  reserved_ = demand;
  return {};
}

Status InstanceCore::finish_nodes(const GraphData& data) {
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    NodeRuntime* node = nodes_[n].get();
    // Only nodes without input ports are sources. A node whose (optional) inputs are all
    // unconnected never receives data, so it only gets its flush activation.
    node->is_source = node->descriptor.inputs.empty();
    node->has_inputs = std::any_of(node->input_edges.begin(), node->input_edges.end(),
                                   [](const auto& edges) { return !edges.empty(); });
    if (node->role == NodeRole::User) {
      FE_RETURN_IF_ERROR(create_groups(*node, data.nodes[n].input_groups));
    } else if (!node->descriptor.inputs.empty()) {
      FE_RETURN_IF_ERROR(create_groups(*node, {implicit_input_group(node->descriptor)}));
    }
    if (std::find(domains_used_.begin(), domains_used_.end(), node->domain) ==
        domains_used_.end()) {
      domains_used_.push_back(node->domain);
    }
  }
  return {};
}

Status InstanceCore::create_groups(NodeRuntime& node, const std::vector<InputGroupSpec>& specs) {
  for (std::size_t g = 0; g < specs.size(); ++g) {
    FE_ASSIGN_OR_RETURN(std::unique_ptr<InputGroupRuntime> group,
                        InputGroupRuntime::create(node.descriptor, g, specs[g]));
    node.groups.push_back(std::move(group));
  }
  return {};
}

Status InstanceCore::add_user_node(const GraphNode& node, NodeFactory factory) {
  auto runtime = std::make_unique<NodeRuntime>();
  runtime->id = node.id;
  runtime->descriptor = node.descriptor;
  runtime->options = node.options;
  runtime->factory = std::move(factory);
  const Concurrency& concurrency = node.descriptor.concurrency;
  const std::string where = "graph '" + graph_.name() + "': node '" + node.id + "': ";
  if (concurrency.model == ConcurrencyModel::DedicatedThread) {
    // The private thread replaces placement, but a named domain must still exist.
    if (!node.options.domain.empty() &&
        environment_.domains.find(node.options.domain) == environment_.domains.end()) {
      return not_found_error(where + "unknown execution domain '" + node.options.domain + "'");
    }
    ExecutionDomainOptions options;
    options.name = "dedicated:" + node.id;
    options.workers = 1;
    runtime->domain = std::make_shared<Domain>(std::move(options), true);
    runtime->dedicated = true;
  } else {
    const std::string name =
        node.options.domain.empty() ? std::string(kDefaultDomain) : node.options.domain;
    const auto it = environment_.domains.find(name);
    if (it == environment_.domains.end()) {
      return not_found_error(where + "unknown execution domain '" + name + "'");
    }
    runtime->domain = it->second;
    if (node.descriptor.may_block && it->second->options().low_latency &&
        !node.options.allow_blocking_on_low_latency) {
      return failed_precondition_error(
          where + "type '" + node.descriptor.type_id +
          "' may block and cannot run on low-latency " + "domain '" + name +
          "' (set NodeOptions::allow_blocking_on_low_latency to override)");
    }
  }
  runtime->slot_limit = slot_limit_for(concurrency, *runtime->domain);
  runtime->key_serial = concurrency.model == ConcurrencyModel::KeySerial;
  runtime->external_async = concurrency.model == ConcurrencyModel::ExternalAsync;
  runtime->input_edges.resize(node.descriptor.inputs.size());
  runtime->output_edges.resize(node.descriptor.outputs.size());
  nodes_.push_back(std::move(runtime));
  return {};
}

void InstanceCore::add_internal_node(NodeRole role, const std::string& name) {
  auto runtime = std::make_unique<NodeRuntime>();
  runtime->id = (role == NodeRole::GraphInput ? "input:" : "output:") + name;
  runtime->descriptor = internal_descriptor(role);
  runtime->role = role;
  runtime->domain = environment_.domains.find(kDefaultDomain)->second;
  runtime->slot_limit = 1;
  runtime->input_edges.resize(runtime->descriptor.inputs.size());
  runtime->output_edges.resize(runtime->descriptor.outputs.size());
  if (role == NodeRole::GraphOutput) {
    auto output = std::make_unique<GraphOutputNode>();
    output->name = name;
    runtime->graph_output = output.get();
    runtime->node = std::move(output);
  } else {
    auto input = std::make_unique<GraphInputNode>();
    runtime->graph_input = input.get();
    runtime->node = std::move(input);
  }
  nodes_.push_back(std::move(runtime));
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): private, called with named indices.
void InstanceCore::add_edge(std::string id, std::size_t from, std::size_t from_port, std::size_t to,
                            std::size_t to_port, const EdgeOptions& options) {
  const std::size_t index = edges_.size();
  SpillEnvironment spill{
      environment_.spill_prefix + "-i" + std::to_string(serial_) + "-e" + std::to_string(index),
      environment_.spill_pool};
  edges_.push_back(std::make_unique<EdgeQueue>(std::move(id), options, std::move(spill),
                                               nodes_[to]->arrival_counter));
  edge_producer_.push_back(from);
  edge_consumer_.push_back(to);
  edge_consumer_port_.push_back(to_port);
  nodes_[from]->output_edges[from_port].push_back(index);
  nodes_[to]->input_edges[to_port].push_back(index);
}

Status InstanceCore::lifecycle_error(std::size_t node, std::string_view step,
                                     const Status& status) const {
  const NodeRuntime& runtime = *nodes_[node];
  return {status.code(), "graph '" + graph_.name() + "': node '" + runtime.id + "' (type " +
                             runtime.descriptor.type_id + ") " + std::string(step) +
                             " failed: " + status.message()};
}

Status InstanceCore::run_lifecycle_setup() {
  // Create, in lifecycle order.
  for (const std::size_t n : order_) {
    NodeRuntime& node = *nodes_[n];
    if (node.role == NodeRole::User) {
      node.node = node.factory();
      if (node.node == nullptr) {
        destroy_nodes_reverse();
        return lifecycle_error(n, "create", internal_error("factory returned no node"));
      }
    }
    created_.push_back(n);
  }
  const auto each = [this](std::string_view step, const auto& call) -> Status {
    for (const std::size_t n : order_) {
      const Status status = call(*nodes_[n]);
      if (!status.ok()) {
        Status error = lifecycle_error(n, step, status);
        destroy_nodes_reverse();
        return error;
      }
    }
    return {};
  };
  FE_RETURN_IF_ERROR(each("configure", [](NodeRuntime& node) {
    return node.node->configure(NodeConfig{node.id, node.options.params});
  }));
  FE_RETURN_IF_ERROR(each("prepare", [this](NodeRuntime& node) {
    LifecycleContext ctx(node.id, environment_.hooks);
    return node.node->prepare(ctx);
  }));
  FE_RETURN_IF_ERROR(each("initialize_state", [this](NodeRuntime& node) {
    InitializeStateContext ctx(node.id, environment_.hooks);
    return node.node->initialize_state(ctx);
  }));
  return each("warmup", [this](NodeRuntime& node) {
    LifecycleContext ctx(node.id, environment_.hooks);
    return node.node->warmup(ctx);
  });
}

void InstanceCore::destroy_nodes_reverse() noexcept {
  for (auto it = created_.rbegin(); it != created_.rend(); ++it) {
    nodes_[*it]->node.reset();
  }
  created_.clear();
}

void InstanceCore::destroy_nodes() noexcept {
  for (const auto& node : nodes_) {
    if (node->dedicated) {
      node->domain->stop();
    }
  }
  destroy_nodes_reverse();
}

// ---- Run control ----

Status InstanceCore::start_nodes() {
  for (const std::size_t n : order_) {
    NodeRuntime& node = *nodes_[n];
    LifecycleContext ctx(node.id, environment_.hooks);
    const Status status = node.node->start(ctx);
    if (!status.ok()) {
      Status error = lifecycle_error(n, "start", status);
      (void)stop_nodes(StopMode::Abort);
      return error;
    }
    node.started = true;
  }
  return {};
}

Status InstanceCore::stop_nodes(StopMode mode) {
  Status first;
  for (const std::size_t n : order_) {
    NodeRuntime& node = *nodes_[n];
    if (!node.started) {
      continue;
    }
    node.started = false;
    LifecycleContext ctx(node.id, environment_.hooks);
    const Status status = node.node->stop(ctx, mode);
    if (!status.ok() && first.ok()) {
      first = lifecycle_error(n, "stop", status);
    }
  }
  return first;
}

void InstanceCore::notify_cancel() noexcept {
  for (const auto& node : nodes_) {
    node->node->on_cancel();
  }
}

void InstanceCore::wait_idle(std::unique_lock<std::mutex>& lock) {
  for (;;) {
    if (cancelled()) {
      if (!cancel_notified_) {
        cancel_notified_ = true;
        lock.unlock();
        notify_cancel();
        lock.lock();
        continue;
      }
      idle_.wait(lock, [this] { return in_flight_ == 0; });
      return;
    }
    const std::int64_t deadline = earliest_deadline_locked();
    if (in_flight_ == 0 && deadline == kNever) {
      return;
    }
    const std::int64_t now = monotonic_ns();
    if (deadline <= now) {
      fire_timers_locked(now);
      continue;
    }
    const bool activations = in_flight_ > 0;
    const auto wake = [this, activations] {
      return cancelled() || timers_changed_ || (activations && in_flight_ == 0);
    };
    timer_waiter_ = true;
    wake_at_ = deadline;
    timers_changed_ = false;
    if (deadline == kNever) {
      idle_.wait(lock, wake);
    } else {
      const std::chrono::steady_clock::time_point until{std::chrono::nanoseconds(deadline)};
      idle_.wait_until(lock, until, wake);
    }
    timer_waiter_ = false;
    wake_at_ = kNever;
  }
}

void InstanceCore::set_deadline_locked(std::size_t node, std::int64_t deadline) {
  nodes_[node]->deadline = deadline;
  if (timer_waiter_ && deadline < wake_at_) {
    timers_changed_ = true;
    idle_.notify_all();
  }
}

std::int64_t InstanceCore::earliest_deadline_locked() const {
  std::int64_t earliest = kNever;
  for (const auto& node : nodes_) {
    earliest = std::min(earliest, node->deadline);
  }
  return earliest;
}

void InstanceCore::fire_timers_locked(std::int64_t now) {
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    if (nodes_[n]->deadline <= now) {
      nodes_[n]->deadline = kNever;
      mark_dirty_locked(n);
    }
  }
  drain_locked();
}

std::size_t InstanceCore::clear_groups_locked() {
  std::size_t discarded = 0;
  for (const auto& node : nodes_) {
    for (const auto& group : node->groups) {
      discarded += group->clear();
    }
    if (node->parked != nullptr) {
      discarded += node->parked->consumed;
      node->parked.reset();
    }
    node->deadline = kNever;
  }
  return discarded;
}

void InstanceCore::report_unresolved_stall_locked() {
  if (!cancelled()) {
    // Closing the consumer's group did not drain an edge that was already stalled before
    // the flush (e.g. its consumer is itself backpressured): report the stall.
    for (const std::size_t e : exempt_edges_) {
      if (edges_[e]->staged() > 0) {
        fail_locked(Status(StatusCode::Aborted,
                           "run stalled: " + std::to_string(edges_[e]->staged()) +
                               " packet(s) held by backpressure on edge '" + edges_[e]->id() +
                               "' whose consumer '" + nodes_[edge_consumer_[e]]->id +
                               "' cannot form an activation"));
        break;
      }
    }
  }
  exempt_edges_.clear();
}

bool InstanceCore::resolves_at_end_locked(std::size_t edge) const {
  const std::size_t port = edge_consumer_port_[edge];
  for (const auto& group : nodes_[edge_consumer_[edge]]->groups) {
    for (std::size_t local = 0; local < group->port_count(); ++local) {
      if (group->node_port(local) == port) {
        return group->config().missing != MissingPolicy::Wait;
      }
    }
  }
  return false;
}

void InstanceCore::detect_stall_locked() {
  for (const auto& node : nodes_) {
    if (!node->is_source || node->source_done) {
      continue;
    }
    std::string reason = "run stalled: source node '" + node->id + "' cannot make progress";
    for (const auto& port : node->output_edges) {
      for (const std::size_t e : port) {
        if (!edges_[e]->accepts_activation()) {
          reason += ": edge '" + edges_[e]->id() + "' is full (" +
                    std::string(queue_full_policy_name(edges_[e]->options().policy)) +
                    ") and its consumer '" + nodes_[edge_consumer_[e]]->id +
                    "' cannot form an activation";
          fail_locked(Status(StatusCode::Aborted, reason));
          return;
        }
      }
    }
    fail_locked(Status(StatusCode::Aborted, reason));
    return;
  }
  for (std::size_t e = 0; e < edges_.size(); ++e) {
    // An edge into a group that resolves incomplete matches at the end of input (missing
    // policy other than Wait) is drained when flush_nodes closes that group.
    if (edges_[e]->staged() > 0 && resolves_at_end_locked(e)) {
      exempt_edges_.push_back(e);  // re-checked after flush_nodes closed its group
      continue;
    }
    if (edges_[e]->staged() > 0) {
      fail_locked(Status(StatusCode::Aborted,
                         "run stalled: " + std::to_string(edges_[e]->staged()) +
                             " packet(s) held by backpressure on edge '" + edges_[e]->id() +
                             "' whose consumer '" + nodes_[edge_consumer_[e]]->id +
                             "' cannot form an activation"));
      return;
    }
  }
}

void InstanceCore::flush_nodes(std::unique_lock<std::mutex>& lock) {
  for (const std::size_t n : order_) {
    if (cancelled()) {
      return;
    }
    if (nodes_[n]->role != NodeRole::User) {
      continue;
    }
    // End of input for this node: its upstream nodes have all been flushed.
    for (const auto& group : nodes_[n]->groups) {
      group->close();
    }
    mark_dirty_locked(n);
    drain_locked();
    wait_idle(lock);
    if (cancelled()) {
      return;
    }
    nodes_[n]->flush_pending = true;
    mark_dirty_locked(n);
    drain_locked();
    wait_idle(lock);
  }
}

Result<SingleShotResult> InstanceCore::run_single_shot(SingleShotRequest request) {
  const std::int64_t started_ns = monotonic_ns();
  {
    const std::scoped_lock lock(mutex_);
    if (shutdown_) {
      return failed_precondition_error("graph '" + graph_.name() + "': the engine was destroyed");
    }
    if (busy_) {
      return failed_precondition_error("graph '" + graph_.name() + "': a run is already active");
    }
    for (const auto& entry : request.inputs) {
      const auto& inputs = graph_.inputs();
      if (std::none_of(inputs.begin(), inputs.end(), [&](const GraphPortBinding& binding) {
            return binding.name == entry.first;
          })) {
        return invalid_argument_error("graph '" + graph_.name() + "' has no input named '" +
                                      entry.first + "'");
      }
    }
    // Reserve the instance. Nothing is admitted until nodes are marked dirty below, but a
    // cancel() from now on is recorded.
    busy_ = true;
    run_active_ = true;
    run_id_ = next_run_id();
    run_status_ = Status();
    terminated_.store(false, std::memory_order_release);
    cancel_notified_ = false;
    cancel_requested_ = false;
    activations_ = 0;
    unconsumed_ = 0;
  }

  const Status start_status = start_nodes();
  std::unique_lock lock(mutex_);
  if (!start_status.ok()) {
    run_active_ = false;
    busy_ = false;
    return start_status;
  }
  for (std::size_t i = 0; i < input_nodes_.size(); ++i) {
    auto& input = *nodes_[input_nodes_[i]]->graph_input;
    input.pending.clear();
    const auto it = request.inputs.find(graph_.inputs()[i].name);
    if (it != request.inputs.end()) {
      for (Packet& packet : it->second) {
        input.pending.push_back(std::move(packet));
      }
    }
  }
  for (const std::size_t n : output_nodes_) {
    auto& output = *nodes_[n]->graph_output;
    output.collected.clear();
    output.limit = request.max_output_packets;
  }
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    NodeRuntime& node = *nodes_[n];
    node.source_done = node.role == NodeRole::GraphInput && node.graph_input->pending.empty();
    node.flush_pending = false;
    mark_dirty_locked(n);
  }
  drain_locked();
  wait_idle(lock);
  if (!cancelled()) {
    detect_stall_locked();
    wait_idle(lock);
  }
  if (!cancelled()) {
    flush_nodes(lock);
  }
  report_unresolved_stall_locked();

  // Wind down: no admissions after this point, and nothing is in flight.
  run_active_ = false;
  const std::int64_t now = monotonic_ns();
  for (const auto& edge : edges_) {
    unconsumed_ += edge->clear(now);
  }
  unconsumed_ += clear_groups_locked();
  SingleShotResult result;
  for (std::size_t i = 0; i < output_nodes_.size(); ++i) {
    auto& output = *nodes_[output_nodes_[i]]->graph_output;
    result.outputs[graph_.outputs()[i].name] = std::move(output.collected);
    output.collected.clear();
  }
  for (const std::size_t n : input_nodes_) {
    auto& input = *nodes_[n]->graph_input;
    unconsumed_ += input.pending.size();
    input.pending.clear();
  }
  result.stats.run_id = run_id_;
  result.stats.activations = activations_;
  result.stats.unconsumed_packets = unconsumed_;
  Status status = run_status_;
  const bool cancel_requested = cancel_requested_;
  lock.unlock();

  // The stop mode follows why the run ended, not the status code: a node may fail with
  // a Cancelled-coded status without anyone cancelling the run.
  StopMode mode = StopMode::Graceful;
  if (cancel_requested) {
    mode = StopMode::Immediate;
  } else if (!status.ok()) {
    mode = StopMode::Abort;
  }
  const Status stop_status = stop_nodes(mode);
  {
    // Release the reservation only now: Stop must not overlap the next run's Start.
    const std::scoped_lock reservation(mutex_);
    busy_ = false;
  }
  if (status.ok()) {
    status = stop_status;
  }
  if (!status.ok()) {
    return status;  // outputs are released here
  }
  result.stats.duration_ns = monotonic_ns() - started_ns;
  return result;
}

void InstanceCore::cancel() noexcept {
  const std::scoped_lock lock(mutex_);
  if (run_active_ && !cancelled()) {
    cancel_requested_ = true;
    fail_locked(Status(StatusCode::Cancelled, "graph '" + graph_.name() + "': run cancelled"));
  }
}

void InstanceCore::shutdown_for_engine() noexcept {
  std::unique_lock lock(mutex_);
  shutdown_ = true;
  if (run_active_ && !cancelled()) {
    cancel_requested_ = true;
    fail_locked(Status(StatusCode::Cancelled,
                       "graph '" + graph_.name() + "': the engine is shutting down"));
  }
  idle_.wait(lock, [this] { return in_flight_ == 0; });
}

std::vector<EdgeMetrics> InstanceCore::edge_metrics() const {
  const std::int64_t now = monotonic_ns();
  const std::scoped_lock lock(mutex_);
  std::vector<EdgeMetrics> metrics;
  metrics.reserve(edges_.size());
  for (const auto& edge : edges_) {
    metrics.push_back(edge->metrics(now));
  }
  return metrics;
}

std::vector<InputGroupMetrics> InstanceCore::input_group_metrics() const {
  const std::scoped_lock lock(mutex_);
  std::vector<InputGroupMetrics> metrics;
  for (const auto& node : nodes_) {
    if (node->role != NodeRole::User) {
      continue;
    }
    for (const auto& group : node->groups) {
      InputGroupMetrics m = group->metrics();
      m.node = node->id;
      metrics.push_back(std::move(m));
    }
  }
  return metrics;
}

std::vector<DomainMetrics> InstanceCore::dedicated_domain_metrics() const {
  std::vector<DomainMetrics> metrics;
  for (const auto& node : nodes_) {
    if (node->dedicated) {
      metrics.push_back(node->domain->metrics());
    }
  }
  return metrics;
}

// ---- Scheduling ----

void InstanceCore::mark_dirty_locked(std::size_t node) {
  if (!nodes_[node]->dirty) {
    nodes_[node]->dirty = true;
    worklist_.push_back(node);
  }
}

void InstanceCore::drain_locked() {
  while (!worklist_.empty()) {
    const std::size_t node = worklist_.front();
    worklist_.pop_front();
    nodes_[node]->dirty = false;
    schedule_locked(node);
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
bool InstanceCore::outputs_accept_locked(std::size_t node, std::int64_t now) {
  for (const auto& port : nodes_[node]->output_edges) {
    for (const std::size_t e : port) {
      if (!edges_[e]->accepts_activation()) {
        edges_[e]->note_blocked(now);
        return false;
      }
    }
  }
  return true;
}

bool InstanceCore::outputs_accept_quiet_locked(std::size_t n) const {
  for (const auto& port : nodes_[n]->output_edges) {
    for (const std::size_t e : port) {
      if (!edges_[e]->accepts_activation()) {
        return false;
      }
    }
  }
  return true;
}

bool InstanceCore::has_pending_input_locked(std::size_t n) const {
  const NodeRuntime& node = *nodes_[n];
  if (node.parked != nullptr) {
    return true;
  }
  for (const auto& group : node.groups) {
    if (group->buffered_packets() > 0) {
      return true;
    }
  }
  for (const auto& port : node.input_edges) {
    for (const std::size_t e : port) {
      if (!edges_[e]->empty()) {
        return true;
      }
    }
  }
  return false;
}

std::size_t InstanceCore::oldest_edge_locked(const NodeRuntime& node, std::size_t port) const {
  std::size_t best = kNoIndex;
  for (const std::size_t e : node.input_edges[port]) {
    if (!edges_[e]->empty() &&
        (best == kNoIndex || edges_[e]->at(0).arrival < edges_[best]->at(0).arrival)) {
      best = e;
    }
  }
  return best;
}

Result<bool> InstanceCore::ingest_one_locked(const NodeRuntime& node, InputGroupRuntime& group,
                                             std::size_t local, std::int64_t now) {
  if (!group.wants(local)) {
    return false;
  }
  const std::size_t best = oldest_edge_locked(node, group.node_port(local));
  if (best == kNoIndex) {
    return false;
  }
  const QueuedPacket& head = edges_[best]->at(0);
  const std::size_t bytes = head.bytes;
  if (group.must_wait(local, *head.packet, bytes)) {
    return false;  // Block: the packet stays in its edge (backpressure)
  }
  Result<PacketRef> packet = edges_[best]->take(0, now);
  mark_dirty_locked(edge_producer_[best]);
  if (!packet.ok()) {
    return packet.status();
  }
  FE_RETURN_IF_ERROR(group.admit(local, std::move(packet).value(), bytes, now, side_outputs_));
  return true;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
Status InstanceCore::emit_late_locked(std::size_t n, std::int64_t now) {
  for (const SideOutput& late : side_outputs_) {
    FE_RETURN_IF_ERROR(emit_locked(n, late.port, late.packet, now));
  }
  side_outputs_.clear();
  return {};
}

Status InstanceCore::ingest_locked(std::size_t n, InputGroupRuntime& group, std::int64_t now) {
  const NodeRuntime& node = *nodes_[n];
  // Round-robin over the group's ports, one packet per port and round, so ports share
  // the group buffer fairly; fan-in edges of a port merge by arrival.
  for (bool progressed = true; progressed;) {
    progressed = false;
    if (!outputs_accept_quiet_locked(n)) {
      return {};  // an earlier round emitted late packets into a backpressured edge
    }
    for (std::size_t local = 0; local < group.port_count(); ++local) {
      FE_ASSIGN_OR_RETURN(const bool taken, ingest_one_locked(node, group, local, now));
      progressed = progressed || taken;
    }
    FE_RETURN_IF_ERROR(emit_late_locked(n, now));
  }
  return {};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
bool InstanceCore::next_bundle_locked(std::size_t n, std::int64_t now) {
  NodeRuntime& node = *nodes_[n];
  if (node.parked != nullptr) {
    return true;
  }
  const std::size_t count = node.groups.size();
  for (std::size_t step = 0; step < count; ++step) {
    const std::size_t g = (node.next_group + step) % count;
    InputGroupRuntime& group = *node.groups[g];
    for (;;) {
      Status status = ingest_locked(n, group, now);
      if (!status.ok()) {
        side_outputs_.clear();
        fail_locked(annotate(n, "input matching failed", status));
        return false;
      }
      Result<PollResult> result = group.poll(now, bundle_);
      if (!result.ok()) {
        fail_locked(annotate(n, "input matching failed", result.status()));
        return false;
      }
      if (*result == PollResult::Bundle) {
        node.next_group = (g + 1) % count;
        node.parked = std::make_unique<MatchBundle>(std::move(bundle_));
        bundle_ = MatchBundle{};
        return true;
      }
      if (*result == PollResult::Idle) {
        break;
      }
    }
  }
  return false;
}

InstanceCore::Readiness InstanceCore::readiness_locked(std::size_t n) {
  const NodeRuntime& node = *nodes_[n];
  if (!run_active_ || cancelled() || node.in_flight >= node.slot_limit) {
    return Readiness::None;
  }
  if (node.flush_pending) {
    return node.in_flight == 0 ? Readiness::Flush : Readiness::None;
  }
  if (node.is_source) {
    if (node.source_done || (node.key_serial && !node.busy_keys.empty())) {
      return Readiness::None;  // KeySerial sources all use key 0
    }
    return Readiness::Source;
  }
  if (!node.has_inputs || !has_pending_input_locked(n)) {
    return Readiness::None;
  }
  if (node_key_busy_locked(n)) {
    return Readiness::None;  // KeySerial: the parked bundle waits for its key
  }
  return Readiness::Inputs;
}

void InstanceCore::schedule_locked(std::size_t n) {
  for (;;) {
    const Readiness readiness = readiness_locked(n);
    if (readiness == Readiness::None) {
      // Timers re-arm when the node becomes schedulable again (slot freed, key released,
      // outputs drained, new input), which always marks it dirty.
      set_deadline_locked(n, kNever);
      return;
    }
    const std::int64_t now = monotonic_ns();
    // Flush runs once at quiescence even under backpressure; what it cannot deliver is
    // staged (bounded) and counted as unconsumed when the run ends.
    if (readiness != Readiness::Flush && !outputs_accept_locked(n, now)) {
      set_deadline_locked(n, kNever);
      return;  // backpressure; rescheduled when a consumer drains the edge
    }
    if (readiness == Readiness::Inputs && !next_bundle_locked(n, now)) {
      std::int64_t deadline = kNever;
      if (!cancelled()) {
        for (const auto& group : nodes_[n]->groups) {
          deadline = std::min(deadline, group->next_deadline());
        }
      }
      set_deadline_locked(n, deadline);
      return;
    }
    if (readiness == Readiness::Inputs && node_key_busy_locked(n)) {
      set_deadline_locked(n, kNever);
      return;  // the parked bundle waits for its key
    }
    if (!dispatch_locked(n, readiness, now)) {
      return;
    }
  }
}

bool InstanceCore::node_key_busy_locked(std::size_t n) const {
  const NodeRuntime& node = *nodes_[n];
  return node.key_serial && node.parked != nullptr &&
         std::find(node.busy_keys.begin(), node.busy_keys.end(), node.parked->info.key) !=
             node.busy_keys.end();
}

bool InstanceCore::dispatch_locked(std::size_t n, Readiness readiness, std::int64_t now) {
  NodeRuntime& node = *nodes_[n];
  auto state = std::make_shared<ActivationState>();
  state->instance = shared_from_this();
  state->node = n;
  state->run_id = run_id_;
  if (readiness == Readiness::Flush) {
    state->kind = ActivationKind::Flush;
    node.flush_pending = false;
  }
  if (readiness == Readiness::Source) {
    state->keyed = node.key_serial;
    state->key = 0;
  }
  if (readiness == Readiness::Inputs) {
    state->keyed = node.key_serial;
    state->key = node.parked->info.key;
    state->inputs = std::move(node.parked->inputs);
    state->match = node.parked->info;
    node.parked.reset();
  }
  ++node.in_flight;
  ++in_flight_;
  if (state->keyed) {
    node.busy_keys.push_back(state->key);
  }
  ReadyItem item{state, this, n, node.options.priority, now};
  if (!node.domain->enqueue(item)) {
    state->finished = true;
    release_slot_locked(*state);
    fail_locked(failed_precondition_error("execution domain '" + node.domain->options().name +
                                          "' is stopped"));
    return false;
  }
  return true;
}

void InstanceCore::release_slot_locked(const ActivationState& state) {
  NodeRuntime& node = *nodes_[state.node];
  --node.in_flight;
  --in_flight_;
  if (state.keyed) {
    const auto it = std::find(node.busy_keys.begin(), node.busy_keys.end(), state.key);
    if (it != node.busy_keys.end()) {
      node.busy_keys.erase(it);
    }
  }
  if (in_flight_ == 0) {
    idle_.notify_all();
  }
}

Status InstanceCore::annotate(std::size_t node, std::string_view what, const Status& status) const {
  const NodeRuntime& runtime = *nodes_[node];
  return {status.code(), "graph '" + graph_.name() + "': node '" + runtime.id + "' (type " +
                             runtime.descriptor.type_id + ") " + std::string(what) + ": " +
                             status.message()};
}

void InstanceCore::fail_locked(Status status) {
  if (cancelled()) {
    return;  // the first error wins
  }
  run_status_ = std::move(status);
  terminated_.store(true, std::memory_order_release);
  // FR-SCHED-005: queued activations never run; their inputs are released.
  for (const auto& domain : domains_used_) {
    std::vector<ReadyItem> purged = domain->purge(this);
    for (const ReadyItem& item : purged) {
      item.state->finished = true;
      item.state->inputs.clear();
      release_slot_locked(*item.state);
    }
  }
  const std::int64_t now = monotonic_ns();
  for (const auto& edge : edges_) {
    unconsumed_ += edge->clear(now);
  }
  unconsumed_ += clear_groups_locked();
  idle_.notify_all();
}

void InstanceCore::finalize_locked(ActivationState& state, const Status& status) {
  if (state.finished) {
    return;
  }
  state.finished = true;
  ++activations_;
  if (!status.ok()) {
    fail_locked(annotate(state.node,
                         state.kind == ActivationKind::Flush ? "flush failed" : "process failed",
                         status));
  }
  state.inputs.clear();
  mark_dirty_locked(state.node);
  release_slot_locked(state);
  drain_locked();
}

// ---- Activation callbacks ----

void InstanceCore::execute(const std::shared_ptr<ActivationState>& state) {
  {
    const std::scoped_lock lock(mutex_);
    if (cancelled()) {
      state->finished = true;  // dequeued after cancellation: never runs
      state->inputs.clear();
      release_slot_locked(*state);
      return;
    }
  }
  Node& node = *nodes_[state->node]->node;
  ProcessContext ctx = ContextAccess::process_context(state.get());
  Status status = state->kind == ActivationKind::Flush ? node.flush(ctx) : node.process(ctx);

  const std::scoped_lock lock(mutex_);
  state->process_returned = true;
  if (state->deferred) {
    if (!status.ok()) {
      fail_locked(annotate(state->node, "process failed", status));
    }
    if (!state->completed) {
      return;  // the AsyncCompletion finishes it
    }
    status = state->completion_status;
  }
  finalize_locked(*state, status);
}

Status InstanceCore::emit(ActivationState& state, std::size_t port, const PacketRef& packet) {
  const std::scoped_lock lock(mutex_);
  const NodeRuntime& node = *nodes_[state.node];
  if (state.finished || (state.deferred && state.completed)) {
    return failed_precondition_error("node '" + node.id + "': emit after the activation completed");
  }
  if (!run_active_ || cancelled()) {
    return {StatusCode::Cancelled, "node '" + node.id + "': the run is no longer active"};
  }
  if (port >= node.output_edges.size()) {
    return invalid_argument_error("node '" + node.id + "' has no output port #" +
                                  std::to_string(port));
  }
  if (packet == nullptr) {
    return invalid_argument_error("node '" + node.id + "': emit of an empty PacketRef");
  }
  Status status = emit_locked(state.node, port, packet, monotonic_ns());
  if (!status.ok()) {
    fail_locked(status);
    return status;
  }
  drain_locked();
  return {};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node, port, time.
Status InstanceCore::emit_locked(std::size_t node, std::size_t port, const PacketRef& packet,
                                 std::int64_t now) {
  for (const std::size_t e : nodes_[node]->output_edges[port]) {
    Result<PushOutcome> outcome = edges_[e]->push(packet, now);
    if (!outcome.ok()) {
      return outcome.status();
    }
    if (*outcome == PushOutcome::Queued) {
      mark_dirty_locked(edge_consumer_[e]);
    }
  }
  return {};
}

AsyncCompletion InstanceCore::defer(ActivationState& state) {
  const std::scoped_lock lock(mutex_);
  const NodeRuntime& node = *nodes_[state.node];
  if (!node.external_async || state.kind != ActivationKind::Process || state.deferred ||
      state.process_returned) {
    fail_locked(annotate(
        state.node, "defer failed",
        failed_precondition_error("only ExternalAsync nodes may defer, once, from process()")));
    return {};
  }
  state.deferred = true;
  return ContextAccess::completion(state.shared_from_this());
}

void InstanceCore::abandon(ActivationState& state) {
  complete(state, Status(StatusCode::Aborted,
                         "asynchronous activation abandoned (completion handle released while "
                         "pending)"));
}

void InstanceCore::complete(ActivationState& state, Status status) {
  const std::scoped_lock lock(mutex_);
  if (state.completed || state.finished) {
    return;
  }
  state.completed = true;
  state.completion_status = std::move(status);
  if (state.process_returned) {
    finalize_locked(state, state.completion_status);
  }
}

void InstanceCore::source_done(const ActivationState& state) noexcept {
  const std::scoped_lock lock(mutex_);
  nodes_[state.node]->source_done = true;
}

}  // namespace fe::detail
