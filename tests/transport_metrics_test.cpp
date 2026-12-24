// Transport metrics (E5, FR-OBS-006): round-trip time from the heartbeats, measured bandwidth,
// bytes, frames and serialization time of the connection to a plugin host. The counters and a
// Channel are tested on synthetic time and captured bytes (no process); the rest runs the test
// plugin in a plugin host and in fake hosts (tests/plugins/bad_host.cpp), whose Pongs do not
// echo the Ping's call field the way every real host does.
#include "flowengine/transport_metrics.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/hooks.h"
#include "flowengine/packet.h"
#include "flowengine/process_plugin.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "internal/clock.h"
#include "internal/engine_access.h"
#include "platform/transport.h"
#include "process_plugin/protocol.h"
#include "process_plugin/transport_stats.h"
#include "process_support.h"
#include "test_support.h"

#ifdef _WIN32
#include <stdlib.h>
#else
#include <signal.h>
#include <sys/types.h>
#endif

namespace pp = fe::process_plugin;
namespace platform = fe::platform;

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::int64_t kMilli = 1'000'000;

// Keeps every byte written; nothing can be read.
class RecordingTransport final : public platform::Transport {
 public:
  platform::TransportKind kind() const noexcept override {
    return platform::TransportKind::UnixSocket;
  }
  fe::Status write_all(const void* data, std::size_t size) const override {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    written_.insert(written_.end(), bytes, bytes + size);
    return {};
  }
  fe::Status read_exact(void*, std::size_t) const override {
    return {fe::StatusCode::Unavailable, "recording only"};
  }
  void shutdown() noexcept override {}
  const std::vector<std::uint8_t>& written() const noexcept { return written_; }

 private:
  mutable std::vector<std::uint8_t> written_;
};

// Serves a byte string; reading past its end is the end of the stream.
class ReplayTransport final : public platform::Transport {
 public:
  explicit ReplayTransport(std::vector<std::uint8_t> bytes) : bytes_(std::move(bytes)) {}
  platform::TransportKind kind() const noexcept override {
    return platform::TransportKind::UnixSocket;
  }
  fe::Status write_all(const void*, std::size_t) const override {
    return {fe::StatusCode::Unavailable, "replay only"};
  }
  fe::Status read_exact(void* data, std::size_t size) const override {
    if (bytes_.size() - at_ < size) {
      return {fe::StatusCode::Unavailable, "end of stream"};
    }
    std::memcpy(data, bytes_.data() + at_, size);
    at_ += size;
    return {};
  }
  void shutdown() noexcept override {}

 private:
  std::vector<std::uint8_t> bytes_;
  mutable std::size_t at_ = 0;
};

fe::BufferPool make_receive_pool() {
  auto pool = fe::detail::restore_pool("transport_metrics_test", fe::RuntimeHooks{});
  REQUIRE(pool.ok());
  return std::move(pool).value();
}

pp::FrameLimits limits() {
  pp::FrameLimits out;
  out.max_head = std::size_t{1} << 20U;
  out.max_payload = std::uint64_t{64} << 20U;
  return out;
}

// Selects the misbehaviour of the fake plugin host (tests/plugins/bad_host.cpp).
void bad_host_mode(const char* mode) {
#ifdef _WIN32
  _putenv_s("FE_BAD_HOST_MODE", mode);
#else
  setenv("FE_BAD_HOST_MODE", mode, 1);  // NOLINT(concurrency-mt-unsafe): tests are serial.
#endif
}

// The graph in -> `type` -> out on a registry with a plugin, and `payload` bytes sent through
// it once; the status of that, and the node metrics of the instance afterwards.
fe::Status try_forward(fe::NodeRegistry& registry, const char* type, std::size_t payload,
                       std::vector<fe::NodeMetrics>* nodes = nullptr) {
  fe::GraphBuilder builder("forward", registry);
  builder.add_node("forward", type)
      .add_input("in", {"forward", "in"})
      .add_output("out", {"forward", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  if (!instance.ok()) {
    return instance.status();
  }
  const fe::BufferPool pool = fe_test::make_pool(payload + 4096, 4);
  fe::SingleShotRequest request;
  fe::Packet packet;
  REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, payload))).ok());
  request.inputs["in"].push_back(std::move(packet));
  const auto result = (*instance)->run_single_shot(std::move(request));
  if (result.ok() && nodes != nullptr) {
    *nodes = (*instance)->node_metrics();
  }
  return result.status();
}

std::vector<fe::NodeMetrics> run_forward(fe::NodeRegistry& registry, const char* type,
                                         std::size_t payload) {
  std::vector<fe::NodeMetrics> nodes;
  const fe::Status status = try_forward(registry, type, payload, &nodes);
  INFO(status.to_string());
  REQUIRE(status.ok());
  return nodes;
}

// Waits until the plugin's control connection measured a round trip (heartbeats every 50 ms).
fe::TransportMetrics wait_for_rtt(fe::ProcessPluginLoader& loader, const char* plugin) {
  const std::int64_t deadline = fe::detail::monotonic_ns() + 20 * kSecond;
  for (;;) {
    const auto info = loader.info(plugin);
    REQUIRE(info.ok());
    if (info->transport.control.rtt.known || fe::detail::monotonic_ns() > deadline) {
      return info->transport;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
}

}  // namespace

TEST_CASE("A round trip is the time from a Ping to the Pong that echoes its sequence number") {
  pp::TransportCounters counters;
  counters.new_link(0);
  CHECK_FALSE(counters.snapshot(kSecond).rtt.known);

  const std::uint64_t first = counters.ping_begin(1000);
  CHECK(first >= 1);
  counters.pong(first, 3500);
  fe::RttMetrics rtt = counters.snapshot(kSecond).rtt;
  CHECK(rtt.known);
  CHECK(rtt.samples == 1);
  CHECK(rtt.last_ns == 2500);
  CHECK(rtt.min_ns == 2500);
  CHECK(rtt.avg_ns == 2500);
  CHECK(rtt.max_ns == 2500);

  // A Pong that echoes nothing (call 0: a host that does not copy the call field), a Pong
  // for another Ping and a second Pong for the same Ping are not round trips.
  const std::uint64_t second = counters.ping_begin(10'000);
  CHECK(second != first);
  counters.pong(0, 11'000);
  counters.pong(first, 11'500);
  counters.pong(second + 1, 11'500);
  CHECK(counters.snapshot(kSecond).rtt.samples == 1);
  counters.pong(second, 12'000);
  counters.pong(second, 13'000);
  rtt = counters.snapshot(kSecond).rtt;
  CHECK(rtt.samples == 2);
  CHECK(rtt.last_ns == 2000);
  CHECK(rtt.min_ns == 2000);
  CHECK(rtt.max_ns == 2500);
  CHECK(rtt.avg_ns == 2250);

  // A Ping that was not written is not awaited.
  const std::uint64_t unsent = counters.ping_begin(20'000);
  counters.ping_aborted(unsent);
  counters.pong(unsent, 21'000);
  CHECK(counters.snapshot(kSecond).rtt.samples == 2);

  // A Pong before its Ping cannot be.
  const std::uint64_t early = counters.ping_begin(30'000);
  counters.pong(early, 29'000);
  CHECK(counters.snapshot(kSecond).rtt.samples == 2);

  // A new connection starts over, the byte counters do not.
  counters.add_sent(10);
  counters.new_link(40'000);
  rtt = counters.snapshot(kSecond).rtt;
  CHECK_FALSE(rtt.known);
  CHECK(rtt.samples == 0);
  CHECK(rtt.last_ns == 0);
  CHECK(counters.snapshot(kSecond).bytes_sent == 10);
}

TEST_CASE("Minimum, mean and maximum round trip cover the latest 16") {
  pp::TransportCounters counters;
  counters.new_link(0);
  std::int64_t now = 1000;
  // 20 round trips of 1000, 2000, ... 20000 ns: the window holds 5000 .. 20000.
  for (std::int64_t i = 1; i <= 20; ++i) {
    const std::uint64_t ping = counters.ping_begin(now);
    counters.pong(ping, now + (i * 1000));
    now += 100'000;
  }
  const fe::RttMetrics rtt = counters.snapshot(kSecond).rtt;
  CHECK(rtt.samples == 20);
  CHECK(rtt.last_ns == 20'000);
  CHECK(rtt.min_ns == 5000);
  CHECK(rtt.max_ns == 20'000);
  CHECK(rtt.avg_ns == 12'500);
}

TEST_CASE("Bandwidth is measured over the latest five seconds of samples") {
  pp::TransportCounters counters;
  counters.new_link(0);
  // No time has passed yet: no window.
  fe::TransportChannelMetrics m = counters.snapshot(0);
  CHECK(m.bandwidth_window_ns == 0);
  CHECK(m.send_bytes_per_s == 0);

  counters.add_sent(5000);
  counters.add_received(2000);
  m = counters.snapshot(kSecond);
  CHECK(m.bandwidth_window_ns == kSecond);
  CHECK(m.send_bytes_per_s == doctest::Approx(5000.0));
  CHECK(m.receive_bytes_per_s == doctest::Approx(2000.0));
  CHECK(m.bytes_sent == 5000);
  CHECK(m.bytes_received == 2000);

  // Samples every two seconds; the window reaches back to the oldest sample at most five
  // seconds old: at 6 s the sample of 2 s, which had 2000 sent.
  counters.sample(0);  // too soon after the first sample: ignored
  counters.sample(2 * kSecond);
  counters.add_sent(2000);  // total 7000 ... sample at 2 s took 5000
  counters.sample(4 * kSecond);
  counters.sample(4 * kSecond + kMilli);  // within the spacing: ignored
  counters.add_sent(1000);                // total 8000 ... sample at 4 s took 7000
  counters.sample(6 * kSecond);
  m = counters.snapshot(6 * kSecond);
  CHECK(m.bandwidth_window_ns == 4 * kSecond);
  CHECK(m.send_bytes_per_s == doctest::Approx(3000.0 / 4.0));
  CHECK(m.receive_bytes_per_s == doctest::Approx(0.0));

  // A connection that went quiet shows it: the rate decays as the clock runs.
  m = counters.snapshot(60 * kSecond);
  CHECK(m.send_bytes_per_s == doctest::Approx(0.0));
  CHECK(m.bandwidth_window_ns == 54 * kSecond);

  // A new connection starts the window over.
  counters.new_link(100 * kSecond);
  CHECK(counters.snapshot(100 * kSecond).bandwidth_window_ns == 0);
  CHECK(counters.snapshot(100 * kSecond).send_bytes_per_s == 0);
}

TEST_CASE("A channel counts the bytes and frames it writes and the time it frames them") {
  pp::TransportCounters counters;
  auto recording = std::make_unique<RecordingTransport>();
  const RecordingTransport* wire = recording.get();
  pp::Channel sender(std::move(recording), 4096, nullptr, &counters);
  sender.set_chunk_checksums(true);
  const fe::BufferPool pool = make_receive_pool();

  // 1 MiB: 256 chunks, each with a CRC32C to compute.
  auto lease = pool.acquire(std::size_t{1} << 20U);
  REQUIRE(lease.ok());
  std::memset(lease->data(), 0x5a, std::size_t{1} << 20U);
  pp::Outgoing message;
  message.type = pp::MessageType::Log;
  message.call = 9;
  message.head.put(std::uint64_t{77});
  message.payloads.emplace_back(std::move(lease).value().publish());
  REQUIRE(sender.send(message).ok());

  const fe::TransportChannelMetrics sent = counters.snapshot(fe::detail::monotonic_ns());
  CHECK(sent.bytes_sent == wire->written().size());
  CHECK(sent.bytes_sent ==
        pp::kFrameHeaderSize + 8 + 8 + (256 * pp::kChunkHeaderSize) + (std::size_t{1} << 20U));
  CHECK(sent.frames_sent == 1);
  CHECK(sent.bytes_received == 0);
  CHECK(sent.frames_received == 0);
  CHECK(sent.serialize_ns > 0);
  CHECK(sent.deserialize_ns == 0);

  // The same bytes read back: counted the other way round.
  pp::TransportCounters received;
  pp::Channel receiver(std::make_unique<ReplayTransport>(wire->written()), 4096, nullptr,
                       &received);
  receiver.set_chunk_checksums(true);
  const fe::BufferPool into = make_receive_pool();
  const auto frame = receiver.receive(limits(), into);
  INFO(frame.status().to_string());
  REQUIRE(frame.ok());
  const fe::TransportChannelMetrics got = received.snapshot(fe::detail::monotonic_ns());
  CHECK(got.bytes_received == wire->written().size());
  CHECK(got.frames_received == 1);
  CHECK(got.bytes_sent == 0);
  CHECK(got.deserialize_ns > 0);
  CHECK(got.serialize_ns == 0);
}

TEST_CASE("Version 5 framing counts no chunk headers") {
  pp::TransportCounters counters;
  auto recording = std::make_unique<RecordingTransport>();
  const RecordingTransport* wire = recording.get();
  pp::Channel sender(std::move(recording), 4096, nullptr, &counters);
  const fe::BufferPool pool = make_receive_pool();
  auto lease = pool.acquire(10000);
  REQUIRE(lease.ok());
  std::memset(lease->data(), 1, 10000);
  pp::Outgoing message;
  message.type = pp::MessageType::Log;
  message.payloads.emplace_back(std::move(lease).value().publish());
  REQUIRE(sender.send(message).ok());
  CHECK(counters.snapshot(1).bytes_sent == pp::kFrameHeaderSize + 8 + 10000);
  CHECK(wire->written().size() == pp::kFrameHeaderSize + 8 + 10000);
}

TEST_CASE("A process plugin reports round trips, bytes and serialization time") {
  fe_test::ProcessPlugins plugins;
  constexpr std::size_t kPayload = std::size_t{256} << 10U;
  const std::vector<fe::NodeMetrics> nodes =
      run_forward(plugins.registry, "fe.test.forward", kPayload);

  // Through the node.
  REQUIRE(nodes.size() == 1);
  REQUIRE(nodes[0].transport.has_value());
  CHECK_FALSE(nodes[0].transport->has_data);
  CHECK(nodes[0].transport->control.bytes_sent > kPayload);
  CHECK(nodes[0].transport->control.bytes_received > kPayload);

  // Through the plugin; heartbeats run every 50 ms.
  const fe::TransportMetrics transport = wait_for_rtt(plugins.loader, "fe.test");
  const fe::TransportChannelMetrics& control = transport.control;
  CHECK_FALSE(transport.has_data);
  CHECK(control.bytes_sent > kPayload);
  CHECK(control.bytes_received > kPayload);
  CHECK(control.frames_sent > 0);
  CHECK(control.frames_received > 0);
  CHECK(control.serialize_ns > 0);
  CHECK(control.deserialize_ns > 0);
  REQUIRE(control.rtt.known);
  CHECK(control.rtt.samples >= 1);
  CHECK(control.rtt.last_ns > 0);
  CHECK(control.rtt.last_ns < 5 * kSecond);
  CHECK(control.rtt.min_ns <= control.rtt.avg_ns);
  CHECK(control.rtt.avg_ns <= control.rtt.max_ns);
  CHECK(control.bandwidth_window_ns > 0);
  CHECK(control.send_bytes_per_s > 0);
  CHECK(control.receive_bytes_per_s > 0);
  // The checksummed chunks of the payload (protocol version 6) are in the byte counts.
  CHECK(plugins.info.protocol_version >= pp::kChunkChecksumVersion);
}

#ifndef _WIN32
TEST_CASE("Transport counters run across a host restart; the round trips start over") {
  fe::ProcessPluginOptions options = fe_test::process_options();
  options.on_failure = fe::PluginFailurePolicy::Restart;
  fe_test::ProcessPlugins plugins(options);
  run_forward(plugins.registry, "fe.test.forward", 4096);
  const fe::TransportMetrics before = wait_for_rtt(plugins.loader, "fe.test");
  REQUIRE(before.control.rtt.known);
  REQUIRE(kill(static_cast<pid_t>(plugins.info.pid), SIGKILL) == 0);

  // The first call after the crash reports it; the host restarts for the next.
  fe::Status status;
  for (int attempt = 0; attempt < 5; ++attempt) {
    status = try_forward(plugins.registry, "fe.test.forward", 4096);
    if (status.ok()) {
      break;
    }
  }
  INFO(status.to_string());
  REQUIRE(status.ok());
  const auto info = plugins.loader.info("fe.test");
  REQUIRE(info.ok());
  CHECK(info->restarts == 1);
  CHECK(info->transport.control.bytes_sent > before.control.bytes_sent);
  CHECK(info->transport.control.bytes_received > before.control.bytes_received);
  CHECK(info->transport.control.serialize_ns > before.control.serialize_ns);
  // The new host's round trips only: its heartbeats have to be answered first.
  const fe::TransportMetrics after = wait_for_rtt(plugins.loader, "fe.test");
  CHECK(after.control.rtt.known);
}
#endif

TEST_CASE("A host that does not echo the Ping's call field leaves the round trip unknown") {
  // Fake hosts of any protocol version answer Pings with a Pong whose call field is 0.
  for (const char* mode : {"v5", "old"}) {
    CAPTURE(mode);
    bad_host_mode(mode);
    fe::ProcessPluginOptions options = fe_test::process_options();
    options.host_executable = FE_BAD_HOST_PATH;
    // A sandbox build would sandbox the untrusted plugin, which this host cannot (D13).
    options.sandbox.on_unsupported = fe::SandboxFailurePolicy::Degrade;
    fe::NodeRegistry registry;
    fe::ProcessPluginLoader loader(registry);
    auto loaded = loader.load(FE_TEST_PLUGIN_PATH, options);
    INFO(loaded.status().to_string());
    REQUIRE(loaded.ok());
    run_forward(registry, "fe.bad.forward", 4096);
    // Twenty heartbeat intervals.
    std::this_thread::sleep_for(std::chrono::seconds(1));
    const auto info = loader.info("fe.bad");
    REQUIRE(info.ok());
    CHECK(info->running);
    CHECK_FALSE(info->transport.control.rtt.known);
    CHECK(info->transport.control.rtt.samples == 0);
    CHECK(info->transport.control.rtt.last_ns == 0);
    // The rest of the figures do not depend on the peer's version.
    CHECK(info->transport.control.bytes_sent > 4096);
    CHECK(info->transport.control.frames_sent > 0);
    CHECK(info->transport.control.serialize_ns > 0);
  }
  bad_host_mode("");
}
