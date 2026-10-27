#include "flowengine/engine.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/allocator.h"
#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/cpu.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/status.h"

#include "internal/capabilities.h"
#include "internal/clock.h"
#include "internal/cpu_placement.h"
#include "internal/domain.h"
#include "internal/engine_access.h"
#include "internal/engine_core.h"
#include "internal/event_bus.h"
#include "internal/identifiers.h"
#include "internal/instance.h"
#include "internal/phase_services.h"
#include "internal/pool_core.h"
#include "internal/run_core.h"
#include "platform/cpu.h"
#include "platform/numa.h"

namespace fe {
namespace detail {

namespace {
std::atomic<bool>& dynamic_plugins() noexcept {
  static std::atomic<bool> supported{false};
  return supported;
}
}  // namespace

void set_dynamic_plugins_supported(bool supported) noexcept {
  dynamic_plugins().store(supported);
}

bool dynamic_plugins_supported() noexcept {
  return dynamic_plugins().load();
}

namespace {
std::atomic<bool>& process_plugins() noexcept {
  static std::atomic<bool> supported{false};
  return supported;
}
}  // namespace

void set_process_plugins_supported(bool supported) noexcept {
  process_plugins().store(supported);
}

bool process_plugins_supported() noexcept {
  return process_plugins().load();
}

namespace {
std::atomic<bool>& remote_nodes() noexcept {
  static std::atomic<bool> supported{false};
  return supported;
}
}  // namespace

void set_remote_nodes_supported(bool supported) noexcept {
  remote_nodes().store(supported);
}

bool remote_nodes_supported() noexcept {
  return remote_nodes().load();
}

EngineCore::EngineCore(EngineEnvironment environment, std::string artifact_directory,
                       bool persist_artifact_catalog, std::string engine_id)
    : environment_(std::move(environment)),
      artifact_directory_(std::move(artifact_directory)),
      catalog_(std::make_shared<CatalogCore>(
          artifact_directory_, persist_artifact_catalog,
          [hooks = environment_.hooks, events = environment_.events](LogLevel level,
                                                                     const std::string& message) {
            LogRecord record;
            record.level = level;
            record.component = "artifacts";
            record.message = message;
            report(hooks.log_sink_or_default(), events.get(), record, {});
          },
          std::move(engine_id))),
      snapshots_(environment_.state_store),
      domain_phases_([this] {
        std::vector<std::shared_ptr<Domain>> domains;
        domains.reserve(environment_.domains.size());
        for (const auto& entry : environment_.domains) {
          domains.push_back(entry.second);
        }
        return domains;
      }()) {}

EngineCore::~EngineCore() {
  shutdown();
}

Status EngineCore::start() {
  for (const auto& entry : environment_.domains) {
    FE_RETURN_IF_ERROR(entry.second->start());
  }
  domain_phases_.refresh();
  return {};
}

Result<std::shared_ptr<InstanceCore>> EngineCore::instantiate(
    const GraphRevision& graph, std::shared_ptr<PhaseServices> services, InstanceOptions options) {
  {
    const std::scoped_lock lock(mutex_);
    if (shut_down_) {
      return failed_precondition_error("the engine is shutting down");
    }
  }
  FE_ASSIGN_OR_RETURN(
      std::shared_ptr<InstanceCore> instance,
      InstanceCore::create(graph, environment_, std::move(services), std::move(options)));
  const std::scoped_lock lock(mutex_);
  instances_.erase(std::remove_if(instances_.begin(), instances_.end(),
                                  [](const auto& weak) { return weak.expired(); }),
                   instances_.end());
  instances_.push_back(instance);
  if (shut_down_) {
    instance->shutdown_for_engine();
  }
  return instance;
}

Status EngineCore::register_run(const std::shared_ptr<RunCore>& run) {
  const std::scoped_lock lock(mutex_);
  if (shut_down_) {
    return failed_precondition_error("the engine is shutting down");
  }
  runs_.erase(
      std::remove_if(runs_.begin(), runs_.end(), [](const auto& weak) { return weak.expired(); }),
      runs_.end());
  runs_.push_back(run);
  return {};
}

bool EngineCore::shutting_down() const {
  const std::scoped_lock lock(mutex_);
  return shut_down_;
}

std::vector<std::shared_ptr<InstanceCore>> EngineCore::instances() const {
  std::vector<std::shared_ptr<InstanceCore>> out;
  const std::scoped_lock lock(mutex_);
  for (const auto& weak : instances_) {
    if (std::shared_ptr<InstanceCore> instance = weak.lock()) {
      out.push_back(std::move(instance));
    }
  }
  return out;
}

void EngineCore::shutdown() noexcept {
  std::vector<std::weak_ptr<InstanceCore>> instances;
  std::vector<std::weak_ptr<RunCore>> runs;
  {
    const std::scoped_lock lock(mutex_);
    if (shut_down_) {
      return;
    }
    shut_down_ = true;
    instances.swap(instances_);
    runs.swap(runs_);
  }
  // Runs first, so their drivers stop entering phases; their graph instances are among
  // `instances` (or are refused from now on).
  for (const auto& weak : runs) {
    if (const std::shared_ptr<RunCore> run = weak.lock()) {
      run->cancel(CancelReason::Shutdown);
    }
  }
  for (const auto& weak : instances) {
    if (const std::shared_ptr<InstanceCore> instance = weak.lock()) {
      instance->shutdown_for_engine();
    }
  }
  for (const auto& weak : runs) {
    if (const std::shared_ptr<RunCore> run = weak.lock()) {
      run->wait_finished();
    }
  }
  for (const auto& entry : environment_.domains) {
    entry.second->stop();
  }
  // Last: the Runs and graph runs ended above have published their final events.
  environment_.events->close();
}

namespace {

constexpr std::uint32_t kMaxWorkers = 256;

std::uint64_t next_engine_serial() noexcept {
  static std::atomic<std::uint64_t> counter{1};
  return counter.fetch_add(1, std::memory_order_relaxed);
}

// "<directory or system temp>/<stem>-<stamp>-<serial>": unique per engine within the
// process, and very likely across processes.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): directory, stem, then services.
std::string engine_path(const std::string& directory, const std::string& stem,
                        const EngineEnvironment& environment) {
  std::filesystem::path base(directory);
  if (directory.empty()) {
    std::error_code error;
    base = std::filesystem::temp_directory_path(error);
    if (error) {
      const std::string message =
          "no system temporary directory; " + stem + " files go to the working directory";
      LogRecord record;
      record.level = LogLevel::Warn;
      record.component = "engine";
      record.message = message;
      report(environment.hooks.log_sink_or_default(), environment.events.get(), record, {});
      base = ".";
    }
  }
  const auto stamp = static_cast<std::uint64_t>(monotonic_ns());
  const std::uint64_t serial = next_engine_serial();
  return (base / (stem + "-" + std::to_string(stamp) + "-" + std::to_string(serial))).string();
}

// A domain's placement and memory hint (plan_placement(), plan_memory()); a dropped memory
// hint is logged and published as an Alert.
Result<PlacementPlan> plan_domain(const ExecutionDomainOptions& domain, const CpuTopology& topology,
                                  const platform::CpuSupport& support, const RuntimeHooks& hooks,
                                  LogSink& log, EventBus* events) {
  FE_ASSIGN_OR_RETURN(PlacementPlan plan, plan_placement(domain, topology, support));
  const bool custom_allocator = &hooks.allocator_or_default() != &default_allocator();
  FE_RETURN_IF_ERROR(plan_memory(domain, topology, custom_allocator, plan));
  for (const std::string& reason : plan.memory.metrics.reasons) {
    LogRecord record;
    record.level = LogLevel::Warn;
    record.component = "numa";
    record.message = reason;
    report(log, events, record, {}, nullptr);
  }
  return plan;
}

// Validates and plans the engine's domains (EngineOptions::domains plus the built-in
// default one) and creates them, not started yet.
Status create_domains(EngineOptions& options, EngineEnvironment& environment) {
  bool has_default = false;
  bool placed = false;
  for (const ExecutionDomainOptions& domain : options.domains) {
    FE_RETURN_IF_ERROR(validate_execution_domain(domain));
    if (std::count_if(
            options.domains.begin(), options.domains.end(),
            [&domain](const ExecutionDomainOptions& d) { return d.name == domain.name; }) > 1) {
      return invalid_argument_error("duplicate execution domain '" + domain.name + "'");
    }
    has_default = has_default || domain.name == kDefaultDomain;
    // FollowDomain needs the topology too (it is only valid on placed domains).
    placed = placed || domain.placement != PlacementMode::Automatic;
  }
  if (!has_default) {
    ExecutionDomainOptions domain;
    domain.name = std::string(kDefaultDomain);
    domain.workers = default_domain_workers(options.default_domain_workers);
    FE_RETURN_IF_ERROR(validate_execution_domain(domain));
    options.domains.push_back(std::move(domain));
  }
  // Placement (flowengine/cpu.h): the topology is discovered once, only when needed.
  const CpuTopology topology = placed ? cpu_topology() : CpuTopology{};
  const platform::CpuSupport support = platform::cpu_support();
  LogSink& log = options.hooks.log_sink_or_default();
  for (ExecutionDomainOptions& domain : options.domains) {
    FE_ASSIGN_OR_RETURN(
        detail::PlacementPlan plan,
        plan_domain(domain, topology, support, options.hooks, log, environment.events.get()));
    if (plan.degradations != 0) {
      std::string message = "execution domain '" + domain.name + "':";
      for (const std::string& reason : plan.reasons) {
        message += " " + reason + ".";
      }
      LogRecord record;
      record.level = LogLevel::Warn;
      record.component = "cpu";
      record.message = message;
      Event event;
      event.kind = EventKind::CpuDegraded;
      event.domain = domain.name;
      report(log, environment.events.get(), record, {}, &event);
    }
    std::string name = domain.name;
    environment.domains.emplace(
        std::move(name), std::make_shared<detail::Domain>(std::move(domain), false, std::move(plan),
                                                          &log, environment.events));
  }
  return {};
}

}  // namespace
}  // namespace detail

// ---- Names ----

std::string_view run_mode_name(RunMode mode) noexcept {
  switch (mode) {
    case RunMode::SingleShot:
      return "SingleShot";
    case RunMode::FiniteBatch:
      return "FiniteBatch";
    case RunMode::ContinuousStream:
      return "ContinuousStream";
  }
  return "Unknown";
}

std::string_view run_state_name(RunState state) noexcept {
  switch (state) {
    case RunState::Idle:
      return "Idle";
    case RunState::Starting:
      return "Starting";
    case RunState::Running:
      return "Running";
    case RunState::Pausing:
      return "Pausing";
    case RunState::Paused:
      return "Paused";
    case RunState::Draining:
      return "Draining";
    case RunState::Drained:
      return "Drained";
    case RunState::Stopping:
      return "Stopping";
    case RunState::Completed:
      return "Completed";
    case RunState::Cancelled:
      return "Cancelled";
    case RunState::Aborted:
      return "Aborted";
    case RunState::Failed:
      return "Failed";
  }
  return "Unknown";
}

bool is_terminal(RunState state) noexcept {
  return state == RunState::Completed || state == RunState::Cancelled ||
         state == RunState::Aborted || state == RunState::Failed;
}

std::string_view barrier_state_name(BarrierState state) noexcept {
  switch (state) {
    case BarrierState::Pending:
      return "Pending";
    case BarrierState::Completed:
      return "Completed";
    case BarrierState::Aborted:
      return "Aborted";
  }
  return "Unknown";
}

// ---- Engine ----

Engine::Engine(std::shared_ptr<detail::EngineCore> core) noexcept : core_(std::move(core)) {}

Engine::~Engine() {
  core_->shutdown();
}

namespace detail {

std::shared_ptr<EventBus> EngineAccess::events(const Engine& engine) {
  return engine.core_->environment().events;
}

std::shared_ptr<InstanceCore> EngineAccess::instance(const GraphInstance& instance) {
  return instance.core_;
}

Result<BufferPool> restore_pool(std::string name, const RuntimeHooks& hooks) {
  BufferPoolOptions options;
  options.name = std::move(name);
  // Blocks are allocated lazily, so max_blocks only caps how many restored payloads may
  // be alive at once (edge queues, in-flight activations and downstream holders).
  options.size_classes = {{std::size_t{64} << 10U, 4096, 0},
                          {std::size_t{1} << 20U, 1024, 0},
                          {std::size_t{16} << 20U, 256, 0},
                          {std::size_t{64} << 20U, 64, 0},
                          {std::size_t{256} << 20U, 16, 0}};
  options.hooks = hooks;
  return BufferPool::create(std::move(options));
}

}  // namespace detail

Result<std::unique_ptr<Engine>> Engine::create(EngineOptions options) {
  if (!options.engine_id.empty() && !valid_engine_id(options.engine_id)) {
    return invalid_argument_error("EngineOptions::engine_id '" + options.engine_id +
                                  "' must be 1 to 64 letters, digits, '.', '_' and '-'");
  }
  detail::EngineEnvironment environment;
  environment.hooks = options.hooks;
  environment.events = std::make_shared<detail::EventBus>(options.event_history);
  environment.node_latency = options.node_latency_metrics;
  environment.debug = options.debug;
  FE_RETURN_IF_ERROR(detail::create_domains(options, environment));
  environment.spill_prefix = detail::engine_path(options.spill_directory, "fe-spill", environment);
  environment.matcher_budget = std::make_shared<detail::MatcherBudgetPool>(options.matcher_budget);
  environment.secret_resolver = std::move(options.secret_resolver);
  environment.state_store =
      options.state_store != nullptr ? std::move(options.state_store) : make_memory_state_store();
  if (options.spill_pool.valid()) {
    environment.spill_pool = std::move(options.spill_pool);
  } else {
    FE_ASSIGN_OR_RETURN(environment.spill_pool,
                        detail::restore_pool("spill_restore", options.hooks));
  }
  std::string artifact_directory = options.artifact_directory.empty()
                                       ? detail::engine_path({}, "fe-artifacts", environment)
                                       : std::move(options.artifact_directory);
  auto core = std::make_shared<detail::EngineCore>(
      std::move(environment), std::move(artifact_directory), options.persist_artifact_catalog,
      std::move(options.engine_id));
  // The persistent catalog: verified, orphans removed, expired artifacts swept; new Runs get
  // ids above those its files use.
  FE_RETURN_IF_ERROR(core->catalog()->open());
  detail::advance_run_ids(core->catalog()->highest_run_id() + 1);
  // On failure the core's destruction stops the workers already started.
  FE_RETURN_IF_ERROR(core->start());
  return std::unique_ptr<Engine>(new Engine(std::move(core)));
}

Result<std::unique_ptr<GraphInstance>> Engine::instantiate(const GraphRevision& graph) {
  return instantiate(graph, InstanceOptions{});
}

Result<std::unique_ptr<GraphInstance>> Engine::instantiate(const GraphRevision& graph,
                                                           InstanceOptions options) {
  FE_ASSIGN_OR_RETURN(std::shared_ptr<detail::InstanceCore> instance,
                      core_->instantiate(graph, nullptr, std::move(options)));
  return std::unique_ptr<GraphInstance>(new GraphInstance(std::move(instance)));
}

Result<SingleShotResult> Engine::run_single_shot(const GraphRevision& graph,
                                                 SingleShotRequest request) {
  FE_ASSIGN_OR_RETURN(std::unique_ptr<GraphInstance> instance, instantiate(graph));
  return instance->run_single_shot(std::move(request));
}

ArtifactCatalog Engine::artifacts() const {
  return detail::ArtifactAccess::catalog(core_->catalog());
}

Result<std::unique_ptr<EventSubscription>> Engine::subscribe() {
  return subscribe(SubscribeOptions{});
}

Result<std::unique_ptr<EventSubscription>> Engine::subscribe(SubscribeOptions options) {
  FE_ASSIGN_OR_RETURN(std::shared_ptr<detail::EventSubscriber> subscriber,
                      core_->environment().events->subscribe(std::move(options)));
  return std::unique_ptr<EventSubscription>(new EventSubscription(std::move(subscriber)));
}

std::vector<DomainMetrics> Engine::domain_metrics() const {
  std::vector<DomainMetrics> metrics;
  for (const auto& entry : core_->environment().domains) {
    metrics.push_back(entry.second->metrics());
  }
  return metrics;
}

// NOLINTNEXTLINE(readability-convert-member-functions-to-static): depends on options later.
EngineCapabilities Engine::capabilities() const noexcept {
  return engine_capabilities();
}

EngineCapabilities engine_capabilities() noexcept {
  const platform::CpuSupport support = platform::cpu_support();
  EngineCapabilities capabilities;
  capabilities.placement_prefer = support.cpu_hints || support.class_hints;
  capabilities.placement_restrict = support.exact_binding;
  // No probe: what the OS accepts is only checked for a NUMA request.
  capabilities.numa_placement = platform::numa_placement_api();
  capabilities.restrict_revocable = support.revocable;
  capabilities.cpu_metrics = support.current_cpu;
  capabilities.cpu_topology = std::string_view(support.name) != "generic";
  capabilities.thread_qos = support.qos;
  capabilities.dynamic_plugins = detail::dynamic_plugins_supported();
  capabilities.process_plugins = detail::process_plugins_supported();
  capabilities.remote_nodes = detail::remote_nodes_supported();
#ifdef FE_HAVE_DEBUG
  capabilities.debugger = true;
#endif
  return capabilities;
}

Status validate_execution_domain(const ExecutionDomainOptions& options) {
  if (!detail::is_identifier(options.name)) {
    return invalid_argument_error("invalid execution domain name '" + options.name + "'");
  }
  if (options.workers == 0 || options.workers > detail::kMaxWorkers) {
    return invalid_argument_error("execution domain '" + options.name +
                                  "': workers must be in [1, " +
                                  std::to_string(detail::kMaxWorkers) + "]");
  }
  NumaPlacement memory = options.memory;
  FE_RETURN_IF_ERROR(
      detail::normalize_numa_placement(memory, "execution domain '" + options.name + "' memory"));
  if (memory.policy == NumaPolicy::FollowDomain &&
      (!memory.nodes.empty() || options.placement == PlacementMode::Automatic)) {
    return invalid_argument_error("execution domain '" + options.name +
                                  "': memory FollowDomain takes no nodes and needs Prefer or "
                                  "Restrict placement (it follows the domain's CPUs)");
  }
  std::array<bool, kPhaseCount> listed{};
  for (const PhaseKind phase : options.active_phases) {
    const auto index = static_cast<std::size_t>(phase);
    if (index >= kPhaseCount || listed[index]) {
      return invalid_argument_error("execution domain '" + options.name +
                                    "': active_phases lists a phase twice or an unknown phase");
    }
    listed[index] = true;
  }
  if (!options.active_phases.empty() && options.name == kDefaultDomain) {
    return invalid_argument_error(
        "execution domain 'default' cannot have active phases: graph inputs/outputs and "
        "unplaced nodes of every graph run on it");
  }
  if (options.use_released_cpus && options.placement != PlacementMode::Restrict) {
    return invalid_argument_error("execution domain '" + options.name +
                                  "': use_released_cpus needs Restrict placement (other modes "
                                  "do not confine the workers, so released CPUs are reachable "
                                  "already)");
  }
  if (options.placement == PlacementMode::Automatic) {
    if (!options.cpus.empty()) {
      return invalid_argument_error("execution domain '" + options.name +
                                    "': a CPU selector needs Prefer or Restrict placement");
    }
    return {};
  }
  if (options.placement == PlacementMode::Restrict && options.name == kDefaultDomain) {
    return invalid_argument_error(
        "execution domain 'default' cannot use Restrict placement: it is the shared domain "
        "graph inputs/outputs and unplaced nodes run on (NFR-PERF-005); restrict a named "
        "domain instead");
  }
  const Status selector = validate_cpu_selector(options.cpus);
  if (!selector.ok()) {
    return invalid_argument_error("execution domain '" + options.name + "': " + selector.message());
  }
  return {};
}

Status check_domain_phase(const ExecutionDomainOptions& domain, std::optional<PhaseKind> phase) {
  if (domain.active_phases.empty() ||
      (phase.has_value() && std::find(domain.active_phases.begin(), domain.active_phases.end(),
                                      *phase) != domain.active_phases.end())) {
    return {};
  }
  return failed_precondition_error(
      "execution domain '" + domain.name + "' is active only in Run phase(s) " +
      detail::phase_list(domain.active_phases) + ", not " +
      (phase.has_value() ? "in phase " + std::string(phase_kind_name(*phase))
                         : std::string("outside a Run")));
}

std::uint32_t default_domain_workers(std::uint32_t requested) noexcept {
  if (requested != 0) {
    return requested;
  }
  const unsigned hardware = std::thread::hardware_concurrency();
  return std::clamp<std::uint32_t>(hardware, 2, 8);
}

Status check_node_placement(const NodeDescriptor& descriptor, const NodeOptions& options,
                            const std::vector<ExecutionDomainOptions>& domains) {
  const auto find = [&domains](std::string_view name) -> const ExecutionDomainOptions* {
    for (const ExecutionDomainOptions& domain : domains) {
      if (domain.name == name) {
        return &domain;
      }
    }
    return nullptr;
  };
  if (descriptor.concurrency.model == ConcurrencyModel::DedicatedThread) {
    // The private thread replaces placement, but a named domain must still exist.
    if (!options.domain.empty() && find(options.domain) == nullptr) {
      return not_found_error("unknown execution domain '" + options.domain + "'");
    }
    return {};
  }
  const std::string name = options.domain.empty() ? std::string(kDefaultDomain) : options.domain;
  const ExecutionDomainOptions* domain = find(name);
  if (domain == nullptr) {
    return not_found_error("unknown execution domain '" + name + "'");
  }
  if (descriptor.may_block && domain->low_latency && !options.allow_blocking_on_low_latency) {
    return failed_precondition_error(
        "type '" + descriptor.type_id + "' may block and cannot run on low-latency domain '" +
        name + "' (set NodeOptions::allow_blocking_on_low_latency to override)");
  }
  return {};
}

const RuntimeHooks& Engine::hooks() const noexcept {
  return core_->environment().hooks;
}

// ---- GraphInstance ----

GraphInstance::GraphInstance(std::shared_ptr<detail::InstanceCore> core) noexcept
    : core_(std::move(core)) {}

GraphInstance::~GraphInstance() {
  core_->destroy_nodes();
}

Result<SingleShotResult> GraphInstance::run_single_shot(SingleShotRequest request) {
  return core_->run_single_shot(std::move(request));
}

Status GraphInstance::start(RunOptions options) {
  return core_->start(std::move(options));
}

Result<RunResult> GraphInstance::run_finite_batch(RunOptions options) {
  options.mode = RunMode::FiniteBatch;
  FE_RETURN_IF_ERROR(core_->start(std::move(options)));
  return core_->wait(kWaitForever);
}

Status GraphInstance::pause() {
  return core_->pause();
}

Status GraphInstance::resume() {
  return core_->resume();
}

Status GraphInstance::drain() {
  return core_->drain();
}

Status GraphInstance::stop(StopRequest request) {
  return core_->stop(request);
}

void GraphInstance::cancel() noexcept {
  core_->cancel();
}

RunState GraphInstance::state() const {
  return core_->state();
}

Result<RunState> GraphInstance::wait_for_state(RunState target, std::int64_t timeout_ns) {
  return core_->wait_for_state(target, timeout_ns);
}

Result<RunResult> GraphInstance::wait(std::int64_t timeout_ns) {
  return core_->wait(timeout_ns);
}

RunProgress GraphInstance::progress() const {
  return core_->progress();
}

Result<std::uint64_t> GraphInstance::inject_barrier(const std::string& name) {
  return core_->inject_barrier(name);
}

Result<BarrierInfo> GraphInstance::wait_barrier(std::uint64_t id, std::int64_t timeout_ns) {
  return core_->wait_barrier(id, timeout_ns);
}

const GraphRevision& GraphInstance::revision() const noexcept {
  return core_->revision();
}

std::vector<EdgeMetrics> GraphInstance::edge_metrics() const {
  return core_->edge_metrics();
}

std::vector<InputGroupMetrics> GraphInstance::input_group_metrics() const {
  return core_->input_group_metrics();
}

std::vector<NodeMetrics> GraphInstance::node_metrics() const {
  return core_->node_metrics();
}

std::vector<DomainMetrics> GraphInstance::dedicated_domain_metrics() const {
  return core_->dedicated_domain_metrics();
}

std::uint64_t GraphInstance::config_epoch() const {
  return core_->config_epoch();
}

std::uint64_t GraphInstance::membership_epoch() const {
  return core_->membership_epoch();
}

Result<ConfigCommit> GraphInstance::commit_config(const ConfigTransaction& transaction) {
  return core_->commit_config(transaction);
}

Status GraphInstance::wait_config(std::uint64_t epoch, std::int64_t timeout_ns) {
  return core_->wait_config(epoch, timeout_ns);
}

Result<std::vector<ParamProvenance>> GraphInstance::config_provenance(std::string_view node) const {
  return core_->config_provenance(node);
}

Result<OperationRecord> GraphInstance::invoke_operation(const OperationRequest& request) {
  return core_->invoke_operation(request);
}

Result<OperationRecord> GraphInstance::watch_operation(std::uint64_t id, std::int64_t timeout_ns) {
  return core_->watch_operation(id, timeout_ns);
}

std::vector<OperationRecord> GraphInstance::operation_audit() const {
  return core_->operation_audit();
}

Result<CheckpointInfo> GraphInstance::checkpoint(const CheckpointRequest& request) {
  return core_->checkpoint(request);
}

}  // namespace fe
