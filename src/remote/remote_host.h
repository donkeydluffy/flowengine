// The remote host (flowengine-remote-host, C2, PRD §15.4): listens on an explicit TCP
// endpoint and serves the node types of one plugin library to engines that connect to it,
// one engine session at a time (fixed peer, FR-REMOTE-002). Each session is a control and a
// data connection bound by the session token of the handshake (FR-REMOTE-001), served by the
// plugin host's code (process_plugin/host.h).
#pragma once

namespace fe::remote {

// `flowengine-remote-host --listen <host>:<port> --plugin <library> [--trusted-network]
// [--max-sessions <n>]`. Listening on a non-loopback address needs --trusted-network: the
// connection has no TLS, so it must stay on a trusted network or behind a gateway that adds
// it (docs/remote-nodes.md). Prints "listening on <host>:<port>" once it accepts engines.
// Returns the exit code: 0 after --max-sessions sessions, 2 for bad arguments or an endpoint
// it may not or cannot listen on, 5 when plugin code did not return after its session ended.
int run_remote_host(int argc, char** argv);

}  // namespace fe::remote
