// The plugin host process. One reader thread (this process's main thread) takes every
// frame from the engine: heartbeats, cancels and Emit acknowledgements are served at once,
// Node calls go to a queue served by the worker threads, which carry the CPU placement the
// engine asked for (FR-CPU-009). Plugin node types are loaded and driven by the B7 code
// (fe::PluginLoader, the plugin node adapter): the node semantics are the same in both
// process models (FR-PLUGIN-001).
//
// A remote host (C2) serves each engine session with the same Host: a second reader thread
// takes the data channel, every Reply, Emit and Log of a call goes out on the channel its
// Request came in on, and when the engine goes away the session ends instead of the process.
// A session whose connections are lost keeps its instances for the resume window (C3): calls
// of the lost connections are stopped and their replies dropped, and when the engine comes
// back with the session token it serves new connections with the same instances.
#include "process_plugin/host.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <set>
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

#include "internal/artifact_catalog.h"
#include "internal/clock.h"
#include "internal/cpu_placement.h"
#include "internal/engine_access.h"
#include "internal/instance.h"
#include "internal/packet_codec.h"
#include "internal/state_services.h"
#include "platform/cpu.h"
#include "platform/ipc.h"
#include "platform/process.h"
#include "platform/sandbox.h"
#include "platform/sha256.h"
#include "plugin/host.h"
#include "process_plugin/protocol.h"
#include "process_plugin/rate_limiter.h"
#ifdef FE_WITH_SHM_IPC
#include "process_plugin/shm_link.h"
#endif

namespace fe::process_plugin {

// NOLINTNEXTLINE(*-avoid-non-const-global-variables): set once before any thread starts.
const char* g_host_program = "flowengine-plugin-host";

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void say(const std::string& message) noexcept {
  std::fputs((std::string(g_host_program) + ": " + message + "\n").c_str(), stderr);
}

namespace {

using detail::ByteReader;
using detail::ByteWriter;

// Longest log message forwarded to the engine.
constexpr std::size_t kMaxLogLine = std::size_t{16} << 10U;
// How long a host whose engine went away waits for the engine process to end before it
// leaves the engine's shared memory segments alone (the engine only closed the connection).
constexpr std::int64_t kOwnerExitWaitNs = 2'000'000'000;

// The call this worker thread is serving (0 outside of calls) and the channel its request
// came in on: Log messages carry the call, so the engine logs them with the context of that
// call, and travel on that channel.
thread_local std::uint64_t t_call = 0;      // NOLINT(*-avoid-non-const-global-variables)
thread_local Channel* t_channel = nullptr;  // NOLINT(*-avoid-non-const-global-variables)

// A node instance the engine created.
struct Instance {
  std::unique_ptr<Node> node;
  std::string instance_id;
  // Set by a Cancel (Node::on_cancel), cleared when a run starts.
  std::atomic<bool> cancelled{false};
};

// Unacknowledged Emit payload bytes of one Process/Flush call, and whether the call was
// stopped: its connection was lost, or it ran past the session's call time limit. Also the
// call's artifact reads (D8): the answers the engine owes, and those received for open
// transfers, by transfer (`acked` wakes their readers too).
struct EmitCredit {
  std::mutex mutex;
  std::condition_variable acked;
  std::uint64_t unacked = 0;
  std::int64_t started_ns = 0;
  std::atomic<bool> stopped{false};
  std::atomic<bool> timed_out{false};
  // The activation returned: its readers read no more. Set with `artifact_send` and `mutex`
  // held, so no artifact frame of the call follows its Reply.
  std::atomic<bool> done{false};
  // Held while an artifact frame of the call is sent (after checking `done`).
  std::mutex artifact_send;
  std::uint32_t next_transfer = 0;
  // Answers the engine owes, and ArtifactReads it has not answered: the call's read-ahead
  // credit, shared by its readers (the engine counts per call).
  std::uint32_t artifact_owed = 0;
  std::uint32_t artifact_reads = 0;
  std::map<std::uint32_t, std::deque<Incoming>> artifact_frames;
};

// A request's lifecycle context: configuration of the call.
struct CallConfig {
  std::shared_ptr<ConfigSnapshot> config = std::make_shared<ConfigSnapshot>();
};

bool get_config(ByteReader& in, CallConfig& out) {
  return in.get(out.config->epoch) && get_params(in, out.config->values);
}

// A Request and the channel it came in on (its Reply goes back there; a lost channel of a
// remote session stays alive until its last job is done).
struct Job {
  Incoming request;
  std::shared_ptr<Channel> channel;
  // Remote: the connection epoch the request came in (Host::epoch_).
  std::uint64_t epoch = 0;
};

// What a Process/Flush request says about the engine's activation.
struct Activation {
  std::uint64_t run_id = 0;
  std::uint64_t epoch = 0;
  bool flush = false;
  // The run was cancelled when the engine dispatched the activation.
  bool cancelled = false;
  MatchInfo match;
  // The bytes MatchInfo::group_id views.
  std::string group_id;
};

Status malformed(CallKind kind) {
  return {StatusCode::DataLoss, std::string("malformed ") + call_kind_name(kind) + " request"};
}

}  // namespace

class Host {
 public:
  // A plugin host process (B8) without `remote`; a remote host's session with it.
  explicit Host(const RemoteSessionSetup* remote);
  Host(const Host&) = delete;
  Host& operator=(const Host&) = delete;
  Host(Host&&) = delete;
  Host& operator=(Host&&) = delete;
  ~Host();

  // B8: connects to the engine at `endpoint` and serves it; returns the exit code.
  int run(const std::string& endpoint);
  // A remote session (RemoteSession::run()).
  int run_session(std::unique_ptr<Channel> control, const Hello& hello);
  Status attach(std::unique_ptr<Channel>& data, const Hello& hello);

  // Sends a Log message on `channel` (null: the control channel); best effort: a broken
  // channel ends the host or session anyway.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): component, then message.
  void send_log(Channel* channel, std::uint64_t call, LogLevel level, std::string_view component,
                std::string_view message) noexcept;
  // Waits for room in the call's Emit window, then sends the packet on `channel`.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): call, then port.
  Status emit(Channel& channel, std::uint64_t call, std::size_t port, const PacketRef& packet);
  // Opens the artifact `handle` names for the activation `call` (D8): asks the engine on
  // `channel` and waits for its answer.
  Result<std::unique_ptr<plugin_host::ArtifactReader>> open_artifact(
      const std::shared_ptr<Channel>& channel, std::uint64_t call,
      const std::shared_ptr<EmitCredit>& credit, const std::string& handle);
  std::shared_ptr<Instance> instance(std::uint64_t id);
  // Ends a remote session (RemoteSession::end(), a protocol violation, the watchdog): shuts
  // the channels down, cancels every instance and wakes every waiting Emit. A plugin host ends
  // its process instead (end()).
  void finish(int code) noexcept;
  // Remote: RemoteSession::resume().
  Status resume(std::unique_ptr<Channel>& control, const Hello& hello);
  bool ended() const noexcept { return ended_.load(); }

 private:
  class ForwardingSink;
  class ArtifactStream;

  // Sends an artifact frame of `credit`'s call unless the activation returned (then
  // FailedPrecondition); ArtifactOpen and ArtifactRead are owed an answer.
  static Status ask_artifact(Channel& channel, EmitCredit& credit, const Outgoing& message);
  // Takes one read of the call's read-ahead credit: waits for one when `wait` (Unavailable when
  // the call was stopped, DeadlineExceeded after the heartbeat timeout), false when none is
  // free and not `wait`.
  Result<bool> reserve_read(EmitCredit& credit, bool wait);
  // The next answer for `transfer` of `credit`'s call: Unavailable when the call was stopped
  // or the session ended, DeadlineExceeded when the engine stays silent for the heartbeat
  // timeout.
  Result<Incoming> await_artifact(EmitCredit& credit, std::uint32_t transfer);
  // An ArtifactOpened or ArtifactData: queued for its transfer's reader (dropped when the call
  // or the transfer ended). False when the engine sent what it did not owe.
  bool deliver_artifact(Incoming& message);
  // Sends the ArtifactOpen of `transfer` and reads the engine's answer: the metadata.
  Result<plugin_host::ArtifactMeta> open_transfer(Channel& channel, std::uint64_t call,
                                                  EmitCredit& credit, std::uint32_t transfer,
                                                  const std::string& handle);

  // Answers the engine's Hello (`reply` is sent whatever this returns).
  Status handshake(const Hello& hello, HelloReply& reply);
  // Remote: the session's limits (reply.limits_applied) and its bandwidth pacing.
  void apply_session_limits(const Hello& hello, HelloReply& reply);
  // The sandbox the engine asked for (D13), applied to this process; FailedPrecondition when
  // it cannot be enforced and the engine did not accept less.
  static Status apply_sandbox(const Hello& hello, HelloReply& reply);
  // A plugin host's loader options (`options`), resource limits and sandbox, before the
  // plugin's code runs.
  static Status confine(const Hello& hello, HelloReply& reply, PluginLoaderOptions& options);
  Status start_workers(const Hello& hello, HelloReply& reply);
  // The optional transport capabilities both ends have (shared memory, artifact reads).
  void settle_transport_capabilities(const Hello& hello, HelloReply& reply);
  // The codecs both ends have (reply.codecs) and the coding of the connection.
  Status settle_codecs(const Hello& hello, HelloReply& reply);
  void worker(std::uint32_t index, const detail::PlacementPlan& plan);
  // Reader loop of one channel (`data`: a remote session's data channel); returns the exit
  // code (kExitShutdown after a Shutdown).
  int serve(const std::shared_ptr<Channel>& link, bool data);
  // A channel's read failed with `status`: the exit code of serve().
  int read_failed(const Status& status);
  // A Cancel: cancels the instance it names. False when malformed.
  bool cancel(ByteReader& in);
  // An EmitAck for `call`: gives the call's Emit credit back. False when malformed.
  bool acknowledge(std::uint64_t call, ByteReader& in);
  void watchdog();
  void execute(const Job& job);
  Status call(CallKind kind, std::uint64_t id, ByteReader& in, const Job& job, ByteWriter& results);
  Status validate(ByteReader& in);
  Status create(std::uint64_t id, ByteReader& in);
  static Status configure(Instance& target, ByteReader& in);
  Status initialize_state(Instance& target, ByteReader& in);
  Status lifecycle(CallKind kind, Instance& target, ByteReader& in);
  Status update(CallKind kind, Instance& target, ByteReader& in);
  Status invoke(Instance& target, ByteReader& in, ByteWriter& results);
  Status process(const std::shared_ptr<Instance>& instance, bool flush, ByteReader& in,
                 const Job& job);
  Status snapshot(const std::shared_ptr<Instance>& instance, ByteReader& in, ByteWriter& results);
  // Waits up to the stuck timeout for the workers to finish what they run; ends the process
  // (kExitStuck) when plugin code does not return.
  void settle_workers() noexcept;
  void stop_workers() noexcept;
  void stop_watchdog() noexcept;
  // The engine is gone, hangs or broke the protocol: a plugin host ends its process at once
  // (plugin code may still run on the workers), a remote session ends itself.
  void end(int code) noexcept;
  // Answers a Hello with `reply` on `channel`.
  static Status answer(Channel& channel, const HelloReply& reply);
  // The newest protocol version this host speaks.
  std::uint32_t max_version() const noexcept {
    return remote_ && setup_.max_protocol_version != 0 ? setup_.max_protocol_version
                                                       : kProtocolVersion;
  }
  // The node types this host serves: the plugin it loaded, or a remote host's.
  const NodeRegistry& types() const noexcept { return remote_ ? *setup_.registry : registry_; }
  // The control channel (remote: it changes when the session is resumed).
  std::shared_ptr<Channel> control_channel() const;
  // Remote: shuts the session's connections down (why: `code`); the session thread then
  // waits for a resume or ends the session.
  void drop_connections(int code) noexcept;
  // Remote, on the session thread after its control connection ended: waits for the engine
  // to resume the session within the resume window. The new control channel, or null when
  // the session ends.
  std::shared_ptr<Channel> await_resume();
  // Stops the calls of the lost connections: queued requests are dropped, activations in
  // flight see cancelled() and their Emits fail.
  void abandon_calls() noexcept;
  // Waits up to `timeout_ns` for every worker to be idle.
  bool settle_calls(std::int64_t timeout_ns) noexcept;
  // Watchdog checks of a remote session's limits: the call time limit of activations and
  // the idle limit. False when the session ended.
  bool enforce_limits(std::int64_t now);

  const bool remote_;
  RemoteSessionSetup setup_;
  std::unique_ptr<ForwardingSink> sink_;
  RuntimeHooks hooks_;
  BufferPool pool_;
  // The codecs the handshake settled on (E10); read-only once it answered.
  PacketCoding coding_;
  FrameLimits limits_;
  std::uint64_t emit_window_ = 0;
  // Both ends offered kTransportArtifactRead (D8).
  bool artifact_reads_ = false;
  std::int64_t heartbeat_timeout_ns_ = 0;
  std::atomic<std::int64_t> last_heard_ns_{0};
  std::atomic<std::int64_t> data_heard_ns_{0};
  std::atomic<bool> watching_{false};
  // The HelloReply was sent: Log messages may follow.
  std::atomic<bool> serving_{false};
  std::thread watchdog_;

  // Guards the channels and the remote session's connection state below.
  mutable std::mutex link_mutex_;
  std::condition_variable link_cv_;
  std::shared_ptr<Channel> channel_;
  // Remote: the data channel and its reader.
  std::shared_ptr<Channel> data_;
  // attach() is answering a data connection.
  bool attaching_ = false;
  std::thread data_reader_;
  std::int64_t replied_at_ns_ = 0;
  // Remote: the connections were lost; the session waits for the engine to resume it.
  bool detached_ = false;
  std::int64_t detached_at_ns_ = 0;
  // Remote: a control connection that resumes the session (resume()), and its Hello.
  std::shared_ptr<Channel> resuming_;
  Hello resume_hello_;
  // Remote: the HelloReply of the handshake, answered again when the session is resumed.
  HelloReply session_reply_;
  // Remote: why the connections were dropped (0 = they broke on their own).
  std::atomic<int> drop_code_{0};
  // Remote: when the engine last sent a call or a call ended (the idle limit).
  std::atomic<std::int64_t> last_call_ns_{0};
  // Remote: the connection epoch, advanced when the calls of lost connections are abandoned.
  std::atomic<std::uint64_t> epoch_{0};
  // Remote: the session's bandwidth limit, per direction.
  std::unique_ptr<RateLimiter> inbound_;
  std::unique_ptr<RateLimiter> outbound_;
  // Remote: the session ended (finish()).
  std::atomic<bool> ended_{false};
  std::atomic<int> end_code_{kExitShutdown};

  NodeRegistry registry_;
  std::unique_ptr<PluginLoader> loader_;

  std::mutex instances_mutex_;
  std::map<std::uint64_t, std::shared_ptr<Instance>> instances_;
  std::mutex credits_mutex_;
  std::map<std::uint64_t, std::shared_ptr<EmitCredit>> credits_;

  std::mutex queue_mutex_;
  std::condition_variable queue_ready_;
  std::deque<Job> queue_;
  bool stopping_ = false;
  // Jobs being executed.
  std::uint32_t busy_ = 0;
  std::condition_variable idle_;
  std::vector<std::thread> workers_;

  // Worker placement results, collected before the HelloReply.
  std::mutex placement_mutex_;
  std::condition_variable placed_;
  std::uint32_t placed_count_ = 0;
  std::vector<detail::WorkerPlacement> placements_;
};

// Sends the plugin's log records to the engine.
class Host::ForwardingSink final : public LogSink {
 public:
  explicit ForwardingSink(Host& host) noexcept : host_(host) {}
  void write(const LogRecord& record) noexcept override {
    host_.send_log(t_channel, t_call, record.level, record.component, record.message);
  }

 private:
  Host& host_;
};

namespace {

// The engine's activation as the plugin sees it.
class RemoteSink final : public plugin_host::ActivationSink {
 public:
  RemoteSink(Host& host, std::shared_ptr<Channel> channel, std::uint64_t call,
             std::shared_ptr<Instance> instance, const Activation& activation,
             std::shared_ptr<EmitCredit> credit) noexcept
      : host_(host),
        link_(std::move(channel)),
        channel_(*link_),
        call_(call),
        instance_(std::move(instance)),
        activation_(activation),
        credit_ptr_(std::move(credit)),
        credit_(*credit_ptr_) {}

  void log(LogLevel level, std::string_view message) const noexcept override {
    host_.send_log(&channel_, call_, level, instance_->instance_id, message);
  }
  std::uint64_t run_id() const noexcept override { return activation_.run_id; }
  std::uint64_t config_epoch() const noexcept override { return activation_.epoch; }
  bool is_flush() const noexcept override { return activation_.flush; }
  const MatchInfo& match() const noexcept override { return activation_.match; }
  Status emit(std::size_t port, const PacketRef& packet) override {
    if (packet == nullptr) {
      return invalid_argument_error("emit: empty packet");
    }
    return host_.emit(channel_, call_, port, packet);
  }
  bool cancelled() const noexcept override {
    return activation_.cancelled || instance_->cancelled.load() || credit_.stopped.load();
  }
  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  void source_done() noexcept override {
    Outgoing message;
    message.type = MessageType::SourceDone;
    message.call = call_;
    static_cast<void>(channel_.send(message));
  }
  Status report_position(const SourcePosition& position) override {
    Outgoing message;
    message.type = MessageType::Position;
    message.call = call_;
    message.head.put(position.offset);
    message.head.put(position.range_begin);
    message.head.put(position.range_end);
    message.head.put(position.total);
    return channel_.send(message);
  }
  Result<std::unique_ptr<plugin_host::ArtifactReader>> open_artifact(
      std::string_view handle) override {
    return host_.open_artifact(link_, call_, credit_ptr_, std::string(handle));
  }

 private:
  Host& host_;
  std::shared_ptr<Channel> link_;
  Channel& channel_;
  std::uint64_t call_;
  std::shared_ptr<Instance> instance_;
  const Activation& activation_;
  std::shared_ptr<EmitCredit> credit_ptr_;
  const EmitCredit& credit_;
};

// Lowercase hex of a SHA-256 digest (ArtifactInfo::sha256).
std::string hex_text(const platform::Sha256Digest& digest) {
  static constexpr std::string_view kDigits = "0123456789abcdef";
  std::string out;
  out.reserve(digest.size() * 2);
  for (const std::uint8_t byte : digest) {
    out.push_back(kDigits[byte >> 4U]);
    out.push_back(kDigits[byte & 0x0FU]);
  }
  return out;
}

}  // namespace

Host::Host(const RemoteSessionSetup* remote)
    : remote_(remote != nullptr), sink_(std::make_unique<ForwardingSink>(*this)) {
  if (remote != nullptr) {
    setup_ = *remote;
  }
  hooks_.log_sink = sink_.get();
}

// A plugin host ends through end() or after run(); a remote session after run_session(),
// which leaves nothing running.
Host::~Host() {
  finish(kExitShutdown);
  stop_watchdog();
  if (data_reader_.joinable()) {
    data_reader_.join();
  }
  stop_workers();
}

std::shared_ptr<Channel> Host::control_channel() const {
  const std::scoped_lock lock(link_mutex_);
  return channel_;
}

// Allocation failure terminates (no exceptions); component, then message.
// NOLINTNEXTLINE(bugprone-exception-escape, bugprone-easily-swappable-parameters)
void Host::send_log(Channel* channel, std::uint64_t call, LogLevel level,
                    std::string_view component, std::string_view message) noexcept {
  if (!serving_.load()) {
    // Before the handshake ended the engine expects nothing but the HelloReply.
    say(std::string(component) + ": " + std::string(message));
    return;
  }
  // Long lines are cut to stay well inside the message limit.
  const std::size_t room = std::min<std::size_t>(kMaxLogLine, limits_.max_head / 2);
  Outgoing out;
  out.type = MessageType::Log;
  out.call = call;
  out.head.put(static_cast<std::uint8_t>(level));
  out.head.put_text(std::string(component.substr(0, room / 4)));
  out.head.put_text(std::string(message.substr(0, room)));
  if (channel != nullptr) {
    static_cast<void>(channel->send(out));
  } else if (const std::shared_ptr<Channel> control = control_channel()) {
    static_cast<void>(control->send(out));
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): call, then port.
Status Host::emit(Channel& channel, std::uint64_t call, std::size_t port, const PacketRef& packet) {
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
  put_packet(message, *packet, &coding_);
  FE_RETURN_IF_ERROR(check_limits(message, limits_));
  std::uint64_t payload = 0;
  for (const BufferView& view : message.payloads) {
    payload += view.length();
  }
  // The engine counts the same cost when the frame arrives and acknowledges it.
  const std::uint64_t bytes =
      frame_cost((message.payloads.size() * sizeof(std::uint64_t)) + message.head.bytes().size(),
                 payload, message.payloads.size());
  {
    // Bounded: at most the window's bytes are unacknowledged (one larger packet alone).
    std::unique_lock lock(credit->mutex);
    credit->acked.wait(lock, [&] {
      return ended_.load() || credit->stopped.load() || credit->unacked == 0 ||
             credit->unacked + bytes <= emit_window_;
    });
    if (ended_.load() || credit->stopped.load()) {
      return {StatusCode::Unavailable,
              "the activation was stopped: its engine session ended, "
              "its connection was lost or it ran too long"};
    }
    credit->unacked += bytes;
  }
  if (outbound_ != nullptr &&
      !outbound_->take(payload, [&] { return ended_.load() || credit->stopped.load(); })) {
    return {StatusCode::Unavailable,
            "the activation was stopped while paced to the session's "
            "bandwidth limit"};
  }
  return channel.send(message);
}

std::shared_ptr<Instance> Host::instance(std::uint64_t id) {
  const std::scoped_lock lock(instances_mutex_);
  const auto it = instances_.find(id);
  return it != instances_.end() ? it->second : nullptr;
}

void Host::end(int code) noexcept {
  if (!remote_) {
    // Plugin code may still run on the workers: end the process without unwinding them.
    std::fflush(stderr);
    std::_Exit(code);
  }
  finish(code);
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void Host::finish(int code) noexcept {
  if (ended_.exchange(true)) {
    return;
  }
  end_code_.store(code);
  {
    const std::scoped_lock lock(link_mutex_);
    for (const std::shared_ptr<Channel>* channel : {&channel_, &data_, &resuming_}) {
      if (*channel != nullptr) {
        (*channel)->shutdown();
      }
    }
  }
  link_cv_.notify_all();
  {
    // Queued calls are dropped: nobody waits for their replies.
    const std::scoped_lock lock(queue_mutex_);
    queue_.clear();
  }
  std::vector<std::shared_ptr<Instance>> instances;
  {
    const std::scoped_lock lock(instances_mutex_);
    for (const auto& [id, instance] : instances_) {
      instances.push_back(instance);
    }
  }
  for (const std::shared_ptr<Instance>& instance : instances) {
    instance->cancelled.store(true);
    instance->node->on_cancel();
  }
  std::vector<std::shared_ptr<EmitCredit>> credits;
  {
    const std::scoped_lock lock(credits_mutex_);
    for (const auto& [call, credit] : credits_) {
      credits.push_back(credit);
    }
  }
  for (const std::shared_ptr<EmitCredit>& credit : credits) {
    // Under the credit's lock, so a waiter cannot miss the wake-up between its check and
    // its wait.
    {
      const std::scoped_lock lock(credit->mutex);
    }
    credit->acked.notify_all();
  }
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void Host::drop_connections(int code) noexcept {
  int none = 0;
  drop_code_.compare_exchange_strong(none, code);
  const std::scoped_lock lock(link_mutex_);
  for (const std::shared_ptr<Channel>* channel : {&channel_, &data_}) {
    if (*channel != nullptr) {
      (*channel)->shutdown();
    }
  }
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void Host::abandon_calls() noexcept {
  // Calls of the old epoch that are dequeued but not registered yet stop when they register.
  epoch_.fetch_add(1);
  {
    const std::scoped_lock lock(queue_mutex_);
    queue_.clear();
  }
  std::vector<std::shared_ptr<EmitCredit>> credits;
  {
    const std::scoped_lock lock(credits_mutex_);
    for (const auto& [call, credit] : credits_) {
      credits.push_back(credit);
    }
  }
  for (const std::shared_ptr<EmitCredit>& credit : credits) {
    {
      const std::scoped_lock lock(credit->mutex);
      credit->stopped.store(true);
    }
    credit->acked.notify_all();
  }
}

bool Host::settle_calls(std::int64_t timeout_ns) noexcept {
  std::unique_lock lock(queue_mutex_);
  return idle_.wait_for(lock, std::chrono::nanoseconds(timeout_ns), [this] { return busy_ == 0; });
}

Status Host::answer(Channel& channel, const HelloReply& reply) {
  Outgoing message;
  message.type = MessageType::HelloReply;
  put_hello_reply(message.head, reply);
  return channel.send(message);
}

void Host::apply_session_limits(const Hello& hello, HelloReply& reply) {
  reply.limits_applied = setup_.host_limits;
  reply.limits_unsupported = setup_.host_limits_unsupported;
  if (setup_.bandwidth_bytes_per_s != 0) {
    reply.limits_applied.push_back("bandwidth: " + std::to_string(setup_.bandwidth_bytes_per_s) +
                                   " bytes/s each way (per session)");
    inbound_ = std::make_unique<RateLimiter>(setup_.bandwidth_bytes_per_s);
    outbound_ = std::make_unique<RateLimiter>(setup_.bandwidth_bytes_per_s);
  }
  if (setup_.max_call_ns != 0) {
    reply.limits_applied.push_back("call time: " + std::to_string(setup_.max_call_ns / 1'000'000) +
                                   " ms per activation (per session)");
  }
  if (setup_.idle_timeout_ns != 0) {
    reply.limits_applied.push_back("idle: " + std::to_string(setup_.idle_timeout_ns / 1'000'000) +
                                   " ms without calls ends the session (per session)");
  }
  reply.limits_applied.push_back(
      "resume window: " + std::to_string(setup_.resume_window_ns / 1'000'000) +
      " ms (per session)");
  if (hello.max_memory_bytes != 0) {
    reply.limits_unsupported.emplace_back(
        "memory: a remote host applies its operator's limit, not an engine's");
  }
  if (hello.max_cpu_time_ns != 0) {
    reply.limits_unsupported.emplace_back(
        "cpu time: a remote host applies its operator's limit, not an engine's");
  }
  if (hello.sandbox_level != 0) {
    reply.sandbox_unsupported.emplace_back(
        "sandbox: a remote host runs under its operator's confinement, not an engine's");
  }
  const std::array<std::pair<std::uint64_t, const char*>, 4> others{
      {{hello.max_open_files, "open files"},
       {hello.max_file_bytes, "file size"},
       {hello.max_processes, "processes"},
       {hello.max_cpu_millicores, "cpu bandwidth"}}};
  for (const auto& [value, name] : others) {
    if (value != 0) {
      reply.limits_unsupported.push_back(std::string(name) +
                                         ": a remote host applies its operator's limit, not an "
                                         "engine's");
    }
  }
}

Status Host::apply_sandbox(const Hello& hello, HelloReply& reply) {
  if (hello.sandbox_level == 0) {
    return {};
  }
  platform::SandboxPolicy policy;
  policy.level =
      static_cast<platform::SandboxLevel>(std::min<std::uint8_t>(hello.sandbox_level, 2));
  policy.network =
      static_cast<platform::SandboxNetwork>(std::min<std::uint8_t>(hello.sandbox_network, 2));
  policy.scratch_dir = hello.sandbox_scratch_dir;
  policy.read_paths = hello.sandbox_read_paths;
  // The library's SHA-256 is checked after the sandbox is in place (Linux: through AF_ALG).
  policy.kernel_crypto = hello.has_allowlist;
  // Strict reads: the plugin's directory (its library and what it loads next to it) and the
  // host's (the program and the libraries installed with it).
  std::error_code ec;
  for (const std::string& path : {hello.library, platform::current_executable_path()}) {
    if (path.empty()) {
      continue;
    }
    const std::filesystem::path canonical =
        std::filesystem::weakly_canonical(std::filesystem::u8path(path), ec);
    if (!ec) {
      policy.read_paths.push_back(canonical.parent_path().u8string());
    }
  }
  const platform::SandboxReport report = platform::apply_sandbox_to_self(policy);
  reply.sandbox_level = report.applied.empty() ? 0 : static_cast<std::uint8_t>(policy.level);
  reply.sandbox_applied = report.applied;
  reply.sandbox_unsupported = report.unsupported;
  if (report.enforced || hello.sandbox_degrade) {
    return {};
  }
  std::string message = "the sandbox cannot be enforced on this host:";
  for (const std::string& line : report.unsupported) {
    message += " " + line + ";";
  }
  message.back() = ' ';
  return failed_precondition_error(message +
                                   "(SandboxFailurePolicy::Degrade runs with what applies)");
}

Status Host::confine(const Hello& hello, HelloReply& reply, PluginLoaderOptions& options) {
  options.allow_dynamic_loading = hello.allow_dynamic_loading;
  if (hello.has_allowlist) {
    options.sha256_allowlist = hello.allowlist;
  }
  options.require_matching_build_mode = hello.require_matching_build_mode;
  // Resource limits first: the plugin's code runs under them (FR-SEC-009).
  platform::ProcessLimits limits;
  limits.memory_bytes = hello.max_memory_bytes;
  limits.cpu_time_ns = hello.max_cpu_time_ns;
  limits.open_files = hello.max_open_files;
  limits.file_bytes = hello.max_file_bytes;
  limits.processes = hello.max_processes;
  limits.cpu_millicores = hello.max_cpu_millicores;
  const platform::LimitReport applied = platform::apply_limits_to_self(limits);
  reply.limits_applied = applied.applied;
  reply.limits_unsupported = applied.unsupported;
  // Then the sandbox (D13): before the workers start (a user namespace needs a single
  // thread) and before the plugin's library is loaded.
  return apply_sandbox(hello, reply);
}

Status Host::handshake(const Hello& hello, HelloReply& reply) {
  reply.pid = platform::current_process_id();
  if (hello.max_version < kOldestProtocolVersion || hello.min_version > max_version() ||
      hello.min_version > hello.max_version) {
    return failed_precondition_error("protocol version mismatch: the engine speaks versions " +
                                     std::to_string(hello.min_version) + " to " +
                                     std::to_string(hello.max_version) + ", this plugin host " +
                                     std::to_string(kOldestProtocolVersion) + " to " +
                                     std::to_string(max_version()));
  }
  if (remote_ && hello.max_version < kSessionFieldsVersion) {
    return failed_precondition_error(
        "a remote host needs protocol version " + std::to_string(kSessionFieldsVersion) +
        " or later; the engine speaks up to " + std::to_string(hello.max_version));
  }
  if (remote_ && hello.channel != ChannelRole::Control) {
    return failed_precondition_error("a session starts with its control connection");
  }
  reply.version = std::min(hello.max_version, max_version());
  if (hello.max_message_bytes == 0 || hello.emit_window == 0 ||
      hello.max_message_bytes > kMaxMessageBytes) {
    return invalid_argument_error("Hello without message limits");
  }
  limits_.max_head = static_cast<std::size_t>(hello.max_message_bytes);
  limits_.max_payload = hello.max_message_bytes;
  emit_window_ = hello.emit_window;
  heartbeat_timeout_ns_ = hello.heartbeat_timeout_ns;
  channel_->set_chunk_bytes(static_cast<std::size_t>(hello.chunk_bytes));
  // From version 6 payloads travel as checksummed chunks (E3); an older engine gets none.
  channel_->set_chunk_checksums(reply.version >= kChunkChecksumVersion);
  // Sent from version 2. The host has no message limit of its own yet: it accepts the
  // engine's. Payloads are copied unless both ends share memory (C13; never a remote host).
  reply.transport = channel_->transport_kind();
  settle_transport_capabilities(hello, reply);
  reply.max_message_bytes = hello.max_message_bytes;
  reply.session = setup_.session;

  PluginLoaderOptions options;
  if (remote_) {
    // The host's operator sets a remote host's limits and chooses its plugin; the engine
    // cannot (its process limits are for the plugin hosts it starts).
    apply_session_limits(hello, reply);
  } else {
    FE_RETURN_IF_ERROR(confine(hello, reply, options));
  }

  FE_RETURN_IF_ERROR(start_workers(hello, reply));

  PluginInfo info = setup_.plugin;
  if (!remote_) {
    loader_ = std::make_unique<PluginLoader>(registry_, std::move(options));
    FE_ASSIGN_OR_RETURN(info, loader_->load(hello.library));
  }
  reply.name = info.name;
  reply.version_text = info.version;
  reply.vendor = info.vendor;
  reply.path = info.path;
  reply.sha256 = info.sha256;
  reply.abi_version = info.abi_version;
  reply.capabilities = {"cancel", "checkpoint", "operations", "config-update", "freeze"};
  for (const std::string& type_id : info.node_types) {
    FE_ASSIGN_OR_RETURN(NodeDescriptor descriptor, types().descriptor(type_id));
    const bool has_validator = static_cast<bool>(descriptor.validate_params);
    reply.types.push_back(RemoteType{std::move(descriptor), has_validator});
  }
  return settle_codecs(hello, reply);
}

void Host::settle_transport_capabilities(const Hello& hello, HelloReply& reply) {
#ifdef FE_WITH_SHM_IPC
  if (!remote_ && (hello.transport_capabilities & kTransportSharedMemory) != 0 &&
      shared_memory_offered(reply.transport)) {
    reply.transport_capabilities |= kTransportSharedMemory;
  }
#endif
  // Artifact reads (D8): every host of this version, over any transport.
  if ((hello.transport_capabilities & kTransportArtifactRead) != 0) {
    reply.transport_capabilities |= kTransportArtifactRead;
    artifact_reads_ = true;
  }
}

Status Host::settle_codecs(const Hello& hello, HelloReply& reply) {
  // Codecs (E10, version 8): of those offered, the ones this host has too (same name and
  // version), in the engine's order. Payloads through shared memory are never encoded.
  std::vector<std::shared_ptr<const Codec>> mine;
  if (reply.version >= kCodecFieldsVersion) {
    for (const CodecOffer& offer : hello.codecs) {
      const std::shared_ptr<const Codec> codec = types().codecs().find(offer.name);
      const bool repeated = std::any_of(reply.codecs.begin(), reply.codecs.end(),
                                        [&](const CodecOffer& c) { return c.name == offer.name; });
      if (codec != nullptr && codec->version() == offer.version && !repeated) {
        reply.codecs.push_back(offer);
        mine.push_back(codec);
      }
    }
  }
  const bool shared = (reply.transport_capabilities & kTransportSharedMemory) != 0;
  FE_ASSIGN_OR_RETURN(
      coding_,
      negotiate_coding(reply.version, mine, reply.codecs, hello.codec_bindings, !shared,
                       limits_.max_payload, remote_ ? "remote_host_codec" : "plugin_host_codec"));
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
    // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates.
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
    Job job;
    {
      std::unique_lock lock(queue_mutex_);
      queue_ready_.wait(lock, [this] { return stopping_ || !queue_.empty(); });
      if (queue_.empty()) {
        return;
      }
      job = std::move(queue_.front());
      queue_.pop_front();
      ++busy_;
    }
    execute(job);
    {
      const std::scoped_lock lock(queue_mutex_);
      --busy_;
    }
    idle_.notify_all();
  }
}

void Host::settle_workers() noexcept {
  std::unique_lock lock(queue_mutex_);
  if (!idle_.wait_for(lock, std::chrono::nanoseconds(setup_.stuck_timeout_ns),
                      [this] { return busy_ == 0; })) {
    say("plugin code did not return " + std::to_string(setup_.stuck_timeout_ns / 1'000'000) +
        " ms after its session ended; exiting");
    std::fflush(stderr);
    std::_Exit(kExitStuck);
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

void Host::stop_watchdog() noexcept {
  watching_.store(false);
  if (watchdog_.joinable()) {
    watchdog_.join();
  }
}

void Host::watchdog() {
  // The engine pings every heartbeat interval on each channel; silence beyond the timeout
  // means it hangs or is gone without closing the stream.
  const std::int64_t timeout = heartbeat_timeout_ns_;
  while (watching_.load()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const std::int64_t now = detail::monotonic_ns();
    bool attached = true;
    bool detached = false;
    std::int64_t detached_at = 0;
    std::int64_t replied_at = 0;
    if (remote_) {
      const std::scoped_lock lock(link_mutex_);
      attached = data_ != nullptr;
      detached = detached_;
      detached_at = detached_at_ns_;
      replied_at = replied_at_ns_;
    }
    if (detached) {
      if (now - detached_at > setup_.resume_window_ns) {
        say("the engine did not resume the session within " +
            std::to_string(setup_.resume_window_ns / 1'000'000) + " ms; ending it");
        finish(kSessionLost);
        return;
      }
      continue;
    }
    if (!attached && now - replied_at > setup_.attach_timeout_ns) {
      say("the engine did not open its data connection within " +
          std::to_string(setup_.attach_timeout_ns / 1'000'000) + " ms; ending the session");
      end(kExitHandshake);
      return;
    }
    const std::int64_t heard = attached && remote_
                                   ? std::min(last_heard_ns_.load(), data_heard_ns_.load())
                                   : last_heard_ns_.load();
    if (timeout > 0 && now - heard > timeout) {
      if (!remote_) {
        say("no heartbeat from the engine, exiting");
        end(kExitHeartbeat);
        return;
      }
      // The session may still be resumed: its connections go, not its instances.
      say("no heartbeat from the engine; dropping its connections");
      last_heard_ns_.store(now);
      data_heard_ns_.store(now);
      drop_connections(kExitHeartbeat);
      continue;
    }
    // A session still waiting for its data connection is in its handshake, not idle: the
    // attach timeout above bounds that wait.
    if (remote_ && attached && !enforce_limits(now)) {
      return;
    }
  }
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
bool Host::enforce_limits(std::int64_t now) {
  if (setup_.max_call_ns > 0) {
    std::vector<std::shared_ptr<EmitCredit>> overdue;
    {
      const std::scoped_lock lock(credits_mutex_);
      for (const auto& [call, credit] : credits_) {
        if (!credit->timed_out.load() && now - credit->started_ns > setup_.max_call_ns) {
          overdue.push_back(credit);
        }
      }
    }
    for (const std::shared_ptr<EmitCredit>& credit : overdue) {
      {
        const std::scoped_lock lock(credit->mutex);
        credit->timed_out.store(true);
        credit->stopped.store(true);
      }
      credit->acked.notify_all();
    }
  }
  if (setup_.idle_timeout_ns > 0 && now - last_call_ns_.load() > setup_.idle_timeout_ns) {
    bool idle = false;
    {
      const std::scoped_lock lock(queue_mutex_);
      idle = busy_ == 0 && queue_.empty();
    }
    if (idle) {
      say("no call for " + std::to_string(setup_.idle_timeout_ns / 1'000'000) +
          " ms (the session's idle limit); ending the session");
      finish(kSessionIdle);
      return false;
    }
  }
  return true;
}

void Host::execute(const Job& job) {
  const Incoming& request = job.request;
  ByteReader in = request.reader();
  std::uint16_t raw_kind = 0;
  std::uint64_t id = 0;
  ByteWriter results;
  Status status;
  t_call = request.call;
  t_channel = job.channel.get();
  if (!in.get(raw_kind) || raw_kind > kMaxCallKind || !in.get(id)) {
    status = Status(StatusCode::DataLoss, "malformed request");
  } else {
    // A write past the file size limit ends the host in the thread that wrote, before the
    // plugin can report the failed write as its own error.
    const platform::FileSizeSignalScope file_size_signal;
    status = call(static_cast<CallKind>(raw_kind), id, in, job, results);
  }
  t_call = 0;
  t_channel = nullptr;
  Outgoing reply;
  reply.type = MessageType::Reply;
  reply.call = request.call;
  put_status(reply.head, status);
  if (status.ok()) {
    reply.head.put_raw(results.bytes().data(), results.bytes().size());
    // A result too large for the channel (e.g. huge state records) fails the call.
    const Status fits = check_limits(reply, limits_);
    if (!fits.ok()) {
      reply.head = ByteWriter();
      put_status(reply.head, fits);
    }
  }
  // A remote session's lost channel is noticed by its reader: the reply is dropped.
  if (!job.channel->send(reply).ok() && !remote_) {
    end(kExitShutdown);
  }
  if (remote_) {
    last_call_ns_.store(detail::monotonic_ns());
  }
}

Status Host::call(CallKind kind, std::uint64_t id, ByteReader& in, const Job& job,
                  ByteWriter& results) {
  switch (kind) {
    case CallKind::ValidateParams:
      return validate(in);
    case CallKind::Create:
      return create(id, in);
    case CallKind::Destroy: {
      const std::scoped_lock lock(instances_mutex_);
      return instances_.erase(id) != 0 ? Status()
                                       : not_found_error("no node instance " + std::to_string(id));
    }
    default:
      break;
  }
  const std::shared_ptr<Instance> target = instance(id);
  if (target == nullptr) {
    return not_found_error("no node instance " + std::to_string(id));
  }
  switch (kind) {
    case CallKind::Configure:
      return configure(*target, in);
    case CallKind::Process:
    case CallKind::Flush:
      return process(target, kind == CallKind::Flush, in, job);
    case CallKind::Snapshot:
      return snapshot(target, in, results);
    case CallKind::InitializeState:
      return initialize_state(*target, in);
    case CallKind::PrepareUpdate:
    case CallKind::AbortUpdate:
    case CallKind::ApplyUpdate:
      return update(kind, *target, in);
    case CallKind::Invoke:
      return invoke(*target, in, results);
    default:
      return lifecycle(kind, *target, in);
  }
}

Status Host::validate(ByteReader& in) {
  std::string type_id;
  ParamSet values;
  if (!in.get_text(type_id) || !get_params(in, values)) {
    return malformed(CallKind::ValidateParams);
  }
  FE_ASSIGN_OR_RETURN(const NodeDescriptor descriptor, types().descriptor(type_id));
  return descriptor.validate_params ? descriptor.validate_params(values) : Status();
}

Status Host::create(std::uint64_t id, ByteReader& in) {
  std::string type_id;
  if (!in.get_text(type_id)) {
    return malformed(CallKind::Create);
  }
  FE_ASSIGN_OR_RETURN(const NodeFactory factory, types().factory(type_id));
  auto created = std::make_shared<Instance>();
  created->node = factory();
  const std::scoped_lock lock(instances_mutex_);
  if (!instances_.emplace(id, std::move(created)).second) {
    return {StatusCode::AlreadyExists, "instance " + std::to_string(id) + " exists"};
  }
  return {};
}

Status Host::configure(Instance& target, ByteReader& in) {
  NodeConfig config;
  if (!in.get_text(config.instance_id) || !get_metadata(in, config.params) ||
      !get_params(in, config.values) || !in.get(config.config_epoch)) {
    return malformed(CallKind::Configure);
  }
  target.instance_id = config.instance_id;
  return target.node->configure(config);
}

Status Host::initialize_state(Instance& target, ByteReader& in) {
  CallConfig config;
  detail::RestoreView restore;
  if (!get_config(in, config) || !get_bool(in, restore.restoring) || !in.get(restore.checkpoint) ||
      !get_records(in, restore.records)) {
    return malformed(CallKind::InitializeState);
  }
  InitializeStateContext ctx(target.instance_id, hooks_, nullptr, config.config, &restore);
  return target.node->initialize_state(ctx);
}

// Prepare, Warmup, Start, Stop, PrepareFreeze, AbortFreeze.
Status Host::lifecycle(CallKind kind, Instance& target, ByteReader& in) {
  CallConfig config;
  if (!get_config(in, config)) {
    return malformed(kind);
  }
  Node& node = *target.node;
  switch (kind) {
    case CallKind::Prepare:
    case CallKind::Warmup:
    case CallKind::Start: {
      LifecycleContext ctx(target.instance_id, hooks_, nullptr, config.config);
      if (kind == CallKind::Start) {
        target.cancelled.store(false);
        return node.start(ctx);
      }
      return kind == CallKind::Prepare ? node.prepare(ctx) : node.warmup(ctx);
    }
    case CallKind::Stop: {
      std::uint8_t mode = 0;
      if (!in.get(mode) || mode > static_cast<std::uint8_t>(StopMode::Abort)) {
        return malformed(kind);
      }
      LifecycleContext ctx(target.instance_id, hooks_, nullptr, config.config);
      return node.stop(ctx, static_cast<StopMode>(mode));
    }
    case CallKind::PrepareFreeze:
    case CallKind::AbortFreeze: {
      FreezeContext ctx(target.instance_id, hooks_, nullptr, config.config);
      if (kind == CallKind::AbortFreeze) {
        node.abort_freeze(ctx);
        return {};
      }
      return node.prepare_freeze(ctx);
    }
    default:
      return malformed(kind);
  }
}

Status Host::update(CallKind kind, Instance& target, ByteReader& in) {
  CallConfig config;
  ConfigUpdate update;
  if ((kind == CallKind::ApplyUpdate && !get_config(in, config)) || !get_update(in, update)) {
    return malformed(kind);
  }
  Node& node = *target.node;
  if (kind == CallKind::AbortUpdate) {
    node.abort_update(update);
    return {};
  }
  if (kind == CallKind::PrepareUpdate) {
    return node.prepare_update(update);
  }
  LifecycleContext ctx(target.instance_id, hooks_, nullptr, config.config);
  return node.apply_update(ctx, update);
}

Status Host::invoke(Instance& target, ByteReader& in, ByteWriter& results) {
  detail::OperationCall op;
  CallConfig config;
  if (!in.get_text(op.operation) || !get_params(in, op.args) || !get_config(in, config)) {
    return malformed(CallKind::Invoke);
  }
  op.instance_id = target.instance_id;
  op.config = config.config;
  op.hooks = &hooks_;
  OperationContext ctx = detail::OperationAccess::context(&op);
  FE_RETURN_IF_ERROR(target.node->invoke(ctx));
  put_params(results, op.result);
  return {};
}

Status Host::process(const std::shared_ptr<Instance>& instance, bool flush, ByteReader& in,
                     const Job& job) {
  const Incoming& request = job.request;
  CallConfig config;
  Activation activation;
  activation.flush = flush;
  std::uint32_t ports = 0;
  if (!get_config(in, config) || !in.get(activation.run_id) ||
      !get_bool(in, activation.cancelled) ||
      !get_match(in, activation.match, activation.group_id) || !in.get(ports)) {
    return {StatusCode::DataLoss, "malformed process request"};
  }
  activation.epoch = config.config->epoch;
  if (ports > in.remaining()) {
    return {StatusCode::DataLoss, "malformed process request"};
  }
  std::vector<std::vector<PacketRef>> inputs(ports);
  for (std::vector<PacketRef>& port : inputs) {
    std::uint32_t count = 0;
    if (!in.get(count)) {
      return {StatusCode::DataLoss, "malformed process request"};
    }
    for (std::uint32_t i = 0; i < count; ++i) {
      PacketRef packet;
      if (!get_packet(in, request, packet, &coding_, &pool_)) {
        return {StatusCode::DataLoss, "malformed input packet"};
      }
      port.push_back(std::move(packet));
    }
  }
  auto credit = std::make_shared<EmitCredit>();
  credit->started_ns = detail::monotonic_ns();
  {
    const std::scoped_lock lock(credits_mutex_);
    credits_[request.call] = credit;
    // A call of lost connections (abandon_calls() ran since it came in) is stopped at once.
    if (job.epoch != epoch_.load()) {
      credit->stopped.store(true);
    }
  }
  RemoteSink sink(*this, job.channel, request.call, instance, activation, credit);
  Status status;
  // The session's bandwidth limit paces the inputs the plugin takes (FR-SEC-009); with the
  // engine's credit window this bounds what crosses the link.
  if (inbound_ != nullptr && !inbound_->take(request.payload_bytes, [&] {
        return ended_.load() || credit->stopped.load();
      })) {
    status = Status(StatusCode::Unavailable,
                    "the activation was stopped while paced to the "
                    "session's bandwidth limit");
  } else {
    status = plugin_host::run_plugin_activation(*instance->node, sink, inputs, *config.config);
  }
  {
    const std::scoped_lock lock(credits_mutex_);
    credits_.erase(request.call);
  }
  {
    // Readers the plugin kept read no more; the engine closed its side with the call.
    const std::scoped_lock send(credit->artifact_send);
    const std::scoped_lock lock(credit->mutex);
    credit->done.store(true);
    credit->artifact_frames.clear();
  }
  credit->acked.notify_all();
  if (credit->timed_out.load()) {
    return {StatusCode::DeadlineExceeded,
            "the activation ran longer than the remote host's call time limit of " +
                std::to_string(setup_.max_call_ns / 1'000'000) +
                " ms (per session) and was cancelled"};
  }
  return status;
}

Status Host::snapshot(const std::shared_ptr<Instance>& instance, ByteReader& in,
                      ByteWriter& results) {
  CallConfig config;
  auto build = std::make_shared<detail::CheckpointBuild>();
  if (!get_config(in, config) || !in.get(build->id) || !in.get(build->barrier)) {
    return {StatusCode::DataLoss, "malformed snapshot request"};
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

int Host::read_failed(const Status& status) {
  if (remote_) {
    // The engine closed or lost the connection, or broke the protocol.
    if (status.code() == StatusCode::Unavailable) {
      return kSessionLost;
    }
    say(status.to_string());
    return kExitProtocol;
  }
  if (status.code() == StatusCode::Unavailable) {
    // The engine went away: nothing is left to serve. Once it has ended, its shared memory
    // segments are removed here (C13), since it could not.
    channel_->peer_lost(kOwnerExitWaitNs);
    end(kExitShutdown);
  }
  say(status.to_string());
  return kExitProtocol;
}

bool Host::cancel(ByteReader& in) {
  std::uint64_t id = 0;
  if (!in.get(id)) {
    return false;
  }
  const std::shared_ptr<Instance> target = instance(id);
  if (target != nullptr) {
    target->cancelled.store(true);
    target->node->on_cancel();
  }
  return true;
}

bool Host::acknowledge(std::uint64_t call, ByteReader& in) {
  std::uint64_t bytes = 0;
  if (!in.get(bytes)) {
    return false;
  }
  std::shared_ptr<EmitCredit> credit;
  {
    const std::scoped_lock lock(credits_mutex_);
    const auto it = credits_.find(call);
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
  return true;
}

// An artifact the plugin reads (D8): the content is pulled from the engine in chunks, at most
// kArtifactReadsInFlight reads ahead (the credit), and verified against the checksums when the
// plugin reached its end.
class Host::ArtifactStream final : public plugin_host::ArtifactReader {
 public:
  ArtifactStream(Host& host, std::shared_ptr<Channel> channel, std::uint64_t call,
                 std::shared_ptr<EmitCredit> credit, std::uint32_t transfer,
                 plugin_host::ArtifactMeta meta) noexcept
      : host_(host),
        channel_(std::move(channel)),
        call_(call),
        credit_(std::move(credit)),
        transfer_(transfer),
        meta_(std::move(meta)) {
    if (!meta_.sha256.empty()) {
      Result<std::unique_ptr<platform::Sha256>> sha = platform::Sha256::create();
      if (sha.ok()) {
        sha_ = std::move(sha).value();
      }
    }
  }
  ArtifactStream(const ArtifactStream&) = delete;
  ArtifactStream& operator=(const ArtifactStream&) = delete;
  ArtifactStream(ArtifactStream&&) = delete;
  ArtifactStream& operator=(ArtifactStream&&) = delete;

  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  ~ArtifactStream() override {
    {
      const std::scoped_lock lock(credit_->mutex);
      credit_->artifact_frames.erase(transfer_);
    }
    Outgoing close;
    close.type = MessageType::ArtifactClose;
    close.call = call_;
    close.head.put(transfer_);
    // Not sent once the activation returned (the engine closed the transfer with the call).
    static_cast<void>(ask_artifact(*channel_, *credit_, close));
  }

  const plugin_host::ArtifactMeta& meta() const noexcept override { return meta_; }

  Result<std::size_t> read(std::uint8_t* data, std::size_t capacity) override {
    FE_RETURN_IF_ERROR(failure_);
    while (used_ == chunk_.length()) {
      if (taken_ == meta_.size) {
        if (!verified_) {
          failure_ = verify();
          FE_RETURN_IF_ERROR(failure_);
          verified_ = true;
        }
        return std::size_t{0};
      }
      failure_ = fetch();
      FE_RETURN_IF_ERROR(failure_);
    }
    const std::size_t n = std::min(capacity, chunk_.length() - used_);
    if (n != 0) {
      std::memcpy(data, chunk_.data() + used_, n);
      used_ += n;
    }
    return n;
  }

 private:
  // Asks for the next chunks within the call's read-ahead credit.
  Status ask_ahead() {
    const std::uint64_t most = std::min<std::uint64_t>(kArtifactReadMax, host_.limits_.max_payload);
    while (asked_ < meta_.size && in_flight_ < kArtifactReadsInFlight) {
      // A reader with nothing on the way waits for credit; others ask only for free credit.
      FE_ASSIGN_OR_RETURN(const bool reserved, host_.reserve_read(*credit_, in_flight_ == 0));
      if (!reserved) {
        break;
      }
      const auto length = static_cast<std::uint32_t>(std::min(most, meta_.size - asked_));
      Outgoing ask;
      ask.type = MessageType::ArtifactRead;
      ask.call = call_;
      ask.head.put(transfer_);
      ask.head.put(asked_);
      ask.head.put(length);
      FE_RETURN_IF_ERROR(ask_artifact(*channel_, *credit_, ask));
      asked_ += length;
      ++in_flight_;
    }
    return {};
  }

  // Asks ahead, then takes the next chunk into chunk_.
  Status fetch() {
    if (credit_->done.load()) {
      return failed_precondition_error("the activation that opened artifact " +
                                       std::to_string(meta_.id) + " has returned");
    }
    FE_RETURN_IF_ERROR(ask_ahead());
    FE_ASSIGN_OR_RETURN(const Incoming answer, host_.await_artifact(*credit_, transfer_));
    --in_flight_;
    ByteReader in = answer.reader();
    std::uint32_t transfer = 0;
    std::uint64_t offset = 0;
    Status status;
    if (answer.type != MessageType::ArtifactData || !in.get(transfer) || !in.get(offset) ||
        !get_status(in, status) || !in.at_end() || offset != taken_ || answer.payloads.size() > 1) {
      return {StatusCode::DataLoss,
              "the engine sent a malformed chunk of artifact " + std::to_string(meta_.id)};
    }
    FE_RETURN_IF_ERROR(status);
    chunk_ = BufferView();
    if (!answer.payloads.empty()) {
      chunk_ = answer.windows.empty() ? BufferView(answer.payloads[0]) : answer.windows[0];
    }
    used_ = 0;
    if (chunk_.length() == 0 || chunk_.length() > meta_.size - taken_) {
      return {StatusCode::DataLoss, "the engine sent a chunk of artifact " +
                                        std::to_string(meta_.id) + " that does not fit it"};
    }
    taken_ += chunk_.length();
    // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes as bytes.
    const auto* bytes = reinterpret_cast<const std::uint8_t*>(chunk_.data());
    checksum_ = detail::fnv1a(checksum_, chunk_.data(), chunk_.length());
    if (sha_ != nullptr && !sha_->update(bytes, chunk_.length()).ok()) {
      sha_ = nullptr;
    }
    // The session's bandwidth limit paces what the plugin takes (FR-SEC-009).
    if (host_.inbound_ != nullptr && !host_.inbound_->take(chunk_.length(), [this] {
          return host_.ended_.load() || credit_->stopped.load();
        })) {
      return {StatusCode::Unavailable,
              "the activation was stopped while paced to the session's bandwidth limit"};
    }
    return {};
  }

  Status verify() {
    const std::string what = "artifact " + std::to_string(meta_.id);
    if (checksum_ != meta_.checksum) {
      return {StatusCode::DataLoss, what + ": the content read differs from its checksum"};
    }
    if (sha_ != nullptr) {
      Result<platform::Sha256Digest> digest = sha_->finish();
      sha_ = nullptr;
      if (digest.ok() && hex_text(*digest) != meta_.sha256) {
        return {StatusCode::DataLoss, what + ": the content read differs from its SHA-256"};
      }
    }
    return {};
  }

  Host& host_;
  std::shared_ptr<Channel> channel_;
  std::uint64_t call_;
  std::shared_ptr<EmitCredit> credit_;
  std::uint32_t transfer_;
  plugin_host::ArtifactMeta meta_;
  // Content bytes asked for, received, and reads unanswered.
  std::uint64_t asked_ = 0;
  std::uint64_t taken_ = 0;
  std::uint32_t in_flight_ = 0;
  BufferView chunk_;
  std::size_t used_ = 0;
  std::uint64_t checksum_ = detail::kFnvOffset;
  std::unique_ptr<platform::Sha256> sha_;
  bool verified_ = false;
  Status failure_;
};

Status Host::ask_artifact(Channel& channel, EmitCredit& credit, const Outgoing& message) {
  const std::scoped_lock send(credit.artifact_send);
  if (credit.done.load()) {
    return failed_precondition_error("artifacts are read during process() or flush() only");
  }
  if (message.type != MessageType::ArtifactClose) {
    const std::scoped_lock lock(credit.mutex);
    ++credit.artifact_owed;
  }
  return channel.send(message);
}

Result<bool> Host::reserve_read(EmitCredit& credit, bool wait) {
  std::unique_lock lock(credit.mutex);
  const auto ready = [&] {
    return ended_.load() || credit.stopped.load() || credit.done.load() ||
           credit.artifact_reads < kArtifactReadsInFlight;
  };
  if (!wait && !ready()) {
    return false;
  }
  if (heartbeat_timeout_ns_ > 0) {
    if (!credit.acked.wait_for(lock, std::chrono::nanoseconds(heartbeat_timeout_ns_), ready)) {
      return Status(StatusCode::DeadlineExceeded,
                    "the engine did not answer artifact reads within " +
                        std::to_string(heartbeat_timeout_ns_ / 1'000'000) + " ms");
    }
  } else {
    credit.acked.wait(lock, ready);
  }
  if (ended_.load() || credit.stopped.load()) {
    return Status(StatusCode::Unavailable,
                  "the activation was stopped: its engine session ended or its connection was "
                  "lost");
  }
  if (credit.done.load()) {
    return failed_precondition_error("artifacts are read during process() or flush() only");
  }
  ++credit.artifact_reads;
  return true;
}

Result<Incoming> Host::await_artifact(EmitCredit& credit, std::uint32_t transfer) {
  std::unique_lock lock(credit.mutex);
  const auto ready = [&] {
    const auto it = credit.artifact_frames.find(transfer);
    return ended_.load() || credit.stopped.load() || credit.done.load() ||
           (it != credit.artifact_frames.end() && !it->second.empty());
  };
  if (heartbeat_timeout_ns_ > 0) {
    if (!credit.acked.wait_for(lock, std::chrono::nanoseconds(heartbeat_timeout_ns_), ready)) {
      return Status(StatusCode::DeadlineExceeded,
                    "the engine did not answer an artifact read within " +
                        std::to_string(heartbeat_timeout_ns_ / 1'000'000) + " ms");
    }
  } else {
    credit.acked.wait(lock, ready);
  }
  if (ended_.load() || credit.stopped.load()) {
    return Status(StatusCode::Unavailable,
                  "the activation was stopped: its engine session ended or its connection was "
                  "lost");
  }
  if (credit.done.load()) {
    return failed_precondition_error("artifacts are read during process() or flush() only");
  }
  std::deque<Incoming>& frames = credit.artifact_frames.find(transfer)->second;
  Incoming message = std::move(frames.front());
  frames.pop_front();
  return message;
}

bool Host::deliver_artifact(Incoming& message) {
  std::shared_ptr<EmitCredit> credit;
  {
    const std::scoped_lock lock(credits_mutex_);
    const auto it = credits_.find(message.call);
    if (it != credits_.end()) {
      credit = it->second;
    }
  }
  if (credit == nullptr) {
    return true;  // The activation returned: what it asked for is dropped.
  }
  ByteReader in = message.reader();
  std::uint32_t transfer = 0;
  if (!in.get(transfer)) {
    return false;
  }
  {
    const std::scoped_lock lock(credit->mutex);
    if (credit->artifact_owed == 0) {
      return false;
    }
    --credit->artifact_owed;
    if (message.type == MessageType::ArtifactData && credit->artifact_reads != 0) {
      --credit->artifact_reads;
    }
    const auto it = credit->artifact_frames.find(transfer);
    if (it != credit->artifact_frames.end()) {
      it->second.push_back(std::move(message));
    }
  }
  credit->acked.notify_all();
  return true;
}

Result<std::unique_ptr<plugin_host::ArtifactReader>> Host::open_artifact(
    const std::shared_ptr<Channel>& channel, std::uint64_t call,
    const std::shared_ptr<EmitCredit>& credit, const std::string& handle) {
  if (!artifact_reads_) {
    return Status(StatusCode::Unimplemented,
                  "the engine does not serve artifact reads (an older engine, or one whose "
                  "loader was given no engine)");
  }
  if (credit->done.load()) {
    return failed_precondition_error("artifacts are opened during process() or flush() only");
  }
  std::uint32_t transfer = 0;
  {
    const std::scoped_lock lock(credit->mutex);
    transfer = ++credit->next_transfer;
    credit->artifact_frames[transfer];
  }
  Result<plugin_host::ArtifactMeta> meta = open_transfer(*channel, call, *credit, transfer, handle);
  if (!meta.ok()) {
    const std::scoped_lock lock(credit->mutex);
    credit->artifact_frames.erase(transfer);
    return meta.status();
  }
  return std::unique_ptr<plugin_host::ArtifactReader>(
      new ArtifactStream(*this, channel, call, credit, transfer, std::move(meta).value()));
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): call, then transfer.
Result<plugin_host::ArtifactMeta> Host::open_transfer(Channel& channel, std::uint64_t call,
                                                      EmitCredit& credit, std::uint32_t transfer,
                                                      const std::string& handle) {
  Outgoing open;
  open.type = MessageType::ArtifactOpen;
  open.call = call;
  open.head.put(transfer);
  open.head.put_text(handle);
  FE_RETURN_IF_ERROR(check_limits(open, limits_));
  FE_RETURN_IF_ERROR(ask_artifact(channel, credit, open));
  FE_ASSIGN_OR_RETURN(const Incoming answer, await_artifact(credit, transfer));
  ByteReader in = answer.reader();
  std::uint32_t echoed = 0;
  Status status;
  if (answer.type != MessageType::ArtifactOpened || !in.get(echoed) || !get_status(in, status) ||
      echoed != transfer) {
    return Status(StatusCode::DataLoss, "the engine sent a malformed ArtifactOpened");
  }
  FE_RETURN_IF_ERROR(status);
  plugin_host::ArtifactMeta meta;
  std::uint8_t storage = 0;
  if (!in.get(meta.id) || !in.get(storage) || storage > FE_ARTIFACT_STORAGE_FILE ||
      !in.get(meta.size) || !in.get(meta.checksum) || !in.get_text(meta.sha256) ||
      !in.get_text(meta.name) || !in.get_text(meta.type) || !in.at_end()) {
    return Status(StatusCode::DataLoss, "the engine sent a malformed ArtifactOpened");
  }
  meta.storage = storage;
  return meta;
}

int Host::serve(const std::shared_ptr<Channel>& link, bool data) {
  Channel& channel = *link;
  std::atomic<std::int64_t>& heard = data ? data_heard_ns_ : last_heard_ns_;
  for (;;) {
    Result<Incoming> received = channel.receive(limits_, pool_);
    if (!received.ok()) {
      return read_failed(received.status());
    }
    heard.store(detail::monotonic_ns());
    Incoming& message = *received;
    ByteReader in = message.reader();
    switch (message.type) {
      case MessageType::Ping: {
        Outgoing pong;
        pong.type = MessageType::Pong;
        pong.call = message.call;
        static_cast<void>(channel.send(pong));
        break;
      }
      case MessageType::Shutdown:
        return kExitShutdown;
      case MessageType::Cancel:
        if (!cancel(in)) {
          return kExitProtocol;
        }
        break;
      case MessageType::EmitAck:
        if (!acknowledge(message.call, in)) {
          return kExitProtocol;
        }
        break;
      case MessageType::ArtifactOpened:
      case MessageType::ArtifactData:
        if (!artifact_reads_ || !deliver_artifact(message)) {
          say(std::string("unexpected ") + message_type_name(message.type) + " message");
          return kExitProtocol;
        }
        break;
      case MessageType::Request: {
        last_call_ns_.store(detail::monotonic_ns());
        {
          const std::scoped_lock lock(queue_mutex_);
          if (ended_.load()) {
            break;
          }
          queue_.push_back(Job{std::move(message), link, epoch_.load()});
        }
        queue_ready_.notify_one();
        break;
      }
      default:
        say(std::string("unexpected ") + message_type_name(message.type) + " message");
        return kExitProtocol;
    }
  }
}

int Host::run(const std::string& endpoint) {
  Result<platform::IpcStream> stream = platform::ipc_connect(endpoint);
  if (!stream.ok()) {
    say(stream.status().to_string());
    return kExitHandshake;
  }
  Result<BufferPool> pool = detail::restore_pool("plugin_host_receive", hooks_);
  if (!pool.ok()) {
    say(pool.status().to_string());
    return kExitHandshake;
  }
  pool_ = std::move(pool).value();
  channel_ =
      std::make_unique<Channel>(std::make_unique<platform::IpcStream>(std::move(stream).value()),
                                std::size_t{1} << 16U, nullptr);
  limits_.max_head = kHandshakeMaxHead;
  limits_.max_payload = 0;
  HelloReply reply;
  Result<Incoming> message = channel_->receive(limits_, pool_);
  Hello hello;
  if (!message.ok()) {
    reply.status = message.status();
  } else {
    ByteReader in = message->reader();
    reply.status = message->type == MessageType::Hello && get_hello(in, hello)
                       ? handshake(hello, reply)
                       : Status(StatusCode::DataLoss, "expected a Hello message from the engine");
  }
  const Status sent = answer(*channel_, reply);
  if (!reply.status.ok() || !sent.ok()) {
    stop_workers();
    return kExitHandshake;
  }
#ifdef FE_WITH_SHM_IPC
  if ((reply.transport_capabilities & kTransportSharedMemory) != 0) {
    channel_->share(make_borrower_link());
  }
#endif
  serving_.store(true);
  last_heard_ns_.store(detail::monotonic_ns());
  if (heartbeat_timeout_ns_ > 0) {
    watching_.store(true);
    watchdog_ = std::thread(&Host::watchdog, this);
  }
  const int code = serve(channel_, false);
  if (code != kExitShutdown) {
    end(code);
  }
  stop_watchdog();
  // Shutdown: the engine destroyed every instance it created.
  stop_workers();
  {
    const std::scoped_lock lock(instances_mutex_);
    instances_.clear();
  }
  loader_.reset();
  return kExitShutdown;
}

int Host::run_session(std::unique_ptr<Channel> control, const Hello& hello) {
  std::shared_ptr<Channel> link = std::move(control);
  {
    const std::scoped_lock lock(link_mutex_);
    channel_ = link;
  }
  Result<BufferPool> pool = detail::restore_pool("remote_host_receive", hooks_);
  HelloReply reply;
  if (!pool.ok()) {
    reply.status = pool.status();
  } else {
    pool_ = std::move(pool).value();
    reply.status = handshake(hello, reply);
  }
  if (reply.status.ok()) {
    // Before the reply goes out: the engine may open its data connection at once.
    const std::scoped_lock lock(link_mutex_);
    replied_at_ns_ = detail::monotonic_ns();
    session_reply_ = reply;
    serving_.store(true);
  }
  const Status sent = answer(*link, reply);
  if (!reply.status.ok() || !sent.ok()) {
    say("refused a session: " + (reply.status.ok() ? sent : reply.status).to_string());
    finish(kExitHandshake);
    stop_workers();
    return kExitHandshake;
  }
  last_heard_ns_.store(detail::monotonic_ns());
  last_call_ns_.store(detail::monotonic_ns());
  watching_.store(true);
  watchdog_ = std::thread(&Host::watchdog, this);
  int code = kSessionLost;
  for (;;) {
    code = serve(link, false);
    if (code == kSessionLost && drop_code_.load() != 0) {
      code = drop_code_.load();
    }
    // A Shutdown or a protocol violation ends the session; so does a lost connection when
    // the session cannot be resumed.
    if (code == kExitShutdown || code == kExitProtocol || setup_.resume_window_ns <= 0 ||
        ended_.load()) {
      break;
    }
    link = await_resume();
    if (link == nullptr) {
      code = kSessionLost;
      break;
    }
  }
  finish(code);
  stop_watchdog();
  if (data_reader_.joinable()) {
    data_reader_.join();
  }
  // After a Shutdown the engine destroyed every instance it created; otherwise finish()
  // cancelled them and plugin code must return before they go.
  settle_workers();
  stop_workers();
  {
    const std::scoped_lock lock(instances_mutex_);
    instances_.clear();
  }
  return end_code_.load();
}

std::shared_ptr<Channel> Host::await_resume() {
  constexpr std::int64_t kSettleNs = 5'000'000'000;
  std::shared_ptr<Channel> data;
  {
    const std::scoped_lock lock(link_mutex_);
    if (ended_.load()) {
      return nullptr;
    }
    detached_ = true;
    detached_at_ns_ = detail::monotonic_ns();
    data = data_;
  }
  if (data != nullptr) {
    data->shutdown();
  }
  // attach() starts no reader while the session is detached.
  if (data_reader_.joinable()) {
    data_reader_.join();
  }
  {
    const std::scoped_lock lock(link_mutex_);
    data_.reset();
  }
  abandon_calls();
  say("lost the engine's connections; keeping the session " +
      std::to_string(setup_.resume_window_ns / 1'000'000) + " ms for it to resume");
  for (;;) {
    std::shared_ptr<Channel> next;
    Hello hello;
    {
      std::unique_lock lock(link_mutex_);
      // The watchdog ends the session when the resume window passes.
      link_cv_.wait(lock, [this] { return ended_.load() || resuming_ != nullptr; });
      if (ended_.load()) {
        return nullptr;
      }
      next = std::move(resuming_);
      hello = resume_hello_;
    }
    // Plugin code started for the lost connections returns first: an instance never runs
    // calls the engine did not send one after the other.
    if (!settle_calls(kSettleNs)) {
      HelloReply refusal;
      refusal.status = Status(StatusCode::Unavailable,
                              "plugin code started for the lost connection still runs; the "
                              "session can be resumed once it returns");
      static_cast<void>(answer(*next, refusal));
      next->shutdown();
      continue;
    }
    HelloReply reply = session_reply_;
    reply.version = std::min(hello.max_version, max_version());
    reply.transport = next->transport_kind();
    next->set_chunk_bytes(static_cast<std::size_t>(hello.chunk_bytes));
    next->set_chunk_checksums(reply.version >= kChunkChecksumVersion);
    {
      const std::scoped_lock lock(link_mutex_);
      if (ended_.load()) {
        return nullptr;
      }
      // Fresh timestamps before the watchdog sees the session attached again.
      last_heard_ns_.store(detail::monotonic_ns());
      data_heard_ns_.store(detail::monotonic_ns());
      last_call_ns_.store(detail::monotonic_ns());
      channel_ = next;
      detached_ = false;
      replied_at_ns_ = detail::monotonic_ns();
    }
    drop_code_.store(0);
    if (!answer(*next, reply).ok()) {
      // Lost again: back to waiting, within the same window.
      const std::scoped_lock lock(link_mutex_);
      detached_ = true;
      continue;
    }
    say("the engine resumed the session");
    return next;
  }
}

Status Host::resume(std::unique_ptr<Channel>& control, const Hello& hello) {
  std::shared_ptr<Channel> old_control;
  std::shared_ptr<Channel> old_data;
  {
    const std::scoped_lock lock(link_mutex_);
    if (ended_.load() || !serving_.load() || setup_.resume_window_ns <= 0) {
      return failed_precondition_error("the session ended or cannot be resumed");
    }
    if (resuming_ != nullptr) {
      return {StatusCode::Unavailable, "another connection is resuming the session"};
    }
    resuming_ = std::shared_ptr<Channel>(std::move(control));
    resume_hello_ = hello;
    if (!detached_) {
      // The engine noticed the loss first: the old connections go.
      old_control = channel_;
      old_data = data_;
    }
  }
  for (const std::shared_ptr<Channel>& channel : {old_control, old_data}) {
    if (channel != nullptr) {
      channel->shutdown();
    }
  }
  link_cv_.notify_all();
  return {};
}

Status Host::attach(std::unique_ptr<Channel>& data, const Hello& hello) {
  Status gone = failed_precondition_error("the session has its data connection or has ended");
  {
    const std::scoped_lock lock(link_mutex_);
    if (ended_.load() || !serving_.load() || detached_ || data_ != nullptr || attaching_) {
      return gone;
    }
    attaching_ = true;
  }
  // The control connection's Hello set the session's limits; the data Hello's are not read.
  HelloReply reply;
  reply.pid = platform::current_process_id();
  reply.version = std::min(hello.max_version, max_version());
  reply.transport = data->transport_kind();
  reply.max_message_bytes = limits_.max_payload;
  reply.session = setup_.session;
  data->set_chunk_bytes(static_cast<std::size_t>(hello.chunk_bytes));
  data->set_chunk_checksums(reply.version >= kChunkChecksumVersion);
  // Sent without the lock: a peer that does not read cannot hold finish() or the watchdog.
  const Status sent = answer(*data, reply);
  const std::scoped_lock lock(link_mutex_);
  attaching_ = false;
  FE_RETURN_IF_ERROR(sent);
  if (ended_.load() || detached_) {
    return gone;
  }
  data_ = std::move(data);
  data_heard_ns_.store(detail::monotonic_ns());
  // The session's idle time counts from here: the engine could not call before.
  last_call_ns_.store(detail::monotonic_ns());
  // A previous reader was joined by await_resume() before the session could attach again (it
  // must not be joined here: it takes link_mutex_ when it exits).
  data_reader_ = std::thread([this, link = data_] {
    const int code = serve(link, true);
    // A Shutdown comes on the control connection. A protocol violation ends the session;
    // anything else drops the connections, and the session waits for a resume or ends.
    if (code == kExitProtocol) {
      finish(code);
    } else {
      drop_connections(kSessionLost);
    }
  });
  return {};
}

// ---- RemoteSession ----

RemoteSession::RemoteSession(RemoteSessionSetup setup) : host_(std::make_unique<Host>(&setup)) {}

RemoteSession::~RemoteSession() = default;

int RemoteSession::run(std::unique_ptr<Channel> control, const Hello& hello) {
  return host_->run_session(std::move(control), hello);
}

Status RemoteSession::attach(std::unique_ptr<Channel>& data, const Hello& hello) {
  return host_->attach(data, hello);
}

Status RemoteSession::resume(std::unique_ptr<Channel>& control, const Hello& hello) {
  return host_->resume(control, hello);
}

void RemoteSession::end() noexcept {
  host_->finish(kSessionLost);
}

bool RemoteSession::ended() const noexcept {
  return host_->ended();
}

int run_plugin_host(int argc, char** argv) {
  std::string endpoint;
  for (int i = 1; i + 1 < argc; ++i) {
    if (std::string_view(argv[i]) == "--connect") {  // NOLINT(*-pointer-arithmetic)
      endpoint = argv[i + 1];                        // NOLINT(*-pointer-arithmetic)
    }
  }
  if (endpoint.empty()) {
    std::fputs(
        "usage: flowengine-plugin-host --connect <endpoint>\n"
        "Started by a FlowEngine engine to run a plugin out of process.\n",
        stderr);
    return kExitProtocol;
  }
  // Leaked on purpose when the host ends through end(): the process is gone then.
  auto host = std::make_unique<Host>(nullptr);
  return host->run(endpoint);
}

}  // namespace fe::process_plugin
