// flowengine-service: the Control API over HTTP/1.1 + SSE (flowengine/service/service.h,
// docs/control-api.md), with the reference nodes and optional dynamic plugins.
//
//   flowengine-service [--data-dir <dir>] [--host <address>] [--port <n>] [--allow-remote]
//                      [--profile <deployment.json>] [--plugin <library>]...
//                      [--plugin-sha256 <digest>]... [--plugin-requirement <text>]
//                      [--allow-remote-peer <host>[:<port>]]... [--safe-mode]
//                      [--no-debug] [--manage <engines.json>] [--gateway <gateway.json>]
//
// <dir> (default ./flowengine-data) holds the token file (tokens), the audit log
// (audit.jsonl), the document repository (repository/), recordings (recordings/) and file
// artifacts with their persistent catalog (artifacts/). On the first start an admin token is
// created in the token file. Stops on SIGINT / SIGTERM.
#include <atomic>
#include <cctype>
#include <charconv>
#include <chrono>
#include <csignal>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/control/control.h"
#include "flowengine/engine.h"
#include "flowengine/node_registry.h"
#include "flowengine/reference_nodes.h"
#include "flowengine/service/service.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#ifdef FE_SERVICE_WITH_PLUGINS
#include "flowengine/plugin_loader.h"
#endif
#ifdef FE_SERVICE_WITH_REMOTE
#include "flowengine/remote_node.h"
#endif

namespace {

namespace fs = std::filesystem;

constexpr int kOk = 0;
constexpr int kFailed = 1;
constexpr int kUsage = 2;

constexpr std::string_view kUsageText =
    R"(usage: flowengine-service [options]

options:
  --data-dir <dir>              tokens, audit log, repository, recordings and file artifacts
                                (default ./flowengine-data)
  --host <address>              address to listen on (default 127.0.0.1)
  --port <n>                    port (default 8410; 0 = any free port)
  --allow-remote                allows a non-loopback --host; put a trusted gateway that
                                terminates TLS in front of it (the service has no TLS)
  --profile <deployment.json>   execution domains of the engine; its remote peers are
                                connected at start and serve node types (FE_WITH_REMOTE)
  --plugin <library>            loads a dynamic plugin's node types (repeatable)
  --plugin-sha256 <digest>      only plugins with one of these SHA-256 digests load
                                (64 hex digits; repeatable)
  --plugin-requirement <text>   plugins must carry a valid code signature that meets it:
                                macOS a code requirement (anchor apple generic and
                                certificate leaf[subject.OU] = "<team ID>"), Windows the
                                signer certificate's SHA-256; Linux has no code signatures
  --allow-remote-peer <host>[:<port>]
                                a non-loopback remote peer that published profiles may
                                connect (repeatable; [<IPv6>] in brackets; no port = any
                                port). Loopback peers and the peers of --profile are
                                always allowed
  --safe-mode                   production safe mode: breakpoints, stepping and packet
                                intervention are refused (debug.inspect of a live node
                                stays allowed), and plugins need a valid code signature
                                (macOS, Windows) unless --plugin-sha256 pins them (the only
                                way on Linux)
  --no-debug                    no debug sessions at all
  --manage <engines.json>       engine manager: also lists, polls and forwards commands to
                                the peer services of the manifest (http://<host>:<port>,
                                tokens as SecretRefs; docs/control-api.md, Engine manager)
  --gateway <gateway.json>      trusted gateways that assert the caller's user and groups in
                                headers, and the grants those map to (addresses or CIDR
                                blocks; loopback only when listed; docs/control-api.md,
                                Gateway identity). Without it identity headers are refused

On the first start an admin token is written to <dir>/tokens. Every request but GET
/v1/health needs "Authorization: Bearer <token>", or, from a --gateway address, the
gateway's identity headers. Stops on SIGINT or SIGTERM.
)";

std::atomic<bool> g_stop{false};  // NOLINT(cppcoreguidelines-avoid-non-const-global-variables)

extern "C" void on_signal(int /*signal*/) {
  g_stop.store(true);
}

struct Options {
  std::string data_dir = "flowengine-data";
  std::string host = "127.0.0.1";
  std::uint16_t port = 8410;
  bool allow_remote = false;
  std::string profile;
  std::vector<std::string> plugins;
  std::vector<std::string> plugin_sha256;
  std::string plugin_requirement;
  std::vector<std::string> allowed_remote_peers;
  bool safe_mode = false;
  bool debug = true;
  std::string manage;
  std::string gateway;
};

int usage_error(const std::string& message) {
  std::cerr << "flowengine-service: " << message << "\n" << kUsageText;
  return kUsage;
}

// Applies `word` if it is an option without a value.
bool parse_flag(const std::string& word, Options& options) {
  if (word == "--allow-remote") {
    options.allow_remote = true;
  } else if (word == "--safe-mode") {
    options.safe_mode = true;
  } else if (word == "--no-debug") {
    options.debug = false;
  } else {
    return false;
  }
  return true;
}

// Applies `word` if it is --plugin, --plugin-sha256 or --plugin-requirement.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the option, then its value.
bool parse_plugin_option(const std::string& word, const std::string& value, Options& options) {
  if (word == "--plugin") {
    options.plugins.push_back(value);
  } else if (word == "--plugin-sha256") {
    options.plugin_sha256.push_back(value);
  } else if (word == "--plugin-requirement") {
    options.plugin_requirement = value;
  } else {
    return false;
  }
  return true;
}

// A SHA-256 digest as --plugin-sha256 takes it: 64 hex digits.
bool valid_digest(const std::string& text) {
  return text.size() == 64 && text.find_first_not_of("0123456789abcdefABCDEF") == std::string::npos;
}

std::optional<Options> parse(int argc, char** argv, std::string& error) {
  Options options;
  const std::vector<std::string> words(argv + 1, argv + argc);
  for (std::size_t i = 0; i < words.size(); ++i) {
    const std::string& word = words[i];
    if (word == "--help" || word == "-h") {
      error.clear();
      return std::nullopt;
    }
    if (parse_flag(word, options)) {
      continue;
    }
    if (i + 1 >= words.size()) {
      error = "option '" + word + "' needs a value";
      return std::nullopt;
    }
    const std::string& value = words[++i];
    if (word == "--data-dir") {
      options.data_dir = value;
    } else if (word == "--host") {
      options.host = value;
    } else if (word == "--port") {
      unsigned port = 0;
      const auto [end, code] = std::from_chars(value.data(), value.data() + value.size(), port);
      if (code != std::errc() || end != value.data() + value.size() || port > UINT16_MAX) {
        error = "--port must be a number from 0 to 65535";
        return std::nullopt;
      }
      options.port = static_cast<std::uint16_t>(port);
    } else if (word == "--profile") {
      options.profile = value;
    } else if (word == "--manage") {
      options.manage = value;
    } else if (word == "--gateway") {
      options.gateway = value;
    } else if (parse_plugin_option(word, value, options)) {
      continue;
    } else if (word == "--allow-remote-peer") {
      const fe::Status checked = fe::control::check_remote_peer_pattern(value);
      if (!checked.ok()) {
        error = "--allow-remote-peer '" + value + "': " + checked.message();
        return std::nullopt;
      }
      options.allowed_remote_peers.push_back(value);
    } else {
      error = "unknown option '" + word + "'";
      return std::nullopt;
    }
  }
  return options;
}

fe::Result<fe::text::DeploymentDocument> load_profile(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return fe::not_found_error("cannot read '" + path + "'");
  }
  std::ostringstream content;
  content << in.rdbuf();
  return fe::text::load_deployment(content.str());
}

fe::Result<fe::control::GatewayOptions> load_gateway(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return fe::not_found_error("cannot read '" + path + "'");
  }
  std::ostringstream content;
  content << in.rdbuf();
  return fe::control::parse_gateway_options(content.str());
}

// Secrets come from the environment: SecretRef "a/b" is FLOWENGINE_SECRET_A_B.
fe::Result<std::string> environment_secret(std::string_view name) {
  std::string variable = "FLOWENGINE_SECRET_";
  for (const char c : name) {
    const auto byte = static_cast<unsigned char>(c);
    variable += std::isalnum(byte) != 0 ? static_cast<char>(std::toupper(byte)) : '_';
  }
  const char* value = std::getenv(variable.c_str());  // NOLINT(concurrency-mt-unsafe)
  if (value == nullptr) {
    return fe::not_found_error("secret '" + std::string(name) + "' is not set (" + variable + ")");
  }
  return std::string(value);
}

// The peers of an engine manifest with their tokens resolved through `secrets`.
fe::Result<std::vector<fe::service::PeerEngine>> load_engines(
    const std::string& path,
    const std::function<fe::Result<std::string>(std::string_view)>& secrets) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return fe::not_found_error("cannot read '" + path + "'");
  }
  std::ostringstream content;
  content << in.rdbuf();
  FE_ASSIGN_OR_RETURN(std::vector<fe::service::PeerEngine> peers,
                      fe::service::parse_engine_manifest(content.str()));
  for (fe::service::PeerEngine& peer : peers) {
    FE_ASSIGN_OR_RETURN(peer.token, secrets(peer.token_secret));
  }
  return peers;
}

// Connects the remote peers of a profile (ControlOptions::connect_remote_peers); empty
// without remote node support.
using PeerConnector = std::function<fe::Status(const std::vector<fe::text::RemotePeerSpec>& peers)>;
// Runs once the engine exists (ControlOptions::engine_ready); empty without remote node support.
using EngineReady = std::function<fe::Status(fe::Engine& engine)>;

int serve(const Options& options, const fe::NodeRegistry& registry, const PeerConnector& peers,
          const EngineReady& ready) {
  std::error_code error;
  fs::create_directories(options.data_dir, error);
  if (error) {
    std::cerr << "flowengine-service: cannot create '" << options.data_dir
              << "': " << error.message() << "\n";
    return kFailed;
  }
  fe::control::ControlOptions control;
  control.registry = &registry;
  control.connect_remote_peers = peers;
  control.engine_ready = ready;
  // Token holders publish profiles: they may make the service connect to loopback peers,
  // the operator's --allow-remote-peer endpoints and those of --profile only.
  control.restrict_remote_peers = true;
  control.allowed_remote_peers = options.allowed_remote_peers;
  control.repository_directory = (fs::path(options.data_dir) / "repository").string();
  control.audit_log = (fs::path(options.data_dir) / "audit.jsonl").string();
  control.token_file = (fs::path(options.data_dir) / "tokens").string();
  control.recording_root = (fs::path(options.data_dir) / "recordings").string();
  // File artifacts and their catalog survive restarts (the service owns its data dir).
  control.engine.artifact_directory = (fs::path(options.data_dir) / "artifacts").string();
  control.engine.persist_artifact_catalog = true;
  control.engine.secret_resolver = environment_secret;
  control.engine.debug.safe_mode = options.safe_mode;
  control.engine.debug.enabled = options.debug;
  if (!options.gateway.empty()) {
    fe::Result<fe::control::GatewayOptions> gateway = load_gateway(options.gateway);
    if (!gateway.ok()) {
      std::cerr << "flowengine-service: " << options.gateway << ": " << gateway.status().to_string()
                << "\n";
      return kFailed;
    }
    control.gateway = std::move(gateway).value();
  }
  if (!options.profile.empty()) {
    fe::Result<fe::text::DeploymentDocument> profile = load_profile(options.profile);
    if (!profile.ok()) {
      std::cerr << "flowengine-service: " << options.profile << ": " << profile.status().to_string()
                << "\n";
      return kFailed;
    }
    control.engine.domains = profile->domains;
    control.engine.default_domain_workers = profile->default_domain_workers;
    for (const fe::text::RemotePeerSpec& peer : profile->remote_peers) {
      control.allowed_remote_peers.push_back(peer.endpoint);
    }
  }
  fe::service::ServiceOptions service_options;
  if (!options.manage.empty()) {
    fe::Result<std::vector<fe::service::PeerEngine>> engines =
        load_engines(options.manage, environment_secret);
    if (!engines.ok()) {
      std::cerr << "flowengine-service: " << options.manage << ": " << engines.status().to_string()
                << "\n";
      return kFailed;
    }
    // The peer tokens are redacted like the service's own.
    for (const fe::service::PeerEngine& peer : *engines) {
      control.known_secrets.push_back(peer.token);
    }
    service_options.manage = true;
    service_options.peers = std::move(engines).value();
  }
  fe::Result<std::unique_ptr<fe::control::ControlPlane>> plane =
      fe::control::ControlPlane::create(std::move(control));
  if (!plane.ok()) {
    std::cerr << "flowengine-service: " << plane.status().to_string() << "\n";
    return kFailed;
  }
  service_options.host = options.host;
  service_options.port = options.port;
  service_options.allow_remote = options.allow_remote;
  fe::Result<std::unique_ptr<fe::service::Service>> service =
      fe::service::Service::start(**plane, std::move(service_options));
  if (!service.ok()) {
    std::cerr << "flowengine-service: " << service.status().to_string() << "\n";
    return kFailed;
  }
  // First start: an admin token, written to the token file only (once the service runs, so a
  // refused address leaves no token behind).
  const fe::control::Principal bootstrap{"flowengine-service", fe::control::Role::Admin};
  const fe::Result<std::vector<fe::control::TokenInfo>> tokens = (*plane)->tokens(bootstrap);
  if (tokens.ok() && tokens->empty()) {
    const fe::Result<std::string> created =
        (*plane)->create_token(bootstrap, "admin", fe::control::Role::Admin);
    if (!created.ok()) {
      std::cerr << "flowengine-service: " << created.status().to_string() << "\n";
      return kFailed;
    }
    std::cerr << "flowengine-service: created token 'admin' in "
              << (fs::path(options.data_dir) / "tokens").string() << "\n";
  }
  if (options.allow_remote && options.host != "127.0.0.1" && options.host != "localhost") {
    std::cerr << "flowengine-service: listening beyond loopback; serve it only through a "
                 "trusted gateway that terminates TLS\n";
  }
  std::cout << "flowengine-service listening on http://" << options.host << ":"
            << (*service)->port() << std::endl;  // NOLINT(performance-avoid-endl): flushed.
  std::signal(SIGINT, on_signal);
  std::signal(SIGTERM, on_signal);
  while (!g_stop.load()) {
    constexpr auto kTick = std::chrono::milliseconds(200);
    std::this_thread::sleep_for(kTick);
  }
  (*service)->stop();
  std::cout << "flowengine-service stopped" << std::endl;  // NOLINT(performance-avoid-endl)
  return kOk;
}

#ifdef FE_SERVICE_WITH_REMOTE
// Connects the peers of `specs` that `loader` has not connected yet.
fe::Status connect_remote_peers(fe::RemoteNodeLoader& loader,
                                const std::vector<fe::text::RemotePeerSpec>& specs) {
  for (const fe::text::RemotePeerSpec& peer : specs) {
    if (loader.info(peer.endpoint).ok()) {
      continue;
    }
    fe::RemoteNodeOptions remote;
    remote.trusted_network = peer.trusted_network;
    remote.call_timeout_ns = peer.call_timeout_ns;
    if (peer.max_inflight_bytes != 0) {
      remote.max_inflight_bytes = static_cast<std::size_t>(peer.max_inflight_bytes);
    }
    remote.max_bandwidth_bytes_per_s = peer.max_bandwidth_bytes_per_s;
    const fe::Result<fe::RemotePeerInfo> connected = loader.connect(peer.endpoint, remote);
    if (!connected.ok()) {
      return connected.status();
    }
  }
  return {};
}
#endif

int run(int argc, char** argv) {
  std::string error;
  const std::optional<Options> options = parse(argc, argv, error);
  if (!options.has_value()) {
    if (error.empty()) {
      std::cout << kUsageText;
      return kOk;
    }
    return usage_error(error);
  }
  fe::NodeRegistry registry;
  const fe::Status registered = fe::reference_nodes::register_all(registry);
  if (!registered.ok()) {
    std::cerr << "flowengine-service: " << registered.to_string() << "\n";
    return kFailed;
  }
#ifdef FE_SERVICE_WITH_PLUGINS
  for (const std::string& digest : options->plugin_sha256) {
    if (!valid_digest(digest)) {
      return usage_error("--plugin-sha256 '" + digest + "' is not 64 hex digits");
    }
  }
  fe::PluginLoaderOptions loader_options;
  if (!options->plugin_sha256.empty()) {
    loader_options.sha256_allowlist = options->plugin_sha256;
  }
  loader_options.signature_requirement = options->plugin_requirement;
  // Safe mode refuses unsigned plugins (FR-SEC-010). A SHA-256 pin names the exact library, so
  // with --plugin-sha256 the pin governs: pinned setups keep working, on Linux too.
  loader_options.require_signature = options->safe_mode && options->plugin_sha256.empty();
  // Declared after the registry: unloaded (and unregistered) before it goes away.
  fe::PluginLoader loader(registry, std::move(loader_options));
  for (const std::string& path : options->plugins) {
    const fe::Result<fe::PluginInfo> plugin = loader.load(path);
    if (!plugin.ok()) {
      std::cerr << "flowengine-service: " << plugin.status().to_string() << "\n";
      return kUsage;
    }
  }
#else
  if (!options->plugins.empty() || !options->plugin_sha256.empty() ||
      !options->plugin_requirement.empty()) {
    return usage_error("--plugin: this build has no dynamic plugin support (FE_WITH_PLUGINS=OFF)");
  }
#endif
  // The remote peers of --profile serve node types of the documents: connected first, once
  // the engine exists.
  std::vector<fe::text::RemotePeerSpec> peers;
  if (!options->profile.empty()) {
    const fe::Result<fe::text::DeploymentDocument> profile = load_profile(options->profile);
    if (profile.ok()) {
      peers = profile->remote_peers;
    }
  }
#ifdef FE_SERVICE_WITH_REMOTE
  // Declared after the registry, like the plugin loader, and created with the engine
  // (ControlOptions::engine_ready) so that the remote peers read its artifacts (D8). The peers
  // of --profile connect then; profiles the Control API publishes or deploys connect theirs
  // through it too.
  std::unique_ptr<fe::RemoteNodeLoader> remote_loader;
  const PeerConnector connect =
      [&remote_loader](const std::vector<fe::text::RemotePeerSpec>& specs) -> fe::Status {
    if (remote_loader == nullptr) {
      return fe::failed_precondition_error("remote peers connect once the engine exists");
    }
    return connect_remote_peers(*remote_loader, specs);
  };
  bool profile_failed = false;
  const EngineReady ready = [&](fe::Engine& engine) {
    remote_loader = std::make_unique<fe::RemoteNodeLoader>(registry, &engine);
    const fe::Status connected = connect(peers);
    profile_failed = !connected.ok();
    return connected.ok()
               ? connected
               : fe::Status(connected.code(), options->profile + ": " + connected.message());
  };
  const int served = serve(*options, registry, connect, ready);
  return profile_failed ? kUsage : served;
#else
  if (!peers.empty()) {
    return usage_error(
        options->profile +
        ": remote peers: this build has no remote node support (FE_WITH_REMOTE=OFF)");
  }
  return serve(*options, registry, PeerConnector(), EngineReady());
#endif
}

}  // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): an allocation failure may terminate the tool.
int main(int argc, char** argv) {
  return run(argc, argv);
}
