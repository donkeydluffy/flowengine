// Operations of a graph instance: invocation, permission and argument checks, audit records
// (flowengine/operation.h, FR-OP-001..003).
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/event.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/operation.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/config_resolve.h"
#include "internal/event_bus.h"
#include "internal/instance.h"
#include "internal/log_context.h"

namespace fe {
namespace detail {
namespace {

std::int64_t wall_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

const OperationDescriptor* find_operation(const NodeDescriptor& descriptor, std::string_view id) {
  for (const OperationDescriptor& operation : descriptor.operations) {
    if (operation.id == id) {
      return &operation;
    }
  }
  return nullptr;
}

}  // namespace

Result<std::size_t> InstanceCore::find_invocable(const OperationRequest& request,
                                                 const OperationDescriptor*& spec) const {
  const std::string where = "graph '" + graph_.name() + "': node '" + request.node + "'";
  const auto it = std::find_if(nodes_.begin(), nodes_.end(), [&request](const auto& node) {
    return node->role == NodeRole::User && node->id == request.node;
  });
  if (it == nodes_.end()) {
    return not_found_error("graph '" + graph_.name() + "': no node '" + request.node + "'");
  }
  const NodeRuntime& node = **it;
  spec = find_operation(node.descriptor, request.operation);
  if (spec == nullptr) {
    return not_found_error(where + " (type " + node.descriptor.type_id + ") has no operation '" +
                           request.operation + "'");
  }
  if (!spec->permission.empty() && std::find(request.permissions.begin(), request.permissions.end(),
                                             spec->permission) == request.permissions.end()) {
    return Status(
        StatusCode::PermissionDenied,
        where + ": operation '" + spec->id + "' needs permission '" + spec->permission + "'");
  }
  return static_cast<std::size_t>(it - nodes_.begin());
}

Result<OperationRecord> InstanceCore::invoke_operation(const OperationRequest& request) {
  const OperationDescriptor* spec = nullptr;
  FE_ASSIGN_OR_RETURN(const std::size_t index, find_invocable(request, spec));
  const NodeRuntime& node = *nodes_[index];
  const std::string where = "graph '" + graph_.name() + "': node '" + request.node + "'";
  const std::string what = where + ": operation '" + spec->id + "'";
  FE_ASSIGN_OR_RETURN(ParamSet args, resolve_arguments(spec->params, request.args,
                                                       environment_.secret_resolver, what));

  auto call = std::make_shared<OperationCall>();
  call->instance_id = node.id;
  call->operation = spec->id;
  call->args = std::move(args);
  call->hooks = &environment_.hooks;
  std::uint64_t run_id = 0;
  {
    const std::scoped_lock lock(mutex_);
    call->config = node.config;
    run_id = run_active_ ? run_id_ : 0;
  }
  call->instance = this;
  call->node = index;
  call->run_id = run_id;

  OperationRecord record;
  const std::string dedupe_key = request.idempotency_key.empty()
                                     ? std::string()
                                     : node.id + "\n" + spec->id + "\n" + request.idempotency_key;
  {
    const std::scoped_lock lock(op_mutex_);
    if (ops_closed_) {
      return failed_precondition_error(where + ": the graph instance is being destroyed");
    }
    if (!dedupe_key.empty()) {
      const auto it = op_keys_.find(dedupe_key);
      if (it != op_keys_.end()) {
        const OperationRecord& earlier = op_records_[it->second];
        if (earlier.param_digest != param_digest(spec->params, request.args)) {
          return Status(StatusCode::AlreadyExists,
                        where + ": idempotency key '" + request.idempotency_key +
                            "' was used with other arguments (invocation " +
                            std::to_string(earlier.id) + ")");
        }
        return earlier;
      }
    }
    reap_operations_locked();
    record.id = ++next_operation_;
    record.caller = request.caller;
    record.run_id = run_id;
    record.node = node.id;
    record.operation = spec->id;
    record.param_digest = param_digest(spec->params, request.args);
    record.param_summary = param_summary(spec->params, request.args);
    record.idempotency_key = request.idempotency_key;
    record.started_ns = wall_ns();
    op_records_[record.id] = record;
    if (!dedupe_key.empty()) {
      op_keys_[dedupe_key] = record.id;
    }
  }
  {
    Event event;
    event.kind = EventKind::Operation;
    event.operation = record;
    log(LogLevel::Info, "operation",
        "#" + std::to_string(record.id) + " " + node.id + "." + spec->id + " invoked by '" +
            request.caller + "' run " + std::to_string(run_id) + " args{" + record.param_summary +
            "} digest " + record.param_digest,
        log_context(index, run_id), &event);
  }

  const std::uint64_t id = record.id;
  Node* target = node.node.get();
  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  auto run = [this, call, id, target, what] {
    OperationContext ctx = OperationAccess::context(call.get());
    const Status status = target->invoke(ctx);
    OperationRecord done;
    {
      const std::scoped_lock lock(op_mutex_);
      OperationRecord& entry = op_records_[id];
      entry.ended_ns = wall_ns();
      entry.state = status.ok() ? OperationState::Succeeded : OperationState::Failed;
      entry.status = status.ok() ? Status() : Status(status.code(), what + ": " + status.message());
      entry.result = call->result;
      done = entry;
    }
    op_cv_.notify_all();
    Event event;
    event.kind = EventKind::Operation;
    event.operation = done;
    event.error = done.status;
    log(status.ok() ? LogLevel::Info : LogLevel::Warn, "operation",
        "#" + std::to_string(id) + " " + done.node + "." + done.operation + " " +
            std::string(operation_state_name(done.state)) +
            (status.ok() ? std::string() : ": " + done.status.message()),
        log_context(call->node, call->run_id), &event);
    return done;
  };
  if (spec->mode == OperationMode::Sync) {
    return run();
  }
  const std::scoped_lock lock(op_mutex_);
  if (ops_closed_) {
    OperationRecord& entry = op_records_[id];
    entry.ended_ns = wall_ns();
    entry.state = OperationState::Failed;
    entry.status = failed_precondition_error(where + ": the graph instance is being destroyed");
    op_cv_.notify_all();
    Event event;
    event.kind = EventKind::Operation;
    event.severity = LogLevel::Warn;
    event.component = "operation";
    event.message = "#" + std::to_string(id) + " " + entry.node + "." + entry.operation +
                    " Failed: " + entry.status.message();
    event.operation = entry;
    event.error = entry.status;
    publish(std::move(event), log_context(index, run_id));
    return entry;
  }
  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  op_threads_.emplace_back(id, std::thread([this, run, id] {
                             (void)run();
                             const std::scoped_lock done(op_mutex_);
                             op_finished_.push_back(id);
                           }));
  return record;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): id, then timeout.
Result<OperationRecord> InstanceCore::watch_operation(std::uint64_t id, std::int64_t timeout_ns) {
  std::unique_lock lock(op_mutex_);
  if (op_records_.find(id) == op_records_.end()) {
    return not_found_error("graph '" + graph_.name() + "': no operation invocation " +
                           std::to_string(id));
  }
  const auto ended = [this, id] { return op_records_[id].state != OperationState::Running; };
  if (timeout_ns < 0) {
    op_cv_.wait(lock, ended);
  } else if (!op_cv_.wait_for(lock, std::chrono::nanoseconds(timeout_ns), ended)) {
    return Status(StatusCode::DeadlineExceeded, "graph '" + graph_.name() + "': operation " +
                                                    std::to_string(id) + " is still running");
  }
  return op_records_[id];
}

std::vector<OperationRecord> InstanceCore::operation_audit() const {
  const std::scoped_lock lock(op_mutex_);
  std::vector<OperationRecord> records;
  records.reserve(op_records_.size());
  for (const auto& entry : op_records_) {
    records.push_back(entry.second);
  }
  return records;
}

void InstanceCore::reap_operations_locked() {
  // Threads that reported completion only return: joining them does not block for long.
  for (const std::uint64_t id : op_finished_) {
    const auto it = std::find_if(op_threads_.begin(), op_threads_.end(),
                                 [id](const auto& entry) { return entry.first == id; });
    if (it != op_threads_.end()) {
      it->second.join();
      op_threads_.erase(it);
    }
  }
  op_finished_.clear();
}

void InstanceCore::join_operations() noexcept {
  std::vector<std::pair<std::uint64_t, std::thread>> threads;
  {
    const std::scoped_lock lock(op_mutex_);
    ops_closed_ = true;
    threads = std::move(op_threads_);
    op_finished_.clear();
  }
  for (auto& entry : threads) {
    entry.second.join();
  }
}

}  // namespace detail

std::string_view operation_mode_name(OperationMode mode) noexcept {
  switch (mode) {
    case OperationMode::Sync:
      return "Sync";
    case OperationMode::Async:
      return "Async";
  }
  return "Unknown";
}

std::string_view operation_state_name(OperationState state) noexcept {
  switch (state) {
    case OperationState::Running:
      return "Running";
    case OperationState::Succeeded:
      return "Succeeded";
    case OperationState::Failed:
      return "Failed";
  }
  return "Unknown";
}

std::string_view OperationContext::instance_id() const noexcept {
  return call_->instance_id;
}

std::string_view OperationContext::operation() const noexcept {
  return call_->operation;
}

const ParamSet& OperationContext::args() const noexcept {
  return call_->args;
}

const ConfigSnapshot& OperationContext::config() const noexcept {
  return *call_->config;
}

void OperationContext::set_result(std::string id, ParamValue value) {
  call_->result.set(std::move(id), std::move(value));
}

void OperationContext::log(LogLevel level, std::string_view message) const noexcept {
  LogRecord record;
  record.level = level;
  record.component = call_->instance_id;
  record.message = message;
  if (call_->instance == nullptr) {
    call_->hooks->log_sink_or_default().write(record);
    return;
  }
  detail::LogContext context = call_->instance->log_context(call_->node, call_->run_id);
  context.config_epoch = call_->config != nullptr ? call_->config->epoch : 0;
  call_->instance->report(record, context);
}

Status Node::invoke(OperationContext& ctx) {
  return {StatusCode::Unimplemented,
          "operation '" + std::string(ctx.operation()) + "' is not implemented"};
}

}  // namespace fe
