// The plugin host process (flowengine-plugin-host, B8): loads one dynamic library plugin
// with the B7 loader and serves its node types to the engine that started it over the
// protocol of process_plugin/protocol.h. A remote host (flowengine-remote-host, C2/C3) serves
// engine sessions over TCP with the same code (RemoteSession).
#pragma once

#include <cstdint>
#include <memory>
#include <string>
#include <vector>

#include "flowengine/node_registry.h"
#include "flowengine/plugin_loader.h"
#include "flowengine/status.h"

#include "process_plugin/protocol.h"

namespace fe::process_plugin {

// Runs the host: `flowengine-plugin-host --connect <endpoint>`. Returns the process exit
// code: 0 after the engine's Shutdown, 2 for bad arguments or a protocol violation by the
// engine, 3 when the engine's heartbeat stopped, 4 when the handshake failed. When the
// engine goes away (end of stream) the host ends at once, whatever its plugin is doing.
int run_plugin_host(int argc, char** argv);

// The program name of the host's stderr lines ("flowengine-plugin-host"); set before any
// thread starts.
extern const char* g_host_program;  // NOLINT(*-avoid-non-const-global-variables)
// A line on the host's stderr (the engine captures a plugin host's into its log).
void say(const std::string& message) noexcept;

// Exit codes of the hosts (see run_plugin_host()), and of a remote host whose plugin code
// did not return after its session ended (the process is the only way to stop it).
inline constexpr int kExitShutdown = 0;
inline constexpr int kExitProtocol = 2;
inline constexpr int kExitHeartbeat = 3;
inline constexpr int kExitHandshake = 4;
inline constexpr int kExitStuck = 5;
// Why a remote session ended without the engine's Shutdown (not process exit codes): its
// connections were lost (and it was not resumed in time), or it was idle too long.
inline constexpr int kSessionLost = 6;
inline constexpr int kSessionIdle = 7;

// What a remote host serves every session with. The host's operator chooses the plugin and
// the limits; the library, loader options and process limits of an engine's Hello are
// ignored.
struct RemoteSessionSetup {
  // The node types of the plugin the remote host loaded at start, and its information. The
  // registry outlives every session.
  const NodeRegistry* registry = nullptr;
  PluginInfo plugin;
  // The session token of the HelloReply; the data connection presents it, and so does a
  // control connection that resumes the session.
  std::uint64_t session = 0;
  // The data connection must arrive this long after the HelloReply.
  std::int64_t attach_timeout_ns = 0;
  // Plugin code that has not returned this long after the session ended ends the process
  // (kExitStuck).
  std::int64_t stuck_timeout_ns = 0;
  // Per session (FR-REMOTE-003): how long a session whose connections were lost keeps its
  // node instances for the engine to resume it; 0 = it ends with its connections.
  std::int64_t resume_window_ns = 0;
  // Per session (FR-SEC-009): payload bytes per second in each direction (inputs the plugin
  // takes, outputs it sends); 0 = unlimited.
  std::uint64_t bandwidth_bytes_per_s = 0;
  // Per session: an activation running longer is cancelled and fails with DeadlineExceeded;
  // 0 = no limit.
  std::int64_t max_call_ns = 0;
  // Per session: a session without calls for this long ends; 0 = no limit.
  std::int64_t idle_timeout_ns = 0;
  // The newest protocol version the host speaks (kProtocolVersion unless its operator pins an
  // older one to keep engines off a feature, e.g. --max-protocol-version 5: no chunk
  // checksums). At least kSessionFieldsVersion.
  std::uint32_t max_protocol_version = 0;
  // Limits of the whole host (memory, CPU time, sessions) as applied, and those the platform
  // could not apply, reported to every engine with the session's own
  // (HelloReply::limits_applied, limits_unsupported).
  std::vector<std::string> host_limits;
  std::vector<std::string> host_limits_unsupported;
};

class Host;

// One engine session of a remote host: the plugin host's serving over a control and a data
// channel. The session ends, not the process, when the engine shuts it down, breaks the
// protocol, is idle too long, or loses its connections (missed heartbeats included) and does
// not resume the session within the resume window.
class RemoteSession {
 public:
  explicit RemoteSession(RemoteSessionSetup setup);
  RemoteSession(const RemoteSession&) = delete;
  RemoteSession& operator=(const RemoteSession&) = delete;
  RemoteSession(RemoteSession&&) = delete;
  RemoteSession& operator=(RemoteSession&&) = delete;
  ~RemoteSession();

  // Answers `hello` (received on `control`), then serves until the session ends and every
  // instance is gone: kExitShutdown after the engine's Shutdown, otherwise why it ended
  // (kExitHandshake, kExitProtocol, kExitHeartbeat, kSessionLost, kSessionIdle).
  int run(std::unique_ptr<Channel> control, const Hello& hello);
  // Takes the data connection whose Hello named this session and answers it. FailedPrecondition
  // when the session has one already or has ended (the caller then refuses the connection).
  Status attach(std::unique_ptr<Channel>& data, const Hello& hello);
  // Takes a control connection whose Hello presents this session's token: the engine
  // reconnects. Connections of the session still open are dropped; run() answers the Hello
  // with the session's HelloReply (same token: resumed) once plugin code started for the lost
  // connections has returned, and the engine then attaches a data connection again.
  // FailedPrecondition when the session ended or cannot be resumed (no resume window),
  // Unavailable while another connection resumes it.
  Status resume(std::unique_ptr<Channel>& control, const Hello& hello);
  // Ends the session (the host is stopping).
  void end() noexcept;
  // The session ended (its plugin code may still be returning).
  bool ended() const noexcept;

 private:
  std::unique_ptr<Host> host_;
};

}  // namespace fe::process_plugin
