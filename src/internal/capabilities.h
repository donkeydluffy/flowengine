// Capabilities contributed by optional modules. fe_core never depends on those modules:
// a module that is linked in reports itself here, and engine_capabilities() reads it.
#pragma once

namespace fe::detail {

// Set by the plugin loader (fe_plugins) when it is linked into the program.
void set_dynamic_plugins_supported(bool supported) noexcept;
bool dynamic_plugins_supported() noexcept;
// Set by the process plugin loader (fe_process_plugins) when it is linked into the program.
void set_process_plugins_supported(bool supported) noexcept;
bool process_plugins_supported() noexcept;
// Set by the remote node loader (fe_remote) when it is linked into the program.
void set_remote_nodes_supported(bool supported) noexcept;
bool remote_nodes_supported() noexcept;

}  // namespace fe::detail
