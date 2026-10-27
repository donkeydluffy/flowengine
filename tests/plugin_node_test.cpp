// Plugin node types inside the engine (FR-PLUGIN-001): the same node SDK semantics as local
// nodes in SingleShot, FiniteBatch and ContinuousStream runs, declared Input Groups,
// checkpoint and restore, operations, parameter validation, config transactions, and C++
// exceptions inside plugin code turned into a Status.
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/plugin_loader.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "stream_support.h"
#include "test_support.h"

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;

struct Plugins {
  fe::NodeRegistry registry;
  fe::PluginLoader loader{registry};

  Plugins() {
    const auto loaded = loader.load(FE_TEST_PLUGIN_PATH);
    INFO(loaded.status().to_string());
    REQUIRE(loaded.ok());
  }
};

fe::NodeOptions with_config(const std::string& id, std::int64_t value) {
  fe::NodeOptions options;
  options.config.set(id, value);
  return options;
}

std::int64_t metadata_int(const fe::Packet& packet, const char* key) {
  const auto* value = packet.metadata().get<std::int64_t>(key);
  REQUIRE(value != nullptr);
  return *value;
}

fe::OperationRecord invoke(fe::GraphInstance& instance, const std::string& node,
                           const std::string& operation, fe::ParamSet args = {}) {
  fe::OperationRequest request;
  request.node = node;
  request.operation = operation;
  request.args = std::move(args);
  auto record = instance.invoke_operation(request);
  INFO(record.status().to_string());
  REQUIRE(record.ok());
  return std::move(record).value();
}

}  // namespace

TEST_CASE("Plugin nodes run SingleShot with zero-copy payloads") {
  Plugins plugins;
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(4096, 8, &stats);

  fe::GraphBuilder builder("single", plugins.registry);
  builder.add_node("annotate", "fe.test.annotate")
      .add_node("counter", "fe.test.counter", with_config("scale", 2))
      .add_input("in", {"annotate", "in"})
      .connect({"annotate", "out"}, {"counter", "in"})
      .add_output("out", {"counter", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  INFO(instance.status().to_string());
  REQUIRE(instance.ok());

  fe::SingleShotRequest request;
  std::vector<const std::byte*> sent;
  for (std::uint64_t i = 0; i < 3; ++i) {
    fe::BufferHandle handle = fe_test::make_filled(pool, 4096);
    sent.push_back(handle.data());
    fe::Packet packet;
    packet.header().sequence = i + 1;
    REQUIRE(packet.add_payload(fe::BufferView(std::move(handle))).ok());
    request.inputs["in"].push_back(std::move(packet));
  }
  const auto result = (*instance)->run_single_shot(std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  const auto& out = result->outputs.at("out");
  REQUIRE(out.size() == 3);
  for (std::size_t i = 0; i < out.size(); ++i) {
    CHECK(metadata_int(*out[i], "fe.test.first") == 0);  // make_filled: byte 0 == 0
    CHECK(metadata_int(*out[i], "count") == static_cast<std::int64_t>(i + 1));
    // The payload crossed the boundary twice and is still the sender's buffer (annotate is
    // Reentrant, so outputs may be reordered: match them by sequence).
    REQUIRE(out[i]->payload_count() == 1);
    const std::uint64_t sequence = out[i]->header().sequence;
    REQUIRE((sequence >= 1 && sequence <= sent.size()));
    CHECK(out[i]->payload(0).data() == sent[sequence - 1]);
  }
  CHECK(metadata_int(*out.back(), "sum") == 2 * (1 + 2 + 3));
  CHECK(stats.snapshot().copies == 0);
}

TEST_CASE("Plugin nodes run FiniteBatch and ContinuousStream") {
  Plugins plugins;
  SUBCASE("FiniteBatch: a plugin source fills pooled buffers") {
    fe::GraphBuilder builder("batch", plugins.registry);
    builder.add_node("produce", "fe.test.produce", with_config("count", 20))
        .add_node("hold", "fe.test.hold")
        .add_node("counter", "fe.test.counter")
        .connect({"produce", "out"}, {"hold", "in"})
        .connect({"hold", "out"}, {"counter", "in"})
        .add_output("out", {"counter", "out"});
    auto engine = fe_test::make_engine();
    auto instance = engine->instantiate(fe_test::build(builder));
    REQUIRE(instance.ok());
    const auto result = (*instance)->run_finite_batch({});
    REQUIRE(result.ok());
    INFO(result->status.to_string());
    REQUIRE(result->status.ok());
    const auto& out = result->outputs.at("out");
    REQUIRE(out.size() == 20);
    CHECK(metadata_int(*out.back(), "count") == 20);
    CHECK(metadata_int(*out.back(), "sum") == 19 * 20 / 2);
    // Payload bytes were written by the plugin into the host pool.
    REQUIRE(out[5]->payload_count() == 1);
    CHECK(out[5]->payload(0).length() == 1024);
    CHECK(static_cast<int>(out[5]->payload(0).data()[100]) == 5);
    // Source positions reported through the ABI.
    REQUIRE(result->progress.sources.size() == 1);
    CHECK(result->progress.sources[0].position.offset == 20);
  }
  SUBCASE("ContinuousStream: stop while data flows") {
    fe::GraphBuilder builder("stream", plugins.registry);
    builder.add_node("produce", "fe.test.produce", with_config("count", 1'000'000'000))
        .add_node("forward", "fe.test.forward")
        .add_node("counter", "fe.test.counter")
        .connect({"produce", "out"}, {"forward", "in"})
        .connect({"forward", "out"}, {"counter", "in"})
        .add_output("out", {"counter", "out"});
    auto engine = fe_test::make_engine();
    auto instance = engine->instantiate(fe_test::build(builder));
    REQUIRE(instance.ok());
    std::atomic<std::int64_t> seen{0};
    fe::RunOptions options = fe_test::stream_options();
    options.on_output = [&](std::string_view, const fe::PacketRef& packet) {
      seen.store(*packet->metadata().get<std::int64_t>("count"));
    };
    REQUIRE((*instance)->start(std::move(options)).ok());
    REQUIRE(fe_test::eventually([&] { return seen.load() >= 50; }));
    REQUIRE((*instance)->stop().ok());
    const fe::RunResult result = fe_test::wait_result(**instance);
    INFO(result.status.to_string());
    CHECK(result.status.ok());
    CHECK(result.stop_mode == fe::StopMode::Graceful);
    // Every packet emitted before the graceful stop reached the counter.
    CHECK(seen.load() == static_cast<std::int64_t>(result.progress.sources[0].position.offset));
  }
}

TEST_CASE("A plugin node's declared Input Group matches like a local node's") {
  Plugins plugins;
  fe::GraphBuilder builder("join", plugins.registry);
  fe::NodeOptions join;
  fe::InputGroupConfig exact = fe::InputGroupConfig::exact_key({fe::PacketField::stream_key()});
  exact.missing = fe::MissingPolicy::DropIncomplete;
  join.input_groups["pair"] = exact;
  builder.add_node("join", "fe.test.join", join)
      .add_input("a", {"join", "a"})
      .add_input("b", {"join", "b"})
      .add_output("out", {"join", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  INFO(instance.status().to_string());
  REQUIRE(instance.ok());

  fe::SingleShotRequest request;
  // a: keys 1, 2, 3; b: keys 3, 1 (key 2 never completes).
  for (const std::uint64_t key : {1, 2, 3}) {
    fe::Packet packet = fe_test::seq_packet(key, key);
    request.inputs["a"].push_back(std::move(packet));
  }
  for (const std::uint64_t key : {3, 1}) {
    request.inputs["b"].push_back(fe_test::seq_packet(100 + key, key));
  }
  const auto result = (*instance)->run_single_shot(std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  const auto& out = result->outputs.at("out");
  REQUIRE(out.size() == 2);
  for (const fe::PacketRef& packet : out) {
    CHECK(metadata_int(*packet, "b_seq") ==
          static_cast<std::int64_t>(100 + packet->header().stream_key));
    const auto* group = packet->metadata().get<std::string>("group");
    REQUIRE(group != nullptr);
    CHECK(*group == "pair");
  }
  const auto metrics = (*instance)->input_group_metrics();
  REQUIRE(metrics.size() == 1);
  CHECK(metrics[0].matcher == fe::MatcherKind::ExactKey);
  CHECK(metrics[0].complete == 2);
}

TEST_CASE("Plugin state is checkpointed and restored") {
  Plugins plugins;
  fe::GraphBuilder builder("state", plugins.registry);
  builder.add_node("produce", "fe.test.produce", with_config("count", 1'000'000'000))
      .add_node("counter", "fe.test.counter")
      .connect({"produce", "out"}, {"counter", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);
  const std::shared_ptr<fe::StateStore> store = fe::make_memory_state_store();
  auto engine = fe_test::make_engine();

  std::string location;
  std::int64_t at_checkpoint = 0;
  {
    fe::InstanceOptions options;
    options.state_store = store;
    auto instance = engine->instantiate(graph, options);
    REQUIRE(instance.ok());
    REQUIRE((*instance)->start(fe_test::stream_options()).ok());
    REQUIRE(fe_test::eventually([&] {
      return std::get<std::int64_t>(
                 invoke(**instance, "counter", "get").result.entries().at("count")) >= 20;
    }));
    fe::CheckpointRequest request;
    request.timeout_ns = 30 * kSecond;
    const auto info = (*instance)->checkpoint(request);
    INFO(info.status().to_string());
    REQUIRE(info.ok());
    location = info->location;
    at_checkpoint = std::get<std::int64_t>(
        invoke(**instance, "counter", "get").result.entries().at("last_snapshot"));
    CHECK(at_checkpoint > 0);
    (void)(*instance)->stop(fe::StopRequest::abort());
    (void)fe_test::wait_result(**instance);
  }

  fe::InstanceOptions options;
  options.state_store = store;
  options.restore_from = location;
  auto restored = engine->instantiate(graph, options);
  INFO(restored.status().to_string());
  REQUIRE(restored.ok());
  const fe::OperationRecord record = invoke(**restored, "counter", "get");
  CHECK(std::get<std::int64_t>(record.result.entries().at("count")) == at_checkpoint);
  CHECK(std::get<bool>(record.result.entries().at("restored")));
}

TEST_CASE("Plugin operations, parameter validation and config transactions") {
  Plugins plugins;
  auto engine = fe_test::make_engine();

  SUBCASE("the plugin's semantic validator refuses a configuration") {
    fe::GraphBuilder builder("validate", plugins.registry);
    builder.add_node("counter", "fe.test.counter", with_config("scale", 13))
        .add_input("in", {"counter", "in"});
    const auto instance = engine->instantiate(fe_test::build(builder));
    CHECK(instance.status().code() == fe::StatusCode::InvalidArgument);
    CHECK(instance.status().message().find("scale 13 is unlucky") != std::string::npos);
  }

  fe::GraphBuilder builder("ops", plugins.registry);
  builder.add_node("counter", "fe.test.counter").add_input("in", {"counter", "in"});
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());

  SUBCASE("operations with arguments and results") {
    const fe::OperationRecord added =
        invoke(**instance, "counter", "add", fe::ParamSet().set("amount", std::int64_t{5}));
    CHECK(added.state == fe::OperationState::Succeeded);
    CHECK(std::get<std::int64_t>(added.result.entries().at("count")) == 5);
    // The engine checks declared arguments before the plugin runs.
    fe::OperationRequest bad;
    bad.node = "counter";
    bad.operation = "add";
    bad.args.set("amount", std::string("five"));
    CHECK((*instance)->invoke_operation(bad).status().code() == fe::StatusCode::InvalidArgument);
  }

  SUBCASE("prepare_update can veto a transaction; Hot updates apply") {
    fe::ConfigTransaction veto;
    veto.expected_epoch = (*instance)->config_epoch();
    veto.set["counter"].set("scale", std::int64_t{99});
    const auto refused = (*instance)->commit_config(veto);
    CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
    CHECK(refused.status().message().find("recalibration") != std::string::npos);
    CHECK((*instance)->config_epoch() == veto.expected_epoch);

    fe::ConfigTransaction hot = veto;
    hot.set["counter"].set("scale", std::int64_t{3});
    const auto committed = (*instance)->commit_config(hot);
    INFO(committed.status().to_string());
    REQUIRE(committed.ok());
    fe::SingleShotRequest request;
    request.inputs["in"].push_back(fe_test::seq_packet(4));
    // SingleShot needs an output to observe the scaled sum: read it through the node.
    const auto result = (*instance)->run_single_shot(std::move(request));
    REQUIRE(result.ok());
    CHECK(std::get<std::int64_t>(
              invoke(**instance, "counter", "get").result.entries().at("count")) == 1);
  }
}

TEST_CASE("A C++ exception inside plugin code becomes a Status") {
  Plugins plugins;
  fe::GraphBuilder builder("throw", plugins.registry);
  builder.add_node("throw", "fe.test.throw").add_input("in", {"throw", "in"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  fe::SingleShotRequest request;
  request.inputs["in"].push_back(fe_test::seq_packet(1));
  const auto result = (*instance)->run_single_shot(std::move(request));
  REQUIRE_FALSE(result.ok());
  INFO(result.status().to_string());
  CHECK(result.status().code() == fe::StatusCode::Internal);
  CHECK(result.status().message().find("exception: boom from plugin code") != std::string::npos);
  CHECK(result.status().message().find("plugin 'fe.test'") != std::string::npos);
  // The instance (and the process) survive: the next run works the same way.
  fe::SingleShotRequest again;
  again.inputs["in"].push_back(fe_test::seq_packet(2));
  CHECK((*instance)->run_single_shot(std::move(again)).status().code() == fe::StatusCode::Internal);
}

TEST_CASE("A plugin node reports its warmup through the warmup host extension") {
  Plugins plugins;
  fe::NodeOptions slow = with_config("warmup_ms", 100);
  slow.config.set("warmup_steps", std::int64_t{4});
  fe::GraphBuilder builder("warm", plugins.registry);
  builder.add_node("slow", "fe.test.slow", slow)
      .add_node("plain", "fe.test.forward")
      .add_input("in", {"slow", "in"})
      .add_input("in2", {"plain", "in"});
  auto engine = fe_test::make_engine();
  fe::SubscribeOptions options;
  options.kinds = fe::event_kind_bit(fe::EventKind::WarmupProgress);
  auto events = engine->subscribe(options);
  REQUIRE(events.ok());
  auto instance = engine->instantiate(fe_test::build(builder));
  INFO(instance.status().to_string());
  REQUIRE(instance.ok());

  for (const fe::NodeMetrics& m : (*instance)->node_metrics()) {
    if (m.id == "slow") {
      CHECK(m.warmup.state == fe::WarmupState::Done);
      CHECK(m.warmup.estimated_ns == 100'000'000);
      CHECK(m.warmup.done == 4);
      CHECK(m.warmup.total == 4);
      CHECK(m.warmup.elapsed_ns >= 100'000'000);
    } else {
      CHECK(m.warmup.state == fe::WarmupState::Unknown);  // reports nothing
    }
  }
  std::size_t published = 0;
  for (auto event = (*events)->poll(0); event.ok(); event = (*events)->poll(0)) {
    CHECK(event->node == "slow");
    ++published;
  }
  CHECK(published >= 2);
}

TEST_CASE("A plugin node learns its activation's deadline through the deadline host extension") {
  Plugins plugins;
  // A local source on the one worker of "solo" holds it 5 ms after each emit, so the plugin
  // node's activation, queued behind it, starts late.
  fe_test::NodeHooks hooks;
  auto next = std::make_shared<std::uint64_t>(0);
  hooks.start = [next](fe::LifecycleContext& /*ctx*/) {
    *next = 0;
    return fe::Status();
  };
  hooks.process = [next](fe::ProcessContext& ctx) {
    if (++*next == 2) {
      ctx.source_done();
    }
    const fe::Status emitted = ctx.emit(0, fe_test::seq_packet(*next));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return emitted;
  };
  fe_test::add_type(plugins.registry, fe_test::describe("t.slow", {}, {"out"}), hooks);
  fe::EngineOptions options;
  options.domains.push_back(fe_test::domain("solo", 1));
  auto engine = fe_test::make_engine(std::move(options));
  const auto run = [&](std::optional<fe::DeadlineHint> deadline) {
    fe::NodeOptions node = fe_test::on_domain("solo");
    node.deadline = deadline;
    fe::GraphBuilder builder("deadline", plugins.registry);
    builder.add_node("src", "t.slow", fe_test::on_domain("solo"))
        .add_node("d", "fe.test.deadline", node)
        .connect({"src", "out"}, {"d", "in"})
        .add_output("out", {"d", "out"});
    auto result = engine->run_single_shot(fe_test::build(builder), {});
    INFO(result.status().to_string());
    REQUIRE(result.ok());
    REQUIRE(result->outputs.at("out").size() == 2);
    return result->outputs.at("out");
  };
  // The type declares 5 ms and Degrade; the graph tightens the budget to 1 ms.
  for (const fe::PacketRef& out :
       run(fe::DeadlineHint{1'000'000, fe::DeadlineMissPolicy::Degrade})) {
    CHECK(metadata_int(*out, "has_deadline") == 1);
    CHECK(metadata_int(*out, "degraded") == 1);
    CHECK(metadata_int(*out, "lateness_ns") >= 3'000'000);
  }
  // Without a deadline the extension reports none.
  for (const fe::PacketRef& out : run(fe::DeadlineHint{})) {
    CHECK(metadata_int(*out, "has_deadline") == 0);
    CHECK(metadata_int(*out, "degraded") == 0);
    CHECK(metadata_int(*out, "lateness_ns") == 0);
  }
}
