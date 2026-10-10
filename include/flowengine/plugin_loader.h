// Dynamic library plugins (PRD §15.2; optional module fe_plugins, FE_WITH_PLUGINS).
//
// A plugin is a shared library implementing the C ABI of flowengine/plugin/abi.h. The
// loader registers its node types into a NodeRegistry, where they behave exactly like local
// node types (FR-PLUGIN-001): same descriptor, lifecycle, concurrency, Input Groups,
// checkpoints, freeze, operations, metrics and events. Packets and payload buffers cross the
// boundary as opaque, reference-counted handles, so data is never copied (FR-PLUGIN-011).
//
// load() checks, in this order, and refuses the library with the given code:
//   safe mode                  PluginLoaderOptions::allow_dynamic_loading is false
//                              (FR-SEC-010)                              PermissionDenied
//   SHA-256 allowlist          configured and the file's digest is not listed
//                              (FR-SEC-005)                              PermissionDenied
//                              configured and SHA-256 is unavailable     Unimplemented
//   loadable                   the OS loader refuses the file (wrong binary format or
//                              architecture, missing dependency)         FailedPrecondition
//   entry point                no fe_plugin_entry export                 NotFound
//   ABI version                outside [kOldestPluginAbiVersion, kPluginAbiVersion]
//                                                                        FailedPrecondition
//   platform, architecture, pointer size, build mode (FR-PLUGIN-012), host table size and
//   required host extensions (dependencies)                              FailedPrecondition
//   node types                 an invalid descriptor or a missing extension the descriptor
//                              needs                                     InvalidArgument
//                              a capability this host does not offer to plugins
//                              (ExternalAsync)                           Unimplemented
//                              a type ID already registered              AlreadyExists
//   one loader per library     the plugin name is loaded by this loader, or the library by
//                              another loader in the process             AlreadyExists
// The digest is computed before the library is opened, so a library that is not allowed
// never runs any code, provided the file does not change between the hash and the open:
// the library is hashed and then opened by path, so the plugin directory must not be
// writable by anyone less trusted than the process. The other checks read the library's manifest
// after it was opened but before any of its functions is called; a library's static initializers do
// run when it is opened (dynamic libraries are trusted in-process code, FR-SEC-006; untrusted
// plugins belong in a separate process).
//
// unload() (FR-PLUGIN-013) refuses with FailedPrecondition while anything from the plugin
// is alive: node instances, graph revisions or other copies of its node factories, or
// packet, buffer, pool, lease or builder handles the plugin holds. A loader destroyed
// while a plugin is still referenced keeps that library loaded until its last reference is
// gone (or for the rest of the process when the plugin leaked handles).
#pragma once

#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/node_registry.h"
#include "flowengine/status.h"

namespace fe {

// Plugin ABI version of this host (FE_PLUGIN_ABI_VERSION), independent of the SDK version
// (NFR-COMP-002), and the oldest ABI version it still loads.
inline constexpr std::uint32_t kPluginAbiVersion = 1;
inline constexpr std::uint32_t kOldestPluginAbiVersion = 1;

struct PluginLoaderOptions {
  // false = safe mode: every load fails with PermissionDenied (FR-SEC-010).
  bool allow_dynamic_loading = true;
  // SHA-256 digests (64 hex digits, any case) of the libraries allowed to load (FR-SEC-005).
  // Unset = no allowlist; an empty list allows nothing.
  std::optional<std::vector<std::string>> sha256_allowlist;
  // Refuse plugins built in another build mode (debug/release, see FE_PLUGIN_BUILD_*).
  bool require_matching_build_mode = true;
};

struct PluginInfo {
  // Manifest name (unique among loaded plugins), version and vendor.
  std::string name;
  std::string version;
  std::string vendor;
  // Absolute path of the library and its SHA-256 (lowercase hex; empty when no allowlist
  // was checked).
  std::string path;
  std::string sha256;
  std::uint32_t abi_version = 0;
  // Registered node type IDs, in the plugin's order.
  std::vector<std::string> node_types;
};

// What keeps a plugin loaded.
struct PluginReferences {
  std::uint64_t node_instances = 0;
  // Owned handles the plugin holds.
  std::uint64_t packets = 0;
  std::uint64_t buffers = 0;
  std::uint64_t builders = 0;
  std::uint64_t pools = 0;
  std::uint64_t leases = 0;
  // Copies of the plugin's node factories or parameter validators outside the registry
  // (graph revisions being the usual holders), node instances included.
  std::uint64_t factory_references = 0;

  bool any() const noexcept {
    return node_instances + packets + buffers + builders + pools + leases + factory_references != 0;
  }
  // "2 node instance(s), 1 packet(s)", or "none".
  std::string to_string() const;
};

// Loads plugins into `registry`, which must outlive the loader. Thread-safe.
class PluginLoader {
 public:
  explicit PluginLoader(NodeRegistry& registry, PluginLoaderOptions options = {});
  ~PluginLoader();
  PluginLoader(const PluginLoader&) = delete;
  PluginLoader& operator=(const PluginLoader&) = delete;
  PluginLoader(PluginLoader&&) = delete;
  PluginLoader& operator=(PluginLoader&&) = delete;

  // Loads the library at `path` and registers its node types (see the header comment for
  // the checks). Nothing stays registered or loaded when it fails.
  Result<PluginInfo> load(const std::string& path);
  // Unregisters the plugin's node types and unloads it. NotFound for an unknown name,
  // FailedPrecondition (with PluginReferences::to_string()) while it is referenced; the
  // plugin then stays loaded and registered.
  Status unload(std::string_view name);
  // Loaded plugins, in load order.
  std::vector<PluginInfo> plugins() const;
  // NotFound for an unknown name.
  Result<PluginReferences> references(std::string_view name) const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// SHA-256 of the file at `path` as 64 lowercase hex digits, computed with the platform's
// cryptography API (CommonCrypto, CNG, the Linux kernel crypto API). Unimplemented where
// the platform offers none; NotFound when the file cannot be read.
Result<std::string> sha256_file(const std::string& path);

}  // namespace fe
