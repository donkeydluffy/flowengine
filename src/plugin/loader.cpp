// PluginLoader: compatibility checks before a plugin runs (FR-PLUGIN-012, FR-SEC-005/010),
// registration of its node types, and unload only once nothing references it
// (FR-PLUGIN-013). See flowengine/plugin_loader.h for the order of the checks.
#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/log.h"
#include "flowengine/node_registry.h"
#include "flowengine/plugin/abi.h"
#include "flowengine/plugin_loader.h"
#include "flowengine/status.h"

#include "internal/capabilities.h"
#include "internal/immortal.h"
#include "platform/codesign.h"
#include "platform/dynamic_library.h"
#include "platform/sha256.h"
#include "plugin/host.h"
#include "plugin/module.h"

namespace fe {

static_assert(kPluginAbiVersion == FE_PLUGIN_ABI_VERSION,
              "kPluginAbiVersion must match flowengine/plugin/abi.h");
static_assert(kOldestPluginAbiVersion <= kPluginAbiVersion);

namespace plugin_host {

namespace {

// Libraries initialized by some loader in this process, by manifest address (one per mapped
// library). Every dlopen of a library shares its statics, so one library serves one loader
// at a time: a second loader would re-run init over the first one's state.
struct ActiveLibraries {
  std::mutex mutex;
  std::set<const fe_plugin_manifest*> manifests;
};

ActiveLibraries& active_libraries() noexcept {
  // Never destroyed: modules held by static objects may be released during shutdown.
  static detail::Immortal<ActiveLibraries> instance;
  return instance.get();
}

}  // namespace

bool claim_library(const fe_plugin_manifest* manifest) {
  ActiveLibraries& active = active_libraries();
  const std::scoped_lock lock(active.mutex);
  return active.manifests.insert(manifest).second;
}

void release_library(const fe_plugin_manifest* manifest) noexcept {
  ActiveLibraries& active = active_libraries();
  const std::scoped_lock lock(active.mutex);
  active.manifests.erase(manifest);
}

Module::Module(platform::DynamicLibrary library, const fe_plugin_manifest* manifest,
               std::unique_ptr<fe_host> host) noexcept
    : library_(std::move(library)), manifest_(manifest), host_(std::move(host)) {}

Module::~Module() {
  // Registry entries, graph revisions and node instances hold the module: none is left.
  // Owned handles are the plugin's own responsibility; if it leaked some, nothing may be
  // freed that they reach (this record) and no code they might call may be unmapped.
  if (host_->handles() != 0 || host_->instances.load() != 0) {
    LogRecord record;
    record.level = LogLevel::Error;
    record.component = "plugin_loader";
    const std::string message =
        "plugin '" + info_.name + "' still holds handles at unload; keeping the library loaded";
    record.message = message;
    record.code = StatusCode::FailedPrecondition;
    default_log_sink().write(record);
    library_.leak();
    // Intentionally leaked with the library: handles still point at it.
    [[maybe_unused]] const fe_host* leaked = host_.release();
    return;
  }
  if (initialized_ && manifest_->deinit != nullptr) {
    manifest_->deinit();
  }
  types_.clear();
  release_library(manifest_);
  library_.close();
}

}  // namespace plugin_host

namespace {

using plugin_host::Module;
using plugin_host::NodeTypeEntry;

// Marks dynamic plugins as available in EngineCapabilities once the loader is linked in.
[[maybe_unused]] const bool kCapabilityRegistered = []() noexcept {
  detail::set_dynamic_plugins_supported(true);
  return true;
}();

const char* os_name(std::uint32_t os) {
  switch (os) {
    case FE_PLUGIN_OS_WINDOWS:
      return "Windows";
    case FE_PLUGIN_OS_MACOS:
      return "macOS";
    case FE_PLUGIN_OS_LINUX:
      return "Linux";
    case FE_PLUGIN_OS_ANDROID:
      return "Android";
    case FE_PLUGIN_OS_IOS:
      return "iOS";
    default:
      return "unknown";
  }
}

const char* arch_name(std::uint32_t arch) {
  switch (arch) {
    case FE_PLUGIN_ARCH_X86_64:
      return "x86_64";
    case FE_PLUGIN_ARCH_ARM64:
      return "arm64";
    case FE_PLUGIN_ARCH_X86:
      return "x86";
    case FE_PLUGIN_ARCH_ARM:
      return "arm";
    case FE_PLUGIN_ARCH_RISCV64:
      return "riscv64";
    default:
      return "unknown";
  }
}

const char* build_name(std::uint32_t mode) {
  switch (mode) {
    case FE_PLUGIN_BUILD_RELEASE:
      return "release";
    case FE_PLUGIN_BUILD_DEBUG:
      return "debug";
    default:
      return "unknown";
  }
}

std::string hex(const platform::Sha256Digest& digest) {
  static constexpr std::string_view kDigits = "0123456789abcdef";
  std::string out;
  out.reserve(digest.size() * 2);
  for (const std::uint8_t byte : digest) {
    out.push_back(kDigits[byte >> 4U]);
    out.push_back(kDigits[byte & 0x0FU]);
  }
  return out;
}

std::string lowercase(std::string text) {
  for (char& c : text) {
    c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
  }
  return text;
}

bool valid_plugin_name(std::string_view name) {
  return !name.empty() && std::all_of(name.begin(), name.end(), [](char c) {
    return (std::isalnum(static_cast<unsigned char>(c)) != 0) || c == '.' || c == '_' || c == '-';
  });
}

std::string text(const char* value) {
  return value != nullptr ? std::string(value) : std::string();
}

Status incompatible(const std::string& path, const std::string& reason) {
  return failed_precondition_error("plugin '" + path + "' is incompatible: " + reason);
}

// The manifest checks of FR-PLUGIN-012, before any plugin function runs.
Status check_manifest(const fe_plugin_manifest& m, const std::string& path,
                      const PluginLoaderOptions& options) {
  if (m.struct_size < 2 * sizeof(std::uint32_t)) {
    return invalid_argument_error("plugin '" + path + "' returned a malformed manifest");
  }
  if (m.abi_version < kOldestPluginAbiVersion || m.abi_version > kPluginAbiVersion) {
    return incompatible(path, "plugin ABI version " + std::to_string(m.abi_version) +
                                  " is not supported (this host loads versions " +
                                  std::to_string(kOldestPluginAbiVersion) + " to " +
                                  std::to_string(kPluginAbiVersion) + ")");
  }
  if (m.struct_size < plugin_host::kAbiV1Size<fe_plugin_manifest>) {
    return invalid_argument_error("plugin '" + path + "' manifest is truncated");
  }
  if (m.os != FE_PLUGIN_OS_CURRENT) {
    return incompatible(path, std::string("built for platform ") + os_name(m.os) +
                                  ", this host runs on " + os_name(FE_PLUGIN_OS_CURRENT));
  }
  if (m.arch != FE_PLUGIN_ARCH_CURRENT || m.pointer_size != sizeof(void*)) {
    return incompatible(path, std::string("built for architecture ") + arch_name(m.arch) + " (" +
                                  std::to_string(m.pointer_size * 8) + "-bit), this host is " +
                                  arch_name(FE_PLUGIN_ARCH_CURRENT) + " (" +
                                  std::to_string(sizeof(void*) * 8) + "-bit)");
  }
  if (options.require_matching_build_mode && m.build_mode != FE_PLUGIN_BUILD_CURRENT) {
    return incompatible(path, std::string("built in ") + build_name(m.build_mode) +
                                  " mode, this host is a " + build_name(FE_PLUGIN_BUILD_CURRENT) +
                                  " build");
  }
  if (m.host_api_size > sizeof(fe_host_api)) {
    return incompatible(path, "needs a newer host (host function table of " +
                                  std::to_string(m.host_api_size) + " bytes, this host has " +
                                  std::to_string(sizeof(fe_host_api)) + ")");
  }
  if (m.required_host_extensions == nullptr && m.required_host_extension_count != 0) {
    return invalid_argument_error("plugin '" + path + "' lists null required host extensions");
  }
  for (std::size_t i = 0; i < m.required_host_extension_count; ++i) {
    const char* id = m.required_host_extensions[i];
    if (id == nullptr || plugin_host::host_extension(id) == nullptr) {
      return incompatible(
          path, "requires host extension '" + text(id) + "', which this host does not offer");
    }
  }
  if (m.init == nullptr || m.node_type_count == nullptr || m.node_type == nullptr) {
    return invalid_argument_error("plugin '" + path +
                                  "' manifest lacks init, node_type_count or node_type");
  }
  if (!valid_plugin_name(text(m.name))) {
    return invalid_argument_error("plugin '" + path + "' has an invalid name '" + text(m.name) +
                                  "' (letters, digits, '.', '_', '-')");
  }
  return {};
}

}  // namespace

std::string PluginReferences::to_string() const {
  std::string out;
  const auto add = [&out](std::uint64_t n, const char* what) {
    if (n != 0) {
      out += (out.empty() ? "" : ", ") + std::to_string(n) + " " + what;
    }
  };
  add(node_instances, "node instance(s)");
  add(packets, "packet handle(s)");
  add(buffers, "buffer handle(s)");
  add(builders, "packet builder(s)");
  add(pools, "pool(s)");
  add(leases, "lease(s)");
  add(factory_references, "graph or factory reference(s)");
  return out.empty() ? "none" : out;
}

Result<std::string> sha256_file(const std::string& path) {
  std::ifstream in(std::filesystem::u8path(path), std::ios::binary);
  if (!in) {
    return not_found_error("cannot read '" + path + "'");
  }
  FE_ASSIGN_OR_RETURN(std::unique_ptr<platform::Sha256> hash, platform::Sha256::create());
  std::array<char, std::size_t{64} << 10U> chunk{};
  while (in) {
    in.read(chunk.data(), static_cast<std::streamsize>(chunk.size()));
    const std::streamsize n = in.gcount();
    if (n > 0) {
      FE_RETURN_IF_ERROR(
          hash->update(reinterpret_cast<const std::uint8_t*>(  // NOLINT(*-reinterpret-cast)
                           chunk.data()),
                       static_cast<std::size_t>(n)));
    }
  }
  if (in.bad()) {
    return not_found_error("error reading '" + path + "'");
  }
  FE_ASSIGN_OR_RETURN(const platform::Sha256Digest digest, hash->finish());
  return hex(digest);
}

namespace {

// The file's SHA-256 when an allowlist is configured ("" otherwise); PermissionDenied when
// the digest is not listed, the hashing error when it cannot be computed (FR-SEC-005).
Result<std::string> check_allowlist(const std::string& resolved,
                                    const PluginLoaderOptions& options) {
  if (!options.sha256_allowlist.has_value()) {
    return std::string();
  }
  Result<std::string> digest = sha256_file(resolved);
  if (!digest.ok()) {
    return Status(digest.status().code(),
                  "cannot check plugin '" + resolved +
                      "' against the SHA-256 allowlist: " + digest.status().message());
  }
  const auto& allowlist = *options.sha256_allowlist;
  if (std::none_of(allowlist.begin(), allowlist.end(),
                   [&](const std::string& entry) { return lowercase(entry) == *digest; })) {
    return Status(StatusCode::PermissionDenied,
                  "plugin '" + resolved + "' (sha256 " + *digest + ") is not in the allowlist");
  }
  return digest;
}

}  // namespace

std::string_view plugin_signature_status_name(PluginSignatureStatus status) noexcept {
  switch (status) {
    case PluginSignatureStatus::Unchecked:
      return "unchecked";
    case PluginSignatureStatus::Unsupported:
      return "unsupported";
    case PluginSignatureStatus::Unsigned:
      return "unsigned";
    case PluginSignatureStatus::Invalid:
      return "invalid";
    case PluginSignatureStatus::Untrusted:
      return "untrusted";
    case PluginSignatureStatus::Signed:
      return "signed";
  }
  return "unknown";
}

std::string PluginSignature::to_string() const {
  std::string out(plugin_signature_status_name(status));
  return signer.empty() ? out : out + " (" + signer + ")";
}

namespace plugin_host {

Result<PluginSignature> check_signature(const std::string& resolved,
                                        const PluginLoaderOptions& options) {
  if (!options.require_signature && options.signature_requirement.empty()) {
    return PluginSignature{};
  }
  FE_ASSIGN_OR_RETURN(const platform::CodeSignature verified,
                      platform::verify_code_signature(resolved, options.signature_requirement));
  PluginSignature signature;
  signature.status = static_cast<PluginSignatureStatus>(verified.status);
  signature.signer = verified.signer;
  signature.detail = verified.detail;
  if (signature.status == PluginSignatureStatus::Signed) {
    return signature;
  }
  if (signature.status == PluginSignatureStatus::Unsupported) {
    return Status(StatusCode::Unimplemented,
                  "plugin '" + resolved +
                      "' cannot be checked for the required code signature: " + signature.detail);
  }
  return Status(StatusCode::PermissionDenied, "plugin '" + resolved +
                                                  "' lacks the required code signature: " +
                                                  signature.to_string() + ": " + signature.detail);
}

}  // namespace plugin_host

struct PluginLoader::Impl {
  Impl(NodeRegistry& r, PluginLoaderOptions o) : registry(r), options(std::move(o)) {}

  NodeRegistry& registry;
  PluginLoaderOptions options;
  mutable std::mutex mutex;
  std::vector<std::shared_ptr<Module>> modules;  // guarded by mutex; load order

  // Registers every node type of `module`; on failure nothing stays registered.
  Status register_types(const std::shared_ptr<Module>& module) {
    if (module->registered()) {
      return {};
    }
    std::size_t registered = 0;
    for (const auto& entry : module->types()) {
      NodeOrigin origin{NodeHosting::Plugin, module->info().path, false};
      origin.signature = module->info().signature.to_string();
      const Status status =
          registry.register_node(plugin_host::make_descriptor(module, entry.get()),
                                 plugin_host::make_factory(module, entry.get()), std::move(origin));
      if (!status.ok()) {
        for (std::size_t i = 0; i < registered; ++i) {
          static_cast<void>(registry.unregister_node(module->types()[i]->descriptor.type_id));
        }
        return status;
      }
      ++registered;
    }
    module->set_registered(true);
    return {};
  }

  // Only the entries this loader registered are removed (never another owner's type that
  // took the same ID after a failed re-registration).
  void unregister_types(Module& module) {
    if (!module.registered()) {
      return;
    }
    for (const auto& entry : module.types()) {
      static_cast<void>(registry.unregister_node(entry->descriptor.type_id));
    }
    module.set_registered(false);
  }

  // References besides the loader's own (and, while registered, the registry's).
  static PluginReferences references_of(const std::shared_ptr<Module>& module,
                                        std::size_t expected_holders) {
    const fe_host& host = *module->host();
    PluginReferences refs;
    refs.node_instances = static_cast<std::uint64_t>(host.instances.load());
    refs.packets = static_cast<std::uint64_t>(host.packets.load());
    refs.buffers = static_cast<std::uint64_t>(host.buffers.load());
    refs.builders = static_cast<std::uint64_t>(host.builders.load());
    refs.pools = static_cast<std::uint64_t>(host.pools.load());
    refs.leases = static_cast<std::uint64_t>(host.leases.load());
    const auto holders = static_cast<std::size_t>(module.use_count());
    refs.factory_references = holders > expected_holders ? holders - expected_holders : 0;
    return refs;
  }

  // Holders of a registered module: the loader, plus a factory (and a validator) per type.
  static std::size_t registered_holders(const Module& module) {
    std::size_t holders = 1;
    for (const auto& entry : module.types()) {
      holders += entry->validator != nullptr ? 2 : 1;
    }
    return holders;
  }

  std::shared_ptr<Module> find(std::string_view name) const {
    for (const auto& module : modules) {
      if (module->info().name == name) {
        return module;
      }
    }
    return nullptr;
  }
};

PluginLoader::PluginLoader(NodeRegistry& registry, PluginLoaderOptions options)
    : impl_(std::make_unique<Impl>(registry, std::move(options))) {
  detail::set_dynamic_plugins_supported(true);
}

PluginLoader::~PluginLoader() {
  const std::scoped_lock lock(impl_->mutex);
  // Unregister everything; a module still referenced elsewhere stays loaded until its last
  // holder is gone.
  for (const auto& module : impl_->modules) {
    impl_->unregister_types(*module);
  }
  impl_->modules.clear();
}

Result<PluginInfo> PluginLoader::load(const std::string& path) {
  if (!impl_->options.allow_dynamic_loading) {
    return Status(StatusCode::PermissionDenied,
                  "dynamic plugin loading is disabled (safe mode): '" + path + "'");
  }
  std::error_code ec;
  const std::filesystem::path absolute =
      std::filesystem::absolute(std::filesystem::u8path(path), ec);
  if (ec || !std::filesystem::is_regular_file(absolute, ec)) {
    return not_found_error("plugin library '" + path + "' does not exist");
  }
  const std::string resolved = absolute.u8string();

  // The allowlist and the signature are checked before the library is opened: a library that
  // is not allowed never runs any code (FR-SEC-005).
  FE_ASSIGN_OR_RETURN(const std::string digest, check_allowlist(resolved, impl_->options));
  FE_ASSIGN_OR_RETURN(PluginSignature signature,
                      plugin_host::check_signature(resolved, impl_->options));

  const std::scoped_lock lock(impl_->mutex);
  FE_ASSIGN_OR_RETURN(platform::DynamicLibrary library, platform::DynamicLibrary::open(resolved));
  void* symbol = library.symbol(FE_PLUGIN_ENTRY_SYMBOL);
  if (symbol == nullptr) {
    return not_found_error("'" + resolved + "' is not a FlowEngine plugin: it exports no " +
                           FE_PLUGIN_ENTRY_SYMBOL);
  }
  // The exported symbol is the entry function (data and function pointers have the same
  // representation on every supported platform).
  const auto entry = reinterpret_cast<fe_plugin_entry_fn>(symbol);  // NOLINT(*-reinterpret-cast)
  const fe_plugin_manifest* manifest = entry();
  if (manifest == nullptr) {
    return invalid_argument_error("plugin '" + resolved + "' returned no manifest");
  }
  FE_RETURN_IF_ERROR(check_manifest(*manifest, resolved, impl_->options));
  const std::string name = manifest->name;
  if (impl_->find(name) != nullptr) {
    return Status(StatusCode::AlreadyExists, "a plugin named '" + name + "' is already loaded");
  }

  if (!plugin_host::claim_library(manifest)) {
    return Status(StatusCode::AlreadyExists,
                  "library '" + resolved + "' (plugin '" + name +
                      "') is already loaded by another PluginLoader in this process");
  }
  auto host = std::make_unique<fe_host>();
  host->name = "plugin:" + name;
  // From here the module owns the claim (released when it is destroyed).
  auto module = std::make_shared<Module>(std::move(library), manifest, std::move(host));
  module->info().name = name;
  module->info().version = text(manifest->version);
  module->info().vendor = text(manifest->vendor);
  module->info().path = resolved;
  module->info().sha256 = digest;
  module->info().signature = std::move(signature);
  module->info().abi_version = manifest->abi_version;

  fe_error error{};
  FE_RETURN_IF_ERROR(
      plugin_host::plugin_status(manifest->init(&plugin_host::host_api(), module->host(), &error),
                                 error, "plugin '" + name + "' init failed"));
  module->set_initialized();

  const std::size_t count = manifest->node_type_count();
  for (std::size_t i = 0; i < count; ++i) {
    Result<NodeTypeEntry> described = plugin_host::describe_node_type(manifest->node_type(i));
    if (!described.ok()) {
      return Status(described.status().code(), "plugin '" + name + "' node type " +
                                                   std::to_string(i) + ": " +
                                                   described.status().message());
    }
    module->info().node_types.push_back(described->descriptor.type_id);
    module->types().push_back(std::make_unique<NodeTypeEntry>(std::move(described).value()));
  }
  const Status registered = impl_->register_types(module);
  if (!registered.ok()) {
    return Status(registered.code(), "plugin '" + name + "': " + registered.message());
  }
  impl_->modules.push_back(module);
  return module->info();
}

Status PluginLoader::unload(std::string_view name) {
  const std::scoped_lock lock(impl_->mutex);
  std::shared_ptr<Module> module = impl_->find(name);
  if (module == nullptr) {
    return not_found_error("no plugin named '" + std::string(name) + "' is loaded");
  }
  // Unregistering first means no new graph can pick up the plugin's factories while the
  // remaining references are counted; holders that copied them before are counted.
  impl_->unregister_types(*module);
  // Holders now: the loader's list and the local copy.
  const PluginReferences refs = Impl::references_of(module, 2);
  if (refs.any()) {
    const Status restored = impl_->register_types(module);
    std::string message =
        "plugin '" + module->info().name + "' is still in use: " + refs.to_string();
    if (!restored.ok()) {
      message += "; re-registering its node types failed: " + restored.message();
    }
    return failed_precondition_error(std::move(message));
  }
  for (auto it = impl_->modules.begin(); it != impl_->modules.end(); ++it) {
    if (*it == module) {
      impl_->modules.erase(it);
      break;
    }
  }
  module.reset();  // the last holder: deinit, then the library is closed
  return {};
}

std::vector<PluginInfo> PluginLoader::plugins() const {
  const std::scoped_lock lock(impl_->mutex);
  std::vector<PluginInfo> out;
  out.reserve(impl_->modules.size());
  for (const auto& module : impl_->modules) {
    out.push_back(module->info());
  }
  return out;
}

Result<PluginReferences> PluginLoader::references(std::string_view name) const {
  const std::scoped_lock lock(impl_->mutex);
  const std::shared_ptr<Module> module = impl_->find(name);
  if (module == nullptr) {
    return not_found_error("no plugin named '" + std::string(name) + "' is loaded");
  }
  // Holders: the loader's list, `module`, and the registry entries while registered.
  return Impl::references_of(module,
                             module->registered() ? Impl::registered_holders(*module) + 1 : 2);
}

}  // namespace fe
