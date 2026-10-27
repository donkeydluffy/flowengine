// ProcessPluginLoader: starts plugin host processes (process_connection.h) and registers the
// node types they serve as node adapters (proxy_node.h).
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/node_registry.h"
#include "flowengine/process_plugin.h"
#include "flowengine/status.h"

#include "internal/capabilities.h"
#include "internal/engine_access.h"
#include "platform/process.h"
#include "process_plugin/process_connection.h"
#include "process_plugin/protocol.h"
#include "process_plugin/proxy_node.h"
#include "process_plugin/session.h"

namespace fe {

static_assert(kProcessPluginProtocolVersion == process_plugin::kProtocolVersion);
static_assert(kOldestProcessPluginProtocolVersion == process_plugin::kOldestProtocolVersion);

std::string default_plugin_host_path() {
  const std::string self = platform::current_executable_path();
  if (self.empty()) {
    return {};
  }
  return (std::filesystem::u8path(self).parent_path() /
          std::filesystem::u8path(platform::executable_file_name("flowengine-plugin-host")))
      .u8string();
}

namespace process_plugin {
namespace {

// Marks process plugins as available in EngineCapabilities once the loader is linked in.
[[maybe_unused]] const bool kCapabilityRegistered = []() noexcept {
  detail::set_process_plugins_supported(true);
  return true;
}();

Status missing_read_path(const std::string& path, const std::string& read) {
  return invalid_argument_error("sandbox read path '" + read + "' of '" + path +
                                "' does not exist");
}

// Checks the sandbox options and makes their paths canonical (the OS sandboxes match
// resolved paths: /tmp is /private/tmp on macOS). In a build with FE_WITH_SANDBOX an
// untrusted plugin runs at least at Standard (FR-SEC-006).
Status prepare_sandbox(const std::string& path, ProcessPluginOptions& options) {
  SandboxOptions& sandbox = options.sandbox;
  if (sandbox.level > SandboxLevel::Strict || sandbox.network > SandboxNetwork::Any ||
      sandbox.on_unsupported > SandboxFailurePolicy::Degrade) {
    return invalid_argument_error("sandbox options out of range for '" + path + "'");
  }
#ifdef FE_WITH_SANDBOX
  if (untrusted(options) && sandbox.level == SandboxLevel::None) {
    sandbox.level = SandboxLevel::Standard;
  }
#endif
  if (sandbox.level == SandboxLevel::None) {
    return {};
  }
  std::error_code ec;
  if (!sandbox.scratch_dir.empty()) {
    const std::filesystem::path dir =
        std::filesystem::canonical(std::filesystem::u8path(sandbox.scratch_dir), ec);
    if (ec || !std::filesystem::is_directory(dir, ec)) {
      return invalid_argument_error("sandbox scratch directory '" + sandbox.scratch_dir + "' of '" +
                                    path + "' is not an existing directory");
    }
    sandbox.scratch_dir = dir.u8string();
  }
  for (std::string& read : sandbox.read_paths) {
    const std::filesystem::path canonical =
        std::filesystem::canonical(std::filesystem::u8path(read), ec);
    if (ec) {
      return missing_read_path(path, read);
    }
    read = canonical.u8string();
  }
  return {};
}

// The sandbox a host runs at, as NodeOrigin::sandbox says it.
std::string describe_sandbox(const ProcessPluginInfo& info, const SandboxOptions& options) {
  if (info.sandbox == SandboxLevel::None) {
    return options.level == SandboxLevel::None ? "none" : "none (unsupported here)";
  }
  std::string out = std::string(sandbox_level_name(info.sandbox)) + ", network " +
                    std::string(sandbox_network_name(options.network));
  if (!info.sandbox_unsupported.empty()) {
    out += " (" + std::to_string(info.sandbox_unsupported.size()) + " measure(s) unsupported)";
  }
  return out;
}

}  // namespace
}  // namespace process_plugin

struct ProcessPluginLoader::Impl {
  Impl(NodeRegistry& r, const Engine* engine)
      : registry(r), bus(engine != nullptr ? detail::EngineAccess::events(*engine) : nullptr) {
    if (engine != nullptr) {
      artifacts = engine->artifacts();
    }
  }

  NodeRegistry& registry;
  std::shared_ptr<detail::EventBus> bus;
  // The engine's catalog: plugin hosts read its artifacts (D8).
  std::optional<ArtifactCatalog> artifacts;
  mutable std::mutex mutex;
  std::vector<std::shared_ptr<process_plugin::Plugin>> plugins;  // guarded by mutex

  std::shared_ptr<process_plugin::Plugin> find(std::string_view name) const {
    for (const auto& plugin : plugins) {
      if (plugin->name() == name) {
        return plugin;
      }
    }
    return nullptr;
  }

  Status register_types(const std::shared_ptr<process_plugin::Plugin>& plugin) {
    NodeOrigin origin{NodeHosting::ProcessHost, plugin->library(), false};
    origin.max_memory_bytes = plugin->options().max_memory_bytes;
    origin.max_cpu_millicores = plugin->options().max_cpu_millicores;
    origin.max_processes = plugin->options().max_processes;
    const ProcessPluginInfo info = plugin->info();
    origin.sandbox = process_plugin::describe_sandbox(info, plugin->options().sandbox);
    origin.signature = info.plugin.signature.to_string();
    return process_plugin::register_types(registry, plugin, origin);
  }

  void unregister_types(const process_plugin::Plugin& plugin) {
    process_plugin::unregister_types(registry, plugin);
  }
};

ProcessPluginLoader::ProcessPluginLoader(NodeRegistry& registry, const Engine* engine)
    : impl_(std::make_unique<Impl>(registry, engine)) {
  detail::set_process_plugins_supported(true);
}

ProcessPluginLoader::~ProcessPluginLoader() {
  const std::scoped_lock lock(impl_->mutex);
  for (const auto& plugin : impl_->plugins) {
    impl_->unregister_types(*plugin);
  }
  impl_->plugins.clear();
}

Result<ProcessPluginInfo> ProcessPluginLoader::load(const std::string& path,
                                                    ProcessPluginOptions options) {
  if (!options.loader.allow_dynamic_loading) {
    return Status(StatusCode::PermissionDenied,
                  "dynamic plugin loading is disabled (safe mode): '" + path + "'");
  }
  if (options.max_message_bytes < 4096 || options.max_message_bytes > (std::size_t{256} << 20U) ||
      options.chunk_bytes < 4096 || options.max_inflight_bytes == 0 ||
      options.heartbeat_interval_ns <= 0 || options.heartbeat_timeout_ns <= 0 ||
      options.start_timeout_ns <= 0 || options.restart_backoff_ns < 0 ||
      options.max_cpu_time_ns < 0 || options.call_timeout_ns < 0) {
    return invalid_argument_error("process plugin options out of range for '" + path + "'");
  }
  FE_RETURN_IF_ERROR(validate_execution_domain(options.host_domain));
  if (!options.host_domain.active_phases.empty() || options.host_domain.use_released_cpus) {
    return invalid_argument_error(
        "host_domain: active_phases and use_released_cpus apply to the engine's execution "
        "domains only; a plugin host's workers are always active");
  }
  FE_RETURN_IF_ERROR(process_plugin::prepare_sandbox(path, options));
  std::error_code ec;
  const std::filesystem::path absolute =
      std::filesystem::absolute(std::filesystem::u8path(path), ec);
  if (ec || !std::filesystem::is_regular_file(absolute, ec)) {
    return not_found_error("plugin library '" + path + "' does not exist");
  }
  if (options.host_executable.empty()) {
    options.host_executable = default_plugin_host_path();
  }
  if (options.host_executable.empty() ||
      !std::filesystem::is_regular_file(std::filesystem::u8path(options.host_executable), ec)) {
    return not_found_error("plugin host executable '" + options.host_executable +
                           "' does not exist");
  }
  // The call timeout works as a remote peer's (FR-SEC-009).
  process_plugin::RemoteSettings settings;
  settings.call_timeout_ns = options.call_timeout_ns;
  auto plugin = std::make_shared<process_plugin::Plugin>(
      absolute.u8string(), absolute.stem().u8string(), std::move(options), impl_->bus,
      process_plugin::ProcessConnection::launch,
      process_plugin::Plugin::Labels{"plugin host", "plugin host for '" + absolute.u8string() + "'",
                                     "plugin-host"},
      settings, impl_->artifacts);
  plugin->set_codecs(impl_->registry.codecs());
  FE_RETURN_IF_ERROR(plugin->start());
  const std::scoped_lock lock(impl_->mutex);
  if (impl_->find(plugin->name()) != nullptr) {
    plugin->stop();
    return Status(StatusCode::AlreadyExists,
                  "a process plugin named '" + plugin->name() + "' is already loaded");
  }
  const Status registered = impl_->register_types(plugin);
  if (!registered.ok()) {
    plugin->stop();
    return Status(registered.code(),
                  "process plugin '" + plugin->name() + "': " + registered.message());
  }
  impl_->plugins.push_back(plugin);
  return plugin->info();
}

Status ProcessPluginLoader::unload(std::string_view name) {
  const std::scoped_lock lock(impl_->mutex);
  std::shared_ptr<process_plugin::Plugin> plugin = impl_->find(name);
  if (plugin == nullptr) {
    return not_found_error("no process plugin named '" + std::string(name) + "' is loaded");
  }
  impl_->unregister_types(*plugin);
  // Holders now: the loader's list and `plugin`.
  const auto holders = static_cast<std::size_t>(plugin.use_count());
  const std::int64_t instances = plugin->instances().load();
  if (holders > 2 || instances != 0) {
    const Status restored = impl_->register_types(plugin);
    std::string message =
        "process plugin '" + std::string(name) + "' is still in use: " + std::to_string(instances) +
        " node instance(s), " + std::to_string(holders - 2) + " graph or factory reference(s)";
    if (!restored.ok()) {
      message += "; re-registering its node types failed: " + restored.message();
    }
    return failed_precondition_error(std::move(message));
  }
  impl_->plugins.erase(std::find(impl_->plugins.begin(), impl_->plugins.end(), plugin));
  plugin->stop();
  return {};
}

std::vector<ProcessPluginInfo> ProcessPluginLoader::plugins() const {
  const std::scoped_lock lock(impl_->mutex);
  std::vector<ProcessPluginInfo> out;
  out.reserve(impl_->plugins.size());
  for (const auto& plugin : impl_->plugins) {
    out.push_back(plugin->info());
  }
  return out;
}

Result<ProcessPluginInfo> ProcessPluginLoader::info(std::string_view name) const {
  const std::scoped_lock lock(impl_->mutex);
  const std::shared_ptr<process_plugin::Plugin> plugin = impl_->find(name);
  if (plugin == nullptr) {
    return not_found_error("no process plugin named '" + std::string(name) + "' is loaded");
  }
  return plugin->info();
}

}  // namespace fe
