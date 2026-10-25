// The connection to a plugin host process the engine started (B8): spawns
// flowengine-plugin-host, accepts its connection on a local channel (platform/ipc.h) and
// captures its stdout and stderr into the log.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>

#include "flowengine/process_plugin.h"
#include "flowengine/status.h"

#include "platform/ipc.h"
#include "platform/process.h"
#include "platform/sandbox.h"
#include "process_plugin/protocol.h"
#include "process_plugin/session.h"

namespace fe::process_plugin {

// The sandbox of the host as the platform layer takes it.
platform::SandboxPolicy sandbox_policy(const SandboxOptions& options);

// A plugin whose library no SHA-256 allowlist pins (FR-SEC-006): in a build with
// FE_WITH_SANDBOX it runs at least at SandboxLevel::Standard.
bool untrusted(const ProcessPluginOptions& options) noexcept;

class ProcessConnection final : public Connection {
 public:
  ProcessConnection(Plugin& plugin, std::uint32_t generation) noexcept
      : Connection(plugin, generation) {}
  ProcessConnection(const ProcessConnection&) = delete;
  ProcessConnection& operator=(const ProcessConnection&) = delete;
  ProcessConnection(ProcessConnection&&) = delete;
  ProcessConnection& operator=(ProcessConnection&&) = delete;
  // Asks a live host to shut down (then kills it after a grace period) and joins the threads.
  ~ProcessConnection() override;

  // Spawns the host, accepts its connection and runs the handshake.
  Status start(HelloReply& reply) override;
  std::string describe() const override;

  // Plugin::Launcher of process plugins (a plugin host has no session to resume).
  static Result<std::shared_ptr<Connection>> launch(Plugin& plugin, std::uint32_t generation,
                                                    std::uint64_t resume, HelloReply& reply);

 protected:
  void kill() noexcept override;
  // Dies with the host's exit status when it has exited, so a crash reads the same whether a
  // write or the reader noticed it first.
  Status loss(const std::string& cause) override;

 private:
  Result<platform::IpcStream> accept_host(platform::IpcListener& listener, std::int64_t deadline);
  Status handshake(Channel& channel, std::int64_t deadline, HelloReply& reply);
  Status handshake_failure(const Status& read, std::int64_t deadline);
  void add_spawn_limits(HelloReply& reply);
  Status check_sandbox(HelloReply& reply) const;
  void drain(platform::IpcStream& pipe, bool is_stderr);
  // The next output of the host's pipe into `buffer`; 0 at its end or once draining is done.
  std::size_t read_output(const platform::IpcStream& pipe, std::array<char, 4096>& buffer) const;

  platform::ChildProcess child_;
  mutable std::mutex child_mutex_;
  std::thread out_;
  std::thread err_;
  // The host was reaped: the output readers stop at the next quiet moment.
  std::atomic<bool> draining_done_{false};
};

}  // namespace fe::process_plugin
