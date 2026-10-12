// The remote host (flowengine-remote-host, C2/C3, PRD §15.4): listens on an explicit TCP
// endpoint and serves the node types of one plugin library, loaded once at start, to engines
// that connect to it, up to --max-concurrent-sessions at once (each a fixed peer,
// FR-REMOTE-002). Each session is a control and a data connection bound by the session token
// of the handshake (FR-REMOTE-001), served by the plugin host's code (process_plugin/host.h);
// a lost session waits --resume-window-ms for the engine to resume it (FR-REMOTE-003).
#pragma once

namespace fe::remote {

// `flowengine-remote-host --listen <host>:<port> --plugin <library> [--trusted-network]
// [--max-sessions <n>] [limits]` (docs/remote-nodes.md lists the limits). Listening on a
// non-loopback address needs --trusted-network: the connection has no TLS, so it must stay on a
// trusted network or behind a gateway that adds it (docs/remote-nodes.md). Prints "listening on
// <host>:<port>" once it accepts engines. Returns the exit code: 0 after --max-sessions sessions, 2
// for bad arguments, a plugin that does not load or an endpoint it may not or cannot listen on, 5
// when plugin code did not return after its session ended.
int run_remote_host(int argc, char** argv);

}  // namespace fe::remote
