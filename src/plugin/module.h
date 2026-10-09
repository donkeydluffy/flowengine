// A loaded plugin library: its manifest, accounting record and node types.
#pragma once

#include <memory>
#include <vector>

#include "flowengine/plugin/abi.h"
#include "flowengine/plugin_loader.h"

#include "platform/dynamic_library.h"
#include "plugin/host.h"

namespace fe::plugin_host {

// Shared by the loader, every registry entry, graph revision and node instance of the
// plugin (they hold std::shared_ptr<Module>): the library stays loaded while any exists.
class Module {
 public:
  Module(platform::DynamicLibrary library, const fe_plugin_manifest* manifest,
         std::unique_ptr<fe_host> host) noexcept;
  Module(const Module&) = delete;
  Module& operator=(const Module&) = delete;
  Module(Module&&) = delete;
  Module& operator=(Module&&) = delete;
  // Calls deinit and closes the library. When the plugin still holds handles (it leaked
  // them) the library and the accounting record are kept for the rest of the process, so
  // nothing they reference is freed; this is logged.
  ~Module();

  const fe_plugin_manifest& manifest() const noexcept { return *manifest_; }
  fe_host* host() noexcept { return host_.get(); }
  const fe_host* host() const noexcept { return host_.get(); }

  // Marks init() as succeeded: deinit() is due on destruction.
  void set_initialized() noexcept { initialized_ = true; }
  PluginInfo& info() noexcept { return info_; }
  const PluginInfo& info() const noexcept { return info_; }
  // Stable addresses (registry closures point at the entries).
  std::vector<std::unique_ptr<NodeTypeEntry>>& types() noexcept { return types_; }
  const std::vector<std::unique_ptr<NodeTypeEntry>>& types() const noexcept { return types_; }

 private:
  bool initialized_ = false;
  PluginInfo info_;
  std::vector<std::unique_ptr<NodeTypeEntry>> types_;
  platform::DynamicLibrary library_;
  const fe_plugin_manifest* manifest_;
  std::unique_ptr<fe_host> host_;
};

}  // namespace fe::plugin_host
