// Timeouts (FR-NODE-017/018): per-activation timeouts of asynchronous nodes with their
// policy, completion racing timeouts and Abort stops (exactly one outcome wins), and
// lifecycle call timeouts with their failure policy.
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

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "stream_support.h"

namespace {

using fe::RunState;
using fe_test::describe;

constexpr std::int64_t kMs = 1'000'000;

// Keeps completion handles until the test completes or drops them.
class Handles {
 public:
  void add(fe::AsyncCompletion handle) {
    const std::scoped_lock lock(mutex_);
    handles_.push_back(std::move(handle));
  }
  std::vector<fe::AsyncCompletion> take() {
    const std::scoped_lock lock(mutex_);
    std::vector<fe::AsyncCompletion> taken = std::move(handles_);
    handles_.clear();
    return taken;
  }
  std::size_t size() const {
    const std::scoped_lock lock(mutex_);
    return handles_.size();
  }

 private:
  mutable std::mutex mutex_;
  std::vector<fe::AsyncCompletion> handles_;
};

// "t.async": an ExternalAsync node that defers every activation into `handles`.
void add_holding_type(fe::NodeRegistry& registry, Handles& handles, std::uint32_t in_flight = 4) {
  fe_test::NodeHooks hooks;
  hooks.process = [&handles](fe::ProcessContext& ctx) {
    handles.add(ctx.defer());
    return fe::Status();
  };
  fe_test::add_type(
      registry, describe("t.async", {"in"}, {"out"}, fe::Concurrency::external_async(in_flight)),
      hooks);
}

fe::GraphRevision async_graph(const fe::NodeRegistry& registry, fe::NodeOptions options) {
  fe::GraphBuilder builder("async", registry);
  builder.add_node("a", "t.async", std::move(options))
      .add_input("in", {"a", "in"})
      .add_output("out", {"a", "out"});
  return fe_test::build(builder);
}

class CaptureSink final : public fe::LogSink {
 public:
  void write(const fe::LogRecord& record) noexcept override {
    const std::scoped_lock lock(mutex_);
    messages_.push_back(std::string(record.component) + ": " + std::string(record.message));
  }
  bool contains(const std::string& text) const {
    const std::scoped_lock lock(mutex_);
    for (const std::string& message : messages_) {
      if (message.find(text) != std::string::npos) {
        return true;
      }
    }
    return false;
  }

 private:
  mutable std::mutex mutex_;
  std::vector<std::string> messages_;
};

// Blocks until released or cancelled (on_cancel).
class Blocker {
 public:
  void block(std::chrono::milliseconds limit) {
    std::unique_lock lock(mutex_);
    cv_.wait_for(lock, limit, [this] { return released_; });
  }
  void release() {
    {
      const std::scoped_lock lock(mutex_);
      released_ = true;
    }
    cv_.notify_all();
  }

 private:
  std::mutex mutex_;
  std::condition_variable cv_;
  bool released_ = false;
};

}  // namespace

TEST_CASE("an asynchronous activation that never completes times out (FailRun)") {
  fe::NodeRegistry registry;
  Handles handles;
  add_holding_type(registry, handles);
  fe::NodeOptions options;
  options.activation_timeout_ns = 50 * kMs;
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, async_graph(registry, options));
  fe::SingleShotRequest request;
  request.inputs["in"] = fe_test::seq_packets(1);
  const auto started = std::chrono::steady_clock::now();
  const fe::Result<fe::SingleShotResult> result = instance->run_single_shot(std::move(request));
  CHECK(std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(50));
  CHECK(result.status().code() == fe::StatusCode::DeadlineExceeded);
  CHECK(result.status().message().find("activation exceeded its timeout of 50 ms") !=
        std::string::npos);
  std::vector<fe::AsyncCompletion> pending = handles.take();
  REQUIRE(pending.size() == 1);
  CHECK(pending[0].cancelled());
  CHECK(pending[0].emit(0, pending[0].input_ref(0)).code() == fe::StatusCode::FailedPrecondition);
  CHECK_FALSE(pending[0].complete());  // the timeout won
}

TEST_CASE("Drop drops a timed-out asynchronous activation and the run continues") {
  fe::NodeRegistry registry;
  std::atomic<int> calls{0};
  Handles stuck;
  fe_test::NodeHooks hooks;
  hooks.process = [&](fe::ProcessContext& ctx) {
    fe::AsyncCompletion handle = ctx.defer();
    if (calls.fetch_add(1) == 1) {
      stuck.add(std::move(handle));  // never completed
      return fe::Status();
    }
    (void)handle.emit(0, handle.input_ref(0));
    CHECK(handle.complete());
    return fe::Status();
  };
  fe_test::add_type(
      registry, describe("t.async", {"in"}, {"out"}, fe::Concurrency::external_async(1)), hooks);
  fe::NodeOptions options;
  options.activation_timeout_ns = 30 * kMs;
  options.activation_timeout_policy = fe::ActivationTimeoutPolicy::Drop;
  const auto engine = fe_test::make_engine();
  fe::SingleShotRequest request;
  request.inputs["in"] = fe_test::seq_packets(5);
  const fe::Result<fe::SingleShotResult> result =
      engine->run_single_shot(async_graph(registry, options), std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  CHECK(result->stats.activation_timeouts == 1);
  CHECK(fe_test::sequences(result->outputs.at("out")) == std::vector<std::uint64_t>{0, 2, 3, 4});
  std::vector<fe::AsyncCompletion> late = stuck.take();
  REQUIRE(late.size() == 1);
  CHECK_FALSE(late[0].complete());
}

TEST_CASE("a completion racing its timeout: exactly one outcome wins") {
  const int iterations = fe_test::kSanitized ? 100 : 400;
  fe::NodeRegistry registry;
  std::atomic<int> won{0};
  std::atomic<int> lost{0};
  std::mutex mutex;
  std::condition_variable cv;
  std::deque<fe::AsyncCompletion> queue;
  bool stopping = false;
  // An external runtime completing each activation after a random delay around the
  // timeout.
  std::thread executor([&] {
    std::minstd_rand random(7);
    for (;;) {
      fe::AsyncCompletion handle;
      {
        std::unique_lock lock(mutex);
        cv.wait(lock, [&] { return stopping || !queue.empty(); });
        if (queue.empty()) {
          return;
        }
        handle = std::move(queue.front());
        queue.pop_front();
      }
      std::this_thread::sleep_for(std::chrono::microseconds(random() % 2000));
      (void)handle.emit(0, handle.input_ref(0));
      if (handle.complete()) {
        won.fetch_add(1);
      } else {
        lost.fetch_add(1);
      }
    }
  });
  fe_test::NodeHooks hooks;
  hooks.process = [&](fe::ProcessContext& ctx) {
    {
      const std::scoped_lock lock(mutex);
      queue.push_back(ctx.defer());
    }
    cv.notify_one();
    return fe::Status();
  };
  fe_test::add_type(
      registry, describe("t.async", {"in"}, {"out"}, fe::Concurrency::external_async(8)), hooks);
  fe::NodeOptions options;
  options.activation_timeout_ns = 1 * kMs;
  options.activation_timeout_policy = fe::ActivationTimeoutPolicy::Drop;
  CaptureSink quiet;  // one warning per dropped activation
  fe::EngineOptions engine_options;
  engine_options.hooks.log_sink = &quiet;
  const auto engine = fe_test::make_engine(engine_options);
  auto instance = fe_test::instantiate(*engine, async_graph(registry, options));
  std::uint64_t timeouts = 0;
  std::uint64_t outputs = 0;
  constexpr int kPerRun = 20;
  for (int round = 0; round < iterations / kPerRun; ++round) {
    fe::SingleShotRequest request;
    request.inputs["in"] = fe_test::seq_packets(kPerRun);
    const fe::Result<fe::SingleShotResult> result = instance->run_single_shot(std::move(request));
    INFO(result.status().to_string());
    REQUIRE(result.ok());
    timeouts += result->stats.activation_timeouts;
    outputs += result->outputs.at("out").size();
  }
  {
    const std::scoped_lock lock(mutex);
    stopping = true;
  }
  cv.notify_all();
  executor.join();
  const int total = (iterations / kPerRun) * kPerRun;
  CHECK(won.load() + lost.load() == total);
  CHECK(static_cast<std::uint64_t>(lost.load()) == timeouts);  // each loss is one timeout
  CHECK(outputs >= static_cast<std::uint64_t>(won.load()));    // winners emitted first
  CHECK(outputs <= static_cast<std::uint64_t>(total));
  MESSAGE("completed=" << won.load() << " timed out=" << lost.load());
}

TEST_CASE("Abort completes pending asynchronous activations; Immediate waits for them") {
  fe::NodeRegistry registry;
  Handles handles;
  add_holding_type(registry, handles, 2);
  fe_test::Observed observed;
  fe_test::add_source_type(registry, "t.source", {}, observed);
  fe::GraphBuilder builder("abort", registry);
  const int timeout_ms = fe_test::kSanitized ? 1000 : 400;
  fe::NodeOptions options;
  options.activation_timeout_ns = timeout_ms * kMs;  // bounds the Immediate case
  builder.add_node("src", "t.source")
      .add_node("a", "t.async", options)
      .connect({"src", "out"}, {"a", "in"});
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, fe_test::build(builder));

  SUBCASE("Abort") {
    REQUIRE(instance->start(fe_test::stream_options()).ok());
    REQUIRE(fe_test::eventually([&] { return handles.size() == 2; }));
    const auto started = std::chrono::steady_clock::now();
    REQUIRE(instance->stop(fe::StopRequest::abort()).ok());
    const fe::RunResult result = fe_test::wait_result(*instance);
    CHECK(std::chrono::steady_clock::now() - started <
          std::chrono::milliseconds(timeout_ms * 3 / 4));
    CHECK(result.state == RunState::Aborted);
    CHECK(result.stop_mode == fe::StopMode::Abort);
    for (fe::AsyncCompletion& handle : handles.take()) {
      CHECK(handle.cancelled());
      CHECK_FALSE(handle.complete());
    }
  }
  SUBCASE("Immediate") {
    REQUIRE(instance->start(fe_test::stream_options()).ok());
    REQUIRE(fe_test::eventually([&] { return handles.size() == 2; }));
    const auto started = std::chrono::steady_clock::now();
    REQUIRE(instance->stop(fe::StopRequest::immediate()).ok());
    const fe::RunResult result = fe_test::wait_result(*instance);
    // The pending handles were waited for until their activation timeout.
    CHECK(std::chrono::steady_clock::now() - started >= std::chrono::milliseconds(timeout_ms / 2));
    CHECK(result.state == RunState::Cancelled);
    CHECK(result.stats.activation_timeouts == 2);
    for (fe::AsyncCompletion& handle : handles.take()) {
      CHECK_FALSE(handle.complete());
    }
  }
}

TEST_CASE("an Abort stop racing completions: exactly one outcome wins") {
  const int iterations = fe_test::kSanitized ? 30 : 100;
  fe::NodeRegistry registry;
  Handles handles;
  add_holding_type(registry, handles, 4);
  fe_test::Observed observed;
  fe_test::add_source_type(registry, "t.source", {}, observed);
  std::atomic<int> outcomes{0};
  fe::GraphBuilder builder("race", registry);
  builder.add_node("src", "t.source").add_node("a", "t.async").connect({"src", "out"}, {"a", "in"});
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, fe_test::build(builder));
  for (int i = 0; i < iterations; ++i) {
    REQUIRE(instance->start(fe_test::stream_options()).ok());
    REQUIRE(fe_test::eventually([&] { return handles.size() >= 4; }));
    std::vector<fe::AsyncCompletion> taken = handles.take();
    std::thread completer([&taken, &outcomes] {
      for (fe::AsyncCompletion& handle : taken) {
        (void)handle.emit(0, handle.input_ref(0));
        if (handle.complete()) {
          outcomes.fetch_add(1);
        }
      }
    });
    REQUIRE(instance->stop(fe::StopRequest::abort()).ok());
    completer.join();
    const fe::RunResult result = fe_test::wait_result(*instance);
    CHECK(result.state == RunState::Aborted);
    for (fe::AsyncCompletion& handle : handles.take()) {
      handle.complete();  // activations deferred after the snapshot above
    }
  }
  MESSAGE("completions that won against Abort: " << outcomes.load());
}

// Registers "t.slow", whose lifecycle step `step` blocks until on_cancel() (or 5 s), and
// builds a graph with one instance of it.
fe::GraphRevision slow_graph(fe::NodeRegistry& registry, const std::string& step,
                             std::atomic<int>& cancels, const fe::NodeOptions& options) {
  auto blocker = std::make_shared<Blocker>();
  fe_test::NodeHooks hooks;
  const auto blocking = [blocker, step](const char* current) {
    if (step == current) {
      blocker->block(std::chrono::milliseconds(5000));
    }
  };
  hooks.configure = [blocking](const fe::NodeConfig&) {
    blocking("configure");
    return fe::Status();
  };
  hooks.prepare = [blocking](fe::LifecycleContext&) {
    blocking("prepare");
    return fe::Status();
  };
  hooks.start = [blocking](fe::LifecycleContext&) {
    blocking("start");
    return fe::Status();
  };
  hooks.flush = [blocking](fe::ProcessContext&) {
    blocking("flush");
    return fe::Status();
  };
  hooks.stop = [blocking](fe::LifecycleContext&, fe::StopMode) {
    blocking("stop");
    return fe::Status();
  };
  hooks.on_cancel = [blocker, &cancels] {
    cancels.fetch_add(1);
    blocker->release();
  };
  fe_test::add_type(registry, describe("t.slow", {"in"}, {}), hooks);
  fe::GraphBuilder builder("life", registry);
  builder.add_node("n", "t.slow", options).add_input("in", {"n", "in"});
  return fe_test::build(builder);
}

TEST_CASE("lifecycle timeouts") {
  fe::NodeRegistry registry;
  std::atomic<int> cancels{0};
  CaptureSink sink;
  fe::EngineOptions engine_options;
  engine_options.hooks.log_sink = &sink;
  const auto engine = fe_test::make_engine(engine_options);
  fe::NodeOptions options;

  SUBCASE("configure fails instantiation") {
    options.lifecycle.configure_ns = 30 * kMs;
    const fe::Status status =
        engine->instantiate(slow_graph(registry, "configure", cancels, options)).status();
    CHECK(status.code() == fe::StatusCode::DeadlineExceeded);
    CHECK(status.message().find("configure failed: configure took") != std::string::npos);
    CHECK(cancels.load() == 1);
  }
  SUBCASE("prepare fails instantiation") {
    options.lifecycle.prepare_ns = 30 * kMs;
    const fe::Status status =
        engine->instantiate(slow_graph(registry, "prepare", cancels, options)).status();
    CHECK(status.code() == fe::StatusCode::DeadlineExceeded);
    CHECK(status.message().find("prepare failed: prepare took") != std::string::npos);
    CHECK(status.message().find("exceeding its timeout of 30 ms") != std::string::npos);
    CHECK(cancels.load() == 1);
  }
  SUBCASE("Warn logs and continues") {
    options.lifecycle.prepare_ns = 20 * kMs;
    options.lifecycle.action = fe::TimeoutAction::Warn;
    CHECK(engine->instantiate(slow_graph(registry, "prepare", cancels, options)).ok());
    CHECK(cancels.load() == 1);
    CHECK(sink.contains("n: prepare took"));
  }
  SUBCASE("start fails the run") {
    options.lifecycle.start_ns = 30 * kMs;
    const fe::Status status =
        engine->run_single_shot(slow_graph(registry, "start", cancels, options), {}).status();
    CHECK(status.code() == fe::StatusCode::DeadlineExceeded);
    CHECK(status.message().find("start failed: start took") != std::string::npos);
  }
  SUBCASE("flush fails the run") {
    options.lifecycle.flush_ns = 30 * kMs;
    const fe::Status status =
        engine->run_single_shot(slow_graph(registry, "flush", cancels, options), {}).status();
    CHECK(status.code() == fe::StatusCode::DeadlineExceeded);
    CHECK(status.message().find("flush exceeded its timeout of 30 ms") != std::string::npos);
    CHECK(cancels.load() >= 1);
  }
  SUBCASE("stop fails the run") {
    options.lifecycle.stop_ns = 30 * kMs;
    const fe::Status status =
        engine->run_single_shot(slow_graph(registry, "stop", cancels, options), {}).status();
    CHECK(status.code() == fe::StatusCode::DeadlineExceeded);
    CHECK(status.message().find("stop failed: stop took") != std::string::npos);
  }
  SUBCASE("calls within their timeout are unaffected") {
    options.lifecycle = {50 * kMs, 50 * kMs, 50 * kMs, 50 * kMs,
                         50 * kMs, 50 * kMs, 50 * kMs, fe::TimeoutAction::Fail};
    CHECK(engine->run_single_shot(slow_graph(registry, "none", cancels, options), {}).ok());
    CHECK(cancels.load() == 0);
  }
  SUBCASE("negative timeouts are rejected") {
    (void)slow_graph(registry, "none", cancels, options);
    fe::NodeOptions bad;
    bad.lifecycle.stop_ns = -1;
    fe::GraphBuilder builder("bad", registry);
    builder.add_node("n", "t.slow", bad).add_input("in", {"n", "in"});
    CHECK(builder.build().status().code() == fe::StatusCode::InvalidArgument);
    bad = {};
    bad.activation_timeout_ns = -5;
    fe::GraphBuilder other("bad", registry);
    other.add_node("n", "t.slow", bad).add_input("in", {"n", "in"});
    CHECK(other.build().status().code() == fe::StatusCode::InvalidArgument);
  }
}
