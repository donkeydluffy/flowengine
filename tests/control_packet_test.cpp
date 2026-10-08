// Control packets through the engine (FR-QUEUE-003/005, FR-NODE-015/016): Watermark,
// End-of-Stream and Barrier propagate in order through fan-out, fan-in, concurrent nodes,
// matchers and every dropping queue policy; barriers align at multi-input nodes and are
// observed at every sink.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "stream_support.h"

namespace {

using fe::InputGroupConfig;
using fe::MatchReason;
using fe::RunMode;
using fe::RunState;
using fe_test::describe;
using fe_test::Observed;

constexpr std::int64_t kWindow = 10;

// What a window activation saw.
struct Window {
  MatchReason reason = MatchReason::Complete;
  std::int64_t start = 0;
  std::vector<std::size_t> counts;
};

fe::InputGroupDescriptor window_group(std::vector<std::string> ports) {
  fe::WindowSpec spec;
  spec.kind = fe::WindowKind::Tumbling;
  spec.size_ns = kWindow;
  InputGroupConfig config = InputGroupConfig::window_join(spec);
  // Only explicit watermarks advance time; a packet behind one fails the run.
  config.watermark = fe::WatermarkSource::None;
  config.late = fe::LatePolicy::Fail;
  // Room for the skew between merged sources (a full Block buffer would hold back the
  // slower source's data and watermarks).
  config.max_packets = 4096;
  fe::InputGroupDescriptor group;
  group.id = "window";
  group.ports = std::move(ports);
  group.defaults = std::move(config);
  return group;
}

// "t.window": a tumbling-window join over `ports` that records every window.
void add_window_type(fe::NodeRegistry& registry, const std::vector<std::string>& ports,
                     fe_test::Recorder<Window>& windows, bool merge = false) {
  fe::NodeDescriptor descriptor = describe("t.window", ports, {});
  if (merge) {
    descriptor.inputs[0].fan_in = fe::FanIn::Merge;
  }
  descriptor.input_groups.push_back(window_group(ports));
  fe_test::NodeHooks hooks;
  const std::size_t count = ports.size();
  hooks.process = [&windows, count](fe::ProcessContext& ctx) {
    Window window;
    window.reason = ctx.match().reason;
    window.start = ctx.match().window_start_ns;
    for (std::size_t port = 0; port < count; ++port) {
      window.counts.push_back(ctx.input_count(port));
    }
    windows.add(window);
    return fe::Status();
  };
  fe_test::add_type(registry, descriptor, hooks);
}

// Forwards with a random pause; Reentrant, so packets overtake each other.
void add_shuffling_type(fe::NodeRegistry& registry, const std::string& type_id) {
  fe_test::NodeHooks hooks;
  hooks.process = [](fe::ProcessContext& ctx) {
    thread_local std::minstd_rand random(std::random_device{}());
    std::this_thread::sleep_for(std::chrono::microseconds(random() % 300));
    return ctx.emit(0, ctx.input_ref(0));
  };
  fe_test::add_type(registry, describe(type_id, {"in"}, {"out"}, fe::Concurrency::reentrant()),
                    hooks);
}

// Checks the first `count` windows (by start): each fired once with `per_port` packets on
// every port.
void check_windows(const std::vector<Window>& windows, std::size_t count, std::size_t per_port) {
  std::map<std::int64_t, Window> by_start;
  for (const Window& window : windows) {
    CHECK(by_start.count(window.start) == 0);  // each window fires once
    by_start[window.start] = window;
  }
  REQUIRE(by_start.size() >= count);
  for (std::size_t i = 0; i < count; ++i) {
    const std::int64_t start = static_cast<std::int64_t>(i) * kWindow;
    CAPTURE(start);
    REQUIRE(by_start.count(start) == 1);
    for (const std::size_t packets : by_start[start].counts) {
      CHECK(packets == per_port);
    }
  }
}

}  // namespace

TEST_CASE("watermarks follow their data through fan-out, concurrent nodes and fan-in") {
  // The sources never end, so windows can only close through forwarded watermarks; a
  // watermark overtaking data would make that data late, which fails the run.
  constexpr std::size_t kWindows = 20;
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::SourceSpec spec;
  spec.watermark_every = kWindow;
  spec.pause = std::chrono::microseconds(50);
  fe_test::add_source_type(registry, "t.source", spec, observed);
  add_shuffling_type(registry, "t.shuffle");
  Observed second;
  fe_test::Recorder<Window> windows;
  fe::GraphBuilder builder("wm", registry);
  std::size_t per_port = kWindow;

  SUBCASE("two branches joined by a two-port window") {
    add_window_type(registry, {"a", "b"}, windows);
    builder.add_node("src", "t.source")
        .add_node("fa", "t.shuffle")
        .add_node("fb", "t.shuffle")
        .add_node("w", "t.window")
        .connect({"src", "out"}, {"fa", "in"})
        .connect({"src", "out"}, {"fb", "in"})
        .connect({"fa", "out"}, {"w", "a"})
        .connect({"fb", "out"}, {"w", "b"});
  }
  SUBCASE("two sources merged on one port") {
    fe_test::add_source_type(registry, "t.source2", spec, second);
    add_window_type(registry, {"in"}, windows, /*merge=*/true);
    builder.add_node("s1", "t.source")
        .add_node("s2", "t.source2")
        .add_node("f1", "t.shuffle")
        .add_node("f2", "t.shuffle")
        .add_node("w", "t.window")
        .connect({"s1", "out"}, {"f1", "in"})
        .connect({"s2", "out"}, {"f2", "in"})
        .connect({"f1", "out"}, {"w", "in"})
        .connect({"f2", "out"}, {"w", "in"});
    // A port's watermark is the minimum over its edges: a window closes only once both
    // sources passed it, so it holds both sources' packets.
    per_port = 2 * kWindow;
  }
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, fe_test::build(builder));
  REQUIRE(instance->start(fe_test::stream_options()).ok());
  REQUIRE(fe_test::eventually([&] { return windows.size() >= kWindows; }));
  REQUIRE(instance->stop(fe::StopRequest::immediate()).ok());
  const fe::RunResult result = fe_test::wait_result(*instance);
  INFO(result.status.to_string());
  CHECK(result.status.code() == fe::StatusCode::Cancelled);  // not a late-packet failure
  check_windows(windows.values(), kWindows, per_port);
}

TEST_CASE("watermarks from a SingleShot input set close windows") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Window> windows;
  add_window_type(registry, {"in"}, windows);
  fe::GraphBuilder builder("single", registry);
  builder.add_node("w", "t.window").add_input("in", {"w", "in"});
  fe::SingleShotRequest request;
  for (std::uint64_t i = 0; i < 30; ++i) {
    fe::Packet packet;
    packet.header().event_time_ns = static_cast<std::int64_t>(i);
    request.inputs["in"].push_back(std::move(packet));
    if ((i + 1) % kWindow == 0) {
      request.inputs["in"].push_back(fe::make_watermark(static_cast<std::int64_t>(i + 1)));
    }
  }
  const fe::Result<fe::SingleShotResult> result =
      fe_test::make_engine()->run_single_shot(fe_test::build(builder), std::move(request));
  REQUIRE(result.ok());
  CHECK(result->stats.unconsumed_packets == 0);
  const std::vector<Window> seen = windows.values();
  REQUIRE(seen.size() == 3);
  for (const Window& window : seen) {
    CHECK(window.reason == MatchReason::Complete);  // closed by watermark; W30 precedes EOS
    CHECK(window.counts[0] == 10);
  }
}

TEST_CASE("End-of-Stream reaches a node only after all of its data") {
  constexpr std::uint64_t kPackets = 300;
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::SourceSpec spec;
  spec.count = kPackets;
  fe_test::add_source_type(registry, "t.source", spec, observed);
  add_shuffling_type(registry, "t.shuffle");
  std::atomic<std::uint64_t> received{0};
  std::atomic<std::uint64_t> at_flush{0};
  fe_test::NodeHooks sink;
  sink.process = [&received](fe::ProcessContext&) {
    received.fetch_add(1);
    return fe::Status();
  };
  sink.flush = [&received, &at_flush](fe::ProcessContext&) {
    at_flush.store(received.load());
    return fe::Status();
  };
  fe::NodeDescriptor descriptor = describe("t.merge_sink", {"in"}, {});
  descriptor.inputs[0].fan_in = fe::FanIn::Merge;
  fe_test::add_type(registry, descriptor, sink);
  fe::GraphBuilder builder("eos", registry);
  builder.add_node("src", "t.source")
      .add_node("fa", "t.shuffle")
      .add_node("fb", "t.shuffle")
      .add_node("sink", "t.merge_sink")
      .connect({"src", "out"}, {"fa", "in"})
      .connect({"src", "out"}, {"fb", "in"})
      .connect({"fa", "out"}, {"sink", "in"})
      .connect({"fb", "out"}, {"sink", "in"});
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, fe_test::build(builder));
  for (int round = 0; round < 3; ++round) {
    received = 0;
    at_flush = 0;
    const fe::Result<fe::RunResult> result =
        instance->run_finite_batch(fe_test::stream_options(RunMode::FiniteBatch));
    REQUIRE(result.ok());
    REQUIRE(result->status.ok());
    CHECK(at_flush.load() == 2 * kPackets);  // both branches drained before the flush
    CHECK(result->progress.finished_nodes == 4);
  }
}

TEST_CASE("control packets pass every queue-full policy") {
  for (const fe::QueueFullPolicy policy :
       {fe::QueueFullPolicy::DropOldest, fe::QueueFullPolicy::DropNewest,
        fe::QueueFullPolicy::LatestOnly, fe::QueueFullPolicy::Sample, fe::QueueFullPolicy::Coalesce,
        fe::QueueFullPolicy::SpillToDisk, fe::QueueFullPolicy::Block}) {
    CAPTURE(fe::queue_full_policy_name(policy));
    fe::NodeRegistry registry;
    Observed observed;
    fe_test::SourceSpec spec;  // unbounded: windows close only through watermarks
    spec.watermark_every = kWindow;
    fe_test::add_source_type(registry, "t.source", spec, observed);
    fe_test::Recorder<Window> windows;
    fe::NodeDescriptor descriptor = describe("t.slow_window", {"in"}, {});
    descriptor.input_groups.push_back(window_group({"in"}));
    fe_test::NodeHooks hooks;
    hooks.process = [&windows](fe::ProcessContext& ctx) {
      std::this_thread::sleep_for(std::chrono::microseconds(300));  // the edge overflows
      windows.add(Window{ctx.match().reason, ctx.match().window_start_ns, {ctx.input_count(0)}});
      return fe::Status();
    };
    fe_test::add_type(registry, descriptor, hooks);
    fe::GraphBuilder builder("policy", registry);
    builder.add_node("src", "t.source")
        .add_node("w", "t.slow_window")
        .connect({"src", "out"}, {"w", "in"}, fe::EdgeOptions::with_policy(policy, 1));
    const auto engine = fe_test::make_engine();
    auto instance = fe_test::instantiate(*engine, fe_test::build(builder));
    REQUIRE(instance->start(fe_test::stream_options()).ok());
    // Watermarks: windows keep closing although data is dropped around them.
    REQUIRE(fe_test::eventually([&] { return windows.size() >= 5; }));
    // Barriers: one injected into the overflowing edge reaches the sink.
    const fe::Result<std::uint64_t> barrier = instance->inject_barrier("through");
    REQUIRE(barrier.ok());
    const fe::Result<fe::BarrierInfo> info = instance->wait_barrier(*barrier, 30'000'000'000);
    REQUIRE(info.ok());
    CHECK(info->state == fe::BarrierState::Completed);
    // End-of-Stream: a graceful stop completes only once it reached the window node.
    REQUIRE(instance->stop(fe::StopRequest::graceful()).ok());
    const fe::RunResult result = fe_test::wait_result(*instance);
    INFO(result.status.to_string());
    CHECK(result.status.ok());  // no packet was late
    CHECK(result.state == RunState::Completed);
    CHECK(result.progress.finished_nodes == 2);
    if (policy == fe::QueueFullPolicy::Block || policy == fe::QueueFullPolicy::SpillToDisk) {
      check_windows(windows.values(), 5, kWindow);  // lossless
    }
  }
}

TEST_CASE("barriers align at a 3-input node and are observed at every sink") {
  fe::NodeRegistry registry;
  std::array<Observed, 3> sources;
  const std::array<int, 3> pauses_us = {0, 300, 1000};
  for (std::size_t i = 0; i < 3; ++i) {
    fe_test::SourceSpec spec;
    spec.pause = std::chrono::microseconds(pauses_us[i]);
    fe_test::add_source_type(registry, "t.source" + std::to_string(i), spec, sources[i]);
  }
  // x: a BarrierAll group over three ports; data passes through one packet at a time,
  // the aligned barrier arrives as one activation. It records how many data packets each
  // port delivered before every barrier.
  struct Aligned {
    std::uint64_t id = 0;
    std::array<std::uint64_t, 3> counts{};
    bool barrier_packets = false;
  };
  fe_test::Recorder<Aligned> aligned;
  auto counts = std::make_shared<std::array<std::uint64_t, 3>>();
  fe::NodeDescriptor x = describe("t.align", {"a", "b", "c"}, {"out"});
  fe::InputGroupDescriptor group;
  group.id = "barrier";
  group.ports = {"a", "b", "c"};
  group.defaults = InputGroupConfig::barrier_all();
  x.input_groups.push_back(group);
  fe_test::NodeHooks hooks;
  hooks.start = [counts](fe::LifecycleContext&) {
    counts->fill(0);
    return fe::Status();
  };
  hooks.process = [&aligned, counts](fe::ProcessContext& ctx) {
    const fe::MatchInfo& match = ctx.match();
    if (match.reason == MatchReason::Passthrough) {
      ++(*counts)[match.trigger_port];
      return ctx.emit(0, ctx.input_ref(match.trigger_port));
    }
    Aligned entry;
    entry.id = match.barrier_id;
    entry.counts = *counts;
    entry.barrier_packets = true;
    for (std::size_t port = 0; port < 3; ++port) {
      const fe::Packet* packet = ctx.input(port);
      entry.barrier_packets = entry.barrier_packets && packet != nullptr &&
                              fe::control_kind(*packet) == fe::ControlKind::Barrier &&
                              packet->header().sequence == match.barrier_id;
    }
    aligned.add(entry);
    return fe::Status();
  };
  fe_test::add_type(registry, x, hooks);
  Observed sinks;
  fe_test::add_sink_type(registry, "t.sink", sinks);
  fe_test::add_forward_type(registry, "t.reentrant", sinks, fe::Concurrency::reentrant(),
                            std::chrono::microseconds(100));
  fe::GraphBuilder builder("align", registry);
  builder.add_node("s0", "t.source0")
      .add_node("s1", "t.source1")
      .add_node("s2", "t.source2")
      .add_node("x", "t.align")
      .add_node("k1", "t.sink")
      .add_node("k2", "t.sink")
      .add_node("r", "t.reentrant")
      .add_node("k3", "t.sink")
      .connect({"s0", "out"}, {"x", "a"})
      .connect({"s1", "out"}, {"x", "b"})
      .connect({"s2", "out"}, {"x", "c"})
      .connect({"x", "out"}, {"k1", "in"})
      .connect({"x", "out"}, {"k2", "in"})
      .connect({"s0", "out"}, {"r", "in"})
      .connect({"r", "out"}, {"k3", "in"});
  fe::EngineOptions eo;
  eo.default_domain_workers = 2;
  const auto engine = fe_test::make_engine(eo);
  auto instance = fe_test::instantiate(*engine, fe_test::build(builder));
  REQUIRE(instance->start(fe_test::stream_options()).ok());

  std::vector<fe::BarrierInfo> infos;
  for (int round = 0; round < 5; ++round) {
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
    const fe::Result<std::uint64_t> id = instance->inject_barrier("ckpt-" + std::to_string(round));
    REQUIRE(id.ok());
    CHECK(*id == static_cast<std::uint64_t>(round + 1));
    const fe::Result<fe::BarrierInfo> info = instance->wait_barrier(*id, 30'000'000'000);
    INFO(info.status().to_string());
    REQUIRE(info.ok());
    CHECK(info->state == fe::BarrierState::Completed);
    CHECK(info->name == "ckpt-" + std::to_string(round));
    CHECK(info->sinks_total == 3);
    CHECK(info->sinks_reached == 3);
    CHECK(info->completed_ns >= info->injected_ns);
    REQUIRE(info->sources.size() == 3);
    infos.push_back(*info);
  }
  REQUIRE(instance->stop(fe::StopRequest::graceful()).ok());
  const fe::RunResult result = fe_test::wait_result(*instance);
  CHECK(result.status.ok());

  const std::vector<Aligned> seen = aligned.values();
  REQUIRE(seen.size() == infos.size());
  for (std::size_t i = 0; i < seen.size(); ++i) {
    CAPTURE(i);
    CHECK(seen[i].id == infos[i].id);
    CHECK(seen[i].barrier_packets);
    for (std::size_t port = 0; port < 3; ++port) {
      // Exactly the packets each source emitted before the barrier was inserted after it.
      const fe::SourceCheckpoint& checkpoint = infos[i].sources[port];
      CHECK(checkpoint.node == "s" + std::to_string(port));
      CHECK(checkpoint.recovery == fe::SourceRecovery::Offset);
      const std::uint64_t offset = checkpoint.has_position ? checkpoint.position.offset : 0;
      CHECK(seen[i].counts[port] == offset);
    }
  }
}

TEST_CASE("barriers racing the end of the stream still complete") {
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::SourceSpec spec;
  spec.count = 20;
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe_test::add_forward_type(registry, "t.forward", observed, fe::Concurrency::reentrant());
  fe_test::add_sink_type(registry, "t.sink", observed);
  fe::GraphBuilder builder("race", registry);
  builder.add_node("src", "t.source")
      .add_node("fwd", "t.forward")
      .add_node("sink", "t.sink")
      .connect({"src", "out"}, {"fwd", "in"})
      .connect({"fwd", "out"}, {"sink", "in"});
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, fe_test::build(builder));
  const int rounds = fe_test::kSanitized ? 20 : 100;
  for (int round = 0; round < rounds; ++round) {
    CAPTURE(round);
    REQUIRE(instance->start(fe_test::stream_options()).ok());
    std::vector<std::uint64_t> ids;
    for (int i = 0; i < 3; ++i) {
      const fe::Result<std::uint64_t> id = instance->inject_barrier("b");
      if (id.ok()) {
        ids.push_back(*id);
      } else {
        CHECK(id.status().code() == fe::StatusCode::FailedPrecondition);  // run already over
      }
      if (round % 2 == 1) {
        (void)instance->stop(fe::StopRequest::graceful());
      }
    }
    const fe::RunResult result = fe_test::wait_result(*instance);
    CHECK(result.status.ok());
    CHECK(result.state == RunState::Completed);
    for (const std::uint64_t id : ids) {
      const fe::Result<fe::BarrierInfo> info = instance->wait_barrier(id, 0);
      REQUIRE(info.ok());
      CHECK(info->state == fe::BarrierState::Completed);  // EOS and barrier never lose it
    }
  }
}

TEST_CASE("nodes cannot emit End-of-Stream or barriers") {
  fe::NodeRegistry registry;
  std::atomic<int> checked{0};
  fe_test::NodeHooks hooks;
  hooks.process = [&checked](fe::ProcessContext& ctx) {
    CHECK(ctx.emit(0, fe::make_end_of_stream()).code() == fe::StatusCode::InvalidArgument);
    CHECK(ctx.emit(0, fe::make_barrier(1, "x")).code() == fe::StatusCode::InvalidArgument);
    CHECK(ctx.emit(0, fe::make_watermark(5)).ok());
    CHECK(ctx.report_position({}).code() == fe::StatusCode::FailedPrecondition);
    checked.fetch_add(1);
    return ctx.emit(0, ctx.input_ref(0));
  };
  fe_test::add_type(registry, describe("t.node", {"in"}, {"out"}), hooks);
  fe::GraphBuilder builder("emit", registry);
  builder.add_node("n", "t.node").add_input("in", {"n", "in"}).add_output("out", {"n", "out"});
  fe::SingleShotRequest request;
  request.inputs["in"] = fe_test::seq_packets(3);
  const fe::Result<fe::SingleShotResult> result =
      fe_test::make_engine()->run_single_shot(fe_test::build(builder), std::move(request));
  REQUIRE(result.ok());
  CHECK(checked.load() == 3);
  CHECK(result->outputs.at("out").size() == 3);  // control packets never reach outputs
}
