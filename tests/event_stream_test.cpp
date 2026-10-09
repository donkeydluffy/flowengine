// Unified event stream (FR-OBS-012/013, NFR-STAB-003): every event kind on its trigger,
// filters, bounded queues with Gap markers, sampling and rate limits, replay, and a slow or
// leaving subscriber never holding up the data plane.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/run_plan.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "config_support.h"
#include "doctest/doctest.h"
#include "engine_support.h"
#include "finalize_support.h"
#include "run_support.h"
#include "stream_support.h"
#include "test_support.h"

namespace {

using fe_test::describe;

// Every event queued now (polls without waiting until the queue is empty).
std::vector<fe::Event> drain(fe::EventSubscription& subscription) {
  std::vector<fe::Event> events;
  for (;;) {
    fe::Result<fe::Event> event = subscription.poll(0);
    if (!event.ok()) {
      CHECK(event.status().code() == fe::StatusCode::DeadlineExceeded);
      return events;
    }
    events.push_back(std::move(event).value());
  }
}

std::unique_ptr<fe::EventSubscription> subscribe(fe::Engine& engine,
                                                 fe::SubscribeOptions options = {}) {
  fe::Result<std::unique_ptr<fe::EventSubscription>> subscription =
      engine.subscribe(std::move(options));
  INFO(subscription.status().to_string());
  REQUIRE(subscription.ok());
  return std::move(subscription).value();
}

std::vector<fe::Event> of_kind(const std::vector<fe::Event>& events, fe::EventKind kind) {
  std::vector<fe::Event> out;
  for (const fe::Event& event : events) {
    if (event.kind == kind) {
      out.push_back(event);
    }
  }
  return out;
}

fe::SubscribeOptions only(fe::EventKindMask kinds) {
  fe::SubscribeOptions options;
  options.kinds = kinds;
  return options;
}

// Graph input "in" -> "warn" (logs `level` for every packet, forwards) -> output "out".
fe::GraphRevision warning_graph(fe::NodeRegistry& registry, fe::LogLevel level = fe::LogLevel::Warn,
                                std::string name = "alerts") {
  fe_test::NodeHooks hooks;
  hooks.process = [level](fe::ProcessContext& ctx) {
    ctx.log(level, "packet " + std::to_string(ctx.input(0)->header().sequence));
    return ctx.emit(0, ctx.input_ref(0));
  };
  fe_test::add_type(registry, describe("t.warn", {"in"}, {"out"}), hooks);
  fe::GraphBuilder builder(std::move(name), registry);
  builder.add_node("warn", "t.warn")
      .add_input("in", {"warn", "in"})
      .add_output("out", {"warn", "out"});
  return fe_test::build(builder);
}

fe::SingleShotRequest packets(std::uint64_t count) {
  fe::SingleShotRequest request;
  request.inputs["in"] = fe_test::seq_packets(count);
  request.max_output_packets = count + 1;
  return request;
}

// A memory store whose writes fail while `failing` is set.
class FlakyStore final : public fe::StateStore {
 public:
  fe::Status write(std::string_view key, const fe::StateBlob& data) override {
    if (failing.load()) {
      return {fe::StatusCode::ResourceExhausted, "disk full"};
    }
    return inner_->write(key, data);
  }
  fe::Result<fe::StateBlob> read(std::string_view key) const override { return inner_->read(key); }
  fe::Status remove(std::string_view key) override { return inner_->remove(key); }
  fe::Result<std::vector<std::string>> list(std::string_view prefix) const override {
    return inner_->list(prefix);
  }

  std::atomic<bool> failing{false};

 private:
  std::shared_ptr<fe::StateStore> inner_ = fe::make_memory_state_store();
};

// Answers the "ping" operation.
class PingNode final : public fe::Node {
 public:
  fe::Status process(fe::ProcessContext& /*ctx*/) override { return {}; }
  fe::Status invoke(fe::OperationContext& /*ctx*/) override { return {}; }
};

// Discards log records (the tests read the event stream instead).
class QuietSink final : public fe::LogSink {
 public:
  void write(const fe::LogRecord& /*record*/) noexcept override {}
};

std::unique_ptr<fe::Engine> quiet_engine(fe::EngineOptions options = {}) {
  static QuietSink sink;
  options.hooks.log_sink = &sink;
  return fe_test::make_engine(std::move(options));
}

}  // namespace

TEST_CASE("graph run state changes are published in order with their context") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = warning_graph(registry, fe::LogLevel::Debug);
  const auto engine = quiet_engine();
  const auto events = subscribe(*engine, only(fe::event_kind_bit(fe::EventKind::RunStateChanged)));
  auto instance = fe_test::instantiate(*engine, graph);
  const fe::Result<fe::SingleShotResult> result = instance->run_single_shot(packets(3));
  REQUIRE(result.ok());

  const std::vector<fe::Event> seen = drain(*events);
  REQUIRE(seen.size() >= 3);
  CHECK(seen.front().run_state == fe::RunState::Starting);
  CHECK(seen.back().run_state == fe::RunState::Completed);
  for (std::size_t i = 0; i < seen.size(); ++i) {
    CHECK(seen[i].kind == fe::EventKind::RunStateChanged);
    CHECK(seen[i].graph == "alerts");
    CHECK(seen[i].run_id == result->stats.run_id);
    CHECK(seen[i].run_mode == fe::RunMode::SingleShot);
    CHECK(seen[i].config_epoch == 1);
    CHECK(seen[i].error.ok());
    if (i > 0) {
      CHECK(seen[i].sequence > seen[i - 1].sequence);
    }
  }
}

TEST_CASE("the Run Plan audit trail, Finalize freeze included, feeds the stream") {
  fe_test::ScratchDir dir;
  fe::NodeRegistry registry;
  auto script = std::make_shared<fe_test::FreezeScript>(fe_test::make_pool(256, 64));
  fe_test::register_freeze_types(registry, script, false);
  const auto engine = quiet_engine(fe_test::artifact_engine(dir));
  const auto events = subscribe(*engine, only(fe::event_kind_bit(fe::EventKind::RunPlan) |
                                              fe::event_kind_bit(fe::EventKind::RunStateChanged)));
  const fe::RunPlan plan =
      fe_test::build_plan(fe_test::freeze_plan(registry, fe::RunMode::FiniteBatch));
  const fe::PlanRunResult result = fe_test::run_to_end(*engine, plan);
  REQUIRE(result.outcome == fe::RunOutcome::Succeeded);

  const std::vector<fe::Event> seen = drain(*events);
  std::vector<fe::RunEventKind> trail;
  for (const fe::Event& event : of_kind(seen, fe::EventKind::RunPlan)) {
    REQUIRE(event.run_event.has_value());
    CHECK(event.plan_run_id == result.run_id);
    CHECK(event.component == "run");
    trail.push_back(event.run_event->kind);
  }
  // The stream carries the same records as the Run's own trail, in the same order.
  REQUIRE(trail.size() == result.events.size());
  for (std::size_t i = 0; i < trail.size(); ++i) {
    CHECK(trail[i] == result.events[i].kind);
  }
  const auto has = [&trail](fe::RunEventKind kind) {
    return std::find(trail.begin(), trail.end(), kind) != trail.end();
  };
  CHECK(has(fe::RunEventKind::RunStarted));
  CHECK(has(fe::RunEventKind::FreezePrepared));
  CHECK(has(fe::RunEventKind::FreezeCommitted));
  CHECK(has(fe::RunEventKind::RunFinished));

  // The phases' graph runs are tagged with the Run and the phase.
  bool main_completed = false;
  for (const fe::Event& event : of_kind(seen, fe::EventKind::RunStateChanged)) {
    CHECK(event.plan_run_id == result.run_id);
    REQUIRE(event.phase.has_value());
    main_completed =
        main_completed || (*event.phase == fe::PhaseKind::Main && event.graph == "scan" &&
                           event.run_state == fe::RunState::Completed);
  }
  CHECK(main_completed);
}

TEST_CASE("warnings become alerts with their log context; lower levels do not") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = warning_graph(registry);
  fe::NodeRegistry quiet_registry;
  const fe::GraphRevision quiet = warning_graph(quiet_registry, fe::LogLevel::Info, "quiet");
  const auto engine = quiet_engine();
  const auto events = subscribe(*engine, only(fe::event_kind_bit(fe::EventKind::Alert)));

  auto noisy = fe_test::instantiate(*engine, graph);
  fe::SingleShotRequest request;
  fe::Packet packet = fe_test::seq_packet(5);
  packet.header().packet_id = 11;
  request.inputs["in"].push_back(std::move(packet));
  const fe::Result<fe::SingleShotResult> result = noisy->run_single_shot(std::move(request));
  REQUIRE(result.ok());
  auto calm = fe_test::instantiate(*engine, quiet);
  REQUIRE(calm->run_single_shot(packets(3)).ok());

  const std::vector<fe::Event> seen = drain(*events);
  REQUIRE(seen.size() == 1);
  const fe::Event& alert = seen.front();
  CHECK(alert.kind == fe::EventKind::Alert);
  CHECK(alert.severity == fe::LogLevel::Warn);
  CHECK(alert.message == "packet 5");
  CHECK(alert.component == "warn");
  CHECK(alert.graph == "alerts");
  CHECK(alert.node == "warn");
  CHECK(alert.run_id == result->stats.run_id);
  CHECK(alert.config_epoch == 1);
  CHECK(alert.has_packet);
  CHECK(alert.packet_id == 11);
  CHECK(alert.packet_sequence == 5);
}

TEST_CASE("config commits and rejected transactions (Epoch Conflict) are published") {
  fe_test::ConfigProbe probe;
  fe::NodeRegistry registry;
  fe_test::register_config_types(registry, probe);
  const auto engine = quiet_engine();
  const auto events = subscribe(*engine, only(fe::event_kind_bit(fe::EventKind::ConfigCommitted) |
                                              fe::event_kind_bit(fe::EventKind::ConfigRejected)));
  auto instance = fe_test::instantiate(*engine, fe_test::chain_graph(registry));
  const fe::Result<fe::ConfigCommit> commit =
      instance->commit_config(fe_test::gains(1, 2, 3, fe::EffectBoundary::NextPacket));
  INFO(commit.status().to_string());
  REQUIRE(commit.ok());
  const fe::Status conflict =
      instance->commit_config(fe_test::gains(1, 4, 5, fe::EffectBoundary::NextPacket)).status();
  REQUIRE(conflict.code() == fe::StatusCode::EpochConflict);

  const std::vector<fe::Event> seen = drain(*events);
  REQUIRE(seen.size() == 2);
  CHECK(seen[0].kind == fe::EventKind::ConfigCommitted);
  REQUIRE(seen[0].config.has_value());
  CHECK(seen[0].config->epoch == commit->epoch);
  CHECK(seen[0].config->nodes == commit->nodes);
  CHECK(seen[0].config_epoch == commit->epoch);
  CHECK(seen[0].graph == "chain");
  CHECK(seen[1].kind == fe::EventKind::ConfigRejected);
  CHECK(seen[1].error.code() == fe::StatusCode::EpochConflict);
  CHECK(seen[1].severity == fe::LogLevel::Warn);
  CHECK(seen[1].config_epoch == commit->epoch);
}

TEST_CASE("operations are published when invoked and when they end") {
  fe::NodeRegistry registry;
  fe::NodeDescriptor descriptor = describe("t.op", {}, {});
  fe::OperationDescriptor ping;
  ping.id = "ping";
  descriptor.operations = {ping};
  REQUIRE(registry.register_node(descriptor, [] { return std::make_unique<PingNode>(); }).ok());
  fe::GraphBuilder builder("ops", registry);
  builder.add_node("target", "t.op");
  const auto engine = quiet_engine();
  const auto events = subscribe(*engine, only(fe::event_kind_bit(fe::EventKind::Operation)));
  auto instance = fe_test::instantiate(*engine, fe_test::build(builder));
  fe::OperationRequest request;
  request.node = "target";
  request.operation = "ping";
  request.caller = "tester";
  const fe::Result<fe::OperationRecord> record = instance->invoke_operation(request);
  REQUIRE(record.ok());
  REQUIRE(record->state == fe::OperationState::Succeeded);

  const std::vector<fe::Event> seen = drain(*events);
  REQUIRE(seen.size() == 2);
  for (const fe::Event& event : seen) {
    REQUIRE(event.operation.has_value());
    CHECK(event.operation->id == record->id);
    CHECK(event.operation->caller == "tester");
    CHECK(event.node == "target");
    CHECK(event.graph == "ops");
  }
  CHECK(seen[0].operation->state == fe::OperationState::Running);
  CHECK(seen[1].operation->state == fe::OperationState::Succeeded);
}

TEST_CASE("CPU degradations at engine creation are replayed from the history") {
  fe::ExecutionDomainOptions rt;
  rt.name = "rt";
  rt.placement = fe::PlacementMode::Restrict;
  rt.cpus.logical_cpus = {4000};  // no such CPU on any test machine
  rt.on_placement_failure = fe::CpuFailurePolicy::IgnoreWithWarning;
  fe::EngineOptions options;
  options.domains.push_back(rt);
  const auto engine = quiet_engine(std::move(options));

  // A subscriber that does not replay sees nothing of it.
  const auto live = subscribe(*engine, only(fe::event_kind_bit(fe::EventKind::CpuDegraded)));
  CHECK(drain(*live).empty());

  fe::SubscribeOptions replay = only(fe::event_kind_bit(fe::EventKind::CpuDegraded));
  replay.replay = true;
  const auto history = subscribe(*engine, replay);
  const std::vector<fe::Event> seen = drain(*history);
  REQUIRE_FALSE(seen.empty());
  CHECK(seen.front().kind == fe::EventKind::CpuDegraded);
  CHECK(seen.front().domain == "rt");
  CHECK(seen.front().component == "cpu");
  CHECK(seen.front().severity == fe::LogLevel::Warn);
  CHECK(seen.front().message.find("IgnoreWithWarning") != std::string::npos);
}

TEST_CASE("checkpoints are published; a failing state store write is disk pressure") {
  fe_test::Observed observed;
  fe::NodeRegistry registry;
  fe_test::SourceSpec spec;
  spec.pause = std::chrono::microseconds(200);
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe_test::add_sink_type(registry, "t.sink", observed);
  fe::GraphBuilder builder("stream", registry);
  builder.add_node("src", "t.source")
      .add_node("sink", "t.sink")
      .connect({"src", "out"}, {"sink", "in"});
  auto store = std::make_shared<FlakyStore>();
  fe::EngineOptions options;
  options.state_store = store;
  const auto engine = quiet_engine(std::move(options));
  const auto events = subscribe(*engine, only(fe::event_kind_bit(fe::EventKind::Checkpoint) |
                                              fe::event_kind_bit(fe::EventKind::DiskPressure)));
  auto instance = fe_test::instantiate(*engine, fe_test::build(builder));
  REQUIRE(instance->start(fe_test::stream_options()).ok());
  REQUIRE(fe_test::eventually([&] { return observed.sunk.load() > 3; }));

  const fe::Result<fe::CheckpointInfo> committed = instance->checkpoint();
  INFO(committed.status().to_string());
  REQUIRE(committed.ok());
  store->failing.store(true);
  const fe::Result<fe::CheckpointInfo> failed = instance->checkpoint();
  CHECK(failed.status().code() == fe::StatusCode::ResourceExhausted);
  REQUIRE(instance->stop(fe::StopRequest::immediate()).ok());
  (void)fe_test::wait_result(*instance);

  const std::vector<fe::Event> seen = drain(*events);
  const std::vector<fe::Event> checkpoints = of_kind(seen, fe::EventKind::Checkpoint);
  REQUIRE(checkpoints.size() == 2);
  REQUIRE(checkpoints[0].checkpoint.has_value());
  CHECK(checkpoints[0].checkpoint->id == committed->id);
  CHECK(checkpoints[0].graph == "stream");
  CHECK(checkpoints[0].run_id == committed->run_id);
  CHECK(checkpoints[0].error.ok());
  CHECK_FALSE(checkpoints[1].checkpoint.has_value());
  CHECK(checkpoints[1].error.code() == fe::StatusCode::ResourceExhausted);
  const std::vector<fe::Event> pressure = of_kind(seen, fe::EventKind::DiskPressure);
  REQUIRE_FALSE(pressure.empty());
  CHECK(pressure.front().component == "state_store");
  CHECK(pressure.front().graph == "stream");
  CHECK(pressure.front().error.code() == fe::StatusCode::ResourceExhausted);
  // The failure happened before the Checkpoint event that reports it.
  CHECK(pressure.front().sequence < checkpoints[1].sequence);
}

TEST_CASE("a spill file that cannot be written is disk pressure") {
  fe_test::ScratchDir dir;
  fe::NodeRegistry registry;
  fe_test::NodeHooks slow;
  slow.process = [](fe::ProcessContext& /*ctx*/) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.slow", {"in"}, {}), slow);
  fe::GraphBuilder builder("spilling", registry);
  builder.add_node("sink", "t.slow")
      .add_input("in", {"sink", "in"},
                 fe::EdgeOptions::with_policy(fe::QueueFullPolicy::SpillToDisk, 1));
  fe::EngineOptions options;
  options.spill_directory = dir.path() + "/missing/deeper";  // never created
  const auto engine = quiet_engine(std::move(options));
  const auto events = subscribe(*engine, only(fe::event_kind_bit(fe::EventKind::DiskPressure)));
  auto instance = fe_test::instantiate(*engine, fe_test::build(builder));
  const fe::Result<fe::SingleShotResult> result = instance->run_single_shot(packets(20));
  CHECK_FALSE(result.ok());

  const std::vector<fe::Event> seen = drain(*events);
  REQUIRE_FALSE(seen.empty());
  CHECK(seen.front().component == "spill");
  CHECK(seen.front().graph == "spilling");
  CHECK(seen.front().severity == fe::LogLevel::Error);
  CHECK_FALSE(seen.front().error.ok());
}

TEST_CASE("subscriptions filter by kind, run, graph, node and severity") {
  fe::NodeRegistry registry;
  const fe::GraphRevision first = warning_graph(registry, fe::LogLevel::Warn, "first");
  fe::NodeRegistry other_registry;
  const fe::GraphRevision second = warning_graph(other_registry, fe::LogLevel::Error, "second");
  const auto engine = quiet_engine();

  auto a = fe_test::instantiate(*engine, first);
  const fe::Result<fe::SingleShotResult> warmup = a->run_single_shot(packets(1));
  REQUIRE(warmup.ok());
  const std::uint64_t next_run = warmup->stats.run_id + 1;

  fe::SubscribeOptions by_run;
  by_run.run_id = next_run;  // the next run of instance `a`
  const auto run_events = subscribe(*engine, by_run);
  fe::SubscribeOptions by_graph;
  by_graph.graph = "second";
  const auto graph_events = subscribe(*engine, by_graph);
  fe::SubscribeOptions errors;
  errors.min_severity = fe::LogLevel::Error;
  errors.kinds = fe::event_kind_bit(fe::EventKind::Alert);
  const auto error_events = subscribe(*engine, errors);
  fe::SubscribeOptions by_node;
  by_node.node = "nobody";
  const auto node_events = subscribe(*engine, by_node);

  const fe::Result<fe::SingleShotResult> run_a = a->run_single_shot(packets(2));
  REQUIRE(run_a.ok());
  REQUIRE(run_a->stats.run_id == next_run);
  auto b = fe_test::instantiate(*engine, second);
  REQUIRE(b->run_single_shot(packets(2)).ok());

  const std::vector<fe::Event> of_run = drain(*run_events);
  REQUIRE_FALSE(of_run.empty());
  for (const fe::Event& event : of_run) {
    CHECK(event.run_id == next_run);
    CHECK(event.graph == "first");
  }
  CHECK(of_kind(of_run, fe::EventKind::Alert).size() == 2);
  const std::vector<fe::Event> of_graph = drain(*graph_events);
  REQUIRE_FALSE(of_graph.empty());
  for (const fe::Event& event : of_graph) {
    CHECK(event.graph == "second");
  }
  const std::vector<fe::Event> severe = drain(*error_events);
  REQUIRE(severe.size() == 2);
  for (const fe::Event& event : severe) {
    CHECK(event.severity == fe::LogLevel::Error);
    CHECK(event.graph == "second");
  }
  CHECK(drain(*node_events).empty());
}

TEST_CASE("a full queue drops per its policy and reports the loss with a Gap marker") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = warning_graph(registry);
  const auto engine = quiet_engine();
  fe::SubscribeOptions oldest = only(fe::event_kind_bit(fe::EventKind::Alert));
  oldest.capacity = 4;
  fe::SubscribeOptions newest = oldest;
  newest.overflow = fe::EventOverflow::DropNewest;
  const auto keep_last = subscribe(*engine, oldest);
  const auto keep_first = subscribe(*engine, newest);
  auto instance = fe_test::instantiate(*engine, graph);
  REQUIRE(instance->run_single_shot(packets(10)).ok());

  // DropOldest: a Gap for the 6 lost events, then the 4 most recent.
  CHECK(keep_last->stats().dropped == 6);
  CHECK(keep_last->stats().queued == 4);
  std::vector<fe::Event> seen = drain(*keep_last);
  REQUIRE(seen.size() == 5);
  CHECK(seen[0].kind == fe::EventKind::Gap);
  CHECK(seen[0].dropped == 6);
  CHECK(seen[1].message == "packet 6");
  CHECK(seen[4].message == "packet 9");
  CHECK(keep_last->stats().delivered == 5);

  // DropNewest: the first 4, then a Gap for the 6 that did not fit.
  seen = drain(*keep_first);
  REQUIRE(seen.size() == 5);
  CHECK(seen[0].message == "packet 0");
  CHECK(seen[3].message == "packet 3");
  CHECK(seen[4].kind == fe::EventKind::Gap);
  CHECK(seen[4].dropped == 6);
  CHECK(keep_first->stats().dropped == 6);

  // The Gap is reported once; later events follow normally.
  REQUIRE(instance->run_single_shot(packets(1)).ok());
  seen = drain(*keep_first);
  REQUIRE(seen.size() == 1);
  CHECK(seen[0].message == "packet 0");
}

TEST_CASE("high-frequency kinds are sampled and rate limited") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = warning_graph(registry);
  const auto engine = quiet_engine();
  fe::SubscribeOptions sampled;
  sampled.sample_every = 10;
  const auto one_in_ten = subscribe(*engine, sampled);
  fe::SubscribeOptions limited;
  limited.max_rate = 1.0;
  limited.burst = 5;
  const auto bursty = subscribe(*engine, limited);
  auto instance = fe_test::instantiate(*engine, graph);
  const auto started = std::chrono::steady_clock::now();
  REQUIRE(instance->run_single_shot(packets(100)).ok());
  const double elapsed_s =
      std::chrono::duration<double>(std::chrono::steady_clock::now() - started).count();

  // Alerts are sampled; run state changes (not a sampled kind) all pass.
  const std::vector<fe::Event> sampled_events = drain(*one_in_ten);
  const std::vector<fe::Event> alerts = of_kind(sampled_events, fe::EventKind::Alert);
  REQUIRE(alerts.size() == 10);
  CHECK(alerts[0].message == "packet 0");
  CHECK(alerts[1].message == "packet 10");
  CHECK(one_in_ten->stats().sampled_out == 90);
  CHECK_FALSE(of_kind(sampled_events, fe::EventKind::RunStateChanged).empty());

  const std::vector<fe::Event> limited_events = of_kind(drain(*bursty), fe::EventKind::Alert);
  const auto allowed = static_cast<std::size_t>(5 + elapsed_s * 1.0) + 1;
  CHECK(limited_events.size() >= 5);
  CHECK(limited_events.size() <= allowed);
  CHECK(bursty->stats().rate_limited == 100 - limited_events.size());
  CHECK(bursty->stats().dropped == 0);
}

TEST_CASE("replay resumes after a sequence and reports what the history lost") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = warning_graph(registry, fe::LogLevel::Debug);
  fe::EngineOptions options;
  options.event_history = 3;
  const auto engine = quiet_engine(std::move(options));
  const auto everything = subscribe(*engine);
  auto instance = fe_test::instantiate(*engine, graph);
  for (int i = 0; i < 3; ++i) {
    REQUIRE(instance->run_single_shot(packets(1)).ok());
  }
  const std::vector<fe::Event> all = drain(*everything);
  REQUIRE(all.size() >= 7);

  // Resume after the third event: the history keeps the last 3, so a Gap covers the rest.
  fe::SubscribeOptions resume;
  resume.replay = true;
  resume.replay_after = all[2].sequence;
  const auto resumed = subscribe(*engine, resume);
  const std::vector<fe::Event> replayed = drain(*resumed);
  REQUIRE(replayed.size() == 4);
  CHECK(replayed[0].kind == fe::EventKind::Gap);
  CHECK(replayed[0].dropped == all.size() - 3 - 3);
  for (std::size_t i = 1; i < replayed.size(); ++i) {
    CHECK(replayed[i].sequence == all[all.size() - 4 + i].sequence);
  }

  // Resuming at the newest sequence replays nothing.
  resume.replay_after = all.back().sequence;
  const auto current = subscribe(*engine, resume);
  CHECK(drain(*current).empty());
}

TEST_CASE("bad subscription options are rejected") {
  const auto engine = quiet_engine();
  fe::SubscribeOptions options;
  options.capacity = 0;
  CHECK(engine->subscribe(options).status().code() == fe::StatusCode::InvalidArgument);
  options = {};
  options.sample_every = 0;
  CHECK(engine->subscribe(options).status().code() == fe::StatusCode::InvalidArgument);
  options = {};
  options.max_rate = -1.0;
  CHECK(engine->subscribe(options).status().code() == fe::StatusCode::InvalidArgument);
  options = {};
  options.burst = 0;
  CHECK(engine->subscribe(options).status().code() == fe::StatusCode::InvalidArgument);
}

TEST_CASE("poll waits, times out, and ends once the subscription or the engine is gone") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = warning_graph(registry);
  auto engine = quiet_engine();
  const auto events = subscribe(*engine, only(fe::event_kind_bit(fe::EventKind::Alert)));
  CHECK(events->poll(1'000'000).status().code() == fe::StatusCode::DeadlineExceeded);

  // A blocked poll() is woken by an event published on another thread.
  std::thread runner([&engine, &graph] {
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    auto instance = fe_test::instantiate(*engine, graph);
    REQUIRE(instance->run_single_shot(packets(1)).ok());
  });
  const fe::Result<fe::Event> woken = events->poll(fe::kWaitForever);
  runner.join();
  REQUIRE(woken.ok());
  CHECK(woken->message == "packet 0");

  const auto closed = subscribe(*engine);
  closed->close();
  CHECK(closed->poll(0).status().code() == fe::StatusCode::Cancelled);

  // Queued events survive the engine; then the subscription reports its end.
  auto instance = fe_test::instantiate(*engine, graph);
  REQUIRE(instance->run_single_shot(packets(1)).ok());
  instance.reset();
  engine.reset();
  REQUIRE(events->poll(0).ok());
  const fe::Result<fe::Event> end = events->poll(fe::kWaitForever);
  CHECK(end.status().code() == fe::StatusCode::Cancelled);
}

TEST_CASE("a stalled subscriber never holds up the data plane") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = warning_graph(registry);
  const auto engine = quiet_engine();
  fe::SubscribeOptions options;
  options.capacity = 1;
  const auto stalled = subscribe(*engine, options);  // never polled during the run
  auto instance = fe_test::instantiate(*engine, graph);
  const std::uint64_t count = fe_test::kSanitized ? 2'000 : 20'000;
  const auto started = std::chrono::steady_clock::now();
  const fe::Result<fe::SingleShotResult> result = instance->run_single_shot(packets(count));
  const auto elapsed = std::chrono::steady_clock::now() - started;
  REQUIRE(result.ok());
  CHECK(result->outputs.at("out").size() == count);
  CHECK(elapsed < std::chrono::seconds(30));
  // Everything but the newest event was dropped; the consumer learns it from the Gap.
  CHECK(stalled->stats().queued == 1);
  CHECK(stalled->stats().dropped >= count - 1);
  const fe::Result<fe::Event> first = stalled->poll(0);
  REQUIRE(first.ok());
  CHECK(first->kind == fe::EventKind::Gap);
}

TEST_CASE("subscribing and unsubscribing while events are published is safe") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = warning_graph(registry);
  const auto engine = quiet_engine();
  std::atomic<bool> done{false};
  std::thread churn([&engine, &done] {
    while (!done.load()) {
      fe::SubscribeOptions options;
      options.capacity = 8;
      fe::Result<std::unique_ptr<fe::EventSubscription>> subscription = engine->subscribe(options);
      REQUIRE(subscription.ok());
      (void)(*subscription)->poll(0);
      if ((*subscription)->stats().queued % 2 == 0) {
        (*subscription)->close();
      }
    }
  });
  std::vector<std::thread> runners;
  for (int r = 0; r < 2; ++r) {
    runners.emplace_back([&engine, &graph] {
      auto instance = fe_test::instantiate(*engine, graph);
      for (int i = 0; i < 20; ++i) {
        REQUIRE(instance->run_single_shot(packets(20)).ok());
      }
    });
  }
  for (std::thread& runner : runners) {
    runner.join();
  }
  done.store(true);
  churn.join();
}

TEST_CASE("a replay without a retained history reports the loss with a Gap") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = warning_graph(registry);
  fe::EngineOptions options;
  options.event_history = 0;
  const auto engine = quiet_engine(std::move(options));
  const auto live = subscribe(*engine);
  auto instance = fe_test::instantiate(*engine, graph);
  REQUIRE(instance->run_single_shot(packets(2)).ok());
  const std::vector<fe::Event> seen = drain(*live);
  REQUIRE_FALSE(seen.empty());

  fe::SubscribeOptions resume;
  resume.replay = true;
  const auto resumed = subscribe(*engine, resume);
  const std::vector<fe::Event> replayed = drain(*resumed);
  REQUIRE(replayed.size() == 1);
  CHECK(replayed[0].kind == fe::EventKind::Gap);
  CHECK(replayed[0].dropped == seen.back().sequence);
  // A replay's Gap is not queue overflow.
  CHECK(resumed->stats().dropped == 0);
}
