// OS sandbox of plugin hosts (D13, FR-SEC-006). With FE_WITH_SANDBOX: what fe.test.slow tries
// through its `escape` parameter (writing outside the scratch directory, reading outside the
// allowed paths under strict, a TCP connection, starting a program) is refused per the
// declared needs, while a well-behaved plugin runs under strict, artifact reads and shared
// memory included; an untrusted plugin runs at least at standard; a host that crashes under
// the sandbox is handled by the failure policy as before. Without the option a requested
// level is reported unsupported, and refused unless the policy accepts less.
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/plugin_loader.h"
#include "flowengine/process_plugin.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "process_support.h"
#include "run_support.h"
#include "test_support.h"

#ifdef FE_WITH_SANDBOX
#include "flowengine/artifact.h"
#include "flowengine/plugin/abi.h"

#include "artifact_read_support.h"
#endif

#ifndef _WIN32
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif

namespace {

bool any_line(const std::vector<std::string>& lines, std::string_view text) {
  return std::any_of(lines.begin(), lines.end(), [text](const std::string& line) {
    return line.find(text) != std::string::npos;
  });
}

// fe.test.slow with `config`, run once on one packet.
fe::Result<fe::SingleShotResult> run_slow(fe::NodeRegistry& registry, const fe::ParamSet& config) {
  auto engine = fe_test::make_engine();
  fe::GraphBuilder builder("sandbox", registry);
  fe::NodeOptions slow;
  slow.config = config;
  builder.add_node("slow", "fe.test.slow", slow)
      .add_input("in", {"slow", "in"})
      .add_output("out", {"slow", "out"});
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  fe::SingleShotRequest request;
  request.inputs["in"].emplace_back();
  return (*instance)->run_single_shot(std::move(request));
}

fe::ParamSet escape(const std::string& what, const std::string& path = {}, std::int64_t port = 0) {
  fe::ParamSet config;
  config.set("escape", what);
  config.set("path", path);
  config.set("port", port);
  return config;
}

fe::ProcessPluginOptions sandboxed(fe::SandboxLevel level, const std::string& scratch = {},
                                   fe::SandboxNetwork network = fe::SandboxNetwork::None) {
  fe::ProcessPluginOptions options = fe_test::process_options();
  options.sandbox.level = level;
  options.sandbox.network = network;
  options.sandbox.scratch_dir = scratch;
  return options;
}

}  // namespace

TEST_CASE("Without a requested level a plugin host runs as before") {
  fe::ProcessPluginOptions options = fe_test::process_options();
  // A pinned library is trusted: no sandbox is forced on it in any build.
  const auto sha256 = fe::sha256_file(FE_TEST_PLUGIN_PATH);
  if (sha256.status().code() == fe::StatusCode::Unimplemented) {
    MESSAGE("skipped: " << sha256.status().to_string());
    return;
  }
  REQUIRE(sha256.ok());
  options.loader.sha256_allowlist = std::vector<std::string>{*sha256};
  fe_test::ProcessPlugins plugins(options);
  CHECK(plugins.info.sandbox == fe::SandboxLevel::None);
  CHECK(plugins.info.sandbox_applied.empty());
  CHECK(plugins.info.sandbox_unsupported.empty());
  const auto origin = plugins.registry.origin("fe.test.slow");
  REQUIRE(origin.ok());
  CHECK(origin->sandbox == "none");
}

TEST_CASE("Sandbox options are checked before a host starts") {
  fe::NodeRegistry registry;
  fe::ProcessPluginLoader loader(registry);
  fe::ProcessPluginOptions options = sandboxed(fe::SandboxLevel::Standard, "/no/such/directory");
  const auto missing = loader.load(FE_TEST_PLUGIN_PATH, options);
  CHECK(missing.status().code() == fe::StatusCode::InvalidArgument);
  options = sandboxed(static_cast<fe::SandboxLevel>(7));
  CHECK(loader.load(FE_TEST_PLUGIN_PATH, options).status().code() ==
        fe::StatusCode::InvalidArgument);
}

#ifndef FE_WITH_SANDBOX

TEST_CASE("Without FE_WITH_SANDBOX a required level fails the load") {
  fe::NodeRegistry registry;
  fe::ProcessPluginLoader loader(registry);
  for (const fe::SandboxLevel level : {fe::SandboxLevel::Standard, fe::SandboxLevel::Strict}) {
    const auto refused = loader.load(FE_TEST_PLUGIN_PATH, sandboxed(level));
    INFO(refused.status().to_string());
    CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
    CHECK(refused.status().message().find("built without FE_WITH_SANDBOX") != std::string::npos);
    // Nothing stays registered or running.
    CHECK(loader.plugins().empty());
    CHECK(!registry.contains("fe.test.slow"));
  }
}

TEST_CASE("Without FE_WITH_SANDBOX, Degrade runs the plugin unconfined and says so") {
  fe::ProcessPluginOptions options = sandboxed(fe::SandboxLevel::Strict);
  options.sandbox.on_unsupported = fe::SandboxFailurePolicy::Degrade;
  fe_test::ProcessPlugins plugins(options);
  CHECK(plugins.info.sandbox == fe::SandboxLevel::None);
  CHECK(plugins.info.sandbox_applied.empty());
  CHECK(any_line(plugins.info.sandbox_unsupported, "built without FE_WITH_SANDBOX"));
  const auto origin = plugins.registry.origin("fe.test.slow");
  REQUIRE(origin.ok());
  CHECK(origin->sandbox == "none (unsupported here)");
  // Behaviour unchanged: the plugin writes where it likes.
  fe_test::ScratchDir dir;
  const std::string outside = dir.path() + "/written";
  const auto result = run_slow(plugins.registry, escape("write", outside));
  INFO(result.status().to_string());
  CHECK(result.ok());
  CHECK(std::filesystem::exists(outside));
}

#else  // FE_WITH_SANDBOX

namespace {

std::string joined(const std::vector<std::string>& lines) {
  std::string out;
  for (const std::string& line : lines) {
    out += line + "\n";
  }
  return out;
}

// The plugin's attempt failed with EPERM (seccomp, sandbox_init) or EACCES (Landlock).
bool refused(const fe::Result<fe::SingleShotResult>& result) {
  const std::string& message = result.status().message();
  return result.status().code() == fe::StatusCode::PermissionDenied &&
         (message.find("Operation not permitted") != std::string::npos ||
          message.find("Permission denied") != std::string::npos);
}

// Only extra layers are missing (the Linux network namespace, which containers often
// refuse): every restriction of the level is in effect.
bool only_extra_layers_missing(const std::vector<std::string>& unsupported) {
  return std::all_of(unsupported.begin(), unsupported.end(), [](const std::string& line) {
    return line.rfind("network namespace:", 0) == 0;
  });
}

#ifndef _WIN32
// A TCP listener on 127.0.0.1 (an ephemeral port) that accepts in the kernel's backlog: an
// unconfined connect succeeds.
class Listener {
 public:
  Listener() {
    fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    REQUIRE(fd_ >= 0);
    sockaddr_in address{};
    address.sin_family = AF_INET;
    address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
    // NOLINTNEXTLINE(*-reinterpret-cast): the sockets API.
    REQUIRE(::bind(fd_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(fd_, 16) == 0);
    socklen_t size = sizeof(address);
    // NOLINTNEXTLINE(*-reinterpret-cast): the sockets API.
    REQUIRE(::getsockname(fd_, reinterpret_cast<sockaddr*>(&address), &size) == 0);
    port_ = ntohs(address.sin_port);
  }
  Listener(const Listener&) = delete;
  Listener& operator=(const Listener&) = delete;
  Listener(Listener&&) = delete;
  Listener& operator=(Listener&&) = delete;
  ~Listener() { ::close(fd_); }
  std::int64_t port() const noexcept { return port_; }

 private:
  int fd_ = -1;
  std::int64_t port_ = 0;
};

// A Unix socket listening at `path` (another local service the plugin could reach).
class UnixListener {
 public:
  explicit UnixListener(const std::string& path) {
    fd_ = ::socket(AF_UNIX, SOCK_STREAM, 0);
    REQUIRE(fd_ >= 0);
    sockaddr_un address{};
    address.sun_family = AF_UNIX;
    REQUIRE(path.size() < sizeof(address.sun_path));
    std::copy(path.begin(), path.end(), address.sun_path);
    // NOLINTNEXTLINE(*-reinterpret-cast): the sockets API.
    REQUIRE(::bind(fd_, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) == 0);
    REQUIRE(::listen(fd_, 16) == 0);
  }
  UnixListener(const UnixListener&) = delete;
  UnixListener& operator=(const UnixListener&) = delete;
  UnixListener(UnixListener&&) = delete;
  UnixListener& operator=(UnixListener&&) = delete;
  ~UnixListener() { ::close(fd_); }

 private:
  int fd_ = -1;
};
#endif

}  // namespace

TEST_CASE("An untrusted plugin runs at least at standard") {
  fe_test::ProcessPlugins plugins;
  INFO(joined(plugins.info.sandbox_applied) << joined(plugins.info.sandbox_unsupported));
  CHECK(plugins.info.sandbox == fe::SandboxLevel::Standard);
  CHECK(any_line(plugins.info.sandbox_applied, "untrusted plugin"));
  const auto origin = plugins.registry.origin("fe.test.slow");
  REQUIRE(origin.ok());
  CHECK(origin->sandbox.rfind("standard, network none", 0) == 0);
  // A pinned library is trusted and runs unconfined unless asked otherwise.
  fe::ProcessPluginOptions pinned = fe_test::process_options();
  const auto sha256 = fe::sha256_file(FE_TEST_PLUGIN_PATH);
  if (sha256.status().code() == fe::StatusCode::Unimplemented) {
    MESSAGE("pinned libraries skipped: " << sha256.status().to_string());
    return;
  }
  REQUIRE(sha256.ok());
  pinned.loader.sha256_allowlist = std::vector<std::string>{*sha256};
  fe::NodeRegistry registry;
  fe::ProcessPluginLoader loader(registry);
  const auto trusted = loader.load(FE_TEST_PLUGIN_PATH, pinned);
  INFO(trusted.status().to_string());
  REQUIRE(trusted.ok());
  CHECK(trusted->sandbox == fe::SandboxLevel::None);
  // A pinned library under strict: the host still verifies its SHA-256 (Linux: through an
  // AF_ALG socket, which network none keeps).
  fe::ProcessPluginOptions strict = sandboxed(fe::SandboxLevel::Strict);
  strict.loader.sha256_allowlist = pinned.loader.sha256_allowlist;
  fe::NodeRegistry strict_registry;
  fe::ProcessPluginLoader strict_loader(strict_registry);
  const auto checked = strict_loader.load(FE_TEST_PLUGIN_PATH, strict);
  INFO(checked.status().to_string());
  REQUIRE(checked.ok());
  CHECK(checked->sandbox == fe::SandboxLevel::Strict);
}

#ifndef _WIN32

TEST_CASE("Standard: writes only in the scratch directory, no network, no program") {
  fe_test::ScratchDir scratch;
  fe_test::ScratchDir elsewhere;
  fe_test::ProcessPlugins plugins(sandboxed(fe::SandboxLevel::Standard, scratch.path()));
  INFO(joined(plugins.info.sandbox_applied) << joined(plugins.info.sandbox_unsupported));
  REQUIRE(plugins.info.sandbox == fe::SandboxLevel::Standard);

  const auto inside = run_slow(plugins.registry, escape("write", scratch.path() + "/ok"));
  INFO(inside.status().to_string());
  CHECK(inside.ok());
  CHECK(std::filesystem::exists(scratch.path() + "/ok"));

  const std::string outside = elsewhere.path() + "/escaped";
  const auto written = run_slow(plugins.registry, escape("write", outside));
  INFO(written.status().to_string());
  CHECK(refused(written));
  CHECK(!std::filesystem::exists(outside));

  // Reads are not restricted at standard.
  {
    std::ofstream(elsewhere.path() + "/data") << "x";
  }
  CHECK(run_slow(plugins.registry, escape("read", elsewhere.path() + "/data")).ok());

  Listener listener;
  const auto connected = run_slow(plugins.registry, escape("connect", {}, listener.port()));
  INFO(connected.status().to_string());
  CHECK(refused(connected));

  const auto executed = run_slow(plugins.registry, escape("exec"));
  INFO(executed.status().to_string());
  CHECK(refused(executed));
  // A local service's Unix socket is out of reach too (such services can start programs).
  const UnixListener service(elsewhere.path() + "/s");
  CHECK(refused(run_slow(plugins.registry, escape("unix", elsewhere.path() + "/s"))));
  // Signals to other processes of the user stay possible at standard.
  CHECK(run_slow(plugins.registry, escape("signal")).ok());
#ifdef __linux__
  // Outside the allowlist: refused with EPERM at standard.
  CHECK(refused(run_slow(plugins.registry, escape("ptrace"))));
#endif
  // Refusals are the plugin's errors, not host failures.
  CHECK(plugins.loader.info("fe.test")->restarts == 0);
}

TEST_CASE("Network outbound lets a plugin connect") {
  Listener listener;
  fe_test::ProcessPlugins plugins(
      sandboxed(fe::SandboxLevel::Standard, {}, fe::SandboxNetwork::Outbound));
  REQUIRE(plugins.info.sandbox == fe::SandboxLevel::Standard);
  const auto connected = run_slow(plugins.registry, escape("connect", {}, listener.port()));
  INFO(connected.status().to_string());
  CHECK(connected.ok());
}

TEST_CASE("Strict: reads only from allowed paths; a well-behaved plugin runs normally") {
  fe_test::ScratchDir scratch;
  fe_test::ScratchDir data;
  fe_test::ScratchDir elsewhere;
  {
    std::ofstream(data.path() + "/model") << "x";
  }
  {
    std::ofstream(elsewhere.path() + "/secret") << "x";
  }
  fe::ProcessPluginOptions options = sandboxed(fe::SandboxLevel::Strict, scratch.path());
  options.sandbox.read_paths = {data.path()};
  fe_test::ProcessPlugins plugins(options);
  INFO(joined(plugins.info.sandbox_applied) << joined(plugins.info.sandbox_unsupported));
  REQUIRE(plugins.info.sandbox == fe::SandboxLevel::Strict);
  CHECK(only_extra_layers_missing(plugins.info.sandbox_unsupported));

  CHECK(run_slow(plugins.registry, escape("read", data.path() + "/model")).ok());
  CHECK(run_slow(plugins.registry, escape("write", scratch.path() + "/out")).ok());
  CHECK(refused(run_slow(plugins.registry, escape("read", elsewhere.path() + "/secret"))));
  CHECK(refused(run_slow(plugins.registry, escape("write", elsewhere.path() + "/out"))));
  Listener listener;
  CHECK(refused(run_slow(plugins.registry, escape("connect", {}, listener.port()))));
  CHECK(refused(run_slow(plugins.registry, escape("exec"))));
  const UnixListener service(elsewhere.path() + "/s");
  CHECK(refused(run_slow(plugins.registry, escape("unix", elsewhere.path() + "/s"))));
  CHECK(refused(run_slow(plugins.registry, escape("signal"))));
  CHECK(plugins.loader.info("fe.test")->restarts == 0);

  // Ordinary work: packets through several node types.
  auto engine = fe_test::make_engine();
  fe::GraphBuilder builder("strict", plugins.registry);
  builder.add_node("forward", "fe.test.forward")
      .add_node("count", "fe.test.counter")
      .connect({"forward", "out"}, {"count", "in"})
      .add_input("in", {"forward", "in"})
      .add_output("out", {"count", "out"});
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  fe::SingleShotRequest request;
  for (std::uint64_t i = 0; i < 16; ++i) {
    fe::Packet packet;
    packet.header().sequence = i;
    request.inputs["in"].push_back(std::move(packet));
  }
  const auto result = (*instance)->run_single_shot(std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  CHECK(result->outputs.at("out").size() == 16);
}

#ifdef __linux__
TEST_CASE("Strict on Linux: a system call outside the allowlist ends the host") {
  fe::ProcessPluginOptions options = sandboxed(fe::SandboxLevel::Strict);
  options.on_failure = fe::PluginFailurePolicy::FailRun;
  fe_test::ProcessPlugins plugins(options);
  const auto killed = run_slow(plugins.registry, escape("ptrace"));
  INFO(killed.status().to_string());
  CHECK(killed.status().code() == fe::StatusCode::Unavailable);
  CHECK(killed.status().message().find("SIGSYS") != std::string::npos);
  // The next run gets a new host, sandboxed the same way.
  CHECK(run_slow(plugins.registry, fe::ParamSet()).ok());
  const auto info = plugins.loader.info("fe.test");
  REQUIRE(info.ok());
  CHECK(info->restarts == 1);
  CHECK(info->sandbox == fe::SandboxLevel::Strict);
}
#endif

#endif  // !_WIN32

TEST_CASE("A host that crashes under the sandbox is restarted by the failure policy") {
  fe::ProcessPluginOptions options = sandboxed(fe::SandboxLevel::Strict);
  options.on_failure = fe::PluginFailurePolicy::Restart;
  fe_test::ProcessPlugins plugins(options);
  auto engine = fe_test::make_engine();
  fe::GraphBuilder builder("crash", plugins.registry);
  fe::NodeOptions slow;
  slow.config.set("crash_at", std::int64_t{2});
  builder.add_node("slow", "fe.test.slow", slow)
      .add_input("in", {"slow", "in"})
      .add_output("out", {"slow", "out"});
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  fe::SingleShotRequest request;
  for (std::uint64_t i = 0; i < 5; ++i) {
    fe::Packet packet;
    packet.header().sequence = i;
    request.inputs["in"].push_back(std::move(packet));
  }
  const auto result = (*instance)->run_single_shot(std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  // The crashing packet is lost; the others pass on the restarted host.
  CHECK(result->outputs.at("out").size() == 4);
  const auto info = plugins.loader.info("fe.test");
  REQUIRE(info.ok());
  CHECK(info->restarts == 1);
  CHECK(info->sandbox == fe::SandboxLevel::Strict);
}

TEST_CASE("Strict: a plugin reads the engine's artifacts by handle") {
  fe_test::ScratchDir dir;
  auto engine = fe_test::make_engine(fe_test::artifact_engine(dir));
  fe_test::ArtifactSource source;
  const std::string content = fe_test::artifact_content(std::size_t{300} << 10U);
  fe::ArtifactPolicy policy;
  policy.remote_readable = true;
  policy.shareable_across_runs = true;
  const auto published = source.publish(*engine, content, policy);
  fe_test::ProcessPlugins plugins(sandboxed(fe::SandboxLevel::Strict), engine.get());
  REQUIRE(plugins.info.sandbox == fe::SandboxLevel::Strict);
  const std::string handle = engine->artifacts().handle(published.file.info().id);
  const fe_test::ArtifactRead read =
      fe_test::read_artifact(plugins.registry, *engine, handle, 100'000);
  INFO(read.status.to_string());
  REQUIRE(read.status.ok());
  INFO(read.message);
  CHECK(read.code == FE_STATUS_OK);
  CHECK(read.content == content);
}

#ifdef FE_WITH_SHM_IPC
TEST_CASE("Strict: shared payloads reach the plugin and come back without a copy") {
  fe::BufferPoolOptions pool_options;
  pool_options.name = "sandbox_shm";
  pool_options.memory_domain = fe::MemoryDomain::SharedMemory;
  pool_options.size_classes = {{std::size_t{1} << 16U, 4, 0}};
  auto pool = fe::BufferPool::create(std::move(pool_options));
  REQUIRE(pool.ok());
  fe::CopyStats stats;
  fe::ProcessPluginOptions options = sandboxed(fe::SandboxLevel::Strict);
  options.copy_stats = &stats;
  fe_test::ProcessPlugins plugins(options);
  REQUIRE(plugins.info.sandbox == fe::SandboxLevel::Strict);
  REQUIRE(std::find(plugins.info.capabilities.begin(), plugins.info.capabilities.end(),
                    "shared-memory") != plugins.info.capabilities.end());
  auto engine = fe_test::make_engine();
  fe::GraphBuilder builder("shm", plugins.registry);
  builder.add_node("forward", "fe.test.forward")
      .add_input("in", {"forward", "in"})
      .add_output("out", {"forward", "out"});
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  const auto send = [&](std::uint64_t sequence) {
    fe::Packet packet;
    packet.header().sequence = sequence;
    REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(*pool, 4096))).ok());
    const fe::BufferView sent = packet.payload(0);
    fe::SingleShotRequest request;
    request.inputs["in"].push_back(std::move(packet));
    auto result = (*instance)->run_single_shot(std::move(request));
    INFO(result.status().to_string());
    REQUIRE(result.ok());
    REQUIRE(result->outputs.at("out").size() == 1);
    return result->outputs.at("out")[0]->payload(0).data() == sent.data();
  };
  // The first payload of a segment is copied while the host maps it; then none is.
  send(0);
  CHECK(send(1));
}
#endif

#endif  // FE_WITH_SANDBOX
