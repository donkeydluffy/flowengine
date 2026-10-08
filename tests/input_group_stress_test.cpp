// Stress: concurrent producers feed a multi-group node (ExactKey with timeouts, AnyInput,
// NearestTimestamp) that fans out downstream, while runs are cancelled at random points.
// Buffers must never leak or be released early, and every group buffer must stay bounded.
// Runs under TSan/ASan in CI (iterations are reduced there).
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "test_support.h"

namespace {

using fe::InputGroupConfig;
using fe_test::describe;

constexpr std::int64_t kMs = 1'000'000;

fe::InputGroupDescriptor group(std::string id, std::vector<std::string> ports,
                               InputGroupConfig defaults) {
  fe::InputGroupDescriptor result;
  result.id = std::move(id);
  result.ports = std::move(ports);
  result.defaults = std::move(defaults);
  return result;
}

fe::Packet payload_packet(const fe::BufferPool& pool, std::uint64_t id, std::int64_t key,
                          std::int64_t time) {
  fe::Packet packet;
  packet.header().packet_id = id;
  packet.header().stream_key = static_cast<std::uint64_t>(key % 4);
  packet.header().event_time_ns = time;
  REQUIRE(packet.metadata().set_int("frame_id", key).ok());
  REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, 256))).ok());
  return packet;
}

void touch_inputs(const fe::ProcessContext& ctx, std::size_t ports) {
  for (std::size_t port = 0; port < ports; ++port) {
    for (std::size_t i = 0; i < ctx.input_count(port); ++i) {
      const fe::Packet* packet = ctx.input(port, i);
      // Read the payload: a premature release would be caught by ASan.
      volatile std::byte first = packet->payload(0).data()[0];
      (void)first;
    }
  }
}

}  // namespace

TEST_CASE("stress: concurrent producers + multi-group matching + cancellation never leak") {
  const int iterations = fe_test::kSanitized ? 30 : 120;
  constexpr std::int64_t kFrames = 40;
  const fe::BufferPool pool = fe_test::make_pool(256, 1024);

  InputGroupConfig stereo = InputGroupConfig::exact_key({fe::PacketField::metadata("frame_id")});
  stereo.timeout_ns = 2 * kMs;
  stereo.missing = fe::MissingPolicy::EmitPartial;
  stereo.max_packets = 24;
  stereo.max_bytes = 24 * 256;
  InputGroupConfig pose = InputGroupConfig::nearest_timestamp("frame_ts", 2 * kMs);
  pose.timeout_ns = 3 * kMs;
  pose.missing = fe::MissingPolicy::DropIncomplete;
  pose.max_packets = 16;
  pose.max_bytes = 16 * 256;
  InputGroupConfig control = InputGroupConfig::any_input();
  control.max_packets = 1;
  fe::NodeDescriptor descriptor =
      describe("t.multi", {"left", "right", "frame_ts", "imu", "command"}, {"out"},
               fe::Concurrency::max_concurrency(3));
  descriptor.input_groups = {group("stereo", {"left", "right"}, stereo),
                             group("pose", {"frame_ts", "imu"}, pose),
                             group("control", {"command"}, control)};

  fe::NodeRegistry registry;
  fe_test::NodeHooks multi_hooks;
  multi_hooks.process = [](fe::ProcessContext& ctx) {
    touch_inputs(ctx, 5);
    for (std::size_t port = 0; port < 5; ++port) {
      if (ctx.input_count(port) > 0) {
        return ctx.emit(0, ctx.input_ref(port));  // forward one input, zero copy
      }
    }
    return fe::Status();
  };
  fe_test::add_type(registry, descriptor, multi_hooks);
  fe_test::NodeHooks sink_hooks;
  sink_hooks.process = [](fe::ProcessContext& ctx) {
    touch_inputs(ctx, 1);
    for (int i = 0; i < 10; ++i) {
      std::this_thread::yield();
    }
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.sink", {"in"}, {}, fe::Concurrency::max_concurrency(2)),
                    sink_hooks);

  fe::GraphBuilder builder("stress", registry);
  builder.add_node("m", "t.multi")
      .add_node("s1", "t.sink")
      .add_node("s2", "t.sink")
      .connect({"m", "out"}, {"s1", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 2))
      .connect({"m", "out"}, {"s2", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::DropOldest, 1));
  for (const fe::PortDescriptor& port : descriptor.inputs) {
    builder.add_input(port.id, {"m", port.id},
                      fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 4));
  }
  const fe::GraphRevision graph = fe_test::build(builder);
  fe::EngineOptions options;
  options.default_domain_workers = 4;
  options.matcher_budget.max_packets = 1000;
  const auto engine = fe_test::make_engine(std::move(options));

  std::mt19937 random(4242);
  int ok_runs = 0;
  int cancelled_runs = 0;
  std::unique_ptr<fe::GraphInstance> instance;
  for (int iteration = 0; iteration < iterations; ++iteration) {
    CAPTURE(iteration);
    if (iteration % 10 == 0) {
      instance.reset();
      fe::Result<std::unique_ptr<fe::GraphInstance>> created = engine->instantiate(graph);
      REQUIRE(created.ok());
      instance = std::move(created).value();
    }
    fe::SingleShotRequest request;
    for (std::int64_t k = 0; k < kFrames; ++k) {
      const auto id = static_cast<std::uint64_t>(k);
      request.inputs["left"].push_back(payload_packet(pool, id, k, k * kMs));
      // Every 5th right frame is missing (timeouts), the rest arrive in reverse pairs.
      const std::int64_t right_key = k % 2 == 0 ? k + 1 : k - 1;
      if (right_key % 5 != 0) {
        request.inputs["right"].push_back(payload_packet(pool, 100 + id, right_key, k * kMs));
      }
      request.inputs["frame_ts"].push_back(payload_packet(pool, 200 + id, k, 4 * k * kMs));
      request.inputs["imu"].push_back(payload_packet(pool, 300 + id, k, (4 * k + 1) * kMs));
      if (k % 4 == 0) {
        request.inputs["command"].push_back(payload_packet(pool, 400 + id, k, 0));
      }
    }
    const bool cancel = iteration % 3 != 0;
    const int cancel_after = static_cast<int>(random() % 3000);
    fe::Status status;
    std::thread runner([&] { status = instance->run_single_shot(std::move(request)).status(); });
    if (cancel) {
      for (int i = 0; i < cancel_after; ++i) {
        std::this_thread::yield();
      }
      instance->cancel();
    }
    runner.join();
    INFO(status.to_string());
    if (status.ok()) {
      ++ok_runs;
    } else {
      CHECK(status.code() == fe::StatusCode::Cancelled);
      ++cancelled_runs;
    }
    // Nothing is retained once the run returns.
    CHECK(pool.stats().in_use_blocks == 0);
    for (const fe::InputGroupMetrics& metrics : instance->input_group_metrics()) {
      CHECK(metrics.buffered_packets == 0);
      CHECK(metrics.buffered_bytes == 0);
      CHECK(metrics.peak_packets <= metrics.max_packets);
      if (metrics.max_bytes != 0) {
        CHECK(metrics.peak_bytes <= metrics.max_bytes);
      }
    }
    for (const fe::EdgeMetrics& edge : instance->edge_metrics()) {
      CHECK(edge.depth == 0);
      CHECK(edge.staged == 0);
    }
  }
  instance.reset();
  CHECK(ok_runs > 0);
  CHECK(cancelled_runs > 0);
  MESSAGE("ok=" << ok_runs << " cancelled=" << cancelled_runs);

  const fe::BufferTrackingReport report = pool.tracking_report();
  CHECK(report.enabled == fe::buffer_tracking_enabled());
  CHECK(report.outstanding.empty());
  CHECK(pool.stats().in_use_blocks == 0);
}
