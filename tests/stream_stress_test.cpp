// Long-running stream stress (fragile assumption of docs/plan-milestone-a.md under
// ContinuousStream): several sources, fan-out, a dropping preview edge, a spilling edge,
// an asynchronous node, backpressure, pause/resume, drain, barriers and both a graceful
// stop and a cancellation. Payload buffers come from one bounded pool: acquisition never
// fails (memory stays bounded), queues stay within their bounds, and every buffer returns
// to the pool after each run (no leaks; ASan/TSan in CI).
#include <array>
#include <atomic>
#include <chrono>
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
#include "stream_support.h"
#include "test_support.h"

namespace {

using fe::RunState;
using fe_test::describe;

constexpr std::int64_t kMs = 1'000'000;

// Completes deferred activations on its own thread after a short random delay.
class Executor {
 public:
  Executor() : thread_([this] { run(); }) {}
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
    thread_.join();
  }

  void submit(fe::AsyncCompletion completion) {
    {
      const std::scoped_lock lock(mutex_);
      jobs_.push_back(std::move(completion));
    }
    cv_.notify_one();
  }

 private:
  void run() {
    std::minstd_rand random(99);
    for (;;) {
      fe::AsyncCompletion job;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
        if (jobs_.empty()) {
          return;
        }
        job = std::move(jobs_.front());
        jobs_.pop_front();
      }
      std::this_thread::sleep_for(std::chrono::microseconds(random() % 200));
      (void)job.emit(0, job.input_ref(0));
      job.complete();
    }
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<fe::AsyncCompletion> jobs_;
  bool stopping_ = false;
  std::thread thread_;
};

struct Counters {
  std::array<std::atomic<std::uint64_t>, 3> emitted{};
  std::atomic<std::uint64_t> sink_a{0};
  std::atomic<std::uint64_t> merged{0};
  std::atomic<std::uint64_t> preview{0};
  std::atomic<std::uint64_t> acquire_failures{0};
};

void touch(const fe::Packet& packet) {
  // A premature release would be caught by ASan.
  volatile std::byte first = packet.payload(0).data()[0];
  (void)first;
}

void register_types(fe::NodeRegistry& registry, const fe::BufferPool& pool, Counters& counters,
                    Executor& executor) {
  for (std::size_t i = 0; i < 3; ++i) {
    fe_test::NodeHooks source;
    auto next = std::make_shared<std::uint64_t>(0);
    const auto pause = std::chrono::microseconds(i == 0 ? 20 : (i == 1 ? 100 : 300));
    source.start = [next](fe::LifecycleContext&) {
      *next = 0;
      return fe::Status();
    };
    source.process = [&pool, &counters, next, pause, i](fe::ProcessContext& ctx) {
      std::this_thread::sleep_for(pause);
      fe::Result<fe::WritableLease> lease = pool.acquire(256);
      if (!lease.ok()) {
        counters.acquire_failures.fetch_add(1);
        return fe::Status();
      }
      lease->data()[0] = std::byte{42};
      fe::Packet packet;
      packet.header().sequence = *next;
      packet.header().event_time_ns = static_cast<std::int64_t>(*next);
      FE_RETURN_IF_ERROR(packet.add_payload(fe::BufferView(std::move(lease).value().publish())));
      const fe::Status status = ctx.emit(0, std::move(packet));
      if (!status.ok()) {
        return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
      }
      counters.emitted[i].fetch_add(1);
      ++*next;
      fe::SourcePosition position;
      position.offset = *next;
      FE_RETURN_IF_ERROR(ctx.report_position(position));
      if (*next % 16 == 0) {
        const fe::Status mark = ctx.emit(0, fe::make_watermark(static_cast<std::int64_t>(*next)));
        if (!mark.ok() && mark.code() != fe::StatusCode::Cancelled) {
          return mark;
        }
      }
      return fe::Status();
    };
    fe::NodeDescriptor descriptor = describe("t.gen" + std::to_string(i), {}, {"out"});
    descriptor.source_recovery = fe::SourceRecovery::Offset;
    fe_test::add_type(registry, descriptor, source);
  }
  fe_test::NodeHooks work;
  work.process = [](fe::ProcessContext& ctx) {
    thread_local std::minstd_rand random(std::random_device{}());
    touch(*ctx.input(0));
    std::this_thread::sleep_for(std::chrono::microseconds(random() % 100));
    const fe::Status status = ctx.emit(0, ctx.input_ref(0));
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  };
  fe_test::add_type(registry, describe("t.work", {"in"}, {"out"}, fe::Concurrency::reentrant()),
                    work);
  fe_test::add_type(registry, describe("t.serial", {"in"}, {"out"}), work);
  fe_test::NodeHooks async;
  async.process = [&executor](fe::ProcessContext& ctx) {
    touch(*ctx.input(0));
    executor.submit(ctx.defer());
    return fe::Status();
  };
  fe_test::add_type(
      registry, describe("t.async", {"in"}, {"out"}, fe::Concurrency::external_async(4)), async);
  fe_test::NodeHooks sink_a;
  sink_a.process = [&counters](fe::ProcessContext& ctx) {
    touch(*ctx.input(0));
    counters.sink_a.fetch_add(1);
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.sink", {"in"}, {}, fe::Concurrency::max_concurrency(2)),
                    sink_a);
  fe_test::NodeHooks merged;
  merged.process = [&counters](fe::ProcessContext& ctx) {
    touch(*ctx.input(0));
    counters.merged.fetch_add(1);
    return fe::Status();
  };
  fe::NodeDescriptor merge = describe("t.merge", {"in"}, {});
  merge.inputs[0].fan_in = fe::FanIn::Merge;
  fe_test::add_type(registry, merge, merged);
  fe_test::NodeHooks preview;
  preview.process = [&counters](fe::ProcessContext& ctx) {
    touch(*ctx.input(0));
    std::this_thread::sleep_for(std::chrono::microseconds(500));
    counters.preview.fetch_add(1);
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.preview", {"in"}, {}), preview);
}

fe::GraphRevision stress_graph(const fe::NodeRegistry& registry) {
  using fe::EdgeOptions;
  using fe::QueueFullPolicy;
  fe::GraphBuilder builder("stream_stress", registry);
  EdgeOptions spill = EdgeOptions::with_policy(QueueFullPolicy::SpillToDisk, 4);
  spill.spill.max_packets = 32;
  builder.add_node("s0", "t.gen0")
      .add_node("s1", "t.gen1")
      .add_node("s2", "t.gen2")
      .add_node("w0", "t.work")
      .add_node("a1", "t.async", fe_test::on_domain("io"))
      .add_node("w2", "t.serial")
      .add_node("sink", "t.sink")
      .add_node("merge", "t.merge")
      .add_node("preview", "t.preview")
      .connect({"s0", "out"}, {"w0", "in"}, EdgeOptions::with_policy(QueueFullPolicy::Block, 8))
      .connect({"w0", "out"}, {"sink", "in"}, EdgeOptions::with_policy(QueueFullPolicy::Block, 8))
      .connect({"s0", "out"}, {"preview", "in"},
               EdgeOptions::with_policy(QueueFullPolicy::LatestOnly, 1))
      .connect({"s1", "out"}, {"a1", "in"}, EdgeOptions::with_policy(QueueFullPolicy::Block, 4))
      .connect({"a1", "out"}, {"merge", "in"}, EdgeOptions::with_policy(QueueFullPolicy::Block, 4))
      .connect({"s2", "out"}, {"w2", "in"}, spill)
      .connect({"w2", "out"}, {"merge", "in"}, EdgeOptions::with_policy(QueueFullPolicy::Block, 4));
  return fe_test::build(builder);
}

void check_bounds(const fe::GraphInstance& instance, const fe::BufferPool& pool) {
  for (const fe::EdgeMetrics& edge : instance.edge_metrics()) {
    CAPTURE(edge.id);
    CHECK(edge.depth <= edge.max_packets);
    CHECK(edge.peak_depth <= edge.max_packets);
    CHECK(edge.staged <= 16);
  }
  CHECK(pool.stats().in_use_blocks <= 256);
}

}  // namespace

TEST_CASE("stress: a multi-source stream under pause/resume/drain/barriers stays bounded") {
  const auto duration = std::chrono::milliseconds(fe_test::kSanitized ? 2000 : 3000);
  const fe::BufferPool pool = fe_test::make_pool(256, 256);
  Counters counters;
  Executor executor;
  fe::NodeRegistry registry;
  register_types(registry, pool, counters, executor);
  fe::EngineOptions options;
  options.default_domain_workers = 4;
  options.domains.push_back(fe_test::domain("io", 2));
  const auto engine = fe_test::make_engine(std::move(options));
  auto instance = fe_test::instantiate(*engine, stress_graph(registry));
  std::minstd_rand random(2024);

  for (const bool graceful : {true, false}) {
    CAPTURE(graceful);
    for (auto& emitted : counters.emitted) {
      emitted = 0;
    }
    counters.sink_a = 0;
    counters.merged = 0;
    counters.preview = 0;
    REQUIRE(instance->start(fe_test::stream_options()).ok());
    fe_test::require_state(*instance, RunState::Running);
    int pauses = 0;
    int drains = 0;
    int barriers = 0;
    const auto end = std::chrono::steady_clock::now() + duration / 2;
    while (std::chrono::steady_clock::now() < end) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20 + random() % 40));
      check_bounds(*instance, pool);
      switch (random() % 4) {
        case 0: {
          REQUIRE(instance->pause().ok());
          fe_test::require_state(*instance, RunState::Paused);
          const fe::RunProgress before = instance->progress();
          std::this_thread::sleep_for(std::chrono::milliseconds(5));
          CHECK(instance->progress().activations == before.activations);
          REQUIRE(instance->resume().ok());
          ++pauses;
          break;
        }
        case 1: {
          REQUIRE(instance->drain().ok());
          fe_test::require_state(*instance, RunState::Drained);
          for (const fe::EdgeMetrics& edge : instance->edge_metrics()) {
            CHECK(edge.depth == 0);  // every node forwards what it gets: nothing is left
            CHECK(edge.spill_depth == 0);
          }
          CHECK(counters.sink_a.load() == counters.emitted[0].load());
          REQUIRE(instance->resume().ok());
          ++drains;
          break;
        }
        default: {
          const fe::Result<std::uint64_t> id = instance->inject_barrier("stress");
          REQUIRE(id.ok());
          const fe::Result<fe::BarrierInfo> info = instance->wait_barrier(*id, 20'000 * kMs);
          INFO(info.status().to_string());
          REQUIRE(info.ok());
          CHECK(info->state == fe::BarrierState::Completed);
          CHECK(info->sinks_reached == 3);
          ++barriers;
          break;
        }
      }
    }
    if (graceful) {
      REQUIRE(instance->stop(fe::StopRequest::graceful(20'000 * kMs)).ok());
    } else {
      instance->cancel();
    }
    const fe::RunResult result = fe_test::wait_result(*instance);
    INFO(result.status.to_string());
    MESSAGE("graceful=" << graceful << " emitted=" << counters.emitted[0].load() << "/"
                        << counters.emitted[1].load() << "/" << counters.emitted[2].load()
                        << " pauses=" << pauses << " drains=" << drains << " barriers=" << barriers
                        << " activations=" << result.stats.activations);
    if (graceful) {
      CHECK(result.status.ok());
      CHECK(result.state == RunState::Completed);
      // Lossless paths deliver everything; the preview path may drop.
      CHECK(counters.sink_a.load() == counters.emitted[0].load());
      CHECK(counters.merged.load() == counters.emitted[1].load() + counters.emitted[2].load());
      CHECK(counters.preview.load() <= counters.emitted[0].load());
      CHECK(result.stats.unconsumed_packets == 0);
    } else {
      CHECK(result.state == RunState::Cancelled);
    }
    CHECK(counters.acquire_failures.load() == 0);  // memory stayed bounded
    check_bounds(*instance, pool);
    CHECK(pool.stats().in_use_blocks == 0);  // nothing leaked
    const fe::BufferTrackingReport report = pool.tracking_report();
    if (report.enabled) {
      CHECK(report.outstanding.empty());
    }
  }
  instance.reset();
  CHECK(pool.stats().in_use_blocks == 0);
}
