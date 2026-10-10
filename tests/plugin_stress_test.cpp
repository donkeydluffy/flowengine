// Fragile assumption 1 of docs/plan-milestone-b.md: buffer reference counts stay exact
// across the plugin C ABI. A host source fans pooled payloads out to plugin nodes (C++ and
// C) that forward them, re-wrap them and hold owned handles across activations, with up to
// four concurrent activations per node; each round cancels or aborts the stream while data
// flows, destroys the graph and unloads the plugins. Every round must end with every buffer
// back in its pool (FE_DEBUG_BUFFER_TRACKING reports no outstanding buffer), no payload
// copied, and nothing left referencing the plugins. Run under ASan and TSan in CI.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/plugin_loader.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "stream_support.h"
#include "test_support.h"

namespace {

constexpr std::size_t kPayloadBytes = 4096;
constexpr std::uint32_t kPoolBlocks = 2048;
constexpr int kForwards = 3;

struct Counters {
  std::atomic<std::uint64_t> emitted{0};
  std::atomic<std::uint64_t> sunk{0};
  std::atomic<std::uint64_t> wrong_payload{0};
};

// Host source emitting one pooled payload per activation until the run stops.
void add_host_source(fe::NodeRegistry& registry, const fe::BufferPool& pool, Counters& counters) {
  fe_test::NodeHooks hooks;
  hooks.process = [&pool, &counters](fe::ProcessContext& ctx) {
    fe::Result<fe::WritableLease> lease = pool.acquire(kPayloadBytes);
    if (!lease.ok()) {
      return lease.status();
    }
    const std::uint64_t n = counters.emitted.fetch_add(1);
    lease->data()[0] = static_cast<std::byte>(n & 0xFFU);
    lease->data()[kPayloadBytes - 1] = static_cast<std::byte>(n & 0xFFU);
    fe::Packet packet;
    packet.header().sequence = n;
    FE_RETURN_IF_ERROR(packet.add_payload(fe::BufferView(std::move(lease).value().publish())));
    const fe::Status status = ctx.emit(0, std::move(packet));
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  };
  fe_test::add_type(registry, fe_test::describe("host.source", {}, {"out"}), hooks);
}

// Host sink checking that the payload it receives is the one the source wrote.
void add_host_sink(fe::NodeRegistry& registry, Counters& counters) {
  fe_test::NodeHooks hooks;
  hooks.process = [&counters](fe::ProcessContext& ctx) {
    const fe::Packet* packet = ctx.input(0);
    if (packet != nullptr && packet->payload_count() == 1) {
      const fe::BufferView& view = packet->payload(0);
      const auto expected = static_cast<std::byte>(packet->header().sequence & 0xFFU);
      if (view.length() != kPayloadBytes || view.data()[0] != expected ||
          view.data()[kPayloadBytes - 1] != expected) {
        counters.wrong_payload.fetch_add(1);
      }
    }
    counters.sunk.fetch_add(1);
    return fe::Status();
  };
  fe_test::add_type(
      registry, fe_test::describe("host.sink", {"in"}, {}, fe::Concurrency::reentrant()), hooks);
}

fe::GraphRevision fan_out_graph(const fe::NodeRegistry& registry) {
  fe::GraphBuilder builder("plugin_fanout", registry);
  builder.add_node("source", "host.source");
  for (int i = 0; i < kForwards; ++i) {
    const std::string n = std::to_string(i);
    builder.add_node("forward" + n, "fe.test.forward")
        .add_node("hold" + n, "fe.test.hold")
        .add_node("sink" + n, "host.sink")
        .connect({"source", "out"}, {"forward" + n, "in"})
        .connect({"forward" + n, "out"}, {"hold" + n, "in"})
        .connect({"hold" + n, "out"}, {"sink" + n, "in"});
  }
  builder.add_node("annotate", "fe.test.annotate")
      .add_node("c_forward", "fe.test.c_forward")
      .add_node("sink_a", "host.sink")
      .add_node("sink_c", "host.sink")
      .connect({"source", "out"}, {"annotate", "in"})
      .connect({"annotate", "out"}, {"sink_a", "in"})
      .connect({"source", "out"}, {"c_forward", "in"})
      .connect({"c_forward", "out"}, {"sink_c", "in"});
  return fe_test::build(builder);
}

}  // namespace

TEST_CASE("Plugin fan-out with cancel and unload leaks nothing and copies nothing") {
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(kPayloadBytes, kPoolBlocks, &stats);
  const std::uint64_t global_copies = fe::global_copy_stats().snapshot().copies;
  const int rounds = fe_test::kSanitized ? 4 : 10;

  for (int round = 0; round < rounds; ++round) {
    CAPTURE(round);
    Counters counters;
    fe::NodeRegistry registry;
    add_host_source(registry, pool, counters);
    add_host_sink(registry, counters);
    fe::PluginLoader loader(registry);
    REQUIRE(loader.load(FE_TEST_PLUGIN_PATH).ok());
    REQUIRE(loader.load(FE_TEST_C_PLUGIN_PATH).ok());
    {
      fe::EngineOptions options;
      options.default_domain_workers = 4;
      auto engine = fe_test::make_engine(std::move(options));
      auto graph = std::make_unique<fe::GraphRevision>(fan_out_graph(registry));
      auto instance = engine->instantiate(*graph);
      INFO(instance.status().to_string());
      REQUIRE(instance.ok());
      REQUIRE((*instance)->start(fe_test::stream_options()).ok());
      const std::uint64_t target = 1000 + static_cast<std::uint64_t>(round) * 250;
      REQUIRE(fe_test::eventually([&] { return counters.sunk.load() >= target; }));
      // Alternate the ways a run ends while plugin handles are in flight.
      if (round % 2 == 0) {
        (*instance)->cancel();
      } else {
        REQUIRE((*instance)->stop(fe::StopRequest::abort()).ok());
      }
      const fe::RunResult result = fe_test::wait_result(**instance);
      CHECK(result.state != fe::RunState::Failed);
      // Plugin instances and the graph still pin the libraries.
      CHECK(loader.unload("fe.test").code() == fe::StatusCode::FailedPrecondition);
      instance->reset();
      graph.reset();
    }
    // Nothing from the plugins is alive any more: both unload.
    const auto refs = loader.references("fe.test");
    REQUIRE(refs.ok());
    INFO(refs->to_string());
    CHECK_FALSE(refs->any());
    CHECK(loader.unload("fe.test").ok());
    CHECK(loader.unload("fe.test.c").ok());

    CHECK(counters.wrong_payload.load() == 0);
    CHECK(pool.stats().in_use_blocks == 0);
    const fe::BufferTrackingReport report = pool.tracking_report();
    CHECK(report.enabled == fe::buffer_tracking_enabled());
    CHECK(report.outstanding.empty());
  }
  // Fan-out across the boundary never copied a payload (NFR-PERF-001).
  CHECK(stats.snapshot().copies == 0);
  CHECK(stats.snapshot().bytes_copied == 0);
  CHECK(fe::global_copy_stats().snapshot().copies == global_copies);
}
