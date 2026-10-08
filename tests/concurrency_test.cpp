// Concurrency models (FR-NODE-021), domain fairness and priority (FR-SCHED-004), and
// cancellation of queued activations (FR-SCHED-005).
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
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

// Holds every activation until `target` activations overlap or `budget` elapses, so a
// broken limit would show up as a higher peak.
void hold(const fe_test::ConcurrencyProbe& probe, int target, std::chrono::milliseconds budget) {
  const auto deadline = std::chrono::steady_clock::now() + budget;
  while (probe.active() < target && std::chrono::steady_clock::now() < deadline) {
    std::this_thread::yield();
  }
}

struct ModelRun {
  int peak = 0;
  std::array<int, 2> peak_per_key{};
};

// input -> node(concurrency) on domain "work" with `workers` workers.
ModelRun run_model(fe::Concurrency concurrency, std::uint32_t workers, int target,
                   std::uint64_t packets) {
  fe::NodeRegistry registry;
  auto probe = std::make_shared<fe_test::ConcurrencyProbe>();
  auto key_probes = std::make_shared<std::array<fe_test::ConcurrencyProbe, 2>>();
  fe_test::NodeHooks hooks;
  hooks.process = [probe, key_probes, target](fe::ProcessContext& ctx) {
    const std::size_t key = ctx.input(0)->header().stream_key % 2;
    (*key_probes)[key].enter();
    probe->enter();
    hold(*probe, target, std::chrono::milliseconds(20));
    probe->leave();
    (*key_probes)[key].leave();
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.model", {"in"}, {}, concurrency), hooks);
  fe::GraphBuilder builder("model", registry);
  builder.add_node("n", "t.model", fe_test::on_domain("work"))
      .add_input("in", {"n", "in"}, fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 64));
  fe::EngineOptions options;
  options.domains.push_back(fe_test::domain("work", workers));
  const auto engine = fe_test::make_engine(std::move(options));

  fe::SingleShotRequest request;
  for (std::uint64_t i = 0; i < packets; ++i) {
    request.inputs["in"].push_back(fe_test::seq_packet(i, i % 2));
  }
  const fe::Status status =
      engine->run_single_shot(fe_test::build(builder), std::move(request)).status();
  REQUIRE(status.ok());
  return ModelRun{probe->peak(), {(*key_probes)[0].peak(), (*key_probes)[1].peak()}};
}

}  // namespace

TEST_CASE("InstanceSerial never runs concurrently") {
  CHECK(run_model(fe::Concurrency::instance_serial(), 4, 2, 24).peak == 1);
}

TEST_CASE("GpuQueueBound is scheduled like InstanceSerial") {
  CHECK(run_model(fe::Concurrency::gpu_queue_bound(), 4, 2, 16).peak == 1);
}

TEST_CASE("MaxConcurrency(N) caps concurrent activations at N and reaches it") {
  CHECK(run_model(fe::Concurrency::max_concurrency(3), 4, 4, 30).peak == 3);
  CHECK(run_model(fe::Concurrency::max_concurrency(1), 4, 2, 10).peak == 1);
}

TEST_CASE("Reentrant runs up to the domain's per-node limit") {
  CHECK(run_model(fe::Concurrency::reentrant(), 4, 5, 30).peak == 4);
}

TEST_CASE("KeySerial serializes per stream key and runs different keys concurrently") {
  const ModelRun run = run_model(fe::Concurrency::key_serial(), 4, 3, 30);
  CHECK(run.peak_per_key[0] == 1);
  CHECK(run.peak_per_key[1] == 1);
  CHECK(run.peak == 2);
}

TEST_CASE("DedicatedThread runs every activation on one private thread") {
  fe::NodeRegistry registry;
  std::mutex mutex;
  std::set<std::thread::id> threads;
  fe_test::NodeHooks hooks;
  hooks.process = [&](fe::ProcessContext&) {
    const std::scoped_lock lock(mutex);
    threads.insert(std::this_thread::get_id());
    return fe::Status();
  };
  fe_test::add_type(
      registry, describe("t.dedicated", {"in"}, {}, fe::Concurrency::dedicated_thread()), hooks);
  fe::GraphBuilder builder("dedicated", registry);
  builder.add_node("d", "t.dedicated").add_input("in", {"d", "in"});
  fe::EngineOptions options;
  options.default_domain_workers = 4;
  const auto engine = fe_test::make_engine(std::move(options));
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
      engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  for (int round = 0; round < 2; ++round) {
    fe::SingleShotRequest request;
    request.inputs["in"] = fe_test::seq_packets(25);
    REQUIRE((*instance)->run_single_shot(std::move(request)).ok());
  }
  CHECK(threads.size() == 1);
  CHECK(threads.count(std::this_thread::get_id()) == 0);
  const std::vector<fe::DomainMetrics> dedicated = (*instance)->dedicated_domain_metrics();
  REQUIRE(dedicated.size() == 1);
  CHECK(dedicated[0].dedicated);
  CHECK(dedicated[0].workers == 1);
  CHECK(dedicated[0].name == "dedicated:d");
  CHECK(dedicated[0].activations == 52);  // 2 x 25 process + 2 flush
}

TEST_CASE("ExternalAsync limits the activations in flight, deferred ones included") {
  fe::NodeRegistry registry;
  constexpr std::size_t kLimit = 2;
  constexpr std::uint64_t kPackets = 20;
  std::mutex mutex;
  std::vector<fe::AsyncCompletion> pending;
  std::size_t peak = 0;
  fe_test::NodeHooks hooks;
  hooks.process = [&](fe::ProcessContext& ctx) {
    fe::AsyncCompletion completion = ctx.defer();
    CHECK(completion.valid());
    const std::scoped_lock lock(mutex);
    pending.push_back(std::move(completion));
    peak = std::max(peak, pending.size());
    return fe::Status();
  };
  fe_test::add_type(registry,
                    describe("t.async", {"in"}, {"out"}, fe::Concurrency::external_async(kLimit)),
                    hooks);
  fe::GraphBuilder builder("async", registry);
  builder.add_node("a", "t.async").add_input("in", {"a", "in"}).add_output("out", {"a", "out"});
  fe::EngineOptions options;
  options.default_domain_workers = 4;
  const auto engine = fe_test::make_engine(std::move(options));

  // The external runtime holds deferred activations until more than kLimit are pending
  // (which a correct engine never allows) or a hold window passes, then completes them.
  std::atomic<std::uint64_t> completed{0};
  std::thread runtime([&] {
    while (completed.load() < kPackets) {
      const auto deadline = std::chrono::steady_clock::now() + std::chrono::milliseconds(20);
      std::vector<fe::AsyncCompletion> ready;
      while (std::chrono::steady_clock::now() < deadline) {
        {
          const std::scoped_lock lock(mutex);
          if (pending.size() > kLimit) {
            break;
          }
        }
        std::this_thread::yield();
      }
      {
        const std::scoped_lock lock(mutex);
        ready.swap(pending);
      }
      for (fe::AsyncCompletion& done : ready) {
        CHECK(done.emit(0, done.input_ref(0)).ok());
        done.complete();
        CHECK_FALSE(done.valid());
        completed.fetch_add(1);
      }
    }
  });
  fe::SingleShotRequest request;
  request.inputs["in"] = fe_test::seq_packets(kPackets);
  const fe::Result<fe::SingleShotResult> result =
      engine->run_single_shot(fe_test::build(builder), std::move(request));
  runtime.join();
  REQUIRE(result.ok());
  CHECK(peak == kLimit);
  CHECK(result->outputs.at("out").size() == kPackets);
}

TEST_CASE("a shared domain serves a flooding source and a modest one fairly") {
  fe::NodeRegistry registry;
  fe_test::Recorder<char> order;
  constexpr int kPerSource = 40;
  const auto source_hooks = [&order](char tag) {
    fe_test::NodeHooks hooks;
    auto next = std::make_shared<std::atomic<int>>(0);
    hooks.start = [next](fe::LifecycleContext&) {
      next->store(0);
      return fe::Status();
    };
    hooks.process = [&order, tag, next](fe::ProcessContext& ctx) {
      const int n = next->fetch_add(1);
      if (n >= kPerSource) {
        ctx.source_done();
        return fe::Status();
      }
      order.add(tag);
      if (n == kPerSource - 1) {
        ctx.source_done();
      }
      return ctx.emit(0, fe_test::seq_packet(static_cast<std::uint64_t>(n)));
    };
    return hooks;
  };
  // The flooding source may keep 8 activations queued; the other keeps at most one.
  fe_test::add_type(registry, describe("t.flood", {}, {"out"}, fe::Concurrency::reentrant()),
                    source_hooks('A'));
  fe_test::add_type(registry, describe("t.modest", {}, {"out"}), source_hooks('B'));
  fe_test::add_type(registry, describe("t.sink", {"in"}, {}), {});
  fe::GraphBuilder builder("fair", registry);
  const fe::EdgeOptions roomy = fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 128);
  builder.add_node("a", "t.flood", fe_test::on_domain("shared"))
      .add_node("b", "t.modest", fe_test::on_domain("shared"))
      .add_node("sa", "t.sink")
      .add_node("sb", "t.sink")
      .connect({"a", "out"}, {"sa", "in"}, roomy)
      .connect({"b", "out"}, {"sb", "in"}, roomy);
  fe::EngineOptions options;
  options.domains.push_back(fe_test::domain("shared", 1, 8));
  const auto engine = fe_test::make_engine(std::move(options));
  REQUIRE(engine->run_single_shot(fe_test::build(builder), {}).ok());

  const std::vector<char> log = order.values();
  REQUIRE(log.size() == 2 * kPerSource);
  const auto b_in_first_20 = std::count(log.begin(), log.begin() + 20, 'B');
  CHECK(b_in_first_20 >= 9);  // round-robin: about every other dispatch
}

TEST_CASE("higher-priority activations are dispatched first within a domain") {
  fe::NodeRegistry registry;
  fe_test::Recorder<char> order;
  const auto source_hooks = [&order](char tag) {
    fe_test::NodeHooks hooks;
    auto next = std::make_shared<int>(0);
    hooks.process = [&order, tag, next](fe::ProcessContext& ctx) {
      order.add(tag);
      if (++*next == 10) {
        ctx.source_done();
      }
      return ctx.emit(0, fe_test::seq_packet(static_cast<std::uint64_t>(*next)));
    };
    return hooks;
  };
  fe_test::add_type(registry, describe("t.high", {}, {"out"}), source_hooks('H'));
  fe_test::add_type(registry, describe("t.low", {}, {"out"}), source_hooks('L'));
  fe_test::add_type(registry, describe("t.sink", {"in"}, {}), {});
  fe::NodeOptions high = fe_test::on_domain("single");
  high.priority = 10;
  fe::GraphBuilder builder("priority", registry);
  builder.add_node("h", "t.high", high)
      .add_node("l", "t.low", fe_test::on_domain("single"))
      .add_node("sh", "t.sink")
      .add_node("sl", "t.sink")
      .connect({"h", "out"}, {"sh", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 32))
      .connect({"l", "out"}, {"sl", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 32));
  fe::EngineOptions options;
  options.domains.push_back(fe_test::domain("single", 1));
  const auto engine = fe_test::make_engine(std::move(options));
  REQUIRE(engine->run_single_shot(fe_test::build(builder), {}).ok());
  const std::vector<char> log = order.values();
  REQUIRE(log.size() == 20);
  // The low-priority source may get the very first dispatch only if it was queued alone.
  const auto first_l = std::find(log.begin(), log.end(), 'L');
  const auto h_after_first_l = std::count(first_l + 1, log.end(), 'H');
  CHECK(h_after_first_l <= 1);
}

TEST_CASE("cancellation purges queued activations; they never run and their buffers return") {
  fe::NodeRegistry registry;
  const fe::BufferPool pool = fe_test::make_pool(256, 32);
  fe_test::Gate entered;
  fe_test::Gate release;
  std::atomic<int> executed{0};
  fe_test::NodeHooks hooks;
  hooks.process = [&](fe::ProcessContext&) {
    executed.fetch_add(1);
    entered.open();
    release.wait();
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.slow", {"in"}, {}, fe::Concurrency::reentrant()), hooks);
  fe::GraphBuilder builder("purge", registry);
  builder.add_node("s", "t.slow", fe_test::on_domain("slow")).add_input("in", {"s", "in"});
  fe::EngineOptions options;
  options.domains.push_back(fe_test::domain("slow", 1, 8));
  const auto engine = fe_test::make_engine(std::move(options));
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
      engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());

  const auto queued_on_slow = [&engine] {
    for (const fe::DomainMetrics& metrics : engine->domain_metrics()) {
      if (metrics.name == "slow") {
        return metrics.queued;
      }
    }
    return std::size_t{0};
  };

  fe::Status status;
  std::thread runner([&] {
    fe::SingleShotRequest request;
    for (std::uint64_t i = 0; i < 10; ++i) {
      fe::Packet packet = fe_test::seq_packet(i);
      CHECK(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, 128))).ok());
      request.inputs["in"].push_back(std::move(packet));
    }
    status = (*instance)->run_single_shot(std::move(request)).status();
  });
  entered.wait();
  CHECK(fe_test::eventually([&] { return queued_on_slow() == 7; }));
  (*instance)->cancel();
  CHECK(queued_on_slow() == 0);
  release.open();
  runner.join();
  CHECK(status.code() == fe::StatusCode::Cancelled);
  CHECK(executed.load() == 1);
  CHECK(pool.stats().in_use_blocks == 0);
}

TEST_CASE("a KeySerial source runs one activation at a time (key 0)") {
  fe::NodeRegistry registry;
  fe_test::ConcurrencyProbe probe;
  std::atomic<int> emitted{0};
  fe_test::NodeHooks hooks;
  hooks.process = [&](fe::ProcessContext& ctx) {
    probe.enter();
    hold(probe, 2, std::chrono::milliseconds(5));
    probe.leave();
    if (emitted.fetch_add(1) >= 9) {
      ctx.source_done();
    }
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.key_source", {}, {}, fe::Concurrency::key_serial()),
                    hooks);
  fe::GraphBuilder builder("key_source", registry);
  builder.add_node("k", "t.key_source", fe_test::on_domain("work"));
  fe::EngineOptions options;
  options.domains.push_back(fe_test::domain("work", 4));
  const auto engine = fe_test::make_engine(std::move(options));
  REQUIRE(engine->run_single_shot(fe_test::build(builder), {}).ok());
  CHECK(probe.peak() == 1);
}
