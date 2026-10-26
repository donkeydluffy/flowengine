// Thread Service (FR-NODE-023, FR-CPU-008): threads a node gets from the engine inherit its
// execution domain's placement, are counted in NodeMetrics, and are stopped and joined at the
// end of their run (asked to stop at once on a cancel) or before the node is destroyed.
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/hooks.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"

namespace {

// What a node's Thread Service thread saw, shared with the test.
struct Probe {
  std::atomic<bool> running{false};
  std::atomic<bool> exited{false};
  std::atomic<bool> on_stop_called{false};
  // Captured in the node's stop() / destructor.
  std::atomic<bool> exited_at_stop{false};
  std::atomic<bool> on_stop_before_stop{false};
  std::atomic<bool> exited_at_destroy{false};
  std::atomic<int> stops{0};
};

// Starts a thread named `name` that waits until the engine asks it to stop.
fe::Status start_waiter(const fe::LifecycleContext& ctx, const std::shared_ptr<Probe>& probe,
                        const std::string& name) {
  fe::NodeThreadOptions options;
  options.name = name;
  options.on_stop = [probe] { probe->on_stop_called = true; };
  return ctx.start_thread(std::move(options), [probe](fe::ThreadContext& thread) {
    probe->running = true;
    while (!thread.wait_for_stop(-1)) {
    }
    probe->exited = true;
  });
}

fe_test::NodeHooks probe_hooks(const std::shared_ptr<Probe>& probe) {
  fe_test::NodeHooks hooks;
  hooks.stop = [probe](fe::LifecycleContext&, fe::StopMode) {
    probe->exited_at_stop = probe->exited.load();
    probe->on_stop_before_stop = probe->on_stop_called.load();
    ++probe->stops;
    return fe::Status();
  };
  hooks.on_destroy = [probe] { probe->exited_at_destroy = probe->exited.load(); };
  return hooks;
}

fe::NodeMetrics node_metrics(const fe::GraphInstance& instance, const std::string& id) {
  for (const fe::NodeMetrics& m : instance.node_metrics()) {
    if (m.id == id) {
      return m;
    }
  }
  FAIL("no node " << id);
  return {};
}

fe::DomainMetrics domain_metrics(const fe::Engine& engine, const std::string& name) {
  for (const fe::DomainMetrics& m : engine.domain_metrics()) {
    if (m.name == name) {
      return m;
    }
  }
  FAIL("no domain " << name);
  return {};
}

fe::RunOptions finite_batch(std::uint64_t packets) {
  fe::RunOptions run;
  run.mode = fe::RunMode::FiniteBatch;
  run.inputs["in"] = fe_test::seq_packets(packets);
  run.on_output = [](std::string_view, const fe::PacketRef&) {};
  return run;
}

// One node "w" of `type` on `domain`, fed by graph input "in".
fe::GraphRevision one_node_graph(const fe::NodeRegistry& registry, const std::string& type,
                                 const std::string& domain) {
  fe::GraphBuilder builder("threads", registry);
  builder.add_node("w", type, fe_test::on_domain(domain)).add_input("in", {"w", "in"});
  return fe_test::build(builder);
}

}  // namespace

TEST_CASE("Thread Service threads inherit the placement and QoS of their execution domain") {
  fe::EngineOptions options;
  fe::ExecutionDomainOptions rt = fe_test::domain("rt", 1);
  rt.placement = fe::PlacementMode::Restrict;  // binds, or degrades on macOS/iOS
  rt.on_placement_failure = fe::CpuFailurePolicy::DegradeToPrefer;
  rt.cpus.physical_cores = 1;
  rt.qos = fe::ThreadQos::Low;
  options.domains = {rt};
  const auto engine = fe_test::make_engine(std::move(options));

  const auto probe = std::make_shared<Probe>();
  const auto plain = std::make_shared<Probe>();
  fe::NodeRegistry registry;
  fe_test::NodeHooks hooks = probe_hooks(probe);
  hooks.prepare = [probe](fe::LifecycleContext& ctx) { return start_waiter(ctx, probe, "rt-io"); };
  fe_test::add_type(registry, fe_test::describe("t.placed", {"in"}, {}), hooks);
  fe_test::NodeHooks plain_hooks = probe_hooks(plain);
  plain_hooks.prepare = [plain](fe::LifecycleContext& ctx) {
    return start_waiter(ctx, plain, "plain");
  };
  fe_test::add_type(registry, fe_test::describe("t.plain", {"in"}, {}), plain_hooks);
  fe::GraphBuilder builder("threads", registry);
  builder.add_node("w", "t.placed", fe_test::on_domain("rt"))
      .add_node("p", "t.plain")
      .add_input("in", {"w", "in"})
      .add_input("in2", {"p", "in"});
  auto instance = engine->instantiate(fe_test::build(builder));
  INFO(instance.status().to_string());
  REQUIRE(instance.ok());

  const fe::NodeMetrics w = node_metrics(**instance, "w");
  REQUIRE(w.threads.size() == 1);
  CHECK(w.threads_started == 1);
  const fe::NodeThreadMetrics& thread = w.threads[0];
  CHECK(thread.name == "rt-io");
  CHECK_FALSE(thread.run_scoped);
  CHECK_FALSE(thread.predates_update);
  // The same placement as the domain's workers: Requested / Resolved from its plan, the mode
  // and QoS they ended up with.
  const fe::DomainMetrics domain = domain_metrics(*engine, "rt");
  CHECK(thread.cpu.requested == domain.cpu.requested);
  CHECK(thread.cpu.resolved == domain.cpu.resolved);
  CHECK(thread.cpu.effective_placement == domain.cpu.effective_placement);
  CHECK(thread.cpu.effective_qos == domain.cpu.effective_qos);
  CHECK_FALSE(thread.cpu.resolved.empty());
  if (engine->capabilities().placement_restrict) {
    CHECK(thread.cpu.effective_placement == fe::PlacementMode::Restrict);
    CHECK(thread.cpu.effective == domain.cpu.resolved);
  } else {
    // macOS/iOS: Restrict degraded for the domain (DegradeToPrefer: Automatic without a core
    // class to hint), and so for its threads; no Effective set to query.
    CHECK(thread.cpu.effective_placement != fe::PlacementMode::Restrict);
    CHECK(thread.cpu.effective.empty());
  }
  if (engine->capabilities().thread_qos) {
    CHECK(thread.cpu.effective_qos == fe::ThreadQos::Low);
  }

  // A node on the Automatic default domain gets an unplaced thread.
  const fe::NodeMetrics p = node_metrics(**instance, "p");
  REQUIRE(p.threads.size() == 1);
  CHECK(p.threads[0].cpu.effective_placement == fe::PlacementMode::Automatic);
  CHECK(p.threads[0].cpu.effective.empty());
  CHECK(p.threads[0].cpu.effective_qos == fe::ThreadQos::Default);
}

TEST_CASE("A run's threads are joined after stop(); a cancel asks them to stop at once") {
  const auto engine = fe_test::make_engine();
  const auto probe = std::make_shared<Probe>();
  fe::NodeRegistry registry;
  fe_test::NodeHooks hooks = probe_hooks(probe);
  hooks.start = [probe](fe::LifecycleContext& ctx) { return start_waiter(ctx, probe, "loop"); };
  fe_test::add_type(registry, fe_test::describe("t.run", {"in"}, {}), hooks);
  // A source that never ends, for the cancel.
  fe_test::NodeHooks source = probe_hooks(probe);
  source.start = hooks.start;
  source.process = [](fe::ProcessContext&) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    return fe::Status();
  };
  fe_test::add_type(registry, fe_test::describe("t.endless", {}, {"out"}), source);

  SUBCASE("graceful end") {
    auto instance = engine->instantiate(one_node_graph(registry, "t.run", "default"));
    REQUIRE(instance.ok());
    const auto result = (*instance)->run_finite_batch(finite_batch(4));
    REQUIRE(result.ok());
    CHECK(result->state == fe::RunState::Completed);
    // stop() ran while the thread still waited; the engine asked it to stop afterwards and
    // joined it before the run ended.
    CHECK(probe->stops == 1);
    CHECK(probe->running);
    CHECK_FALSE(probe->exited_at_stop);
    CHECK_FALSE(probe->on_stop_before_stop);
    CHECK(probe->on_stop_called);
    CHECK(probe->exited);
    const fe::NodeMetrics m = node_metrics(**instance, "w");
    CHECK(m.threads.empty());
    CHECK(m.threads_started == 1);

    // The next run starts a new thread, joined the same way.
    probe->exited = false;
    REQUIRE((*instance)->run_finite_batch(finite_batch(2)).ok());
    CHECK(probe->exited);
    CHECK(node_metrics(**instance, "w").threads_started == 2);
  }

  SUBCASE("cancel") {
    fe::GraphBuilder builder("endless", registry);
    builder.add_node("w", "t.endless");
    auto instance = engine->instantiate(fe_test::build(builder));
    REQUIRE(instance.ok());
    fe::RunOptions run;
    run.mode = fe::RunMode::ContinuousStream;
    REQUIRE((*instance)->start(std::move(run)).ok());
    REQUIRE((*instance)->wait_for_state(fe::RunState::Running).ok());
    REQUIRE(node_metrics(**instance, "w").threads.size() == 1);
    REQUIRE((*instance)->stop(fe::StopRequest::immediate()).ok());
    const auto result = (*instance)->wait();
    REQUIRE(result.ok());
    CHECK(result->state == fe::RunState::Cancelled);
    // Asked to stop with the cancel, before the node's stop().
    CHECK(probe->on_stop_before_stop);
    CHECK(probe->exited);
    CHECK(node_metrics(**instance, "w").threads.empty());
  }
}

TEST_CASE("A failed start() asks the run's threads to stop before the nodes' stop()") {
  const auto engine = fe_test::make_engine();
  const auto probe = std::make_shared<Probe>();
  fe::NodeRegistry registry;
  fe_test::NodeHooks first = probe_hooks(probe);
  first.start = [probe](fe::LifecycleContext& ctx) { return start_waiter(ctx, probe, "first"); };
  fe_test::add_type(registry, fe_test::describe("t.first", {"in"}, {"out"}), first);
  fe_test::NodeHooks failing;
  failing.start = [](fe::LifecycleContext&) {
    return fe::Status(fe::StatusCode::Internal, "start failed");
  };
  fe_test::add_type(registry, fe_test::describe("t.failing", {"in"}, {}), failing);
  fe::GraphBuilder builder("failing", registry);
  builder.add_node("a", "t.first")
      .add_node("b", "t.failing")
      .connect({"a", "out"}, {"b", "in"})
      .add_input("in", {"a", "in"});
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  const auto result = (*instance)->run_finite_batch(finite_batch(1));
  REQUIRE(result.ok());
  CHECK(result->state == fe::RunState::Failed);
  // No cancel reached the run: the Abort stop asked the thread before "a"'s stop() ran.
  CHECK(probe->stops == 1);
  CHECK(probe->on_stop_before_stop);
  CHECK(probe->exited);
  CHECK(node_metrics(**instance, "a").threads.empty());
}

TEST_CASE("Threads started outside a run live until the node is destroyed") {
  const auto engine = fe_test::make_engine();
  const auto probe = std::make_shared<Probe>();
  fe::NodeRegistry registry;
  fe_test::NodeHooks hooks = probe_hooks(probe);
  hooks.prepare = [probe](fe::LifecycleContext& ctx) { return start_waiter(ctx, probe, "keep"); };
  fe_test::add_type(registry, fe_test::describe("t.keep", {"in"}, {}), hooks);
  auto instance = engine->instantiate(one_node_graph(registry, "t.keep", "default"));
  REQUIRE(instance.ok());
  REQUIRE((*instance)->run_finite_batch(finite_batch(3)).ok());
  // The run ended: the instance's thread is still there.
  CHECK_FALSE(probe->on_stop_called);
  CHECK_FALSE(probe->exited);
  const fe::NodeMetrics m = node_metrics(**instance, "w");
  REQUIRE(m.threads.size() == 1);
  CHECK(m.threads[0].name == "keep");
  instance->reset();
  // Asked to stop and joined before the node's destructor ran.
  CHECK(probe->on_stop_called);
  CHECK(probe->exited_at_destroy);
}

TEST_CASE("A failed setup joins the threads of the nodes it destroys") {
  const auto engine = fe_test::make_engine();
  const auto probe = std::make_shared<Probe>();
  fe::NodeRegistry registry;
  fe_test::NodeHooks hooks = probe_hooks(probe);
  hooks.prepare = [probe](fe::LifecycleContext& ctx) {
    FE_RETURN_IF_ERROR(start_waiter(ctx, probe, "orphan"));
    return fe::Status(fe::StatusCode::Internal, "prepare failed after starting a thread");
  };
  fe_test::add_type(registry, fe_test::describe("t.fails", {"in"}, {}), hooks);
  const auto instance = engine->instantiate(one_node_graph(registry, "t.fails", "default"));
  CHECK(instance.status().code() == fe::StatusCode::Internal);
  CHECK(probe->exited_at_destroy);
}

TEST_CASE("start_thread refuses bad names, empty bodies and contexts outside an engine") {
  const auto engine = fe_test::make_engine();
  std::vector<fe::Status> refusals;
  fe::NodeRegistry registry;
  fe_test::NodeHooks hooks;
  hooks.prepare = [&refusals](fe::LifecycleContext& ctx) {
    const auto body = [](fe::ThreadContext&) {};
    refusals.push_back(ctx.start_thread({}, body));
    refusals.push_back(ctx.start_thread({"has space", {}}, body));
    refusals.push_back(ctx.start_thread({std::string(33, 'x'), {}}, body));
    refusals.push_back(ctx.start_thread({"ok", {}}, {}));
    // A body that returns at once is joined by a later start_thread or the destruction.
    return ctx.start_thread({"short.lived-1", {}}, body);
  };
  fe_test::add_type(registry, fe_test::describe("t.refuse", {"in"}, {}), hooks);
  auto instance = engine->instantiate(one_node_graph(registry, "t.refuse", "default"));
  INFO(instance.status().to_string());
  REQUIRE(instance.ok());
  REQUIRE(refusals.size() == 4);
  for (const fe::Status& status : refusals) {
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
  }
  CHECK(node_metrics(**instance, "w").threads_started == 1);

  const fe::RuntimeHooks runtime;
  const fe::LifecycleContext outside("n", runtime);
  CHECK(outside.start_thread({"t", {}}, [](fe::ThreadContext&) {}).code() ==
        fe::StatusCode::FailedPrecondition);
}

TEST_CASE("Thread Service threads keep their placement across update_domain and say so") {
  fe::EngineOptions options;
  options.domains = {fe_test::domain("work", 1)};
  const auto engine = fe_test::make_engine(std::move(options));
  const auto probe = std::make_shared<Probe>();
  const auto run_probe = std::make_shared<Probe>();
  fe::GraphInstance* current = nullptr;
  std::vector<fe::NodeThreadMetrics> during_run;
  fe::NodeRegistry registry;
  fe_test::NodeHooks hooks = probe_hooks(probe);
  hooks.prepare = [probe](fe::LifecycleContext& ctx) { return start_waiter(ctx, probe, "old"); };
  hooks.start = [run_probe](fe::LifecycleContext& ctx) {
    return start_waiter(ctx, run_probe, "new");
  };
  hooks.stop = [&current, &during_run](fe::LifecycleContext&, fe::StopMode) {
    during_run = node_metrics(*current, "w").threads;
    return fe::Status();
  };
  fe_test::add_type(registry, fe_test::describe("t.update", {"in"}, {}), hooks);
  auto instance = engine->instantiate(one_node_graph(registry, "t.update", "work"));
  REQUIRE(instance.ok());
  current = instance->get();
  CHECK_FALSE(node_metrics(**instance, "w").threads.at(0).predates_update);

  fe::ExecutionDomainOptions update = fe_test::domain("work", 2);
  update.qos = fe::ThreadQos::Low;
  REQUIRE(engine->update_domain(update).ok());
  const fe::NodeThreadMetrics old = node_metrics(**instance, "w").threads.at(0);
  CHECK(old.predates_update);
  CHECK(old.cpu.effective_qos == fe::ThreadQos::Default);  // what it applied when it started
  REQUIRE_FALSE(old.cpu.reasons.empty());
  CHECK(old.cpu.reasons.back().find("was updated after the thread started") != std::string::npos);

  // A thread started after the update applies the new placement.
  REQUIRE((*instance)->run_finite_batch(finite_batch(2)).ok());
  REQUIRE(during_run.size() == 2);
  CHECK(during_run[0].name == "old");
  CHECK(during_run[1].name == "new");
  CHECK(during_run[1].run_scoped);
  CHECK_FALSE(during_run[1].predates_update);
  if (engine->capabilities().thread_qos) {
    CHECK(during_run[1].cpu.effective_qos == domain_metrics(*engine, "work").cpu.effective_qos);
  }
}

TEST_CASE("DedicatedThread nodes get unplaced Thread Service threads") {
  const auto engine = fe_test::make_engine();
  const auto probe = std::make_shared<Probe>();
  fe::NodeRegistry registry;
  fe_test::NodeHooks hooks = probe_hooks(probe);
  hooks.start = [probe](fe::LifecycleContext& ctx) { return start_waiter(ctx, probe, "aux"); };
  fe_test::add_type(
      registry, fe_test::describe("t.dedicated", {"in"}, {}, fe::Concurrency::dedicated_thread()),
      hooks);
  auto instance = engine->instantiate(one_node_graph(registry, "t.dedicated", ""));
  REQUIRE(instance.ok());
  REQUIRE((*instance)->run_finite_batch(finite_batch(2)).ok());
  CHECK(probe->exited);
  CHECK(node_metrics(**instance, "w").threads_started == 1);
}

TEST_CASE("Thread Service under concurrent runs, cancels and metric reads") {
  const auto engine = fe_test::make_engine();
  fe::NodeRegistry registry;
  std::atomic<int> bodies{0};
  fe_test::NodeHooks hooks;
  hooks.start = [&bodies](fe::LifecycleContext& ctx) {
    for (int i = 0; i < 3; ++i) {
      const fe::Status status = ctx.start_thread(
          {"spin-" + std::to_string(i), {}}, [&bodies, i](fe::ThreadContext& thread) {
            ++bodies;
            if (i == 0) {
              return;  // short-lived: joined by the next start_thread
            }
            while (!thread.stop_requested()) {
              std::this_thread::yield();
            }
          });
      FE_RETURN_IF_ERROR(status);
    }
    return fe::Status();
  };
  hooks.process = [](fe::ProcessContext&) { return fe::Status(); };
  fe_test::add_type(registry, fe_test::describe("t.spin", {"in"}, {}), hooks);
  const fe::GraphRevision graph = one_node_graph(registry, "t.spin", "default");

  constexpr int kDrivers = 3;
  const int iterations = fe_test::kSanitized ? 10 : 30;
  std::vector<std::thread> drivers;
  for (int t = 0; t < kDrivers; ++t) {
    drivers.emplace_back([&, t] {
      for (int i = 0; i < iterations; ++i) {
        auto instance = engine->instantiate(graph);
        REQUIRE(instance.ok());
        std::atomic<bool> done{false};
        std::thread reader([&] {
          while (!done.load()) {
            (void)(*instance)->node_metrics();
          }
        });
        REQUIRE((*instance)->start(finite_batch(16)).ok());
        if ((i + t) % 2 == 0) {
          (*instance)->cancel();
        }
        const auto result = (*instance)->wait();
        REQUIRE(result.ok());
        CHECK(node_metrics(**instance, "w").threads.empty());
        done = true;
        reader.join();
      }
    });
  }
  for (std::thread& driver : drivers) {
    driver.join();
  }
  CHECK(bodies.load() == kDrivers * iterations * 3);
}
