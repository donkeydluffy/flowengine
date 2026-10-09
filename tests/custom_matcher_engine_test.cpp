// Custom matchers in running graphs (FR-MATCH-017, 023..025; §24.1 #7): the engine keeps a
// custom group's buffer, budgets and policies, checkpoints its candidates together with the
// matcher's decision state, and a restore continues with identical matching.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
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
#include "flowengine/custom_matcher.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "custom_matcher_support.h"
#include "doctest/doctest.h"
#include "engine_support.h"
#include "stream_support.h"
#include "test_support.h"

namespace {

using fe::InputGroupConfig;
using fe::MatchReason;
using fe_test::describe;
using fe_test::MatcherControl;
using fe_test::MatcherFault;

constexpr std::int64_t kMs = 1'000'000;
constexpr std::int64_t kSecond = 1'000'000'000;

fe::Packet keyed(std::uint64_t id, std::int64_t key) {
  fe::Packet result;
  result.header().packet_id = id;
  REQUIRE(result.metadata().set_int("frame_id", key).ok());
  return result;
}

// "t.custom": one group "pair" over left/right using PairMatcher with `config`; records the
// packet IDs and reason of every activation.
struct Activation {
  std::vector<std::uint64_t> left;
  std::vector<std::uint64_t> right;
  MatchReason reason = MatchReason::Complete;
  bool partial = false;
  fe::MatcherKind matcher = fe::MatcherKind::ZipByOrder;
};

void add_custom_type(fe::NodeRegistry& registry, const std::shared_ptr<MatcherControl>& control,
                     const InputGroupConfig& config, fe_test::Recorder<Activation>& seen) {
  fe::NodeDescriptor descriptor = describe("t.custom", {"left", "right"}, {});
  descriptor.input_groups = {fe_test::pair_group("pair", {"left", "right"}, config, control)};
  fe_test::NodeHooks hooks;
  hooks.process = [&seen](fe::ProcessContext& ctx) {
    Activation activation;
    for (std::size_t i = 0; i < ctx.input_count(0); ++i) {
      activation.left.push_back(ctx.input(0, i)->header().packet_id);
    }
    for (std::size_t i = 0; i < ctx.input_count(1); ++i) {
      activation.right.push_back(ctx.input(1, i)->header().packet_id);
    }
    activation.reason = ctx.match().reason;
    activation.partial = ctx.match().partial;
    activation.matcher = ctx.match().matcher;
    seen.add(activation);
    return fe::Status();
  };
  fe_test::add_type(registry, descriptor, hooks);
}

fe::GraphRevision custom_graph(const fe::NodeRegistry& registry, fe::NodeOptions options = {}) {
  fe::GraphBuilder builder("g", registry);
  builder.add_node("j", "t.custom", std::move(options))
      .add_input("left", {"j", "left"})
      .add_input("right", {"j", "right"});
  return fe_test::build(builder);
}

// ---- Checkpoint / restore graph ----

constexpr std::uint64_t kCount = 300;
constexpr std::int64_t kKeys = 150;

fe::StateBlob u64_blob(std::uint64_t value) {
  fe::StateBlob out(sizeof(value));
  std::memcpy(out.data(), &value, sizeof(value));
  return out;
}

std::uint64_t u64_of(const fe::StateBlob& data) {
  std::uint64_t value = 0;
  REQUIRE(data.size() == sizeof(value));
  std::memcpy(&value, data.data(), sizeof(value));
  return value;
}

struct Probe {
  std::mutex mutex;
  std::vector<std::vector<std::int64_t>> finals;
  std::atomic<std::uint64_t> sunk{0};
};

// "c.left" / "c.right": kCount packets with metadata "key". Left: key n % kKeys at step n;
// right: key (n + 5) % kKeys. Every key arrives twice per side. Checkpointable position.
class KeySource final : public fe::Node {
 public:
  explicit KeySource(bool right) : right_(right) {}

  static fe::NodeDescriptor descriptor(const std::string& type) {
    fe::NodeDescriptor d = describe(type, {}, {"out"});
    d.state = fe::StateKind::Checkpointable;
    d.source_recovery = fe::SourceRecovery::Offset;
    d.recovery = fe::RecoveryCapability::AtLeastOnce;
    return d;
  }

  fe::Status initialize_state(fe::InitializeStateContext& ctx) override {
    if (const fe::StateBlob* next = ctx.record("next")) {
      next_ = u64_of(*next);
    }
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    std::this_thread::sleep_for(std::chrono::microseconds(300));
    if (next_ >= kCount) {
      ctx.source_done();
      return {};
    }
    const auto n = static_cast<std::int64_t>(next_);
    const std::int64_t key = (right_ ? n + 5 : n) % kKeys;
    fe::Packet packet;
    packet.header().packet_id = next_;
    (void)packet.metadata().set_int("key", key);
    const fe::Status status = ctx.emit(0, std::move(packet));
    if (!status.ok()) {
      return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
    }
    ++next_;
    fe::SourcePosition position;
    position.offset = next_;
    position.total = kCount;
    FE_RETURN_IF_ERROR(ctx.report_position(position));
    if (next_ >= kCount) {
      ctx.source_done();
    }
    return {};
  }
  fe::Status snapshot(fe::SnapshotContext& ctx) override {
    return ctx.write_state("next", u64_blob(next_));
  }

 private:
  bool right_;
  std::uint64_t next_ = 0;
};

// "c.join": PairMatcher on "key"; emits value = left key * 1000 + right key. It keeps no
// state of its own: the pairing state is the matcher's.
fe::NodeDescriptor join_descriptor(const std::shared_ptr<MatcherControl>& control) {
  fe::NodeDescriptor d = describe("c.join", {"left", "right"}, {"out"});
  InputGroupConfig config = InputGroupConfig::custom("pair");
  REQUIRE(config.custom_params.set_string("field", "key").ok());
  config.max_packets = 256;
  d.input_groups = {fe_test::pair_group("pair", {"left", "right"}, config, control)};
  d.recovery = fe::RecoveryCapability::TransactionalIdempotent;
  return d;
}

class JoinNode final : public fe::Node {
 public:
  fe::Status process(fe::ProcessContext& ctx) override {
    const std::int64_t left = *ctx.input(0)->metadata().get<std::int64_t>("key");
    const std::int64_t right = *ctx.input(1)->metadata().get<std::int64_t>("key");
    fe::Packet out;
    (void)out.metadata().set_int("value", left * 1000 + right);
    const fe::Status status = ctx.emit(0, std::move(out));
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  }
};

// "c.sink": keeps every value (Checkpointable).
class ValueSink final : public fe::Node {
 public:
  explicit ValueSink(Probe* probe) : probe_(probe) {}
  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d = describe("c.sink", {"in"}, {});
    d.state = fe::StateKind::Checkpointable;
    d.recovery = fe::RecoveryCapability::TransactionalIdempotent;
    return d;
  }
  fe::Status initialize_state(fe::InitializeStateContext& ctx) override {
    if (const fe::StateBlob* data = ctx.record("values")) {
      values_.resize(data->size() / sizeof(std::int64_t));
      std::memcpy(values_.data(), data->data(), data->size());
    }
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    values_.push_back(*ctx.input(0)->metadata().get<std::int64_t>("value"));
    probe_->sunk.fetch_add(1);
    return {};
  }
  fe::Status flush(fe::ProcessContext&) override {
    std::vector<std::int64_t> sorted = values_;
    std::sort(sorted.begin(), sorted.end());
    const std::scoped_lock lock(probe_->mutex);
    probe_->finals.push_back(std::move(sorted));
    return {};
  }
  fe::Status snapshot(fe::SnapshotContext& ctx) override {
    fe::StateBlob data(values_.size() * sizeof(std::int64_t));
    if (!data.empty()) {
      std::memcpy(data.data(), values_.data(), data.size());
    }
    return ctx.write_state("values", std::move(data));
  }

 private:
  Probe* probe_;
  std::vector<std::int64_t> values_;
};

fe::GraphRevision restore_graph(fe::NodeRegistry& registry, Probe& probe,
                                const std::shared_ptr<MatcherControl>& control) {
  REQUIRE(registry
              .register_node(KeySource::descriptor("c.left"),
                             [] { return std::unique_ptr<fe::Node>(new KeySource(false)); })
              .ok());
  REQUIRE(registry
              .register_node(KeySource::descriptor("c.right"),
                             [] { return std::unique_ptr<fe::Node>(new KeySource(true)); })
              .ok());
  REQUIRE(registry
              .register_node(join_descriptor(control),
                             [] { return std::unique_ptr<fe::Node>(new JoinNode()); })
              .ok());
  Probe* p = &probe;
  REQUIRE(registry
              .register_node(ValueSink::descriptor(),
                             [p] { return std::unique_ptr<fe::Node>(new ValueSink(p)); })
              .ok());
  fe::GraphBuilder builder("restore", registry);
  builder.add_node("left", "c.left")
      .add_node("right", "c.right")
      .add_node("join", "c.join")
      .add_node("sink", "c.sink")
      .connect({"left", "out"}, {"join", "left"})
      .connect({"right", "out"}, {"join", "right"})
      .connect({"join", "out"}, {"sink", "in"});
  return fe_test::build(builder);
}

// Every key paired exactly once.
std::vector<std::int64_t> expected_values() {
  std::vector<std::int64_t> values;
  for (std::int64_t key = 0; key < kKeys; ++key) {
    values.push_back(key * 1000 + key);
  }
  return values;
}

// ---- Stress ----

// Completes deferred activations on its own threads, forwarding the left input.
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

  void submit(fe::AsyncCompletion completion) {
    {
      const std::scoped_lock lock(mutex_);
      jobs_.push_back(std::move(completion));
    }
    cv_.notify_one();
  }

 private:
  void run() {
    for (;;) {
      fe::AsyncCompletion completion;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
        if (jobs_.empty()) {
          return;
        }
        completion = std::move(jobs_.front());
        jobs_.pop_front();
      }
      for (int i = 0; i < 50; ++i) {
        std::this_thread::yield();  // let cancellation race the completion
      }
      const fe::Packet* left = completion.input(0);
      if (left != nullptr) {
        volatile std::byte first = left->payload(0).data()[0];  // ASan: still alive
        (void)first;
        (void)completion.emit(0, completion.input_ref(0));
      }
      completion.complete();
    }
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<fe::AsyncCompletion> jobs_;
  bool stopping_ = false;
  std::vector<std::thread> workers_;
};

}  // namespace

TEST_CASE("a custom matcher forms the activations of a running node") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Activation> seen;
  const auto control = std::make_shared<MatcherControl>();
  InputGroupConfig config = InputGroupConfig::custom("pair");
  config.missing = fe::MissingPolicy::EmitPartial;
  add_custom_type(registry, control, config, seen);
  fe::SingleShotRequest request;
  request.inputs["left"] = {keyed(1, 1), keyed(2, 2), keyed(3, 3)};
  request.inputs["right"] = {keyed(4, 3), keyed(5, 2), keyed(6, 2)};
  auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, custom_graph(registry));
  const fe::Result<fe::SingleShotResult> result = instance->run_single_shot(std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  CHECK(result->stats.unconsumed_packets == 0);

  std::vector<Activation> activations = seen.values();
  REQUIRE(activations.size() == 3);
  std::sort(activations.begin(), activations.end(),
            [](const Activation& a, const Activation& b) { return a.left < b.left; });
  for (const Activation& activation : activations) {
    CHECK(activation.matcher == fe::MatcherKind::Custom);
  }
  // Key 1 has no partner: resolved by the engine at the end of input (EmitPartial).
  CHECK(activations[0].left == std::vector<std::uint64_t>{1});
  CHECK(activations[0].right.empty());
  CHECK(activations[0].reason == MatchReason::EndOfInput);
  CHECK(activations[0].partial);
  CHECK(activations[1].left == std::vector<std::uint64_t>{2});
  CHECK(activations[1].right == std::vector<std::uint64_t>{5});
  CHECK(activations[2].left == std::vector<std::uint64_t>{3});
  CHECK(activations[2].right == std::vector<std::uint64_t>{4});

  // The same metrics as a built-in matcher; packet 6 repeats a paired key and is dropped.
  const std::vector<fe::InputGroupMetrics> metrics = instance->input_group_metrics();
  REQUIRE(metrics.size() == 1);
  CHECK(metrics[0].node == "j");
  CHECK(metrics[0].matcher == fe::MatcherKind::Custom);
  CHECK(metrics[0].candidates == 6);
  CHECK(metrics[0].bundles == 3);
  CHECK(metrics[0].complete == 2);
  CHECK(metrics[0].partial == 1);
  CHECK(metrics[0].delivered == 5);
  CHECK(metrics[0].dropped == 1);
  CHECK(metrics[0].buffered_packets == 0);
  CHECK(metrics[0].peak_packets <= metrics[0].max_packets);

  // The next run starts from the initial matcher state: key 2 pairs again.
  fe::SingleShotRequest again;
  again.inputs["left"] = {keyed(7, 2)};
  again.inputs["right"] = {keyed(8, 2)};
  seen.clear();
  REQUIRE(instance->run_single_shot(std::move(again)).ok());
  REQUIRE(seen.size() == 1);
  CHECK(seen.values()[0].right == std::vector<std::uint64_t>{8});
}

TEST_CASE("custom groups count against the node, graph and engine matcher budgets") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Activation> seen;
  InputGroupConfig config = InputGroupConfig::custom("pair");
  config.max_packets = 40;
  add_custom_type(registry, std::make_shared<MatcherControl>(), config, seen);

  fe::NodeOptions tight;
  tight.matcher_budget.max_packets = 39;
  fe::GraphBuilder builder("g", registry);
  builder.add_node("j", "t.custom", tight);
  const fe::Result<fe::GraphRevision> rejected = builder.build();
  CHECK(rejected.status().code() == fe::StatusCode::ResourceExhausted);

  fe::EngineOptions options;
  options.matcher_budget.max_packets = 39;
  auto engine = fe_test::make_engine(std::move(options));
  CHECK(engine->instantiate(custom_graph(registry)).status().code() ==
        fe::StatusCode::ResourceExhausted);
}

TEST_CASE("a misbehaving custom matcher fails the run with a clear status") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Activation> seen;
  const auto control = std::make_shared<MatcherControl>();
  add_custom_type(registry, control, InputGroupConfig::custom("pair"), seen);
  const fe::GraphRevision graph = custom_graph(registry);
  auto engine = fe_test::make_engine();
  const auto run = [&] {
    fe::SingleShotRequest request;
    request.inputs["left"] = {keyed(1, 1)};
    request.inputs["right"] = {keyed(2, 1)};
    return engine->run_single_shot(graph, std::move(request)).status();
  };

  control->set(MatcherFault::UnknownCandidate);
  fe::Status status = run();
  CHECK(status.code() == fe::StatusCode::InvalidArgument);
  CHECK(status.message() ==
        "graph 'g': node 'j' (type t.custom) input matching failed: input group 'pair' (Custom): "
        "custom matcher 'pair': invalid decision: candidate 9999 is not buffered");

  control->set(MatcherFault::Error);
  status = run();
  CHECK(status.code() == fe::StatusCode::DataLoss);
  CHECK(status.message().find("custom matcher 'pair': failed: pairing table corrupt") !=
        std::string::npos);
  CHECK(seen.size() == 0);

  SUBCASE("the factory's error fails the instantiation") {
    control->set(MatcherFault::None);
    fe::NodeOptions options;
    InputGroupConfig config = InputGroupConfig::custom("pair");
    REQUIRE(config.custom_params.set_int("field", 7).ok());
    options.input_groups["pair"] = config;
    const fe::Status created = engine->instantiate(custom_graph(registry, options)).status();
    CHECK(created.code() == fe::StatusCode::InvalidArgument);
    CHECK(created.message().find("custom matcher 'pair': custom_params 'field' must be a string") !=
          std::string::npos);
  }
  SUBCASE("selecting a matcher the type does not provide fails the build") {
    fe::NodeOptions options;
    options.input_groups["pair"] = InputGroupConfig::custom("nope");
    fe::GraphBuilder builder("g", registry);
    builder.add_node("j", "t.custom", options);
    const fe::Status built = builder.build().status();
    CHECK(built.code() == fe::StatusCode::InvalidArgument);
    CHECK(built.message().find("custom matcher 'nope' is not provided by the node type") !=
          std::string::npos);
  }
}

TEST_CASE("a custom matcher's candidates and decision state are checkpointed and restored") {
  Probe probe;
  const auto control = std::make_shared<MatcherControl>();
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = restore_graph(registry, probe, control);
  const fe::RunOptions batch = fe_test::stream_options(fe::RunMode::FiniteBatch);

  // Reference: an uninterrupted run pairs every key once.
  {
    auto engine = fe_test::make_engine();
    auto instance = fe_test::instantiate(*engine, graph);
    const auto result = instance->run_finite_batch(batch);
    REQUIRE(result.ok());
    INFO(result->status.to_string());
    REQUIRE(result->status.ok());
    const std::scoped_lock lock(probe.mutex);
    REQUIRE(probe.finals.size() == 1);
    CHECK(probe.finals.back() == expected_values());
    probe.finals.clear();
  }

  const std::shared_ptr<fe::StateStore> store = fe::make_memory_state_store();
  fe::CheckpointInfo info;
  {
    auto engine = fe_test::make_engine();
    fe::InstanceOptions options;
    options.state_store = store;
    options.project = "acme";
    auto created = engine->instantiate(graph, options);
    REQUIRE(created.ok());
    std::unique_ptr<fe::GraphInstance> instance = std::move(created).value();
    probe.sunk = 0;
    REQUIRE(instance->start(batch).ok());
    REQUIRE(fe_test::eventually([&] { return probe.sunk.load() >= kKeys / 4; }));

    // A matcher that cannot save its state fails the checkpoint, not the run.
    control->set(MatcherFault::SnapshotError);
    const fe::Result<fe::CheckpointInfo> failed = instance->checkpoint({"broken", 30 * kSecond});
    control->set(MatcherFault::None);
    CHECK(failed.status().code() == fe::StatusCode::Internal);
    CHECK(failed.status().message().find(
              "node 'join': input group 'pair' (Custom): custom matcher 'pair': snapshot failed: "
              "pairing table locked") != std::string::npos);

    REQUIRE(fe_test::eventually([&] { return probe.sunk.load() >= kKeys / 3; }));
    const fe::Result<fe::CheckpointInfo> taken = instance->checkpoint({"mid-run", 30 * kSecond});
    INFO(taken.status().to_string());
    REQUIRE(taken.ok());
    info = *taken;
    (void)instance->stop(fe::StopRequest::abort());  // a "crash" after the checkpoint
    (void)fe_test::wait_result(*instance);
  }
  // The checkpoint holds the join's Input Group record (candidates and matcher state).
  REQUIRE(info.nodes.size() == 4);
  CHECK(info.nodes[2].node == "join");
  const auto keys = store->list("acme");
  REQUIRE(keys.ok());
  CHECK(std::any_of(keys->begin(), keys->end(), [](const std::string& key) {
    return key.find("/join/") != std::string::npos && key.find(".groups") != std::string::npos;
  }));
  {
    const std::scoped_lock lock(probe.mutex);
    probe.finals.clear();
  }

  fe::InstanceOptions options;
  options.state_store = store;
  options.project = "acme";
  options.restore_from = info.location;
  SUBCASE("a failing restore of the matcher state fails the instantiation") {
    control->set(MatcherFault::RestoreError);
    auto engine = fe_test::make_engine();
    const fe::Status status = engine->instantiate(graph, options).status();
    control->set(MatcherFault::None);
    CHECK(status.code() == fe::StatusCode::FailedPrecondition);
    CHECK(status.message().find("restore failed: pairing table unreadable") != std::string::npos);
  }
  // The restored run continues with the same pairing state: keys paired before the
  // checkpoint are not paired again when their second occurrence arrives.
  auto engine = fe_test::make_engine();
  auto restored = engine->instantiate(graph, options);
  INFO(restored.status().to_string());
  REQUIRE(restored.ok());
  const auto result = (*restored)->run_finite_batch(batch);
  REQUIRE(result.ok());
  INFO(result->status.to_string());
  REQUIRE(result->status.ok());
  const std::scoped_lock lock(probe.mutex);
  REQUIRE(probe.finals.size() == 1);
  CHECK(probe.finals.back() == expected_values());
}

TEST_CASE("stress: async custom-matched node + fan-out + cancellation never leak") {
  const int iterations = fe_test::kSanitized ? 30 : 120;
  constexpr std::int64_t kFrames = 40;
  const fe::BufferPool pool = fe_test::make_pool(256, 1024);
  Executor executor(3);
  const auto control = std::make_shared<MatcherControl>();

  fe::NodeRegistry registry;
  // "t.split": forwards every frame to both join ports (fan-out, zero copy), except that
  // every 5th key never reaches "right" (the engine resolves those by timeout or EOS).
  fe_test::NodeHooks split_hooks;
  split_hooks.process = [](fe::ProcessContext& ctx) {
    const std::int64_t key = *ctx.input(0)->metadata().get<std::int64_t>("frame_id");
    FE_RETURN_IF_ERROR(ctx.emit(0, ctx.input_ref(0)));
    return key % 5 == 0 ? fe::Status() : ctx.emit(1, ctx.input_ref(0));
  };
  fe_test::add_type(registry, describe("t.split", {"in"}, {"left", "right"}), split_hooks);

  InputGroupConfig config = InputGroupConfig::custom("pair");
  config.timeout_ns = 2 * kMs;
  config.missing = fe::MissingPolicy::EmitPartial;
  config.max_packets = 12;
  config.max_bytes = 12 * 256;
  fe::NodeDescriptor join =
      describe("t.join", {"left", "right"}, {"out"}, fe::Concurrency::external_async(4));
  join.input_groups = {fe_test::pair_group("pair", {"left", "right"}, config, control)};
  fe_test::NodeHooks join_hooks;
  join_hooks.process = [&executor](fe::ProcessContext& ctx) {
    executor.submit(ctx.defer());
    return fe::Status();
  };
  fe_test::add_type(registry, join, join_hooks);

  std::atomic<std::int64_t> delivered{0};
  fe_test::NodeHooks sink_hooks;
  sink_hooks.process = [&delivered](fe::ProcessContext& ctx) {
    volatile std::byte first = ctx.input(0)->payload(0).data()[0];
    (void)first;
    if (ctx.instance_id() == "s1") {
      delivered.fetch_add(1);
    }
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.sink", {"in"}, {}, fe::Concurrency::max_concurrency(2)),
                    sink_hooks);

  fe::GraphBuilder builder("stress", registry);
  builder.add_node("split", "t.split")
      .add_node("j", "t.join")
      .add_node("s1", "t.sink")
      .add_node("s2", "t.sink")
      .add_input("frames", {"split", "in"},
                 fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 4))
      .connect({"split", "left"}, {"j", "left"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 2))
      .connect({"split", "right"}, {"j", "right"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 2))
      .connect({"j", "out"}, {"s1", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 2))
      .connect({"j", "out"}, {"s2", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::DropOldest, 1));
  const fe::GraphRevision graph = fe_test::build(builder);
  fe::EngineOptions options;
  options.default_domain_workers = 4;
  const auto engine = fe_test::make_engine(std::move(options));

  std::mt19937 random(7);
  int ok_runs = 0;
  int cancelled_runs = 0;
  std::unique_ptr<fe::GraphInstance> instance;
  for (int iteration = 0; iteration < iterations; ++iteration) {
    CAPTURE(iteration);
    if (iteration % 10 == 0) {
      instance.reset();
      instance = fe_test::instantiate(*engine, graph);
    }
    fe::SingleShotRequest request;
    for (std::int64_t k = 0; k < kFrames; ++k) {
      fe::Packet packet = keyed(static_cast<std::uint64_t>(k), k);
      packet.header().stream_key = static_cast<std::uint64_t>(k % 4);
      REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, 256))).ok());
      request.inputs["frames"].push_back(std::move(packet));
    }
    const bool cancel = iteration % 3 != 0;
    const int cancel_after = static_cast<int>(random() % 3000);
    delivered = 0;
    fe::Status status;
    std::thread runner([&] { status = instance->run_single_shot(std::move(request)).status(); });
    if (cancel) {
      for (int i = 0; i < cancel_after; ++i) {
        std::this_thread::yield();
      }
      instance->cancel();
    }
    runner.join();
    INFO(status.to_string());
    if (status.ok()) {
      ++ok_runs;
      // Every frame formed one bundle (pairs, and partial ones for every 5th key): the
      // matcher's pairing state was reset between runs.
      CHECK(delivered.load() == kFrames);
    } else {
      CHECK(status.code() == fe::StatusCode::Cancelled);
      ++cancelled_runs;
    }
    CHECK(pool.stats().in_use_blocks == 0);
    for (const fe::InputGroupMetrics& metrics : instance->input_group_metrics()) {
      CHECK(metrics.buffered_packets == 0);
      CHECK(metrics.peak_packets <= metrics.max_packets);
      if (metrics.max_bytes != 0) {
        CHECK(metrics.peak_bytes <= metrics.max_bytes);
      }
    }
    for (const fe::EdgeMetrics& edge : instance->edge_metrics()) {
      CHECK(edge.depth == 0);
    }
  }
  instance.reset();
  CHECK(ok_runs > 0);
  CHECK(cancelled_runs > 0);
  MESSAGE("ok=" << ok_runs << " cancelled=" << cancelled_runs);
}
