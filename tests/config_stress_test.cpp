// Config transactions committing while data flows at a high rate (run under TSan in CI):
// matchers never form a bundle from packets of different Config Epochs (FR-MATCH-022).
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "config_support.h"
#include "doctest/doctest.h"
#include "engine_support.h"
#include "stream_support.h"

TEST_CASE("Transactions commit under load without mixed-epoch bundles") {
  fe_test::ConfigProbe probe;
  fe::NodeRegistry registry;
  fe_test::register_config_types(registry, probe, 0, 0, std::chrono::microseconds(0));
  std::atomic<std::uint64_t> bundles{0};
  std::atomic<std::uint64_t> mixed{0};
  std::atomic<std::uint64_t> newest{0};
  fe::NodeDescriptor join =
      fe_test::describe("x.join", {"left", "right"}, {"out"}, fe::Concurrency::reentrant());
  fe::InputGroupDescriptor group;
  group.id = "pairs";
  group.ports = {"left", "right"};
  group.defaults = fe::InputGroupConfig::exact_key({fe::PacketField::sequence()});
  group.defaults.missing = fe::MissingPolicy::DropIncomplete;
  group.defaults.timeout_ns = 50'000'000;
  join.input_groups = {group};
  fe_test::NodeHooks hooks;
  hooks.process = [&](fe::ProcessContext& ctx) {
    const std::uint64_t left = ctx.input(0)->header().config_epoch;
    const std::uint64_t right = ctx.input(1)->header().config_epoch;
    bundles.fetch_add(1);
    if (left != right) {
      mixed.fetch_add(1);
    }
    std::uint64_t seen = newest.load();
    while (left > seen && !newest.compare_exchange_weak(seen, left)) {
    }
    const fe::Status status = ctx.emit(0, ctx.input_ref(0));
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  };
  fe_test::add_type(registry, join, hooks);

  fe::GraphBuilder builder("stress", registry);
  // One source fans out to two gain nodes whose packets are joined again by sequence:
  // with the Immediate boundary the two branches switch at different packets, so the join
  // sees pairs of different epochs, which must never form a bundle.
  builder.add_node("src", "c.source")
      .add_node("x1", "c.gain")
      .add_node("x2", "c.gain")
      .add_node("join", "x.join")
      .add_node("a", "c.gain")
      .add_node("sink", "c.sink")
      .connect({"src", "out"}, {"x1", "in"})
      .connect({"src", "out"}, {"x2", "in"})
      .connect({"x1", "out"}, {"join", "left"})
      .connect({"x2", "out"}, {"join", "right"})
      .connect({"join", "out"}, {"a", "in"})
      .connect({"a", "out"}, {"sink", "in"});
  fe::EngineOptions options;
  options.default_domain_workers = 4;
  auto engine = fe_test::make_engine(std::move(options));
  auto instance = fe_test::instantiate(*engine, fe_test::build(builder));
  REQUIRE(instance->start(fe_test::stream_options()).ok());
  REQUIRE(fe_test::eventually([&] { return bundles.load() >= 100; }));

  const int transactions = fe_test::kSanitized ? 12 : 40;
  const fe::EffectBoundary boundaries[] = {
      fe::EffectBoundary::NextPacket, fe::EffectBoundary::NextFrameBarrier,
      fe::EffectBoundary::Immediate, fe::EffectBoundary::Timestamp};
  // Concurrent readers of the configuration state while transactions commit.
  std::atomic<bool> done{false};
  std::thread reader([&] {
    while (!done.load()) {
      (void)instance->config_epoch();
      (void)instance->config_provenance("a");
      (void)instance->progress();
      std::this_thread::yield();
    }
  });
  struct JoinReader {
    std::atomic<bool>& done;
    std::thread& thread;
    JoinReader(const JoinReader&) = delete;
    JoinReader& operator=(const JoinReader&) = delete;
    JoinReader(JoinReader&&) = delete;
    JoinReader& operator=(JoinReader&&) = delete;
    ~JoinReader() {
      done = true;
      if (thread.joinable()) {
        thread.join();
      }
    }
  } join_reader{done, reader};
  for (int i = 0; i < transactions; ++i) {
    fe::ConfigTransaction txn;
    txn.expected_epoch = instance->config_epoch();
    txn.set["a"].set("gain", static_cast<double>(i % 7));
    txn.set["x1"].set("gain", static_cast<double>(i % 5));
    txn.set["x2"].set("gain", static_cast<double>(i % 3));
    txn.boundary = boundaries[i % 4];
    txn.timestamp_ns = 0;  // Timestamp: already reached
    const auto commit = instance->commit_config(txn);
    INFO(commit.status().to_string());
    REQUIRE(commit.ok());
    CHECK(commit->epoch == static_cast<std::uint64_t>(i + 2));
    if (i % 4 == 1) {
      const fe::Status waited = instance->wait_config(commit->epoch, 30'000'000'000);
      INFO(waited.to_string());
      REQUIRE(waited.ok());
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
  }
  done = true;
  reader.join();
  const std::uint64_t last = static_cast<std::uint64_t>(transactions + 1);
  const fe::Status applied = instance->wait_config(last, 30'000'000'000);
  INFO(applied.to_string());
  REQUIRE(applied.ok());
  REQUIRE(fe_test::eventually([&] { return newest.load() == last; }));
  REQUIRE(instance->stop(fe::StopRequest::graceful(10'000'000'000)).ok());
  const fe::RunResult result = fe_test::wait_result(*instance);
  CHECK(result.status.ok());
  CHECK(mixed.load() == 0);
  // The two branches switched at different packets, so the join saw (and refused) pairs of
  // different epochs; how many depends on timing.
  std::uint64_t refused = 0;
  for (const fe::InputGroupMetrics& metrics : instance->input_group_metrics()) {
    refused += metrics.node == "join" ? metrics.dropped : 0;
  }
  CAPTURE(refused);
  WARN(refused > 0);

  CHECK(bundles.load() > 100);
  for (const fe_test::Seen& seen : probe.snapshot()) {
    // a stamps its own activation epoch on the packets it creates.
    CHECK(seen.epoch == static_cast<std::uint64_t>(fe_test::meta_int(seen.metadata, "a.epoch")));
  }
}
