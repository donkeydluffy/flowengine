#include "process_plugin/session.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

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
#include "platform/ipc.h"
#include "platform/process.h"
#include "process_plugin/protocol.h"

namespace fe::process_plugin {
namespace {

constexpr std::int64_t kShutdownGraceNs = 2'000'000'000;
constexpr std::int64_t kExitStatusWaitNs = 1'000'000'000;
constexpr std::int64_t kAcceptSliceNs = 50'000'000;
constexpr std::int64_t kDrainSliceNs = 100'000'000;
// Longest host output line kept (longer lines are split).
constexpr std::size_t kMaxLine = 4096;

CopyStats& copy_stats_of(const ProcessPluginOptions& options) noexcept {
  return options.copy_stats != nullptr ? *options.copy_stats : global_copy_stats();
}

// FailedPrecondition when the host does not offer a capability its node types need.
Status require(const std::set<std::string>& offered, const std::string& library,
               const char* capability, bool needed) {
  if (needed && offered.count(capability) == 0) {
    return failed_precondition_error("plugin host for '" + library + "' does not offer the '" +
                                     capability + "' capability its node types need");
  }
  return {};
}

// A node type the host serves: validated like a local one (the host is less trusted).
Status check_type(const NodeDescriptor& d, const std::set<std::string>& offered,
                  const std::string& library) {
  const Status valid = validate_descriptor(d);
  if (!valid.ok()) {
    return {StatusCode::DataLoss,
            "plugin host sent an invalid descriptor for '" + d.type_id + "': " + valid.message()};
  }
  if (d.concurrency.model == ConcurrencyModel::ExternalAsync) {
    return {StatusCode::Unimplemented,
            "node type '" + d.type_id + "': ExternalAsync is not available to plugins"};
  }
  FE_RETURN_IF_ERROR(require(offered, library, "checkpoint",
                             d.state != StateKind::Stateless && d.state != StateKind::RunScoped));
  return require(offered, library, "operations", !d.operations.empty());
}

// Checks the host's answer against what the engine asked for (FR-PLUGIN-002).
Status check_reply(const HelloReply& reply, const std::string& library) {
  if (!reply.status.ok()) {
    return reply.status;
  }
  if (reply.version < kOldestProtocolVersion || reply.version > kProtocolVersion) {
    return failed_precondition_error(
        "plugin host for '" + library + "' chose protocol version " +
        std::to_string(reply.version) + ", this engine speaks versions " +
        std::to_string(kOldestProtocolVersion) + " to " + std::to_string(kProtocolVersion));
  }
  const std::set<std::string> offered(reply.capabilities.begin(), reply.capabilities.end());
  FE_RETURN_IF_ERROR(require(offered, library, "cancel", true));
  std::set<std::string> ids;
  for (const RemoteType& type : reply.types) {
    if (!ids.insert(type.descriptor.type_id).second) {
      return {StatusCode::DataLoss,
              "plugin host sent node type '" + type.descriptor.type_id + "' twice"};
    }
    FE_RETURN_IF_ERROR(check_type(type.descriptor, offered, library));
  }
  return {};
}

}  // namespace

// ---- Connection ----

Connection::Connection(Plugin& plugin, std::uint32_t generation) noexcept
    : plugin_(plugin), generation_(generation) {}

const ProcessPluginOptions& Connection::options() const noexcept {
  return plugin_.options();
}

Status Connection::start(HelloReply& reply) {
  const ProcessPluginOptions& options = plugin_.options();
  if (options.receive_pool.valid()) {
    pool_ = options.receive_pool;
  } else {
    RuntimeHooks hooks;
    hooks.copy_stats = &copy_stats_of(options);
    FE_ASSIGN_OR_RETURN(pool_, detail::restore_pool("plugin_host:" + plugin_.name(), hooks));
  }
  FE_ASSIGN_OR_RETURN(platform::IpcListener listener, platform::IpcListener::create());
  platform::SpawnOptions spawn;
  spawn.executable = plugin_.host_executable();
  spawn.args = {"--connect", listener.name()};
  spawn.limits.memory_bytes = options.max_memory_bytes;
  spawn.limits.cpu_time_ns =
      static_cast<std::uint64_t>(std::max<std::int64_t>(0, options.max_cpu_time_ns));
  {
    FE_ASSIGN_OR_RETURN(platform::ChildProcess child, platform::ChildProcess::spawn(spawn));
    const std::scoped_lock lock(child_mutex_);
    child_ = std::move(child);
    pid_ = child_.pid();
  }
  out_ = std::thread([this] { drain(child_.stdout_pipe(), false); });
  err_ = std::thread([this] { drain(child_.stderr_pipe(), true); });

  const std::int64_t deadline =
      detail::saturating_add(detail::monotonic_ns(), options.start_timeout_ns);
  FE_ASSIGN_OR_RETURN(platform::IpcStream stream, accept_host(listener, deadline));
  listener.close();
  channel_ =
      std::make_unique<Channel>(std::move(stream), options.chunk_bytes, &copy_stats_of(options));
  FE_RETURN_IF_ERROR(handshake(deadline, reply));
  limits_.max_head = options.max_message_bytes;
  limits_.max_payload = options.max_message_bytes;
  emit_window_ = options.max_inflight_bytes;
  last_heard_ns_.store(detail::monotonic_ns());
  reader_ = std::thread([this] { reader(); });
  heartbeat_ = std::thread([this] { heartbeat(); });
  return {};
}

Result<platform::IpcStream> Connection::accept_host(platform::IpcListener& listener,
                                                    std::int64_t deadline) {
  // Accept in slices so that a host that exits at once is noticed before the timeout.
  const ProcessPluginOptions& options = plugin_.options();
  for (;;) {
    Result<platform::IpcStream> accepted = listener.accept(kAcceptSliceNs, pid_);
    if (accepted.ok() || accepted.status().code() != StatusCode::DeadlineExceeded) {
      return accepted;
    }
    Result<platform::ExitStatus> exited = [&] {
      const std::scoped_lock lock(child_mutex_);
      return child_.wait(0);
    }();
    if (exited.ok()) {
      return Status(StatusCode::Unavailable, "plugin host '" + plugin_.host_executable() +
                                                 "' exited during start: " + exited->to_string());
    }
    if (detail::monotonic_ns() >= deadline) {
      return Status(StatusCode::DeadlineExceeded,
                    "plugin host '" + plugin_.host_executable() + "' did not connect within " +
                        std::to_string(options.start_timeout_ns / 1'000'000) + " ms");
    }
  }
}

Status Connection::handshake(std::int64_t deadline, HelloReply& reply) {
  const ProcessPluginOptions& options = plugin_.options();
  Hello hello;
  hello.library = plugin_.library();
  hello.allow_dynamic_loading = options.loader.allow_dynamic_loading;
  hello.has_allowlist = options.loader.sha256_allowlist.has_value();
  if (hello.has_allowlist) {
    hello.allowlist = *options.loader.sha256_allowlist;
  }
  hello.require_matching_build_mode = options.loader.require_matching_build_mode;
  hello.max_message_bytes = options.max_message_bytes;
  hello.chunk_bytes = options.chunk_bytes;
  hello.emit_window = options.max_inflight_bytes;
  hello.heartbeat_interval_ns = options.heartbeat_interval_ns;
  hello.heartbeat_timeout_ns = options.heartbeat_timeout_ns;
  hello.max_memory_bytes = options.max_memory_bytes;
  hello.max_cpu_time_ns =
      static_cast<std::uint64_t>(std::max<std::int64_t>(0, options.max_cpu_time_ns));
  hello.domain = options.host_domain;
  Outgoing message;
  message.type = MessageType::Hello;
  put_hello(message.head, hello);
  FE_RETURN_IF_ERROR(channel_->send(message));

  // The handshake read is bounded by the start timeout: past it the host is killed, which
  // ends the read.
  std::mutex done_mutex;
  std::condition_variable done_cv;
  bool done = false;
  std::thread timer([&] {
    std::unique_lock lock(done_mutex);
    const std::int64_t left = std::max<std::int64_t>(0, deadline - detail::monotonic_ns());
    if (!done_cv.wait_for(lock, std::chrono::nanoseconds(left), [&] { return done; })) {
      // Killing the host is not enough when another process holds its end of the stream.
      channel_->shutdown();
      const std::scoped_lock child_lock(child_mutex_);
      child_.kill();
    }
  });
  FrameLimits limits;
  limits.max_head = kHandshakeMaxHead;
  Result<Incoming> answer = channel_->receive(limits, pool_);
  {
    const std::scoped_lock lock(done_mutex);
    done = true;
  }
  done_cv.notify_all();
  timer.join();
  if (!answer.ok()) {
    return handshake_failure(answer.status(), deadline);
  }
  detail::ByteReader in = answer->reader();
  if (answer->type != MessageType::HelloReply || !get_hello_reply(in, reply)) {
    return {StatusCode::DataLoss,
            "plugin host for '" + plugin_.library() + "' sent a malformed handshake"};
  }
  return check_reply(reply, plugin_.library());
}

Status Connection::handshake_failure(const Status& read, std::int64_t deadline) {
  if (detail::monotonic_ns() >= deadline) {
    return {StatusCode::DeadlineExceeded,
            "plugin host for '" + plugin_.library() + "' did not complete the handshake within " +
                std::to_string(plugin_.options().start_timeout_ns / 1'000'000) + " ms"};
  }
  Result<platform::ExitStatus> exited = [&] {
    const std::scoped_lock lock(child_mutex_);
    return child_.wait(kExitStatusWaitNs);
  }();
  return {read.code() == StatusCode::Unavailable ? StatusCode::Unavailable : StatusCode::DataLoss,
          "plugin host for '" + plugin_.library() + "' failed the handshake: " + read.message() +
              (exited.ok() ? " (host " + exited->to_string() + ")" : std::string())};
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
Connection::~Connection() {
  // The heartbeat stops first: nothing may report the host's planned exit as a failure.
  {
    const std::scoped_lock lock(beat_mutex_);
    stopping_ = true;
  }
  beat_wake_.notify_all();
  if (heartbeat_.joinable()) {
    heartbeat_.join();
  }
  const bool was_alive = !dead_.exchange(true);
  if (was_alive && channel_ != nullptr) {
    Outgoing shutdown;
    shutdown.type = MessageType::Shutdown;
    if (channel_->send(shutdown).ok()) {
      Result<platform::ExitStatus> exited = [&] {
        const std::scoped_lock lock(child_mutex_);
        return child_.wait(kShutdownGraceNs);
      }();
      // A clean shutdown ends with code 0; anything else (a crash in the plugin's
      // deinit, a sanitizer report in an instrumented host) is reported.
      if (exited.ok() && (exited->code != 0 || exited->signal != 0)) {
        plugin_.report(LogLevel::Warn,
                       "plugin host '" + plugin_.name() + "' (pid " + std::to_string(pid_) +
                           ") ended its shutdown with " + exited->to_string(),
                       Status(StatusCode::Internal, exited->to_string()));
      }
    }
  }
  if (channel_ != nullptr) {
    channel_->shutdown();
  }
  {
    const std::scoped_lock lock(child_mutex_);
    if (child_.valid()) {
      child_.kill();
      static_cast<void>(child_.wait(-1));
    }
  }
  draining_done_.store(true);
  for (std::thread* thread : {&reader_, &out_, &err_}) {
    if (thread->joinable()) {
      thread->join();
    }
  }
}

Status Connection::failure() const {
  const std::scoped_lock lock(mutex_);
  return failure_;
}

Status Connection::send(const Outgoing& message) {
  if (!alive()) {
    return failure();
  }
  const Status sent = channel_->send(message);
  if (!sent.ok()) {
    // The reader reports why the host is gone; a failed write alone means the same.
    die(Status(StatusCode::Unavailable,
               "plugin host '" + plugin_.name() + "' is unreachable: " + sent.message()));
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
  const Status sent = send(request);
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
  if (channel_ != nullptr) {
    channel_->shutdown();
  }
  {
    const std::scoped_lock lock(child_mutex_);
    child_.kill();
  }
  for (auto& [id, call] : calls) {
    {
      const std::scoped_lock lock(call->mutex);
      call->ended = true;
    }
    call->ready.notify_all();
  }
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
  die(Status(StatusCode::DataLoss, "plugin host '" + plugin_.name() + "' (pid " +
                                       std::to_string(pid_) +
                                       ") broke the protocol and was killed: " + what));
}

void Connection::reader() {
  for (;;) {
    Result<Incoming> received = channel_->receive(limits_, pool_);
    if (!received.ok()) {
      if (dead_.load()) {
        return;
      }
      if (received.status().code() == StatusCode::DataLoss) {
        violation(received.status().message());
        return;
      }
      if (received.status().code() != StatusCode::Unavailable) {
        // The receive pool could not take a payload: the stream cannot continue mid-frame.
        die(Status(received.status().code(),
                   "cannot receive from plugin host '" + plugin_.name() + "' (pid " +
                       std::to_string(pid_) +
                       "), which was killed: " + received.status().message()));
        return;
      }
      // End of stream: the host exited or crashed. Its exit status says how.
      Result<platform::ExitStatus> exited = [&] {
        const std::scoped_lock lock(child_mutex_);
        return child_.wait(kExitStatusWaitNs);
      }();
      die(Status(StatusCode::Unavailable,
                 "plugin host '" + plugin_.name() + "' (pid " + std::to_string(pid_) + ") " +
                     (exited.ok() ? "ended: " + exited->to_string()
                                  : "closed its channel: " + received.status().message())));
      return;
    }
    last_heard_ns_.store(detail::monotonic_ns());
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
        plugin_.log_line(static_cast<LogLevel>(level),
                         "plugin-host:" + plugin_.name() + "/" + component, text);
        return;
      }
      break;
    case MessageType::Reply:
    case MessageType::Emit:
    case MessageType::SourceDone:
    case MessageType::Position:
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
  const bool activation_only = message.type == MessageType::Emit ||
                               message.type == MessageType::SourceDone ||
                               message.type == MessageType::Position;
  if (activation_only && !call.activation) {
    return "not allowed outside of an activation";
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
    const std::int64_t writing = channel_->writing_since();
    if (writing != 0 && now - writing > options.heartbeat_timeout_ns) {
      // A host that stops reading would block every sender forever; dying shuts the
      // stream down, which ends the stuck write.
      die(Status(StatusCode::DeadlineExceeded, "plugin host '" + plugin_.name() + "' (pid " +
                                                   std::to_string(pid_) + ") stopped reading for " +
                                                   std::to_string((now - writing) / 1'000'000) +
                                                   " ms and was killed"));
      return;
    }
    const std::int64_t silent = now - last_heard_ns_.load();
    if (silent > options.heartbeat_timeout_ns) {
      die(Status(StatusCode::DeadlineExceeded,
                 "plugin host '" + plugin_.name() + "' (pid " + std::to_string(pid_) +
                     ") missed its heartbeats for " + std::to_string(silent / 1'000'000) +
                     " ms and was killed"));
      return;
    }
    Outgoing ping;
    ping.type = MessageType::Ping;
    Status sent;
    if (channel_->try_send(ping, sent) && !sent.ok()) {
      die(Status(StatusCode::Unavailable,
                 "plugin host '" + plugin_.name() + "' is unreachable: " + sent.message()));
      return;
    }
    lock.lock();
  }
}

void Connection::drain(platform::IpcStream& pipe, bool is_stderr) {
  std::array<char, 4096> buffer{};
  std::string line;
  const LogLevel level = is_stderr ? LogLevel::Warn : LogLevel::Info;
  const auto emit = [&] {
    // The plugin's name is known once the handshake completed.
    plugin_.log_line(level, "plugin-host:" + plugin_.name() + (is_stderr ? " stderr" : " stdout"),
                     line);
    line.clear();
  };
  for (;;) {
    const std::size_t n = read_output(pipe, buffer);
    if (n == 0) {
      break;
    }
    for (std::size_t i = 0; i < n; ++i) {
      const char c = buffer.at(i);
      if (c != '\n' && line.size() < kMaxLine) {
        line.push_back(c);
        continue;
      }
      if (!line.empty() && line.back() == '\r') {
        line.pop_back();
      }
      emit();
      if (c != '\n') {
        line.push_back(c);
      }
    }
  }
  if (!line.empty()) {
    emit();
  }
}

std::size_t Connection::read_output(const platform::IpcStream& pipe,
                                    std::array<char, 4096>& buffer) const {
  for (;;) {
    // Polled, so the destructor can end this reader once the host was reaped even when a
    // process the host started still holds the pipe open.
    Result<bool> readable = pipe.wait_readable(kDrainSliceNs);
    if (!readable.ok()) {
      return 0;
    }
    if (*readable) {
      Result<std::size_t> n = pipe.read_some(buffer.data(), buffer.size());
      return n.ok() ? *n : 0;
    }
    if (draining_done_.load()) {
      return 0;
    }
  }
}

// ---- Plugin ----

Plugin::Plugin(std::string library, ProcessPluginOptions options,
               std::shared_ptr<detail::EventBus> bus)
    : library_(std::move(library)), options_(std::move(options)), bus_(std::move(bus)) {
  host_ = options_.host_executable.empty() ? default_plugin_host_path() : options_.host_executable;
  name_ = std::filesystem::u8path(library_).stem().u8string();
}

std::string Plugin::name() const {
  const std::scoped_lock lock(mutex_);
  return name_;
}

Plugin::~Plugin() {
  stop();
}

Result<std::shared_ptr<Connection>> Plugin::launch(std::uint32_t generation, HelloReply& reply) {
  auto connection = std::make_shared<Connection>(*this, generation);
  const Status started = connection->start(reply);
  if (!started.ok()) {
    connection->die(started, false);
    return started;
  }
  return connection;
}

Status Plugin::start() {
  std::error_code ec;
  if (host_.empty() || !std::filesystem::is_regular_file(std::filesystem::u8path(host_), ec)) {
    return not_found_error("plugin host executable '" + host_ + "' does not exist");
  }
  HelloReply reply;
  Result<std::shared_ptr<Connection>> connection = launch(1, reply);
  if (!connection.ok()) {
    report(LogLevel::Error, "plugin host for '" + library_ + "' failed to start",
           connection.status());
    return connection.status();
  }
  std::string message;
  {
    const std::scoped_lock lock(mutex_);
    first_ = reply;
    current_ = std::move(reply);
    name_ = first_.name;
    connection_ = std::move(connection).value();
    generation_ = 1;
    message = "plugin host for '" + name_ + "' started (pid " + std::to_string(connection_->pid()) +
              ", protocol " + std::to_string(first_.version) + ")";
  }
  report(LogLevel::Info, message, Status());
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
                                                      "plugin host '" + label + "' is stopped");
  if (!restart) {
    return down;
  }
  if (restarts_ >= options_.max_restarts) {
    return Status(StatusCode::Unavailable, "plugin host '" + label + "' is down and its " +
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
                       "restarted plugin host '" + label + "' serves other node types");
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
           "plugin host '" + label + "' restart " + std::to_string(attempt) + " failed",
           started.status());
    return started.status();
  }
  report(LogLevel::Warn,
         "plugin host '" + label + "' restarted (attempt " + std::to_string(attempt) + " of " +
             std::to_string(options_.max_restarts) + ", pid " + std::to_string((*started)->pid()) +
             ")",
         Status());
  return started;
}

bool Plugin::can_restart() const {
  const std::scoped_lock lock(mutex_);
  return restarts_ < options_.max_restarts;
}

std::shared_ptr<Connection> Plugin::current() const {
  const std::scoped_lock lock(mutex_);
  return connection_ != nullptr && connection_->alive() ? connection_ : nullptr;
}

void Plugin::stop() noexcept {
  std::shared_ptr<Connection> connection;
  {
    const std::scoped_lock lock(mutex_);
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
  report(LogLevel::Error,
         "plugin host '" + name() + "' (pid " + std::to_string(connection.pid()) +
             ") is down; policy " + std::string(plugin_failure_policy_name(options_.on_failure)),
         reason);
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void Plugin::report(LogLevel level, const std::string& message, const Status& error) noexcept {
  const std::string component = "plugin-host:" + name();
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

ProcessPluginInfo Plugin::info() const {
  const std::scoped_lock lock(mutex_);
  ProcessPluginInfo info;
  info.plugin.name = current_.name;
  info.plugin.version = current_.version_text;
  info.plugin.vendor = current_.vendor;
  info.plugin.path = current_.path;
  info.plugin.sha256 = current_.sha256;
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
  info.limits_applied = current_.limits_applied;
  info.limits_unsupported = current_.limits_unsupported;
  info.host_cpu = current_.cpu;
  info.on_failure = options_.on_failure;
  info.restarts = restarts_;
  info.last_failure = last_failure_;
  return info;
}

}  // namespace fe::process_plugin
