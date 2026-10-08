#include "flowengine/engine.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/domain.h"
#include "internal/engine_core.h"
#include "internal/identifiers.h"
#include "internal/instance.h"
#include "internal/phase_services.h"
#include "internal/run_core.h"

namespace fe {
namespace detail {

EngineCore::EngineCore(EngineEnvironment environment, std::string artifact_directory)
    : environment_(std::move(environment)),
      artifact_directory_(std::move(artifact_directory)),
      catalog_(std::make_shared<CatalogCore>()) {}

EngineCore::~EngineCore() {
  shutdown();
}

void EngineCore::start() {
  for (const auto& entry : environment_.domains) {
    entry.second->start();
  }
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
}

namespace {

constexpr std::uint32_t kMaxWorkers = 256;

std::uint64_t next_engine_serial() noexcept {
  static std::atomic<std::uint64_t> counter{1};
  return counter.fetch_add(1, std::memory_order_relaxed);
}

// "<directory or system temp>/<stem>-<stamp>-<serial>": unique per engine within the
// process, and very likely across processes.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): directory, stem, then hooks.
std::string engine_path(const std::string& directory, const std::string& stem,
                        const RuntimeHooks& hooks) {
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
      hooks.log_sink_or_default().write(record);
      base = ".";
    }
  }
  const auto stamp = static_cast<std::uint64_t>(monotonic_ns());
  const std::uint64_t serial = next_engine_serial();
  return (base / (stem + "-" + std::to_string(stamp) + "-" + std::to_string(serial))).string();
}

Result<BufferPool> default_spill_pool(const RuntimeHooks& hooks) {
  BufferPoolOptions options;
  options.name = "spill_restore";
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

Result<std::unique_ptr<Engine>> Engine::create(EngineOptions options) {
  detail::EngineEnvironment environment;
  environment.hooks = options.hooks;
  bool has_default = false;
  for (const ExecutionDomainOptions& domain : options.domains) {
    FE_RETURN_IF_ERROR(validate_execution_domain(domain));
    if (environment.domains.find(domain.name) != environment.domains.end()) {
      return invalid_argument_error("duplicate execution domain '" + domain.name + "'");
    }
    has_default = has_default || domain.name == kDefaultDomain;
    environment.domains.emplace(domain.name, std::make_shared<detail::Domain>(domain, false));
  }
  if (!has_default) {
    ExecutionDomainOptions domain;
    domain.name = std::string(kDefaultDomain);
    domain.workers = default_domain_workers(options.default_domain_workers);
    FE_RETURN_IF_ERROR(validate_execution_domain(domain));
    environment.domains.emplace(domain.name, std::make_shared<detail::Domain>(domain, false));
  }
  environment.spill_prefix =
      detail::engine_path(options.spill_directory, "fe-spill", options.hooks);
  environment.matcher_budget = std::make_shared<detail::MatcherBudgetPool>(options.matcher_budget);
  environment.secret_resolver = std::move(options.secret_resolver);
  environment.state_store =
      options.state_store != nullptr ? std::move(options.state_store) : make_memory_state_store();
  if (options.spill_pool.valid()) {
    environment.spill_pool = std::move(options.spill_pool);
  } else {
    FE_ASSIGN_OR_RETURN(environment.spill_pool, detail::default_spill_pool(options.hooks));
  }
  std::string artifact_directory = options.artifact_directory.empty()
                                       ? detail::engine_path({}, "fe-artifacts", options.hooks)
                                       : std::move(options.artifact_directory);
  auto core =
      std::make_shared<detail::EngineCore>(std::move(environment), std::move(artifact_directory));
  core->start();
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
  return {};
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
  if (options.placement != PlacementMode::Automatic) {
    return {StatusCode::Unimplemented,
            "execution domain '" + options.name +
                "': only Automatic CPU placement is supported in this release"};
  }
  return {};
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

std::vector<DomainMetrics> GraphInstance::dedicated_domain_metrics() const {
  return core_->dedicated_domain_metrics();
}

std::uint64_t GraphInstance::config_epoch() const {
  return core_->config_epoch();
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
