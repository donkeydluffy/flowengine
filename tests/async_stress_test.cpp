// Fragile-assumption stress test (docs/plan-milestone-a.md): asynchronous nodes, fan-out
// and cancellation racing each other must neither leak nor prematurely release buffers,
// and every queue stays bounded. Also covers the individual async races deterministically.
// Runs under TSan/ASan in CI (iterations are reduced there).
#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <random>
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

// What an executor does with a deferred activation.
enum class Action : std::uint8_t { Forward, ForwardTwice, Fail, Drop };

// Completes deferred activations on its own threads (an "external runtime").
class Executor {
 public:
  explicit Executor(int threads) {
    for (int i = 0; i < threads; ++i) {
      workers_.emplace_back([this] { run(); });
    }
  }
  Executor(const Executor&) = delete;
  Executor& operator=(const Executor&) = delete;
  Executor(Executor&&) = delete;
  Executor& operator=(Executor&&) = delete;
  ~Executor() {
    {
      const std::scoped_lock lock(mutex_);
      stopping_ = true;
    }
    cv_.notify_all();
    for (std::thread& worker : workers_) {
      worker.join();
    }
  }

  void submit(fe::AsyncCompletion completion, Action action) {
    {
      const std::scoped_lock lock(mutex_);
      jobs_.push_back(Job{std::move(completion), action});
    }
    cv_.notify_one();
  }

 private:
  struct Job {
    fe::AsyncCompletion completion;
    Action action;
  };

  void run() {
    for (;;) {
      Job job;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
        if (jobs_.empty()) {
          return;
        }
        job = std::move(jobs_.front());
        jobs_.pop_front();
      }
      for (int i = 0; i < 50; ++i) {
        std::this_thread::yield();  // let cancellation race the completion
      }
      switch (job.action) {
        case Action::ForwardTwice:
          (void)job.completion.emit(0, job.completion.input_ref(0));
          [[fallthrough]];
        case Action::Forward:
          (void)job.completion.emit(0, job.completion.input_ref(0));
          job.completion.complete();
          break;
        case Action::Fail:
          job.completion.complete(fe::Status(fe::StatusCode::Unavailable, "device timeout"));
          break;
        case Action::Drop:
          break;  // the handle is destroyed below: the activation completes as abandoned
      }
    }
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<Job> jobs_;
  bool stopping_ = false;
  std::vector<std::thread> workers_;
};

}  // namespace

TEST_CASE("stress: async node + fan-out + cancellation never leaks and stays bounded") {
  const int iterations = fe_test::kSanitized ? 40 : 200;
  constexpr std::uint64_t kPackets = 48;
  const fe::BufferPool pool = fe_test::make_pool(1024, 256);
  Executor executor(3);
  std::atomic<std::uint64_t> seed{1};
  std::atomic<int> action_mode{0};  // 0: forward only, 1: occasional fail/drop

  fe::NodeRegistry registry;
  fe_test::NodeHooks async_hooks;
  async_hooks.process = [&](fe::ProcessContext& ctx) {
    fe::AsyncCompletion completion = ctx.defer();
    const std::uint64_t value = seed.fetch_add(0x9E3779B97F4A7C15ULL);
    Action action = (value >> 20U) % 3 == 0 ? Action::ForwardTwice : Action::Forward;
    if (action_mode.load() == 1 && (value >> 8U) % 23 == 0) {
      action = (value >> 12U) % 2 == 0 ? Action::Fail : Action::Drop;
    }
    executor.submit(std::move(completion), action);
    return fe::Status();
  };
  fe_test::add_type(registry,
                    describe("t.async", {"in"}, {"out"}, fe::Concurrency::external_async(4)),
                    async_hooks);
  fe_test::NodeHooks sink_hooks;
  sink_hooks.process = [](fe::ProcessContext& ctx) {
    const fe::Packet* packet = ctx.input(0);
    // Touch the payload: a premature release would be caught by ASan.
    volatile std::byte first = packet->payload(0).data()[0];
    (void)first;
    for (int i = 0; i < 20; ++i) {
      std::this_thread::yield();
    }
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.sink", {"in"}, {}, fe::Concurrency::max_concurrency(2)),
                    sink_hooks);

  fe::GraphBuilder builder("stress", registry);
  builder.add_node("async", "t.async", fe_test::on_domain("io"))
      .add_node("s1", "t.sink")
      .add_node("s2", "t.sink")
      .add_node("s3", "t.sink", fe_test::on_domain("io"))
      .add_input("in", {"async", "in"}, fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 4))
      .connect({"async", "out"}, {"s1", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 2))
      .connect({"async", "out"}, {"s2", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::DropOldest, 1))
      .connect({"async", "out"}, {"s3", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 3));
  const fe::GraphRevision graph = fe_test::build(builder);
  fe::EngineOptions options;
  options.default_domain_workers = 3;
  options.domains.push_back(fe_test::domain("io", 2));
  const auto engine = fe_test::make_engine(std::move(options));

  std::mt19937 random(12345);
  int ok_runs = 0;
  int cancelled_runs = 0;
  int failed_runs = 0;
  std::unique_ptr<fe::GraphInstance> instance;
  for (int iteration = 0; iteration < iterations; ++iteration) {
    CAPTURE(iteration);
    if (iteration % 10 == 0) {
      instance.reset();  // also exercises instance teardown under churn
      fe::Result<std::unique_ptr<fe::GraphInstance>> created = engine->instantiate(graph);
      REQUIRE(created.ok());
      instance = std::move(created).value();
    }
    action_mode.store(iteration % 4 == 3 ? 1 : 0);
    fe::SingleShotRequest request;
    for (std::uint64_t i = 0; i < kPackets; ++i) {
      fe::Packet packet = fe_test::seq_packet(i);
      REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, 512))).ok());
      request.inputs["in"].push_back(std::move(packet));
    }
    const int cancel_after_yields = static_cast<int>(random() % 4000);
    const bool cancel = iteration % 3 != 0;
    fe::Status status;
    std::thread runner([&] { status = instance->run_single_shot(std::move(request)).status(); });
    if (cancel) {
      for (int i = 0; i < cancel_after_yields; ++i) {
        std::this_thread::yield();
      }
      instance->cancel();
    }
    runner.join();

    if (status.ok()) {
      ++ok_runs;
    } else if (status.code() == fe::StatusCode::Cancelled) {
      ++cancelled_runs;
    } else {
      INFO(status.to_string());
      // Fail -> Unavailable, Drop -> Aborted (abandoned completion handle).
      CHECK((status.code() == fe::StatusCode::Unavailable ||
             status.code() == fe::StatusCode::Aborted));
      ++failed_runs;
    }
    // Nothing is retained once the run returns: queues, staged packets and activations
    // released every buffer.
    CHECK(pool.stats().in_use_blocks == 0);
    for (const fe::EdgeMetrics& edge : instance->edge_metrics()) {
      CHECK(edge.depth == 0);
      CHECK(edge.staged == 0);
      CHECK(edge.peak_depth <= edge.max_packets);
      // Producer-side staging is bounded by activations in flight (4) x emits per
      // activation (2), well under max_staged_packets.
      CHECK(edge.peak_staged <= 8);
    }
  }
  instance.reset();
  CHECK(ok_runs > 0);
  CHECK(cancelled_runs > 0);
  MESSAGE("ok=" << ok_runs << " cancelled=" << cancelled_runs << " failed=" << failed_runs);

  const fe::BufferTrackingReport report = pool.tracking_report();
  CHECK(report.enabled == fe::buffer_tracking_enabled());
  CHECK(report.outstanding.empty());
  CHECK(pool.stats().in_use_blocks == 0);
}

namespace {

// input -> async(ExternalAsync) -> output, where the test decides what happens to each
// deferred activation.
struct AsyncFixture {
  fe::NodeRegistry registry;
  std::mutex mutex;
  std::condition_variable cv;
  std::vector<fe::AsyncCompletion> pending;
  std::atomic<int> cancels{0};
  fe_test::Recorder<fe::StopMode> stop_modes;
  std::unique_ptr<fe::Engine> engine;
  std::unique_ptr<fe::GraphInstance> instance;
  fe::BufferPool pool = fe_test::make_pool(256, 8);

  AsyncFixture() {
    fe_test::NodeHooks hooks;
    hooks.process = [this](fe::ProcessContext& ctx) {
      fe::AsyncCompletion completion = ctx.defer();
      {
        const std::scoped_lock lock(mutex);
        pending.push_back(std::move(completion));
      }
      cv.notify_all();
      return fe::Status();
    };
    hooks.on_cancel = [this] { cancels.fetch_add(1); };
    hooks.stop = [this](fe::LifecycleContext&, fe::StopMode mode) {
      stop_modes.add(mode);
      return fe::Status();
    };
    fe_test::add_type(
        registry, describe("t.async", {"in"}, {"out"}, fe::Concurrency::external_async(1)), hooks);
    fe::GraphBuilder builder("async", registry);
    builder.add_node("a", "t.async").add_input("in", {"a", "in"}).add_output("out", {"a", "out"});
    engine = fe_test::make_engine();
    fe::Result<std::unique_ptr<fe::GraphInstance>> created =
        engine->instantiate(fe_test::build(builder));
    REQUIRE(created.ok());
    instance = std::move(created).value();
  }

  fe::AsyncCompletion take_pending() {
    std::unique_lock lock(mutex);
    cv.wait(lock, [this] { return !pending.empty(); });
    fe::AsyncCompletion completion = std::move(pending.back());
    pending.pop_back();
    return completion;
  }

  fe::SingleShotRequest one_packet() {
    fe::SingleShotRequest request;
    fe::Packet packet = fe_test::seq_packet(7);
    CHECK(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, 64))).ok());
    request.inputs["in"].push_back(std::move(packet));
    return request;
  }
};

}  // namespace

TEST_CASE("async completion races with cancellation") {
  AsyncFixture fixture;

  SUBCASE("completion after cancel: the run is Cancelled and the output discarded") {
    fe::Result<fe::SingleShotResult> result = fe::internal_error("not run");
    std::thread runner([&] { result = fixture.instance->run_single_shot(fixture.one_packet()); });
    fe::AsyncCompletion completion = fixture.take_pending();
    fixture.instance->cancel();
    CHECK(completion.cancelled());
    CHECK(completion.input(0) != nullptr);  // inputs stay valid until completion
    CHECK(completion.emit(0, completion.input_ref(0)).code() == fe::StatusCode::Cancelled);
    completion.complete();
    runner.join();
    CHECK(result.status().code() == fe::StatusCode::Cancelled);
    CHECK(fixture.cancels.load() == 1);
    CHECK(fixture.stop_modes.values() == std::vector<fe::StopMode>{fe::StopMode::Immediate});
  }
  SUBCASE("cancel after completion: the run already finished successfully") {
    fe::Result<fe::SingleShotResult> result = fe::internal_error("not run");
    std::thread runner([&] { result = fixture.instance->run_single_shot(fixture.one_packet()); });
    fe::AsyncCompletion completion = fixture.take_pending();
    CHECK(completion.emit(0, completion.input_ref(0)).ok());
    completion.complete();
    runner.join();
    fixture.instance->cancel();  // no active run: no effect
    REQUIRE(result.ok());
    CHECK(result->outputs.at("out").size() == 1);
    CHECK(fixture.cancels.load() == 0);
  }
  SUBCASE("a dropped handle completes as abandoned and fails the run") {
    fe::Result<fe::SingleShotResult> result = fe::internal_error("not run");
    std::thread runner([&] { result = fixture.instance->run_single_shot(fixture.one_packet()); });
    {
      fe::AsyncCompletion dropped = fixture.take_pending();
    }
    runner.join();
    CHECK(result.status().code() == fe::StatusCode::Aborted);
    // A node bug, not a user cancel: nodes are stopped with Abort.
    CHECK(fixture.stop_modes.values() == std::vector<fe::StopMode>{fe::StopMode::Abort});
    CHECK(result.status().message().find("node 'a' (type t.async) process failed: asynchronous "
                                         "activation abandoned") != std::string::npos);
  }
  SUBCASE("emit after complete is rejected") {
    fe::Result<fe::SingleShotResult> result = fe::internal_error("not run");
    std::thread runner([&] { result = fixture.instance->run_single_shot(fixture.one_packet()); });
    fe::AsyncCompletion completion = fixture.take_pending();
    completion.complete();
    CHECK(completion.emit(0, fe_test::seq_packet(1)).code() == fe::StatusCode::FailedPrecondition);
    runner.join();
    REQUIRE(result.ok());
    CHECK(result->outputs.at("out").empty());
  }
  // Every case releases the input buffer.
  CHECK(fixture.pool.stats().in_use_blocks == 0);
}

TEST_CASE("defer() from a node that is not ExternalAsync fails the run") {
  fe::NodeRegistry registry;
  fe_test::NodeHooks hooks;
  hooks.process = [](fe::ProcessContext& ctx) {
    const fe::AsyncCompletion completion = ctx.defer();
    CHECK_FALSE(completion.valid());
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.sync", {"in"}, {}), hooks);
  fe::GraphBuilder builder("defer", registry);
  builder.add_node("s", "t.sync").add_input("in", {"s", "in"});
  const auto engine = fe_test::make_engine();
  fe::SingleShotRequest request;
  request.inputs["in"] = fe_test::seq_packets(1);
  const fe::Status status =
      engine->run_single_shot(fe_test::build(builder), std::move(request)).status();
  CHECK(status.code() == fe::StatusCode::FailedPrecondition);
  CHECK(status.message().find("only ExternalAsync nodes may defer") != std::string::npos);
}
