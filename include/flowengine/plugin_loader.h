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
//   code signature             required (PluginLoaderOptions::require_signature or a
//                              signature_requirement) and the library is not Signed
//                              (FR-SEC-005)                              PermissionDenied
//                              required and the platform has no code signing API
//                              (Linux, Android, iOS)                     Unimplemented
//                              an invalid signature_requirement          InvalidArgument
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
// The digest and the signature are checked before the library is opened, so a library that is
// not allowed never runs any code, provided the file does not change between the checks and
// the open: the library is checked and then opened by path, so the plugin directory must not be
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

// A plugin library's code signature as the platform verified it (FR-SEC-005).
enum class PluginSignatureStatus : std::uint8_t {
  // Not verified: no signature was required.
  Unchecked = 0,
  // The platform has no code signing API (Linux, Android, iOS): pin the library with
  // PluginLoaderOptions::sha256_allowlist instead.
  Unsupported = 1,
  Unsigned = 2,
  // A signature that does not verify: the file changed after signing, or it is malformed.
  Invalid = 3,
  // A valid signature that does not meet the requirement: ad-hoc (no certificate),
  // self-signed or an untrusted chain, or another signer than the requirement names.
  Untrusted = 4,
  // A valid signature that meets the requirement.
  Signed = 5,
};

// "unchecked", "unsupported", "unsigned", "invalid", "untrusted", "signed".
std::string_view plugin_signature_status_name(PluginSignatureStatus status) noexcept;

struct PluginSignature {
  PluginSignatureStatus status = PluginSignatureStatus::Unchecked;
  // Who signed the library, when the signature is valid: macOS the signing certificate's
  // subject and team ID ("Developer ID Application: Acme (ABCDE12345), team ABCDE12345") or
  // "ad-hoc, cdhash <hex>"; Windows the signer certificate's subject and SHA-256. Never a path.
  std::string signer;
  // Why the status is not Signed.
  std::string detail;

  // "signed (<signer>)", "untrusted (<signer>)", "unsigned", ...
  std::string to_string() const;
};

struct PluginLoaderOptions {
  // false = safe mode: every load fails with PermissionDenied (FR-SEC-010).
  bool allow_dynamic_loading = true;
  // SHA-256 digests (64 hex digits, any case) of the libraries allowed to load (FR-SEC-005).
  // Unset = no allowlist; an empty list allows nothing.
  std::optional<std::vector<std::string>> sha256_allowlist;
  // The library must carry a valid platform code signature that meets signature_requirement
  // (FR-SEC-005; docs/plugin-sdk.md "Signatures"). Independent of the allowlist: when both are
  // configured, both must pass. Revocation is not checked over the network.
  bool require_signature = false;
  // What the signature must meet; non-empty implies require_signature. macOS: a code
  // requirement (`anchor apple generic and certificate leaf[subject.OU] = "ABCDE12345"` pins
  // a team ID); empty = `anchor apple generic` (an Apple-issued certificate). Windows: the
  // SHA-256 of the signer certificate (64 hex digits); empty = a chain to a trusted root. An
  // ad-hoc signature never passes.
  std::string signature_requirement;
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
  // The code signature (Unchecked unless one was required).
  PluginSignature signature;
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
