// The node adapter of a node type a host serves (a process plugin's or a remote peer's): an
// ordinary fe::Node whose calls are forwarded to the host (FR-PLUGIN-001), with the failure
// policy of flowengine/process_plugin.h applied when the host goes away.
#include "process_plugin/proxy_node.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/phase_context.h"
#include "flowengine/process_plugin.h"
#include "flowengine/source.h"
#include "flowengine/state.h"
#include "flowengine/status.h"
#include "flowengine/transport_metrics.h"

#include "internal/clock.h"
#include "internal/packet_codec.h"
#include "process_plugin/protocol.h"
#include "process_plugin/session.h"
#include "process_plugin/transport_stats.h"

namespace fe::process_plugin {
namespace {

using detail::ByteReader;
using detail::ByteWriter;

constexpr std::chrono::milliseconds kCancelPoll{50};

std::atomic<std::uint64_t> next_instance{1};  // NOLINT(*-avoid-non-const-global-variables)

using LogFn = std::function<void(LogLevel, std::string_view)>;

void put_config(ByteWriter& out, const ConfigSnapshot& config) {
  out.put(config.epoch);
  put_params(out, config.values);
}

// An artifact a host reads during an activation (D8): its handle and, for a file artifact,
// the open file. Closed when the host closes it or the call ends, however it ends.
struct ArtifactTransfer {
  Artifact artifact;
  std::ifstream file;
};
using ArtifactTransfers = std::map<std::uint32_t, ArtifactTransfer>;

// The artifact `handle` names in `catalog`, if the activation `ctx` may read it: the policy
// allows remote reads, and it belongs to the activation's Run or is shareable across Runs
// (what a binding of the Run could bind). Messages name no path.
Result<Artifact> readable_artifact(const ArtifactCatalog& catalog, std::string_view handle,
                                   const ProcessContext& ctx) {
  FE_ASSIGN_OR_RETURN(const ArtifactHandle parsed, parse_artifact_handle(handle));
  if (parsed.engine != catalog.engine_id()) {
    return not_found_error("artifact handle '" + std::string(handle) + "' names engine '" +
                           parsed.engine + "', not this engine ('" + catalog.engine_id() + "')");
  }
  FE_ASSIGN_OR_RETURN(Artifact artifact, catalog.find(parsed.id));
  const ArtifactInfo& info = artifact.info();
  const std::string what = "artifact " + std::to_string(info.id) + " ('" + info.name + "')";
  if (!info.policy.remote_readable) {
    return Status(StatusCode::PermissionDenied,
                  what + " may not be read outside the engine's process (remote_readable)");
  }
  const PhaseContext phase = ctx.phase();
  const std::uint64_t run = phase.valid() ? phase.run_id() : 0;
  if ((run == 0 || info.run_id != run) && !info.policy.shareable_across_runs) {
    return Status(StatusCode::PermissionDenied, what + " belongs to Run " +
                                                    std::to_string(info.run_id) +
                                                    " and is not shareable across Runs");
  }
  if (info.state != ArtifactState::Ok) {
    return failed_precondition_error(what + " is " + std::string(artifact_state_name(info.state)) +
                                     ": " + info.problem);
  }
  return artifact;
}

// What a call ended with: the host's reply, or `lost` when the host went away first.
struct Answer {
  Status status;
  bool lost = false;
  Incoming reply;
  std::size_t results = 0;

  ByteReader results_reader() const noexcept {
    return {reply.head.data() + results, reply.head.size() - results};
  }
};

class ProxyNode final : public Node, public TransportReporter {
 public:
  ProxyNode(std::shared_ptr<Plugin> plugin, const RemoteType* type) noexcept
      : plugin_(std::move(plugin)), type_(type), id_(next_instance.fetch_add(1)) {
    plugin_->instances().fetch_add(1);
  }
  ProxyNode(const ProxyNode&) = delete;
  ProxyNode& operator=(const ProxyNode&) = delete;
  ProxyNode(ProxyNode&&) = delete;
  ProxyNode& operator=(ProxyNode&&) = delete;

  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  ~ProxyNode() override {
    const std::shared_ptr<Connection> connection = plugin_->current();
    if (connection != nullptr && generation_.load() == connection->generation()) {
      Outgoing request = make(CallKind::Destroy);
      static_cast<void>(call(*connection, request, nullptr, plugin_log()));
    }
    plugin_->instances().fetch_sub(1);
  }

  Status configure(const NodeConfig& config) override {
    {
      const std::scoped_lock lock(remote_mutex_);
      config_ = config;
    }
    Outgoing request = make(CallKind::Configure);
    put_configure(request.head, config);
    FE_RETURN_IF_ERROR(lifecycle(request, true, plugin_log()));
    const std::scoped_lock lock(remote_mutex_);
    configured_ = true;
    return {};
  }

  Status prepare(LifecycleContext& ctx) override {
    remember(ctx);
    FE_RETURN_IF_ERROR(simple(CallKind::Prepare, ctx, true));
    const std::scoped_lock lock(remote_mutex_);
    prepared_ = true;
    return {};
  }

  Status initialize_state(InitializeStateContext& ctx) override {
    remember(ctx);
    {
      const std::scoped_lock lock(remote_mutex_);
      restoring_ = ctx.restoring();
      checkpoint_ = ctx.checkpoint_id();
      records_ = ctx.records();
    }
    Outgoing request = make(CallKind::InitializeState);
    put_config(request.head, ctx.config());
    put_bool(request.head, ctx.restoring());
    request.head.put(ctx.checkpoint_id());
    put_records(request.head, ctx.records());
    FE_RETURN_IF_ERROR(lifecycle(request, true, context_log(ctx)));
    const std::scoped_lock lock(remote_mutex_);
    initialized_ = true;
    return {};
  }

  Status warmup(LifecycleContext& ctx) override {
    remember(ctx);
    FE_RETURN_IF_ERROR(simple(CallKind::Warmup, ctx, true));
    const std::scoped_lock lock(remote_mutex_);
    warmed_ = true;
    return {};
  }

  Status start(LifecycleContext& ctx) override {
    remember(ctx);
    bypassed_.store(false);
    cancelled_at_.store(0);
    {
      const std::scoped_lock lock(remote_mutex_);
      // A new run: a host lost in the previous one may be restarted.
      started_ = false;
    }
    FE_RETURN_IF_ERROR(simple(CallKind::Start, ctx, true));
    const std::scoped_lock lock(remote_mutex_);
    started_ = true;
    return {};
  }

  TransportMetrics transport_metrics() const override { return plugin_->transport_metrics(); }

  Status process(ProcessContext& ctx) override { return activation(ctx, false); }
  Status flush(ProcessContext& ctx) override { return activation(ctx, true); }

  Status snapshot(SnapshotContext& ctx) override {
    Outgoing request = make(CallKind::Snapshot);
    put_config(request.head, ctx.config());
    request.head.put(ctx.checkpoint_id());
    request.head.put(ctx.barrier_id());
    FE_ASSIGN_OR_RETURN(const Answer answer, remote(request, nullptr, context_log(ctx)));
    FE_RETURN_IF_ERROR(answer.status);
    ByteReader in = answer.results_reader();
    StateRecords records;
    if (!get_records(in, records)) {
      return {StatusCode::DataLoss, plugin_->noun() + " sent malformed state records"};
    }
    for (const StateRecord& record : records) {
      FE_RETURN_IF_ERROR(ctx.write_state(record.name, record.data, record.stream_key));
    }
    return {};
  }

  Status prepare_freeze(FreezeContext& ctx) override {
    return simple(CallKind::PrepareFreeze, ctx, false);
  }

  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  void abort_freeze(FreezeContext& ctx) noexcept override {
    static_cast<void>(simple(CallKind::AbortFreeze, ctx, false));
  }

  Status prepare_update(const ConfigUpdate& update) override {
    Outgoing request = make(CallKind::PrepareUpdate);
    put_update(request.head, update);
    FE_ASSIGN_OR_RETURN(const Answer answer, remote(request, nullptr, plugin_log()));
    return answer.status;
  }

  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  void abort_update(const ConfigUpdate& update) noexcept override {
    Outgoing request = make(CallKind::AbortUpdate);
    put_update(request.head, update);
    static_cast<void>(remote(request, nullptr, plugin_log()));
  }

  Status apply_update(LifecycleContext& ctx, const ConfigUpdate& update) override {
    remember(ctx);
    Outgoing request = make(CallKind::ApplyUpdate);
    put_config(request.head, ctx.config());
    put_update(request.head, update);
    FE_ASSIGN_OR_RETURN(const Answer answer, remote(request, nullptr, context_log(ctx)));
    return answer.status;
  }

  Status invoke(OperationContext& ctx) override {
    Outgoing request = make(CallKind::Invoke);
    request.head.put_text(std::string(ctx.operation()));
    put_params(request.head, ctx.args());
    put_config(request.head, ctx.config());
    const LogFn log = [&ctx](LogLevel level, std::string_view message) { ctx.log(level, message); };
    FE_ASSIGN_OR_RETURN(const Answer answer, remote(request, nullptr, log));
    FE_RETURN_IF_ERROR(answer.status);
    ByteReader in = answer.results_reader();
    ParamSet result;
    if (!get_params(in, result)) {
      return {StatusCode::DataLoss, plugin_->noun() + " sent a malformed operation result"};
    }
    for (const auto& [id, value] : result.entries()) {
      ctx.set_result(id, value);
    }
    return {};
  }

  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  void on_cancel() noexcept override {
    // A call still running a grace period after this is ended by killing the host (a
    // process, unlike in-process plugin code, can be stopped) or closing the session.
    std::int64_t expected = 0;
    cancelled_at_.compare_exchange_strong(expected, detail::monotonic_ns());
    const std::shared_ptr<Connection> connection = plugin_->current();
    if (connection != nullptr && generation_.load() == connection->generation()) {
      send_cancel(*connection);
    }
  }

  Status stop(LifecycleContext& ctx, StopMode mode) override {
    {
      const std::scoped_lock lock(remote_mutex_);
      started_ = false;
    }
    const std::shared_ptr<Connection> connection = plugin_->current();
    if (connection == nullptr || generation_.load() != connection->generation()) {
      // Nothing runs in a dead host: nothing to stop.
      return {};
    }
    Outgoing request = make(CallKind::Stop);
    put_config(request.head, ctx.config());
    request.head.put(static_cast<std::uint8_t>(mode));
    const Answer answer = call(*connection, request, nullptr, context_log(ctx));
    return answer.lost ? Status() : answer.status;
  }

 private:
  Outgoing make(CallKind kind) const {
    Outgoing request;
    request.type = MessageType::Request;
    request.head.put(static_cast<std::uint16_t>(kind));
    request.head.put(id_);
    return request;
  }

  static void put_configure(ByteWriter& out, const NodeConfig& config) {
    out.put_text(config.instance_id);
    put_metadata(out, config.params);
    put_params(out, config.values);
    out.put(config.config_epoch);
  }

  LogFn plugin_log() const {
    const Plugin* plugin = plugin_.get();
    return [plugin](LogLevel level, std::string_view message) {
      plugin->log_line(level, plugin->component(), message);
    };
  }

  static LogFn context_log(const LifecycleContext& ctx) {
    return [&ctx](LogLevel level, std::string_view message) { ctx.log(level, message); };
  }

  void remember(const LifecycleContext& ctx) {
    const std::scoped_lock lock(remote_mutex_);
    config_snapshot_ = ctx.config();
  }

  Status simple(CallKind kind, LifecycleContext& ctx, bool create) {
    Outgoing request = make(kind);
    put_config(request.head, ctx.config());
    return lifecycle(request, create, context_log(ctx));
  }

  // A lifecycle call: fails with Unavailable when the host is down (and cannot be
  // restarted when `restart`).
  Status lifecycle(Outgoing& request, bool restart, const LogFn& log) {
    FE_ASSIGN_OR_RETURN(const std::shared_ptr<Connection> connection, ready(restart));
    Answer answer = call(*connection, request, nullptr, log);
    return answer.status;
  }

  // Any call but an activation; the host is restarted for it under the Restart policy.
  Result<Answer> remote(Outgoing& request, ProcessContext* activation, const LogFn& log) {
    FE_ASSIGN_OR_RETURN(const std::shared_ptr<Connection> connection, ready(false));
    return call(*connection, request, activation, log);
  }

  // The live connection, with this instance created on it. `restart`: a dead host may be
  // restarted (instance creation, start of a run); the Restart policy always allows it.
  Result<std::shared_ptr<Connection>> ready(bool restart) {
    const bool may_restart =
        restart || plugin_->options().on_failure == PluginFailurePolicy::Restart;
    FE_ASSIGN_OR_RETURN(std::shared_ptr<Connection> connection, plugin_->connection(may_restart));
    const std::scoped_lock lock(remote_mutex_);
    if (generation_.load() == connection->generation()) {
      return connection;
    }
    // A remote peer's Continue policy (Restart here) drops lost activations; it never lets a
    // stateful node go on without its state.
    if (generation_.load() != 0 && started_ && !restart &&
        (plugin_->remote().remote ||
         plugin_->options().on_failure != PluginFailurePolicy::Restart)) {
      // A remote peer's new session (FR-REMOTE-003): a Stateless node has nothing to lose
      // and goes on with a new instance.
      if (!plugin_->remote().remote) {
        return Status(StatusCode::Unavailable,
                      "the " + plugin_->noun() + " of node '" + config_.instance_id +
                          "' was restarted during the run; the node's state is gone");
      }
      if (type_->descriptor.state != StateKind::Stateless) {
        return Status(StatusCode::Unavailable,
                      plugin_->noun() + " '" + plugin_->library() +
                          "' came back with a new session during the run; the state of node '" +
                          config_.instance_id + "' is gone");
      }
    }
    FE_RETURN_IF_ERROR(rematerialize(connection));
    return connection;
  }

  // Creates this instance on `connection` and replays the lifecycle it went through.
  Status rematerialize(const std::shared_ptr<Connection>& connection) {
    const LogFn log = plugin_log();
    const bool replay = generation_.load() != 0;
    Outgoing create = make(CallKind::Create);
    create.head.put_text(type_->descriptor.type_id);
    FE_RETURN_IF_ERROR(call(*connection, create, nullptr, log).status);
    generation_.store(connection->generation());
    if (!replay) {
      return {};
    }
    plugin_->report(LogLevel::Warn,
                    "re-creating node '" + config_.instance_id + "' on the restarted " +
                        plugin_->noun() + " (its state starts over)",
                    Status());
    const auto step = [&](bool done, CallKind kind, auto&& fill) -> Status {
      if (!done) {
        return {};
      }
      Outgoing request = make(kind);
      fill(request.head);
      return call(*connection, request, nullptr, log).status;
    };
    const auto config = [&](ByteWriter& out) { put_config(out, config_snapshot_); };
    FE_RETURN_IF_ERROR(step(configured_, CallKind::Configure,
                            [&](ByteWriter& out) { put_configure(out, config_); }));
    FE_RETURN_IF_ERROR(step(prepared_, CallKind::Prepare, config));
    FE_RETURN_IF_ERROR(step(initialized_, CallKind::InitializeState, [&](ByteWriter& out) {
      put_config(out, config_snapshot_);
      put_bool(out, restoring_);
      out.put(checkpoint_);
      put_records(out, records_);
    }));
    FE_RETURN_IF_ERROR(step(warmed_, CallKind::Warmup, config));
    return step(started_, CallKind::Start, config);
  }

  Status activation(ProcessContext& ctx, bool flush) {
    if (bypassed_.load()) {
      return {};
    }
    Result<std::shared_ptr<Connection>> connection = ready(false);
    if (!connection.ok()) {
      return host_lost(ctx, connection.status(), false);
    }
    Outgoing request = activation_request(ctx, flush, **connection);
    std::uint64_t bytes = payload_bytes(request);
    FE_RETURN_IF_ERROR((*connection)->check_size(request));
    // An activation lost with a remote session may be resent once the session is back
    // (FR-REMOTE-004); `resent` counts the resends.
    for (std::uint32_t resent = 0;; ++resent) {
      const Answer answer = send_activation(**connection, request, ctx, bytes);
      if (!answer.lost) {
        return answer.status;
      }
      if (!plugin_->remote().remote) {
        return host_lost(ctx, answer.status, true);
      }
      connection = resend_target(ctx, answer.status, resent);
      if (!connection.ok()) {
        return lost_in_flight(ctx, connection.status());
      }
      request = activation_request(ctx, flush, **connection);
      bytes = payload_bytes(request);
      FE_RETURN_IF_ERROR((*connection)->check_size(request));
      plugin_->count_resent();
      ctx.log(LogLevel::Warn, "resending the activation of node '" + config_.instance_id +
                                  "' after its " + plugin_->noun() +
                                  " reconnected (TransactionalIdempotent; at-least-once: "
                                  "packets it emitted before the loss may be delivered again)");
    }
  }

  // The Process or Flush request with its payloads coded as `link` settled on (E10). A resend
  // on another session builds it again: that session may have settled on other codecs.
  Outgoing activation_request(ProcessContext& ctx, bool flush, const Connection& link) const {
    Outgoing request = make(flush ? CallKind::Flush : CallKind::Process);
    put_config(request.head, ctx.config());
    request.head.put(ctx.run_id());
    put_bool(request.head, ctx.cancelled());
    put_match(request.head, ctx.match());
    const std::size_t ports = type_->descriptor.inputs.size();
    request.head.put(static_cast<std::uint32_t>(ports));
    for (std::size_t port = 0; port < ports; ++port) {
      const std::size_t count = ctx.input_count(port);
      request.head.put(static_cast<std::uint32_t>(count));
      for (std::size_t i = 0; i < count; ++i) {
        const ScopedTransportTimer timer(&plugin_->counters(plugin_->remote().remote),
                                         ScopedTransportTimer::Kind::Serialize);
        put_packet(request, *ctx.input(port, i), &link.coding());
      }
    }
    return request;
  }

  // Payload bytes of a request as they travel (encoded where a codec applies).
  static std::uint64_t payload_bytes(const Outgoing& request) noexcept {
    std::uint64_t bytes = 0;
    for (const BufferView& view : request.payloads) {
      bytes += view.length();
    }
    return bytes;
  }

  // Sends one activation and serves it until its Reply or its loss.
  Answer send_activation(Connection& connection, Outgoing& request, ProcessContext& ctx,
                         std::uint64_t bytes) {
    acquire(bytes, connection);
    connection.acquire(bytes);
    Answer answer;
    if (!plugin_->pace(bytes, true, connection)) {
      answer.status = connection.failure();
      answer.lost = true;
    } else {
      answer = call(connection, request, &ctx,
                    [&ctx](LogLevel level, std::string_view message) { ctx.log(level, message); });
    }
    connection.release(bytes);
    release(bytes);
    return answer;
  }

  // Whether an activation lost with its remote session may be resent (FR-REMOTE-004): the
  // node type declares that processing its inputs again has no visible effect, and a Source,
  // whose position lives in the remote host, can also reposition.
  bool resendable() const noexcept {
    const NodeDescriptor& d = type_->descriptor;
    return d.recovery == RecoveryCapability::TransactionalIdempotent &&
           (!d.inputs.empty() || d.source_recovery != SourceRecovery::NotRecoverable);
  }

  // The connection to resend a lost activation on: the session reconnected per the policy,
  // with this instance on it. Why not otherwise (`why`: how it was lost).
  Result<std::shared_ptr<Connection>> resend_target(ProcessContext& ctx, const Status& why,
                                                    std::uint32_t resent) {
    if (!resendable()) {
      return Status(why.code(), why.message() + "; not resent: node type '" +
                                    type_->descriptor.type_id +
                                    "' does not declare TransactionalIdempotent recovery");
    }
    if (ctx.cancelled()) {
      return Status(why.code(), why.message() + "; not resent: the run was cancelled");
    }
    if (resent >= plugin_->remote().reconnect_attempts) {
      return Status(why.code(), why.message() + "; not resent: it was resent " +
                                    std::to_string(resent) + " time(s) already");
    }
    Result<std::shared_ptr<Connection>> again = ready(false);
    if (!again.ok()) {
      return Status(
          again.status().code(),
          again.status().message() + " (the activation was lost with: " + why.message() + ")");
    }
    return again;
  }

  // An activation lost with its remote session and not resent: counted, then the failure
  // policy (FailRun fails the run with the loss; Continue logs it and the run goes on).
  Status lost_in_flight(ProcessContext& ctx, const Status& why) {
    std::uint64_t packets = 0;
    for (std::size_t port = 0; port < type_->descriptor.inputs.size(); ++port) {
      packets += ctx.input_count(port);
    }
    plugin_->count_lost(packets);
    return host_lost(ctx,
                     Status(why.code(), why.message() + "; the activation of node '" +
                                            config_.instance_id + "' in flight was lost with " +
                                            std::to_string(packets) + " input packet(s)"),
                     true);
  }

  // The policy for an activation whose host is gone (`in_flight`: during the call).
  Status host_lost(ProcessContext& ctx, const Status& why, bool in_flight) {
    switch (plugin_->options().on_failure) {
      case PluginFailurePolicy::FailRun:
        return why;
      case PluginFailurePolicy::Restart:
        if (plugin_->remote().remote) {
          // RemoteFailurePolicy::Continue: a lost activation is dropped; a peer that does not
          // come back fails the run.
          if (!in_flight) {
            return why;
          }
          ctx.log(LogLevel::Error, "activation lost with its " + plugin_->noun() +
                                       " (Continue policy): " + why.message());
          return {};
        }
        if (!in_flight || !plugin_->can_restart()) {
          return why;  // the restart failed or the budget is used up: FailRun
        }
        ctx.log(LogLevel::Error, "activation lost with its " + plugin_->noun() +
                                     " (Restart policy): " + why.message());
        return {};
      case PluginFailurePolicy::Bypass:
        if (!plugin_->can_restart()) {
          return why;  // no restart left: FailRun
        }
        if (!bypassed_.exchange(true)) {
          ctx.log(LogLevel::Error,
                  plugin_->noun() + " lost; node bypassed until the run ends: " + why.message());
        }
        return {};
    }
    return why;
  }

  // Input credit (NFR-STAB-003): at most max_inflight_bytes of inputs in the host, or one
  // larger activation alone.
  void acquire(std::uint64_t bytes, const Connection& connection) {
    const std::uint64_t limit = plugin_->options().max_inflight_bytes;
    std::unique_lock lock(credit_mutex_);
    while (inflight_ != 0 && inflight_ + bytes > limit && connection.alive()) {
      credit_cv_.wait_for(lock, std::chrono::milliseconds(50));
    }
    inflight_ += bytes;
  }

  void release(std::uint64_t bytes) {
    {
      const std::scoped_lock lock(credit_mutex_);
      inflight_ -= bytes;
    }
    credit_cv_.notify_all();
  }

  // An Emit of the host: the packet goes out of the engine-side activation, then the
  // host gets its credit back. False for a malformed Emit.
  bool deliver(Connection& connection, PendingCall& pending, const Incoming& message,
               ProcessContext& activation, Status& emit_error) const {
    ByteReader in = message.reader();
    std::uint64_t port = 0;
    PacketRef packet;
    if (!in.get(port) || port >= type_->descriptor.outputs.size()) {
      return false;
    }
    {
      const ScopedTransportTimer timer(&connection.activation_counters(),
                                       ScopedTransportTimer::Kind::Deserialize);
      if (!get_packet(in, message, packet, &connection.coding(), &connection.pool())) {
        return false;
      }
    }
    if (!in.at_end()) {
      return false;
    }
    const Status emitted = activation.emit(static_cast<std::size_t>(port), packet);
    if (!emitted.ok() && emitted.code() != StatusCode::Cancelled && emit_error.ok()) {
      emit_error = emitted;
    }
    packet.reset();
    // The engine takes the host's outputs at its bandwidth limit: the host waits for the
    // acknowledgement (credit).
    static_cast<void>(plugin_->pace(message.payload_bytes, false, connection));
    const std::uint64_t cost = message.cost();
    {
      const std::scoped_lock lock(pending.mutex);
      pending.unacked -= std::min(pending.unacked, cost);
    }
    Outgoing ack;
    ack.type = MessageType::EmitAck;
    ack.call = message.call;
    ack.head.put(cost);
    static_cast<void>(connection.send(ack));
    return true;
  }

  // The node was cancelled (run cancel, activation or lifecycle timeout) and its call has
  // not returned within the heartbeat timeout since: the host is killed, which ends the call
  // per the failure policy. A host that keeps answering heartbeats cannot hold a run.
  void overdue(Connection& connection) const {
    const std::int64_t cancelled = cancelled_at_.load();
    const std::int64_t grace = plugin_->options().heartbeat_timeout_ns;
    if (cancelled != 0 && detail::monotonic_ns() - cancelled > grace) {
      connection.die(Status(StatusCode::DeadlineExceeded,
                            "node '" + config_.instance_id + "' did not return within " +
                                std::to_string(grace / 1'000'000) + " ms after it was cancelled; " +
                                connection.describe() + " was " + connection.dropped()));
    }
  }

  void send_cancel(Connection& connection) const {
    Outgoing cancel;
    cancel.type = MessageType::Cancel;
    cancel.head.put(id_);
    static_cast<void>(connection.send(cancel));
  }

  // The call timeout of one call (remote nodes).
  struct CallClock {
    std::int64_t started = 0;
    bool expired = false;
    // The cancel time the timeout set (0 when the node was cancelled already).
    std::int64_t stamp = 0;
  };

  // A call without its Reply after the plugin's call timeout: the node is cancelled like
  // on_cancel() (until the next run starts), so overdue() ends the session when the host does
  // not answer within the grace either.
  void time_out(Connection& connection, CallClock& clock) {
    const std::int64_t limit = plugin_->remote().call_timeout_ns;
    if (!clock.expired && limit > 0 && detail::monotonic_ns() - clock.started > limit) {
      clock.expired = true;
      std::int64_t expected = 0;
      const std::int64_t now = detail::monotonic_ns();
      if (cancelled_at_.compare_exchange_strong(expected, now)) {
        clock.stamp = now;
      }
      send_cancel(connection);
    }
  }

  // The timed-out call answered within the grace: its cancel is done, so overdue() must not
  // hold it against later calls of the node.
  void settle_timeout(std::int64_t stamp) {
    if (stamp != 0) {
      std::int64_t expected = stamp;
      cancelled_at_.compare_exchange_strong(expected, 0);
    }
  }

  // The status of a call that outlived the call timeout, whatever the host answered.
  Status expired_status(const Outgoing& request) const {
    ByteReader in(request.head.bytes().data(), request.head.bytes().size());
    std::uint16_t kind = 0;
    static_cast<void>(in.get(kind));
    return {StatusCode::DeadlineExceeded,
            std::string(kind <= kMaxCallKind ? call_kind_name(static_cast<CallKind>(kind)) : "?") +
                " call of node '" + config_.instance_id + "' did not complete within the " +
                std::to_string(plugin_->remote().call_timeout_ns / 1'000'000) +
                " ms call timeout of " + plugin_->noun() + " '" + plugin_->library() +
                "'; the node was cancelled"};
  }

  // The call ended with its connection: why, a call timeout first unless the session itself
  // timed out.
  Answer lost_answer(const Connection& connection, const Outgoing& request, bool expired) const {
    Answer answer;
    const Status failure = connection.failure();
    answer.status = expired && failure.code() != StatusCode::DeadlineExceeded
                        ? expired_status(request)
                        : failure;
    answer.lost = true;
    return answer;
  }

  // The host sent a malformed frame for a call: it is killed, the call is lost.
  static Answer broken(Connection& connection, const std::string& what) {
    connection.violation(what);
    Answer answer;
    answer.status = connection.failure();
    answer.lost = true;
    return answer;
  }

  // Sends `request` and serves the host's frames for it until its Reply (or its loss).
  Answer call(Connection& connection, Outgoing& request, ProcessContext* activation,
              const LogFn& log) {
    Answer answer;
    // Too large for the channel: refused here, the host never sees it (it would have to
    // treat the frame as a protocol violation).
    answer.status = connection.check_size(request);
    if (!answer.status.ok()) {
      return answer;
    }
    Result<std::shared_ptr<PendingCall>> begun = connection.begin(request, activation != nullptr);
    if (!begun.ok()) {
      answer.status = begun.status();
      answer.lost = true;
      return answer;
    }
    const std::shared_ptr<PendingCall>& pending = *begun;
    const std::uint64_t id = request.call;
    CallClock clock;
    clock.started = detail::monotonic_ns();
    Status emit_error;
    // Artifacts the host reads during the activation; closed on every way out.
    ArtifactTransfers transfers;
    for (;;) {
      Incoming message;
      {
        std::unique_lock lock(pending->mutex);
        while (!pending->ready.wait_for(
            lock, kCancelPoll, [&] { return !pending->inbox.empty() || pending->ended; })) {
          lock.unlock();
          time_out(connection, clock);
          overdue(connection);
          lock.lock();
        }
        if (pending->inbox.empty()) {
          return lost_answer(connection, request, clock.expired);
        }
        message = std::move(pending->inbox.front());
        pending->inbox.pop_front();
        pending->queued -= std::min(pending->queued, message.cost());
      }
      if (message.type == MessageType::Reply) {
        connection.finish(id);
        ByteReader in = message.reader();
        Status status;
        if (!get_status(in, status)) {
          return broken(connection, "malformed Reply");
        }
        if (clock.expired) {
          settle_timeout(clock.stamp);
          answer.status = expired_status(request);
        } else {
          answer.status = status.ok() ? emit_error : status;
        }
        answer.results = message.fields + in.offset();
        answer.reply = std::move(message);
        return answer;
      }
      const char* problem =
          serve(connection, *pending, message, activation, log, emit_error, transfers);
      if (problem != nullptr) {
        return broken(connection, problem);
      }
      // Checked after every frame too, not only after a quiet poll: a host that keeps sending
      // cannot hold an overdue call.
      time_out(connection, clock);
      overdue(connection);
    }
  }

  // ArtifactOpen: answers with the artifact's metadata, or why it cannot be read.
  const char* open_artifact(Connection& connection, const Incoming& message,
                            const ProcessContext& activation, ArtifactTransfers& transfers) const {
    ByteReader in = message.reader();
    std::uint32_t transfer = 0;
    std::string handle;
    if (!in.get(transfer) || !in.get_text(handle) || !in.at_end()) {
      return "malformed ArtifactOpen";
    }
    if (transfers.count(transfer) != 0) {
      return "ArtifactOpen for a transfer that is open";
    }
    const ArtifactCatalog* catalog = plugin_->artifacts();
    Result<Artifact> artifact =
        catalog == nullptr
            ? Result<Artifact>(Status(StatusCode::Unimplemented, "this engine serves no artifacts"))
            : readable_artifact(*catalog, handle, activation);
    Status status = artifact.status();
    if (status.ok() && transfers.size() >= kArtifactTransfersPerCall) {
      status = Status(StatusCode::ResourceExhausted, "an activation reads at most " +
                                                         std::to_string(kArtifactTransfersPerCall) +
                                                         " artifacts at once");
    }
    ArtifactTransfer opened;
    if (status.ok()) {
      opened.artifact = std::move(artifact).value();
      const ArtifactInfo& info = opened.artifact.info();
      if (info.storage == StorageDomain::File) {
        opened.file.open(info.uri, std::ios::binary);
        if (!opened.file) {
          status = Status(StatusCode::FailedPrecondition, "cannot open artifact " +
                                                              std::to_string(info.id) + " ('" +
                                                              catalog->relative_uri(info) + "')");
        }
      }
    }
    Outgoing answer;
    answer.type = MessageType::ArtifactOpened;
    answer.call = message.call;
    answer.head.put(transfer);
    put_status(answer.head, status);
    if (status.ok()) {
      const ArtifactInfo& info = opened.artifact.info();
      answer.head.put(info.id);
      answer.head.put(static_cast<std::uint8_t>(info.storage));
      answer.head.put(info.size);
      answer.head.put(info.checksum);
      answer.head.put_text(info.sha256);
      answer.head.put_text(info.name);
      answer.head.put_text(info.type);
      transfers.emplace(transfer, std::move(opened));
    }
    static_cast<void>(connection.send(answer));
    return nullptr;
  }

  // ArtifactRead: answers with the next chunk of an open transfer (a credit is given back).
  static const char* read_artifact(Connection& connection, PendingCall& pending,
                                   const Incoming& message, ArtifactTransfers& transfers) {
    {
      const std::scoped_lock lock(pending.mutex);
      pending.artifact_reads -= std::min<std::uint32_t>(pending.artifact_reads, 1);
    }
    ByteReader in = message.reader();
    std::uint32_t transfer = 0;
    std::uint64_t offset = 0;
    std::uint32_t length = 0;
    if (!in.get(transfer) || !in.get(offset) || !in.get(length) || !in.at_end() || length == 0 ||
        length > kArtifactReadMax) {
      return "malformed ArtifactRead";
    }
    const auto it = transfers.find(transfer);
    if (it == transfers.end()) {
      return "ArtifactRead for a transfer that is not open";
    }
    ArtifactTransfer& open = it->second;
    const ArtifactInfo& info = open.artifact.info();
    if (offset > info.size) {
      return "ArtifactRead beyond the end of the artifact";
    }
    const auto size = static_cast<std::size_t>(std::min<std::uint64_t>(length, info.size - offset));
    Status status;
    BufferView chunk;
    if (info.storage == StorageDomain::Memory) {
      Result<BufferView> slice = open.artifact.data().slice(static_cast<std::size_t>(offset), size);
      status = slice.status();
      if (slice.ok()) {
        chunk = std::move(slice).value();
      }
    } else if (size != 0) {
      Result<WritableLease> lease = connection.pool().acquire(size);
      status = lease.status();
      if (lease.ok()) {
        open.file.clear();
        open.file.seekg(static_cast<std::streamoff>(offset));
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes as chars.
        open.file.read(reinterpret_cast<char*>(lease->data()), static_cast<std::streamsize>(size));
        if (static_cast<std::size_t>(open.file.gcount()) != size) {
          status = Status(StatusCode::DataLoss, "artifact " + std::to_string(info.id) +
                                                    " is shorter than its recorded size");
        } else {
          chunk = BufferView(std::move(*lease).publish());
        }
      }
    }
    Outgoing answer;
    answer.type = MessageType::ArtifactData;
    answer.call = message.call;
    answer.head.put(transfer);
    answer.head.put(offset);
    put_status(answer.head, status);
    if (status.ok() && chunk.length() != 0) {
      answer.payloads.push_back(std::move(chunk));
    }
    if (!connection.check_size(answer).ok()) {
      return "ArtifactRead beyond the message limit";
    }
    static_cast<void>(connection.send(answer));
    return nullptr;
  }

  // A frame the host sent during a call, before its Reply: nullptr, or what is malformed.
  const char* serve(Connection& connection, PendingCall& pending, const Incoming& message,
                    ProcessContext* activation, const LogFn& log, Status& emit_error,
                    ArtifactTransfers& transfers) const {
    ByteReader in = message.reader();
    switch (message.type) {
      case MessageType::ArtifactOpen:
        return open_artifact(connection, message, *activation, transfers);
      case MessageType::ArtifactRead:
        return read_artifact(connection, pending, message, transfers);
      case MessageType::ArtifactClose: {
        std::uint32_t transfer = 0;
        if (!in.get(transfer) || !in.at_end()) {
          return "malformed ArtifactClose";
        }
        transfers.erase(transfer);
        return nullptr;
      }
      case MessageType::Log: {
        std::uint8_t level = 0;
        std::string component;
        std::string text;
        if (!in.get(level) || level > static_cast<std::uint8_t>(LogLevel::Error) ||
            !in.get_text(component) || !in.get_text(text)) {
          return "malformed Log";
        }
        log(static_cast<LogLevel>(level), text);
        return nullptr;
      }
      case MessageType::Emit:
        return deliver(connection, pending, message, *activation, emit_error)
                   ? nullptr
                   : "malformed Emit (bad output port or packet)";
      case MessageType::SourceDone:
        activation->source_done();
        return nullptr;
      case MessageType::Position: {
        SourcePosition position;
        if (!in.get(position.offset) || !in.get(position.range_begin) ||
            !in.get(position.range_end) || !in.get(position.total)) {
          return "malformed Position";
        }
        const Status reported = activation->report_position(position);
        if (!reported.ok() && emit_error.ok()) {
          emit_error = reported;
        }
        return nullptr;
      }
      default:
        return nullptr;
    }
  }

  std::shared_ptr<Plugin> plugin_;
  const RemoteType* type_;
  const std::uint64_t id_;
  // Generation of the host the remote instance lives on (0 = none yet).
  std::atomic<std::uint32_t> generation_{0};
  std::atomic<bool> bypassed_{false};
  // When on_cancel() was first called in this run (0 = not cancelled).
  std::atomic<std::int64_t> cancelled_at_{0};

  // What a re-created instance replays (guarded by remote_mutex_, which also serializes
  // re-creation).
  std::mutex remote_mutex_;
  NodeConfig config_;
  ConfigSnapshot config_snapshot_;
  bool configured_ = false;
  bool prepared_ = false;
  bool initialized_ = false;
  bool restoring_ = false;
  std::uint64_t checkpoint_ = 0;
  StateRecords records_;
  bool warmed_ = false;
  bool started_ = false;

  std::mutex credit_mutex_;
  std::condition_variable credit_cv_;
  std::uint64_t inflight_ = 0;
};

// Registry entries of a plugin's node types.
NodeFactory make_factory(const std::shared_ptr<Plugin>& plugin, const RemoteType* type) {
  return [plugin, type] { return std::unique_ptr<Node>(new ProxyNode(plugin, type)); };
}

// The plugin's parameter validator, run in the host (FR-CONFIG-003).
Status validate_remote(Plugin& plugin, const std::string& type_id, const ParamSet& values) {
  FE_ASSIGN_OR_RETURN(const std::shared_ptr<Connection> connection, plugin.connection(true));
  Outgoing request;
  request.type = MessageType::Request;
  request.head.put(static_cast<std::uint16_t>(CallKind::ValidateParams));
  request.head.put(std::uint64_t{0});
  request.head.put_text(type_id);
  put_params(request.head, values);
  FE_RETURN_IF_ERROR(connection->check_size(request));
  FE_ASSIGN_OR_RETURN(const std::shared_ptr<PendingCall> pending,
                      connection->begin(request, false));
  const std::int64_t limit = plugin.remote().call_timeout_ns;
  const std::int64_t deadline =
      limit > 0 ? detail::saturating_add(detail::monotonic_ns(), limit) : 0;
  for (;;) {
    Incoming message;
    {
      std::unique_lock lock(pending->mutex);
      while (!pending->ready.wait_for(lock, kCancelPoll,
                                      [&] { return !pending->inbox.empty() || pending->ended; })) {
        if (deadline != 0 && detail::monotonic_ns() > deadline) {
          // The call stays registered: its late Reply is dropped with it when the session ends.
          return {StatusCode::DeadlineExceeded,
                  "parameter validation of '" + type_id + "' did not complete within the " +
                      std::to_string(limit / 1'000'000) + " ms call timeout of " + plugin.noun() +
                      " '" + plugin.library() + "'"};
        }
      }
      if (pending->inbox.empty()) {
        return connection->failure();
      }
      message = std::move(pending->inbox.front());
      pending->inbox.pop_front();
      pending->queued -= std::min(pending->queued, message.cost());
    }
    ByteReader in = message.reader();
    if (message.type == MessageType::Log) {
      std::uint8_t level = 0;
      std::string component;
      std::string text;
      if (in.get(level) && level <= static_cast<std::uint8_t>(LogLevel::Error) &&
          in.get_text(component) && in.get_text(text)) {
        plugin.log_line(static_cast<LogLevel>(level), component, text);
      }
      continue;
    }
    // Only Log and Reply can arrive for a validation (the reader checks).
    connection->finish(request.call);
    Status status;
    if (!get_status(in, status)) {
      connection->violation("malformed Reply");
      return connection->failure();
    }
    return status;
  }
}

NodeDescriptor make_descriptor(const std::shared_ptr<Plugin>& plugin, const RemoteType* type) {
  NodeDescriptor descriptor = type->descriptor;
  if (type->has_validator) {
    const std::string type_id = descriptor.type_id;
    // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates.
    descriptor.validate_params = [plugin, type_id](const ParamSet& values) {
      return validate_remote(*plugin, type_id, values);
    };
  }
  return descriptor;
}

}  // namespace

Status register_types(NodeRegistry& registry, const std::shared_ptr<Plugin>& plugin,
                      const NodeOrigin& origin) {
  std::size_t registered = 0;
  for (const RemoteType& type : plugin->first().types) {
    const Status status =
        registry.register_node(make_descriptor(plugin, &type), make_factory(plugin, &type), origin);
    if (!status.ok()) {
      for (std::size_t i = 0; i < registered; ++i) {
        static_cast<void>(registry.unregister_node(plugin->first().types[i].descriptor.type_id));
      }
      return status;
    }
    ++registered;
  }
  return {};
}

void unregister_types(NodeRegistry& registry, const Plugin& plugin) {
  for (const RemoteType& type : plugin.first().types) {
    static_cast<void>(registry.unregister_node(type.descriptor.type_id));
  }
}

}  // namespace fe::process_plugin
