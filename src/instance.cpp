#include "internal/instance.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/device_backend.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/transport_metrics.h"

#include "internal/clock.h"
#include "internal/domain.h"
#include "internal/edge_queue.h"
#include "internal/event_bus.h"
#include "internal/graph_data.h"
#include "internal/graph_io_nodes.h"
#include "internal/input_group.h"
#include "internal/input_group_config.h"
#include "internal/memory_transfer.h"
#include "internal/node_threads.h"
#include "internal/phase_services.h"
#include "internal/ready_queue.h"

namespace fe::detail {

namespace {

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

// GpuQueueBound nodes while a DeviceBackend is registered: the node's queue, created before the
// node (InstanceCore::destroy_nodes_reverse() destroys it after the node).
Status create_device_queue(NodeRuntime& node) {
  if (node.role != NodeRole::User ||
      node.descriptor.concurrency.model != ConcurrencyModel::GpuQueueBound) {
    return {};
  }
  std::shared_ptr<DeviceBackend> backend = registered_device_backend();
  if (backend == nullptr) {
    return {};
  }
  Result<DeviceQueue> queue = backend->create_queue(0);
  if (!queue.ok()) {
    return {queue.status().code(), "cannot create its device queue on " + backend->info().name +
                                       ": " + queue.status().message()};
  }
  node.device_backend = std::move(backend);
  node.device_queue = *queue;
  return {};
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

std::int64_t activation_timeout(const NodeOptions& options, ActivationKind kind) noexcept {
  switch (kind) {
    case ActivationKind::Flush:
      return options.lifecycle.flush_ns > 0 ? options.lifecycle.flush_ns
                                            : options.activation_timeout_ns;
    case ActivationKind::Snapshot:
      return 0;  // bounded by CheckpointRequest::timeout_ns instead
    case ActivationKind::Process:
      break;
  }
  return options.activation_timeout_ns;
}

void execute_activation(const std::shared_ptr<ActivationState>& state, std::int64_t started_ns) {
  const std::shared_ptr<InstanceCore> instance = state->instance;
  instance->execute(state, started_ns);
}

// ---- Construction ----

InstanceCore::InstanceCore(GraphRevision graph, EngineEnvironment environment,
                           std::shared_ptr<PhaseServices> services, InstanceOptions options)
    : graph_(std::move(graph)),
      graph_name_(graph_.name()),
      environment_(std::move(environment)),
      options_(std::move(options)),
      store_(report_store_errors(
          options_.state_store != nullptr ? options_.state_store : environment_.state_store,
          environment_.events, graph_.name())),
      services_(std::move(services)),
      serial_(next_instance_serial()),
      end_of_stream_(std::make_shared<const Packet>(make_end_of_stream())) {}

InstanceCore::~InstanceCore() {
  if (controller_.joinable()) {
    controller_.join();  // GraphInstance joins it first; kept as a safety net
  }
  if (environment_.matcher_budget != nullptr) {
    environment_.matcher_budget->release(reserved_);
  }
}

Result<std::shared_ptr<InstanceCore>> InstanceCore::create(const GraphRevision& graph,
                                                           EngineEnvironment environment,
                                                           std::shared_ptr<PhaseServices> services,
                                                           InstanceOptions options) {
  std::shared_ptr<InstanceCore> core(
      new InstanceCore(graph, std::move(environment), std::move(services), std::move(options)));
  const GraphData& data = GraphAccess::data(graph);
  // A restore is validated before anything is reserved or created.
  std::unique_ptr<Manifest> manifest;
  FE_RETURN_IF_ERROR(core->read_restore_manifest(manifest));
  // Before the taps are set up: they report it.
  FE_RETURN_IF_ERROR(core->resolve_membership_epoch(manifest.get()));
  FE_RETURN_IF_ERROR(core->reserve_matcher_budget());
  FE_RETURN_IF_ERROR(core->build_nodes(data));
  FE_RETURN_IF_ERROR(core->setup_config(manifest.get()));
  if (manifest != nullptr) {
    FE_RETURN_IF_ERROR(core->load_restore(*manifest));
  }
  FE_RETURN_IF_ERROR(core->run_lifecycle_setup());
  core->start_dedicated_domains();
  return core;
}

void InstanceCore::start_dedicated_domains() {
  for (const auto& node : nodes_) {
    if (node->dedicated) {
      // Automatic placement with the default QoS: starting cannot fail.
      (void)node->domain->start();
    }
  }
}

Status InstanceCore::build_nodes(const GraphData& data) {
  for (std::size_t i = 0; i < data.nodes.size(); ++i) {
    FE_RETURN_IF_ERROR(add_user_node(data.nodes[i], data.factories[i]));
  }
  for (const GraphPortBinding& binding : data.inputs) {
    input_nodes_.push_back(nodes_.size());
    add_internal_node(NodeRole::GraphInput, binding.name);
  }
  for (const GraphPortBinding& binding : data.outputs) {
    output_nodes_.push_back(nodes_.size());
    add_internal_node(NodeRole::GraphOutput, binding.name);
  }
  wire_edges(data);
  setup_taps();
  FE_RETURN_IF_ERROR(finish_nodes(data));
  order_ = input_nodes_;
  order_.insert(order_.end(), data.topological_order.begin(), data.topological_order.end());
  order_.insert(order_.end(), output_nodes_.begin(), output_nodes_.end());
  return {};
}

Status InstanceCore::resolve_membership_epoch(const Manifest* manifest) {
  const std::uint64_t saved =
      manifest != nullptr ? std::max<std::uint64_t>(1, manifest->info.membership_epoch) : 1;
  // A membership change moves to a later epoch than the checkpoint's.
  const bool changed = manifest != nullptr && !options_.membership_change.empty();
  if (changed && options_.membership_epoch != 0 && options_.membership_epoch <= saved) {
    return invalid_argument_error("graph '" + graph_.name() + "': a membership change needs a " +
                                  "Membership Epoch above the checkpoint's (" +
                                  std::to_string(saved) + "), not " +
                                  std::to_string(options_.membership_epoch));
  }
  if (options_.membership_epoch != 0) {
    membership_epoch_ = options_.membership_epoch;
  } else if (manifest != nullptr) {
    membership_epoch_ = changed ? saved + 1 : saved;
  }
  return {};
}

Status InstanceCore::read_restore_manifest(std::unique_ptr<Manifest>& manifest) const {
  if (options_.restore_from.empty()) {
    return {};
  }
  if (store_ == nullptr) {
    return failed_precondition_error("graph '" + graph_.name() + "': restore needs a state store");
  }
  Result<Manifest> read = read_manifest(*store_, options_.restore_from);
  if (!read.ok()) {
    return {read.status().code(),
            "graph '" + graph_.name() + "': restore: " + read.status().message()};
  }
  manifest = std::make_unique<Manifest>(std::move(read).value());
  return {};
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

TapPoint InstanceCore::tap_point(std::size_t e) const {
  const NodeRuntime& from = *nodes_[edge_producer_[e]];
  const NodeRuntime& to = *nodes_[edge_consumer_[e]];
  TapPoint point;
  point.graph = &graph_;
  point.membership_epoch = membership_epoch_;
  if (services_ != nullptr) {
    point.plan_run_id = services_->run_id();
    point.phase = services_->phase();
  }
  point.edge = edges_[e]->id();
  point.from_node = from.id;
  point.to_node = to.id;
  point.to_port = to.descriptor.inputs[edge_consumer_port_[e]].id;
  for (std::size_t port = 0; port < from.output_edges.size(); ++port) {
    const std::vector<std::size_t>& port_edges = from.output_edges[port];
    for (std::size_t i = 0; i < port_edges.size(); ++i) {
      if (port_edges[i] == e) {
        point.from_port = from.descriptor.outputs[port].id;
        point.from_port_edge = i;
      }
    }
  }
  return point;
}

void InstanceCore::setup_taps() {
  PacketTap* tap = environment_.hooks.packet_tap;
  if (tap == nullptr) {
    return;
  }
  edge_tap_.assign(edges_.size(), kNoTap);
  bool wanted = false;
  for (std::size_t e = 0; e < edges_.size(); ++e) {
    edge_tap_[e] = tap->wants(tap_point(e));
    wanted = wanted || edge_tap_[e] != kNoTap;
  }
  tap_ = wanted ? tap : nullptr;
}

Status InstanceCore::attach_tap(std::shared_ptr<PacketTap> tap) {
  const std::scoped_lock lock(mutex_);
  if (runtime_tap_ != nullptr) {
    return failed_precondition_error("graph '" + graph_.name() +
                                     "': another tap is attached to this instance");
  }
  std::vector<TapToken> tokens(edges_.size(), kNoTap);
  bool wanted = false;
  for (std::size_t e = 0; e < edges_.size(); ++e) {
    tokens[e] = tap->wants(tap_point(e));
    wanted = wanted || tokens[e] != kNoTap;
  }
  if (wanted) {
    runtime_edge_tap_ = std::move(tokens);
    runtime_tap_ = std::move(tap);
  }
  return {};
}

void InstanceCore::detach_tap(const PacketTap* tap) noexcept {
  std::shared_ptr<PacketTap> detached;  // released without the lock
  const std::scoped_lock lock(mutex_);
  if (runtime_tap_ != nullptr && runtime_tap_.get() == tap) {
    detached = std::move(runtime_tap_);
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

void InstanceCore::init_node_topology(NodeRuntime& node, std::size_t index) {
  // Only nodes without input ports are sources. A node whose (optional) inputs are all
  // unconnected never receives data, so it only gets its flush activation.
  node.is_source = node.descriptor.inputs.empty();
  node.has_inputs = std::any_of(node.input_edges.begin(), node.input_edges.end(),
                                [](const auto& edges) { return !edges.empty(); });
  node.is_sink = std::all_of(node.output_edges.begin(), node.output_edges.end(),
                             [](const auto& edges) { return edges.empty(); });
  for (const auto& edges : node.input_edges) {
    node.input_edge_count += edges.size();
  }
  if (node.is_source) {
    sources_.push_back(index);
  }
  sinks_ += node.is_sink ? 1 : 0;
}

Status InstanceCore::finish_nodes(const GraphData& data) {
  edge_control_.assign(edges_.size(), EdgeControl{});
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    NodeRuntime* node = nodes_[n].get();
    init_node_topology(*node, n);
    if (node->role == NodeRole::User) {
      FE_RETURN_IF_ERROR(create_groups(*node, data.nodes[n].input_groups));
    } else if (!node->descriptor.inputs.empty()) {
      FE_RETURN_IF_ERROR(create_groups(*node, {implicit_input_group(node->descriptor)}));
    }
    node->port_groups.resize(node->descriptor.inputs.size());
    for (std::size_t g = 0; g < node->groups.size(); ++g) {
      for (std::size_t local = 0; local < node->groups[g]->port_count(); ++local) {
        node->port_groups[node->groups[g]->node_port(local)].push_back(GroupPort{g, local});
      }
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
  runtime->deadline_hint = node.options.deadline.value_or(node.descriptor.deadline);
  runtime->factory = std::move(factory);
  const Concurrency& concurrency = node.descriptor.concurrency;
  const std::string where = "graph '" + graph_.name() + "': node '" + node.id + "': ";
  std::vector<ExecutionDomainOptions> domains;
  domains.reserve(environment_.domains.size());
  for (const auto& entry : environment_.domains) {
    domains.push_back(entry.second->options());
  }
  const Status placement = check_node_placement(node.descriptor, node.options, domains);
  if (!placement.ok()) {
    return {placement.code(), where + placement.message()};
  }
  if (concurrency.model != ConcurrencyModel::DedicatedThread) {
    // Phase activation (FR-EXEC-004): the domain must be active in the instance's phase.
    const std::string name =
        node.options.domain.empty() ? std::string(kDefaultDomain) : node.options.domain;
    const auto domain = std::find_if(domains.begin(), domains.end(),
                                     [&name](const auto& d) { return d.name == name; });
    const Status phase = check_domain_phase(
        *domain, services_ != nullptr ? std::optional<PhaseKind>(services_->phase())
                                      : std::nullopt);  // found by check_node_placement()
    if (!phase.ok()) {
      return {phase.code(), where + phase.message()};
    }
  }
  if (concurrency.model == ConcurrencyModel::DedicatedThread) {
    ExecutionDomainOptions options;
    options.name = "dedicated:" + node.id;
    options.workers = 1;
    runtime->domain = std::make_shared<Domain>(std::move(options), true);
    runtime->dedicated = true;
  } else {
    const std::string name =
        node.options.domain.empty() ? std::string(kDefaultDomain) : node.options.domain;
    runtime->domain = environment_.domains.find(name)->second;  // checked above
  }
  runtime->threads = std::make_unique<NodeThreads>(this, node.id, runtime->domain);
  runtime->slot_limit = slot_limit_for(concurrency, *runtime->domain);
  runtime->key_serial = concurrency.model == ConcurrencyModel::KeySerial;
  runtime->external_async = concurrency.model == ConcurrencyModel::ExternalAsync;
  runtime->transfer = node.descriptor.type_id == kTransferNodeType;
  if (runtime->transfer) {
    transfer_nodes_.push_back(nodes_.size());
  }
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
      environment_.spill_pool, environment_.events, graph_.name()};
  edges_.push_back(std::make_unique<EdgeQueue>(std::move(id), options, std::move(spill),
                                               nodes_[to]->arrival_counter));
  if (options.policy == QueueFullPolicy::SpillToDisk) {
    spill_edges_.push_back(index);
  }
  edge_producer_.push_back(from);
  edge_consumer_.push_back(to);
  edge_consumer_port_.push_back(to_port);
  edge_budget_.push_back(options.latency_budget_ns > 0 ? options.latency_budget_ns
                                                       : nodes_[to]->deadline_hint.budget_ns);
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
    const Status queue = create_device_queue(node);
    if (!queue.ok()) {
      destroy_nodes_reverse();
      return lifecycle_error(n, "create", queue);
    }
    if (node.role == NodeRole::User) {
      node.node = node.factory();
      node.factory = {};
      if (node.node == nullptr) {
        created_.push_back(n);  // Its device queue, if any, is destroyed with the others.
        destroy_nodes_reverse();
        return lifecycle_error(n, "create", internal_error("factory returned no node"));
      }
    }
    created_.push_back(n);
  }
  const auto each = [this](std::string_view step, const auto& call) -> Status {
    for (const std::size_t n : order_) {
      const Status status = call(n, *nodes_[n]);
      if (!status.ok()) {
        Status error = lifecycle_error(n, step, status);
        destroy_nodes_reverse();
        return error;
      }
    }
    return {};
  };
  // NOLINTBEGIN(bugprone-easily-swappable-parameters)
  // No run exists yet: the configuration is read without the lock.
  FE_RETURN_IF_ERROR(each("configure", [this](std::size_t n, NodeRuntime& node) {
    return call_node(n, "configure", node.options.lifecycle.configure_ns, [&node] {
      NodeConfig config{node.id, node.options.params, node.config->values, node.config->epoch};
      return node.node->configure(config);
    });
  }));
  FE_RETURN_IF_ERROR(each("prepare", [this](std::size_t n, NodeRuntime& node) {
    return call_node(n, "prepare", node.options.lifecycle.prepare_ns, [this, &node] {
      LifecycleContext ctx(node.id, environment_.hooks, services_.get(), node.config);
      ContextAccess::attach(ctx, this);
      return node.node->prepare(ctx);
    });
  }));
  FE_RETURN_IF_ERROR(each("initialize_state", [this](std::size_t n, NodeRuntime& node) {
    return call_node(n, "initialize_state", node.options.lifecycle.initialize_state_ns,
                     [this, &node] {
                       InitializeStateContext ctx(node.id, environment_.hooks, services_.get(),
                                                  node.config, &node.restore);
                       ContextAccess::attach(ctx, this);
                       return node.node->initialize_state(ctx);
                     });
  }));
  // The restored records are not needed any more.
  for (const auto& node : nodes_) {
    node->restore.records.clear();
  }
  return each("warmup", [this](std::size_t n, NodeRuntime& node) {
    node.warmup.begin(monotonic_ns());
    const Status status = call_node(n, "warmup", node.options.lifecycle.warmup_ns, [this, &node] {
      LifecycleContext ctx(node.id, environment_.hooks, services_.get(), node.config);
      ContextAccess::attach(ctx, this);
      return node.node->warmup(ctx);
    });
    // After call_node(): a timeout (TimeoutAction::Fail) makes the step fail whatever the
    // node returned, and the report must say so.
    finish_warmup(n, status);
    return status;
  });
  // NOLINTEND(bugprone-easily-swappable-parameters)
}

void InstanceCore::destroy_nodes_reverse() noexcept {
  for (auto it = created_.rbegin(); it != created_.rend(); ++it) {
    NodeRuntime& node = *nodes_[*it];
    if (node.threads != nullptr) {
      node.threads->stop_all();  // their bodies may use the node
    }
    node.node.reset();
    if (node.device_backend != nullptr) {
      node.device_backend->destroy_queue(node.device_queue);
      node.device_backend.reset();
      node.device_queue = {};
    }
  }
  created_.clear();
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

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): start, then end time.
void InstanceCore::record_latency_locked(const ActivationState& state, std::int64_t started_ns,
                                         std::int64_t returned_ns) {
  if (returned_ns != 0 && state.kind != ActivationKind::Snapshot) {
    nodes_[state.node]->latency.record(
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, returned_ns - started_ns)));
  }
}

std::vector<NodeMetrics> InstanceCore::node_metrics() const {
  std::vector<NodeMetrics> metrics;
  std::vector<const NodeThreads*> threads;
  const std::int64_t now = monotonic_ns();
  std::unique_lock lock(mutex_);
  for (const auto& node : nodes_) {
    if (node->role != NodeRole::User) {
      continue;
    }
    NodeMetrics m;
    m.id = node->id;
    m.type_id = node->descriptor.type_id;
    m.domain = node->dedicated ? std::string() : node->domain->name();
    m.activations = node->activations;
    m.errors = node->errors;
    m.inputs = node->inputs;
    m.outputs = node->outputs;
    m.in_flight = node->in_flight;
    m.latency = node->latency.summary();
    m.deadline = node->deadline_metrics;
    m.timestamp_ns = now;
    m.warmup = node->warmup.info(now);
    const TransferCounts transfers = transfer_counts(node->node.get());
    m.conversions = transfers.conversions;
    m.conversion_bytes = transfers.bytes;
    if (const auto* reporter = dynamic_cast<const TransportReporter*>(node->node.get())) {
      m.transport = reporter->transport_metrics();
    }
    metrics.push_back(std::move(m));
    threads.push_back(node->threads.get());
  }
  lock.unlock();
  for (std::size_t i = 0; i < metrics.size(); ++i) {
    threads[i]->metrics(metrics[i]);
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

void InstanceCore::refresh_slot_limits_locked(const Domain& domain) {
  for (const auto& node : nodes_) {
    if (node->role == NodeRole::User && !node->dedicated && node->domain.get() == &domain) {
      node->slot_limit = slot_limit_for(node->descriptor.concurrency, domain);
    }
  }
  mark_all_dirty_locked();
}

void InstanceCore::mark_all_dirty_locked() {
  for (std::size_t n = 0; n < nodes_.size(); ++n) {
    mark_dirty_locked(n);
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
    const EdgeControl& control = edge_control_[e];
    // Ended and barrier-blocked edges are not read; a control head is taken first by
    // take_control_heads_locked.
    if (control.eos || control.barrier != 0 || edges_[e]->empty() || edges_[e]->at(0).control) {
      continue;
    }
    if (best == kNoIndex || edges_[e]->at(0).arrival < edges_[best]->at(0).arrival) {
      best = e;
    }
  }
  return best;
}

Result<bool> InstanceCore::ingest_one_locked(const NodeRuntime& node, InputGroupRuntime& group,
                                             std::size_t local, std::int64_t now) {
  if (ingest_blocked(node) || !group.wants(local)) {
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
  const std::int64_t budget = edge_budget_[best];
  const std::int64_t due = budget > 0 ? saturating_add(head.enqueued_ns, budget) : kNever;
  Result<PacketRef> packet = edges_[best]->take(0, now);
  mark_dirty_locked(edge_producer_[best]);
  if (!packet.ok()) {
    return packet.status();
  }
  FE_RETURN_IF_ERROR(group.admit(local, std::move(packet).value(), bytes, now, side_outputs_, due));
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
  // the group buffer fairly; fan-in edges of a port merge by arrival. Control packets at
  // the edge heads are consumed first, in order with the data around them.
  for (bool progressed = true; progressed;) {
    if (!outputs_accept_quiet_locked(n)) {
      return {};  // an earlier round emitted late packets into a backpressured edge
    }
    FE_ASSIGN_OR_RETURN(progressed, take_control_heads_locked(n, now));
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

void InstanceCore::schedule_locked(std::size_t n) {
  NodeRuntime& node = *nodes_[n];
  for (;;) {
    node.pool_wait = false;
    // Timers re-arm when the node becomes schedulable again (slot freed, key released,
    // outputs drained, new input, resume), which always marks it dirty.
    if (!dispatching_ || cancelled() || paused_ || node.phase == NodePhase::Finished) {
      set_deadline_locked(n, kNever);
      return;
    }
#ifdef FE_HAVE_DEBUG
    if (node.debug_stop != 0) {  // held by a debug stop
      set_deadline_locked(n, kNever);
      return;
    }
#endif
    const std::int64_t now = monotonic_ns();
    bool again = false;
    if (node.phase != NodePhase::Active || node.in_flight >= node.slot_limit ||
        node.checkpoint_hold) {
      again = settle_or_idle_locked(n, now);
    } else if (node.is_source) {
      again = schedule_source_locked(n, now);
    } else {
      again = schedule_inputs_locked(n, now);
    }
    if (!again) {
      return;
    }
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
bool InstanceCore::settle_or_idle_locked(std::size_t n, std::int64_t now) {
  if (try_settle_locked(n, now)) {
    return true;
  }
  set_deadline_locked(n, kNever);
  return false;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
bool InstanceCore::schedule_source_locked(std::size_t n, std::int64_t now) {
  const NodeRuntime& node = *nodes_[n];
  if (!node.pending_barriers.empty() || node.source_done || node.forced_end || stopping_ ||
      draining_ || (node.key_serial && !node.busy_keys.empty())) {  // KeySerial sources: key 0
    return settle_or_idle_locked(n, now);
  }
  if (!outputs_accept_locked(n, now)) {
    set_deadline_locked(n, kNever);
    return false;  // backpressure; rescheduled when a consumer drains the edge
  }
  return dispatch_locked(n, Readiness::Source, now);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
bool InstanceCore::schedule_inputs_locked(std::size_t n, std::int64_t now) {
  const NodeRuntime& node = *nodes_[n];
  if (has_pending_input_locked(n)) {
    const bool accept = outputs_accept_locked(n, now);
    // Under backpressure only a node waiting for a control step polls its groups (to see
    // whether it settled); the others wait until their outputs drain.
    if (!accept && !control_phase(node)) {
      set_deadline_locked(n, kNever);
      return false;
    }
    if (next_bundle_locked(n, now)) {
      if (!accept || node_key_busy_locked(n)) {
        if (node.forced_end && node.in_flight == 0) {
          return settle_or_idle_locked(n, now);  // nothing drains it: drop it and flush
        }
        set_deadline_locked(n, kNever);
        return false;  // the parked bundle waits for room or for its key
      }
      const Result<bool> room = transfer_room_locked(n);
      if (!room.ok()) {
        fail_locked(annotate(n, "cannot convert its input", room.status()));
        return false;
      }
      if (!*room) {
        // Like Block backpressure: wake_pool_waits_locked() re-evaluates the node when an
        // activation ends (releasing its inputs), pool_stall_locked() at quiescence.
        nodes_[n]->pool_wait = true;
        set_deadline_locked(n, kNever);
        return false;
      }
      return dispatch_locked(n, Readiness::Inputs, now);
    }
    if (cancelled()) {
      return false;
    }
  }
  if (try_settle_locked(n, now)) {
    return true;
  }
  std::int64_t deadline = kNever;
  for (const auto& group : node.groups) {
    deadline = std::min(deadline, group->next_deadline());
  }
  set_deadline_locked(n, deadline);
  return false;
}

Result<bool> InstanceCore::transfer_room_locked(std::size_t n) const {
  const NodeRuntime& node = *nodes_[n];
  if (!node.transfer || node.parked == nullptr || node.parked->inputs.empty() ||
      node.parked->inputs[0].empty()) {
    return true;
  }
  return transfer_has_room(node.node.get(), *node.parked->inputs[0][0]);
}

void InstanceCore::wake_pool_waits_locked() {
  for (const std::size_t n : transfer_nodes_) {
    if (nodes_[n]->pool_wait) {
      mark_dirty_locked(n);
    }
  }
  std::int64_t now = kNever;
  for (const std::size_t e : spill_edges_) {
    if (edges_[e]->restore_waiting()) {
      now = now != kNever ? now : monotonic_ns();
      retry_restore_locked(e, now);
    }
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): edge index, then time.
bool InstanceCore::retry_restore_locked(std::size_t e, std::int64_t now) {
  const Result<bool> changed = edges_[e]->retry_restore(now);
  if (!changed.ok()) {
    fail_locked(annotate(edge_consumer_[e], "input matching failed", changed.status()));
    return true;
  }
  if (*changed) {
    mark_dirty_locked(edge_consumer_[e]);
    mark_dirty_locked(edge_producer_[e]);
  }
  return *changed;
}

bool InstanceCore::node_key_busy_locked(std::size_t n) const {
  const NodeRuntime& node = *nodes_[n];
  return node.key_serial && node.parked != nullptr &&
         std::find(node.busy_keys.begin(), node.busy_keys.end(), node.parked->info.key) !=
             node.busy_keys.end();
}

bool InstanceCore::dispatch_locked(std::size_t n, Readiness readiness, std::int64_t now,
                                   std::shared_ptr<CheckpointBuild> checkpoint) {
#ifdef FE_HAVE_DEBUG
  if (debug_ != nullptr && (readiness == Readiness::Inputs || readiness == Readiness::Source) &&
      debug_hold_before_locked(n)) {
    return false;  // held before the activation (flowengine/debug.h)
  }
#endif
  NodeRuntime& node = *nodes_[n];
  auto state = std::make_shared<ActivationState>();
  state->instance = shared_from_this();
  state->node = n;
  state->run_id = run_id_;
  state->due_ns = activation_due_locked(n, readiness, now);
  if (readiness == Readiness::Flush) {
    state->kind = ActivationKind::Flush;
    node.phase = NodePhase::Flushing;
  }
  if (readiness == Readiness::Snapshot) {
    state->kind = ActivationKind::Snapshot;
    state->checkpoint = std::move(checkpoint);
  }
  if (readiness == Readiness::Source) {
    state->keyed = node.key_serial;
    state->key = 0;
    config_at_source_dispatch_locked(n);
  }
  if (readiness == Readiness::Inputs) {
    state->keyed = node.key_serial;
    state->key = node.parked->info.key;
    state->inputs = std::move(node.parked->inputs);
    state->match = node.parked->info;
    if (node.is_sink) {
      sink_packets_ += node.parked->consumed;
    }
    if (node.role == NodeRole::GraphOutput) {
      first_output_ns_ = first_output_ns_ == 0 ? now : first_output_ns_;
      last_output_ns_ = now;
    }
    node.parked.reset();
    // A bundle of a newer epoch switches the node to it (effect boundaries).
    std::uint64_t epoch = 0;
    for (const auto& port : state->inputs) {
      for (const PacketRef& packet : port) {
        epoch = std::max(epoch, packet->header().config_epoch);
      }
    }
    config_at_data_locked(n, epoch);
  }
  state->config = node.config;
#ifdef FE_HAVE_DEBUG
  if (debug_ != nullptr) {
    debug_arm_locked(*state);
  }
#endif
  ++node.in_flight;
  ++in_flight_;
  if (state->keyed) {
    node.busy_keys.push_back(state->key);
  }
  ReadyItem item{state, this, n, node.options.priority, now, state->due_ns};
  if (!node.domain->enqueue(item)) {
    state->finished = true;
    release_slot_locked(*state);
    fail_locked(failed_precondition_error(
        "execution domain '" + node.domain->name() + "' is " +
        (node.domain->active() ? "stopped" : "parked (inactive in the Run phases executing now)")));
    return false;
  }
  return true;
}

void InstanceCore::drop_unrun_locked(ActivationState& state) {
  state.finished = true;
  state.inputs.clear();
  if (state.kind == ActivationKind::Snapshot) {
    CheckpointBuild& build = *state.checkpoint;
    --build.outstanding;
    {
      const std::scoped_lock build_lock(build.mutex);
      if (build.error.ok()) {
        build.error = Status(StatusCode::Aborted, "the run ended before node '" +
                                                      nodes_[state.node]->id + "' was snapshotted");
      }
    }
    state_cv_.notify_all();
  }
  release_slot_locked(state);
}

// ---- Deadline Hint (FR-QOS-003) ----

static_assert(kNoDue == kNever, "ReadyItem::due_ns and ActivationState::due_ns share 'none'");

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
std::int64_t InstanceCore::activation_due_locked(std::size_t n, Readiness readiness,
                                                 std::int64_t now) const {
  const NodeRuntime& node = *nodes_[n];
  std::int64_t due = kNever;
  if (readiness == Readiness::Inputs) {
    due = node.parked->due_ns;  // the packets it delivers first, from their edge budgets
  } else if (readiness != Readiness::Source) {
    return kNever;  // flush and snapshot activations have none
  }
  const std::int64_t budget = node.deadline_hint.budget_ns;
  return due == kNever && budget > 0 ? saturating_add(now, budget) : due;
}

bool InstanceCore::start_deadline_locked(ActivationState& state, std::int64_t started_ns) {
  NodeRuntime& node = *nodes_[state.node];
  DeadlineMetrics& metrics = node.deadline_metrics;
  ++metrics.activations;
  if (started_ns <= state.due_ns) {
    return true;
  }
  state.lateness_ns = started_ns - state.due_ns;
  const auto late = static_cast<std::uint64_t>(state.lateness_ns);
  ++metrics.misses;
  metrics.total_lateness_ns += late;
  metrics.max_lateness_ns = std::max(metrics.max_lateness_ns, late);
  DeadlineMissPolicy policy = node.deadline_hint.on_miss;
#ifdef FE_HAVE_DEBUG
  if (debug_tainted_ && policy != DeadlineMissPolicy::Degrade) {
    policy = DeadlineMissPolicy::Continue;  // a breakpoint made it late, not the load
  }
#endif
  switch (policy) {
    case DeadlineMissPolicy::Continue:
      return true;
    case DeadlineMissPolicy::Degrade:
      state.degraded = true;
      ++metrics.degraded;
      return true;
    case DeadlineMissPolicy::Drop:
      ++metrics.drops;
      skip_late_locked(state);
      return false;
    case DeadlineMissPolicy::Fail:
      break;
  }
  fail_locked(annotate(
      state.node, "missed its deadline",
      Status(StatusCode::DeadlineExceeded, "started " + std::to_string(state.lateness_ns) +
                                               " ns after it (deadline miss policy Fail)")));
  drop_unrun_locked(state);
  return false;
}

void InstanceCore::skip_late_locked(ActivationState& state) {
  state.finished = true;
  state.inputs.clear();
  mark_dirty_locked(state.node);
  wake_pool_waits_locked();  // the released inputs may return pool buffers
  release_slot_locked(state);
  drain_locked();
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
    notify_controller_locked();
    state_cv_.notify_all();  // a Warm update waits for quiescence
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
      drop_unrun_locked(*item.state);
    }
  }
  const std::int64_t now = monotonic_ns();
  for (const auto& edge : edges_) {
    unconsumed_ += edge->clear(now);
  }
  unconsumed_ += clear_groups_locked();
  if (state_ != RunState::Starting) {
    set_state_locked(RunState::Stopping);
  }
  notify_controller_locked();
}

void InstanceCore::finalize_locked(ActivationState& state, const Status& status) {
  if (state.finished) {
    return;
  }
  state.finished = true;
  if (state.deadline != kNever) {
    timed_.erase({state.deadline, &state});
    state.deadline = kNever;
  }
  open_deferred_.erase(&state);
  if (state.kind == ActivationKind::Snapshot) {
    CheckpointBuild& build = *state.checkpoint;
    --build.outstanding;
    if (!status.ok()) {
      const std::scoped_lock build_lock(build.mutex);
      if (build.error.ok()) {
        build.error = annotate(state.node, "snapshot failed", status);
      }
    }
    state_cv_.notify_all();
  } else {
    ++activations_;
    NodeRuntime& node = *nodes_[state.node];
    ++node.activations;
    const bool node_error = !status.ok() && !state.error_counted &&
                            !state.engine_finished.load(std::memory_order_relaxed);
    node.errors += node_error ? 1 : 0;
    for (const std::vector<PacketRef>& port : state.inputs) {
      node.inputs += port.size();
    }
    if (!status.ok()) {
      fail_locked(annotate(state.node,
                           state.kind == ActivationKind::Flush ? "flush failed" : "process failed",
                           status));
    }
#ifdef FE_HAVE_DEBUG
    if (debug_ != nullptr && state.kind == ActivationKind::Process) {
      debug_finished_locked(state);
    }
#endif
  }
  if (!state.engine_finished.load(std::memory_order_relaxed)) {
    // A handle the engine finished early (timeout, Abort) may still read its inputs: they
    // are released with the handle.
    state.inputs.clear();
  }
  mark_dirty_locked(state.node);
  wake_pool_waits_locked();
  release_slot_locked(state);
  drain_locked();
}

// ---- Activation callbacks ----

bool InstanceCore::begin_locked(ActivationState& state, std::int64_t started_ns) {
  if (cancelled()) {
    drop_unrun_locked(state);  // dequeued after cancellation: never runs
    return false;
  }
  if (state.due_ns != kNever && !start_deadline_locked(state, started_ns)) {
    return false;
  }
  const NodeRuntime& runtime = *nodes_[state.node];
  const std::int64_t timeout = activation_timeout(runtime.options, state.kind);
  if (timeout > 0) {
    state.deadline = saturating_add(monotonic_ns(), timeout);
    timed_.insert({state.deadline, &state});
    if (state.deadline < wake_at_) {
      notify_controller_locked();
    }
  }
  return true;
}

void InstanceCore::execute(const std::shared_ptr<ActivationState>& state, std::int64_t started_ns) {
  {
    const std::scoped_lock lock(mutex_);
    if (!begin_locked(*state, started_ns)) {
      return;
    }
  }
  Node& node = *nodes_[state->node]->node;
  Status status;
  if (state->kind == ActivationKind::Snapshot) {
    bool abandoned = false;
    {
      const std::scoped_lock build_lock(state->checkpoint->mutex);
      abandoned = state->checkpoint->abandoned;
    }
    if (!abandoned) {
      const NodeRuntime& runtime = *nodes_[state->node];
      SnapshotWriter writer(state->checkpoint, state->node, store_,
                            state_namespace(state->node, state->run_id));
      SnapshotContext ctx(runtime.id, environment_.hooks, services_.get(), state->config, &writer);
      ContextAccess::attach(ctx, this);
      status = node.snapshot(ctx);
    }
  } else {
    ProcessContext ctx = ContextAccess::process_context(state.get());
    status = state->kind == ActivationKind::Flush ? node.flush(ctx) : node.process(ctx);
  }
  // One clock read on top of the domain's own (0 = not measured).
  const std::int64_t returned_ns = environment_.node_latency ? monotonic_ns() : 0;

  const std::scoped_lock lock(mutex_);
  record_latency_locked(*state, started_ns, returned_ns);
  state->process_returned = true;
  if (state->deferred) {
    if (!status.ok()) {
      ++nodes_[state->node]->errors;
      state->error_counted = true;
      fail_locked(annotate(state->node, "process failed", status));
    }
    if (!state->completed && aborting_locked()) {
      // Aborting: the engine completes deferred activations instead of waiting.
      state->completed = true;
      state->engine_finished.store(true, std::memory_order_release);
      state->completion_status = Status(StatusCode::Aborted, "run aborted");
    } else if (!state->completed && state->overdue) {
      // Timed out (ActivationTimeoutPolicy::Drop) while process() still ran: dropped now.
      state->completed = true;
      state->engine_finished.store(true, std::memory_order_release);
      state->completion_status = Status();
      activation_timeouts_ += state->overdue_counts ? 1 : 0;
    }
    if (!state->completed) {
      open_deferred_.insert(state.get());
      return;  // the AsyncCompletion (or the engine: timeout, Abort) finishes it
    }
    status = state->completion_status;
  }
  finalize_locked(*state, status);
}

Status InstanceCore::emit(ActivationState& state, std::size_t port, const PacketRef& packet) {
  const std::scoped_lock lock(mutex_);
  return emit_checked_locked(state, port, packet, nullptr);
}

Status InstanceCore::emit(ActivationState& state, std::size_t port, Packet packet) {
  const std::scoped_lock lock(mutex_);
  return emit_checked_locked(state, port, nullptr, &packet);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): state, port, then the packet forms.
Status InstanceCore::emit_checked_locked(ActivationState& state, std::size_t port,
                                         const PacketRef& shared, Packet* owned) {
  NodeRuntime& node = *nodes_[state.node];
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
  if (owned == nullptr && shared == nullptr) {
    return invalid_argument_error("node '" + node.id + "': emit of an empty PacketRef");
  }
  const Packet& view = owned != nullptr ? *owned : *shared;
  const ControlKind kind = control_kind(view);
  if (kind == ControlKind::EndOfStream || kind == ControlKind::Barrier) {
    return invalid_argument_error("node '" + node.id +
                                  "': " + std::string(control_kind_name(kind)) +
                                  " packets are generated by the engine and cannot be emitted");
  }
  if (kind == ControlKind::Watermark && view.payload_count() > 0) {
    return invalid_argument_error("node '" + node.id + "': a watermark packet carries no payload");
  }
  if (kind == ControlKind::None && node.is_source) {
    ++node.emitted;
    ++source_packets_;
  }
  if (node.is_source) {
    config_before_emit_locked(state.node, view);
  }
  PacketRef packet;
  if (owned != nullptr) {
    if (kind == ControlKind::None) {
      stamp_owned_locked(state, *owned);
    }
    packet = std::make_shared<const Packet>(std::move(*owned));
  } else {
    packet = stamp_locked(state, shared);
  }
  Status status = emit_locked(state.node, port, packet, monotonic_ns());
  if (!status.ok()) {
    fail_locked(status);
    return status;
  }
  node.outputs += kind == ControlKind::None ? 1 : 0;
  if (node.is_source) {
    config_after_emit_locked(state.node, *packet);
  }
#ifdef FE_HAVE_DEBUG
  debug_emit_hook_locked(state, port, packet);
#endif
  drain_locked();
  return {};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node, port, time.
Status InstanceCore::emit_locked(std::size_t node, std::size_t port, const PacketRef& packet,
                                 std::int64_t now) {
  for (const std::size_t e : nodes_[node]->output_edges[port]) {
    tap_locked(e, packet);
    Result<PushOutcome> outcome = edges_[e]->push(packet, now);
    if (!outcome.ok()) {
      return outcome.status();
    }
    if (*outcome == PushOutcome::Queued) {
      mark_dirty_locked(edge_consumer_[e]);
    }
#ifdef FE_HAVE_DEBUG
    if (debug_ != nullptr && *outcome != PushOutcome::Dropped) {
      debug_pushed_locked(e, packet);  // in the edge (queued, staged or spilled)
    }
#endif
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
  (void)complete(state, Status(StatusCode::Aborted,
                               "asynchronous activation abandoned (completion handle released "
                               "while pending)"));
}

bool InstanceCore::complete(ActivationState& state, Status status) {
  const std::scoped_lock lock(mutex_);
  if (state.completed || state.finished) {
    return false;  // the engine already finished it (timeout, Abort)
  }
  state.completed = true;
  state.completion_status = std::move(status);
  if (state.process_returned) {
    finalize_locked(state, state.completion_status);
  }
  return true;
}

void InstanceCore::source_done(const ActivationState& state) noexcept {
  const std::scoped_lock lock(mutex_);
  nodes_[state.node]->source_done = true;
}

Status InstanceCore::report_position(const ActivationState& state, const SourcePosition& position) {
  const std::scoped_lock lock(mutex_);
  NodeRuntime& node = *nodes_[state.node];
  if (!node.is_source) {
    return failed_precondition_error("node '" + node.id +
                                     "': only sources (nodes without input ports) report a "
                                     "position");
  }
  node.position = position;
  node.has_position = true;
  return {};
}

}  // namespace fe::detail
