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
#include "plugin/module.h"
#include "process_plugin/protocol.h"
#include "process_plugin/session.h"
#ifdef FE_WITH_SHM_IPC
#include "process_plugin/shm_link.h"
#endif

namespace fe::process_plugin {
namespace {

constexpr std::int64_t kShutdownGraceNs = 2'000'000'000;
constexpr std::int64_t kExitStatusWaitNs = 1'000'000'000;
constexpr std::int64_t kAcceptSliceNs = 50'000'000;
constexpr std::int64_t kDrainSliceNs = 100'000'000;
// Longest host output line kept (longer lines are split).
constexpr std::size_t kMaxLine = 4096;

}  // namespace

platform::SandboxPolicy sandbox_policy(const SandboxOptions& options) {
  platform::SandboxPolicy policy;
  policy.level = static_cast<platform::SandboxLevel>(options.level);
  policy.network = static_cast<platform::SandboxNetwork>(options.network);
  policy.scratch_dir = options.scratch_dir;
  policy.read_paths = options.read_paths;
  return policy;
}

bool untrusted(const ProcessPluginOptions& options) noexcept {
  return !options.loader.sha256_allowlist.has_value() || options.loader.sha256_allowlist->empty();
}

Result<std::shared_ptr<Connection>> ProcessConnection::launch(Plugin& plugin,
                                                              std::uint32_t generation,
                                                              std::uint64_t /*resume*/,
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
  return "plugin host '" + plugin().name() + "' (pid " + std::to_string(pid()) + ")";
}

Status ProcessConnection::start(HelloReply& reply) {
  const ProcessPluginOptions& options = plugin().options();
  // The code signature (FR-SEC-005) is checked here, in the engine, before every start of a
  // host: the platform's verification needs system services a sandboxed host may not reach.
  FE_ASSIGN_OR_RETURN(PluginSignature signature,
                      plugin_host::check_signature(plugin().library(), options.loader));
  FE_RETURN_IF_ERROR(make_pool("plugin_host:" + plugin().name()));
  const bool sandboxed = options.sandbox.level != SandboxLevel::None;
  FE_ASSIGN_OR_RETURN(platform::IpcListener listener, platform::IpcListener::create(sandboxed));
  platform::SpawnOptions spawn;
  spawn.executable = plugin().host_executable();
  spawn.args = {"--connect", listener.name()};
  spawn.limits.memory_bytes = options.max_memory_bytes;
  spawn.limits.cpu_time_ns =
      static_cast<std::uint64_t>(std::max<std::int64_t>(0, options.max_cpu_time_ns));
  spawn.limits.open_files = options.max_open_files;
  spawn.limits.file_bytes = options.max_file_bytes;
  spawn.limits.processes = options.max_processes;
  spawn.limits.cpu_millicores = options.max_cpu_millicores;
  // Windows applies the sandbox when it starts the host; POSIX hosts confine themselves.
  spawn.sandbox = sandbox_policy(options.sandbox);
  {
    FE_ASSIGN_OR_RETURN(platform::ChildProcess child, platform::ChildProcess::spawn(spawn));
    const std::scoped_lock lock(child_mutex_);
    child_ = std::move(child);
    set_pid(child_.pid());
  }
  out_ = std::thread([this] { drain(child_.stdout_pipe(), false); });
  err_ = std::thread([this] { drain(child_.stderr_pipe(), true); });

  const std::int64_t deadline =
      detail::saturating_add(detail::monotonic_ns(), options.start_timeout_ns);
  FE_ASSIGN_OR_RETURN(platform::IpcStream stream, accept_host(listener, deadline));
  listener.close();
  auto channel = std::make_unique<Channel>(std::make_unique<platform::IpcStream>(std::move(stream)),
                                           options.chunk_bytes, &copy_stats_of(options),
                                           &plugin().counters(false));
  FE_RETURN_IF_ERROR(handshake(*channel, deadline, reply));
  // A host of version 6 or later checksums its chunks, and expects ours to be (E3).
  channel->set_chunk_checksums(reply.version >= kChunkChecksumVersion);
  reply.signature = std::move(signature);
  add_spawn_limits(reply);
  FE_RETURN_IF_ERROR(check_sandbox(reply));
#ifdef FE_WITH_SHM_IPC
  // Both ends set the bit (handshake() kept only what both set): payloads of SharedMemory
  // pools travel through shared memory (C13).
  if ((reply.transport_capabilities & kTransportSharedMemory) != 0) {
    channel->share(make_owner_link());
  }
#endif
  serve(std::move(channel), nullptr, reply);
  return {};
}

// The limits the engine applied when it started the host (POSIX: processes, CPU bandwidth,
// the cgroup memory limit), and those an older host was not told of (FR-SEC-009: reported,
// never silently dropped).
void ProcessConnection::add_spawn_limits(HelloReply& reply) {
  const ProcessPluginOptions& options = plugin().options();
  const platform::LimitReport spawned = [&] {
    const std::scoped_lock lock(child_mutex_);
    return child_.limits();
  }();
  reply.limits_applied.insert(reply.limits_applied.end(), spawned.applied.begin(),
                              spawned.applied.end());
  reply.limits_unsupported.insert(reply.limits_unsupported.end(), spawned.unsupported.begin(),
                                  spawned.unsupported.end());
  if (reply.version < kLimitFieldsVersion) {
    const std::string why = ": the plugin host speaks protocol version " +
                            std::to_string(reply.version) + ", which has no such limit";
    if (options.max_open_files != 0) {
      reply.limits_unsupported.push_back("open files limit" + why);
    }
    if (options.max_file_bytes != 0) {
      reply.limits_unsupported.push_back("file size limit" + why);
    }
  }
}

// A host older than the sandbox fields was not told of the sandbox (FR-SEC-006: reported,
// never silently dropped), so it runs unconfined: only SandboxFailurePolicy::Degrade accepts
// that. In a build with FE_WITH_SANDBOX, also says why an untrusted plugin runs at least at
// standard.
Status ProcessConnection::check_sandbox(HelloReply& reply) const {
  const SandboxOptions& sandbox = plugin().options().sandbox;
  if (sandbox.level == SandboxLevel::None) {
    return {};
  }
#ifdef FE_WITH_SANDBOX
  if (untrusted(plugin().options())) {
    reply.sandbox_applied.insert(
        reply.sandbox_applied.begin(),
        "untrusted plugin (no SHA-256 allowlist pins its library): level at least standard "
        "(FR-SEC-006)");
  }
#endif
  const bool degrade = sandbox.on_unsupported == SandboxFailurePolicy::Degrade;
  if (reply.version >= kSandboxFieldsVersion) {
    // A host refuses a sandbox it cannot enforce; one that answers without it is not trusted
    // either.
    if (!degrade && reply.sandbox_level < static_cast<std::uint8_t>(sandbox.level)) {
      return failed_precondition_error("plugin host for '" + plugin().library() +
                                       "' answered without the sandbox it was asked for");
    }
    return {};
  }
  const std::string why = "sandbox: the plugin host speaks protocol version " +
                          std::to_string(reply.version) + ", which has no sandbox";
  if (!degrade) {
    return failed_precondition_error("plugin host for '" + plugin().library() +
                                     "' cannot be sandboxed: " + why);
  }
  reply.sandbox_unsupported.push_back(why);
  return {};
}

Result<platform::IpcStream> ProcessConnection::accept_host(platform::IpcListener& listener,
                                                           std::int64_t deadline) {
  // Accept in slices so that a host that exits at once is noticed before the timeout.
  const ProcessPluginOptions& options = plugin().options();
  for (;;) {
    Result<platform::IpcStream> accepted = listener.accept(kAcceptSliceNs, pid());
    if (accepted.ok() || accepted.status().code() != StatusCode::DeadlineExceeded) {
      return accepted;
    }
    Result<platform::ExitStatus> exited = [&] {
      const std::scoped_lock lock(child_mutex_);
      return child_.wait(0);
    }();
    if (exited.ok()) {
      return Status(StatusCode::Unavailable, "plugin host '" + plugin().host_executable() +
                                                 "' exited during start: " + exited->to_string());
    }
    if (detail::monotonic_ns() >= deadline) {
      return Status(StatusCode::DeadlineExceeded,
                    "plugin host '" + plugin().host_executable() + "' did not connect within " +
                        std::to_string(options.start_timeout_ns / 1'000'000) + " ms");
    }
  }
}

Status ProcessConnection::handshake(Channel& channel, std::int64_t deadline, HelloReply& reply) {
  const ProcessPluginOptions& options = plugin().options();
  Hello hello;
  hello.library = plugin().library();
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
  hello.max_open_files = options.max_open_files;
  hello.max_file_bytes = options.max_file_bytes;
  hello.max_processes = options.max_processes;
  hello.max_cpu_millicores = options.max_cpu_millicores;
  hello.sandbox_level = static_cast<std::uint8_t>(options.sandbox.level);
  hello.sandbox_network = static_cast<std::uint8_t>(options.sandbox.network);
  hello.sandbox_scratch_dir = options.sandbox.scratch_dir;
  hello.sandbox_read_paths = options.sandbox.read_paths;
  hello.sandbox_degrade = options.sandbox.on_unsupported == SandboxFailurePolicy::Degrade;
  hello.domain = options.host_domain;
  hello.transport = channel.transport_kind();
  // Without shared memory (C13) payloads are copied (FR-IPC-002).
#ifdef FE_WITH_SHM_IPC
  if (shared_memory_offered(hello.transport)) {
    hello.transport_capabilities |= kTransportSharedMemory;
  }
#endif
  // Artifact reads (D8) when the loader has an engine whose catalog serves them.
  if (plugin().artifacts() != nullptr) {
    hello.transport_capabilities |= kTransportArtifactRead;
  }
  // Codecs (E10): of the loader's registry.
  plugin().offer_codecs(hello);
  bool answered = false;
  Result<HelloReply> answer = exchange_hello(channel, hello, deadline, answered);
  if (!answer.ok()) {
    if (answered) {
      return {StatusCode::DataLoss,
              "plugin host for '" + plugin().library() + "' sent a malformed handshake"};
    }
    return handshake_failure(answer.status(), deadline);
  }
  reply = std::move(answer).value();
  // A capability is in use only when both ends set it.
  reply.transport_capabilities &= hello.transport_capabilities;
  const std::string who = "plugin host for '" + plugin().library() + "'";
  FE_RETURN_IF_ERROR(check_reply(reply, who));
  return plugin().check_codecs(reply, who);
}

Status ProcessConnection::handshake_failure(const Status& read, std::int64_t deadline) {
  if (detail::monotonic_ns() >= deadline) {
    return {StatusCode::DeadlineExceeded,
            "plugin host for '" + plugin().library() + "' did not complete the handshake within " +
                std::to_string(plugin().options().start_timeout_ns / 1'000'000) + " ms"};
  }
  Result<platform::ExitStatus> exited = [&] {
    const std::scoped_lock lock(child_mutex_);
    return child_.wait(kExitStatusWaitNs);
  }();
  return {read.code() == StatusCode::Unavailable ? StatusCode::Unavailable : StatusCode::DataLoss,
          "plugin host for '" + plugin().library() + "' failed the handshake: " + read.message() +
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
      plugin().report(LogLevel::Warn,
                      describe() + " ended its shutdown with " + exited->to_string(),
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
    plugin().log_line(level, plugin().component() + (is_stderr ? " stderr" : " stdout"), line);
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
