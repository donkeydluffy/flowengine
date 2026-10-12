#include "process_plugin/process_connection.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/copy_stats.h"
#include "flowengine/hooks.h"
#include "flowengine/log.h"
#include "flowengine/process_plugin.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/engine_access.h"
#include "platform/ipc.h"
#include "platform/process.h"
#include "process_plugin/protocol.h"
#include "process_plugin/session.h"

namespace fe::process_plugin {
namespace {

constexpr std::int64_t kShutdownGraceNs = 2'000'000'000;
constexpr std::int64_t kExitStatusWaitNs = 1'000'000'000;
constexpr std::int64_t kAcceptSliceNs = 50'000'000;
constexpr std::int64_t kDrainSliceNs = 100'000'000;
// Longest host output line kept (longer lines are split).
constexpr std::size_t kMaxLine = 4096;

}  // namespace

Result<std::shared_ptr<Connection>> ProcessConnection::launch(Plugin& plugin,
                                                              std::uint32_t generation,
                                                              HelloReply& reply) {
  auto connection = std::make_shared<ProcessConnection>(plugin, generation);
  const Status started = connection->start(reply);
  if (!started.ok()) {
    connection->die(started, false);
    return started;
  }
  return std::shared_ptr<Connection>(std::move(connection));
}

std::string ProcessConnection::describe() const {
  return "plugin host '" + plugin_.name() + "' (pid " + std::to_string(pid_) + ")";
}

Status ProcessConnection::start(HelloReply& reply) {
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
  channel_ = std::make_unique<Channel>(std::make_unique<platform::IpcStream>(std::move(stream)),
                                       options.chunk_bytes, &copy_stats_of(options));
  FE_RETURN_IF_ERROR(handshake(deadline, reply));
  serve(std::move(channel_), nullptr);
  return {};
}

Result<platform::IpcStream> ProcessConnection::accept_host(platform::IpcListener& listener,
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

Status ProcessConnection::handshake(std::int64_t deadline, HelloReply& reply) {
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
  // No transport capability is offered yet: payloads are copied (FR-IPC-002).
  hello.transport = channel_->transport_kind();
  bool answered = false;
  Result<HelloReply> answer = exchange_hello(*channel_, hello, deadline, answered);
  if (!answer.ok()) {
    if (answered) {
      return {StatusCode::DataLoss,
              "plugin host for '" + plugin_.library() + "' sent a malformed handshake"};
    }
    return handshake_failure(answer.status(), deadline);
  }
  reply = std::move(answer).value();
  return check_reply(reply, "plugin host for '" + plugin_.library() + "'");
}

Status ProcessConnection::handshake_failure(const Status& read, std::int64_t deadline) {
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
ProcessConnection::~ProcessConnection() {
  // The heartbeat stops first: nothing may report the host's planned exit as a failure.
  stop_heartbeat();
  if (say_shutdown()) {
    Result<platform::ExitStatus> exited = [&] {
      const std::scoped_lock lock(child_mutex_);
      return child_.wait(kShutdownGraceNs);
    }();
    // A clean shutdown ends with code 0; anything else (a crash in the plugin's deinit, a
    // sanitizer report in an instrumented host) is reported.
    if (exited.ok() && (exited->code != 0 || exited->signal != 0)) {
      plugin_.report(LogLevel::Warn, describe() + " ended its shutdown with " + exited->to_string(),
                     Status(StatusCode::Internal, exited->to_string()));
    }
  }
  close_channels();
  {
    const std::scoped_lock lock(child_mutex_);
    if (child_.valid()) {
      child_.kill();
      static_cast<void>(child_.wait(-1));
    }
  }
  draining_done_.store(true);
  join_readers();
  for (std::thread* thread : {&out_, &err_}) {
    if (thread->joinable()) {
      thread->join();
    }
  }
}

void ProcessConnection::kill() noexcept {
  const std::scoped_lock lock(child_mutex_);
  child_.kill();
}

Status ProcessConnection::loss(const std::string& cause) {
  // Its exit status says how the host went.
  Result<platform::ExitStatus> exited = [&] {
    const std::scoped_lock lock(child_mutex_);
    return child_.wait(kExitStatusWaitNs);
  }();
  return {StatusCode::Unavailable,
          describe() + " " +
              (exited.ok() ? "ended: " + exited->to_string() : "is unreachable: " + cause)};
}

void ProcessConnection::drain(platform::IpcStream& pipe, bool is_stderr) {
  std::array<char, 4096> buffer{};
  std::string line;
  const LogLevel level = is_stderr ? LogLevel::Warn : LogLevel::Info;
  const auto emit = [&] {
    // The plugin's name is known once the handshake completed.
    plugin_.log_line(level, plugin_.component() + (is_stderr ? " stderr" : " stdout"), line);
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

std::size_t ProcessConnection::read_output(const platform::IpcStream& pipe,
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

}  // namespace fe::process_plugin
