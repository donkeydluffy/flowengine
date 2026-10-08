// Run modes (PRD §7.3 FR-MAIN-001/003, §24.1 #2): the same node types in SingleShot,
// FiniteBatch and ContinuousStream graphs; batch progress, cancellation and retry from
// source offsets; stream pause/resume/drain; stop modes and graceful-stop escalation.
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

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "stream_support.h"

namespace {

using fe::RunMode;
using fe::RunState;
using fe_test::describe;
using fe_test::Observed;

constexpr std::int64_t kMs = 1'000'000;

// source -> forward -> sink, plus "in" -> forward2 -> "out" for graph inputs/outputs.
fe::GraphRevision pipeline(const fe::NodeRegistry& registry) {
  fe::GraphBuilder builder("pipeline", registry);
  builder.add_node("src", "t.source")
      .add_node("fwd", "t.forward")
      .add_node("sink", "t.sink")
      .connect({"src", "out"}, {"fwd", "in"})
      .connect({"fwd", "out"}, {"sink", "in"});
  return fe_test::build(builder);
}

std::uint64_t sum_offsets(const fe::RunProgress& progress) {
  std::uint64_t total = 0;
  for (const fe::SourceProgress& source : progress.sources) {
    total += source.has_position ? source.position.offset : 0;
  }
  return total;
}

}  // namespace

TEST_CASE(
    "acceptance #2: the same node types run in SingleShot, FiniteBatch and ContinuousStream") {
  // The node code below never asks which mode it runs in.
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::SourceSpec spec;
  spec.count = 50;
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe_test::add_forward_type(registry, "t.forward", observed);
  fe_test::add_sink_type(registry, "t.sink", observed);
  const auto engine = fe_test::make_engine();

  SUBCASE("SingleShot (graph input and output around the same transform)") {
    fe::GraphBuilder builder("single", registry);
    builder.add_node("fwd", "t.forward")
        .add_input("in", {"fwd", "in"})
        .add_output("out", {"fwd", "out"});
    fe::SingleShotRequest request;
    request.inputs["in"] = fe_test::seq_packets(20);
    const fe::Result<fe::SingleShotResult> result =
        engine->run_single_shot(fe_test::build(builder), std::move(request));
    REQUIRE(result.ok());
    CHECK(fe_test::sequences(result->outputs.at("out")) == fe_test::sequences([] {
            std::vector<fe::PacketRef> expected;
            for (fe::Packet& packet : fe_test::seq_packets(20)) {
              expected.push_back(std::make_shared<const fe::Packet>(std::move(packet)));
            }
            return expected;
          }()));
  }
  SUBCASE("SingleShot (source -> transform -> sink)") {
    REQUIRE(engine->run_single_shot(pipeline(registry), {}).ok());
    CHECK(observed.sunk.load() == 50);
    CHECK(observed.flushes.load() == 1);
  }
  SUBCASE("FiniteBatch") {
    auto instance = fe_test::instantiate(*engine, pipeline(registry));
    const fe::Result<fe::RunResult> result =
        instance->run_finite_batch(fe_test::stream_options(RunMode::FiniteBatch));
    REQUIRE(result.ok());
    INFO(result->status.to_string());
    CHECK(result->status.ok());
    CHECK(result->state == RunState::Completed);
    CHECK(result->mode == RunMode::FiniteBatch);
    CHECK(result->stop_mode == fe::StopMode::Graceful);
    CHECK(observed.sunk.load() == 50);
    CHECK(observed.flushes.load() == 1);
    CHECK(result->progress.fraction == doctest::Approx(1.0));
    CHECK(result->progress.finished_nodes == result->progress.nodes);
  }
  SUBCASE("ContinuousStream") {
    auto instance = fe_test::instantiate(*engine, pipeline(registry));
    REQUIRE(instance->start(fe_test::stream_options()).ok());
    const fe::RunResult result = fe_test::wait_result(*instance);  // the source ends after 50
    CHECK(result.status.ok());
    CHECK(result.state == RunState::Completed);
    CHECK(result.mode == RunMode::ContinuousStream);
    CHECK(observed.sunk.load() == 50);
    CHECK(observed.flushes.load() == 1);
  }
  const std::vector<std::uint64_t> sunk = observed.sequences();
  CHECK(std::is_sorted(sunk.begin(), sunk.end()));
}

TEST_CASE("FiniteBatch reports progress and source positions") {
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::SourceSpec spec;
  spec.count = 200;
  spec.pause = std::chrono::microseconds(200);
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe_test::add_forward_type(registry, "t.forward", observed);
  fe_test::add_sink_type(registry, "t.sink", observed);
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, pipeline(registry));

  fe_test::Recorder<double> fractions;
  fe::RunOptions options = fe_test::stream_options(RunMode::FiniteBatch);
  options.progress_interval_ns = 5 * kMs;
  options.on_progress = [&fractions](const fe::RunProgress& progress) {
    CHECK(progress.mode == RunMode::FiniteBatch);
    REQUIRE(progress.sources.size() == 1);
    CHECK(progress.sources[0].node == "src");
    CHECK(progress.sources[0].recovery == fe::SourceRecovery::Offset);
    fractions.add(progress.fraction);
  };
  const fe::Result<fe::RunResult> result = instance->run_finite_batch(std::move(options));
  REQUIRE(result.ok());
  CHECK(result->status.ok());
  const std::vector<double> seen = fractions.values();
  REQUIRE(seen.size() >= 2);
  CHECK(std::is_sorted(seen.begin(), seen.end()));
  CHECK(seen.back() <= 1.0);
  CHECK(result->progress.fraction == doctest::Approx(1.0));
  REQUIRE(result->progress.sources.size() == 1);
  const fe::SourceProgress& source = result->progress.sources[0];
  CHECK(source.done);
  CHECK(source.emitted == 200);
  CHECK(source.has_position);
  CHECK(source.position.offset == 200);
  CHECK(source.position.total == 200);
  CHECK(result->progress.source_packets == 200);
  CHECK(result->progress.sink_packets == 200);
  CHECK(instance->progress().state == RunState::Completed);
}

TEST_CASE("a cancelled FiniteBatch run can be retried from the reported offset") {
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::SourceSpec spec;
  spec.count = 400;
  spec.pause = std::chrono::microseconds(500);
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe_test::SourceSpec resumed = spec;
  fe_test::add_forward_type(registry, "t.forward", observed);
  fe_test::add_sink_type(registry, "t.sink", observed);
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, pipeline(registry));

  REQUIRE(instance->start(fe_test::stream_options(RunMode::FiniteBatch)).ok());
  REQUIRE(fe_test::eventually([&] { return observed.sunk.load() >= 20; }));
  instance->cancel();
  const fe::RunResult first = fe_test::wait_result(*instance);
  CHECK(first.status.code() == fe::StatusCode::Cancelled);
  CHECK(first.state == RunState::Cancelled);
  CHECK(first.stop_mode == fe::StopMode::Immediate);
  const std::uint64_t offset = sum_offsets(first.progress);
  CHECK(offset >= 20);
  CHECK(offset < 400);
  CHECK(first.progress.fraction < 1.0);

  // Retry: a second source type resumes from the reported offset.
  resumed.first = offset;
  fe::NodeRegistry retry_registry;
  Observed retry;
  fe_test::add_source_type(retry_registry, "t.source", resumed, retry);
  fe_test::add_forward_type(retry_registry, "t.forward", retry);
  fe_test::add_sink_type(retry_registry, "t.sink", retry);
  auto again = fe_test::instantiate(*engine, pipeline(retry_registry));
  const fe::Result<fe::RunResult> second =
      again->run_finite_batch(fe_test::stream_options(RunMode::FiniteBatch));
  REQUIRE(second.ok());
  CHECK(second->status.ok());
  CHECK(retry.sunk.load() == 400 - offset);
  const std::vector<std::uint64_t> rest = retry.sequences();
  REQUIRE_FALSE(rest.empty());
  CHECK(rest.front() == offset);
  CHECK(rest.back() == 399);
}

TEST_CASE("ContinuousStream: pause stops dispatch, resume continues, drain empties the graph") {
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::SourceSpec spec;  // unbounded
  spec.pause = std::chrono::microseconds(100);
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe_test::add_forward_type(registry, "t.forward", observed);
  fe_test::add_sink_type(registry, "t.sink", observed);
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, pipeline(registry));

  REQUIRE(instance->start(fe_test::stream_options()).ok());
  fe_test::require_state(*instance, RunState::Running);
  REQUIRE(fe_test::eventually([&] { return observed.sunk.load() >= 50; }));

  REQUIRE(instance->pause().ok());
  fe_test::require_state(*instance, RunState::Paused);
  const std::uint64_t emitted = observed.emitted.load();
  const std::uint64_t forwarded = observed.forwarded.load();
  const std::uint64_t sunk = observed.sunk.load();
  std::this_thread::sleep_for(std::chrono::milliseconds(30));
  CHECK(observed.emitted.load() == emitted);  // no activation while paused
  CHECK(observed.forwarded.load() == forwarded);
  CHECK(observed.sunk.load() == sunk);
  CHECK(instance->progress().state == RunState::Paused);

  REQUIRE(instance->resume().ok());
  CHECK(instance->state() == RunState::Running);
  REQUIRE(fe_test::eventually([&] { return observed.sunk.load() >= sunk + 50; }));

  REQUIRE(instance->drain().ok());
  fe_test::require_state(*instance, RunState::Drained);
  // Everything the source emitted reached the sink; the source is not activated.
  CHECK(observed.sunk.load() == observed.emitted.load());
  const std::uint64_t drained = observed.emitted.load();
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  CHECK(observed.emitted.load() == drained);
  CHECK(observed.flushes.load() == 0);  // draining is not the end of the stream

  REQUIRE(instance->resume().ok());
  REQUIRE(fe_test::eventually([&] { return observed.sunk.load() >= drained + 20; }));
  REQUIRE(instance->stop(fe::StopRequest::graceful()).ok());
  const fe::RunResult result = fe_test::wait_result(*instance);
  CHECK(result.status.ok());
  CHECK(result.state == RunState::Completed);
  CHECK(result.stop_mode == fe::StopMode::Graceful);
  CHECK(observed.sunk.load() == observed.emitted.load());
  CHECK(observed.flushes.load() == 1);
  CHECK(result.stats.unconsumed_packets == 0);
}

TEST_CASE("stop modes") {
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::SourceSpec spec;
  spec.pause = std::chrono::microseconds(100);
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe_test::add_forward_type(registry, "t.forward", observed);
  const auto engine = fe_test::make_engine();

  SUBCASE("Graceful: sources end, everything drains and is flushed") {
    fe_test::add_sink_type(registry, "t.sink", observed);
    auto instance = fe_test::instantiate(*engine, pipeline(registry));
    REQUIRE(instance->start(fe_test::stream_options()).ok());
    REQUIRE(fe_test::eventually([&] { return observed.sunk.load() >= 30; }));
    REQUIRE(instance->stop(fe::StopRequest::graceful(10'000 * kMs)).ok());
    const fe::RunResult result = fe_test::wait_result(*instance);
    CHECK(result.status.ok());
    CHECK(result.state == RunState::Completed);
    CHECK(observed.sunk.load() == observed.emitted.load());
    CHECK(observed.flushes.load() == 1);
    CHECK(result.stats.unconsumed_packets == 0);
    const std::scoped_lock lock(observed.mutex);
    CHECK(observed.stop_modes ==
          std::vector<fe::StopMode>{fe::StopMode::Graceful, fe::StopMode::Graceful});
  }
  SUBCASE("Immediate: queued data is discarded, nothing is flushed") {
    fe_test::add_sink_type(registry, "t.sink", observed, std::chrono::microseconds(2000));
    auto instance = fe_test::instantiate(*engine, pipeline(registry));
    REQUIRE(instance->start(fe_test::stream_options()).ok());
    REQUIRE(fe_test::eventually([&] { return observed.sunk.load() >= 5; }));
    REQUIRE(instance->stop(fe::StopRequest::immediate()).ok());
    const fe::RunResult result = fe_test::wait_result(*instance);
    CHECK(result.status.code() == fe::StatusCode::Cancelled);
    CHECK(result.state == RunState::Cancelled);
    CHECK(result.stop_mode == fe::StopMode::Immediate);
    CHECK(observed.flushes.load() == 0);
    CHECK(observed.cancels.load() >= 1);
    CHECK(observed.sunk.load() + result.stats.unconsumed_packets <= observed.emitted.load());
    const std::scoped_lock lock(observed.mutex);
    CHECK(observed.stop_modes ==
          std::vector<fe::StopMode>{fe::StopMode::Immediate, fe::StopMode::Immediate});
  }
  SUBCASE("Abort") {
    fe_test::add_sink_type(registry, "t.sink", observed);
    auto instance = fe_test::instantiate(*engine, pipeline(registry));
    REQUIRE(instance->start(fe_test::stream_options()).ok());
    REQUIRE(fe_test::eventually([&] { return observed.sunk.load() >= 5; }));
    REQUIRE(instance->stop(fe::StopRequest::abort()).ok());
    const fe::RunResult result = fe_test::wait_result(*instance);
    CHECK(result.status.code() == fe::StatusCode::Aborted);
    CHECK(result.state == RunState::Aborted);
    CHECK(result.stop_mode == fe::StopMode::Abort);
    const std::scoped_lock lock(observed.mutex);
    CHECK(observed.stop_modes ==
          std::vector<fe::StopMode>{fe::StopMode::Abort, fe::StopMode::Abort});
  }
}

TEST_CASE("a graceful stop that times out escalates") {
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::SourceSpec spec;
  spec.pause = std::chrono::microseconds(100);
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe_test::add_forward_type(registry, "t.forward", observed);
  fe_test::Gate release;
  fe_test::NodeHooks stuck;  // its flush never finishes until released
  stuck.process = [&observed](fe::ProcessContext&) {
    observed.sunk.fetch_add(1);
    return fe::Status();
  };
  stuck.flush = [&release](fe::ProcessContext&) {
    release.wait();
    return fe::Status();
  };
  stuck.on_cancel = [&release] { release.open(); };
  stuck.stop = [&observed](fe::LifecycleContext&, fe::StopMode mode) {
    const std::scoped_lock lock(observed.mutex);
    observed.stop_modes.push_back(mode);
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.sink", {"in"}, {}), stuck);
  const auto engine = fe_test::make_engine();

  for (const fe::StopMode escalation : {fe::StopMode::Immediate, fe::StopMode::Abort}) {
    CAPTURE(fe::stop_mode_name(escalation));
    release.reset();
    {
      const std::scoped_lock lock(observed.mutex);
      observed.stop_modes.clear();
    }
    auto instance = fe_test::instantiate(*engine, pipeline(registry));
    REQUIRE(instance->start(fe_test::stream_options()).ok());
    REQUIRE(fe_test::eventually([&] { return observed.sunk.load() >= 5; }));
    const auto started = std::chrono::steady_clock::now();
    REQUIRE(instance->stop(fe::StopRequest::graceful(50 * kMs, escalation)).ok());
    fe_test::require_state(*instance, RunState::Stopping);
    const fe::RunResult result = fe_test::wait_result(*instance);
    CHECK(std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(50));
    INFO(result.status.to_string());
    CHECK(result.status.message().find("graceful stop did not finish") != std::string::npos);
    CHECK(result.stop_mode == escalation);
    if (escalation == fe::StopMode::Immediate) {
      CHECK(result.state == RunState::Cancelled);
      CHECK(result.status.code() == fe::StatusCode::Cancelled);
    } else {
      CHECK(result.state == RunState::Aborted);
      CHECK(result.status.code() == fe::StatusCode::Aborted);
    }
    const std::scoped_lock lock(observed.mutex);
    CHECK(observed.stop_modes == std::vector<fe::StopMode>{escalation, escalation});
  }
}

TEST_CASE("run control API: states and misuse") {
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::SourceSpec spec;
  spec.pause = std::chrono::microseconds(200);
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe_test::add_forward_type(registry, "t.forward", observed);
  fe_test::add_sink_type(registry, "t.sink", observed);
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, pipeline(registry));

  CHECK(instance->state() == RunState::Idle);
  CHECK(instance->pause().code() == fe::StatusCode::FailedPrecondition);
  CHECK(instance->stop().code() == fe::StatusCode::FailedPrecondition);
  CHECK(instance->inject_barrier("b").status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(instance->wait(0).status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(instance->start(fe_test::stream_options(RunMode::SingleShot)).code() ==
        fe::StatusCode::InvalidArgument);
  fe::RunOptions unknown = fe_test::stream_options();
  unknown.inputs["nope"] = {};
  CHECK(instance->start(std::move(unknown)).code() == fe::StatusCode::InvalidArgument);

  REQUIRE(instance->start(fe_test::stream_options()).ok());
  CHECK(instance->start(fe_test::stream_options()).code() == fe::StatusCode::FailedPrecondition);
  CHECK(instance->run_single_shot({}).status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(instance->wait(1 * kMs).status().code() == fe::StatusCode::DeadlineExceeded);
  CHECK(instance->wait_for_state(RunState::Paused, 1 * kMs).status().code() ==
        fe::StatusCode::DeadlineExceeded);
  fe_test::require_state(*instance, RunState::Running);
  REQUIRE(instance->stop(fe::StopRequest::immediate()).ok());
  // Waiting for a state the run can no longer reach fails once it ended.
  CHECK(instance->wait_for_state(RunState::Paused).status().code() ==
        fe::StatusCode::FailedPrecondition);
  CHECK(fe_test::wait_result(*instance).state == RunState::Cancelled);
  CHECK(instance->wait(0).status().code() == fe::StatusCode::FailedPrecondition);  // collected

  // A new run on the same instance; destroying the instance stops it.
  REQUIRE(instance->start(fe_test::stream_options()).ok());
  fe_test::require_state(*instance, RunState::Running);
  instance.reset();
}

TEST_CASE("outputs of a stream go to the output callback") {
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::add_forward_type(registry, "t.forward", observed);
  fe::GraphBuilder builder("io", registry);
  builder.add_node("fwd", "t.forward")
      .add_input("in", {"fwd", "in"})
      .add_output("out", {"fwd", "out"});
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, fe_test::build(builder));
  fe_test::Recorder<std::uint64_t> received;
  fe::RunOptions options = fe_test::stream_options();
  options.inputs["in"] = fe_test::seq_packets(10);
  options.max_output_packets = 1;  // not used with a callback
  options.on_output = [&received](std::string_view output, const fe::PacketRef& packet) {
    CHECK(output == "out");
    received.add(packet->header().sequence);
  };
  REQUIRE(instance->start(std::move(options)).ok());
  const fe::RunResult result = fe_test::wait_result(*instance);  // the input ends
  CHECK(result.status.ok());
  CHECK(result.outputs.empty());
  CHECK(received.values() == std::vector<std::uint64_t>{0, 1, 2, 3, 4, 5, 6, 7, 8, 9});
}

TEST_CASE("backpressure reaches the sources of a stream") {
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::add_source_type(registry, "t.source", {}, observed);
  fe_test::add_forward_type(registry, "t.forward", observed);
  fe_test::add_sink_type(registry, "t.sink", observed, std::chrono::microseconds(1000));
  fe::GraphBuilder builder("bp", registry);
  builder.add_node("src", "t.source")
      .add_node("fwd", "t.forward")
      .add_node("sink", "t.sink")
      .connect({"src", "out"}, {"fwd", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 4))
      .connect({"fwd", "out"}, {"sink", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 4));
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, fe_test::build(builder));
  REQUIRE(instance->start(fe_test::stream_options()).ok());
  for (int i = 0; i < 20; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(5));
    // In flight between source and sink: two queues of 4, one packet in each node, and
    // the counters' own lag.
    CHECK(observed.emitted.load() - observed.sunk.load() <= 12);
  }
  REQUIRE(instance->stop(fe::StopRequest::graceful()).ok());
  const fe::RunResult result = fe_test::wait_result(*instance);
  CHECK(result.status.ok());
  CHECK(observed.sunk.load() == observed.emitted.load());
  for (const fe::EdgeMetrics& edge : instance->edge_metrics()) {
    CHECK(edge.peak_depth <= 4);
    CHECK(edge.backpressure_events > 0);
  }
}

// ---- Regressions found in review ----

TEST_CASE("a refused run_single_shot leaves the active stream's callbacks alone") {
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::SourceSpec spec;
  spec.count = 5000;
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe_test::add_forward_type(registry, "t.forward", observed);
  fe::GraphBuilder builder("cb", registry);
  builder.add_node("src", "t.source")
      .add_node("fwd", "t.forward")
      .connect({"src", "out"}, {"fwd", "in"})
      .add_output("out", {"fwd", "out"});
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, fe_test::build(builder));
  std::atomic<std::uint64_t> received{0};
  fe::RunOptions options = fe_test::stream_options(RunMode::FiniteBatch);
  options.max_output_packets = 10;  // collecting instead of calling back would fail the run
  options.on_output = [&received](std::string_view, const fe::PacketRef&) {
    received.fetch_add(1);
  };
  REQUIRE(instance->start(std::move(options)).ok());
  CHECK(instance->run_single_shot({}).status().code() == fe::StatusCode::FailedPrecondition);
  const fe::RunResult result = fe_test::wait_result(*instance);
  INFO(result.status.to_string());
  CHECK(result.status.ok());
  CHECK(received.load() == 5000);
  CHECK(result.outputs.empty());
}

TEST_CASE("concurrent wait() calls: one gets the result, the other does not hang") {
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::SourceSpec spec;
  spec.count = 200;
  spec.pause = std::chrono::microseconds(100);
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe_test::add_forward_type(registry, "t.forward", observed);
  fe_test::add_sink_type(registry, "t.sink", observed);
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, pipeline(registry));
  for (int round = 0; round < 5; ++round) {
    REQUIRE(instance->start(fe_test::stream_options(RunMode::FiniteBatch)).ok());
    std::atomic<int> collected{0};
    std::atomic<int> refused{0};
    const auto waiter = [&] {
      const fe::Result<fe::RunResult> result = instance->wait(30'000 * kMs);
      if (result.ok()) {
        collected.fetch_add(1);
      } else if (result.status().code() == fe::StatusCode::FailedPrecondition) {
        refused.fetch_add(1);
      }
    };
    std::thread first(waiter);
    std::thread second(waiter);
    first.join();
    second.join();
    CHECK(collected.load() == 1);
    CHECK(refused.load() == 1);
  }
}

TEST_CASE("a graceful stop reports the consumed fraction, not completion") {
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::SourceSpec spec;
  spec.count = 100000;
  spec.pause = std::chrono::microseconds(50);
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe_test::add_forward_type(registry, "t.forward", observed);
  fe_test::add_sink_type(registry, "t.sink", observed);
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, pipeline(registry));
  REQUIRE(instance->start(fe_test::stream_options(RunMode::FiniteBatch)).ok());
  REQUIRE(fe_test::eventually([&] { return observed.sunk.load() >= 20; }));
  REQUIRE(instance->stop(fe::StopRequest::graceful()).ok());
  const fe::RunResult result = fe_test::wait_result(*instance);
  CHECK(result.status.ok());
  REQUIRE(result.progress.sources.size() == 1);
  CHECK(result.progress.sources[0].done);
  CHECK(result.progress.sources[0].position.offset < 100000);
  CHECK(result.progress.fraction < 1.0);
  CHECK(result.progress.fraction ==
        doctest::Approx(static_cast<double>(result.progress.sources[0].position.offset) / 100000));
}

TEST_CASE("concurrent start() calls never start two runs or lose a control thread") {
  fe::NodeRegistry registry;
  Observed observed;
  fe_test::SourceSpec spec;
  spec.count = 3;
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe_test::add_forward_type(registry, "t.forward", observed);
  fe_test::add_sink_type(registry, "t.sink", observed);
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, pipeline(registry));
  std::atomic<int> started{0};
  const auto starter = [&] {
    for (int i = 0; i < 100; ++i) {
      if (instance->start(fe_test::stream_options(RunMode::FiniteBatch)).ok()) {
        started.fetch_add(1);
      }
    }
  };
  std::thread a(starter);
  std::thread b(starter);
  a.join();
  b.join();
  CHECK(started.load() > 0);
  fe_test::require_state(*instance, RunState::Completed);
  instance.reset();  // joins whichever control thread is left
}
