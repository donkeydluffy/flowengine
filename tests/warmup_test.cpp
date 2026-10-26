// Warmup reports (FR-NODE-014): a node reports its estimated duration and progress from
// warmup(); the engine publishes them as WarmupProgress events (coalesced) and keeps them in
// NodeMetrics::warmup; a node that reports nothing stays Unknown.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"

namespace {

using std::chrono::milliseconds;

// Every WarmupProgress event queued now.
std::vector<fe::Event> drain(fe::EventSubscription& subscription) {
  std::vector<fe::Event> events;
  for (;;) {
    fe::Result<fe::Event> event = subscription.poll(0);
    if (!event.ok()) {
      return events;
    }
    events.push_back(std::move(event).value());
  }
}

std::unique_ptr<fe::EventSubscription> watch(fe::Engine& engine) {
  fe::SubscribeOptions options;
  options.kinds = fe::event_kind_bit(fe::EventKind::WarmupProgress);
  fe::Result<std::unique_ptr<fe::EventSubscription>> subscription = engine.subscribe(options);
  REQUIRE(subscription.ok());
  return std::move(subscription).value();
}

fe::NodeMetrics metrics_of(const fe::GraphInstance& instance, const std::string& id) {
  for (const fe::NodeMetrics& m : instance.node_metrics()) {
    if (m.id == id) {
      return m;
    }
  }
  FAIL("no node " << id);
  return {};
}

// One node "w" of type "t.w" fed by graph input "in".
fe::GraphRevision graph_of(fe::NodeRegistry& registry, const fe_test::NodeHooks& hooks) {
  fe_test::add_type(registry, fe_test::describe("t.w", {"in"}, {}), hooks);
  fe::GraphBuilder builder("warm", registry);
  builder.add_node("w", "t.w").add_input("in", {"w", "in"});
  return fe_test::build(builder);
}

}  // namespace

TEST_CASE("A node's warmup estimate and progress reach the event stream and the metrics") {
  const auto engine = fe_test::make_engine();
  const auto events = watch(*engine);
  fe::NodeRegistry registry;
  fe_test::NodeHooks hooks;
  hooks.warmup = [](fe::LifecycleContext& ctx) {
    CHECK(ctx.report_warmup_estimate(2'000'000'000).ok());
    CHECK(ctx.report_warmup_progress(1, 4).ok());
    std::this_thread::sleep_for(milliseconds(300));  // past the event interval
    CHECK(ctx.report_warmup_progress(3, 4).ok());
    return fe::Status();
  };
  auto instance = engine->instantiate(graph_of(registry, hooks));
  REQUIRE(instance.ok());

  const std::vector<fe::Event> published = drain(*events);
  REQUIRE(published.size() == 3);  // the first report, one after the interval, the end of warmup()
  for (const fe::Event& event : published) {
    CHECK(event.kind == fe::EventKind::WarmupProgress);
    CHECK(event.node == "w");
    CHECK(event.graph == "warm");
    REQUIRE(event.warmup.has_value());
    CHECK(event.warmup->estimated_ns == 2'000'000'000);
  }
  CHECK(published[0].warmup->state == fe::WarmupState::Running);
  // The estimate came first; the progress right after it was coalesced into the next event.
  CHECK(published[0].warmup->total == 0);
  CHECK(published[0].warmup->fraction() < 0.0);
  CHECK(published[1].warmup->state == fe::WarmupState::Running);
  CHECK(published[1].warmup->done == 3);
  CHECK(published[1].warmup->fraction() == doctest::Approx(0.75));
  CHECK(published[2].warmup->state == fe::WarmupState::Done);
  CHECK(published[2].warmup->done == 4);
  CHECK(published[2].warmup->fraction() == doctest::Approx(1.0));
  CHECK(published[2].warmup->elapsed_ns >= 300'000'000);

  const fe::WarmupInfo warmup = metrics_of(**instance, "w").warmup;
  CHECK(warmup.state == fe::WarmupState::Done);
  CHECK(warmup.estimated_ns == 2'000'000'000);
  CHECK(warmup.done == 4);
  CHECK(warmup.total == 4);
  CHECK(warmup.elapsed_ns == published[2].warmup->elapsed_ns);  // fixed once warmup() returned
}

TEST_CASE("A chatty node cannot flood the event stream; the metrics keep the last report") {
  const auto engine = fe_test::make_engine();
  const auto events = watch(*engine);
  fe::NodeRegistry registry;
  fe_test::NodeHooks hooks;
  hooks.warmup = [](fe::LifecycleContext& ctx) {
    CHECK(ctx.report_warmup_estimate(1'000'000).ok());
    for (std::uint64_t i = 1; i <= 5000; ++i) {
      CHECK(ctx.report_warmup_progress(i, 5000).ok());
    }
    return fe::Status();
  };
  auto instance = engine->instantiate(graph_of(registry, hooks));
  REQUIRE(instance.ok());

  const std::vector<fe::Event> published = drain(*events);
  // The first report and the end; a slow machine may let one interval pass in between.
  CHECK(published.size() >= 2);
  CHECK(published.size() <= 4);
  REQUIRE(!published.empty());
  CHECK(published.front().warmup->estimated_ns == 1'000'000);
  CHECK(published.back().warmup->state == fe::WarmupState::Done);
  CHECK(published.back().warmup->done == 5000);
  CHECK(metrics_of(**instance, "w").warmup.done == 5000);
}

TEST_CASE("A node that reports nothing has an Unknown warmup and publishes no event") {
  const auto engine = fe_test::make_engine();
  const auto events = watch(*engine);
  fe::NodeRegistry registry;
  fe_test::NodeHooks hooks;
  hooks.warmup = [](fe::LifecycleContext&) {
    std::this_thread::sleep_for(milliseconds(5));
    return fe::Status();
  };
  auto instance = engine->instantiate(graph_of(registry, hooks));
  REQUIRE(instance.ok());

  CHECK(drain(*events).empty());
  const fe::WarmupInfo warmup = metrics_of(**instance, "w").warmup;
  CHECK(warmup.state == fe::WarmupState::Unknown);
  CHECK(warmup.estimated_ns == 0);
  CHECK(warmup.total == 0);
  CHECK(warmup.elapsed_ns == 0);
  CHECK(warmup.fraction() < 0.0);
}

TEST_CASE("Warmup reports are checked and accepted only while warmup() runs") {
  const auto engine = fe_test::make_engine();
  fe::NodeRegistry registry;
  const auto statuses = std::make_shared<std::vector<fe::Status>>();
  fe_test::NodeHooks hooks;
  hooks.prepare = [statuses](fe::LifecycleContext& ctx) {
    statuses->push_back(ctx.report_warmup_progress(1, 2));  // before warmup()
    return fe::Status();
  };
  hooks.warmup = [statuses](fe::LifecycleContext& ctx) {
    statuses->push_back(ctx.report_warmup_estimate(-1));
    statuses->push_back(ctx.report_warmup_progress(3, 2));
    statuses->push_back(ctx.report_warmup_progress(7, 0));  // total unknown
    return fe::Status();
  };
  hooks.start = [statuses](fe::LifecycleContext& ctx) {
    statuses->push_back(ctx.report_warmup_estimate(1));  // after warmup()
    return fe::Status();
  };
  auto instance = engine->instantiate(graph_of(registry, hooks));
  REQUIRE(instance.ok());
  fe::RunOptions run;
  run.mode = fe::RunMode::FiniteBatch;
  run.inputs["in"] = fe_test::seq_packets(1);
  run.on_output = [](std::string_view, const fe::PacketRef&) {};
  REQUIRE((*instance)->run_finite_batch(run).ok());

  REQUIRE(statuses->size() == 5);
  CHECK((*statuses)[0].code() == fe::StatusCode::FailedPrecondition);
  CHECK((*statuses)[1].code() == fe::StatusCode::InvalidArgument);
  CHECK((*statuses)[2].code() == fe::StatusCode::InvalidArgument);
  CHECK((*statuses)[3].ok());
  CHECK((*statuses)[4].code() == fe::StatusCode::FailedPrecondition);
  const fe::WarmupInfo warmup = metrics_of(**instance, "w").warmup;
  CHECK(warmup.state == fe::WarmupState::Done);  // only the accepted report counts
  CHECK(warmup.done == 7);
  CHECK(warmup.fraction() < 0.0);
}

TEST_CASE("A failed warmup publishes its last report as Failed") {
  const auto engine = fe_test::make_engine();
  const auto events = watch(*engine);
  fe::NodeRegistry registry;
  fe_test::NodeHooks hooks;
  hooks.warmup = [](fe::LifecycleContext& ctx) {
    CHECK(ctx.report_warmup_progress(2, 10).ok());
    return fe::Status(fe::StatusCode::Unavailable, "model file missing");
  };
  auto instance = engine->instantiate(graph_of(registry, hooks));
  CHECK(!instance.ok());

  const std::vector<fe::Event> published = drain(*events);
  REQUIRE(!published.empty());
  const fe::Event& last = published.back();
  REQUIRE(last.warmup.has_value());
  CHECK(last.warmup->state == fe::WarmupState::Failed);
  CHECK(last.warmup->done == 2);
  CHECK(last.severity == fe::LogLevel::Warn);
  CHECK(last.error.code() == fe::StatusCode::Unavailable);
}

TEST_CASE("A warmup that overruns its timeout publishes Failed, or Done under Warn") {
  const auto engine = fe_test::make_engine();
  const auto events = watch(*engine);
  fe::NodeRegistry registry;
  fe_test::NodeHooks hooks;
  hooks.warmup = [](fe::LifecycleContext& ctx) {
    CHECK(ctx.report_warmup_progress(1, 2).ok());
    std::this_thread::sleep_for(milliseconds(100));
    return fe::Status();  // the node itself succeeds
  };
  fe_test::add_type(registry, fe_test::describe("t.w", {"in"}, {}), hooks);
  fe::NodeOptions options;
  options.lifecycle.warmup_ns = 20'000'000;
  fe::GraphBuilder builder("warm", registry);
  builder.add_node("w", "t.w", options).add_input("in", {"w", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);

  SUBCASE("Fail: instantiation fails and so does the report") {
    auto instance = engine->instantiate(graph);
    REQUIRE(!instance.ok());
    CHECK(instance.status().code() == fe::StatusCode::DeadlineExceeded);
    const std::vector<fe::Event> published = drain(*events);
    REQUIRE(!published.empty());
    CHECK(published.back().warmup->state == fe::WarmupState::Failed);
    CHECK(published.back().error.code() == fe::StatusCode::DeadlineExceeded);
  }
  SUBCASE("Warn: the node's own result counts") {
    options.lifecycle.action = fe::TimeoutAction::Warn;
    fe::GraphBuilder warn("warm", registry);
    warn.add_node("w", "t.w", options).add_input("in", {"w", "in"});
    auto instance = engine->instantiate(fe_test::build(warn));
    REQUIRE(instance.ok());
    const std::vector<fe::Event> published = drain(*events);
    REQUIRE(!published.empty());
    CHECK(published.back().warmup->state == fe::WarmupState::Done);
  }
}

TEST_CASE("A Thread Service thread may report while warmup() runs") {
  const auto engine = fe_test::make_engine();
  fe::NodeRegistry registry;
  struct Shared {
    std::atomic<bool> go{false};
    std::atomic<int> reported{0};
    std::atomic<int> late_code{-1};
  };
  const auto shared = std::make_shared<Shared>();
  fe_test::NodeHooks hooks;
  hooks.prepare = [shared](fe::LifecycleContext& ctx) {
    fe::NodeThreadOptions options;
    options.name = "loader";
    // The thread keeps a copy of the context, as a model loader would.
    return ctx.start_thread(std::move(options), [shared, ctx](fe::ThreadContext& thread) {
      while (!shared->go.load() && !thread.stop_requested()) {
        std::this_thread::sleep_for(milliseconds(1));
      }
      for (std::uint64_t i = 1; i <= 10 && !thread.stop_requested(); ++i) {
        if (ctx.report_warmup_progress(i, 10).ok()) {
          ++shared->reported;
        }
      }
      shared->go = false;
      // Once the engine is done with warmup(), the window is closed.
      while (!shared->go.load() && !thread.stop_requested()) {
        std::this_thread::sleep_for(milliseconds(1));
      }
      shared->late_code = static_cast<int>(ctx.report_warmup_progress(1, 10).code());
    });
  };
  hooks.warmup = [shared](fe::LifecycleContext&) {
    shared->go = true;
    while (shared->reported.load() < 10) {
      std::this_thread::sleep_for(milliseconds(1));
    }
    return fe::Status();
  };
  auto instance = engine->instantiate(graph_of(registry, hooks));
  REQUIRE(instance.ok());
  CHECK(metrics_of(**instance, "w").warmup.state == fe::WarmupState::Done);
  shared->go = true;
  for (int i = 0; i < 2000 && shared->late_code.load() < 0; ++i) {
    std::this_thread::sleep_for(milliseconds(1));
  }
  CHECK(shared->late_code.load() == static_cast<int>(fe::StatusCode::FailedPrecondition));
}
