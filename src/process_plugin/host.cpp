// The plugin host process. One reader thread (this process's main thread) takes every
// frame from the engine: heartbeats, cancels and Emit acknowledgements are served at once,
// Node calls go to a queue served by the worker threads, which carry the CPU placement the
// engine asked for (FR-CPU-009). Plugin node types are loaded and driven by the B7 code
// (fe::PluginLoader, the plugin node adapter): the node semantics are the same in both
// process models (FR-PLUGIN-001).
#include "process_plugin/host.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/config.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/hooks.h"
#include "flowengine/input_group.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/plugin_loader.h"
#include "flowengine/source.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/cpu_placement.h"
#include "internal/engine_access.h"
#include "internal/instance.h"
#include "internal/packet_codec.h"
#include "internal/state_services.h"
#include "platform/cpu.h"
#include "platform/ipc.h"
#include "platform/process.h"
#include "plugin/host.h"
#include "process_plugin/protocol.h"

namespace fe::process_plugin {
namespace {

using detail::ByteReader;
using detail::ByteWriter;

constexpr int kExitShutdown = 0;
constexpr int kExitProtocol = 2;
constexpr int kExitHeartbeat = 3;
constexpr int kExitHandshake = 4;

// The call this worker thread is serving (0 outside of calls): Log messages carry it, so
// the engine logs them with the context of that call.
thread_local std::uint64_t t_call = 0;

class Host;

// Sends the plugin's log records to the engine.
class ForwardingSink final : public LogSink {
 public:
  explicit ForwardingSink(Host& host) noexcept : host_(host) {}
  void write(const LogRecord& record) noexcept override;

 private:
  Host& host_;
};

// A node instance the engine created.
struct Instance {
  std::unique_ptr<Node> node;
  std::string instance_id;
  // Set by a Cancel (Node::on_cancel), cleared when a run starts.
  std::atomic<bool> cancelled{false};
};

// Unacknowledged Emit payload bytes of one Process/Flush call.
struct EmitCredit {
  std::mutex mutex;
  std::condition_variable acked;
  std::uint64_t unacked = 0;
};

// A request's lifecycle context: configuration of the call.
struct CallConfig {
  std::shared_ptr<ConfigSnapshot> config = std::make_shared<ConfigSnapshot>();
};

bool get_config(ByteReader& in, CallConfig& out) {
  return in.get(out.config->epoch) && get_params(in, out.config->values);
}

class Host {
 public:
  Host() : sink_(*this) { hooks_.log_sink = &sink_; }
  Host(const Host&) = delete;
  Host& operator=(const Host&) = delete;
  Host(Host&&) = delete;
  Host& operator=(Host&&) = delete;
  ~Host() = default;

  int run(const std::string& endpoint);

  // Sends a Log message (best effort: a broken channel ends the host anyway).
  void send_log(std::uint64_t call, LogLevel level, std::string_view component,
                std::string_view message) noexcept;
  Status send(const Outgoing& message) { return channel_->send(message); }
  // Waits for room in the call's Emit window, then sends the packet.
  Status emit(std::uint64_t call, std::size_t port, const PacketRef& packet);
  std::shared_ptr<Instance> instance(std::uint64_t id);

 private:
  Status handshake(Hello& hello, HelloReply& reply);
  Status start_workers(const Hello& hello, HelloReply& reply);
  void worker(std::uint32_t index, const detail::PlacementPlan& plan);
  // Reader loop; returns the exit code.
  int serve();
  void watchdog();
  void execute(const Incoming& request);
  Status call(CallKind kind, std::uint64_t id, ByteReader& in, const Incoming& request,
              ByteWriter& results);
  Status process(const std::shared_ptr<Instance>& instance, bool flush, ByteReader& in,
                 const Incoming& request);
  Status snapshot(const std::shared_ptr<Instance>& instance, ByteReader& in, ByteWriter& results);
  void stop_workers() noexcept;
  [[noreturn]] static void end(int code) noexcept;

  ForwardingSink sink_;
  RuntimeHooks hooks_;
  std::unique_ptr<Channel> channel_;
  BufferPool pool_;
  FrameLimits limits_;
  std::uint64_t emit_window_ = 0;
  std::int64_t heartbeat_timeout_ns_ = 0;
  std::atomic<std::int64_t> last_heard_ns_{0};
  std::atomic<bool> watching_{false};
  std::thread watchdog_;

  NodeRegistry registry_;
  std::unique_ptr<PluginLoader> loader_;

  std::mutex instances_mutex_;
  std::map<std::uint64_t, std::shared_ptr<Instance>> instances_;
  std::mutex credits_mutex_;
  std::map<std::uint64_t, std::shared_ptr<EmitCredit>> credits_;

  std::mutex queue_mutex_;
  std::condition_variable queue_ready_;
  std::deque<Incoming> queue_;
  bool stopping_ = false;
  std::vector<std::thread> workers_;

  // Worker placement results, collected before the HelloReply.
  std::mutex placement_mutex_;
  std::condition_variable placed_;
  std::uint32_t placed_count_ = 0;
  std::vector<detail::WorkerPlacement> placements_;
};

void ForwardingSink::write(const LogRecord& record) noexcept {
  host_.send_log(t_call, record.level, record.component, record.message);
}

// The engine's activation as the plugin sees it.
class RemoteSink final : public plugin_host::ActivationSink {
 public:
  RemoteSink(Host& host, std::uint64_t call, std::shared_ptr<Instance> instance) noexcept
      : host_(host), call_(call), instance_(std::move(instance)) {}

  void log(LogLevel level, std::string_view message) const noexcept override {
    host_.send_log(call_, level, instance_->instance_id, message);
  }
  std::uint64_t run_id() const noexcept override { return run_id_; }
  std::uint64_t config_epoch() const noexcept override { return epoch_; }
  bool is_flush() const noexcept override { return flush_; }
  const MatchInfo& match() const noexcept override { return match_; }
  Status emit(std::size_t port, const PacketRef& packet) override {
    if (packet == nullptr) {
      return invalid_argument_error("emit: empty packet");
    }
    return host_.emit(call_, port, packet);
  }
  bool cancelled() const noexcept override { return cancelled_ || instance_->cancelled.load(); }
  void source_done() noexcept override {
    Outgoing message;
    message.type = MessageType::SourceDone;
    message.call = call_;
    static_cast<void>(host_.send(message));
  }
  Status report_position(const SourcePosition& position) override {
    Outgoing message;
    message.type = MessageType::Position;
    message.call = call_;
    message.head.put(position.offset);
    message.head.put(position.range_begin);
    message.head.put(position.range_end);
    message.head.put(position.total);
    return host_.send(message);
  }

  std::uint64_t run_id_ = 0;
  std::uint64_t epoch_ = 0;
  bool flush_ = false;
  bool cancelled_ = false;
  MatchInfo match_;
  std::string group_id_;

 private:
  Host& host_;
  std::uint64_t call_;
  std::shared_ptr<Instance> instance_;
};

void Host::send_log(std::uint64_t call, LogLevel level, std::string_view component,
                    std::string_view message) noexcept {
  if (channel_ == nullptr) {
    return;
  }
  Outgoing out;
  out.type = MessageType::Log;
  out.call = call;
  out.head.put(static_cast<std::uint8_t>(level));
  out.head.put_text(std::string(component));
  out.head.put_text(std::string(message));
  static_cast<void>(channel_->send(out));
}

Status Host::emit(std::uint64_t call, std::size_t port, const PacketRef& packet) {
  std::shared_ptr<EmitCredit> credit;
  {
    const std::scoped_lock lock(credits_mutex_);
    const auto it = credits_.find(call);
    if (it == credits_.end()) {
      return failed_precondition_error("emit outside of an activation");
    }
    credit = it->second;
  }
  Outgoing message;
  message.type = MessageType::Emit;
  message.call = call;
  message.head.put(static_cast<std::uint64_t>(port));
  put_packet(message, *packet);
  std::uint64_t bytes = 0;
  for (const BufferView& view : message.payloads) {
    bytes += view.length();
  }
  if (bytes > limits_.max_payload) {
    return Status(StatusCode::ResourceExhausted,
                  "packet payloads of " + std::to_string(bytes) +
                      " bytes exceed the process plugin message limit of " +
                      std::to_string(limits_.max_payload));
  }
  {
    // Bounded: at most the window's bytes are unacknowledged (one larger packet alone).
    std::unique_lock lock(credit->mutex);
    credit->acked.wait(
        lock, [&] { return credit->unacked == 0 || credit->unacked + bytes <= emit_window_; });
    credit->unacked += bytes;
  }
  return channel_->send(message);
}

std::shared_ptr<Instance> Host::instance(std::uint64_t id) {
  const std::scoped_lock lock(instances_mutex_);
  const auto it = instances_.find(id);
  return it != instances_.end() ? it->second : nullptr;
}

void Host::end(int code) noexcept {
  // Plugin code may still run on the workers: end the process without unwinding them.
  std::fflush(stderr);
  std::_Exit(code);
}

Status Host::handshake(Hello& hello, HelloReply& reply) {
  FE_ASSIGN_OR_RETURN(Incoming message, channel_->receive(limits_, pool_));
  ByteReader in = message.reader();
  if (message.type != MessageType::Hello || !get_hello(in, hello)) {
    return Status(StatusCode::DataLoss, "expected a Hello message from the engine");
  }
  reply.pid = platform::current_process_id();
  if (hello.max_version < kOldestProtocolVersion || hello.min_version > kProtocolVersion ||
      hello.min_version > hello.max_version) {
    return failed_precondition_error("protocol version mismatch: the engine speaks versions " +
                                     std::to_string(hello.min_version) + " to " +
                                     std::to_string(hello.max_version) + ", this plugin host " +
                                     std::to_string(kOldestProtocolVersion) + " to " +
                                     std::to_string(kProtocolVersion));
  }
  reply.version = std::min(hello.max_version, kProtocolVersion);
  if (hello.max_message_bytes == 0 || hello.emit_window == 0) {
    return invalid_argument_error("Hello without message limits");
  }
  limits_.max_head = static_cast<std::size_t>(hello.max_message_bytes);
  limits_.max_payload = hello.max_message_bytes;
  emit_window_ = hello.emit_window;
  heartbeat_timeout_ns_ = hello.heartbeat_timeout_ns;
  channel_->set_chunk_bytes(static_cast<std::size_t>(hello.chunk_bytes));

  // Resource limits first: the plugin's code runs under them (FR-SEC-009).
  platform::ProcessLimits limits;
  limits.memory_bytes = hello.max_memory_bytes;
  limits.cpu_time_ns = hello.max_cpu_time_ns;
  const platform::LimitReport applied = platform::apply_limits_to_self(limits);
  reply.limits_applied = applied.applied;
  reply.limits_unsupported = applied.unsupported;

  FE_RETURN_IF_ERROR(start_workers(hello, reply));

  PluginLoaderOptions options;
  options.allow_dynamic_loading = hello.allow_dynamic_loading;
  if (hello.has_allowlist) {
    options.sha256_allowlist = hello.allowlist;
  }
  options.require_matching_build_mode = hello.require_matching_build_mode;
  loader_ = std::make_unique<PluginLoader>(registry_, std::move(options));
  FE_ASSIGN_OR_RETURN(const PluginInfo info, loader_->load(hello.library));
  reply.name = info.name;
  reply.version_text = info.version;
  reply.vendor = info.vendor;
  reply.path = info.path;
  reply.sha256 = info.sha256;
  reply.abi_version = info.abi_version;
  reply.capabilities = {"cancel", "checkpoint", "operations", "config-update", "freeze"};
  for (const std::string& type_id : info.node_types) {
    FE_ASSIGN_OR_RETURN(NodeDescriptor descriptor, registry_.descriptor(type_id));
    const bool has_validator = static_cast<bool>(descriptor.validate_params);
    reply.types.push_back(RemoteType{std::move(descriptor), has_validator});
  }
  return {};
}

Status Host::start_workers(const Hello& hello, HelloReply& reply) {
  ExecutionDomainOptions domain = hello.domain;
  domain.workers = std::clamp<std::uint32_t>(domain.workers, 1, 256);
  const CpuTopology topology = platform::discover_cpu_topology();
  FE_ASSIGN_OR_RETURN(const detail::PlacementPlan plan,
                      detail::plan_placement(domain, topology, platform::cpu_support()));
  placements_.resize(domain.workers);
  for (std::uint32_t i = 0; i < domain.workers; ++i) {
    workers_.emplace_back([this, i, plan] { worker(i, plan); });
  }
  std::unique_lock lock(placement_mutex_);
  placed_.wait(lock, [&] { return placed_count_ == domain.workers; });
  // As DomainMetrics::cpu of an execution domain.
  CpuMetrics& cpu = reply.cpu;
  cpu.supported = platform::cpu_support().current_cpu;
  cpu.effective_placement = plan.mode;
  cpu.requested = plan.requested;
  cpu.resolved = plan.resolved;
  cpu.effective_qos = plan.qos;
  cpu.reasons = plan.reasons;
  cpu.degradations = plan.degradations;
  Status fatal;
  for (const detail::WorkerPlacement& placed : placements_) {
    cpu.effective_placement = std::min(cpu.effective_placement, placed.mode);
    cpu.effective.insert(cpu.effective.end(), placed.effective.begin(), placed.effective.end());
    cpu.reasons.insert(cpu.reasons.end(), placed.reasons.begin(), placed.reasons.end());
    cpu.degradations += placed.degradations;
    cpu.affinity_failures += placed.affinity_failures;
    if (placed.qos != plan.qos) {
      cpu.effective_qos = placed.qos;
    }
    if (!placed.fatal.ok() && fatal.ok()) {
      fatal = placed.fatal;
    }
  }
  std::sort(cpu.effective.begin(), cpu.effective.end());
  cpu.effective.erase(std::unique(cpu.effective.begin(), cpu.effective.end()), cpu.effective.end());
  return fatal;
}

void Host::worker(std::uint32_t index, const detail::PlacementPlan& plan) {
  ExecutionDomainOptions options;
  options.name = "plugin-host";
  options.placement = plan.mode;
  {
    detail::WorkerPlacement placed = detail::apply_worker_placement(plan, options, index);
    const std::scoped_lock lock(placement_mutex_);
    placements_[index] = std::move(placed);
    ++placed_count_;
  }
  placed_.notify_all();
  for (;;) {
    Incoming request;
    {
      std::unique_lock lock(queue_mutex_);
      queue_ready_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) {
        return;
      }
      request = std::move(queue_.front());
      queue_.pop_front();
    }
    execute(request);
  }
}

void Host::stop_workers() noexcept {
  {
    const std::scoped_lock lock(queue_mutex_);
    stopping_ = true;
  }
  queue_ready_.notify_all();
  for (std::thread& thread : workers_) {
    if (thread.joinable()) {
      thread.join();
    }
  }
}

void Host::watchdog() {
  // The engine pings every heartbeat interval; silence beyond the timeout means it hangs or
  // is gone without closing the stream.
  const std::int64_t timeout = heartbeat_timeout_ns_;
  while (watching_.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    if (detail::monotonic_ns() - last_heard_ns_.load() > timeout) {
      std::fprintf(stderr, "flowengine-plugin-host: no heartbeat from the engine, exiting\n");
      end(kExitHeartbeat);
    }
  }
}

void Host::execute(const Incoming& request) {
  ByteReader in = request.reader();
  std::uint16_t raw_kind = 0;
  std::uint64_t id = 0;
  ByteWriter results;
  Status status;
  t_call = request.call;
  if (!in.get(raw_kind) || raw_kind > kMaxCallKind || !in.get(id)) {
    status = Status(StatusCode::DataLoss, "malformed request");
  } else {
    status = call(static_cast<CallKind>(raw_kind), id, in, request, results);
  }
  t_call = 0;
  Outgoing reply;
  reply.type = MessageType::Reply;
  reply.call = request.call;
  put_status(reply.head, status);
  if (status.ok()) {
    reply.head.put_raw(results.bytes().data(), results.bytes().size());
  }
  if (!channel_->send(reply).ok()) {
    end(kExitShutdown);
  }
}

Status Host::call(CallKind kind, std::uint64_t id, ByteReader& in, const Incoming& request,
                  ByteWriter& results) {
  const auto malformed = [kind] {
    return Status(StatusCode::DataLoss,
                  std::string("malformed ") + call_kind_name(kind) + " request");
  };
  if (kind == CallKind::ValidateParams) {
    std::string type_id;
    ParamSet values;
    if (!in.get_text(type_id) || !get_params(in, values)) {
      return malformed();
    }
    FE_ASSIGN_OR_RETURN(const NodeDescriptor descriptor, registry_.descriptor(type_id));
    return descriptor.validate_params ? descriptor.validate_params(values) : Status();
  }
  if (kind == CallKind::Create) {
    std::string type_id;
    if (!in.get_text(type_id)) {
      return malformed();
    }
    FE_ASSIGN_OR_RETURN(const NodeFactory factory, registry_.factory(type_id));
    auto created = std::make_shared<Instance>();
    created->node = factory();
    const std::scoped_lock lock(instances_mutex_);
    if (!instances_.emplace(id, std::move(created)).second) {
      return Status(StatusCode::AlreadyExists, "instance " + std::to_string(id) + " exists");
    }
    return {};
  }
  std::shared_ptr<Instance> target = instance(id);
  if (target == nullptr) {
    return not_found_error("no node instance " + std::to_string(id));
  }
  Node& node = *target->node;
  switch (kind) {
    case CallKind::Destroy: {
      const std::scoped_lock lock(instances_mutex_);
      instances_.erase(id);
      return {};
    }
    case CallKind::Configure: {
      NodeConfig config;
      if (!in.get_text(config.instance_id) || !get_metadata(in, config.params) ||
          !get_params(in, config.values) || !in.get(config.config_epoch)) {
        return malformed();
      }
      target->instance_id = config.instance_id;
      return node.configure(config);
    }
    case CallKind::Prepare:
    case CallKind::Warmup:
    case CallKind::Start:
    case CallKind::PrepareFreeze:
    case CallKind::AbortFreeze: {
      CallConfig config;
      if (!get_config(in, config)) {
        return malformed();
      }
      if (kind == CallKind::PrepareFreeze || kind == CallKind::AbortFreeze) {
        FreezeContext ctx(target->instance_id, hooks_, nullptr, config.config);
        if (kind == CallKind::AbortFreeze) {
          node.abort_freeze(ctx);
          return {};
        }
        return node.prepare_freeze(ctx);
      }
      LifecycleContext ctx(target->instance_id, hooks_, nullptr, config.config);
      if (kind == CallKind::Start) {
        target->cancelled.store(false);
        return node.start(ctx);
      }
      return kind == CallKind::Prepare ? node.prepare(ctx) : node.warmup(ctx);
    }
    case CallKind::InitializeState: {
      CallConfig config;
      detail::RestoreView restore;
      if (!get_config(in, config) || !get_bool(in, restore.restoring) ||
          !in.get(restore.checkpoint) || !get_records(in, restore.records)) {
        return malformed();
      }
      InitializeStateContext ctx(target->instance_id, hooks_, nullptr, config.config, &restore);
      return node.initialize_state(ctx);
    }
    case CallKind::Process:
    case CallKind::Flush:
      return process(target, kind == CallKind::Flush, in, request);
    case CallKind::Snapshot:
      return snapshot(target, in, results);
    case CallKind::PrepareUpdate:
    case CallKind::AbortUpdate: {
      ConfigUpdate update;
      if (!get_update(in, update)) {
        return malformed();
      }
      if (kind == CallKind::AbortUpdate) {
        node.abort_update(update);
        return {};
      }
      return node.prepare_update(update);
    }
    case CallKind::ApplyUpdate: {
      CallConfig config;
      ConfigUpdate update;
      if (!get_config(in, config) || !get_update(in, update)) {
        return malformed();
      }
      LifecycleContext ctx(target->instance_id, hooks_, nullptr, config.config);
      return node.apply_update(ctx, update);
    }
    case CallKind::Invoke: {
      detail::OperationCall op;
      CallConfig config;
      if (!in.get_text(op.operation) || !get_params(in, op.args) || !get_config(in, config)) {
        return malformed();
      }
      op.instance_id = target->instance_id;
      op.config = config.config;
      op.hooks = &hooks_;
      OperationContext ctx = detail::OperationAccess::context(&op);
      FE_RETURN_IF_ERROR(node.invoke(ctx));
      put_params(results, op.result);
      return {};
    }
    case CallKind::Stop: {
      CallConfig config;
      std::uint8_t mode = 0;
      if (!get_config(in, config) || !in.get(mode) || mode > 2) {
        return malformed();
      }
      LifecycleContext ctx(target->instance_id, hooks_, nullptr, config.config);
      return node.stop(ctx, static_cast<StopMode>(mode));
    }
    default:
      return malformed();
  }
}

Status Host::process(const std::shared_ptr<Instance>& instance, bool flush, ByteReader& in,
                     const Incoming& request) {
  CallConfig config;
  RemoteSink sink(*this, request.call, instance);
  sink.flush_ = flush;
  std::uint32_t ports = 0;
  if (!get_config(in, config) || !in.get(sink.run_id_) || !get_bool(in, sink.cancelled_) ||
      !get_match(in, sink.match_, sink.group_id_) || !in.get(ports)) {
    return Status(StatusCode::DataLoss, "malformed process request");
  }
  sink.epoch_ = config.config->epoch;
  std::vector<std::vector<PacketRef>> inputs(ports);
  for (std::vector<PacketRef>& port : inputs) {
    std::uint32_t count = 0;
    if (!in.get(count)) {
      return Status(StatusCode::DataLoss, "malformed process request");
    }
    for (std::uint32_t i = 0; i < count; ++i) {
      PacketRef packet;
      if (!get_packet(in, request, packet)) {
        return Status(StatusCode::DataLoss, "malformed input packet");
      }
      port.push_back(std::move(packet));
    }
  }
  auto credit = std::make_shared<EmitCredit>();
  {
    const std::scoped_lock lock(credits_mutex_);
    credits_[request.call] = credit;
  }
  const Status status =
      plugin_host::run_plugin_activation(*instance->node, sink, inputs, *config.config);
  {
    const std::scoped_lock lock(credits_mutex_);
    credits_.erase(request.call);
  }
  return status;
}

Status Host::snapshot(const std::shared_ptr<Instance>& instance, ByteReader& in,
                      ByteWriter& results) {
  CallConfig config;
  auto build = std::make_shared<detail::CheckpointBuild>();
  if (!get_config(in, config) || !in.get(build->id) || !in.get(build->barrier)) {
    return Status(StatusCode::DataLoss, "malformed snapshot request");
  }
  // The records are written into a private store and returned to the engine, which writes
  // them into its own checkpoint.
  build->token = "remote";
  build->records.resize(1);
  const std::shared_ptr<StateStore> store = make_memory_state_store();
  StateNamespace ns;
  ns.graph = "remote";
  ns.node = "node";
  detail::SnapshotWriter writer(build, 0, store, ns);
  SnapshotContext ctx(instance->instance_id, hooks_, nullptr, config.config, &writer);
  FE_RETURN_IF_ERROR(instance->node->snapshot(ctx));
  StateRecords records;
  for (const detail::RecordKey& key : build->records[0]) {
    FE_ASSIGN_OR_RETURN(StateBlob data, store->read(key.key));
    records.push_back(StateRecord{key.stream_key, key.name, std::move(data)});
  }
  put_records(results, records);
  return {};
}

int Host::serve() {
  for (;;) {
    Result<Incoming> received = channel_->receive(limits_, pool_);
    if (!received.ok()) {
      if (received.status().code() == StatusCode::Unavailable) {
        // The engine went away: nothing is left to serve.
        end(kExitShutdown);
      }
      std::fprintf(stderr, "flowengine-plugin-host: %s\n", received.status().to_string().c_str());
      return kExitProtocol;
    }
    last_heard_ns_.store(detail::monotonic_ns());
    Incoming& message = *received;
    ByteReader in = message.reader();
    switch (message.type) {
      case MessageType::Ping: {
        Outgoing pong;
        pong.type = MessageType::Pong;
        pong.call = message.call;
        static_cast<void>(channel_->send(pong));
        break;
      }
      case MessageType::Shutdown:
        return kExitShutdown;
      case MessageType::Cancel: {
        std::uint64_t id = 0;
        if (!in.get(id)) {
          return kExitProtocol;
        }
        const std::shared_ptr<Instance> target = instance(id);
        if (target != nullptr) {
          target->cancelled.store(true);
          target->node->on_cancel();
        }
        break;
      }
      case MessageType::EmitAck: {
        std::uint64_t bytes = 0;
        if (!in.get(bytes)) {
          return kExitProtocol;
        }
        std::shared_ptr<EmitCredit> credit;
        {
          const std::scoped_lock lock(credits_mutex_);
          const auto it = credits_.find(message.call);
          if (it != credits_.end()) {
            credit = it->second;
          }
        }
        if (credit != nullptr) {
          {
            const std::scoped_lock lock(credit->mutex);
            credit->unacked -= std::min(bytes, credit->unacked);
          }
          credit->acked.notify_all();
        }
        break;
      }
      case MessageType::Request: {
        {
          const std::scoped_lock lock(queue_mutex_);
          queue_.push_back(std::move(message));
        }
        queue_ready_.notify_one();
        break;
      }
      default:
        std::fprintf(stderr, "flowengine-plugin-host: unexpected %s message\n",
                     message_type_name(message.type));
        return kExitProtocol;
    }
  }
}

int Host::run(const std::string& endpoint) {
  Result<platform::IpcStream> stream = platform::ipc_connect(endpoint);
  if (!stream.ok()) {
    std::fprintf(stderr, "flowengine-plugin-host: %s\n", stream.status().to_string().c_str());
    return kExitHandshake;
  }
  Result<BufferPool> pool = detail::restore_pool("plugin_host_receive", hooks_);
  if (!pool.ok()) {
    std::fprintf(stderr, "flowengine-plugin-host: %s\n", pool.status().to_string().c_str());
    return kExitHandshake;
  }
  pool_ = std::move(pool).value();
  channel_ = std::make_unique<Channel>(std::move(stream).value(), std::size_t{1} << 16U, nullptr);
  limits_.max_head = kHandshakeMaxHead;
  limits_.max_payload = 0;
  Hello hello;
  HelloReply reply;
  reply.status = handshake(hello, reply);
  Outgoing answer;
  answer.type = MessageType::HelloReply;
  put_hello_reply(answer.head, reply);
  const Status sent = channel_->send(answer);
  if (!reply.status.ok() || !sent.ok()) {
    stop_workers();
    return kExitHandshake;
  }
  last_heard_ns_.store(detail::monotonic_ns());
  if (heartbeat_timeout_ns_ > 0) {
    watching_.store(true);
    watchdog_ = std::thread(&Host::watchdog, this);
  }
  const int code = serve();
  if (code != kExitShutdown) {
    end(code);
  }
  watching_.store(false);
  if (watchdog_.joinable()) {
    watchdog_.join();
  }
  // Shutdown: the engine destroyed every instance it created.
  stop_workers();
  {
    const std::scoped_lock lock(instances_mutex_);
    instances_.clear();
  }
  loader_.reset();
  return kExitShutdown;
}

}  // namespace

int run_plugin_host(int argc, char** argv) {
  std::string endpoint;
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::string_view(argv[i]) == "--connect") {  // NOLINT(*-pointer-arithmetic)
      endpoint = argv[i + 1];                        // NOLINT(*-pointer-arithmetic)
    }
  }
  if (endpoint.empty()) {
    std::fprintf(stderr,
                 "usage: flowengine-plugin-host --connect <endpoint>\n"
                 "Started by a FlowEngine engine to run a plugin out of process.\n");
    return kExitProtocol;
  }
  // Leaked on purpose when the host ends through end(): the process is gone then.
  auto host = std::make_unique<Host>();
  return host->run(endpoint);
}

}  // namespace fe::process_plugin
