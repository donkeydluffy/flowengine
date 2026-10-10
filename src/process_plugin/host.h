// The plugin host process (flowengine-plugin-host, B8): loads one dynamic library plugin
// with the B7 loader and serves its node types to the engine that started it over the
// protocol of process_plugin/protocol.h.
#pragma once

namespace fe::process_plugin {

// Runs the host: `flowengine-plugin-host --connect <endpoint>`. Returns the process exit
// code: 0 after the engine's Shutdown, 2 for bad arguments or a protocol violation by the
// engine, 3 when the engine's heartbeat stopped, 4 when the handshake failed. When the
// engine goes away (end of stream) the host ends at once, whatever its plugin is doing.
int run_plugin_host(int argc, char** argv);

}  // namespace fe::process_plugin
