// What a node sees of the Run Plan phase it executes in (PRD §7): bound inputs, the
// committed PreparedRunContext, and the phase's outputs (context values, artifacts,
// rollback actions). Obtained from ProcessContext::phase() and LifecycleContext::phase();
// outside of a Run (a graph instantiated directly) the context is invalid and every
// operation fails with FailedPrecondition.
#pragma once

#include <cstdint>
#include <functional>
#include <map>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

namespace fe {

// Type of a Run Context value (the alternatives of MetadataValue).
enum class ValueType : std::uint8_t {
  Bool = 0,
  Int = 1,
  Double = 2,
  String = 3,
};

std::string_view value_type_name(ValueType type) noexcept;
ValueType value_type_of(const MetadataValue& value) noexcept;

// Small structured values keyed by name (FR-PREP-002 "Run Context").
using ContextValues = std::map<std::string, MetadataValue, std::less<>>;

// Immutable result of a committed Prepare phase (FR-PREP-001). Domain-specific content is
// kept as typed key/values; Prepare nodes fill it through the PhaseContext setters.
struct PreparedRunContext {
  std::uint64_t run_id = 0;
  std::uint64_t plan_revision = 0;
  // Device inventory, in the order added. With PhaseOptions::device_template on Main, it is
  // the device list the template is expanded with (FR-PREP-005).
  std::vector<std::string> devices;
  // Item parameters given with PhaseContext::add_device(), by device (devices added without
  // parameters are absent).
  std::map<std::string, std::map<std::string, ParamValue>, std::less<>> device_params;
  ContextValues resource_bindings;
  ContextValues resolved_params;
  ContextValues clock_mapping;
  std::string output_location;
  // Prepare report (checks done, measured values, warnings, ...).
  ContextValues report;
  // The context values Prepare declared and produced (PhaseOptions::values).
  ContextValues values;
  // The artifacts Prepare committed (e.g. calibration), by declared name.
  std::map<std::string, Artifact, std::less<>> artifacts;
};

// Sections of the PreparedRunContext set with PhaseContext::set_prepared().
enum class PreparedSection : std::uint8_t {
  ResourceBindings = 0,
  ResolvedParams = 1,
  ClockMapping = 2,
  Report = 3,
};

namespace detail {
class PhaseServices;
struct PhaseAccess;
}  // namespace detail

// Rollback (compensation) action registered by a node. It runs when its phase attempt
// fails or is canceled, after the attempt's nodes were destroyed: it must not refer to
// the node object, only to state it shares (captured by value).
using RollbackAction = std::function<Status()>;

// Handle to the phase services of the node's current phase attempt. Cheap to copy; valid
// while the phase's graph instance exists. Thread-safe.
class PhaseContext {
 public:
  PhaseContext() noexcept = default;

  // False outside of a Run.
  bool valid() const noexcept { return services_ != nullptr; }

  // Run ID of the Run (not the graph run id of ProcessContext::run_id()).
  std::uint64_t run_id() const noexcept;
  PhaseKind phase() const noexcept;
  // 1 for the first attempt, increasing with retries.
  std::uint32_t attempt() const noexcept;
  // True once the phase attempt is canceled (Run::cancel(), phase timeout, engine shutdown).
  bool cancelled() const noexcept;
  // The Cleanup phase: the root cause of the run's failure, or Cancelled when the run was
  // canceled; OK otherwise (and in other phases).
  Status failure() const;

  // ---- Inputs bound by PhaseBinding (FR-BIND-001) ----

  // Value bound under `name`; nullptr when absent (optional binding without a value).
  const MetadataValue* input_value(std::string_view name) const noexcept;
  // Artifact bound under `name`; invalid when absent.
  Artifact input_artifact(std::string_view name) const;
  // Finalize and Cleanup: the point and State Snapshot (FreezePoint::snapshot_location, in the
  // engine's state store) of Main's committed freeze, also in a rerun of the phase
  // (flowengine/run_plan.h "Rerunning a phase"); nullptr when Main did not freeze. The Run
  // holds the snapshot until it ends: Engine::release_snapshot() waits for it.
  const FreezePoint* input_snapshot() const noexcept;
  // The PreparedRunContext of the Run's Prepare phase; nullptr when the plan has no
  // Prepare phase, it was skipped, or this is the Prepare phase itself. A phase deployed by
  // Prepare's commit check sees it from Node::prepare() on (Node::configure() gets only
  // its NodeConfig), so resolved parameters are applied in prepare().
  const PreparedRunContext* prepared() const noexcept;

  // ---- Outputs (candidates until the phase commits) ----

  // Sets context value `key`, which the phase must declare (PhaseOptions::values) with the
  // value's type: NotFound for an undeclared key, InvalidArgument for a type mismatch.
  // Setting a key again replaces the value.
  Status set_value(std::string_view key, MetadataValue value);
  // Publishes declared memory artifact `name` with immutable content `data` (shared, not
  // copied). NotFound / InvalidArgument for an undeclared name or a declared storage other
  // than Memory; AlreadyExists when published already.
  Status publish_artifact(std::string_view name, BufferView data);
  // Declared file artifact `name`: returns the temporary path to write the content to
  // (its directory exists). Write and close the file, then publish_file_artifact(). The
  // temporary file is deleted if the attempt fails or the artifact is never published.
  Result<std::string> create_file_artifact(std::string_view name);
  // Publishes the file written to the path returned by create_file_artifact(name); it
  // should not change afterwards (size and checksum are registered from the content that
  // is committed). NotFound when create_file_artifact() was not called or the file is
  // missing.
  Status publish_file_artifact(std::string_view name);
  // Registers a compensation action for this attempt (FR-PREP-004); actions run in
  // reverse registration order when the attempt fails or is canceled, and are discarded
  // when it commits.
  Status register_rollback(std::string description, RollbackAction action);

  // ---- PreparedRunContext content (Prepare phase only, else FailedPrecondition) ----

  // Adds `device` to the device inventory. When the Main phase names a device template
  // (PhaseOptions::device_template), the inventory replaces the template's items: `device` is
  // an item key and `params` its item parameters (subgraph parameters of the template). The
  // list is checked when Prepare commits (flowengine/run_plan.h, "Device lists").
  Status add_device(std::string device, std::map<std::string, ParamValue> params = {});
  Status set_prepared(PreparedSection section, std::string_view key, MetadataValue value);
  Status set_output_location(std::string location);

 private:
  friend struct detail::PhaseAccess;
  PhaseContext(detail::PhaseServices* services, std::string_view node,
               std::uint64_t config_epoch) noexcept
      : services_(services), node_(node), config_epoch_(config_epoch) {}

  detail::PhaseServices* services_ = nullptr;
  std::string_view node_;
  // Recorded in published artifacts (ArtifactInfo::config_epoch).
  std::uint64_t config_epoch_ = 0;
};

}  // namespace fe
