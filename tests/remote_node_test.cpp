// Remote nodes (PRD §15.4, acceptance §24.1 #14): the test plugin's node types served by
// flowengine-remote-host on the loopback interface (FE_REMOTE_HOST_PATH, started per test)
// run in a graph like local ones: payloads round-trip over the control and data connections
// (multi-MiB payloads in chunks), the session bounds the bytes in flight, a call timeout and a
// run cancel reach the remote node, missed heartbeats and a killed peer fail the run without
// hanging, and endpoints outside the loopback interface need trusted_network.
//
// C3: a TCP relay between engine and host (Relay) cuts the connections without killing the
// host. A lost session is resumed (state kept) or replaced by a new one (host restarted),
// reported both ways; a reconnect policy that runs out fails the run. Activations in flight
// are resent only for TransactionalIdempotent node types and counted as lost otherwise. The
// host enforces its limits: bandwidth, concurrent sessions, call time and idle time.
//
// D8: the remote host's plugin reads remote_readable artifacts of the engine by handle over the
// data connection; a killed peer fails such a read with a disconnect.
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

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/codec.h"
#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/hooks.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/plugin/abi.h"
#include "flowengine/status.h"

#include "artifact_read_support.h"
#include "doctest/doctest.h"
#include "engine_support.h"
#include "internal/clock.h"
#include "internal/endpoint.h"
#include "internal/engine_access.h"
#include "internal/packet_codec.h"
#include "platform/process.h"
#include "platform/socket.h"
#include "platform/transport.h"
#include "process_plugin/protocol.h"
#include "remote_support.h"
#include "stream_support.h"
#include "test_support.h"

#ifndef _WIN32
#include <signal.h>
#include <sys/types.h>
#endif

namespace platform = fe::platform;

namespace {

using fe_test::kSecond;
using fe_test::RemoteHost;

// A TCP relay on 127.0.0.1 in front of a remote host: cut() ends every relayed connection
// (both peers see their connection end, neither process dies), cut_engine_side() ends only
// the engine's side of them (the host sees silence), retarget() sends later connections to
// another host.
class Relay {
 public:
  explicit Relay(std::string target) : target_(std::move(target)) {
    auto listener = platform::TcpListener::listen("127.0.0.1", 0, 16);
    REQUIRE(listener.ok());
    listener_ = std::move(listener).value();
    accept_ = std::thread([this] { accept_loop(); });
  }
  Relay(const Relay&) = delete;
  Relay& operator=(const Relay&) = delete;
  Relay(Relay&&) = delete;
  Relay& operator=(Relay&&) = delete;
  ~Relay() {
    stopping_.store(true);
    accept_.join();
    cut();
    const std::scoped_lock lock(mutex_);
    for (std::thread& pump : pumps_) {
      pump.join();
    }
  }

  std::string endpoint() const { return "127.0.0.1:" + std::to_string(listener_.port()); }
  void retarget(std::string target) {
    const std::scoped_lock lock(mutex_);
    target_ = std::move(target);
  }
  // Ends every connection relayed so far.
  void cut() {
    const std::scoped_lock lock(mutex_);
    for (const auto& stream : streams_) {
      stream->shutdown();
    }
  }
  // Ends the engine's side of every connection relayed so far; the host's side stays open
  // (until cut() or the destructor).
  void cut_engine_side() {
    const std::scoped_lock lock(mutex_);
    keep_host_side_.store(true);
    for (const auto& stream : engine_side_) {
      stream->shutdown();
    }
  }

 private:
  void accept_loop() {
    while (!stopping_.load()) {
      auto accepted = listener_.accept(50'000'000);
      if (!accepted.ok()) {
        continue;
      }
      std::string target;
      {
        const std::scoped_lock lock(mutex_);
        target = target_;
      }
      std::string host;
      std::uint16_t port = 0;
      auto upstream = fe::detail::split_endpoint(target, false, host, port).ok()
                          ? platform::TcpStream::connect(host, port, kSecond)
                          : fe::Result<platform::TcpStream>(
                                fe::Status(fe::StatusCode::InvalidArgument, "bad target"));
      if (!upstream.ok()) {
        continue;  // the host is gone: the engine's connection closes
      }
      auto in = std::make_shared<platform::TcpStream>(std::move(accepted).value());
      auto out = std::make_shared<platform::TcpStream>(std::move(upstream).value());
      const std::scoped_lock lock(mutex_);
      streams_.push_back(in);
      streams_.push_back(out);
      engine_side_.push_back(in);
      pumps_.emplace_back([this, in, out] { pump(*in, *out, *in, *out); });
      pumps_.emplace_back([this, in, out] { pump(*out, *in, *in, *out); });
    }
  }

  void pump(const platform::TcpStream& from, const platform::TcpStream& to,
            const platform::TcpStream& engine, const platform::TcpStream& host) const {
    std::vector<char> buffer(std::size_t{64} << 10U);
    for (;;) {
      auto n = from.read_some(buffer.data(), buffer.size(), 100'000'000);
      if (!n.ok() && n.status().code() == fe::StatusCode::DeadlineExceeded) {
        continue;
      }
      if (!n.ok() || *n == 0 || !to.write_all(buffer.data(), *n, 10 * kSecond).ok()) {
        engine.shutdown();
        if (!keep_host_side_.load()) {
          host.shutdown();
        }
        return;
      }
    }
  }

  platform::TcpListener listener_;
  std::atomic<bool> stopping_{false};
  std::atomic<bool> keep_host_side_{false};
  std::thread accept_;
  std::mutex mutex_;
  std::string target_;
  std::vector<std::shared_ptr<platform::TcpStream>> streams_;
  std::vector<std::shared_ptr<platform::TcpStream>> engine_side_;
  std::vector<std::thread> pumps_;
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
      : RemotePeer(host.endpoint(), std::move(options), engine) {
    INFO(host.errors());
  }
  RemotePeer(const std::string& endpoint, fe::RemoteNodeOptions options,
             const fe::Engine* engine = nullptr)
      : loader(registry, engine) {
    auto connected = loader.connect(endpoint, std::move(options));
    INFO(connected.status().to_string());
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

// A session against a host that speaks up to protocol `version`: 8 MiB payloads round-trip
// intact in 128 chunks each way, with chunk checksums from version 6 and without before.
void round_trip_in_chunks(std::uint32_t version) {
  RemoteHost host(
      version == fe::kRemoteProtocolVersion
          ? std::vector<std::string>{}
          : std::vector<std::string>{"--max-protocol-version", std::to_string(version)});
  fe::CopyStats ipc;
  fe::RemoteNodeOptions options = remote_options(&ipc);
  // 64 KiB chunks: the 8 MiB payload crosses in 128 chunks each way.
  options.chunk_bytes = std::size_t{64} << 10U;
  RemotePeer peer(host, options);
  CHECK(peer.info.connected);
  CHECK(peer.info.protocol_version == version);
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
  INFO(host.errors());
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

  // Transport metrics (E5, FR-OBS-006): the payloads crossed the data connection, both ways;
  // every host since version 1 echoes the Ping's call field, so both connections measure round
  // trips whatever version they speak.
  fe::RemotePeerInfo info;
  REQUIRE(fe_test::eventually([&] {
    info = *peer.loader.info(host.endpoint());
    return info.transport.control.rtt.known && info.transport.data.rtt.known;
  }));
  CHECK(info.transport.has_data);
  const fe::TransportChannelMetrics& data = info.transport.data;
  CHECK(data.bytes_sent >= total);
  CHECK(data.bytes_sent < total + (std::size_t{64} << 10U));
  CHECK(data.bytes_received >= total);
  CHECK(data.bytes_received < total + (std::size_t{64} << 10U));
  // Chunk headers (20 bytes per 64 KiB chunk) exist from version 6 only.
  if (version >= 6) {
    CHECK(data.bytes_sent >= total + (128 * 20));
  }
  CHECK(data.serialize_ns > 0);
  CHECK(data.deserialize_ns > 0);
  CHECK(data.rtt.last_ns > 0);
  CHECK(info.transport.control.bytes_sent < data.bytes_sent);
  CHECK(info.transport.control.serialize_ns > 0);
}

}  // namespace

TEST_CASE("A remote node runs end to end and payloads round-trip in chunks") {
  round_trip_in_chunks(fe::kRemoteProtocolVersion);
}

TEST_CASE("An engine of this version runs a remote node on a host of protocol version 5") {
  static_assert(fe::kRemoteProtocolVersion == 8);
  round_trip_in_chunks(5);
}

TEST_CASE("A remote node type's determinism declaration arrives over protocol version 7 only") {
  for (const std::uint32_t version : {fe::kRemoteProtocolVersion, std::uint32_t{6}}) {
    CAPTURE(version);
    RemoteHost host(
        version == fe::kRemoteProtocolVersion
            ? std::vector<std::string>{}
            : std::vector<std::string>{"--max-protocol-version", std::to_string(version)});
    fe::CopyStats ipc;
    RemotePeer peer(host, remote_options(&ipc));
    CHECK(peer.info.protocol_version == version);
    const auto numeric = peer.registry.descriptor("fe.test.numeric");
    REQUIRE(numeric.ok());
    // A host of version 6 cannot send it: the type reads as deterministic.
    const bool carried = version >= 7;
    CHECK((numeric->determinism == fe::Determinism::Numeric) == carried);
    CHECK(numeric->tolerance.abs == (carried ? 1e-3 : 0.0));
    CHECK(numeric->tolerance.rel == (carried ? 1e-6 : 0.0));
    const auto forward = peer.registry.descriptor("fe.test.forward");
    REQUIRE(forward.ok());
    CHECK(forward->determinism == fe::Determinism::Deterministic);
  }
}

// An engine of protocol `version` opens both connections of a session by hand, and sends each
// a call with payloads (no such node instance): the host must read the payloads as that
// version lays them out and answer.
TEST_CASE(
    "A remote host serves engines of older protocol versions, with and without chunk headers") {
  namespace pp = fe::process_plugin;
  for (const std::uint32_t version :
       {pp::kSessionFieldsVersion, pp::kChunkChecksumVersion - 1, pp::kChunkChecksumVersion}) {
    CAPTURE(version);
    RemoteHost host;
    const std::string endpoint = host.endpoint();
    const auto port =
        static_cast<std::uint16_t>(std::stoi(endpoint.substr(endpoint.rfind(':') + 1)));
    const fe::BufferPool pool = make_pool("remote_raw_engine");
    pp::FrameLimits limits;
    limits.max_head = std::size_t{1} << 20U;
    limits.max_payload = std::uint64_t{64} << 20U;
    const auto connect = [&](pp::ChannelRole role, std::uint64_t session, pp::HelloReply& reply) {
      auto stream = platform::TcpStream::connect("127.0.0.1", port, 5 * kSecond);
      REQUIRE(stream.ok());
      auto channel = std::make_unique<pp::Channel>(
          std::make_unique<platform::TcpTransport>(std::move(stream).value()),
          std::size_t{1} << 16U, nullptr);
      pp::Hello hello;
      hello.min_version = pp::kSessionFieldsVersion;
      hello.max_version = version;
      hello.max_message_bytes = std::uint64_t{64} << 20U;
      hello.chunk_bytes = std::uint64_t{1} << 16U;
      hello.emit_window = std::uint64_t{1} << 20U;
      hello.transport = platform::TransportKind::Tcp;
      hello.channel = role;
      hello.session = session;
      pp::Outgoing message;
      message.type = pp::MessageType::Hello;
      pp::put_hello(message.head, hello);
      REQUIRE(channel->send(message).ok());
      auto answer = channel->receive(limits, pool);
      REQUIRE(answer.ok());
      fe::detail::ByteReader in = answer->reader();
      REQUIRE(pp::get_hello_reply(in, reply));
      INFO(reply.status.to_string());
      REQUIRE(reply.status.ok());
      CHECK(reply.version == version);
      channel->set_chunk_checksums(reply.version >= pp::kChunkChecksumVersion);
      return channel;
    };
    pp::HelloReply control_reply;
    pp::HelloReply data_reply;
    const auto control = connect(pp::ChannelRole::Control, 0, control_reply);
    const auto data = connect(pp::ChannelRole::Data, control_reply.session, data_reply);
    for (pp::Channel* channel : {control.get(), data.get()}) {
      pp::Outgoing request;
      request.type = pp::MessageType::Request;
      request.call = 5;
      request.head.put(static_cast<std::uint16_t>(pp::CallKind::Process));
      request.head.put(std::uint64_t{99});
      request.payloads = {pattern(pool, (std::size_t{1} << 16U) + 1000, 4), pattern(pool, 0, 5),
                          pattern(pool, 9, 6)};
      REQUIRE(channel->send(request).ok());
      auto refused = channel->receive(limits, pool);
      REQUIRE(refused.ok());
      CHECK(refused->type == pp::MessageType::Reply);
      CHECK(refused->call == 5);
      fe::Status status;
      fe::detail::ByteReader in = refused->reader();
      REQUIRE(pp::get_status(in, status));
      CHECK(status.code() == fe::StatusCode::NotFound);
    }
    // The session stays up: a host that misread the payloads would have ended it.
    CHECK(host.child().wait(0).status().code() == fe::StatusCode::DeadlineExceeded);
  }
}

TEST_CASE("The remote host refuses a --max-protocol-version below the session fields") {
  // Below the session fields (version 3) a host cannot serve a session at all: the option
  // is bounded and the host refuses to start.
  platform::SpawnOptions spawn;
  spawn.executable = FE_REMOTE_HOST_PATH;
  spawn.args = {
      "--listen", "127.0.0.1:0", "--plugin", FE_TEST_PLUGIN_PATH, "--max-protocol-version", "2"};
  auto child = platform::ChildProcess::spawn(spawn);
  REQUIRE(child.ok());
  auto exited = child->wait(30 * kSecond);
  REQUIRE(exited.ok());
  CHECK(exited->code == 2);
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

TEST_CASE("The remote host refuses a plugin node type with a GpuDevice port, naming the port") {
  platform::SpawnOptions spawn;
  spawn.executable = FE_REMOTE_HOST_PATH;
  spawn.args = {"--listen", "127.0.0.1:0", "--plugin", FE_BAD_GPU_PORT_PATH};
  auto child = platform::ChildProcess::spawn(spawn);
  REQUIRE(child.ok());
  auto exited = child->wait(30 * kSecond);
  REQUIRE(exited.ok());
  CHECK(exited->code == 2);
  std::string errors;
  char buffer[512];
  for (auto n = child->stderr_pipe().read_some(buffer, sizeof(buffer)); n.ok() && *n > 0;
       n = child->stderr_pipe().read_some(buffer, sizeof(buffer))) {
    errors.append(buffer, *n);
  }
  INFO(errors);
  CHECK(errors.find("node type 'fe.bad.gpu_port' port 'out' is in memory domain GpuDevice: "
                    "GpuDevice payloads cannot cross the plugin, process or remote boundary") !=
        std::string::npos);
}

TEST_CASE("A remote host serves one session at a time and exits cleanly after its sessions") {
  // No resume window: the probe disconnects right after connecting, and a data-channel EOF
  // arriving before Shutdown must not leave the host waiting 30 s for a resume.
  RemoteHost host({"--max-sessions", "2", "--resume-window-ms", "0"});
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

// ---- C3: reconnection, resend semantics, limits ----

namespace {

// Quick reconnection for tests: three attempts within 3 s.
fe::RemoteNodeOptions reconnect_options(fe::LogSink* log = nullptr) {
  fe::RemoteNodeOptions options = remote_options();
  options.heartbeat_timeout_ns = 2 * kSecond;
  options.reconnect.max_attempts = 3;
  options.reconnect.backoff_ns = 100'000'000;
  options.reconnect.max_backoff_ns = 400'000'000;
  options.reconnect.deadline_ns = 3 * kSecond;
  options.log_sink = log;
  return options;
}

// "in" -> counter -> "out": the counter's count lives in the remote node instance.
fe::GraphRevision counter_graph(fe::NodeRegistry& registry) {
  fe::GraphBuilder builder("count", registry);
  builder.add_node("counter", "fe.test.counter")
      .add_input("in", {"counter", "in"})
      .add_output("out", {"counter", "out"});
  return fe_test::build(builder);
}

// "in" -> <type> -> "out".
fe::GraphRevision single(fe::NodeRegistry& registry, const char* type, fe::NodeOptions options) {
  fe::GraphBuilder builder("single", registry);
  builder.add_node("node", type, std::move(options))
      .add_input("in", {"node", "in"})
      .add_output("out", {"node", "out"});
  return fe_test::build(builder);
}

// Runs `count` packets through the counter graph; the counts it reports.
std::vector<std::int64_t> count_run(fe::GraphInstance& instance, std::uint64_t count) {
  fe::SingleShotRequest request;
  for (std::uint64_t i = 0; i < count; ++i) {
    request.inputs["in"].push_back(fe_test::seq_packet(i + 1));
  }
  auto result = instance.run_single_shot(std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  std::vector<std::int64_t> counts;
  for (const fe::PacketRef& packet : result->outputs.at("out")) {
    const auto* value = packet->metadata().get<std::int64_t>("count");
    REQUIRE(value != nullptr);
    counts.push_back(*value);
  }
  std::sort(counts.begin(), counts.end());
  return counts;
}

std::vector<fe::Event> plugin_events(fe::EventSubscription& events) {
  std::vector<fe::Event> out;
  for (;;) {
    auto event = events.poll(0);
    if (!event.ok()) {
      return out;
    }
    if (event->kind == fe::EventKind::PluginProcess) {
      out.push_back(std::move(event).value());
    }
  }
}

bool any_message(const std::vector<fe::Event>& events, const std::string& text) {
  return std::any_of(events.begin(), events.end(), [&](const fe::Event& event) {
    return event.message.find(text) != std::string::npos;
  });
}

// The host's stderr reaches RemoteHost::errors() through a pipe and a drain thread, so a line
// the host wrote just before closing a connection (or just after answering) can arrive after
// the engine already saw the result: wait for it.
bool host_said(const RemoteHost& host, const std::string& text) {
  return fe_test::eventually([&] { return host.errors().find(text) != std::string::npos; });
}

bool has_limit(const std::vector<std::string>& limits, const std::string& text) {
  return std::any_of(limits.begin(), limits.end(),
                     [&](const std::string& line) { return line.find(text) != std::string::npos; });
}

// Runs a single-shot run on its own thread, so that the test can cut the connections while
// an activation is in flight.
class Background {
 public:
  Background(fe::GraphInstance& instance, std::uint64_t packets) {
    thread_ = std::thread([this, &instance, packets] {
      fe::SingleShotRequest request;
      for (std::uint64_t i = 0; i < packets; ++i) {
        request.inputs["in"].push_back(fe_test::seq_packet(i + 1));
      }
      result_ = instance.run_single_shot(std::move(request));
    });
  }
  Background(const Background&) = delete;
  Background& operator=(const Background&) = delete;
  Background(Background&&) = delete;
  Background& operator=(Background&&) = delete;
  ~Background() {
    if (thread_.joinable()) {
      thread_.join();
    }
  }
  fe::Result<fe::SingleShotResult>& result() {
    thread_.join();
    return result_;
  }

 private:
  std::thread thread_;
  fe::Result<fe::SingleShotResult> result_{fe::Status(fe::StatusCode::Unknown, "not run")};
};

}  // namespace

TEST_CASE("A lost connection is reconnected and the same session resumed") {
  RemoteHost host;
  Relay relay(host.endpoint());
  fe_test::CapturingLogSink log;
  auto engine = fe_test::make_engine();
  fe::SubscribeOptions subscribe;
  subscribe.kinds = fe::event_kind_bit(fe::EventKind::PluginProcess);
  auto events = engine->subscribe(subscribe);
  REQUIRE(events.ok());
  RemotePeer peer(relay.endpoint(), reconnect_options(&log), engine.get());
  auto instance = engine->instantiate(counter_graph(peer.registry));
  REQUIRE(instance.ok());
  CHECK(count_run(**instance, 3) == std::vector<std::int64_t>{1, 2, 3});

  // Neither side dies: the host keeps the session for its resume window.
  relay.cut();
  REQUIRE(fe_test::eventually([&] { return !peer.loader.info(relay.endpoint())->connected; }));
  // The counter's state lives on in the resumed session.
  CHECK(count_run(**instance, 2) == std::vector<std::int64_t>{4, 5});
  const auto info = peer.loader.info(relay.endpoint());
  REQUIRE(info.ok());
  CHECK(info->connected);
  CHECK(info->reconnects == 1);
  CHECK(info->sessions_resumed == 1);
  CHECK(info->sessions_new == 0);
  CHECK(info->last_reconnect == "resumed");
  CHECK(any_message(plugin_events(**events), "resumed its session"));
  CHECK(host_said(host, "the engine resumed the session"));
}

TEST_CASE("A restarted host gives a new session, reported as such") {
  auto first = std::make_unique<RemoteHost>();
  Relay relay(first->endpoint());
  fe_test::CapturingLogSink log;
  RemotePeer peer(relay.endpoint(), reconnect_options(&log));
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(counter_graph(peer.registry));
  REQUIRE(instance.ok());
  CHECK(count_run(**instance, 3) == std::vector<std::int64_t>{1, 2, 3});

  // The host goes away with its sessions; another one takes its place.
  first.reset();
  RemoteHost second;
  relay.retarget(second.endpoint());
  REQUIRE(fe_test::eventually([&] { return !peer.loader.info(relay.endpoint())->connected; }));
  // The node instance is created again on the new session: its count starts over.
  CHECK(count_run(**instance, 2) == std::vector<std::int64_t>{1, 2});
  const auto info = peer.loader.info(relay.endpoint());
  REQUIRE(info.ok());
  CHECK(info->sessions_new == 1);
  CHECK(info->sessions_resumed == 0);
  CHECK(info->last_reconnect == "new");
  CHECK(info->pid == second.pid());
  bool reported = false;
  for (const std::string& line : log.messages()) {
    reported = reported || line.find("reconnected with a new session") != std::string::npos;
  }
  CHECK(reported);
}

TEST_CASE("A reconnect policy that runs out fails the run; the next run tries again") {
  auto host = std::make_unique<RemoteHost>();
  Relay relay(host->endpoint());
  fe_test::CapturingLogSink log;
  fe::RemoteNodeOptions options = reconnect_options(&log);
  options.reconnect.max_attempts = 2;
  const std::string endpoint = relay.endpoint();
  RemotePeer peer(endpoint, options);
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(counter_graph(peer.registry));
  REQUIRE(instance.ok());
  CHECK(count_run(**instance, 1) == std::vector<std::int64_t>{1});
  host.reset();
  REQUIRE(fe_test::eventually([&] { return !peer.loader.info(endpoint)->connected; }));
  const auto before = std::chrono::steady_clock::now();
  fe::SingleShotRequest request;
  request.inputs["in"].push_back(fe_test::seq_packet(1));
  const auto result = (*instance)->run_single_shot(std::move(request));
  REQUIRE_FALSE(result.ok());
  INFO(result.status().to_string());
  CHECK(result.status().code() == fe::StatusCode::Unavailable);
  CHECK(result.status().message().find("did not come back: 2 reconnection attempt(s)") !=
        std::string::npos);
  CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(10));
  const auto info = peer.loader.info(endpoint);
  REQUIRE(info.ok());
  CHECK(info->reconnects_failed == 1);
  CHECK(info->last_reconnect == "failed");
  // A host is back: the next run reconnects (a new session).
  RemoteHost back;
  relay.retarget(back.endpoint());
  CHECK(count_run(**instance, 1) == std::vector<std::int64_t>{1});
  CHECK(peer.loader.info(endpoint)->last_reconnect == "new");
}

// Whichever end sees the loss first: the host (it ended the session before the engine came
// back) or the engine, whose reconnection reaches the host while the session it presents has
// not seen its connections end (only the engine's side was cut).
TEST_CASE("A session that cannot be resumed is replaced by a new one at the first attempt") {
  for (const bool engine_side_only : {false, true}) {
    CAPTURE(engine_side_only);
    RemoteHost host({"--resume-window-ms", "0"});
    Relay relay(host.endpoint());
    fe::RemoteNodeOptions options = reconnect_options();
    options.reconnect.max_attempts = 1;
    RemotePeer peer(relay.endpoint(), options);
    auto engine = fe_test::make_engine();
    auto instance = engine->instantiate(counter_graph(peer.registry));
    REQUIRE(instance.ok());
    CHECK(count_run(**instance, 2) == std::vector<std::int64_t>{1, 2});
    if (engine_side_only) {
      relay.cut_engine_side();
    } else {
      relay.cut();
    }
    REQUIRE(fe_test::eventually([&] { return !peer.loader.info(relay.endpoint())->connected; }));
    CHECK(count_run(**instance, 1) == std::vector<std::int64_t>{1});
    CHECK(peer.loader.info(relay.endpoint())->last_reconnect == "new");
  }
}

TEST_CASE("An activation in flight is not resent unless its node type is idempotent") {
  RemoteHost host;
  Relay relay(host.endpoint());

  SUBCASE("not idempotent: lost and reported, the run fails (FailRun)") {
    RemotePeer peer(relay.endpoint(), reconnect_options());
    auto engine = fe_test::make_engine();
    auto instance =
        engine->instantiate(single(peer.registry, "fe.test.slow", with_config("delay_ms", 3000)));
    REQUIRE(instance.ok());
    Background run(**instance, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    relay.cut();
    auto& result = run.result();
    REQUIRE_FALSE(result.ok());
    INFO(result.status().to_string());
    CHECK(result.status().code() == fe::StatusCode::Unavailable);
    CHECK(result.status().message().find("disconnected") != std::string::npos);
    CHECK(result.status().message().find("does not declare TransactionalIdempotent") !=
          std::string::npos);
    CHECK(result.status().message().find("lost with 1 input packet(s)") != std::string::npos);
    const auto info = peer.loader.info(relay.endpoint());
    CHECK(info->activations_lost == 1);
    CHECK(info->packets_lost == 1);
    CHECK(info->activations_resent == 0);
  }

  SUBCASE("not idempotent, Continue: lost and counted, the run goes on without its output") {
    fe::RemoteNodeOptions options = reconnect_options();
    options.on_failure = fe::RemoteFailurePolicy::Continue;
    RemotePeer peer(relay.endpoint(), options);
    auto engine = fe_test::make_engine();
    auto instance =
        engine->instantiate(single(peer.registry, "fe.test.slow", with_config("delay_ms", 3000)));
    REQUIRE(instance.ok());
    Background run(**instance, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    relay.cut();
    auto& result = run.result();
    INFO(result.status().to_string());
    REQUIRE(result.ok());
    CHECK(result->outputs["out"].empty());
    const auto info = peer.loader.info(relay.endpoint());
    CHECK(info->activations_lost == 1);
    CHECK(info->packets_lost == 1);
  }

  SUBCASE("idempotent: resent on the resumed session, every output delivered once") {
    RemotePeer peer(relay.endpoint(), reconnect_options());
    auto engine = fe_test::make_engine();
    auto instance = engine->instantiate(
        single(peer.registry, "fe.test.slow-idempotent", with_config("delay_ms", 3000)));
    REQUIRE(instance.ok());
    Background run(**instance, 1);
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    relay.cut();
    auto& result = run.result();
    INFO(result.status().to_string());
    REQUIRE(result.ok());
    REQUIRE(result->outputs["out"].size() == 1);
    CHECK(result->outputs["out"][0]->header().sequence == 1);
    const auto info = peer.loader.info(relay.endpoint());
    CHECK(info->activations_resent == 1);
    CHECK(info->activations_lost == 0);
    CHECK(info->last_reconnect == "resumed");
  }
}

TEST_CASE("The remote host enforces its session bandwidth limit") {
  constexpr std::uint64_t kRate = std::uint64_t{4} << 20U;
  RemoteHost host({"--max-bandwidth", std::to_string(kRate)});
  RemotePeer peer(host);
  CHECK(has_limit(peer.info.limits_applied,
                  "bandwidth: " + std::to_string(kRate) + " bytes/s each way (per session)"));
  CHECK(has_limit(peer.info.limits_applied, "sessions: at most 1 at once (per host)"));
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(single(peer.registry, "fe.test.forward", {}));
  REQUIRE(instance.ok());
  const fe::BufferPool pool = make_pool("remote_bandwidth_inputs");
  constexpr std::size_t kPayload = std::size_t{1} << 20U;
  constexpr std::size_t kCount = 12;
  fe::SingleShotRequest request;
  for (std::size_t i = 0; i < kCount; ++i) {
    fe::Packet packet;
    packet.header().sequence = i;
    REQUIRE(packet.add_payload(pattern(pool, kPayload, static_cast<std::uint8_t>(i))).ok());
    request.inputs["in"].push_back(std::move(packet));
  }
  const auto before = std::chrono::steady_clock::now();
  auto result = (*instance)->run_single_shot(std::move(request));
  const auto took = std::chrono::steady_clock::now() - before;
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  CHECK(result->outputs.at("out").size() == kCount);
  // 12 MiB each way at 4 MiB/s, less one bucket of 1 MiB: at least 2.75 s.
  CHECK(took >= std::chrono::milliseconds(2500));
}

TEST_CASE("The engine paces a peer to its own bandwidth limit") {
  RemoteHost host;
  fe::RemoteNodeOptions options = remote_options();
  options.max_bandwidth_bytes_per_s = std::uint64_t{8} << 20U;
  RemotePeer peer(host, options);
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(single(peer.registry, "fe.test.forward", {}));
  REQUIRE(instance.ok());
  const fe::BufferPool pool = make_pool("remote_pace_inputs");
  fe::SingleShotRequest request;
  for (std::size_t i = 0; i < 10; ++i) {
    fe::Packet packet;
    packet.header().sequence = i;
    REQUIRE(packet.add_payload(pattern(pool, std::size_t{1} << 20U, 1)).ok());
    request.inputs["in"].push_back(std::move(packet));
  }
  const auto before = std::chrono::steady_clock::now();
  REQUIRE((*instance)->run_single_shot(std::move(request)).ok());
  // 10 MiB at 8 MiB/s, less a bucket of 2 MiB: at least 1 s.
  CHECK(std::chrono::steady_clock::now() - before >= std::chrono::milliseconds(900));
}

TEST_CASE("The remote host serves at most --max-concurrent-sessions engines at once") {
  RemoteHost host({"--max-concurrent-sessions", "2"});
  RemotePeer first(host);
  RemotePeer second(host);
  CHECK(first.info.connected);
  CHECK(second.info.connected);
  CHECK(has_limit(first.info.limits_applied, "sessions: at most 2 at once (per host)"));
  fe::NodeRegistry registry;
  fe::RemoteNodeLoader third(registry);
  const auto refused = third.connect(host.endpoint(), remote_options());
  INFO(refused.status().to_string());
  CHECK(refused.status().code() == fe::StatusCode::Unavailable);
  CHECK(refused.status().message().find("at most 2 engine session(s) at once") !=
        std::string::npos);
  // Both sessions serve their engines independently.
  for (RemotePeer* peer : {&first, &second}) {
    auto engine = fe_test::make_engine();
    auto instance = engine->instantiate(counter_graph(peer->registry));
    REQUIRE(instance.ok());
    CHECK(count_run(**instance, 2) == std::vector<std::int64_t>{1, 2});
  }
}

TEST_CASE("The remote host limits the time of an activation and of an idle session") {
  SUBCASE("call time") {
    RemoteHost host({"--max-call-ms", "300"});
    RemotePeer peer(host);
    CHECK(has_limit(peer.info.limits_applied, "call time: 300 ms per activation (per session)"));
    auto engine = fe_test::make_engine();
    auto instance = engine->instantiate(
        single(peer.registry, "fe.test.slow", with_config("delay_ms", 100'000)));
    REQUIRE(instance.ok());
    const auto before = std::chrono::steady_clock::now();
    fe::SingleShotRequest request;
    request.inputs["in"].push_back(fe_test::seq_packet(1));
    const auto result = (*instance)->run_single_shot(std::move(request));
    REQUIRE_FALSE(result.ok());
    INFO(result.status().to_string());
    CHECK(result.status().code() == fe::StatusCode::DeadlineExceeded);
    CHECK(result.status().message().find("call time limit of 300 ms") != std::string::npos);
    CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(8));
    CHECK(peer.loader.info(host.endpoint())->connected);
  }
  SUBCASE("idle") {
    RemoteHost host({"--idle-timeout-ms", "300"});
    fe_test::CapturingLogSink log;
    RemotePeer peer(host.endpoint(), reconnect_options(&log));
    CHECK(has_limit(peer.info.limits_applied, "idle: 300 ms without calls"));
    // The host ends the idle session; the engine's next call gets a new one.
    REQUIRE(fe_test::eventually([&] { return !peer.loader.info(host.endpoint())->connected; }));
    CHECK(host_said(host, "idle limit"));
    auto engine = fe_test::make_engine();
    auto instance = engine->instantiate(counter_graph(peer.registry));
    REQUIRE(instance.ok());
    CHECK(count_run(**instance, 1) == std::vector<std::int64_t>{1});
    CHECK(peer.loader.info(host.endpoint())->last_reconnect == "new");
  }
}

// An engine slow to open its data connection (a loaded machine) is still in the handshake,
// which the attach timeout bounds: the session's idle time counts from the data connection.
TEST_CASE("A remote session's idle time starts when its data connection is open") {
  namespace pp = fe::process_plugin;
  RemoteHost host({"--idle-timeout-ms", "300"});
  const std::string endpoint = host.endpoint();
  const auto port = static_cast<std::uint16_t>(std::stoi(endpoint.substr(endpoint.rfind(':') + 1)));
  const fe::BufferPool pool = make_pool("remote_slow_attach");
  pp::FrameLimits limits;
  limits.max_head = std::size_t{1} << 20U;
  const auto connect = [&](pp::ChannelRole role, std::uint64_t session, pp::HelloReply& reply) {
    auto stream = platform::TcpStream::connect("127.0.0.1", port, 5 * kSecond);
    REQUIRE(stream.ok());
    auto channel = std::make_unique<pp::Channel>(
        std::make_unique<platform::TcpTransport>(std::move(stream).value()), std::size_t{1} << 16U,
        nullptr);
    pp::Hello hello;
    hello.min_version = pp::kSessionFieldsVersion;
    hello.max_message_bytes = std::uint64_t{1} << 20U;
    hello.chunk_bytes = std::uint64_t{1} << 16U;
    hello.emit_window = std::uint64_t{1} << 20U;
    hello.transport = platform::TransportKind::Tcp;
    hello.channel = role;
    hello.session = session;
    pp::Outgoing message;
    message.type = pp::MessageType::Hello;
    pp::put_hello(message.head, hello);
    REQUIRE(channel->send(message).ok());
    auto answer = channel->receive(limits, pool);
    REQUIRE(answer.ok());
    fe::detail::ByteReader in = answer->reader();
    REQUIRE(pp::get_hello_reply(in, reply));
    return channel;
  };
  pp::HelloReply control_reply;
  const auto control = connect(pp::ChannelRole::Control, 0, control_reply);
  REQUIRE(control_reply.status.ok());
  // Twice the idle limit before the data connection.
  std::this_thread::sleep_for(std::chrono::milliseconds(600));
  pp::HelloReply data_reply;
  const auto data = connect(pp::ChannelRole::Data, control_reply.session, data_reply);
  INFO(data_reply.status.to_string());
  INFO(host.errors());
  CHECK(data_reply.status.ok());
  // Idle from there on: the host ends the session.
  CHECK(host_said(host, "idle limit"));
}

TEST_CASE("A remote host reads remote_readable artifacts by handle; others are refused") {
  RemoteHost host;
  fe_test::ScratchDir dir;
  auto engine = fe_test::make_engine(fe_test::artifact_engine(dir));
  fe_test::ArtifactSource source;
  fe::ArtifactPolicy policy;
  policy.remote_readable = true;
  policy.shareable_across_runs = true;
  const std::string content = fe_test::artifact_content((std::size_t{3} << 20U) / 2);
  const auto readable = source.publish(*engine, content, policy);
  policy.remote_readable = false;
  const auto hidden = source.publish(*engine, "not for remote hosts", policy);
  fe::RemoteNodeOptions options = remote_options();
  options.chunk_bytes = std::size_t{64} << 10U;
  RemotePeer peer(host, options, engine.get());
  CHECK(std::find(peer.info.capabilities.begin(), peer.info.capabilities.end(), "artifact-read") !=
        peer.info.capabilities.end());
  const fe::ArtifactCatalog catalog = engine->artifacts();

  const fe_test::ArtifactRead read = fe_test::read_artifact(
      peer.registry, *engine, catalog.handle(readable.file.info().id), 200'000);
  INFO(read.status.to_string());
  INFO(host.errors());
  REQUIRE(read.status.ok());
  INFO(read.message);
  CHECK(read.code == FE_STATUS_OK);
  CHECK(read.content == content);
  CHECK(read.sha256 == readable.file.info().sha256);

  const fe_test::ArtifactRead refused =
      fe_test::read_artifact(peer.registry, *engine, catalog.handle(hidden.file.info().id));
  REQUIRE(refused.status.ok());
  CHECK(refused.code == FE_STATUS_PERMISSION_DENIED);
  CHECK(refused.message.find("remote_readable") != std::string::npos);
  CHECK(refused.message.find(dir.path()) == std::string::npos);
}

TEST_CASE("A peer killed in the middle of an artifact read fails the run with a disconnect") {
  RemoteHost host;
  fe_test::ScratchDir dir;
  fe_test::CapturingLogSink logs;
  fe::EngineOptions engine_options = fe_test::artifact_engine(dir);
  engine_options.hooks.log_sink = &logs;
  auto engine = fe_test::make_engine(engine_options);
  fe_test::ArtifactSource source;
  fe::ArtifactPolicy policy;
  policy.remote_readable = true;
  policy.shareable_across_runs = true;
  const auto published =
      source.publish(*engine, fe_test::artifact_content(std::size_t{1} << 20U), policy);
  RemotePeer peer(host, remote_options(), engine.get());
  std::atomic<bool> done{false};
  std::thread killer([&] {
    while (!done.load()) {
      const std::vector<std::string> lines = logs.messages();
      if (std::any_of(lines.begin(), lines.end(),
                      [](const std::string& line) { return line.rfind("read ", 0) == 0; })) {
        host.child().kill();
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  });
  const auto started = std::chrono::steady_clock::now();
  const fe_test::ArtifactRead read = fe_test::read_artifact(
      peer.registry, *engine, engine->artifacts().handle(published.file.info().id), 4096, 20);
  done.store(true);
  killer.join();
  INFO(read.status.to_string());
  CHECK(read.status.code() == fe::StatusCode::Unavailable);
  CHECK(read.status.message().find("disconnected") != std::string::npos);
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(20));
}

// E10 (FR-DATA-032): payloads of a data type bound to fe.lz cross the data connection encoded,
// both ways, from protocol version 8; a host of version 7 shares no codec, and they cross as
// they always did.
TEST_CASE("Payloads of a bound data type cross a remote session compressed from version 8") {
  for (const std::uint32_t version : {fe::kRemoteProtocolVersion, std::uint32_t{7}}) {
    CAPTURE(version);
    RemoteHost host(
        version == fe::kRemoteProtocolVersion
            ? std::vector<std::string>{}
            : std::vector<std::string>{"--max-protocol-version", std::to_string(version)});
    fe::NodeRegistry registry;
    REQUIRE(registry.codecs().bind(7, fe::kLzCodecName).ok());
    fe::RemoteNodeLoader loader(registry);
    fe::CopyStats ipc;
    auto connected = loader.connect(host.endpoint(), remote_options(&ipc));
    INFO(connected.status().to_string());
    INFO(host.errors());
    REQUIRE(connected.ok());
    CHECK(connected->protocol_version == version);
    const bool coded = version >= 8;
    CHECK(connected->codecs ==
          (coded ? std::vector<std::string>{"fe.lz/1"} : std::vector<std::string>{}));

    fe::GraphBuilder builder("coded", registry);
    builder.add_node("forward", "fe.test.forward")
        .add_input("in", {"forward", "in"})
        .add_output("out", {"forward", "out"});
    auto engine = fe_test::make_engine();
    auto instance = engine->instantiate(fe_test::build(builder));
    REQUIRE(instance.ok());
    const fe::BufferPool pool = make_pool("remote_codec_inputs");
    // Schema 7 (bound): 2 MiB of a repeating pattern; schema 9 (not bound): 64 KiB.
    const std::size_t big = std::size_t{2} << 20U;
    const std::size_t small = std::size_t{64} << 10U;
    fe::SingleShotRequest request;
    for (const auto& [schema, size] : {std::pair{7U, big}, std::pair{9U, small}}) {
      fe::Packet packet;
      packet.header().sequence = schema;
      packet.header().schema_id = schema;
      REQUIRE(packet.add_payload(pattern(pool, size, static_cast<std::uint8_t>(schema))).ok());
      request.inputs["in"].push_back(std::move(packet));
    }
    auto result = (*instance)->run_single_shot(std::move(request));
    INFO(result.status().to_string());
    REQUIRE(result.ok());
    const auto& out = result->outputs.at("out");
    REQUIRE(out.size() == 2);
    for (const fe::PacketRef& packet : out) {
      const std::uint32_t schema = packet->header().schema_id;
      REQUIRE(packet->payload_count() == 1);
      CHECK(has_pattern(packet->payload(0), schema == 7 ? big : small,
                        static_cast<std::uint8_t>(schema)));
    }
    // What crossed the data connection, each way: the bound payload compressed (a pattern
    // that repeats every 256 bytes shrinks below a tenth), the other one as it is.
    fe::RemotePeerInfo info;
    REQUIRE(fe_test::eventually([&] {
      info = *loader.info(host.endpoint());
      return info.transport.data.bytes_received > small;
    }));
    const fe::TransportChannelMetrics& data = info.transport.data;
    if (coded) {
      CHECK(data.bytes_sent < small + (big / 10));
      CHECK(data.bytes_received < small + (big / 10));
    } else {
      CHECK(data.bytes_sent >= small + big);
      CHECK(data.bytes_received >= small + big);
    }
  }
}
