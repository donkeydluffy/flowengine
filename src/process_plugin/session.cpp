#include "process_plugin/session.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/copy_stats.h"
#include "flowengine/event.h"
#include "flowengine/hooks.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/process_plugin.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/engine_access.h"
#include "internal/event_bus.h"
#include "internal/log_context.h"
#include "process_plugin/protocol.h"

namespace fe {

std::string_view plugin_failure_policy_name(PluginFailurePolicy policy) noexcept {
  switch (policy) {
    case PluginFailurePolicy::FailRun:
      return "FailRun";
    case PluginFailurePolicy::Restart:
      return "Restart";
    case PluginFailurePolicy::Bypass:
      return "Bypass";
  }
  return "Unknown";
}

std::string_view sandbox_level_name(SandboxLevel level) noexcept {
  switch (level) {
    case SandboxLevel::None:
      return "none";
    case SandboxLevel::Standard:
      return "standard";
    case SandboxLevel::Strict:
      return "strict";
  }
  return "unknown";
}

std::string_view sandbox_network_name(SandboxNetwork network) noexcept {
  switch (network) {
    case SandboxNetwork::None:
      return "none";
    case SandboxNetwork::Outbound:
      return "outbound";
    case SandboxNetwork::Any:
      return "any";
  }
  return "unknown";
}

namespace process_plugin {
namespace {

// FailedPrecondition when the host does not offer a capability its node types need.
Status require(const std::set<std::string>& offered, const std::string& who, const char* capability,
               bool needed) {
  if (needed && offered.count(capability) == 0) {
    return failed_precondition_error(who + " does not offer the '" + capability +
                                     "' capability its node types need");
  }
  return {};
}

// A node type the host serves: validated like a local one (the host is less trusted).
Status check_type(const NodeDescriptor& d, const std::set<std::string>& offered,
                  const std::string& who) {
  const Status valid = validate_descriptor(d);
  if (!valid.ok()) {
    return {StatusCode::DataLoss,
            who + " sent an invalid descriptor for '" + d.type_id + "': " + valid.message()};
  }
  if (d.concurrency.model == ConcurrencyModel::ExternalAsync) {
    return {StatusCode::Unimplemented,
            "node type '" + d.type_id + "': ExternalAsync is not available to plugins"};
  }
  FE_RETURN_IF_ERROR(require(offered, who, "checkpoint",
                             d.state != StateKind::Stateless && d.state != StateKind::RunScoped));
  return require(offered, who, "operations", !d.operations.empty());
}

}  // namespace

CopyStats& copy_stats_of(const ProcessPluginOptions& options) noexcept {
  return options.copy_stats != nullptr ? *options.copy_stats : global_copy_stats();
}

Status check_reply(const HelloReply& reply, const std::string& who) {
  if (!reply.status.ok()) {
    return reply.status;
  }
  if (reply.version < kOldestProtocolVersion || reply.version > kProtocolVersion) {
    return failed_precondition_error(
        who + " chose protocol version " + std::to_string(reply.version) +
        ", this engine speaks versions " + std::to_string(kOldestProtocolVersion) + " to " +
        std::to_string(kProtocolVersion));
  }
  const std::set<std::string> offered(reply.capabilities.begin(), reply.capabilities.end());
  FE_RETURN_IF_ERROR(require(offered, who, "cancel", true));
  std::set<std::string> ids;
  for (const RemoteType& type : reply.types) {
    if (!ids.insert(type.descriptor.type_id).second) {
      return {StatusCode::DataLoss,
              who + " sent node type '" + type.descriptor.type_id + "' twice"};
    }
    FE_RETURN_IF_ERROR(check_type(type.descriptor, offered, who));
  }
  return {};
}

// ---- Connection ----

Connection::Connection(Plugin& plugin, std::uint32_t generation) noexcept
    : plugin_(plugin), generation_(generation) {}

// Subclasses ran the teardown steps; this only joins what a failed start left behind.
Connection::~Connection() {
  stop_heartbeat();
  close_channels();
  join_readers();
}

const ProcessPluginOptions& Connection::options() const noexcept {
  return plugin_.options();
}

Result<HelloReply> Connection::exchange_hello(Channel& channel, const Hello& hello,
                                              std::int64_t deadline, bool& answered) {
  answered = false;
  Outgoing message;
  message.type = MessageType::Hello;
  put_hello(message.head, hello);
  FE_RETURN_IF_ERROR(channel.send(message));

  // The handshake read is bounded by the deadline: past it the channel is shut down and the
  // host killed, which ends the read.
  std::mutex done_mutex;
  std::condition_variable done_cv;
  bool done = false;
  bool expired = false;
  std::thread timer([&] {
    std::unique_lock lock(done_mutex);
    const std::int64_t left = std::max<std::int64_t>(0, deadline - detail::monotonic_ns());
    if (!done_cv.wait_for(lock, std::chrono::nanoseconds(left), [&] { return done; })) {
      expired = true;
      // Killing the host is not enough when another process holds its end of the stream.
      channel.shutdown();
      kill();
    }
  });
  FrameLimits limits;
  limits.max_head = kHandshakeMaxHead;
  Result<Incoming> answer = channel.receive(limits, pool_);
  {
    const std::scoped_lock lock(done_mutex);
    done = true;
  }
  done_cv.notify_all();
  timer.join();
  if (!answer.ok()) {
    if (expired) {
      return Status(StatusCode::DeadlineExceeded, "no handshake answer in time");
    }
    return answer.status();
  }
  answered = true;
  detail::ByteReader in = answer->reader();
  HelloReply reply;
  if (answer->type != MessageType::HelloReply || !get_hello_reply(in, reply)) {
    return Status(StatusCode::DataLoss, "malformed handshake answer");
  }
  return reply;
}

Status Connection::make_pool(const std::string& name) {
  const ProcessPluginOptions& options = plugin_.options();
  if (options.receive_pool.valid()) {
    pool_ = options.receive_pool;
    return {};
  }
  RuntimeHooks hooks;
  hooks.copy_stats = &copy_stats_of(options);
  FE_ASSIGN_OR_RETURN(pool_, detail::restore_pool(name, hooks));
  return {};
}

void Connection::serve(std::unique_ptr<Channel> control, std::unique_ptr<Channel> data,
                       const HelloReply& reply) {
  channel_ = std::move(control);
  data_ = std::move(data);
  artifact_reads_ = (reply.transport_capabilities & kTransportArtifactRead) != 0;
  // The handshake checked the codecs (check_codecs()): this cannot fail but on allocation.
  Result<PacketCoding> coding = plugin_.coding(reply, plugin_.component() + ":codec");
  if (coding.ok()) {
    coding_ = std::move(coding).value();
  } else {
    // Unreachable after check_codecs(); the codec byte still follows the version.
    coding_.fields = reply.version >= kCodecFieldsVersion;
  }
  const ProcessPluginOptions& options = plugin_.options();
  limits_.max_head = options.max_message_bytes;
  limits_.max_payload = options.max_message_bytes;
  emit_window_ = options.max_inflight_bytes;
  last_heard_ns_.store(detail::monotonic_ns());
  data_heard_ns_.store(detail::monotonic_ns());
  counters(false).new_link(detail::monotonic_ns());
  if (data_ != nullptr) {
    counters(true).new_link(detail::monotonic_ns());
  }
  reader_ = std::thread([this] { reader(*channel_, last_heard_ns_); });
  if (data_ != nullptr) {
    data_reader_ = std::thread([this] { reader(*data_, data_heard_ns_); });
  }
  heartbeat_ = std::thread([this] { heartbeat(); });
}

void Connection::stop_heartbeat() noexcept {
  {
    const std::scoped_lock lock(beat_mutex_);
    stopping_ = true;
  }
  beat_wake_.notify_all();
  if (heartbeat_.joinable()) {
    heartbeat_.join();
  }
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
bool Connection::say_shutdown() noexcept {
  const bool was_alive = !dead_.exchange(true);
  if (!was_alive || channel_ == nullptr) {
    return false;
  }
  Outgoing shutdown;
  shutdown.type = MessageType::Shutdown;
  return channel_->send(shutdown).ok();
}

void Connection::close_channels() noexcept {
  for (const std::unique_ptr<Channel>* channel : {&channel_, &data_}) {
    if (*channel != nullptr) {
      (*channel)->shutdown();
    }
  }
}

void Connection::join_readers() noexcept {
  for (std::thread* thread : {&reader_, &data_reader_}) {
    if (thread->joinable()) {
      thread->join();
    }
  }
}

TransportCounters& Connection::counters(bool data) const noexcept {
  return plugin_.counters(data);
}

TransportCounters& Connection::activation_counters() const noexcept {
  return plugin_.counters(data_ != nullptr);
}

Status Connection::failure() const {
  const std::scoped_lock lock(mutex_);
  return failure_;
}

Status Connection::send(const Outgoing& message) {
  if (!alive()) {
    return failure();
  }
  // A call's frames travel on its Request's channel: the data channel for activations.
  const bool data = message.type == MessageType::EmitAck ||
                    message.type == MessageType::ArtifactOpened ||
                    message.type == MessageType::ArtifactData;
  Channel& channel = data && data_ != nullptr ? *data_ : *channel_;
  const Status sent = channel.send(message);
  if (!sent.ok()) {
    lost(sent.message());
    return failure();
  }
  return {};
}

Result<std::shared_ptr<PendingCall>> Connection::begin(Outgoing& request, bool activation) {
  auto call = std::make_shared<PendingCall>();
  call->activation = activation;
  request.call = next_call_.fetch_add(1);
  {
    const std::scoped_lock lock(mutex_);
    if (dead_.load()) {
      return failure_;
    }
    calls_.emplace(request.call, call);
  }
  Status sent;
  if (activation && data_ != nullptr) {
    sent = data_->send(request);
    if (!sent.ok()) {
      lost(sent.message());
      sent = failure();
    }
  } else {
    sent = send(request);
  }
  if (!sent.ok()) {
    finish(request.call);
    return sent;
  }
  return call;
}

void Connection::finish(std::uint64_t call) noexcept {
  const std::scoped_lock lock(mutex_);
  calls_.erase(call);
}

void Connection::acquire(std::uint64_t bytes) {
  const std::uint64_t limit = plugin_.remote().session_inflight_bytes;
  std::unique_lock lock(credit_mutex_);
  while (limit != 0 && inflight_ != 0 && inflight_ + bytes > limit && alive()) {
    credit_cv_.wait_for(lock, std::chrono::milliseconds(50));
  }
  inflight_ += bytes;
  peak_inflight_ = std::max(peak_inflight_, inflight_);
}

void Connection::release(std::uint64_t bytes) {
  {
    const std::scoped_lock lock(credit_mutex_);
    inflight_ -= std::min(inflight_, bytes);
  }
  credit_cv_.notify_all();
}

std::uint64_t Connection::inflight_bytes() const {
  const std::scoped_lock lock(credit_mutex_);
  return inflight_;
}

std::uint64_t Connection::peak_inflight_bytes() const {
  const std::scoped_lock lock(credit_mutex_);
  return peak_inflight_;
}

void Connection::lost(const std::string& cause) {
  if (dead_.load()) {
    return;
  }
  die(loss(cause));
}

void Connection::die(const Status& reason, bool notify) noexcept {
  std::map<std::uint64_t, std::shared_ptr<PendingCall>> calls;
  {
    const std::scoped_lock lock(mutex_);
    if (dead_.exchange(true)) {
      return;
    }
    failure_ = reason;
    calls.swap(calls_);
  }
  close_channels();
  kill();
  for (auto& [id, call] : calls) {
    {
      const std::scoped_lock lock(call->mutex);
      call->ended = true;
    }
    call->ready.notify_all();
  }
  credit_cv_.notify_all();
  {
    const std::scoped_lock lock(beat_mutex_);
    stopping_ = true;
  }
  beat_wake_.notify_all();
  if (notify) {
    plugin_.on_death(*this, reason);
  }
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void Connection::violation(const std::string& what) noexcept {
  die(Status(StatusCode::DataLoss,
             describe() + " broke the protocol and was " + dropped() + ": " + what));
}

void Connection::reader(Channel& channel, std::atomic<std::int64_t>& heard) {
  for (;;) {
    Result<Incoming> received = channel.receive(limits_, pool_);
    if (!received.ok()) {
      if (dead_.load()) {
        return;
      }
      if (received.status().code() == StatusCode::DataLoss) {
        violation(received.status().message());
        return;
      }
      if (received.status().code() == StatusCode::ResourceExhausted) {
        // The receive pool is full: the stream cannot continue mid-frame, and waiting here
        // for a consumer to release a buffer would hold every later frame of the host.
        die(Status(StatusCode::ResourceExhausted,
                   "cannot receive from " + describe() + ", which was " + dropped() +
                       ": its receive pool '" + pool_.name() + "' has no free buffer (" +
                       received.status().message() +
                       "); the outputs received from the host stay in it while consumers hold "
                       "them: give ProcessPluginOptions::receive_pool more max_blocks or bound "
                       "what the consumers keep"));
        return;
      }
      if (received.status().code() != StatusCode::Unavailable) {
        // The receive pool could not take a payload: the stream cannot continue mid-frame.
        die(Status(received.status().code(), "cannot receive from " + describe() + ", which was " +
                                                 dropped() + ": " + received.status().message()));
        return;
      }
      // End of stream: the host exited, crashed or went away.
      lost(received.status().message());
      return;
    }
    const std::int64_t heard_at = detail::monotonic_ns();
    heard.store(heard_at);
    if (received->type == MessageType::Pong && channel.counters() != nullptr) {
      // The Pong echoes the sequence number of the Ping it answers (see heartbeat()).
      channel.counters()->pong(received->call, heard_at);
    }
    route(std::move(received).value());
    if (dead_.load()) {
      return;
    }
  }
}

void Connection::route(Incoming message) {
  switch (message.type) {
    case MessageType::Pong:
      return;
    case MessageType::Log:
      if (message.call == 0) {
        detail::ByteReader in = message.reader();
        std::uint8_t level = 0;
        std::string component;
        std::string text;
        if (!in.get(level) || level > static_cast<std::uint8_t>(LogLevel::Error) ||
            !in.get_text(component) || !in.get_text(text)) {
          violation("malformed Log message");
          return;
        }
        // The host names its own component under its plugin's, never an engine's.
        plugin_.log_line(static_cast<LogLevel>(level), plugin_.component() + "/" + component, text);
        return;
      }
      break;
    case MessageType::Reply:
    case MessageType::Emit:
    case MessageType::SourceDone:
    case MessageType::Position:
    case MessageType::ArtifactOpen:
    case MessageType::ArtifactRead:
    case MessageType::ArtifactClose:
      break;
    default:
      violation(std::string("unexpected ") + message_type_name(message.type) + " message");
      return;
  }
  const std::uint64_t call_id = message.call;
  std::shared_ptr<PendingCall> call;
  {
    const std::scoped_lock lock(mutex_);
    const auto it = calls_.find(message.call);
    if (it != calls_.end()) {
      call = it->second;
    }
  }
  if (call == nullptr) {
    violation(std::string(message_type_name(message.type)) + " for unknown call " +
              std::to_string(message.call));
    return;
  }
  const MessageType type = message.type;
  const char* problem = nullptr;
  {
    const std::scoped_lock lock(call->mutex);
    problem = admit(*call, message);
  }
  if (problem != nullptr) {
    // Outside of the call's lock: dying takes it to fail the call.
    violation(std::string(message_type_name(type)) + " for call " + std::to_string(call_id) + ": " +
              problem);
    return;
  }
  call->ready.notify_all();
}

// Called with call.mutex held. Queues `message` for the calling thread, or says why the
// host broke the protocol. Every frame counts against the call's inbox bound, so a host
// cannot make the engine buffer more than the Emit window plus one largest message per
// call (NFR-STAB-003).
const char* Connection::admit(PendingCall& call, Incoming& message) const {
  if (call.replied) {
    return "it already replied";
  }
  const bool artifact = message.type == MessageType::ArtifactOpen ||
                        message.type == MessageType::ArtifactRead ||
                        message.type == MessageType::ArtifactClose;
  const bool activation_only = artifact || message.type == MessageType::Emit ||
                               message.type == MessageType::SourceDone ||
                               message.type == MessageType::Position;
  if (activation_only && !call.activation) {
    return "not allowed outside of an activation";
  }
  if (artifact && !artifact_reads_) {
    return "artifact reads were not negotiated";
  }
  if (message.type == MessageType::ArtifactRead) {
    // The read-ahead credit: the calling thread answers each read and gives it back.
    if (call.artifact_reads >= kArtifactReadsInFlight) {
      return "beyond the artifact read credit";
    }
    ++call.artifact_reads;
  }
  if (message.type != MessageType::Emit && !message.payloads.empty()) {
    return "only Emit carries payloads";
  }
  const std::uint64_t cost = message.cost();
  if (message.type == MessageType::Emit) {
    // The host may not exceed the window (one larger packet alone).
    if (call.unacked != 0 && call.unacked + cost > emit_window_) {
      return "beyond the credit window";
    }
    call.unacked += cost;
  }
  const std::uint64_t bound = emit_window_ + limits_.max_head + limits_.max_payload;
  if (call.queued != 0 && call.queued + cost > bound) {
    if (message.type == MessageType::Log || message.type == MessageType::Position) {
      // A plugin logging faster than the engine takes its lines loses some, not the run.
      ++call.dropped_logs;
      return nullptr;
    }
    return "the call's inbox is full";
  }
  call.queued += cost;
  if (message.type == MessageType::Reply) {
    call.replied = true;
  }
  call.inbox.push_back(std::move(message));
  return nullptr;
}

void Connection::heartbeat() {
  const ProcessPluginOptions& options = plugin_.options();
  std::unique_lock lock(beat_mutex_);
  while (!stopping_) {
    beat_wake_.wait_for(lock, std::chrono::nanoseconds(options.heartbeat_interval_ns),
                        [this] { return stopping_; });
    if (stopping_) {
      return;
    }
    lock.unlock();
    // Silence is checked first and the ping never waits: a frame stuck in a write to a
    // stalled host must not hide the stall (die() then unblocks that write).
    const std::int64_t now = detail::monotonic_ns();
    for (const Channel* channel : {channel_.get(), data_.get()}) {
      const std::int64_t writing = channel != nullptr ? channel->writing_since() : 0;
      if (writing != 0 && now - writing > options.heartbeat_timeout_ns) {
        // A host that stops reading would block every sender forever; dying shuts the
        // stream down, which ends the stuck write.
        die(Status(StatusCode::DeadlineExceeded, describe() + " stopped reading for " +
                                                     std::to_string((now - writing) / 1'000'000) +
                                                     " ms and was " + dropped()));
        return;
      }
    }
    // Both channels must be heard from: either may stall on its own.
    const std::int64_t heard = data_ != nullptr
                                   ? std::min(last_heard_ns_.load(), data_heard_ns_.load())
                                   : last_heard_ns_.load();
    const std::int64_t silent = now - heard;
    if (silent > options.heartbeat_timeout_ns) {
      die(Status(StatusCode::DeadlineExceeded, describe() + " missed its heartbeats for " +
                                                   std::to_string(silent / 1'000'000) +
                                                   " ms and was " + dropped()));
      return;
    }
    for (const std::unique_ptr<Channel>* channel : {&channel_, &data_}) {
      if (*channel == nullptr) {
        continue;
      }
      if (!ping(**channel)) {
        return;
      }
    }
    lock.lock();
  }
}

bool Connection::ping(Channel& channel) {
  // The Ping's call field carries a sequence number, which the host's Pong echoes: the round
  // trip is measured from the write to the read (E5, TransportCounters::pong()).
  TransportCounters* counters = channel.counters();
  Outgoing ping;
  ping.type = MessageType::Ping;
  if (counters != nullptr) {
    ping.call = counters->ping_begin(detail::monotonic_ns());
  }
  Status sent;
  const bool written = channel.try_send(ping, sent);
  if (counters != nullptr) {
    if (!written) {
      counters->ping_aborted(ping.call);
    }
    counters->sample(detail::monotonic_ns());
  }
  if (written && !sent.ok()) {
    lost(sent.message());
    return false;
  }
  return true;
}

// ---- Plugin ----

Plugin::Plugin(std::string library, std::string name, ProcessPluginOptions options,
               std::shared_ptr<detail::EventBus> bus, Launcher launcher, Labels labels,
               RemoteSettings remote, std::optional<ArtifactCatalog> artifacts)
    : library_(std::move(library)),
      options_(std::move(options)),
      host_(options_.host_executable),
      name_(std::move(name)),
      bus_(std::move(bus)),
      launcher_(std::move(launcher)),
      labels_(std::move(labels)),
      remote_(remote),
      artifacts_(std::move(artifacts)) {
  if (remote_.bandwidth_bytes_per_s != 0) {
    send_rate_ = std::make_unique<RateLimiter>(remote_.bandwidth_bytes_per_s);
    receive_rate_ = std::make_unique<RateLimiter>(remote_.bandwidth_bytes_per_s);
  }
}

std::string Plugin::name() const {
  const std::scoped_lock lock(mutex_);
  return name_;
}

std::string Plugin::component() const {
  return labels_.component + ":" + name();
}

Plugin::~Plugin() {
  stop();
}

Result<std::shared_ptr<Connection>> Plugin::launch(std::uint32_t generation, HelloReply& reply) {
  return launcher_(*this, generation, 0, reply);
}

Status Plugin::start() {
  HelloReply reply;
  Result<std::shared_ptr<Connection>> connection = launch(1, reply);
  if (!connection.ok()) {
    report(LogLevel::Error, labels_.who + " failed to start", connection.status());
    return connection.status();
  }
  const std::shared_ptr<Connection> started = std::move(connection).value();
  {
    const std::scoped_lock lock(mutex_);
    first_ = reply;
    current_ = std::move(reply);
    name_ = first_.name;
    connection_ = started;
    generation_ = 1;
  }
  // describe() takes the lock (the plugin's name).
  report(LogLevel::Info,
         started->describe() + " started (protocol " + std::to_string(first_.version) + ")",
         Status());
  return {};
}

Result<std::shared_ptr<Connection>> Plugin::connection(bool restart) {
  std::unique_lock lock(mutex_);
  // One restart at a time; the others use its result.
  restarted_.wait(lock, [this] { return !restarting_; });
  const std::string label = name_;
  if (connection_ != nullptr && connection_->alive()) {
    return connection_;
  }
  const Status down = connection_ != nullptr ? connection_->failure()
                                             : Status(StatusCode::Unavailable,
                                                      labels_.noun + " '" + label + "' is stopped");
  if (remote_.remote) {
    // A peer whose last reconnection gave up has no connection, and may try again.
    return !stopping_ && (connection_ != nullptr || gave_up_) ? reconnect(lock, restart) : down;
  }
  if (!restart) {
    return down;
  }
  if (restarts_ >= options_.max_restarts) {
    return Status(StatusCode::Unavailable, labels_.noun + " '" + label + "' is down and its " +
                                               std::to_string(options_.max_restarts) +
                                               " restart(s) are used up (" + down.message() + ")");
  }
  ++restarts_;
  restarting_ = true;
  const std::uint32_t attempt = restarts_;
  const std::uint32_t generation = ++generation_;
  // The old connection is released outside of the lock (joining its threads).
  std::shared_ptr<Connection> old = std::move(connection_);
  lock.unlock();
  old.reset();
  std::this_thread::sleep_for(std::chrono::nanoseconds(options_.restart_backoff_ns * attempt));
  HelloReply reply;
  Result<std::shared_ptr<Connection>> started = launch(generation, reply);
  if (started.ok()) {
    // The new host must serve the same node types.
    std::vector<std::string> before;
    std::vector<std::string> after;
    before.reserve(first_.types.size());
    after.reserve(reply.types.size());
    for (const RemoteType& type : first_.types) {
      before.push_back(type.descriptor.type_id);
    }
    for (const RemoteType& type : reply.types) {
      after.push_back(type.descriptor.type_id);
    }
    if (before != after) {
      started = Status(StatusCode::FailedPrecondition,
                       "restarted " + labels_.noun + " '" + label + "' serves other node types");
    }
  }
  lock.lock();
  restarting_ = false;
  if (started.ok()) {
    connection_ = *started;
    current_ = std::move(reply);
  }
  lock.unlock();
  restarted_.notify_all();
  if (!started.ok()) {
    report(LogLevel::Error,
           labels_.noun + " '" + label + "' restart " + std::to_string(attempt) + " failed",
           started.status());
    return started.status();
  }
  report(LogLevel::Warn,
         (*started)->describe() + " restarted (attempt " + std::to_string(attempt) + " of " +
             std::to_string(options_.max_restarts) + ")",
         Status());
  return started;
}

// NOLINTNEXTLINE(readability-function-cognitive-complexity): one bounded loop of attempts.
Result<std::shared_ptr<Connection>> Plugin::reconnect(std::unique_lock<std::mutex>& lock,
                                                      bool restart) {
  const Status down = connection_ != nullptr ? connection_->failure() : gave_up_status_;
  if (remote_.reconnect_attempts == 0) {
    return down;
  }
  if (gave_up_ && !restart) {
    return gave_up_status_;
  }
  restarting_ = true;
  gave_up_ = false;
  const std::uint64_t token = current_.session;
  const std::uint32_t old_generation = generation_;
  const std::vector<RemoteType> types = first_.types;
  // The old connection is released outside of the lock (joining its threads).
  std::shared_ptr<Connection> old = std::move(connection_);
  lock.unlock();
  old.reset();
  report(LogLevel::Warn, labels_.who + " reconnecting after: " + down.message(), Status());
  lock.lock();
  const std::int64_t began = detail::monotonic_ns();
  const std::int64_t deadline = detail::saturating_add(began, remote_.reconnect_deadline_ns);
  std::int64_t backoff = remote_.reconnect_backoff_ns;
  Status last = down;
  Result<std::shared_ptr<Connection>> started = last;
  HelloReply reply;
  std::uint32_t attempt = 0;
  while (attempt < remote_.reconnect_attempts && !stopping_) {
    if (attempt > 0) {
      if (detail::monotonic_ns() + backoff > deadline || !pause(lock, backoff)) {
        break;
      }
      backoff = std::min(backoff * 2, remote_.reconnect_max_backoff_ns);
    }
    ++attempt;
    lock.unlock();
    reply = HelloReply();
    started = launcher_(*this, old_generation + 1, token, reply);
    if (started.ok()) {
      // The host must serve the same node types (a new session may come from another host).
      bool same = reply.types.size() == types.size();
      for (std::size_t i = 0; same && i < types.size(); ++i) {
        same = reply.types[i].descriptor.type_id == types[i].descriptor.type_id;
      }
      if (!same) {
        started = Status(StatusCode::FailedPrecondition,
                         labels_.who + " came back serving other node types");
      }
    }
    lock.lock();
    if (started.ok()) {
      break;
    }
    last = started.status();
  }
  restarting_ = false;
  const std::int64_t took_ms = (detail::monotonic_ns() - began) / 1'000'000;
  ++counters_.reconnects;
  std::string message;
  Status outcome;
  LogLevel level = LogLevel::Warn;
  // Released outside of the lock: its destructor joins readers that may take it.
  std::shared_ptr<Connection> discard;
  if (started.ok() && stopping_) {
    discard = *started;
    started = Status(StatusCode::Unavailable, labels_.who + " was disconnected");
  }
  if (started.ok()) {
    const bool resumed = token != 0 && reply.session == token;
    if (resumed) {
      // The node instances live on: same generation.
      (*started)->set_generation(old_generation);
      ++counters_.sessions_resumed;
      counters_.last_reconnect = "resumed";
      message = labels_.who + " reconnected and resumed its session (attempt " +
                std::to_string(attempt) + ", " + std::to_string(took_ms) +
                " ms): node instances and their state are kept";
    } else {
      generation_ = old_generation + 1;
      ++counters_.sessions_new;
      counters_.last_reconnect = "new";
      message = labels_.who + " reconnected with a new session (attempt " +
                std::to_string(attempt) + ", " + std::to_string(took_ms) +
                " ms): the host restarted or the session expired; node instances are created "
                "again and their state starts over";
    }
    connection_ = *started;
    current_ = std::move(reply);
  } else {
    ++counters_.reconnects_failed;
    counters_.last_reconnect = "failed";
    gave_up_ = true;
    gave_up_status_ =
        Status(StatusCode::Unavailable,
               labels_.who + " did not come back: " + std::to_string(attempt) +
                   " reconnection attempt(s) in " + std::to_string(took_ms) +
                   " ms failed (reconnect policy: " + std::to_string(remote_.reconnect_attempts) +
                   " attempts within " + std::to_string(remote_.reconnect_deadline_ns / 1'000'000) +
                   " ms); first lost: " + down.message() + "; last: " + last.message());
    outcome = gave_up_status_;
    level = LogLevel::Error;
    message = labels_.who + " gave up reconnecting";
  }
  lock.unlock();
  restarted_.notify_all();
  discard.reset();
  report(level, message, outcome);
  lock.lock();
  if (!started.ok()) {
    return gave_up_status_;
  }
  return started;
}

bool Plugin::pause(std::unique_lock<std::mutex>& lock, std::int64_t ns) {
  return !restarted_.wait_for(lock, std::chrono::nanoseconds(std::max<std::int64_t>(ns, 0)),
                              [this] { return stopping_; });
}

bool Plugin::can_restart() const {
  const std::scoped_lock lock(mutex_);
  if (remote_.remote) {
    return remote_.reconnect_attempts != 0 && !gave_up_;
  }
  return restarts_ < options_.max_restarts;
}

bool Plugin::pace(std::uint64_t bytes, bool outbound, const Connection& connection) {
  RateLimiter* rate = outbound ? send_rate_.get() : receive_rate_.get();
  return rate == nullptr || bytes == 0 ||
         rate->take(bytes, [&connection] { return !connection.alive(); });
}

RemoteCounters Plugin::counters() const {
  const std::scoped_lock lock(mutex_);
  return counters_;
}

void Plugin::count_resent() noexcept {
  const std::scoped_lock lock(mutex_);
  ++counters_.activations_resent;
}

void Plugin::count_lost(std::uint64_t packets) noexcept {
  const std::scoped_lock lock(mutex_);
  ++counters_.activations_lost;
  counters_.packets_lost += packets;
}

std::shared_ptr<Connection> Plugin::current() const {
  const std::scoped_lock lock(mutex_);
  return connection_ != nullptr && connection_->alive() ? connection_ : nullptr;
}

std::shared_ptr<Connection> Plugin::latest() const {
  const std::scoped_lock lock(mutex_);
  return connection_;
}

void Plugin::stop() noexcept {
  std::shared_ptr<Connection> connection;
  {
    std::unique_lock lock(mutex_);
    stopping_ = true;
    restarted_.notify_all();
    // A reconnection in progress gives up first (it may otherwise publish a connection).
    restarted_.wait(lock, [this] { return !restarting_; });
    connection = std::move(connection_);
  }
  connection.reset();
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void Plugin::on_death(const Connection& connection, const Status& reason) noexcept {
  {
    const std::scoped_lock lock(mutex_);
    last_failure_ = reason.message();
  }
  // A remote peer's policies are RemoteFailurePolicy's (Restart stands for Continue).
  std::string policy(plugin_failure_policy_name(options_.on_failure));
  if (remote_.remote) {
    policy = options_.on_failure == PluginFailurePolicy::Restart ? "Continue" : "FailRun";
  }
  report(LogLevel::Error, connection.describe() + " is down; policy " + policy, reason);
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void Plugin::report(LogLevel level, const std::string& message, const Status& error) noexcept {
  const std::string component = this->component();
  LogRecord record;
  record.level = level;
  record.component = component;
  const std::string text = error.ok() ? message : message + ": " + error.message();
  record.message = text;
  record.code = error.code();
  Event event;
  event.kind = EventKind::PluginProcess;
  event.error = error;
  LogSink& sink = options_.log_sink != nullptr ? *options_.log_sink : default_log_sink();
  detail::report(sink, bus_.get(), record, detail::LogContext{}, &event);
}

void Plugin::log_line(LogLevel level, std::string_view component,
                      std::string_view message) const noexcept {
  LogRecord record;
  record.level = level;
  record.component = component;
  record.message = message;
  LogSink& sink = options_.log_sink != nullptr ? *options_.log_sink : default_log_sink();
  sink.write(record);
}

HelloReply Plugin::current_reply() const {
  const std::scoped_lock lock(mutex_);
  return current_;
}

std::string Plugin::last_failure() const {
  const std::scoped_lock lock(mutex_);
  return last_failure_;
}

TransportMetrics Plugin::transport_metrics() const {
  const std::int64_t now = detail::monotonic_ns();
  TransportMetrics metrics;
  metrics.control = control_counters_.snapshot(now);
  metrics.has_data = remote_.remote;
  if (metrics.has_data) {
    metrics.data = data_counters_.snapshot(now);
  }
  return metrics;
}

void Plugin::set_codecs(const CodecRegistry& registry) {
  codecs_ = registry.codecs();
  if (codecs_.size() > kMaxCodecs) {
    codecs_.resize(kMaxCodecs);
  }
  for (CodecBinding& binding : registry.bindings()) {
    const bool offered = std::any_of(codecs_.begin(), codecs_.end(), [&](const auto& codec) {
      return codec->name() == binding.codec;
    });
    if (offered && bindings_.size() < kMaxCodecBindings) {
      bindings_.push_back(std::move(binding));
    }
  }
}

void Plugin::offer_codecs(Hello& hello) const {
  for (const std::shared_ptr<const Codec>& codec : codecs_) {
    hello.codecs.push_back(CodecOffer{std::string(codec->name()), codec->version()});
  }
  hello.codec_bindings = bindings_;
}

Result<PacketCoding> Plugin::coding(const HelloReply& reply, const std::string& pool_name) const {
  // Encoding would defeat payloads that travel through shared memory (C13).
  const bool shared = (reply.transport_capabilities & kTransportSharedMemory) != 0;
  return negotiate_coding(reply.version, codecs_, reply.codecs, bindings_, !shared,
                          options_.max_message_bytes, pool_name);
}

Status Plugin::check_codecs(const HelloReply& reply, const std::string& who) const {
  const Result<PacketCoding> coding = negotiate_coding(reply.version, codecs_, reply.codecs, {},
                                                       false, options_.max_message_bytes, {});
  if (!coding.ok()) {
    return {StatusCode::DataLoss, who + " broke the handshake: " + coding.status().message()};
  }
  return {};
}

ProcessPluginInfo Plugin::info() const {
  const std::scoped_lock lock(mutex_);
  ProcessPluginInfo info;
  info.plugin.name = current_.name;
  info.plugin.version = current_.version_text;
  info.plugin.vendor = current_.vendor;
  info.plugin.path = current_.path;
  info.plugin.sha256 = current_.sha256;
  info.plugin.signature = current_.signature;
  info.plugin.abi_version = current_.abi_version;
  for (const RemoteType& type : current_.types) {
    info.plugin.node_types.push_back(type.descriptor.type_id);
  }
  info.host_executable = host_;
  info.running = connection_ != nullptr && connection_->alive();
  info.pid = info.running ? connection_->pid() : 0;
  info.protocol_version = current_.version;
  info.max_message_bytes = options_.max_message_bytes;
  info.capabilities = current_.capabilities;
  for (const CodecOffer& codec : current_.codecs) {
    info.codecs.push_back(codec.name + "/" + std::to_string(codec.version));
  }
  if ((current_.transport_capabilities & kTransportSharedMemory) != 0) {
    // Payloads of SharedMemory pools travel without a copy (C13).
    info.capabilities.emplace_back("shared-memory");
  }
  if ((current_.transport_capabilities & kTransportArtifactRead) != 0) {
    // The host's plugins read artifacts by handle (D8).
    info.capabilities.emplace_back("artifact-read");
  }
  info.limits_applied = current_.limits_applied;
  info.limits_unsupported = current_.limits_unsupported;
  if (remote_.call_timeout_ns != 0) {
    info.limits_applied.push_back(
        "call time: " + std::to_string(remote_.call_timeout_ns / 1'000'000) +
        " ms per call (enforced by the engine)");
  }
  info.sandbox = static_cast<SandboxLevel>(current_.sandbox_level);
  info.sandbox_applied = current_.sandbox_applied;
  info.sandbox_unsupported = current_.sandbox_unsupported;
  info.host_cpu = current_.cpu;
  info.on_failure = options_.on_failure;
  info.restarts = restarts_;
  info.last_failure = last_failure_;
  info.transport = transport_metrics();
  return info;
}

}  // namespace process_plugin
}  // namespace fe
