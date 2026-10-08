#include "flowengine/engine.h"

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/domain.h"
#include "internal/identifiers.h"
#include "internal/instance.h"

namespace fe {
namespace detail {

class EngineCore {
 public:
  explicit EngineCore(EngineEnvironment environment) noexcept
      : environment_(std::move(environment)) {}
  EngineCore(const EngineCore&) = delete;
  EngineCore& operator=(const EngineCore&) = delete;
  EngineCore(EngineCore&&) = delete;
  EngineCore& operator=(EngineCore&&) = delete;
  ~EngineCore() { shutdown(); }

  const EngineEnvironment& environment() const noexcept { return environment_; }

  void start() {
    for (const auto& entry : environment_.domains) {
      entry.second->start();
    }
  }

  Result<std::shared_ptr<InstanceCore>> instantiate(const GraphRevision& graph) {
    {
      const std::scoped_lock lock(mutex_);
      if (shut_down_) {
        return failed_precondition_error("the engine is shutting down");
      }
    }
    FE_ASSIGN_OR_RETURN(std::shared_ptr<InstanceCore> instance,
                        InstanceCore::create(graph, environment_));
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

  // Cancels active runs, waits for their activations to drain, then stops the workers.
  void shutdown() noexcept {
    std::vector<std::weak_ptr<InstanceCore>> instances;
    {
      const std::scoped_lock lock(mutex_);
      if (shut_down_) {
        return;
      }
      shut_down_ = true;
      instances.swap(instances_);
    }
    for (const auto& weak : instances) {
      if (const std::shared_ptr<InstanceCore> instance = weak.lock()) {
        instance->shutdown_for_engine();
      }
    }
    for (const auto& entry : environment_.domains) {
      entry.second->stop();
    }
  }

 private:
  EngineEnvironment environment_;
  std::mutex mutex_;
  std::vector<std::weak_ptr<InstanceCore>> instances_;
  bool shut_down_ = false;
};

namespace {

constexpr std::uint32_t kMaxWorkers = 256;

std::uint64_t next_engine_serial() noexcept {
  static std::atomic<std::uint64_t> counter{1};
  return counter.fetch_add(1, std::memory_order_relaxed);
}

Status validate_domain(const ExecutionDomainOptions& options) {
  if (!is_identifier(options.name)) {
    return invalid_argument_error("invalid execution domain name '" + options.name + "'");
  }
  if (options.workers == 0 || options.workers > kMaxWorkers) {
    return invalid_argument_error("execution domain '" + options.name +
                                  "': workers must be in [1, " + std::to_string(kMaxWorkers) + "]");
  }
  if (options.placement != PlacementMode::Automatic) {
    return {StatusCode::Unimplemented,
            "execution domain '" + options.name +
                "': only Automatic CPU placement is supported in this release"};
  }
  return {};
}

std::uint32_t default_workers(std::uint32_t requested) {
  if (requested != 0) {
    return requested;
  }
  const unsigned hardware = std::thread::hardware_concurrency();
  return std::clamp<std::uint32_t>(hardware, 2, 8);
}

std::string spill_prefix(const std::string& directory, const RuntimeHooks& hooks) {
  std::filesystem::path base(directory);
  if (directory.empty()) {
    std::error_code error;
    base = std::filesystem::temp_directory_path(error);
    if (error) {
      LogRecord record;
      record.level = LogLevel::Warn;
      record.component = "engine";
      record.message = "no system temporary directory; spill files go to the working directory";
      hooks.log_sink_or_default().write(record);
      base = ".";
    }
  }
  // Unique per engine within the process, and very likely across processes.
  const auto stamp = static_cast<std::uint64_t>(monotonic_ns());
  const std::uint64_t serial = next_engine_serial();
  return (base / ("fe-spill-" + std::to_string(stamp) + "-" + std::to_string(serial))).string();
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
    FE_RETURN_IF_ERROR(detail::validate_domain(domain));
    if (environment.domains.find(domain.name) != environment.domains.end()) {
      return invalid_argument_error("duplicate execution domain '" + domain.name + "'");
    }
    has_default = has_default || domain.name == kDefaultDomain;
    environment.domains.emplace(domain.name, std::make_shared<detail::Domain>(domain, false));
  }
  if (!has_default) {
    ExecutionDomainOptions domain;
    domain.name = std::string(kDefaultDomain);
    domain.workers = detail::default_workers(options.default_domain_workers);
    FE_RETURN_IF_ERROR(detail::validate_domain(domain));
    environment.domains.emplace(domain.name, std::make_shared<detail::Domain>(domain, false));
  }
  environment.spill_prefix = detail::spill_prefix(options.spill_directory, options.hooks);
  environment.matcher_budget = std::make_shared<detail::MatcherBudgetPool>(options.matcher_budget);
  if (options.spill_pool.valid()) {
    environment.spill_pool = std::move(options.spill_pool);
  } else {
    FE_ASSIGN_OR_RETURN(environment.spill_pool, detail::default_spill_pool(options.hooks));
  }
  auto core = std::make_shared<detail::EngineCore>(std::move(environment));
  core->start();
  return std::unique_ptr<Engine>(new Engine(std::move(core)));
}

Result<std::unique_ptr<GraphInstance>> Engine::instantiate(const GraphRevision& graph) {
  FE_ASSIGN_OR_RETURN(std::shared_ptr<detail::InstanceCore> instance, core_->instantiate(graph));
  return std::unique_ptr<GraphInstance>(new GraphInstance(std::move(instance)));
}

Result<SingleShotResult> Engine::run_single_shot(const GraphRevision& graph,
                                                 SingleShotRequest request) {
  FE_ASSIGN_OR_RETURN(std::unique_ptr<GraphInstance> instance, instantiate(graph));
  return instance->run_single_shot(std::move(request));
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

void GraphInstance::cancel() noexcept {
  core_->cancel();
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

}  // namespace fe
