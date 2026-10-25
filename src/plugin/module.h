// A loaded plugin library: its manifest, accounting record and node types.
#pragma once

#include <memory>
#include <string>
#include <vector>

#include "flowengine/plugin/abi.h"
#include "flowengine/plugin_loader.h"
#include "flowengine/status.h"

#include "platform/dynamic_library.h"
#include "plugin/host.h"

namespace fe::plugin_host {

// Claims a mapped library (by its manifest) for one loader; false when another loader in
// this process holds it. Module's destructor releases the claim.
bool claim_library(const fe_plugin_manifest* manifest);
void release_library(const fe_plugin_manifest* manifest) noexcept;

// The code signature check of PluginLoader::load() for the library at `resolved` (absolute):
// Unchecked when options require none; the library's signature when it is Signed; otherwise
// the refusal (PermissionDenied, Unimplemented where signatures are unsupported,
// InvalidArgument for a requirement the platform cannot parse). The process plugin loader
// runs it in the engine before it starts a plugin host.
Result<PluginSignature> check_signature(const std::string& resolved,
                                        const PluginLoaderOptions& options);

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
  // Whether the module's node types are in the loader's registry (guarded by the loader).
  bool registered() const noexcept { return registered_; }
  void set_registered(bool registered) noexcept { registered_ = registered; }
  PluginInfo& info() noexcept { return info_; }
  const PluginInfo& info() const noexcept { return info_; }
  // Stable addresses (registry closures point at the entries).
  std::vector<std::unique_ptr<NodeTypeEntry>>& types() noexcept { return types_; }
  const std::vector<std::unique_ptr<NodeTypeEntry>>& types() const noexcept { return types_; }

 private:
  bool initialized_ = false;
  bool registered_ = false;
  PluginInfo info_;
  std::vector<std::unique_ptr<NodeTypeEntry>> types_;
  platform::DynamicLibrary library_;
  const fe_plugin_manifest* manifest_;
  std::unique_ptr<fe_host> host_;
};

}  // namespace fe::plugin_host
