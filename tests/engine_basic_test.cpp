// Engine, lifecycle and SingleShot runs. Includes P0 acceptance #1 (PRD §24.1): a basic
// multi-input multi-output graph runs end to end.
#include <atomic>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "test_support.h"

namespace {

using fe_test::describe;

// Emits `count` packets (one per activation); value metadata v = sequence * tag.
class CounterSource final : public fe::Node {
 public:
  static fe::NodeDescriptor descriptor() { return describe("t.counter_source", {}, {"out"}); }

  fe::Status configure(const fe::NodeConfig& config) override {
    const auto* count = config.params.get<std::int64_t>("count");
    const auto* tag = config.params.get<std::int64_t>("tag");
    if (count == nullptr || tag == nullptr) {
      return fe::invalid_argument_error("count and tag are required");
    }
    count_ = *count;
    tag_ = *tag;
    return {};
  }
  fe::Status start(fe::LifecycleContext& /*ctx*/) override {
    next_ = 0;
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    fe::Packet packet = fe_test::seq_packet(static_cast<std::uint64_t>(next_));
    FE_RETURN_IF_ERROR(packet.metadata().set_int("v", next_ * tag_));
    FE_RETURN_IF_ERROR(ctx.emit(0, std::move(packet)));
    if (++next_ == count_) {
      ctx.source_done();
    }
    return {};
  }

 private:
  std::int64_t count_ = 0;
  std::int64_t tag_ = 0;
  std::int64_t next_ = 0;
};

// Pairs left and right packets; emits sum = left.v + right.v with the left sequence.
class Join final : public fe::Node {
 public:
  static fe::NodeDescriptor descriptor() { return describe("t.join", {"left", "right"}, {"out"}); }

  fe::Status process(fe::ProcessContext& ctx) override {
    const fe::Packet* left = ctx.input(0);
    const fe::Packet* right = ctx.input(1);
    if (left == nullptr || right == nullptr) {
      return fe::internal_error("join activated without both inputs");
    }
    fe::Packet out = fe_test::seq_packet(left->header().sequence);
    FE_RETURN_IF_ERROR(out.metadata().set_int(
        "sum",
        *left->metadata().get<std::int64_t>("v") + *right->metadata().get<std::int64_t>("v")));
    return ctx.emit(0, std::move(out));
  }
};

// Routes even sequences to "even" and odd ones to "odd" without copying.
class Split final : public fe::Node {
 public:
  static fe::NodeDescriptor descriptor() { return describe("t.split", {"in"}, {"even", "odd"}); }

  fe::Status process(fe::ProcessContext& ctx) override {
    const fe::PacketRef packet = ctx.input_ref(0);
    return ctx.emit(packet->header().sequence % 2 == 0 ? 0 : 1, packet);
  }
};

struct SinkRecord {
  std::string node;
  std::uint64_t sequence = 0;
  std::int64_t sum = 0;
};

// Registry with the acceptance-#1 node types; "t.sink" records into `sink_log`.
std::unique_ptr<fe::NodeRegistry> basic_registry(fe_test::Recorder<SinkRecord>& sink_log) {
  auto registry = std::make_unique<fe::NodeRegistry>();
  REQUIRE(registry->register_node<CounterSource>().ok());
  REQUIRE(registry->register_node<Join>().ok());
  REQUIRE(registry->register_node<Split>().ok());
  fe_test::NodeHooks hooks;
  hooks.process = [&sink_log](fe::ProcessContext& ctx) {
    const fe::Packet* packet = ctx.input(0);
    sink_log.add({std::string(ctx.instance_id()), packet->header().sequence,
                  *packet->metadata().get<std::int64_t>("sum")});
    return fe::Status();
  };
  fe_test::add_type(*registry, describe("t.sink", {"in"}, {}), hooks);
  return registry;
}

fe::NodeOptions source_options(std::int64_t count, std::int64_t tag) {
  fe::NodeOptions options;
  REQUIRE(options.params.set_int("count", count).ok());
  REQUIRE(options.params.set_int("tag", tag).ok());
  return options;
}

}  // namespace

TEST_CASE("acceptance #1: 2 sources -> join -> split -> 2 sinks runs to completion") {
  fe_test::Recorder<SinkRecord> sink_log;
  const auto registry_owner = basic_registry(sink_log);
  fe::NodeRegistry& registry = *registry_owner;
  const std::string sink_type = "t.sink";
  constexpr std::int64_t kCount = 20;

  fe::GraphBuilder builder("acceptance_1", registry);
  builder.add_node("cam_a", "t.counter_source", source_options(kCount, 1))
      .add_node("cam_b", "t.counter_source", source_options(kCount, 2))
      .add_node("join", "t.join")
      .add_node("split", "t.split")
      .add_node("even_sink", sink_type)
      .add_node("odd_sink", sink_type)
      .connect({"cam_a", "out"}, {"join", "left"})
      .connect({"cam_b", "out"}, {"join", "right"})
      .connect({"join", "out"}, {"split", "in"})
      .connect({"split", "even"}, {"even_sink", "in"})
      .connect({"split", "odd"}, {"odd_sink", "in"})
      .add_output("even", {"split", "even"});
  const fe::GraphRevision graph = fe_test::build(builder);

  fe::EngineOptions options;
  options.default_domain_workers = 4;
  const auto engine = fe_test::make_engine(std::move(options));
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance = engine->instantiate(graph);
  REQUIRE(instance.ok());

  for (int round = 0; round < 2; ++round) {
    CAPTURE(round);
    fe::Result<fe::SingleShotResult> result = (*instance)->run_single_shot({});
    INFO(result.status().to_string());
    REQUIRE(result.ok());
    CHECK(result->stats.unconsumed_packets == 0);
    CHECK(result->stats.activations > 0);

    std::vector<std::uint64_t> even;
    std::vector<std::uint64_t> odd;
    for (const SinkRecord& record : sink_log.values()) {
      CHECK(record.sum == static_cast<std::int64_t>(record.sequence) * 3);
      (record.node == "even_sink" ? even : odd).push_back(record.sequence);
    }
    std::vector<std::uint64_t> expected_even;
    std::vector<std::uint64_t> expected_odd;
    for (std::uint64_t i = 0; i < kCount; ++i) {
      ((i % 2 == 0) ? expected_even : expected_odd).push_back(i);
    }
    if (round == 1) {
      // Second run appended the same sequences again.
      expected_even.insert(expected_even.begin(), expected_even.begin(), expected_even.end());
      expected_odd.insert(expected_odd.begin(), expected_odd.begin(), expected_odd.end());
    }
    CHECK(even == expected_even);
    CHECK(odd == expected_odd);
    CHECK(fe_test::sequences(result->outputs["even"]) ==
          std::vector<std::uint64_t>(
              expected_even.begin(),
              expected_even.begin() + static_cast<std::ptrdiff_t>(kCount / 2)));

    for (const fe::EdgeMetrics& edge : (*instance)->edge_metrics()) {
      CHECK(edge.depth == 0);
      CHECK(edge.peak_depth <= edge.max_packets);
      CHECK(edge.pushed == edge.popped);
    }
  }

  bool found_default = false;
  for (const fe::DomainMetrics& metrics : engine->domain_metrics()) {
    if (metrics.name == fe::kDefaultDomain) {
      found_default = true;
      CHECK(metrics.workers == 4);
      CHECK(metrics.activations > 0);
      CHECK(metrics.utilization >= 0.0);
      CHECK(metrics.utilization <= 1.0);
      CHECK(metrics.cpu.supported == fe::engine_capabilities().cpu_metrics);
      CHECK((metrics.cpu.current_cpu >= 0) == metrics.cpu.supported);
      CHECK(metrics.placement == fe::PlacementMode::Automatic);
    }
  }
  CHECK(found_default);
}

TEST_CASE("lifecycle runs Create..Destroy in order and flushes in topological order") {
  fe::NodeRegistry registry;
  fe_test::Recorder<std::string> events;
  const auto hooks_for = [&events](const std::string& name, bool source) {
    fe_test::NodeHooks hooks;
    auto emitted = std::make_shared<int>(0);
    hooks.configure = [&events, name](const fe::NodeConfig& config) {
      events.add(name + ":configure:" + config.instance_id);
      return fe::Status();
    };
    hooks.prepare = [&events, name](fe::LifecycleContext&) {
      events.add(name + ":prepare");
      return fe::Status();
    };
    hooks.start = [&events, name, emitted](fe::LifecycleContext&) {
      *emitted = 0;
      events.add(name + ":start");
      return fe::Status();
    };
    hooks.process = [&events, name, source, emitted](fe::ProcessContext& ctx) {
      events.add(name + ":process");
      if (source) {
        FE_RETURN_IF_ERROR(ctx.emit(0, fe_test::seq_packet(static_cast<std::uint64_t>(*emitted))));
        if (++*emitted == 3) {
          ctx.source_done();
        }
      }
      return fe::Status();
    };
    hooks.flush = [&events, name](fe::ProcessContext& ctx) {
      CHECK(ctx.is_flush());
      events.add(name + ":flush");
      return fe::Status();
    };
    hooks.stop = [&events, name](fe::LifecycleContext&, fe::StopMode mode) {
      events.add(name + (mode == fe::StopMode::Graceful ? ":stop:graceful" : ":stop:other"));
      return fe::Status();
    };
    hooks.on_destroy = [&events, name] { events.add(name + ":destroy"); };
    return hooks;
  };
  fe_test::add_type(registry, describe("t.life_src", {}, {"out"}), hooks_for("src", true));
  fe_test::add_type(registry, describe("t.life_sink", {"in"}, {}), hooks_for("sink", false));

  fe::GraphBuilder builder("life", registry);
  builder.add_node("sink", "t.life_sink")
      .add_node("src", "t.life_src")
      .connect({"src", "out"}, {"sink", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);
  const auto engine = fe_test::make_engine();
  {
    fe::Result<std::unique_ptr<fe::GraphInstance>> instance = engine->instantiate(graph);
    REQUIRE(instance.ok());
    REQUIRE((*instance)->run_single_shot({}).ok());
  }
  const std::vector<std::string> expected = {"src:configure:src", "sink:configure:sink",
                                             "src:prepare",       "sink:prepare",
                                             "src:start",         "sink:start"};
  const std::vector<std::string> log = events.values();
  REQUIRE(log.size() >= expected.size());
  CHECK(std::vector<std::string>(log.begin(), log.begin() + 6) == expected);

  const auto position = [&log](const std::string& event) {
    for (std::size_t i = 0; i < log.size(); ++i) {
      if (log[i] == event) {
        return static_cast<int>(i);
      }
    }
    return -1;
  };
  int src_process = 0;
  int sink_process = 0;
  for (const std::string& event : log) {
    src_process += event == "src:process" ? 1 : 0;
    sink_process += event == "sink:process" ? 1 : 0;
  }
  CHECK(src_process == 3);
  CHECK(sink_process == 3);
  CHECK(position("src:flush") > position("sink:start"));
  CHECK(position("src:flush") < position("sink:flush"));
  CHECK(position("sink:flush") < position("src:stop:graceful"));
  CHECK(position("src:stop:graceful") < position("sink:stop:graceful"));
  // Destroy runs in reverse creation order (sink was created after src).
  CHECK(position("sink:destroy") < position("src:destroy"));
  CHECK(log.back() == "src:destroy");
}

TEST_CASE("prepare failure fails instantiation cleanly and returns all buffers") {
  fe::NodeRegistry registry;
  const fe::BufferPool pool = fe_test::make_pool(1024, 4);
  std::atomic<int> created{0};
  std::atomic<int> destroyed{0};

  fe_test::NodeHooks holder;
  auto held = std::make_shared<std::vector<fe::BufferHandle>>();
  holder.prepare = [pool, held](fe::LifecycleContext&) {
    held->push_back(fe_test::make_filled(pool, 512));
    return fe::Status();
  };
  holder.on_destroy = [held, &destroyed] {
    held->clear();
    destroyed.fetch_add(1);
  };
  fe_test::add_type(registry, describe("t.holder", {}, {"out"}), holder);

  fe_test::NodeHooks failing;
  failing.prepare = [](fe::LifecycleContext&) {
    return fe::Status(fe::StatusCode::Unavailable, "camera missing");
  };
  failing.on_destroy = [&destroyed] { destroyed.fetch_add(1); };
  fe_test::add_type(registry, describe("t.fail_prepare", {"in"}, {}), failing);
  (void)created;

  fe::GraphBuilder builder("prep", registry);
  builder.add_node("hold", "t.holder")
      .add_node("cam", "t.fail_prepare")
      .connect({"hold", "out"}, {"cam", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);
  const auto engine = fe_test::make_engine();

  fe::Result<std::unique_ptr<fe::GraphInstance>> instance = engine->instantiate(graph);
  REQUIRE_FALSE(instance.ok());
  CHECK(instance.status().code() == fe::StatusCode::Unavailable);
  CHECK(instance.status().message() ==
        "graph 'prep': node 'cam' (type t.fail_prepare) prepare failed: camera missing");
  CHECK(destroyed.load() == 2);
  CHECK(pool.stats().in_use_blocks == 0);

  // Engine::run_single_shot reports the same failure.
  CHECK(engine->run_single_shot(graph, {}).status().code() == fe::StatusCode::Unavailable);
  CHECK(pool.stats().in_use_blocks == 0);
}

TEST_CASE("process failure fails the run, stops nodes with Abort and releases queued buffers") {
  fe::NodeRegistry registry;
  const fe::BufferPool pool = fe_test::make_pool(256, 64);
  std::atomic<int> aborts{0};

  fe_test::NodeHooks source;
  auto next = std::make_shared<int>(0);
  source.start = [next](fe::LifecycleContext&) {
    *next = 0;
    return fe::Status();
  };
  source.process = [pool, next](fe::ProcessContext& ctx) {
    fe::Packet packet = fe_test::seq_packet(static_cast<std::uint64_t>((*next)++));
    FE_RETURN_IF_ERROR(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, 128))));
    FE_RETURN_IF_ERROR(ctx.emit(0, std::move(packet)));
    if (*next == 30) {
      ctx.source_done();
    }
    return fe::Status();
  };
  source.stop = [&aborts](fe::LifecycleContext&, fe::StopMode mode) {
    aborts.fetch_add(mode == fe::StopMode::Abort ? 1 : 0);
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.pool_source", {}, {"out"}), source);

  fe_test::NodeHooks sink;
  sink.process = [](fe::ProcessContext& ctx) {
    if (ctx.input(0)->header().sequence == 5) {
      return fe::Status(fe::StatusCode::DataLoss, "bad frame");
    }
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.fail_sink", {"in"}, {}), sink);

  fe::GraphBuilder builder("failing", registry);
  builder.add_node("src", "t.pool_source")
      .add_node("sink", "t.fail_sink")
      .connect({"src", "out"}, {"sink", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 8));
  const auto engine = fe_test::make_engine();
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
      engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  const fe::Result<fe::SingleShotResult> result = (*instance)->run_single_shot({});
  REQUIRE_FALSE(result.ok());
  CHECK(result.status().code() == fe::StatusCode::DataLoss);
  CHECK(result.status().message() ==
        "graph 'failing': node 'sink' (type t.fail_sink) process failed: bad frame");
  CHECK(aborts.load() == 1);
  CHECK(pool.stats().in_use_blocks == 0);
  for (const fe::EdgeMetrics& edge : (*instance)->edge_metrics()) {
    CHECK(edge.depth == 0);
    CHECK(edge.staged == 0);
  }

  // The instance can run again after a failure.
  CHECK((*instance)->run_single_shot({}).status().code() == fe::StatusCode::DataLoss);
  CHECK(pool.stats().in_use_blocks == 0);
}

TEST_CASE("start failure stops the nodes already started") {
  fe::NodeRegistry registry;
  fe_test::Recorder<std::string> events;
  fe_test::NodeHooks ok_node;
  ok_node.process = [](fe::ProcessContext& ctx) {
    ctx.source_done();
    return fe::Status();
  };
  ok_node.stop = [&events](fe::LifecycleContext&, fe::StopMode mode) {
    events.add(mode == fe::StopMode::Abort ? "stop:abort" : "stop:other");
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.ok", {}, {"out"}), ok_node);
  fe_test::NodeHooks bad_start;
  bad_start.start = [](fe::LifecycleContext&) {
    return fe::Status(fe::StatusCode::Unavailable, "device busy");
  };
  fe_test::add_type(registry, describe("t.bad_start", {"in"}, {}), bad_start);

  fe::GraphBuilder builder("start", registry);
  builder.add_node("a", "t.ok").add_node("b", "t.bad_start").connect({"a", "out"}, {"b", "in"});
  const auto engine = fe_test::make_engine();
  const fe::Result<fe::SingleShotResult> result =
      engine->run_single_shot(fe_test::build(builder), {});
  CHECK(result.status().code() == fe::StatusCode::Unavailable);
  CHECK(result.status().message().find("node 'b' (type t.bad_start) start failed: device busy") !=
        std::string::npos);
  CHECK(events.values() == std::vector<std::string>{"stop:abort"});
}

TEST_CASE("graph inputs feed SingleShot runs and outputs are collected and bounded") {
  fe::NodeRegistry registry;
  fe_test::NodeHooks pass;
  pass.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
  fe_test::add_type(registry, describe("t.pass", {"in"}, {"out"}), pass);
  fe::GraphBuilder builder("io", registry);
  builder.add_node("p", "t.pass")
      .add_input("frames", {"p", "in"})
      .add_output("result", {"p", "out"});
  const fe::GraphRevision graph = fe_test::build(builder);
  const auto engine = fe_test::make_engine();

  fe::SingleShotRequest request;
  request.inputs["frames"] = fe_test::seq_packets(40);
  fe::Result<fe::SingleShotResult> result = engine->run_single_shot(graph, std::move(request));
  REQUIRE(result.ok());
  std::vector<std::uint64_t> expected;
  for (std::uint64_t i = 0; i < 40; ++i) {
    expected.push_back(i);
  }
  CHECK(fe_test::sequences(result->outputs["result"]) == expected);

  fe::SingleShotRequest empty;
  result = engine->run_single_shot(graph, std::move(empty));
  REQUIRE(result.ok());
  CHECK(result->outputs["result"].empty());

  fe::SingleShotRequest unknown;
  unknown.inputs["nope"] = fe_test::seq_packets(1);
  CHECK(engine->run_single_shot(graph, std::move(unknown)).status().code() ==
        fe::StatusCode::InvalidArgument);

  fe::SingleShotRequest too_many;
  too_many.inputs["frames"] = fe_test::seq_packets(10);
  too_many.max_output_packets = 3;
  const fe::Status status = engine->run_single_shot(graph, std::move(too_many)).status();
  CHECK(status.code() == fe::StatusCode::ResourceExhausted);
  CHECK(status.message().find("graph output 'result' exceeded max_output_packets (3)") !=
        std::string::npos);
}

TEST_CASE("a source starved by backpressure from a node that cannot match is reported as a stall") {
  fe_test::Recorder<SinkRecord> sink_log;
  const auto registry = basic_registry(sink_log);
  fe::GraphBuilder builder("stall", *registry);
  builder.add_node("a", "t.counter_source", source_options(5, 1))
      .add_node("b", "t.counter_source", source_options(1, 1))
      .add_node("j", "t.join")
      .connect({"a", "out"}, {"j", "left"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 1))
      .connect({"b", "out"}, {"j", "right"});
  const auto engine = fe_test::make_engine();
  const fe::Status status = engine->run_single_shot(fe_test::build(builder), {}).status();
  INFO(status.to_string());
  CHECK(status.code() == fe::StatusCode::Aborted);
  CHECK(status.message().find("source node 'a' cannot make progress: edge 'a.out->j.left' is full "
                              "(Block) and its consumer 'j' cannot form an activation") !=
        std::string::npos);
}

TEST_CASE("cancel() stops an active run, notifies nodes and stops them Immediate") {
  fe::NodeRegistry registry;
  fe_test::Gate entered;
  fe_test::Gate release;
  std::atomic<int> cancels{0};
  std::atomic<int> immediate_stops{0};
  fe_test::NodeHooks blocker;
  blocker.process = [&](fe::ProcessContext& ctx) {
    entered.open();
    release.wait();
    CHECK(ctx.cancelled());
    return fe::Status();
  };
  blocker.on_cancel = [&] {
    cancels.fetch_add(1);
    release.open();
  };
  blocker.stop = [&](fe::LifecycleContext&, fe::StopMode mode) {
    immediate_stops.fetch_add(mode == fe::StopMode::Immediate ? 1 : 0);
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.blocker", {"in"}, {}), blocker);
  fe::GraphBuilder builder("cancel", registry);
  builder.add_node("b", "t.blocker").add_input("in", {"b", "in"});
  const auto engine = fe_test::make_engine();
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
      engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());

  fe::Status status;
  std::thread runner([&] {
    fe::SingleShotRequest request;
    request.inputs["in"] = fe_test::seq_packets(5);
    status = (*instance)->run_single_shot(std::move(request)).status();
  });
  entered.wait();
  // A second run on the same instance is refused while the first is active.
  CHECK((*instance)->run_single_shot({}).status().code() == fe::StatusCode::FailedPrecondition);
  (*instance)->cancel();
  runner.join();
  CHECK(status.code() == fe::StatusCode::Cancelled);
  CHECK(cancels.load() == 1);
  CHECK(immediate_stops.load() == 1);
}

TEST_CASE("destroying the engine cancels active runs and drains before stopping workers") {
  fe::NodeRegistry registry;
  fe_test::Gate entered;
  fe_test::Gate release;
  fe_test::NodeHooks blocker;
  blocker.process = [&](fe::ProcessContext&) {
    entered.open();
    release.wait();
    return fe::Status();
  };
  blocker.on_cancel = [&] { release.open(); };
  fe_test::add_type(registry, describe("t.blocker", {"in"}, {}), blocker);
  fe::GraphBuilder builder("shutdown", registry);
  builder.add_node("b", "t.blocker").add_input("in", {"b", "in"});
  auto engine = fe_test::make_engine();
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
      engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());

  fe::Status status;
  std::thread runner([&] {
    fe::SingleShotRequest request;
    request.inputs["in"] = fe_test::seq_packets(3);
    status = (*instance)->run_single_shot(std::move(request)).status();
  });
  entered.wait();
  engine.reset();
  runner.join();
  CHECK(status.code() == fe::StatusCode::Cancelled);
  CHECK((*instance)->run_single_shot({}).status().code() == fe::StatusCode::FailedPrecondition);
}

TEST_CASE("execution domains: validation, unknown references and blocking declarations") {
  fe::NodeRegistry registry;
  fe_test::add_type(registry, describe("t.sink", {"in"}, {}), {});
  fe::NodeDescriptor blocking = describe("t.blocking", {"in"}, {});
  blocking.may_block = true;
  fe_test::add_type(registry, blocking, {});

  SUBCASE("engine options") {
    fe::EngineOptions restrict_options;
    restrict_options.domains.push_back(fe_test::domain("pinned", 1));
    restrict_options.domains.back().placement = fe::PlacementMode::Restrict;
    // Every allowed CPU, Fail policy: binds where the platform can, refused elsewhere.
    const auto restricted = fe::Engine::create(std::move(restrict_options));
    CHECK(restricted.ok() == fe::engine_capabilities().placement_restrict);
    if (!restricted.ok()) {
      CHECK(restricted.status().code() == fe::StatusCode::Unimplemented);
    }

    fe::EngineOptions duplicate;
    duplicate.domains = {fe_test::domain("io", 1), fe_test::domain("io", 2)};
    CHECK(fe::Engine::create(std::move(duplicate)).status().code() ==
          fe::StatusCode::InvalidArgument);

    fe::EngineOptions zero;
    zero.domains = {fe_test::domain("io", 0)};
    CHECK(fe::Engine::create(std::move(zero)).status().code() == fe::StatusCode::InvalidArgument);

    const auto engine = fe_test::make_engine();
    const fe::EngineCapabilities capabilities = engine->capabilities();
    CHECK(capabilities.placement_automatic);
    CHECK(capabilities.placement_restrict == fe::engine_capabilities().placement_restrict);
    CHECK(capabilities.cpu_metrics == fe::engine_capabilities().cpu_metrics);
  }
  SUBCASE("unknown domain on a DedicatedThread node") {
    fe_test::add_type(registry,
                      describe("t.dedicated", {"in"}, {}, fe::Concurrency::dedicated_thread()), {});
    fe::GraphBuilder builder("domains", registry);
    builder.add_node("d", "t.dedicated", fe_test::on_domain("gpu")).add_input("in", {"d", "in"});
    const auto engine = fe_test::make_engine();
    CHECK(engine->instantiate(fe_test::build(builder)).status().code() == fe::StatusCode::NotFound);
  }
  SUBCASE("unknown domain") {
    fe::GraphBuilder builder("domains", registry);
    builder.add_node("s", "t.sink", fe_test::on_domain("gpu")).add_input("in", {"s", "in"});
    const auto engine = fe_test::make_engine();
    const fe::Status status = engine->instantiate(fe_test::build(builder)).status();
    CHECK(status.code() == fe::StatusCode::NotFound);
    CHECK(status.message() == "graph 'domains': node 's': unknown execution domain 'gpu'");
  }
  SUBCASE("blocking node on a low-latency domain") {
    fe::EngineOptions options;
    options.domains.push_back(fe_test::domain("realtime", 1));
    options.domains.back().low_latency = true;
    const auto engine = fe_test::make_engine(std::move(options));

    fe::GraphBuilder builder("blocking", registry);
    builder.add_node("b", "t.blocking", fe_test::on_domain("realtime"))
        .add_input("in", {"b", "in"});
    const fe::Status status = engine->instantiate(fe_test::build(builder)).status();
    CHECK(status.code() == fe::StatusCode::FailedPrecondition);
    CHECK(status.message().find("may block and cannot run on low-latency domain 'realtime'") !=
          std::string::npos);

    fe::NodeOptions allowed = fe_test::on_domain("realtime");
    allowed.allow_blocking_on_low_latency = true;
    fe::GraphBuilder overridden("blocking", registry);
    overridden.add_node("b", "t.blocking", allowed).add_input("in", {"b", "in"});
    CHECK(engine->instantiate(fe_test::build(overridden)).ok());

    fe::GraphBuilder elsewhere("blocking", registry);
    elsewhere.add_node("b", "t.blocking").add_input("in", {"b", "in"});
    CHECK(engine->instantiate(fe_test::build(elsewhere)).ok());
  }
}

TEST_CASE("a node whose optional inputs are unconnected only gets its flush activation") {
  fe::NodeRegistry registry;
  std::atomic<int> processed{0};
  std::atomic<int> flushed{0};
  fe::NodeDescriptor descriptor = describe("t.optional", {"in"}, {});
  descriptor.inputs[0].required = false;
  fe_test::NodeHooks hooks;
  hooks.process = [&](fe::ProcessContext&) {
    processed.fetch_add(1);
    return fe::Status();
  };
  hooks.flush = [&](fe::ProcessContext&) {
    flushed.fetch_add(1);
    return fe::Status();
  };
  fe_test::add_type(registry, descriptor, hooks);
  fe::GraphBuilder builder("optional", registry);
  builder.add_node("o", "t.optional");
  const auto engine = fe_test::make_engine();
  REQUIRE(engine->run_single_shot(fe_test::build(builder), {}).ok());
  CHECK(processed.load() == 0);
  CHECK(flushed.load() == 1);
}

TEST_CASE("concurrent run_single_shot calls never overlap one run's Stop with the next Start") {
  fe::NodeRegistry registry;
  std::atomic<int> in_lifecycle{0};
  std::atomic<int> overlaps{0};
  std::atomic<int> starts{0};
  std::atomic<int> stops{0};
  const auto lifecycle_step = [&](std::atomic<int>& counter) {
    if (in_lifecycle.fetch_add(1) != 0) {
      overlaps.fetch_add(1);
    }
    for (int i = 0; i < 200; ++i) {
      std::this_thread::yield();
    }
    counter.fetch_add(1);
    in_lifecycle.fetch_sub(1);
  };
  fe_test::NodeHooks hooks;
  hooks.start = [&](fe::LifecycleContext&) {
    lifecycle_step(starts);
    return fe::Status();
  };
  hooks.stop = [&](fe::LifecycleContext&, fe::StopMode) {
    lifecycle_step(stops);
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.sink", {"in"}, {}), hooks);
  fe::GraphBuilder builder("reentry", registry);
  builder.add_node("s", "t.sink").add_input("in", {"s", "in"});
  const auto engine = fe_test::make_engine();
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
      engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());

  std::atomic<int> completed{0};
  std::atomic<int> refused{0};
  std::atomic<int> other{0};
  const auto caller = [&] {
    for (int i = 0; i < 100; ++i) {
      fe::SingleShotRequest request;
      request.inputs["in"] = fe_test::seq_packets(2);
      const fe::Status status = (*instance)->run_single_shot(std::move(request)).status();
      if (status.ok()) {
        completed.fetch_add(1);
      } else if (status.code() == fe::StatusCode::FailedPrecondition) {
        refused.fetch_add(1);
      } else {
        other.fetch_add(1);
      }
    }
  };
  std::thread first(caller);
  std::thread second(caller);
  first.join();
  second.join();
  CHECK(overlaps.load() == 0);
  CHECK(other.load() == 0);
  CHECK(completed.load() + refused.load() == 200);
  CHECK(starts.load() == completed.load());
  CHECK(stops.load() == completed.load());
}

TEST_CASE("domain and placement checks are available before an engine exists") {
  CHECK(fe::engine_capabilities().placement_automatic);
  CHECK(fe::validate_execution_domain(
            fe_test::domain_spec("io", 2, false, 0, fe::PlacementMode::Automatic))
            .ok());
  CHECK(fe::validate_execution_domain(
            fe_test::domain_spec("bad name", 1, false, 0, fe::PlacementMode::Automatic))
            .code() == fe::StatusCode::InvalidArgument);
  CHECK(fe::validate_execution_domain(
            fe_test::domain_spec("io", 0, false, 0, fe::PlacementMode::Automatic))
            .code() == fe::StatusCode::InvalidArgument);
  // Placement support is checked by Engine::create(), against the platform and machine.
  CHECK(fe::validate_execution_domain(
            fe_test::domain_spec("io", 1, false, 0, fe::PlacementMode::Restrict))
            .ok());
  CHECK(fe::default_domain_workers(3) == 3);
  CHECK(fe::default_domain_workers(0) >= 2);
  CHECK(fe::default_domain_workers(0) <= 8);

  const std::vector<fe::ExecutionDomainOptions> domains = {
      fe_test::domain_spec("default", 2, false, 0, fe::PlacementMode::Automatic),
      fe_test::domain_spec("rt", 1, true, 0, fe::PlacementMode::Automatic)};
  fe::NodeDescriptor blocking = describe("t.blocking", {"in"}, {});
  blocking.may_block = true;
  fe::NodeOptions on_rt;
  on_rt.domain = "rt";
  CHECK(fe::check_node_placement(blocking, {}, domains).ok());
  CHECK(fe::check_node_placement(blocking, on_rt, domains).code() ==
        fe::StatusCode::FailedPrecondition);
  on_rt.allow_blocking_on_low_latency = true;
  CHECK(fe::check_node_placement(blocking, on_rt, domains).ok());
  fe::NodeOptions on_io;
  on_io.domain = "io";
  CHECK(fe::check_node_placement(blocking, on_io, domains).code() == fe::StatusCode::NotFound);
  // A DedicatedThread node only needs a named domain to exist.
  fe::NodeDescriptor dedicated =
      describe("t.dedicated", {"in"}, {}, fe::Concurrency::dedicated_thread());
  dedicated.may_block = true;
  on_rt.allow_blocking_on_low_latency = false;
  CHECK(fe::check_node_placement(dedicated, on_rt, domains).ok());
  CHECK(fe::check_node_placement(dedicated, on_io, domains).code() == fe::StatusCode::NotFound);
}

TEST_CASE("destroying a graph instance immediately releases factories and validators") {
  // An engine worker finishing execute_activation() may briefly hold InstanceCore after
  // run_single_shot() returns; ~GraphInstance() must still drop all factory, validator and
  // GraphRevision references before returning so plugin unload and log sink teardown are safe.
  const auto engine = fe_test::make_engine();
  for (int i = 0; i < 50; ++i) {
    auto sentinel = std::make_shared<int>(i);
    const std::weak_ptr<int> watch = sentinel;
    {
      fe::NodeRegistry registry;
      fe::NodeDescriptor desc = describe("t.sentinel", {"in"}, {"out"});
      desc.validate_params = [sentinel](const fe::ParamSet&) { return fe::Status(); };
      fe_test::NodeHooks hooks;
      hooks.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
      REQUIRE(registry
                  .register_node(std::move(desc),
                                 [sentinel, hooks] {
                                   return std::unique_ptr<fe::Node>(new fe_test::LambdaNode(hooks));
                                 })
                  .ok());
      fe::GraphBuilder builder("sentinel", registry);
      builder.add_node("n", "t.sentinel")
          .add_input("in", {"n", "in"})
          .add_output("out", {"n", "out"});
      auto instance = engine->instantiate(fe_test::build(builder));
      REQUIRE(instance.ok());
      fe::SingleShotRequest request;
      request.inputs["in"] = fe_test::seq_packets(4);
      REQUIRE((*instance)->run_single_shot(std::move(request)).ok());
    }
    sentinel.reset();
    CHECK(watch.expired());
  }
}
