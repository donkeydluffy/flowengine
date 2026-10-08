// Operations: typed one-shot commands of a node (PRD §9.4, FR-OP-001..003).
//
// Clearing a cache, forcing a key frame, starting a calibration or triggering an export are
// Operations, never "set a parameter to true and back" (FR-OP-001). A node type declares
// its operations (NodeDescriptor::operations) with a parameter schema, a permission tag,
// idempotency, a sync/async mode and a result type (FR-OP-002). Callers invoke them with
// GraphInstance::invoke_operation(); the engine checks the arguments and that the caller
// declares the permission (OperationRequest::permissions; callers are not authenticated in
// milestone A),
// calls Node::invoke(), and keeps an audit record of every invocation (caller, run, node,
// parameter digest, start/end time and result, FR-OP-003), also written to the log sink
// (component "operation").
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/hooks.h"
#include "flowengine/log.h"
#include "flowengine/status.h"

namespace fe {

enum class OperationMode : std::uint8_t {
  // invoke_operation() returns once the node finished.
  Sync = 0,
  // invoke_operation() returns a Running record at once; the node runs on an engine
  // thread and watch_operation() waits for the result.
  Async = 1,
};

std::string_view operation_mode_name(OperationMode mode) noexcept;

struct OperationDescriptor {
  // Stable ID (letters, digits, '_', '-' and '.'), unique within the node type.
  std::string id;
  std::string display_name;
  std::string help;
  // Arguments; every spec must pass validate_param_specs() (update modes do not apply).
  std::vector<ParamSpec> params;
  // Permission tag the caller must hold (OperationRequest::permissions); empty = none.
  std::string permission;
  // Running it twice has the same effect as once (safe to retry).
  bool idempotent = false;
  OperationMode mode = OperationMode::Sync;
  // What the result carries (e.g. "none", "point-count"); informational.
  std::string result_type;
};

struct OperationRequest {
  // Node instance ID and operation ID.
  std::string node;
  std::string operation;
  ParamSet args;
  // Who invokes it, for the audit record.
  std::string caller;
  // Permission tags the caller holds.
  std::vector<std::string> permissions;
  // A repeated non-empty key for the same node and operation returns the earlier
  // invocation's record instead of invoking again (AlreadyExists when the arguments
  // differ).
  std::string idempotency_key;
};

enum class OperationState : std::uint8_t {
  Running = 0,
  Succeeded = 1,
  Failed = 2,
};

std::string_view operation_state_name(OperationState state) noexcept;

// Audit record of one invocation (FR-OP-003).
struct OperationRecord {
  // Instance-unique, increasing.
  std::uint64_t id = 0;
  std::string caller;
  // Graph run active at the invocation (0 when none).
  std::uint64_t run_id = 0;
  std::string node;
  std::string operation;
  // 64-bit FNV-1a (hex) of the arguments, and a display summary; sensitive arguments
  // appear by SecretRef name only.
  std::string param_digest;
  std::string param_summary;
  std::string idempotency_key;
  // Wall clock (system_clock since the epoch), nanoseconds; ended_ns is 0 while Running.
  std::int64_t started_ns = 0;
  std::int64_t ended_ns = 0;
  OperationState state = OperationState::Running;
  // Why it failed (OK otherwise), and the result values the node set.
  Status status;
  ParamSet result;
};

namespace detail {
class OperationCall;
struct OperationAccess;
}  // namespace detail

// What Node::invoke() receives. Valid during the call only.
class OperationContext {
 public:
  OperationContext(const OperationContext&) = delete;
  OperationContext& operator=(const OperationContext&) = delete;
  OperationContext(OperationContext&&) = delete;
  OperationContext& operator=(OperationContext&&) = delete;
  ~OperationContext() = default;

  std::string_view instance_id() const noexcept;
  std::string_view operation() const noexcept;
  // Checked arguments with defaults applied and secrets resolved.
  const ParamSet& args() const noexcept;
  // The node's configuration in effect.
  const ConfigSnapshot& config() const noexcept;
  // Sets result value `id` (replaces).
  void set_result(std::string id, ParamValue value);
  void log(LogLevel level, std::string_view message) const noexcept;

 private:
  friend struct detail::OperationAccess;
  explicit OperationContext(detail::OperationCall* call) noexcept : call_(call) {}

  detail::OperationCall* call_;
};

}  // namespace fe
