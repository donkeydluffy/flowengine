// Deadline Hint (FR-QOS-003): declaration and validation, earliest-deadline-first dispatch
// within an execution domain, and the miss policies Continue, Drop, Degrade and Fail with
// their metrics.
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "run_support.h"

namespace {

using fe::DeadlineHint;
using fe::DeadlineMissPolicy;
using fe_test::describe;

constexpr std::int64_t kMs = 1'000'000;
constexpr std::int64_t kLong = 60'000 * kMs;  // never missed in a test
constexpr std::uint64_t kPackets = 3;

// What a consumer saw of its activations' deadlines.
struct Seen {
  bool has_deadline = false;
  std::int64_t lateness_ns = 0;
  bool degraded = false;
};

// "t.slow_source": emits kPackets packets, one per activation, then holds the (only) worker
// for `hold` so the consumer's activation, queued behind it, starts at least that late.
void add_slow_source(fe::NodeRegistry& registry, std::chrono::milliseconds hold) {
  fe_test::NodeHooks hooks;
  auto next = std::make_shared<std::uint64_t>(0);
  hooks.start = [next](fe::LifecycleContext& /*ctx*/) {
    *next = 0;  // the counter is shared by the instances of the type, one run at a time
    return fe::Status();
  };
  hooks.process = [next, hold](fe::ProcessContext& ctx) {
    const std::uint64_t n = (*next)++;
    if (n + 1 == kPackets) {
      ctx.source_done();
    }
    const fe::Status emitted = ctx.emit(0, fe_test::seq_packet(n));
    std::this_thread::sleep_for(hold);
    return emitted;
  };
  fe_test::add_type(registry, describe("t.slow_source", {}, {"out"}), hooks);
}

// "t.consumer": records what each activation saw and forwards its input.
void add_consumer(fe::NodeRegistry& registry, fe_test::Recorder<Seen>& seen,
                  DeadlineHint declared = {}) {
  fe_test::NodeHooks hooks;
  hooks.process = [&seen](fe::ProcessContext& ctx) {
    seen.add({ctx.has_deadline(), ctx.lateness_ns(), ctx.degraded()});
    return ctx.emit(0, ctx.input_ref(0));
  };
  fe::NodeDescriptor descriptor = describe("t.consumer", {"in"}, {"out"});
  descriptor.deadline = declared;
  fe_test::add_type(registry, descriptor, hooks);
}

fe::NodeOptions solo(std::optional<DeadlineHint> deadline = std::nullopt) {
  fe::NodeOptions options = fe_test::on_domain("solo");
  options.deadline = deadline;
  return options;
}

fe::EngineOptions solo_engine() {
  fe::EngineOptions options;
  options.domains.push_back(fe_test::domain("solo", 1));
  return options;
}

// source -> consumer -> output "out", both on the one-worker domain "solo".
fe::GraphRevision late_graph(const fe::NodeRegistry& registry, fe::NodeOptions consumer,
                             std::int64_t edge_budget_ns = 0) {
  fe::EdgeOptions edge = fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 16);
  edge.latency_budget_ns = edge_budget_ns;
  fe::GraphBuilder builder("late", registry);
  builder.add_node("src", "t.slow_source", solo())
      .add_node("c", "t.consumer", std::move(consumer))
      .connect({"src", "out"}, {"c", "in"}, edge)
      .add_output("out", {"c", "out"});
  return fe_test::build(builder);
}

struct Outcome {
  fe::Result<fe::SingleShotResult> result = fe::Status();
  fe::NodeMetrics consumer;
};

Outcome run(const fe::GraphRevision& graph) {
  const auto engine = fe_test::make_engine(solo_engine());
  auto instance = engine->instantiate(graph);
  REQUIRE(instance.ok());
  Outcome out;
  out.result = (*instance)->run_single_shot({});
  for (const fe::NodeMetrics& node : (*instance)->node_metrics()) {
    if (node.id == "c") {
      out.consumer = node;
    }
  }
  return out;
}

std::size_t outputs(const Outcome& outcome) {
  REQUIRE(outcome.result.ok());
  const auto it = outcome.result->outputs.find("out");
  return it == outcome.result->outputs.end() ? 0 : it->second.size();
}

}  // namespace

TEST_CASE("Activations with a deadline run first within a domain; without, round-robin") {
  for (const bool with_deadline : {false, true}) {
    CAPTURE(with_deadline);
    fe::NodeRegistry registry;
    fe_test::Recorder<std::string> order;
    // One source activation emits to "a" first, then "b": both are queued behind it on the
    // one worker, "a" first.
    fe_test::NodeHooks source;
    source.process = [](fe::ProcessContext& ctx) {
      ctx.source_done();
      return ctx.emit(0, fe_test::seq_packet(0));
    };
    fe_test::add_type(registry, describe("t.source", {}, {"out"}), source);
    const auto tagged = [&order](std::string tag) {
      fe_test::NodeHooks hooks;
      hooks.process = [&order, tag](fe::ProcessContext& /*ctx*/) {
        order.add(tag);
        return fe::Status();
      };
      return hooks;
    };
    fe_test::add_type(registry, describe("t.a", {"in"}, {}), tagged("a"));
    fe_test::add_type(registry, describe("t.b", {"in"}, {}), tagged("b"));
    fe::GraphBuilder builder("edf", registry);
    builder.add_node("src", "t.source", solo())
        .add_node("a", "t.a", solo())
        .add_node("b", "t.b",
                  solo(with_deadline ? std::optional<DeadlineHint>({kLong, {}}) : std::nullopt))
        .connect({"src", "out"}, {"a", "in"})
        .connect({"src", "out"}, {"b", "in"});
    const auto engine = fe_test::make_engine(solo_engine());
    REQUIRE(engine->run_single_shot(fe_test::build(builder), {}).ok());
    const std::vector<std::string> expected =
        with_deadline ? std::vector<std::string>{"b", "a"} : std::vector<std::string>{"a", "b"};
    CHECK(order.values() == expected);
  }
}

TEST_CASE("Continue runs late activations and counts the misses") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  add_slow_source(registry, std::chrono::milliseconds(5));
  add_consumer(registry, seen);
  const Outcome outcome = run(late_graph(registry, solo(DeadlineHint{kMs, {}})));
  CHECK(outputs(outcome) == kPackets);
  REQUIRE(seen.size() == kPackets);
  for (const Seen& s : seen.values()) {
    CHECK(s.has_deadline);
    CHECK(s.lateness_ns >= 4 * kMs);  // queued 5 ms behind the source, 1 ms budget
    CHECK_FALSE(s.degraded);
  }
  const fe::DeadlineMetrics& m = outcome.consumer.deadline;
  CHECK(m.activations == kPackets);  // the flush activation has no deadline
  CHECK(m.misses == kPackets);
  CHECK(m.drops == 0);
  CHECK(m.degraded == 0);
  CHECK(m.max_lateness_ns >= static_cast<std::uint64_t>(4 * kMs));
  CHECK(m.total_lateness_ns >= m.max_lateness_ns);
  CHECK(outcome.consumer.activations == kPackets + 1);
}

TEST_CASE("On-time activations carry their deadline and are not misses") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  add_slow_source(registry, std::chrono::milliseconds(0));
  add_consumer(registry, seen);
  const Outcome outcome = run(late_graph(registry, solo(DeadlineHint{kLong, {}})));
  CHECK(outputs(outcome) == kPackets);
  for (const Seen& s : seen.values()) {
    CHECK(s.has_deadline);
    CHECK(s.lateness_ns == 0);
  }
  CHECK(outcome.consumer.deadline.activations == kPackets);
  CHECK(outcome.consumer.deadline.misses == 0);
  CHECK(outcome.consumer.deadline.max_lateness_ns == 0);
}

TEST_CASE("Drop skips late activations, releases their inputs and counts the drops") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  add_slow_source(registry, std::chrono::milliseconds(5));
  add_consumer(registry, seen);
  const Outcome outcome =
      run(late_graph(registry, solo(DeadlineHint{kMs, DeadlineMissPolicy::Drop})));
  CHECK(outputs(outcome) == 0);
  CHECK(seen.size() == 0);
  const fe::DeadlineMetrics& m = outcome.consumer.deadline;
  CHECK(m.misses == kPackets);
  CHECK(m.drops == kPackets);
  // Skipped activations did not run: only the flush counts as an activation.
  CHECK(outcome.consumer.activations == 1);
  CHECK(outcome.consumer.inputs == 0);
  CHECK(outcome.result->stats.unconsumed_packets == 0);
}

TEST_CASE("Degrade runs late activations and tells the node") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  add_slow_source(registry, std::chrono::milliseconds(5));
  add_consumer(registry, seen);
  const Outcome outcome =
      run(late_graph(registry, solo(DeadlineHint{kMs, DeadlineMissPolicy::Degrade})));
  CHECK(outputs(outcome) == kPackets);
  REQUIRE(seen.size() == kPackets);
  for (const Seen& s : seen.values()) {
    CHECK(s.degraded);
    CHECK(s.lateness_ns > 0);
  }
  CHECK(outcome.consumer.deadline.misses == kPackets);
  CHECK(outcome.consumer.deadline.degraded == kPackets);
  CHECK(outcome.consumer.deadline.drops == 0);
}

TEST_CASE("Fail fails the run with DeadlineExceeded naming the node") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  add_slow_source(registry, std::chrono::milliseconds(5));
  add_consumer(registry, seen);
  const Outcome outcome =
      run(late_graph(registry, solo(DeadlineHint{kMs, DeadlineMissPolicy::Fail})));
  REQUIRE_FALSE(outcome.result.ok());
  CHECK(outcome.result.status().code() == fe::StatusCode::DeadlineExceeded);
  const std::string message = outcome.result.status().message();
  CHECK(message.find("node 'c'") != std::string::npos);
  CHECK(message.find("missed its deadline") != std::string::npos);
  CHECK(seen.size() == 0);
  CHECK(outcome.consumer.deadline.misses >= 1);
}

TEST_CASE("An edge budget gives deadlines from the packet's arrival on the edge") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  add_slow_source(registry, std::chrono::milliseconds(5));
  add_consumer(registry, seen);
  // The node sets no budget of its own; the policy applies to the edge's deadlines.
  const Outcome dropped =
      run(late_graph(registry, solo(DeadlineHint{0, DeadlineMissPolicy::Drop}), kMs));
  CHECK(outputs(dropped) == 0);
  CHECK(dropped.consumer.deadline.drops == kPackets);
  // A roomy edge budget overrides a tight node budget for that edge's packets.
  const Outcome roomy =
      run(late_graph(registry, solo(DeadlineHint{kMs, DeadlineMissPolicy::Drop}), kLong));
  CHECK(outputs(roomy) == kPackets);
  CHECK(roomy.consumer.deadline.activations == kPackets);
  CHECK(roomy.consumer.deadline.misses == 0);
}

TEST_CASE("The type's Deadline Hint applies unless the graph overrides it") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  add_slow_source(registry, std::chrono::milliseconds(5));
  add_consumer(registry, seen, DeadlineHint{kMs, DeadlineMissPolicy::Drop});
  CHECK(outputs(run(late_graph(registry, solo()))) == 0);
  const Outcome overridden = run(late_graph(registry, solo(DeadlineHint{kLong, {}})));
  CHECK(outputs(overridden) == kPackets);
  CHECK(overridden.consumer.deadline.misses == 0);
  // A zero budget removes the type's: no deadline at all.
  const Outcome removed = run(late_graph(registry, solo(DeadlineHint{})));
  CHECK(outputs(removed) == kPackets);
  CHECK(removed.consumer.deadline.activations == 0);
  for (const Seen& s : seen.values()) {
    CHECK(s.lateness_ns == 0);
  }
}

TEST_CASE("A source's own budget counts from its dispatch") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  fe_test::NodeHooks hooks;
  hooks.process = [&seen](fe::ProcessContext& ctx) {
    seen.add({ctx.has_deadline(), ctx.lateness_ns(), ctx.degraded()});
    ctx.source_done();
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.once", {}, {"out"}), hooks);
  fe::GraphBuilder builder("source", registry);
  builder.add_node("s", "t.once", solo(DeadlineHint{kLong, DeadlineMissPolicy::Fail}));
  const auto engine = fe_test::make_engine(solo_engine());
  REQUIRE(engine->run_single_shot(fe_test::build(builder), {}).ok());
  REQUIRE(seen.size() == 1);
  CHECK(seen.values()[0].has_deadline);
  CHECK(seen.values()[0].lateness_ns == 0);
}

TEST_CASE("GraphBuilder rejects invalid Deadline Hints and edge budgets") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  add_slow_source(registry, std::chrono::milliseconds(0));
  add_consumer(registry, seen);
  const auto status_of = [&registry](fe::NodeOptions consumer, std::int64_t edge_budget,
                                     fe::NodeOptions source = {}) {
    fe::EdgeOptions edge;
    edge.latency_budget_ns = edge_budget;
    fe::GraphBuilder builder("bad", registry);
    builder.add_node("src", "t.slow_source", std::move(source))
        .add_node("c", "t.consumer", std::move(consumer))
        .connect({"src", "out"}, {"c", "in"}, edge);
    return builder.build().status();
  };
  const auto with = [](DeadlineHint hint) {
    fe::NodeOptions options;
    options.deadline = hint;
    return options;
  };
  CHECK(status_of({}, 0).ok());
  CHECK(status_of(with({kMs, DeadlineMissPolicy::Drop}), 0).ok());
  CHECK(status_of(with({0, DeadlineMissPolicy::Drop}), kMs).ok());

  const fe::Status negative = status_of(with({-1, {}}), 0);
  CHECK(negative.code() == fe::StatusCode::InvalidArgument);
  CHECK(negative.message().find("node 'c'") != std::string::npos);
  CHECK(negative.message().find("must not be negative") != std::string::npos);
  const fe::Status unknown = status_of(with({kMs, static_cast<DeadlineMissPolicy>(9)}), 0);
  CHECK(unknown.code() == fe::StatusCode::InvalidArgument);
  CHECK(unknown.message().find("unknown deadline miss policy") != std::string::npos);
  const fe::Status edge = status_of({}, -5);
  CHECK(edge.code() == fe::StatusCode::InvalidArgument);
  CHECK(edge.message().find("latency_budget_ns must not be negative") != std::string::npos);
  // A policy with no budget anywhere would never apply.
  const fe::Status unused = status_of(with({0, DeadlineMissPolicy::Fail}), 0);
  CHECK(unused.code() == fe::StatusCode::InvalidArgument);
  CHECK(unused.message().find("needs a deadline budget") != std::string::npos);
  // Drop on a source would only skip turns.
  const fe::Status source = status_of({}, 0, with({kMs, DeadlineMissPolicy::Drop}));
  CHECK(source.code() == fe::StatusCode::InvalidArgument);
  CHECK(source.message().find("Drop needs input ports") != std::string::npos);

  fe::GraphBuilder checked("bad", registry);
  checked.add_node("src", "t.slow_source").add_node("c", "t.consumer", with({-1, {}}));
  const std::vector<fe::GraphIssue> issues = checked.check();
  REQUIRE_FALSE(issues.empty());
  CHECK(issues.front().check == fe::GraphCheck::NodeOptions);
}

TEST_CASE("validate_descriptor checks a type's Deadline Hint") {
  fe::NodeDescriptor filter = describe("t.filter", {"in"}, {"out"});
  fe::NodeDescriptor source = describe("t.src", {}, {"out"});
  CHECK(fe::validate_descriptor(filter).ok());
  filter.deadline = {0, DeadlineMissPolicy::Drop};  // the graph's edges may give deadlines
  CHECK(fe::validate_descriptor(filter).ok());
  filter.deadline = {-1, {}};
  CHECK(fe::validate_descriptor(filter).code() == fe::StatusCode::InvalidArgument);
  filter.deadline = {kMs, static_cast<DeadlineMissPolicy>(4)};
  CHECK(fe::validate_descriptor(filter).code() == fe::StatusCode::InvalidArgument);
  source.deadline = {kMs, DeadlineMissPolicy::Drop};
  CHECK(fe::validate_descriptor(source).code() == fe::StatusCode::InvalidArgument);
  source.deadline = {0, DeadlineMissPolicy::Fail};
  CHECK(fe::validate_descriptor(source).code() == fe::StatusCode::InvalidArgument);
  source.deadline = {kMs, DeadlineMissPolicy::Fail};
  CHECK(fe::validate_descriptor(source).ok());
  CHECK(fe::deadline_miss_policy_name(DeadlineMissPolicy::Degrade) == "Degrade");
}

TEST_CASE(
    "On a domain active only in Main, deadlines order and miss in Main, nothing runs parked") {
  // "solo" (one worker) is active in Main only (FR-EXEC-004); Prepare runs on "default".
  fe::EngineOptions options;
  options.domains.push_back(fe_test::domain("solo", 1));
  options.domains.back().active_phases = {fe::PhaseKind::Main};
  const auto engine = fe_test::make_engine(std::move(options));
  const auto solo_metrics = [&engine] {
    for (const fe::DomainMetrics& m : engine->domain_metrics()) {
      if (m.name == "solo") {
        return m;
      }
    }
    FAIL("no domain solo");
    return fe::DomainMetrics{};
  };

  fe::NodeRegistry registry;
  fe::DomainMetrics in_prepare;
  fe_test::add_step_type(registry, "t.look", [&](fe::ProcessContext& /*ctx*/) {
    in_prepare = solo_metrics();
    return fe::Status();
  });
  // Main: one source activation emits to "a" (no deadline) then "b" (1 ms, Degrade) and holds
  // the only worker 5 ms, so both queue behind it, "a" first, and "b" starts late.
  fe_test::add_emitter_type(registry, "t.burst", [](fe::ProcessContext& ctx) {
    const fe::Status emitted = ctx.emit(0, fe_test::seq_packet(0));
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    return emitted;
  });
  fe_test::Recorder<std::string> order;
  fe_test::Recorder<Seen> seen_b;
  fe_test::NodeHooks a;
  a.process = [&order](fe::ProcessContext& /*ctx*/) {
    order.add("a");
    return fe::Status();
  };
  fe_test::NodeHooks b;
  b.process = [&order, &seen_b](fe::ProcessContext& ctx) {
    order.add("b");
    seen_b.add({ctx.has_deadline(), ctx.lateness_ns(), ctx.degraded()});
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.a", {"in"}, {}), a);
  fe_test::add_type(registry, describe("t.b", {"in"}, {}), b);
  fe::GraphBuilder main("main", registry);
  main.add_node("src", "t.burst", solo())
      .add_node("a", "t.a", solo())
      .add_node("b", "t.b", solo(DeadlineHint{kMs, DeadlineMissPolicy::Degrade}))
      .connect({"src", "out"}, {"a", "in"})
      .connect({"src", "out"}, {"b", "in"});
  fe::RunPlanBuilder plan("phased");
  plan.set_phase(fe::PhaseKind::Prepare, fe_test::step_graph(registry, "prep", "t.look"))
      .set_phase(fe::PhaseKind::Main, fe_test::build(main));
  const fe::PlanRunResult result = fe_test::run_to_end(*engine, fe_test::build_plan(plan));
  INFO(result.status.to_string());
  REQUIRE(result.outcome == fe::RunOutcome::Succeeded);

  // Parked in Prepare: no activation reached it.
  CHECK_FALSE(in_prepare.active);
  CHECK(in_prepare.activations == 0);
  // Main: earliest deadline first, and the miss applied its policy.
  CHECK(order.values() == std::vector<std::string>{"b", "a"});
  REQUIRE(seen_b.size() == 1);
  CHECK(seen_b.values()[0].has_deadline);
  CHECK(seen_b.values()[0].degraded);
  CHECK(seen_b.values()[0].lateness_ns >= 3 * kMs);
  // Parked again after Main, nothing queued or run since.
  const fe::DomainMetrics after = solo_metrics();
  CHECK_FALSE(after.active);
  CHECK(after.queued == 0);
  const std::uint64_t ran = after.activations;
  CHECK(ran >= 3);  // the source, "a" and "b" (and flushes)
  CHECK(solo_metrics().activations == ran);
}
