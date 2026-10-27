// Engine internals shared by the engine, graph instances and Runs.
#pragma once

#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include "flowengine/graph.h"
#include "flowengine/status.h"

#include "internal/artifact_catalog.h"
#include "internal/domain_phases.h"
#include "internal/instance.h"
#include "internal/phase_services.h"
#include "internal/snapshot_ledger.h"

namespace fe::detail {

class RunCore;

class EngineCore {
 public:
  EngineCore(EngineEnvironment environment, std::string artifact_directory,
             bool persist_artifact_catalog, std::string engine_id);
  EngineCore(const EngineCore&) = delete;
  EngineCore& operator=(const EngineCore&) = delete;
  EngineCore(EngineCore&&) = delete;
  EngineCore& operator=(EngineCore&&) = delete;
  ~EngineCore();

  const EngineEnvironment& environment() const noexcept { return environment_; }
  const std::shared_ptr<CatalogCore>& catalog() const noexcept { return catalog_; }
  const std::string& artifact_directory() const noexcept { return artifact_directory_; }
  // The State Snapshots Runs hold and release (FR-RUN-008).
  SnapshotLedger& snapshots() noexcept { return snapshots_; }

  // Starts the workers of every domain; a domain's placement failure (Domain::start()). Then
  // applies phase activation (domains with phases start parked).
  Status start();
  // Phase activation of the engine's domains (FR-EXEC-004): Run drivers move their holds.
  DomainPhases& domain_phases() noexcept { return domain_phases_; }
  // `services` attaches the instance to a Run Plan phase attempt (may be null).
  Result<std::shared_ptr<InstanceCore>> instantiate(const GraphRevision& graph,
                                                    std::shared_ptr<PhaseServices> services,
                                                    InstanceOptions options = {});
  // Tracks a Run for shutdown; FailedPrecondition once the engine is shutting down.
  Status register_run(const std::shared_ptr<RunCore>& run);
  bool shutting_down() const;
  // The graph instances alive now (Engine::update_domain()).
  std::vector<std::shared_ptr<InstanceCore>> instances() const;
  // Serializes Domain updates (Engine::update_domain()).
  std::mutex& domain_update_mutex() noexcept { return domain_update_mutex_; }

  // Cancels the Runs and the active runs of the graph instances, waits for the Runs to end
  // and the activations to drain, then stops the workers.
  void shutdown() noexcept;

 private:
  EngineEnvironment environment_;
  std::string artifact_directory_;
  std::shared_ptr<CatalogCore> catalog_;
  SnapshotLedger snapshots_;
  mutable std::mutex mutex_;
  std::vector<std::weak_ptr<InstanceCore>> instances_;
  std::vector<std::weak_ptr<RunCore>> runs_;
  bool shut_down_ = false;
  std::mutex domain_update_mutex_;
  DomainPhases domain_phases_;
};

}  // namespace fe::detail
