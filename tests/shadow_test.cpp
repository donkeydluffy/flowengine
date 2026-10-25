// Shadow runs (flowengine/recording/shadow.h): a second instance fed by a production
// instance's tap, outputs compared online; drops instead of backpressure, bounded memory,
// side-effect isolation, injections and lifetimes.
#include "flowengine/recording/shadow.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/recording/compare.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "test_support.h"

namespace {

namespace rec = fe::recording;
using fe_test::build;
using fe_test::describe;
using fe_test::eventually;
using fe_test::Gate;

constexpr std::int64_t kSecond = 1'000'000'000;

// Packets the device sinks processed (all instances).
std::atomic<int>& device_writes() {
  static std::atomic<int> writes{0};
  return writes;
}

// The gate of the "s.gated" nodes.
Gate& gate() {
  static Gate instance;
  return instance;
}

std::int64_t int_param(const fe::NodeConfig& config, const char* key, std::int64_t fallback) {
  const std::int64_t* value = config.params.get<std::int64_t>(key);
  return value != nullptr ? *value : fallback;
}

// "s.gen": param "count" packets (default 50, -1 = until stopped); packet i has sequence i,
// metadata "i" and a 16-byte payload from a pool large enough for every test.
class GenNode final : public fe::Node {
 public:
  fe::Status configure(const fe::NodeConfig& config) override {
    count_ = int_param(config, "count", 50);
    return {};
  }
  fe::Status prepare(fe::LifecycleContext& /*ctx*/) override {
    pool_ = fe_test::make_pool(16, 4096);
    return {};
  }
  fe::Status start(fe::LifecycleContext& /*ctx*/) override {
    next_ = 0;
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    if (count_ >= 0 && next_ >= count_) {
      ctx.source_done();
      return {};
    }
    const std::int64_t i = next_++;
    fe::Packet packet;
    packet.header().sequence = static_cast<std::uint64_t>(i);
    packet.header().event_time_ns = 1000 + i;
    FE_RETURN_IF_ERROR(packet.metadata().set_int("i", i));
    FE_RETURN_IF_ERROR(packet.add_payload(fe::BufferView(fe_test::make_filled(pool_, 16))));
    return ctx.emit(0, std::move(packet));
  }

 private:
  std::int64_t count_ = 0;
  std::int64_t next_ = 0;
  fe::BufferPool pool_;
};

// "s.scale": forwards a copy (payload shared) with metadata "scaled" = i x param "factor".
class ScaleNode final : public fe::Node {
 public:
  fe::Status configure(const fe::NodeConfig& config) override {
    factor_ = int_param(config, "factor", 2);
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    fe::Packet out = *ctx.input(0);
    const std::int64_t* i = out.metadata().get<std::int64_t>("i");
    FE_RETURN_IF_ERROR(out.metadata().set_int("scaled", (i != nullptr ? *i : -1) * factor_));
    return ctx.emit(0, std::move(out));
  }

 private:
  std::int64_t factor_ = 2;
};

// "s.gated": forwards its input once gate() is open.
class GatedNode final : public fe::Node {
 public:
  fe::Status process(fe::ProcessContext& ctx) override {
    gate().wait();
    return ctx.emit(0, ctx.input_ref(0));
  }
};

// "s.device": a sink that writes to a device (SideEffect::DeviceWrite).
class DeviceNode final : public fe::Node {
 public:
  fe::Status process(fe::ProcessContext& /*ctx*/) override {
    device_writes().fetch_add(1);
    return {};
  }
};

template <typename T>
void add(fe::NodeRegistry& registry, fe::NodeDescriptor descriptor) {
  REQUIRE(
      registry
          .register_node(std::move(descriptor), [] { return std::unique_ptr<fe::Node>(new T()); })
          .ok());
}

fe::NodeRegistry& registry() {
  static fe::NodeRegistry* instance = [] {
    auto* r = new fe::NodeRegistry();  // NOLINT(cppcoreguidelines-owning-memory): immortal
    add<GenNode>(*r, describe("s.gen", {}, {"out"}));
    add<ScaleNode>(*r, describe("s.scale", {"in"}, {"out"}));
    fe::NodeDescriptor gated = describe("s.gated", {"in"}, {"out"});
    gated.may_block = true;
    add<GatedNode>(*r, gated);
    fe::NodeDescriptor device = describe("s.device", {"in"}, {});
    device.side_effect = fe::SideEffect::DeviceWrite;
    add<DeviceNode>(*r, device);
    return r;
  }();
  return *instance;
}

struct LineOptions {
  std::int64_t count = 50;
  std::int64_t factor = 2;
  bool gated = false;
};

// gen [-> gated] -> scale -> output "out"; scale -> device.
fe::GraphRevision line(const LineOptions& line = {}) {
  fe::NodeOptions gen;
  REQUIRE(gen.params.set_int("count", line.count).ok());
  fe::NodeOptions scale;
  REQUIRE(scale.params.set_int("factor", line.factor).ok());
  fe::GraphBuilder builder("line", registry());
  builder.add_node("gen", "s.gen", gen)
      .add_node("scale", "s.scale", scale)
      .add_node("device", "s.device")
      .connect({"scale", "out"}, {"device", "in"})
      .add_output("out", {"scale", "out"});
  if (line.gated) {
    builder.add_node("gated", "s.gated")
        .connect({"gen", "out"}, {"gated", "in"})
        .connect({"gated", "out"}, {"scale", "in"});
  } else {
    builder.connect({"gen", "out"}, {"scale", "in"});
  }
  return build(builder);
}

// Options that never drop with the default 50 packets.
rec::ShadowOptions roomy() {
  rec::ShadowOptions options;
  options.queue_packets = 1024;
  options.max_pending = 1024;
  options.engine.default_domain_workers = 2;
  return options;
}

std::unique_ptr<rec::ShadowRun> start_shadow(fe::GraphInstance& production,
                                             const fe::GraphRevision& graph,
                                             rec::ShadowOptions options) {
  fe::Result<std::unique_ptr<rec::ShadowRun>> shadow =
      rec::ShadowRun::start(production, graph, std::move(options));
  REQUIRE_MESSAGE(shadow.ok(), shadow.status().to_string());
  return std::move(shadow).value();
}

// Runs the production instance once (FiniteBatch) and returns its "out" packet count.
std::size_t run_production(fe::GraphInstance& production) {
  std::atomic<std::size_t> outputs{0};
  fe::RunOptions run;
  run.mode = fe::RunMode::FiniteBatch;
  run.on_output = [&outputs](std::string_view /*name*/, const fe::PacketRef& /*packet*/) {
    outputs.fetch_add(1);
  };
  fe::Result<fe::RunResult> result = production.run_finite_batch(std::move(run));
  REQUIRE(result.ok());
  REQUIRE_MESSAGE(result->status.ok(), result->status.to_string());
  return outputs.load();
}

// Waits until the shadow ended by itself (its production run ended), then stops it.
rec::ShadowReport finish(rec::ShadowRun& shadow) {
  REQUIRE(eventually([&shadow] {
    const rec::ShadowState state = shadow.report().state;
    return state == rec::ShadowState::Finished || state == rec::ShadowState::Failed;
  }));
  fe::Result<rec::ShadowReport> report = shadow.stop();
  REQUIRE(report.ok());
  return std::move(report).value();
}

const rec::ShadowOutputReport& output(const rec::ShadowReport& report, const char* name) {
  for (const rec::ShadowOutputReport& candidate : report.outputs) {
    if (candidate.name == name) {
      return candidate;
    }
  }
  FAIL("no output " << name);
  return report.outputs.front();
}

}  // namespace

TEST_CASE("an identical shadow pairs every output without a difference, zero-copy") {
  fe::CopyStats copies;
  fe::EngineOptions engine_options;
  engine_options.hooks.copy_stats = &copies;
  auto engine = fe_test::make_engine(engine_options);
  auto production = engine->instantiate(line()).value();
  device_writes().store(0);
  auto shadow = start_shadow(*production, line(), roomy());

  const rec::ShadowInfo& info = shadow->info();
  CHECK(info.source_node == "fe-shadow");
  CHECK(info.removed_nodes == std::vector<std::string>{"gen"});
  CHECK(info.stubbed_nodes == std::vector<std::string>{"device"});
  CHECK(info.compared_outputs == std::vector<std::string>{"out"});
  REQUIRE(info.injections.size() == 1);
  CHECK(info.injections[0].from_node == "gen");
  CHECK(info.injections[0].from_port == "out");

  CHECK(run_production(*production) == 50);
  const rec::ShadowReport report = finish(*shadow);
  CHECK(report.state == rec::ShadowState::Finished);
  CHECK(report.status.ok());
  CHECK(report.offered == 50);
  CHECK(report.fed == 50);
  CHECK(report.dropped == 0);
  CHECK(report.pairs == 50);
  CHECK(report.differences == 0);
  CHECK(report.held_bytes == 0);
  const rec::ShadowOutputReport& out = output(report, "out");
  CHECK(out.comparator == "exact");
  CHECK(out.production_packets == 50);
  CHECK(out.shadow_packets == 50);
  CHECK(out.unpaired_production == 0);
  CHECK(out.unpaired_shadow == 0);
  // The device ran in production only; payloads were shared, never copied.
  CHECK(device_writes().load() == 50);
  CHECK(copies.snapshot().copies == 0);
  CHECK(report.run.state == fe::RunState::Completed);
}

TEST_CASE("shadow output differences are counted, kept and published") {
  auto engine = fe_test::make_engine();
  auto production = engine->instantiate(line()).value();
  fe::SubscribeOptions subscribe;
  subscribe.kinds = fe::event_kind_bit(fe::EventKind::Alert);
  auto events = engine->subscribe(subscribe).value();
  rec::ShadowOptions options = roomy();
  options.max_differences = 8;
  options.pairing = rec::PacketPairing::Order;
  auto shadow = start_shadow(*production, line({50, 3, false}), options);

  CHECK(run_production(*production) == 50);
  const rec::ShadowReport report = finish(*shadow);
  // Frame 0 scales to 0 with either factor: the 49 others differ.
  CHECK(report.pairs == 50);
  CHECK(report.differences == 49);
  CHECK(output(report, "out").differences == 49);
  REQUIRE(report.recent_differences.size() == 8);
  CHECK(report.recent_differences.front().id == 42);
  CHECK(report.recent_differences.back().id == 49);
  const rec::ShadowDifference& last = report.recent_differences.back();
  CHECK(last.output == "out");
  CHECK(last.sequence == 49);
  CHECK(last.comparator == "exact");
  CHECK(last.detail == "digests differ");

  bool alerted = false;
  while (!alerted) {
    fe::Result<fe::Event> event = events->poll(5 * kSecond);
    REQUIRE(event.ok());
    alerted = event->component == "shadow" && event->severity == fe::LogLevel::Warn &&
              event->graph == "line" && event->message.find("'out' differs") != std::string::npos;
  }
}

TEST_CASE("a stuck shadow never holds production back, and what it holds is bounded") {
  auto engine = fe_test::make_engine();
  auto production = engine->instantiate(line({300, 2, false})).value();
  gate().reset();
  rec::ShadowOptions options;
  options.queue_packets = 4;
  options.max_pending = 8;
  options.max_held_bytes = 1024;
  auto shadow = start_shadow(*production, line({300, 2, true}), options);

  // The shadow's gated node holds its first packet until the gate opens: production still
  // runs to its end.
  CHECK(run_production(*production) == 300);
  rec::ShadowReport live = shadow->report();
  CHECK(live.offered == 300);
  CHECK(live.dropped > 0);
  CHECK(live.fed + live.dropped + live.queued == 300);
  CHECK(live.queue_peak <= 4);
  CHECK(live.held_peak_bytes <= 1024);
  const rec::ShadowOutputReport& out = output(live, "out");
  CHECK(out.production_packets == 300);
  CHECK(out.pending_production <= 8);
  CHECK(out.unpaired_production > 0);

  gate().open();
  fe::Result<rec::ShadowReport> report = shadow->stop();
  REQUIRE(report.ok());
  CHECK(report->state == rec::ShadowState::Finished);
  CHECK(report->held_bytes == 0);
  CHECK(report->differences == 0);
  CHECK(report->offered == report->fed + report->dropped);
  CHECK(output(*report, "out").pending_production == 0);
}

TEST_CASE("side effects of the shadow run only when allowed") {
  auto engine = fe_test::make_engine();
  auto production = engine->instantiate(line()).value();
  device_writes().store(0);
  rec::ShadowOptions options = roomy();
  options.allow_side_effects = true;
  auto shadow = start_shadow(*production, line(), options);
  CHECK(shadow->info().stubbed_nodes.empty());
  CHECK(run_production(*production) == 50);
  (void)finish(*shadow);
  CHECK(device_writes().load() == 100);
}

TEST_CASE("a shadow can be fed at an inner port or from a graph input") {
  auto engine = fe_test::make_engine();
  SUBCASE("inner port") {
    auto production = engine->instantiate(line()).value();
    rec::ShadowOptions options = roomy();
    options.injections.push_back(rec::ShadowInjection{"scale", "out", "", ""});
    auto shadow = start_shadow(*production, line(), options);
    const rec::ShadowInfo& info = shadow->info();
    CHECK(info.removed_nodes == std::vector<std::string>{"gen", "scale"});
    REQUIRE(info.injections.size() == 1);
    CHECK(info.injections[0].outputs == std::vector<std::string>{"out"});
    CHECK(run_production(*production) == 50);
    const rec::ShadowReport report = finish(*shadow);
    CHECK(report.pairs == 50);
    CHECK(report.differences == 0);
  }
  SUBCASE("graph input") {
    fe::GraphBuilder builder("inputs", registry());
    builder.add_node("scale", "s.scale")
        .add_input("in", {"scale", "in"})
        .add_output("out", {"scale", "out"});
    const fe::GraphRevision graph = build(builder);
    auto production = engine->instantiate(graph).value();
    auto shadow = start_shadow(*production, graph, roomy());
    REQUIRE(shadow->info().injections.size() == 1);
    CHECK(shadow->info().injections[0].from_node == "input:in");
    fe::RunOptions run;
    run.mode = fe::RunMode::FiniteBatch;
    run.inputs["in"] = fe_test::seq_packets(20);
    fe::Result<fe::RunResult> result = production->run_finite_batch(std::move(run));
    REQUIRE(result.ok());
    REQUIRE(result->status.ok());
    const rec::ShadowReport report = finish(*shadow);
    CHECK(report.pairs == 20);
    CHECK(report.differences == 0);
  }
}

TEST_CASE("shadow requests that cannot be honoured are refused") {
  auto engine = fe_test::make_engine();
  auto production = engine->instantiate(line()).value();
  SUBCASE("one shadow per instance") {
    auto shadow = start_shadow(*production, line(), roomy());
    fe::Result<std::unique_ptr<rec::ShadowRun>> second =
        rec::ShadowRun::start(*production, line(), roomy());
    CHECK(second.status().code() == fe::StatusCode::FailedPrecondition);
    // Once the first is gone, another can attach.
    shadow.reset();
    CHECK(rec::ShadowRun::start(*production, line(), roomy()).ok());
  }
  SUBCASE("bad options") {
    rec::ShadowOptions options;
    options.queue_packets = 0;
    CHECK(rec::ShadowRun::start(*production, line(), options).status().code() ==
          fe::StatusCode::InvalidArgument);
  }
  SUBCASE("unknown production port") {
    rec::ShadowOptions options;
    options.injections.push_back(rec::ShadowInjection{"nope", "out", "", ""});
    CHECK(rec::ShadowRun::start(*production, line(), options).status().code() ==
          fe::StatusCode::NotFound);
  }
  SUBCASE("an output the comparator refuses") {
    rec::ShadowOptions options;
    options.comparators.push_back(
        rec::ComparatorRule::for_output("out", rec::float_tolerance_comparator()));
    const fe::Status status = rec::ShadowRun::start(*production, line(), options).status();
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
    CHECK(status.message().find("output 'out'") != std::string::npos);
  }
  SUBCASE("no production source in the shadow graph") {
    fe::GraphBuilder builder("other", registry());
    builder.add_node("scale", "s.scale").add_input("x", {"scale", "in"});
    CHECK(rec::ShadowRun::start(*production, build(builder), {}).status().code() ==
          fe::StatusCode::NotFound);
  }
}

TEST_CASE("a fed port without an edge in production does not keep the shadow running") {
  auto engine = fe_test::make_engine();
  // "idle" has no consumer: its port never carries a packet nor an End-of-Stream.
  fe::GraphBuilder builder("line", registry());
  builder.add_node("idle", "s.gen").add_node("gen", "s.gen").add_node("scale", "s.scale");
  builder.connect({"gen", "out"}, {"scale", "in"}).add_output("out", {"scale", "out"});
  auto production = engine->instantiate(build(builder)).value();
  rec::ShadowOptions options = roomy();
  options.injections.push_back(rec::ShadowInjection{"gen", "out", "", ""});
  options.injections.push_back(rec::ShadowInjection{"idle", "out", "device", "in"});
  gate().open();
  auto shadow = start_shadow(*production, line({50, 2, true}), options);
  CHECK(run_production(*production) == 50);
  const rec::ShadowReport report = finish(*shadow);
  CHECK(report.state == rec::ShadowState::Finished);
  CHECK(report.pairs == 50);
}

TEST_CASE("production outputs still in flight when the fed ports end are compared") {
  auto engine = fe_test::make_engine();
  auto production = engine->instantiate(line({5, 2, true})).value();
  gate().reset();
  auto shadow = start_shadow(*production, line({5, 2, false}), roomy());
  // The production gated node holds every packet: gen ends (End-of-Stream on the fed port)
  // and the shadow run completes before production emits its first output.
  std::thread run([&production] { CHECK(run_production(*production) == 5); });
  // CHECK, not REQUIRE: the gate opens and the production thread is joined in any case.
  CHECK(eventually([&shadow] {
    const rec::ShadowReport live = shadow->report();
    return live.run.state == fe::RunState::Completed || live.state != rec::ShadowState::Running;
  }));
  // The driver looks at the shadow run every 10 ms: it would have ended the shadow by now.
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK(shadow->report().state == rec::ShadowState::Running);
  gate().open();
  run.join();
  const rec::ShadowReport report = finish(*shadow);
  CHECK(report.state == rec::ShadowState::Finished);
  CHECK(report.pairs == 5);
  CHECK(output(report, "out").unpaired_shadow == 0);
}

TEST_CASE("the production instance may end before its shadow") {
  auto engine = fe_test::make_engine();
  auto production = engine->instantiate(line()).value();
  auto shadow = start_shadow(*production, line(), roomy());
  CHECK(run_production(*production) == 50);
  production.reset();
  const rec::ShadowReport report = finish(*shadow);
  CHECK(report.pairs == 50);
  CHECK(report.differences == 0);
}

TEST_CASE("a production run that already ended cannot be shadowed") {
  auto engine = fe_test::make_engine();
  auto production = engine->instantiate(line()).value();
  CHECK(run_production(*production) == 50);
  fe::Result<std::unique_ptr<rec::ShadowRun>> shadow =
      rec::ShadowRun::start(*production, line(), roomy());
  REQUIRE_FALSE(shadow.ok());
  CHECK(shadow.status().code() == fe::StatusCode::FailedPrecondition);
}

TEST_CASE("a production run that is stopped ends its shadow") {
  auto engine = fe_test::make_engine();
  auto production = engine->instantiate(line({-1, 2, false})).value();
  fe::RunOptions run;
  run.mode = fe::RunMode::ContinuousStream;
  run.on_output = [](std::string_view /*name*/, const fe::PacketRef& /*packet*/) {};
  REQUIRE(production->start(std::move(run)).ok());
  rec::ShadowOptions options;
  options.queue_packets = 8;
  options.max_pending = 256;
  auto shadow = start_shadow(*production, line({-1, 2, false}), options);
  REQUIRE(eventually([&shadow] { return shadow->report().pairs > 0; }));
  // An immediate stop sends no End-of-Stream on the fed edges.
  REQUIRE(production->stop(fe::StopRequest::immediate()).ok());
  REQUIRE(production->wait(30 * kSecond).ok());
  const rec::ShadowReport report = finish(*shadow);
  CHECK(report.state == rec::ShadowState::Finished);
  CHECK(report.differences == 0);
  CHECK(report.held_bytes == 0);
}

TEST_CASE("shadows attach to and detach from a streaming production instance repeatedly") {
  auto engine = fe_test::make_engine();
  auto production = engine->instantiate(line({-1, 2, false})).value();
  fe::RunOptions run;
  run.mode = fe::RunMode::ContinuousStream;
  run.on_output = [](std::string_view /*name*/, const fe::PacketRef& /*packet*/) {};
  REQUIRE(production->start(std::move(run)).ok());
  const int rounds = fe_test::kSanitized ? 5 : 20;
  for (int i = 0; i < rounds; ++i) {
    rec::ShadowOptions options;
    options.queue_packets = 8;
    options.max_pending = 256;
    auto shadow = start_shadow(*production, line({-1, 2, false}), options);
    REQUIRE(eventually([&shadow] { return shadow->report().pairs > 0; }));
    fe::Result<rec::ShadowReport> report = shadow->stop();
    REQUIRE(report.ok());
    CHECK(report->state == rec::ShadowState::Finished);
    CHECK(report->differences == 0);
    CHECK(report->held_bytes == 0);
  }
  CHECK(production->state() == fe::RunState::Running);
  REQUIRE(production->stop(fe::StopRequest::immediate()).ok());
  REQUIRE(production->wait(30 * kSecond).ok());
}
