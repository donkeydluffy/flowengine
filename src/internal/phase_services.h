// Services of one phase attempt of a Run (behind fe::PhaseContext): bound inputs, candidate
// outputs, rollback actions and the attempt's cancel token. Thread-safe: nodes call it
// from any worker; the Run's driver thread validates, stages and commits or rolls back
// once the attempt's graph run ended.
#pragma once

#include <atomic>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/packet.h"
#include "flowengine/phase_context.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "internal/artifact_catalog.h"

namespace fe::detail {

enum class CancelReason : std::uint8_t { None = 0, User = 1, Timeout = 2, Shutdown = 3 };

struct PhaseSetup {
  std::uint64_t run_id = 0;
  std::uint64_t plan_revision = 0;
  PhaseKind phase = PhaseKind::Main;
  std::uint32_t attempt = 1;
  // Declarations of the phase (owned by the plan, which outlives the services).
  const PhaseOptions* options = nullptr;
  ContextValues input_values;
  std::map<std::string, Artifact, std::less<>> input_artifacts;
  std::shared_ptr<const PreparedRunContext> prepared;
  // Finalize and Cleanup: Main's committed freeze (null = none).
  std::shared_ptr<const FreezePoint> snapshot;
  // Cleanup: the root cause of the run's failure.
  Status failure;
  std::string artifact_directory;
};

// Outputs staged for commit: artifacts with their final location and catalog id.
struct StagedOutputs {
  ContextValues values;
  std::map<std::string, Artifact, std::less<>> artifacts;
  std::vector<std::shared_ptr<const ArtifactData>> catalog_entries;
};

// What the Finalize freeze of an attempt did (Main with PhaseOptions::freeze), for the
// Run's audit trail and results.
struct FreezeRecord {
  bool attempted = false;
  // Every participant was Ready.
  bool prepared = false;
  // The State Snapshot was written and every participant exported its artifacts.
  bool frozen = false;
  FreezePoint point;
  // Why the freeze aborted.
  Status error;
};

struct RollbackReport {
  // Artifacts and files discarded.
  std::vector<std::string> discarded;
  // Rollback actions run.
  std::size_t actions = 0;
  // First failure of a file deletion or rollback action.
  Status error;
};

class PhaseServices {
 public:
  explicit PhaseServices(PhaseSetup setup);

  // ---- PhaseContext ----
  std::uint64_t run_id() const noexcept { return setup_.run_id; }
  std::uint64_t plan_revision() const noexcept { return setup_.plan_revision; }
  PhaseKind phase() const noexcept { return setup_.phase; }
  std::uint32_t attempt() const noexcept { return setup_.attempt; }
  const Status& failure() const noexcept { return setup_.failure; }
  const MetadataValue* input_value(std::string_view name) const noexcept;
  Artifact input_artifact(std::string_view name) const;
  const PreparedRunContext* prepared() const noexcept { return setup_.prepared.get(); }
  const FreezePoint* snapshot() const noexcept { return setup_.snapshot.get(); }

  Status set_value(std::string_view key, MetadataValue value);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node, then artifact name.
  Status publish_artifact(std::string_view node, std::string_view name, BufferView data,
                          std::uint64_t config_epoch = 0);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node, then artifact name.
  Result<std::string> create_file_artifact(std::string_view node, std::string_view name,
                                           std::uint64_t config_epoch = 0);
  Status publish_file_artifact(std::string_view name);
  Status register_rollback(std::string description, RollbackAction action);
  Status add_device(std::string device, std::map<std::string, ParamValue> params);
  Status set_prepared(PreparedSection section, std::string_view key, MetadataValue value);
  Status set_output_location(std::string location);

  // ---- Cancel token (checked by the graph instance when a run begins) ----
  // The first reason wins.
  void request_cancel(CancelReason reason) noexcept;
  bool cancel_requested() const noexcept {
    return cancel_.load(std::memory_order_acquire) != CancelReason::None;
  }
  CancelReason cancel_reason() const noexcept { return cancel_.load(std::memory_order_acquire); }

  // ---- Finalize freeze (driven by the graph instance) ----
  bool freeze_requested() const noexcept {
    return setup_.phase == PhaseKind::Main && setup_.options != nullptr && setup_.options->freeze;
  }
  void begin_freeze(const FreezePoint& point);
  void freeze_prepared();
  // Artifacts published from now on are exports of the freeze at `point`.
  void begin_export(const FreezePoint& point);
  void end_freeze(const Status& status);
  FreezeRecord freeze_record() const;

  // ---- Driver ----
  // No more outputs are accepted.
  void close() noexcept;
  // Every required declared output is present; deletes created-but-unpublished files.
  Status validate();
  // Moves published files to their final paths, assigns catalog ids and builds the
  // committed handles. On failure the staged files are deleted by rollback().
  Result<StagedOutputs> stage(CatalogCore& catalog);
  // Prepare: the PreparedRunContext of the staged outputs.
  std::shared_ptr<const PreparedRunContext> build_prepared(const StagedOutputs& staged) const;
  // Discards candidates, deletes temporary and staged files, runs the rollback actions in
  // reverse order. Idempotent.
  RollbackReport rollback();
  // The staged outputs were committed: rollback() becomes a no-op.
  void mark_committed() noexcept;

 private:
  struct FileCandidate {
    std::string node;
    std::string temp_path;
    bool published = false;
    std::uint64_t size = 0;
    std::uint64_t checksum = 0;
    std::uint64_t config_epoch = 0;
    // Published by Node::export_artifact() during a freeze.
    bool exported = false;
  };
  struct MemoryCandidate {
    std::string node;
    BufferView data;
    std::uint64_t checksum = 0;
    std::uint64_t config_epoch = 0;
    bool exported = false;
  };
  struct Rollback {
    std::string description;
    RollbackAction action;
  };

  const ArtifactDecl* find_artifact_decl(std::string_view name) const noexcept;
  Status writable_locked() const;
  Status prepare_only_locked() const;
  // `exported`: recorded with the freeze point (ArtifactInfo::freeze).
  ArtifactInfo base_info(const ArtifactDecl& decl, const std::string& node,
                         std::uint64_t config_epoch, bool exported) const;

  PhaseSetup setup_;
  std::atomic<CancelReason> cancel_{CancelReason::None};

  mutable std::mutex mutex_;
  bool closed_ = false;
  bool rolled_back_ = false;
  ContextValues values_;
  std::map<std::string, MemoryCandidate, std::less<>> memory_;
  std::map<std::string, FileCandidate, std::less<>> files_;
  // Final paths of staged files (deleted on rollback).
  std::vector<std::string> staged_files_;
  std::vector<Rollback> rollbacks_;
  // PreparedRunContext content.
  std::vector<std::string> devices_;
  std::map<std::string, std::map<std::string, ParamValue>, std::less<>> device_params_;
  std::map<PreparedSection, ContextValues> sections_;
  std::string output_location_;
  FreezeRecord freeze_;
  bool exporting_ = false;
};

struct PhaseAccess {
  static PhaseContext make(PhaseServices* services, std::string_view node,
                           std::uint64_t config_epoch = 0) noexcept {
    return {services, node, config_epoch};
  }
};

// File-name form of a phase ("prepare", "main", ...).
std::string phase_dir_name(PhaseKind phase);

}  // namespace fe::detail
