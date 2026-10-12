// Engine side of a process plugin: the host process and its connection (Connection), and
// the plugin record shared by the loader, the registry entries and every node adapter
// (Plugin), which restarts a failed host per its policy.
//
// Threads per connection: a reader (takes every frame, routes it to the call it belongs
// to, never blocks on a consumer), a heartbeat sender/checker, and one per output pipe of
// the host (stdout, stderr). A call's frames (Emit, Log, SourceDone, Position, then its
// Reply) are handled by the thread that made the call, so packets reach the engine on the
// activation's own thread and the reader never waits for a slow downstream.
#pragma once

#include <array>
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/copy_stats.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/process_plugin.h"
#include "flowengine/status.h"

#include "internal/event_bus.h"
#include "platform/ipc.h"
#include "platform/process.h"
#include "process_plugin/protocol.h"

namespace fe::process_plugin {

class Plugin;

// One call in flight: the frames the host sent for it, consumed by the calling thread.
struct PendingCall {
  std::mutex mutex;
  std::condition_variable ready;
  std::deque<Incoming> inbox;
  // Cost (frame_cost()) of the frames in `inbox`: bounded by the Emit window plus one
  // largest message, whatever the host sends.
  std::uint64_t queued = 0;
  // Cost of the Emits received and not acknowledged yet (bounded by the window).
  std::uint64_t unacked = 0;
  // Log lines dropped because the inbox was full.
  std::uint64_t dropped_logs = 0;
  // Process/Flush: Emit, SourceDone and Position are allowed.
  bool activation = false;
  // The Reply arrived (nothing more may come for this call).
  bool replied = false;
  // The connection ended before the Reply.
  bool ended = false;
};

// A running host process and its channel. Created by start(); dies once (die()).
class Connection {
 public:
  // `plugin` outlives the connection (it owns it; callers holding a connection hold the
  // plugin too).
  Connection(Plugin& plugin, std::uint32_t generation) noexcept;
  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;
  Connection(Connection&&) = delete;
  Connection& operator=(Connection&&) = delete;
  // Asks a live host to shut down (then kills it after a grace period) and joins the threads.
  ~Connection();

  // Spawns the host, accepts its connection and runs the handshake; `reply` receives the
  // host's answer.
  Status start(HelloReply& reply);

  // ResourceExhausted when `message` exceeds the negotiated message limit.
  Status check_size(const Outgoing& message) const { return check_limits(message, limits_); }
  // Registers a call and sends its request. Unavailable when the connection is dead.
  Result<std::shared_ptr<PendingCall>> begin(Outgoing& request, bool activation);
  // Forgets a call (after its Reply or the connection's end).
  void finish(std::uint64_t call) noexcept;
  Status send(const Outgoing& message);

  bool alive() const noexcept { return !dead_.load(); }
  // Why it died (OK while alive).
  Status failure() const;
  std::uint32_t generation() const noexcept { return generation_; }
  std::int64_t pid() const noexcept { return pid_; }
  const ProcessPluginOptions& options() const noexcept;
  // Kills the host and fails every call in flight with `reason` (first call wins). With
  // `notify` the plugin reports the death (not for a host that failed to start).
  void die(const Status& reason, bool notify = true) noexcept;
  // The host broke the protocol: dies with DataLoss naming `what`.
  void violation(const std::string& what) noexcept;

 private:
  Result<platform::IpcStream> accept_host(platform::IpcListener& listener, std::int64_t deadline);
  Status handshake(std::int64_t deadline, HelloReply& reply);
  Status handshake_failure(const Status& read, std::int64_t deadline);
  // The channel to the host broke (`cause`): dies with the host's exit status when it has
  // exited, so a crash reads the same whether a write or the reader noticed it first.
  void lost(const std::string& cause);
  void reader();
  void heartbeat();
  void drain(platform::IpcStream& pipe, bool is_stderr);
  // The next output of the host's pipe into `buffer`; 0 at its end or once draining is done.
  std::size_t read_output(const platform::IpcStream& pipe, std::array<char, 4096>& buffer) const;
  void route(Incoming message);
  const char* admit(PendingCall& call, Incoming& message) const;

  Plugin& plugin_;
  const std::uint32_t generation_;
  std::int64_t pid_ = 0;
  platform::ChildProcess child_;
  std::mutex child_mutex_;
  std::unique_ptr<Channel> channel_;
  BufferPool pool_;
  FrameLimits limits_;
  std::uint64_t emit_window_ = 0;

  std::atomic<bool> dead_{false};
  mutable std::mutex mutex_;
  Status failure_;
  std::atomic<std::uint64_t> next_call_{1};
  std::map<std::uint64_t, std::shared_ptr<PendingCall>> calls_;
  std::atomic<std::int64_t> last_heard_ns_{0};

  std::mutex beat_mutex_;
  std::condition_variable beat_wake_;
  bool stopping_ = false;
  std::thread reader_;
  std::thread heartbeat_;
  std::thread out_;
  std::thread err_;
  // The host was reaped: the output readers stop at the next quiet moment.
  std::atomic<bool> draining_done_{false};
};

// A loaded process plugin.
class Plugin {
 public:
  Plugin(std::string library, ProcessPluginOptions options, std::shared_ptr<detail::EventBus> bus);
  Plugin(const Plugin&) = delete;
  Plugin& operator=(const Plugin&) = delete;
  Plugin(Plugin&&) = delete;
  Plugin& operator=(Plugin&&) = delete;
  ~Plugin();

  // Starts the first host (load()).
  Status start();
  // The live connection. A dead host is restarted when `restart` and the restart budget
  // allows (after the backoff); otherwise Unavailable with why it ended.
  Result<std::shared_ptr<Connection>> connection(bool restart);
  // Whether a restart is left in the budget.
  bool can_restart() const;
  // The live connection, if any (never waits for a restart).
  std::shared_ptr<Connection> current() const;
  // Stops the host (unload, destruction).
  void stop() noexcept;

  // Called by a dying connection.
  void on_death(const Connection& connection, const Status& reason) noexcept;
  // Log record (component "plugin-host:<name>") and EventKind::PluginProcess event.
  void report(LogLevel level, const std::string& message, const Status& error) noexcept;
  // A host's log line (stdout/stderr or a Log message outside of calls).
  void log_line(LogLevel level, std::string_view component,
                std::string_view message) const noexcept;

  const ProcessPluginOptions& options() const noexcept { return options_; }
  const std::string& library() const noexcept { return library_; }
  const std::string& host_executable() const noexcept { return host_; }
  // The plugin's manifest name (the library's file name before the first handshake).
  std::string name() const;
  // The handshake of the first host: plugin info and node types.
  const HelloReply& first() const noexcept { return first_; }
  ProcessPluginInfo info() const;
  std::atomic<std::int64_t>& instances() noexcept { return instances_; }

 private:
  Result<std::shared_ptr<Connection>> launch(std::uint32_t generation, HelloReply& reply);

  const std::string library_;
  const ProcessPluginOptions options_;
  std::string host_;
  // Guarded by mutex_.
  std::string name_;
  std::shared_ptr<detail::EventBus> bus_;
  HelloReply first_;
  std::atomic<std::int64_t> instances_{0};

  mutable std::mutex mutex_;
  std::condition_variable restarted_;
  bool restarting_ = false;
  std::shared_ptr<Connection> connection_;
  std::uint32_t generation_ = 0;
  std::uint32_t restarts_ = 0;
  std::string last_failure_;
  HelloReply current_;
};

}  // namespace fe::process_plugin
