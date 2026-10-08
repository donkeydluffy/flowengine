// Typed node parameters, the override chain and runtime config transactions (PRD §13,
// FR-CONFIG-001..003, 010..012, 020..024).
//
// Parameter Schema (FR-CONFIG-002). A node type declares its parameters in
// NodeDescriptor::params: stable ID (FR-NODE-002), type, range, unit, default, enum values,
// help, sensitivity, update mode (Hot/Warm/Cold) and category (PRD §13.2). Values are
// checked against the schema, then by the type's semantic validator
// (NodeDescriptor::validate_params, FR-CONFIG-003) on the complete resolved set.
//
// Override chain (§13.5). The value a node instance sees is the last one set along
//   NodeType default  ParamSpec::default_value
//   Graph Revision    NodeOptions::config
//   Deployment        InstanceOptions::deployment / RunRequest::deployment
//   Run Config        InstanceOptions::run_config / RunRequest::run_config
//   Runtime           committed config transactions (GraphInstance::commit_config)
// A parameter without a default must be set by some layer. Sensitive parameters take a
// SecretRef in every layer, never a plain value: the reference is resolved through
// EngineOptions::secret_resolver only when the node's configuration is built, so secrets
// never appear in layers, provenance, audit records or logs (only "secret:<name>").
//
// Config Epoch (FR-CONFIG-022). Every graph instance has a Config Epoch, 1 after
// instantiation (or the checkpoint's epoch after a restore), incremented by every
// committed transaction. The engine stamps PacketHeader::config_epoch on packets nodes
// emit whose epoch is unset (0) with the epoch of the configuration the emitting
// activation uses, and records it in progress (RunProgress::config_epoch), artifacts
// (ArtifactInfo::config_epoch) and checkpoints. A packet forwarded unchanged keeps the
// epoch it was created with. Sources are the exception: they stamp the epoch they switched
// to, which may change within an activation (Immediate, NextWatermark and Timestamp switch
// at a packet), while their ProcessContext::config() stays the one of the activation's
// dispatch; a source that reads Hot values itself should use NextPacket or a barrier.
// Packets entering through graph inputs always get the instance's epoch.
//
// Transactions (FR-CONFIG-020/021). GraphInstance::commit_config() runs, under one
// transaction lock per instance:
//   1. Validate   the expected epoch must equal the current one (else EpochConflict);
//                 every node and parameter exists, values pass the schema and the semantic
//                 validator; a Cold parameter makes the whole transaction fail with
//                 RequiresNewGraphRevision (FR-CONFIG-012).
//   2. Prepare    Node::prepare_update() on every patched node (in graph order); one
//                 refusal aborts the transaction: the nodes prepared so far get
//                 abort_update() and nothing changes.
//   3. Barrier    Hot: the effect boundary is set up (a barrier is injected for
//                 NextFrameBarrier). Warm: the whole graph is drained and paused.
//   4. Commit     the new epoch is assigned; it cannot fail any more. Warm: every patched
//                 node gets apply_update() then warmup(), and the run resumes.
// A transaction changes the epoch of every node of the instance (unpatched nodes keep
// their values), so the epoch is graph-wide.
//
// Effect boundaries (FR-CONFIG-010/023), for Hot transactions while a run is active (with
// no active run every boundary takes effect at once). Each node switches to the new
// configuration (values and epoch) at a defined point; activations already dispatched
// keep the configuration they started with:
//   Immediate         every node switches at commit, so packets already in flight (queued,
//                     not yet dispatched) are processed with the new values. Only
//                     parameters declaring ParamSpec::immediate_safe may use it.
//   NextPacket        sources switch at their next activation; every other node switches
//                     at the first bundle carrying a packet of the new epoch. Packets
//                     emitted before the commit are processed with the old values
//                     everywhere (per-packet consistency, no alignment between inputs).
//   NextFrameBarrier  a barrier is injected (GraphInstance::inject_barrier): sources switch
//                     where it is inserted, every other node once it aligned the barrier
//                     (after processing everything before it): a consistent cut, so no
//                     node ever mixes old- and new-epoch input. Uses one pending barrier
//                     slot (RunOptions::max_pending_barriers).
//   NextWatermark     sources switch right after the next watermark they emit; other
//                     nodes as for NextPacket.
//   NamedBarrier      as NextFrameBarrier, at the next barrier injected with
//                     ConfigTransaction::barrier_name.
//   Timestamp         sources switch at the first packet (data or watermark) whose event
//                     time is >= ConfigTransaction::timestamp_ns; other nodes as for
//                     NextPacket.
// A node that has not switched when the run ends (a source that finished first, an
// aborted barrier) switches when the run ends. GraphInstance::wait_config() waits until
// every node switched.
//
// Joins: Input Groups with EpochRule::SameConfigEpoch (the default, also of the implicit
// group) never bundle packets of different epochs (FR-MATCH-022). With the per-packet
// boundaries (Immediate, NextPacket, NextWatermark, Timestamp) the inputs of a join may
// switch at different packets, and such mixed pairs are resolved as EpochChange by the
// group's missing policy (dropped under Wait): use NextFrameBarrier for graphs that join
// streams. A group with EpochRule::Ignore may bundle epochs; its activation then runs with
// the newest epoch of the bundle.
//
// Warm transactions ignore the boundary: the whole graph is drained, then paused (pause
// stops all dispatch, so nothing could drain under it: Drain -> Pause -> Apply -> Warmup ->
// Resume, FR-CONFIG-011), and the run continues in the mode it had (Running, Paused or
// Drained). A run that ends meanwhile is waited for until its nodes stopped; it does not
// stop them while nodes apply. Operations (Node::invoke) are not paused.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <variant>
#include <vector>

#include "flowengine/status.h"

namespace fe {

enum class ParamType : std::uint8_t {
  Bool = 0,
  Int = 1,
  // Accepts integer values too (converted).
  Double = 2,
  String = 3,
  // A string among ParamSpec::enum_values.
  Enum = 4,
  IntArray = 5,
  DoubleArray = 6,
  StringArray = 7,
};

std::string_view param_type_name(ParamType type) noexcept;

// How a parameter may change at run time (FR-CONFIG-010..012).
enum class UpdateMode : std::uint8_t {
  // Without pausing, at the transaction's effect boundary.
  Hot = 0,
  // The whole graph instance is drained and paused, the nodes apply it and warm up.
  Warm = 1,
  // Needs a new Graph Revision (commit_config fails with RequiresNewGraphRevision).
  Cold = 2,
};

std::string_view update_mode_name(UpdateMode mode) noexcept;

// What a parameter configures (PRD §13.2, FR-CONFIG-001). Operations and per-packet data
// are not parameters: declare an operation (NodeDescriptor::operations) for one-shot
// commands and use packets or side inputs for per-frame data.
enum class ParamCategory : std::uint8_t {
  // Engine-wide settings carried by a node type (Cold).
  Engine = 0,
  // Node construction: implementation, execution style, port layout (Cold).
  NodeConstruction = 1,
  // Initialization: models, calibration, caches, initial state source.
  Initialization = 2,
  // Endpoints, paths and resources of a deployment.
  Deployment = 3,
  // Per run: scan id, device, workpiece, output directory.
  Run = 4,
  // Runtime tuning changed by config transactions: exposure, thresholds, tolerances.
  Runtime = 5,
};

std::string_view param_category_name(ParamCategory category) noexcept;

// Reference to a secret, resolved by EngineOptions::secret_resolver; the only value a
// sensitive parameter accepts in the override chain.
struct SecretRef {
  // Non-empty.
  std::string name;

  friend bool operator==(const SecretRef& a, const SecretRef& b) noexcept {
    return a.name == b.name;
  }
  friend bool operator!=(const SecretRef& a, const SecretRef& b) noexcept { return !(a == b); }
};

// A parameter value.
using ParamValue = std::variant<bool, std::int64_t, double, std::string, std::vector<std::int64_t>,
                                std::vector<double>, std::vector<std::string>, SecretRef>;

// Display form: "true", "42", "0.5", "\"text\"", "[1, 2]", "secret:<name>". A SecretRef is
// shown by name only.
std::string param_value_to_string(const ParamValue& value);

// Parameter values by parameter ID, in ID order.
class ParamSet {
 public:
  // Sets (or replaces) `id`; returns *this for chaining.
  ParamSet& set(std::string id, ParamValue value);
  // nullptr if absent.
  const ParamValue* find(std::string_view id) const noexcept;
  // nullptr if absent or of another type.
  template <typename T>
  const T* get(std::string_view id) const noexcept {
    const ParamValue* value = find(id);
    return value != nullptr ? std::get_if<T>(value) : nullptr;
  }
  bool erase(std::string_view id) noexcept;
  bool contains(std::string_view id) const noexcept { return find(id) != nullptr; }
  std::size_t size() const noexcept { return values_.size(); }
  bool empty() const noexcept { return values_.empty(); }
  const std::map<std::string, ParamValue, std::less<>>& entries() const noexcept { return values_; }

  friend bool operator==(const ParamSet& a, const ParamSet& b) { return a.values_ == b.values_; }
  friend bool operator!=(const ParamSet& a, const ParamSet& b) { return !(a == b); }

 private:
  std::map<std::string, ParamValue, std::less<>> values_;
};

// One declared parameter (FR-CONFIG-002).
struct ParamSpec {
  // Stable ID: letters, digits, '_', '-' and '.'.
  std::string id;
  std::string display_name;
  ParamType type = ParamType::Double;
  // Type default; without one some layer must set the parameter. A sensitive parameter's
  // default can only be a SecretRef.
  std::optional<ParamValue> default_value;
  // Inclusive bounds of Int/Double values and of array elements.
  std::optional<double> min;
  std::optional<double> max;
  // Arrays: maximum number of elements (0 = unbounded).
  std::size_t max_items = 0;
  std::string unit;
  // Enum: the allowed values (non-empty, unique).
  std::vector<std::string> enum_values;
  std::string help;
  // A secret (password, token): set through SecretRef only, redacted everywhere.
  bool sensitive = false;
  UpdateMode update_mode = UpdateMode::Cold;
  // Engine and NodeConstruction parameters must be Cold.
  ParamCategory category = ParamCategory::Runtime;
  // Hot parameters that may use EffectBoundary::Immediate (in-flight packets may be
  // processed with the new value, e.g. a log level or a preview rate).
  bool immediate_safe = false;
};

// Checks a parameter schema: valid unique IDs, defaults that pass check_param(), ranges
// with min <= max, enum values for Enum (only), Cold for Engine/NodeConstruction
// parameters, immediate_safe only on Hot parameters, no plain default for a sensitive one.
Status validate_param_specs(const std::vector<ParamSpec>& specs);

// Checks `value` against `spec`: the type (an integer is accepted for Double), range,
// enum membership and array bound; a sensitive parameter accepts only a SecretRef and a
// non-sensitive one never does. InvalidArgument / OutOfRange name the parameter.
Status check_param(const ParamSpec& spec, const ParamValue& value);

// The values a node instance's configuration starts from, before runtime transactions: for
// every declared parameter the value of the highest of `run`, `deployment` and `graph` that
// sets it, else its default (the override chain above); integers of Double parameters are
// converted and SecretRefs are kept unresolved. InvalidArgument names a parameter no layer
// sets. The values are not checked (see check_param()).
Result<ParamSet> effective_params(const std::vector<ParamSpec>& specs, const ParamSet& graph,
                                  const ParamSet& deployment, const ParamSet& run);

// Cross-field and resource checks of a node type on its complete, resolved parameter set
// (FR-CONFIG-003); secrets are resolved. Called after the schema checks when an instance
// is created (Engine::instantiate) and in every transaction.
using ParamValidator = std::function<Status(const ParamSet& values)>;

// Resolves a SecretRef name to the secret (FR-CONFIG §13.5). NotFound for unknown names.
using SecretResolver = std::function<Result<std::string>(std::string_view name)>;

// Parameter values per node ID.
using ConfigOverlay = std::map<std::string, ParamSet, std::less<>>;

// Deployment-level overrides (a simple overlay in milestone A).
struct DeploymentProfile {
  std::string name;
  ConfigOverlay params;
};

// Layers of the override chain, lowest first (§13.5).
enum class ParamLayer : std::uint8_t {
  TypeDefault = 0,
  Graph = 1,
  Deployment = 2,
  Run = 3,
  Runtime = 4,
};

std::string_view param_layer_name(ParamLayer layer) noexcept;

// Where a parameter's value comes from (FR-CONFIG-024). Sensitive values are SecretRefs.
struct ParamProvenance {
  std::string param;
  ParamType type = ParamType::Double;
  UpdateMode update_mode = UpdateMode::Cold;
  ParamCategory category = ParamCategory::Runtime;
  bool sensitive = false;
  std::string unit;
  // The value in effect at the node's applied epoch (a sensitive one as its reference), and
  // the layer that sets it in the committed configuration (a Hot change not applied yet
  // already shows its layer).
  std::optional<ParamValue> current;
  ParamLayer source = ParamLayer::TypeDefault;
  // The value of each layer that sets it.
  std::optional<ParamValue> default_value;
  std::optional<ParamValue> graph_value;
  std::optional<ParamValue> deployment_value;
  std::optional<ParamValue> run_value;
  std::optional<ParamValue> runtime_value;
  // The node's applied Config Epoch, and the epoch of the transaction that last set the
  // runtime value (0 = never set at runtime).
  std::uint64_t applied_epoch = 0;
  std::uint64_t runtime_epoch = 0;
};

// The configuration a node instance runs with: values with secrets resolved, and the
// epoch they belong to.
struct ConfigSnapshot {
  std::uint64_t epoch = 0;
  ParamSet values;
};

// Where a Hot transaction takes effect (see the header comment).
enum class EffectBoundary : std::uint8_t {
  Immediate = 0,
  NextPacket = 1,
  NextFrameBarrier = 2,
  NextWatermark = 3,
  NamedBarrier = 4,
  Timestamp = 5,
};

std::string_view effect_boundary_name(EffectBoundary boundary) noexcept;

// A multi-node runtime config change (FR-CONFIG-020). Begin = read config_epoch() and
// fill a transaction; commit = GraphInstance::commit_config(); abort = drop it (nothing is
// held on the engine side between the two).
struct ConfigTransaction {
  // The Config Epoch the change was computed against (FR-CONFIG-021).
  std::uint64_t expected_epoch = 0;
  // New runtime values per node ID.
  ConfigOverlay set;
  // Runtime values to remove per node ID (the lower layers apply again).
  std::map<std::string, std::vector<std::string>, std::less<>> reset;
  EffectBoundary boundary = EffectBoundary::NextFrameBarrier;
  // NamedBarrier: the name of the barrier to switch at (non-empty).
  std::string barrier_name;
  // Timestamp: event time from which the new values apply.
  std::int64_t timestamp_ns = 0;
  // Who commits it (recorded in the log).
  std::string caller;
  // Warm: bound on draining and pausing the run, in nanoseconds (0 = no limit). When it
  // expires the transaction aborts with DeadlineExceeded and the run resumes.
  std::int64_t warm_timeout_ns = 0;
};

// Result of a committed transaction.
struct ConfigCommit {
  // The new Config Epoch.
  std::uint64_t epoch = 0;
  // Hot or Warm (the strictest mode of the changed parameters).
  UpdateMode mode = UpdateMode::Hot;
  EffectBoundary boundary = EffectBoundary::NextFrameBarrier;
  // NextFrameBarrier: the barrier injected (0 when no run was active).
  std::uint64_t barrier_id = 0;
  // Every node already switched (no run active, Immediate, or Warm).
  bool applied = false;
  // The patched nodes, in graph order.
  std::vector<std::string> nodes;
};

// What Node::prepare_update / abort_update / apply_update receive.
struct ConfigUpdate {
  // The epoch the update commits as.
  std::uint64_t epoch = 0;
  UpdateMode mode = UpdateMode::Hot;
  EffectBoundary boundary = EffectBoundary::NextFrameBarrier;
  // The node's complete new values (secrets resolved) and the IDs that changed.
  ParamSet values;
  std::vector<std::string> changed;
};

}  // namespace fe
