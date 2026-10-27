// ProcessContext and AsyncCompletion: the node-facing side of an activation.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "internal/input_group.h"
#include "internal/instance.h"
#include "internal/log_context.h"
#include "internal/phase_services.h"

namespace fe {
namespace {

const PacketRef* find_input(const detail::ActivationState& state, std::size_t port,
                            std::size_t index) noexcept {
  if (port >= state.inputs.size() || index >= state.inputs[port].size()) {
    return nullptr;
  }
  return &state.inputs[port][index];
}

std::size_t count_inputs(const detail::ActivationState& state, std::size_t port) noexcept {
  return port < state.inputs.size() ? state.inputs[port].size() : 0;
}

Status no_activation() {
  return failed_precondition_error("AsyncCompletion is empty (already completed or moved from)");
}

}  // namespace

// ---- ProcessContext ----

std::string_view ProcessContext::instance_id() const noexcept {
  return state_->instance->instance_id(state_->node);
}

const RuntimeHooks& ProcessContext::hooks() const noexcept {
  return state_->instance->hooks();
}

std::uint64_t ProcessContext::run_id() const noexcept {
  return state_->run_id;
}

DeviceBackend* ProcessContext::device_backend() const noexcept {
  return state_->instance->node_runtime(state_->node).device_backend.get();
}

DeviceQueue ProcessContext::device_queue() const noexcept {
  return state_->instance->node_runtime(state_->node).device_queue;
}

PhaseContext ProcessContext::phase() const noexcept {
  return detail::PhaseAccess::make(state_->instance->phase_services(), instance_id(),
                                   config_epoch());
}

void ProcessContext::log(LogLevel level, std::string_view message) const noexcept {
  LogRecord record;
  record.level = level;
  record.component = instance_id();
  record.message = message;
  detail::LogContext context = state_->instance->log_context(state_->node, state_->run_id);
  context.config_epoch = config_epoch();
  for (const std::vector<PacketRef>& port : state_->inputs) {
    if (!port.empty() && port.front() != nullptr) {
      context.packet = port.front().get();
      break;
    }
  }
  state_->instance->report(record, context);
}

const ConfigSnapshot& ProcessContext::config() const noexcept {
  static const ConfigSnapshot kEmpty;
  return state_->config != nullptr ? *state_->config : kEmpty;
}

std::uint64_t ProcessContext::config_epoch() const noexcept {
  return config().epoch;
}

const MatchInfo& ProcessContext::match() const noexcept {
  return state_->match;
}

bool ProcessContext::is_flush() const noexcept {
  return state_->kind == detail::ActivationKind::Flush;
}

bool ProcessContext::has_deadline() const noexcept {
  return state_->due_ns != detail::kNever;
}

std::int64_t ProcessContext::lateness_ns() const noexcept {
  return state_->lateness_ns;
}

bool ProcessContext::degraded() const noexcept {
  return state_->degraded;
}

std::size_t ProcessContext::input_count(std::size_t port) const noexcept {
  return count_inputs(*state_, port);
}

const Packet* ProcessContext::input(std::size_t port, std::size_t index) const noexcept {
  const PacketRef* ref = find_input(*state_, port, index);
  return ref != nullptr ? ref->get() : nullptr;
}

PacketRef ProcessContext::input_ref(std::size_t port, std::size_t index) const {
  const PacketRef* ref = find_input(*state_, port, index);
  return ref != nullptr ? *ref : PacketRef();
}

Status ProcessContext::emit(std::size_t port, Packet packet) {
  return state_->instance->emit(*state_, port, std::move(packet));
}

Status ProcessContext::emit(std::size_t port, const PacketRef& packet) {
  return state_->instance->emit(*state_, port, packet);
}

bool ProcessContext::cancelled() const noexcept {
  return state_->instance->cancelled();
}

void ProcessContext::source_done() noexcept {
  state_->instance->source_done(*state_);
}

Status ProcessContext::report_position(const SourcePosition& position) {
  return state_->instance->report_position(*state_, position);
}

AsyncCompletion ProcessContext::defer() {
  return state_->instance->defer(*state_);
}

// ---- AsyncCompletion ----

AsyncCompletion::AsyncCompletion() noexcept = default;

AsyncCompletion::AsyncCompletion(std::shared_ptr<detail::ActivationState> state) noexcept
    : state_(std::move(state)) {}

AsyncCompletion::AsyncCompletion(AsyncCompletion&& other) noexcept = default;

AsyncCompletion& AsyncCompletion::operator=(AsyncCompletion&& other) noexcept {
  if (this != &other) {
    abandon();
    state_ = std::move(other.state_);
  }
  return *this;
}

AsyncCompletion::~AsyncCompletion() {
  abandon();
}

void AsyncCompletion::abandon() noexcept {
  if (state_ != nullptr) {
    const std::shared_ptr<detail::ActivationState> state = std::move(state_);
    state_.reset();
    state->instance->abandon(*state);
  }
}

const MatchInfo& AsyncCompletion::match() const noexcept {
  static const MatchInfo kNone;
  return state_ != nullptr ? state_->match : kNone;
}

std::size_t AsyncCompletion::input_count(std::size_t port) const noexcept {
  return state_ != nullptr ? count_inputs(*state_, port) : 0;
}

const Packet* AsyncCompletion::input(std::size_t port, std::size_t index) const noexcept {
  const PacketRef* ref = state_ != nullptr ? find_input(*state_, port, index) : nullptr;
  return ref != nullptr ? ref->get() : nullptr;
}

PacketRef AsyncCompletion::input_ref(std::size_t port, std::size_t index) const {
  const PacketRef* ref = state_ != nullptr ? find_input(*state_, port, index) : nullptr;
  return ref != nullptr ? *ref : PacketRef();
}

Status AsyncCompletion::emit(std::size_t port, Packet packet) {
  if (state_ == nullptr) {
    return no_activation();
  }
  return state_->instance->emit(*state_, port, std::move(packet));
}

Status AsyncCompletion::emit(std::size_t port, const PacketRef& packet) {
  if (state_ == nullptr) {
    return no_activation();
  }
  return state_->instance->emit(*state_, port, packet);
}

bool AsyncCompletion::cancelled() const noexcept {
  return state_ == nullptr || state_->instance->cancelled() ||
         state_->engine_finished.load(std::memory_order_acquire);
}

bool AsyncCompletion::complete(Status status) noexcept {
  if (state_ == nullptr) {
    return false;
  }
  const std::shared_ptr<detail::ActivationState> state = std::move(state_);
  state_.reset();
  return state->instance->complete(*state, std::move(status));
}

}  // namespace fe
