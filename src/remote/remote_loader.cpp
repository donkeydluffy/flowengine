// RemoteNodeLoader: opens sessions with remote hosts (remote_connection.h) and registers the
// node types they serve as node adapters (process_plugin/proxy_node.h), the same adapters
// process plugins use.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/node_registry.h"
#include "flowengine/process_plugin.h"
#include "flowengine/remote_node.h"
#include "flowengine/status.h"

#include "internal/capabilities.h"
#include "internal/endpoint.h"
#include "internal/engine_access.h"
#include "platform/socket.h"
#include "platform/transport.h"
#include "process_plugin/protocol.h"
#include "process_plugin/proxy_node.h"
#include "process_plugin/session.h"
#include "remote/remote_connection.h"

namespace fe {

static_assert(kRemoteProtocolVersion == process_plugin::kProtocolVersion);
static_assert(kOldestRemoteProtocolVersion == process_plugin::kSessionFieldsVersion);

namespace {

// Marks remote nodes as available in EngineCapabilities once the loader is linked in.
[[maybe_unused]] const bool kCapabilityRegistered = []() noexcept {
  detail::set_remote_nodes_supported(true);
  return true;
}();

// The options of the shared engine side (process_plugin::Plugin) for a remote peer: no
// process to start, limit or restart. A lost activation fails the run (FailRun) or is dropped
// and the run goes on (Restart: the node continues on the reconnected session).
ProcessPluginOptions session_options(const RemoteNodeOptions& options) {
  ProcessPluginOptions out;
  out.on_failure = options.on_failure == RemoteFailurePolicy::Continue
                       ? PluginFailurePolicy::Restart
                       : PluginFailurePolicy::FailRun;
  out.max_restarts = 0;
  out.heartbeat_interval_ns = options.heartbeat_interval_ns;
  out.heartbeat_timeout_ns = options.heartbeat_timeout_ns;
  out.start_timeout_ns = options.handshake_timeout_ns;
  out.max_message_bytes = options.max_message_bytes;
  out.chunk_bytes = options.chunk_bytes;
  out.max_inflight_bytes = options.credit_window_bytes;
  out.host_domain = options.host_domain;
  out.log_sink = options.log_sink;
  out.copy_stats = options.copy_stats;
  out.receive_pool = options.receive_pool;
  return out;
}

struct Peer {
  std::string endpoint;
  std::shared_ptr<process_plugin::Plugin> plugin;
  NodeOrigin origin;
};

RemotePeerInfo peer_info(const Peer& peer) {
  const process_plugin::HelloReply reply = peer.plugin->current_reply();
  RemotePeerInfo info;
  info.endpoint = peer.endpoint;
  info.plugin = reply.name;
  info.plugin_version = reply.version_text;
  info.vendor = reply.vendor;
  info.abi_version = reply.abi_version;
  for (const process_plugin::RemoteType& type : reply.types) {
    info.node_types.push_back(type.descriptor.type_id);
  }
  info.pid = reply.pid;
  info.protocol_version = reply.version;
  info.capabilities = reply.capabilities;
  for (const process_plugin::CodecOffer& codec : reply.codecs) {
    info.codecs.push_back(codec.name + "/" + std::to_string(codec.version));
  }
  if ((reply.transport_capabilities & process_plugin::kTransportArtifactRead) != 0) {
    // The remote host's plugin reads artifacts by handle (D8).
    info.capabilities.emplace_back("artifact-read");
  }
  info.limits_applied = reply.limits_applied;
  info.limits_unsupported = reply.limits_unsupported;
  info.host_cpu = reply.cpu;
  if (const std::shared_ptr<process_plugin::Connection> connection = peer.plugin->latest()) {
    info.connected = connection->alive();
    info.inflight_bytes = connection->inflight_bytes();
    info.peak_inflight_bytes = connection->peak_inflight_bytes();
  }
  info.last_failure = peer.plugin->last_failure();
  const process_plugin::RemoteCounters counters = peer.plugin->counters();
  info.reconnects = counters.reconnects;
  info.sessions_resumed = counters.sessions_resumed;
  info.sessions_new = counters.sessions_new;
  info.reconnects_failed = counters.reconnects_failed;
  info.last_reconnect = counters.last_reconnect;
  info.activations_resent = counters.activations_resent;
  info.activations_lost = counters.activations_lost;
  info.packets_lost = counters.packets_lost;
  info.transport = peer.plugin->transport_metrics();
  return info;
}

}  // namespace

struct RemoteNodeLoader::Impl {
  Impl(NodeRegistry& r, const Engine* engine)
      : registry(r), bus(engine != nullptr ? detail::EngineAccess::events(*engine) : nullptr) {
    if (engine != nullptr) {
      artifacts = engine->artifacts();
    }
  }

  NodeRegistry& registry;
  std::shared_ptr<detail::EventBus> bus;
  // The engine's catalog: remote hosts read its artifacts (D8).
  std::optional<ArtifactCatalog> artifacts;
  mutable std::mutex mutex;
  std::vector<Peer> peers;  // guarded by mutex

  const Peer* find(std::string_view endpoint) const {
    for (const Peer& peer : peers) {
      if (peer.endpoint == endpoint) {
        return &peer;
      }
    }
    return nullptr;
  }
};

RemoteNodeLoader::RemoteNodeLoader(NodeRegistry& registry, const Engine* engine)
    : impl_(std::make_unique<Impl>(registry, engine)) {
  detail::set_remote_nodes_supported(true);
}

RemoteNodeLoader::~RemoteNodeLoader() {
  const std::scoped_lock lock(impl_->mutex);
  for (const Peer& peer : impl_->peers) {
    process_plugin::unregister_types(impl_->registry, *peer.plugin);
  }
  impl_->peers.clear();
}

Result<RemotePeerInfo> RemoteNodeLoader::connect(const std::string& endpoint,
                                                 const RemoteNodeOptions& options) {
  if (options.max_message_bytes < 4096 || options.max_message_bytes > (std::size_t{256} << 20U) ||
      options.chunk_bytes < 4096 || options.credit_window_bytes == 0 ||
      options.heartbeat_interval_ns <= 0 || options.heartbeat_timeout_ns <= 0 ||
      options.connect_timeout_ns <= 0 || options.handshake_timeout_ns <= 0 ||
      options.call_timeout_ns < 0 || options.reconnect.backoff_ns < 0 ||
      options.reconnect.max_backoff_ns < options.reconnect.backoff_ns ||
      options.reconnect.deadline_ns < 0) {
    return invalid_argument_error("remote node options out of range for '" + endpoint + "'");
  }
  FE_RETURN_IF_ERROR(validate_execution_domain(options.host_domain));
  if (!options.host_domain.active_phases.empty() || options.host_domain.use_released_cpus) {
    return invalid_argument_error(
        "host_domain: active_phases and use_released_cpus apply to the engine's execution "
        "domains only; a remote host's workers are always active");
  }
  remote::Endpoint target;
  target.text = endpoint;
  FE_RETURN_IF_ERROR(detail::split_endpoint(endpoint, false, target.host, target.port));
  // Checked before any connection is attempted (FR-REMOTE-005).
  const bool loopback = detail::is_loopback_host(target.host);
  if (!options.trusted_network && !loopback) {
    return Status(StatusCode::PermissionDenied,
                  "remote endpoint '" + endpoint +
                      "' is not a loopback address: the connection is not encrypted, so it needs "
                      "trusted_network (a trusted network, or a gateway such as WireGuard or "
                      "stunnel that encrypts it)");
  }
  {
    const std::scoped_lock lock(impl_->mutex);
    if (impl_->find(endpoint) != nullptr) {
      return Status(StatusCode::AlreadyExists, "remote peer '" + endpoint + "' is connected");
    }
  }
  target.connect_timeout_ns = options.connect_timeout_ns;
  target.handshake_timeout_ns = options.handshake_timeout_ns;
  process_plugin::RemoteSettings settings;
  settings.call_timeout_ns = options.call_timeout_ns;
  settings.session_inflight_bytes = options.max_inflight_bytes;
  settings.remote = true;
  settings.reconnect_attempts = options.reconnect.max_attempts;
  settings.reconnect_backoff_ns = options.reconnect.backoff_ns;
  settings.reconnect_max_backoff_ns = options.reconnect.max_backoff_ns;
  settings.reconnect_deadline_ns = options.reconnect.deadline_ns;
  settings.bandwidth_bytes_per_s = options.max_bandwidth_bytes_per_s;
  auto plugin = std::make_shared<process_plugin::Plugin>(
      endpoint, endpoint, session_options(options), impl_->bus,
      remote::RemoteConnection::launcher(std::move(target)),
      process_plugin::Plugin::Labels{"remote peer", "remote peer '" + endpoint + "'", "remote"},
      settings, impl_->artifacts);
  plugin->set_codecs(impl_->registry.codecs());
  FE_RETURN_IF_ERROR(plugin->start());
  const std::scoped_lock lock(impl_->mutex);
  if (impl_->find(endpoint) != nullptr) {
    plugin->stop();
    return Status(StatusCode::AlreadyExists, "remote peer '" + endpoint + "' is connected");
  }
  const NodeOrigin origin{NodeHosting::RemoteHost, endpoint, options.trusted_network && !loopback};
  const Status registered = process_plugin::register_types(impl_->registry, plugin, origin);
  if (!registered.ok()) {
    plugin->stop();
    return Status(registered.code(), "remote peer '" + endpoint + "': " + registered.message());
  }
  impl_->peers.push_back(Peer{endpoint, plugin, origin});
  return peer_info(impl_->peers.back());
}

Status RemoteNodeLoader::disconnect(std::string_view endpoint) {
  const std::scoped_lock lock(impl_->mutex);
  const auto it = std::find_if(impl_->peers.begin(), impl_->peers.end(),
                               [&](const Peer& peer) { return peer.endpoint == endpoint; });
  if (it == impl_->peers.end()) {
    return not_found_error("no remote peer '" + std::string(endpoint) + "' is connected");
  }
  const std::shared_ptr<process_plugin::Plugin> plugin = it->plugin;
  process_plugin::unregister_types(impl_->registry, *plugin);
  // Holders now: the loader's list and `plugin`.
  const auto holders = static_cast<std::size_t>(plugin.use_count());
  const std::int64_t instances = plugin->instances().load();
  if (holders > 2 || instances != 0) {
    const Status restored = process_plugin::register_types(impl_->registry, plugin, it->origin);
    std::string message = "remote peer '" + std::string(endpoint) +
                          "' is still in use: " + std::to_string(instances) +
                          " node instance(s), " + std::to_string(holders - 2) +
                          " graph or factory reference(s)";
    if (!restored.ok()) {
      message += "; re-registering its node types failed: " + restored.message();
    }
    return failed_precondition_error(std::move(message));
  }
  impl_->peers.erase(it);
  plugin->stop();
  return {};
}

std::vector<RemotePeerInfo> RemoteNodeLoader::peers() const {
  const std::scoped_lock lock(impl_->mutex);
  std::vector<RemotePeerInfo> out;
  out.reserve(impl_->peers.size());
  for (const Peer& peer : impl_->peers) {
    out.push_back(peer_info(peer));
  }
  return out;
}

Result<RemotePeerInfo> RemoteNodeLoader::info(std::string_view endpoint) const {
  const std::scoped_lock lock(impl_->mutex);
  const Peer* peer = impl_->find(endpoint);
  if (peer == nullptr) {
    return not_found_error("no remote peer '" + std::string(endpoint) + "' is connected");
  }
  return peer_info(*peer);
}

}  // namespace fe
