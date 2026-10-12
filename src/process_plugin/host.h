// The plugin host process (flowengine-plugin-host, B8): loads one dynamic library plugin
// with the B7 loader and serves its node types to the engine that started it over the
// protocol of process_plugin/protocol.h. A remote host (flowengine-remote-host, C2) serves
// engine sessions over TCP with the same code (RemoteSession).
#pragma once

#include <cstdint>
#include <memory>
#include <string>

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
// Why a remote session ended without the engine's Shutdown (not a process exit code).
inline constexpr int kSessionLost = 6;

// What a remote host serves every session with.
struct RemoteSessionSetup {
  // The plugin library and the loader's checks: the host's operator chooses them; the
  // library and loader options of an engine's Hello are ignored.
  std::string library;
  PluginLoaderOptions loader;
  // The session token of the HelloReply; the data connection presents it.
  std::uint64_t session = 0;
  // The data connection must arrive this long after the HelloReply.
  std::int64_t attach_timeout_ns = 0;
  // Plugin code that has not returned this long after the session ended ends the process
  // (kExitStuck).
  std::int64_t stuck_timeout_ns = 0;
};

class Host;

// One engine session of a remote host: the plugin host's serving over a control and a data
// channel. The session ends, not the process, when the engine shuts it down, goes away,
// breaks the protocol or misses its heartbeats.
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
  // (kExitHandshake, kExitProtocol, kExitHeartbeat, kSessionLost).
  int run(std::unique_ptr<Channel> control, const Hello& hello);
  // Takes the data connection whose Hello named this session and answers it. FailedPrecondition
  // when the session has one already or has ended (the caller then refuses the connection).
  Status attach(std::unique_ptr<Channel>& data, const Hello& hello);
  // Ends the session (the host is stopping).
  void end() noexcept;

 private:
  std::unique_ptr<Host> host_;
};

}  // namespace fe::process_plugin
