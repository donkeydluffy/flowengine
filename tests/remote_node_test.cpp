// Remote nodes (PRD §15.4, acceptance §24.1 #14): the test plugin's node types served by
// flowengine-remote-host on the loopback interface (FE_REMOTE_HOST_PATH, started per test)
// run in a graph like local ones: payloads round-trip over the control and data connections
// (multi-MiB payloads in chunks), the session bounds the bytes in flight, a call timeout and a
// run cancel reach the remote node, missed heartbeats and a killed peer fail the run without
// hanging, and endpoints outside the loopback interface need trusted_network.
#include "flowengine/remote_node.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/hooks.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "internal/clock.h"
#include "internal/engine_access.h"
#include "platform/process.h"
#include "platform/socket.h"
#include "stream_support.h"
#include "test_support.h"

#ifndef _WIN32
#include <signal.h>
#include <sys/types.h>
#endif

namespace platform = fe::platform;

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;

// A flowengine-remote-host serving the test plugin on 127.0.0.1 (a free port). Its stderr is
// kept for failure messages.
class RemoteHost {
 public:
  explicit RemoteHost(std::vector<std::string> extra = {}) {
    platform::SpawnOptions spawn;
    spawn.executable = FE_REMOTE_HOST_PATH;
    spawn.args = {"--listen", "127.0.0.1:0", "--plugin", FE_TEST_PLUGIN_PATH};
    spawn.args.insert(spawn.args.end(), extra.begin(), extra.end());
    auto child = platform::ChildProcess::spawn(spawn);
    REQUIRE(child.ok());
    child_ = std::move(child).value();
    err_ = std::thread([this] { drain(child_.stderr_pipe(), &errors_); });
    endpoint_ = read_endpoint();
    INFO(errors());
    REQUIRE_FALSE(endpoint_.empty());
  }
  RemoteHost(const RemoteHost&) = delete;
  RemoteHost& operator=(const RemoteHost&) = delete;
  RemoteHost(RemoteHost&&) = delete;
  RemoteHost& operator=(RemoteHost&&) = delete;
  ~RemoteHost() {
    child_.kill();
    static_cast<void>(child_.wait(-1));
    done_.store(true);
    if (err_.joinable()) {
      err_.join();
    }
  }

  const std::string& endpoint() const noexcept { return endpoint_; }
  std::int64_t pid() const noexcept { return child_.pid(); }
  platform::ChildProcess& child() noexcept { return child_; }
  std::string errors() const {
    const std::scoped_lock lock(mutex_);
    return errors_;
  }

 private:
  // "flowengine-remote-host: listening on 127.0.0.1:<port>" on stdout.
  std::string read_endpoint() {
    std::string out;
    const std::int64_t deadline = fe::detail::monotonic_ns() + 30 * kSecond;
    while (fe::detail::monotonic_ns() < deadline) {
      auto readable = child_.stdout_pipe().wait_readable(100'000'000);
      if (!readable.ok()) {
        break;
      }
      if (!*readable) {
        continue;
      }
      char buffer[256];
      auto n = child_.stdout_pipe().read_some(buffer, sizeof(buffer));
      if (!n.ok() || *n == 0) {
        break;
      }
      out.append(buffer, *n);
      const std::size_t at = out.find("listening on ");
      const std::size_t end = at != std::string::npos ? out.find('\n', at) : std::string::npos;
      if (end != std::string::npos) {
        return out.substr(at + 13, end - at - 13);
      }
    }
    return {};
  }

  void drain(platform::IpcStream& pipe, std::string* into) {
    for (;;) {
      auto readable = pipe.wait_readable(100'000'000);
      if (!readable.ok()) {
        return;
      }
      if (!*readable) {
        if (done_.load()) {
          return;
        }
        continue;
      }
      char buffer[512];
      auto n = pipe.read_some(buffer, sizeof(buffer));
      if (!n.ok() || *n == 0) {
        return;
      }
      const std::scoped_lock lock(mutex_);
      into->append(buffer, *n);
    }
  }

  platform::ChildProcess child_;
  std::string endpoint_;
  std::thread err_;
  std::atomic<bool> done_{false};
  mutable std::mutex mutex_;
  std::string errors_;
};

// Quick heartbeats; the receive pool takes multi-MiB payloads.
fe::RemoteNodeOptions remote_options(fe::CopyStats* stats = nullptr) {
  fe::RemoteNodeOptions options;
  options.heartbeat_interval_ns = 50'000'000;
  options.heartbeat_timeout_ns = 10 * kSecond;
  options.copy_stats = stats;
  return options;
}

// A registry with the remote host's node types.
struct RemotePeer {
  fe::NodeRegistry registry;
  fe::RemoteNodeLoader loader;
  fe::RemotePeerInfo info;

  RemotePeer(const RemoteHost& host, fe::RemoteNodeOptions options = remote_options(),
             const fe::Engine* engine = nullptr)
      : loader(registry, engine) {
    auto connected = loader.connect(host.endpoint(), std::move(options));
    INFO(connected.status().to_string());
    INFO(host.errors());
    REQUIRE(connected.ok());
    info = std::move(connected).value();
  }
};

fe::NodeOptions with_config(const std::string& id, std::int64_t value) {
  fe::NodeOptions options;
  options.config.set(id, value);
  return options;
}

fe::BufferPool make_pool(const char* name) {
  auto pool = fe::detail::restore_pool(name, fe::RuntimeHooks{});
  REQUIRE(pool.ok());
  return std::move(pool).value();
}

// A payload of `size` bytes, byte i = (i * 7 + seed) mod 256.
fe::BufferView pattern(const fe::BufferPool& pool, std::size_t size, std::uint8_t seed) {
  auto lease = pool.acquire(size);
  REQUIRE(lease.ok());
  for (std::size_t i = 0; i < size; ++i) {
    lease->data()[i] = static_cast<std::byte>((i * 7U + seed) & 0xFFU);
  }
  return fe::BufferView(std::move(lease).value().publish());
}

bool has_pattern(const fe::BufferView& view, std::size_t size, std::uint8_t seed) {
  if (view.length() != size) {
    return false;
  }
  for (std::size_t i = 0; i < size; ++i) {
    if (view.data()[i] != static_cast<std::byte>((i * 7U + seed) & 0xFFU)) {
      return false;
    }
  }
  return true;
}

std::unique_ptr<fe::Engine> engine_with_workers(std::uint32_t workers) {
  fe::EngineOptions options;
  options.default_domain_workers = workers;
  return fe_test::make_engine(std::move(options));
}

// source -> slow (remote) streaming graph: `delay_ms` per packet in the remote node.
fe::GraphRevision slow_stream(fe::NodeRegistry& registry, fe_test::Observed& observed,
                              std::int64_t delay_ms) {
  fe_test::SourceSpec spec;
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe::GraphBuilder builder("slow", registry);
  builder.add_node("source", "t.source")
      .add_node("slow", "fe.test.slow", with_config("delay_ms", delay_ms))
      .connect({"source", "out"}, {"slow", "in"});
  return fe_test::build(builder);
}

}  // namespace

TEST_CASE("A remote node runs end to end and payloads round-trip in chunks") {
  RemoteHost host;
  fe::CopyStats ipc;
  fe::RemoteNodeOptions options = remote_options(&ipc);
  // 64 KiB chunks: the 8 MiB payload crosses in 128 chunks each way.
  options.chunk_bytes = std::size_t{64} << 10U;
  RemotePeer peer(host, options);
  CHECK(peer.info.connected);
  CHECK(peer.info.protocol_version == fe::kRemoteProtocolVersion);
  CHECK(peer.info.plugin == "fe.test");
  CHECK(peer.info.pid == host.pid());
  CHECK(std::find(peer.info.node_types.begin(), peer.info.node_types.end(), "fe.test.forward") !=
        peer.info.node_types.end());
  CHECK(fe::engine_capabilities().remote_nodes);

  fe::GraphBuilder builder("roundtrip", peer.registry);
  builder.add_node("forward", "fe.test.forward")
      .add_input("in", {"forward", "in"})
      .add_output("out", {"forward", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());

  const fe::BufferPool pool = make_pool("remote_test_inputs");
  const std::vector<std::size_t> sizes = {0, 17, std::size_t{8} << 20U};
  fe::SingleShotRequest request;
  for (std::size_t i = 0; i < sizes.size(); ++i) {
    fe::Packet packet;
    packet.header().sequence = i + 1;
    REQUIRE(packet.metadata().set_string("label", "packet-" + std::to_string(i)).ok());
    REQUIRE(packet.add_payload(pattern(pool, sizes[i], static_cast<std::uint8_t>(i))).ok());
    request.inputs["in"].push_back(std::move(packet));
  }
  auto result = (*instance)->run_single_shot(std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  auto out = result->outputs.at("out");
  REQUIRE(out.size() == sizes.size());
  std::sort(out.begin(), out.end(), [](const fe::PacketRef& a, const fe::PacketRef& b) {
    return a->header().sequence < b->header().sequence;
  });
  for (std::size_t i = 0; i < sizes.size(); ++i) {
    CAPTURE(i);
    CHECK(out[i]->header().sequence == i + 1);
    const auto* label = out[i]->metadata().get<std::string>("label");
    REQUIRE(label != nullptr);
    CHECK(*label == std::string("packet-") + std::to_string(i));
    REQUIRE(out[i]->payload_count() == 1);
    CHECK(has_pattern(out[i]->payload(0), sizes[i], static_cast<std::uint8_t>(i)));
  }
  // Every payload crossed twice: once to the remote host, once back.
  std::uint64_t total = 0;
  for (const std::size_t size : sizes) {
    total += size;
  }
  CHECK(ipc.snapshot().bytes_copied == 2 * total);
}

TEST_CASE("The session bounds the input bytes in flight") {
  RemoteHost host;
  constexpr std::size_t kPayload = std::size_t{1} << 20U;
  fe::RemoteNodeOptions options = remote_options();
  // forward runs up to 4 activations at once; the session admits two payloads.
  options.max_inflight_bytes = 2 * kPayload + 1024;
  RemotePeer peer(host, options);
  fe::GraphBuilder builder("inflight", peer.registry);
  builder.add_node("forward", "fe.test.forward")
      .add_input("in", {"forward", "in"})
      .add_output("out", {"forward", "out"});
  auto engine = engine_with_workers(8);
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  const fe::BufferPool pool = make_pool("remote_inflight_inputs");
  constexpr std::size_t kCount = 24;
  fe::SingleShotRequest request;
  for (std::size_t i = 0; i < kCount; ++i) {
    fe::Packet packet;
    packet.header().sequence = i;
    REQUIRE(packet.add_payload(pattern(pool, kPayload, static_cast<std::uint8_t>(i))).ok());
    request.inputs["in"].push_back(std::move(packet));
  }
  auto result = (*instance)->run_single_shot(std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  REQUIRE(result->outputs.at("out").size() == kCount);
  for (const fe::PacketRef& packet : result->outputs.at("out")) {
    CHECK(has_pattern(packet->payload(0), kPayload,
                      static_cast<std::uint8_t>(packet->header().sequence)));
  }
  auto info = peer.loader.info(host.endpoint());
  REQUIRE(info.ok());
  INFO("peak " << info->peak_inflight_bytes);
  CHECK(info->peak_inflight_bytes >= kPayload);
  CHECK(info->peak_inflight_bytes <= options.max_inflight_bytes);
  CHECK(info->inflight_bytes == 0);
}

TEST_CASE("A remote call past its call timeout is cancelled and fails the run") {
  RemoteHost host;
  fe::RemoteNodeOptions options = remote_options();
  options.call_timeout_ns = 300'000'000;
  RemotePeer peer(host, options);
  fe::GraphBuilder builder("timeout", peer.registry);
  // Would take 100 s; returns early once the call timeout cancels it.
  builder.add_node("slow", "fe.test.slow", with_config("delay_ms", 100'000))
      .add_input("in", {"slow", "in"})
      .add_output("out", {"slow", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  const auto before = std::chrono::steady_clock::now();
  fe::SingleShotRequest request;
  request.inputs["in"].push_back(fe_test::seq_packet(1));
  const auto result = (*instance)->run_single_shot(std::move(request));
  REQUIRE_FALSE(result.ok());
  INFO(result.status().to_string());
  CHECK(result.status().code() == fe::StatusCode::DeadlineExceeded);
  CHECK(result.status().message().find("call timeout") != std::string::npos);
  CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(8));
  // The remote node returned after the cancel: the session lives on for the next run.
  CHECK(peer.loader.info(host.endpoint())->connected);
}

TEST_CASE("Cancelling a run reaches the remote node") {
  RemoteHost host;
  RemotePeer peer(host);
  fe_test::Observed observed;
  // Each activation would take 100 s unless the remote node sees the cancel.
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(slow_stream(peer.registry, observed, 100'000));
  REQUIRE(instance.ok());
  REQUIRE((*instance)->start(fe_test::stream_options()).ok());
  REQUIRE(fe_test::eventually([&] { return observed.emitted.load() >= 2; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const auto before = std::chrono::steady_clock::now();
  (*instance)->cancel();
  const fe::RunResult result = fe_test::wait_result(**instance);
  CHECK(result.status.code() == fe::StatusCode::Cancelled);
  CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(8));
  CHECK(peer.loader.info(host.endpoint())->connected);
}

TEST_CASE("A killed peer fails the run with a disconnect, without hanging") {
  RemoteHost host;
  RemotePeer peer(host);
  fe_test::Observed observed;
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(slow_stream(peer.registry, observed, 5));
  REQUIRE(instance.ok());
  REQUIRE((*instance)->start(fe_test::stream_options()).ok());
  REQUIRE(fe_test::eventually([&] { return observed.emitted.load() >= 10; }));
  const auto before = std::chrono::steady_clock::now();
  host.child().kill();
  const fe::RunResult result = fe_test::wait_result(**instance);
  INFO(result.status.to_string());
  CHECK(result.status.code() == fe::StatusCode::Unavailable);
  CHECK(result.status.message().find("disconnected") != std::string::npos);
  CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(10));
  auto info = peer.loader.info(host.endpoint());
  REQUIRE(info.ok());
  CHECK_FALSE(info->connected);
  CHECK(info->last_failure.find("disconnected") != std::string::npos);
  // No reconnection: the next run fails with the same reason.
  const fe::Status started = (*instance)->start(fe_test::stream_options());
  const fe::Status again = started.ok() ? fe_test::wait_result(**instance).status : started;
  INFO(again.to_string());
  CHECK(again.code() == fe::StatusCode::Unavailable);
}

#ifndef _WIN32
TEST_CASE("A peer that stops answering misses its heartbeats") {
  RemoteHost host;
  fe::RemoteNodeOptions options = remote_options();
  options.heartbeat_timeout_ns = kSecond;
  RemotePeer peer(host, options);
  fe_test::Observed observed;
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(slow_stream(peer.registry, observed, 5));
  REQUIRE(instance.ok());
  REQUIRE((*instance)->start(fe_test::stream_options()).ok());
  REQUIRE(fe_test::eventually([&] { return observed.emitted.load() >= 5; }));
  // Frozen, not dead: its connections stay open but nothing answers.
  REQUIRE(kill(static_cast<pid_t>(host.pid()), SIGSTOP) == 0);
  const auto before = std::chrono::steady_clock::now();
  const fe::RunResult result = fe_test::wait_result(**instance);
  INFO(result.status.to_string());
  CHECK(result.status.code() == fe::StatusCode::DeadlineExceeded);
  CHECK(result.status.message().find("missed its heartbeats") != std::string::npos);
  CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(10));
  REQUIRE(kill(static_cast<pid_t>(host.pid()), SIGCONT) == 0);
}
#endif

TEST_CASE("A connection that never says Hello does not delay a session") {
  RemoteHost host;
  const std::size_t colon = host.endpoint().rfind(':');
  const auto port = static_cast<std::uint16_t>(std::stoi(host.endpoint().substr(colon + 1)));
  // Silent for longer than the engine's handshake timeout below.
  auto silent = platform::TcpStream::connect("127.0.0.1", port, 5 * kSecond);
  REQUIRE(silent.ok());
  fe::RemoteNodeOptions options = remote_options();
  options.handshake_timeout_ns = 3 * kSecond;
  const auto before = std::chrono::steady_clock::now();
  RemotePeer peer(host, options);
  CHECK(peer.info.connected);
  CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(3));
}

TEST_CASE("Endpoints outside the loopback interface need trusted_network") {
  fe::NodeRegistry registry;
  fe::RemoteNodeLoader loader(registry);
  fe::RemoteNodeOptions options = remote_options();
  options.connect_timeout_ns = 200'000'000;
  for (const char* endpoint : {"192.0.2.1:7000", "[2001:db8::1]:7000", "gpu-host:7000"}) {
    CAPTURE(endpoint);
    const auto refused = loader.connect(endpoint, options);
    CHECK(refused.status().code() == fe::StatusCode::PermissionDenied);
    CHECK(refused.status().message().find("trusted_network") != std::string::npos);
  }
  // Trusted: the loader tries to connect (nothing listens there).
  options.trusted_network = true;
  const auto attempted = loader.connect("192.0.2.1:7000", options);
  CHECK_FALSE(attempted.ok());
  CHECK(attempted.status().code() != fe::StatusCode::PermissionDenied);
  // Loopback forms need nothing; malformed endpoints are refused.
  options.trusted_network = false;
  CHECK(loader.connect("[::1]:1", options).status().code() != fe::StatusCode::PermissionDenied);
  CHECK(loader.connect("localhost:1", options).status().code() != fe::StatusCode::PermissionDenied);
  for (const char* endpoint : {"127.0.0.1", "127.0.0.1:0", "127.0.0.1:65536", "::1:7000", ":7"}) {
    CAPTURE(endpoint);
    CHECK(loader.connect(endpoint, options).status().code() == fe::StatusCode::InvalidArgument);
  }
  CHECK(loader.peers().empty());
  CHECK(registry.type_ids().empty());
}

TEST_CASE("The remote host refuses a non-loopback address without --trusted-network") {
  platform::SpawnOptions spawn;
  spawn.executable = FE_REMOTE_HOST_PATH;
  spawn.args = {"--listen", "0.0.0.0:0", "--plugin", FE_TEST_PLUGIN_PATH};
  auto child = platform::ChildProcess::spawn(spawn);
  REQUIRE(child.ok());
  auto exited = child->wait(30 * kSecond);
  REQUIRE(exited.ok());
  CHECK(exited->code == 2);
}

TEST_CASE("A remote host serves one session at a time and exits cleanly after its sessions") {
  RemoteHost host({"--max-sessions", "2"});
  {
    RemotePeer first(host);
    // A second engine is refused while the first session lasts.
    fe::NodeRegistry registry;
    fe::RemoteNodeLoader other(registry);
    const auto refused = other.connect(host.endpoint(), remote_options());
    CHECK(refused.status().code() == fe::StatusCode::Unavailable);
    CHECK(refused.status().message().find("at most 1 engine session(s) at once") !=
          std::string::npos);
    // Connected twice from one loader: refused before connecting.
    CHECK(first.loader.connect(host.endpoint(), remote_options()).status().code() ==
          fe::StatusCode::AlreadyExists);
    REQUIRE(first.loader.disconnect(host.endpoint()).ok());
    CHECK(first.registry.type_ids().empty());
  }
  // The next session is served once the first ended (the host reaps it within a moment).
  fe_test::CapturingLogSink quiet;
  REQUIRE(fe_test::eventually([&] {
    fe::NodeRegistry probe;
    fe::RemoteNodeLoader loader(probe);
    fe::RemoteNodeOptions options = remote_options();
    options.log_sink = &quiet;
    if (loader.connect(host.endpoint(), options).ok()) {
      return true;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    return false;
  }));
  // That probe was the second session: the host ends after it, with exit code 0 (a
  // sanitizer report would make it fail).
  auto exited = host.child().wait(30 * kSecond);
  INFO(host.errors());
  REQUIRE(exited.ok());
  CHECK(exited->code == 0);
}
