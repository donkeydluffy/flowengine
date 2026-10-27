// Debug sessions of the Control API (flowengine/control/control.h "Debugging",
// flowengine/debug.h): one session per deployment or Run, every call but debug.status
// audited as Debug.
#include <algorithm>
#include <cctype>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "flowengine/control/control.h"
#include "flowengine/debug.h"
#include "flowengine/engine.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "control/control_core.h"

namespace fe::control {
namespace {

using detail::Deployment;
using detail::PlanRunEntry;

std::string text_lower(std::string_view text) {
  std::string out(text);
  std::transform(out.begin(), out.end(), out.begin(),
                 [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
  return out;
}

std::string target_name(const DebugTarget& target) {
  return target.deployment != 0 ? "deployment " + std::to_string(target.deployment)
                                : "run " + std::to_string(target.run);
}

// Where a target keeps its session.
struct Slot {
  std::shared_ptr<Deployment> deployment;
  std::shared_ptr<PlanRunEntry> run;
  std::mutex* mutex = nullptr;
  std::shared_ptr<DebugSession>* session = nullptr;
};

// The slot of `target` when `caller` holds `permission` on it (the deployment's graph or the
// Run's plan, ControlCore::deployment_for() / run_for()).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): action, then the target.
Result<Slot> find_slot(detail::ControlCore& core, const Principal& caller, Permission permission,
                       std::string_view action, const DebugTarget& target) {
  if ((target.deployment == 0) == (target.run == 0)) {
    return invalid_argument_error("a debug call names exactly one deployment or run");
  }
  Slot slot;
  if (target.deployment != 0) {
    FE_ASSIGN_OR_RETURN(slot.deployment,
                        core.deployment_for(caller, permission, action, target.deployment));
    slot.mutex = &slot.deployment->mutex;
    slot.session = &slot.deployment->debug;
  } else {
    FE_ASSIGN_OR_RETURN(slot.run, core.run_for(caller, permission, action, target.run));
    slot.mutex = &slot.run->debug_mutex;
    slot.session = &slot.run->debug;
  }
  return slot;
}

// The open session of `target` (FailedPrecondition when none is open).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): action, then the target.
Result<std::shared_ptr<DebugSession>> session_of(detail::ControlCore& core, const Principal& caller,
                                                 std::string_view action,
                                                 const DebugTarget& target) {
  FE_ASSIGN_OR_RETURN(const Slot slot, find_slot(core, caller, Permission::Debug, action, target));
  std::shared_ptr<DebugSession> session;
  {
    const std::scoped_lock lock(*slot.mutex);
    if (slot.deployment != nullptr) {
      FE_RETURN_IF_ERROR(slot.deployment->check_live_locked());
    }
    session = *slot.session;
  }
  if (session == nullptr) {
    return failed_precondition_error("no debug session is open on " + target_name(target) +
                                     " (debug.open)");
  }
  return session;
}

DebugSessionInfo info_of(const DebugTarget& target, const DebugSession* session) {
  DebugSessionInfo info;
  info.target = target;
  if (session != nullptr) {
    info.open = true;
    info.intrusive = session->intrusive_allowed();
    info.tainted = session->tainted();
    info.breakpoints = session->breakpoints();
    info.stops = session->stops();
  }
  return info;
}

std::string describe(const BreakpointSpec& spec) {
  std::string text = std::string(breakpoint_kind_name(spec.kind));
  text += spec.node.empty() ? "" : " node " + spec.node;
  text += spec.edge.empty() ? "" : " edge " + spec.edge;
  text += spec.packet_id == 0 ? "" : " packet " + std::to_string(spec.packet_id);
  text += spec.phase.has_value() ? " phase " + std::string(phase_kind_name(*spec.phase)) : "";
  text += spec.condition.empty() ? "" : " if " + spec.condition;
  return text;
}

void redact_view(const ControlPlane& plane, PacketView& view) {
  for (auto& entry : view.metadata) {
    if (auto* text = std::get_if<std::string>(&entry.second)) {
      *text = plane.redact(*text);
    }
  }
  for (PayloadPreview& payload : view.payloads) {
    payload.bytes = plane.redact(payload.bytes);
  }
}

void redact_inspection(const ControlPlane& plane, Inspection& inspection) {
  if (inspection.packet.has_value()) {
    redact_view(plane, *inspection.packet);
  }
  for (auto& port : inspection.bundle) {
    for (PacketView& view : port) {
      redact_view(plane, view);
    }
  }
  for (PacketView& view : inspection.outputs) {
    redact_view(plane, view);
  }
  for (MatcherCandidate& candidate : inspection.candidates) {
    redact_view(plane, candidate.packet);
  }
  for (EdgeInspection& edge : inspection.inputs) {
    for (PacketView& view : edge.head) {
      redact_view(plane, view);
    }
  }
}

std::string describe(const InterventionRequest& request) {
  std::string text =
      std::string(intervention_kind_name(request.kind)) + " at " +
      (request.stop == 0 ? "the oldest stop" : "stop " + std::to_string(request.stop));
  if (request.kind == InterventionKind::Inject) {
    text += " into edge " + request.edge;
  }
  if (request.kind == InterventionKind::Inject || request.kind == InterventionKind::Replace) {
    text += "; packet " + std::to_string(request.packet.header().packet_id) + ", " +
            std::to_string(request.packet.payload_count()) + " payloads";
  }
  return text;
}

Status intervene(DebugSession& session, const InterventionRequest& request) {
  switch (request.kind) {
    case InterventionKind::Inject:
      return session.inject(request.stop, request.edge, request.packet);
    case InterventionKind::Replace:
      return session.replace(request.stop, request.packet);
    case InterventionKind::Drop:
      return session.drop(request.stop);
    case InterventionKind::Duplicate:
      return session.duplicate(request.stop);
  }
  return invalid_argument_error("unknown intervention");
}

}  // namespace

std::string_view intervention_kind_name(InterventionKind kind) noexcept {
  switch (kind) {
    case InterventionKind::Inject:
      return "Inject";
    case InterventionKind::Replace:
      return "Replace";
    case InterventionKind::Drop:
      return "Drop";
    case InterventionKind::Duplicate:
      return "Duplicate";
  }
  return "Unknown";
}

Result<DebugSessionInfo> ControlPlane::debug_open(const Principal& caller,
                                                  const DebugTarget& target) {
  constexpr std::string_view kAction = "debug.open";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, kAction));
  Result<Slot> slot = find_slot(*core_, caller, Permission::Debug, kAction, target);
  Status status = slot.status();
  std::shared_ptr<DebugSession> session;
  if (slot.ok()) {
    const std::scoped_lock lock(*slot->mutex);
    if (slot->deployment != nullptr) {
      // Not on a deployment deleted meanwhile, nor one being cut over.
      status = slot->deployment->check_live_locked();
      if (status.ok() && slot->deployment->cutting_over) {
        status = failed_precondition_error("deployment " + std::to_string(target.deployment) +
                                           " is being cut over");
      }
    }
    if (status.ok() && *slot->session == nullptr) {
      Result<std::unique_ptr<DebugSession>> opened =
          slot->deployment != nullptr ? slot->deployment->instance->open_debug_session()
                                      : slot->run->run->open_debug_session();
      if (opened.ok()) {
        *slot->session = std::move(opened).value();
      } else {
        status = opened.status();
      }
    }
    session = *slot->session;
  }
  const bool safe = session != nullptr && !session->intrusive_allowed();
  (void)core_->audit(caller, AuditClass::Debug, kAction, target_name(target), status,
                     safe ? "safe mode: read-only" : "");
  FE_RETURN_IF_ERROR(status);
  return info_of(target, session.get());
}

Status ControlPlane::debug_close(const Principal& caller, const DebugTarget& target) {
  constexpr std::string_view kAction = "debug.close";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, kAction));
  Result<Slot> slot = find_slot(*core_, caller, Permission::Debug, kAction, target);
  Status status = slot.status();
  std::shared_ptr<DebugSession> closed;
  if (slot.ok()) {
    const std::scoped_lock lock(*slot->mutex);
    closed = std::move(*slot->session);
    slot->session->reset();
  }
  if (status.ok() && closed == nullptr) {
    status = failed_precondition_error("no debug session is open on " + target_name(target));
  }
  if (closed != nullptr) {
    closed->close();  // now, even while another call (debug.wait) still holds it
  }
  return core_->audit(caller, AuditClass::Debug, kAction, target_name(target), status);
}

Result<DebugSessionInfo> ControlPlane::debug_status(const Principal& caller,
                                                    const DebugTarget& target) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "debug.status"));
  FE_ASSIGN_OR_RETURN(const Slot slot,
                      find_slot(*core_, caller, Permission::Read, "debug.status", target));
  std::shared_ptr<DebugSession> session;
  {
    const std::scoped_lock lock(*slot.mutex);
    session = *slot.session;
  }
  return info_of(target, session.get());
}

Result<std::uint64_t> ControlPlane::debug_add_breakpoint(const Principal& caller,
                                                         const DebugTarget& target,
                                                         const BreakpointSpec& spec) {
  constexpr std::string_view kAction = "debug.break";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, kAction));
  Result<std::shared_ptr<DebugSession>> session = session_of(*core_, caller, kAction, target);
  Result<std::uint64_t> id =
      session.ok() ? (*session)->add_breakpoint(spec) : Result<std::uint64_t>(session.status());
  (void)core_->audit(caller, AuditClass::Debug, kAction, target_name(target), id.status(),
                     describe(spec) + (id.ok() ? "; breakpoint " + std::to_string(*id) : ""));
  return id;
}

Status ControlPlane::debug_remove_breakpoint(const Principal& caller, const DebugTarget& target,
                                             std::uint64_t id) {
  constexpr std::string_view kAction = "debug.unbreak";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, kAction));
  Result<std::shared_ptr<DebugSession>> session = session_of(*core_, caller, kAction, target);
  const Status status = session.ok() ? (*session)->remove_breakpoint(id) : session.status();
  return core_->audit(caller, AuditClass::Debug, kAction, target_name(target), status,
                      "breakpoint " + std::to_string(id));
}

Status ControlPlane::debug_resume(const Principal& caller, const DebugTarget& target,
                                  std::uint64_t stop) {
  constexpr std::string_view kAction = "debug.resume";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, kAction));
  Result<std::shared_ptr<DebugSession>> session = session_of(*core_, caller, kAction, target);
  const Status status = session.ok() ? (*session)->resume(stop) : session.status();
  return core_->audit(caller, AuditClass::Debug, kAction, target_name(target), status,
                      stop == 0 ? "every stop" : "stop " + std::to_string(stop));
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): target, kind, then the stop.
Status ControlPlane::debug_step(const Principal& caller, const DebugTarget& target, StepKind kind,
                                std::uint64_t stop) {
  constexpr std::string_view kAction = "debug.step";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, kAction));
  Result<std::shared_ptr<DebugSession>> session = session_of(*core_, caller, kAction, target);
  const Status status = session.ok() ? (*session)->step(kind, stop) : session.status();
  return core_->audit(
      caller, AuditClass::Debug, kAction, target_name(target), status,
      std::string(step_kind_name(kind)) + (stop == 0 ? "" : " from stop " + std::to_string(stop)));
}

Result<Inspection> ControlPlane::debug_inspect(const Principal& caller, const DebugTarget& target,
                                               std::uint64_t stop, const std::string& node,
                                               const PreviewOptions& options) {
  constexpr std::string_view kAction = "debug.inspect";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, kAction));
  Result<std::shared_ptr<DebugSession>> session = session_of(*core_, caller, kAction, target);
  Result<Inspection> inspection = session.status();
  if (session.ok()) {
    inspection = !node.empty() ? (*session)->inspect_node(node, options)
                               : (*session)->inspect(stop, options);
  }
  std::string what = "node " + node;
  if (node.empty()) {
    what = stop == 0 ? "oldest stop" : "stop " + std::to_string(stop);
  }
  (void)core_->audit(caller, AuditClass::Debug, kAction, target_name(target), inspection.status(),
                     what);
  FE_RETURN_IF_ERROR(inspection.status());
  redact_inspection(*this, *inspection);
  return inspection;
}

Status ControlPlane::debug_intervene(const Principal& caller, const DebugTarget& target,
                                     const InterventionRequest& request) {
  const std::string action = "debug." + text_lower(intervention_kind_name(request.kind));
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, action));
  Result<std::shared_ptr<DebugSession>> session = session_of(*core_, caller, action, target);
  const Status status = session.ok() ? intervene(**session, request) : session.status();
  return core_->audit(caller, AuditClass::Debug, action, target_name(target), status,
                      describe(request));
}

Result<std::optional<DebugStop>> ControlPlane::debug_wait(const Principal& caller,
                                                          const DebugTarget& target,
                                                          std::int64_t timeout_ns) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, "debug.wait"));
  if (timeout_ns < 0 || timeout_ns > kMaxDebugWaitNs) {
    return invalid_argument_error("debug.wait: the timeout must be in [0, " +
                                  std::to_string(kMaxDebugWaitNs) + "] nanoseconds");
  }
  FE_ASSIGN_OR_RETURN(const std::shared_ptr<DebugSession> session,
                      session_of(*core_, caller, "debug.wait", target));
  Result<DebugStop> stop = session->wait_stop(timeout_ns);
  if (!stop.ok()) {
    if (stop.status().code() == StatusCode::DeadlineExceeded) {
      return std::optional<DebugStop>();
    }
    return stop.status();
  }
  return std::optional<DebugStop>(std::move(stop).value());
}

}  // namespace fe::control
