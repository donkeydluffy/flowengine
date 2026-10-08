// FR-DATA-004 through the real engine: one 4 MiB payload fanned out to 4 sinks is shared,
// never copied, and returns to its pool when the run ends.
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/copy_stats.h"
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

constexpr std::size_t kPayloadBytes = std::size_t{4} << 20U;
constexpr int kSinks = 4;

std::uint64_t checksum(const std::byte* data, std::size_t size) {
  std::uint64_t sum = 0;
  for (std::size_t i = 0; i < size; ++i) {
    sum = (sum * 31) + static_cast<std::uint64_t>(data[i]);
  }
  return sum;
}

}  // namespace

TEST_CASE("engine fan-out of a 4 MiB payload to 4 sinks copies nothing") {
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(kPayloadBytes, 1, &stats);
  const std::uint64_t global_before = fe::global_copy_stats().snapshot().copies;
  std::atomic<const std::byte*> source_data{nullptr};
  std::uint64_t expected_checksum = 0;
  std::array<std::atomic<const std::byte*>, kSinks> seen_data{};
  std::array<std::atomic<std::uint64_t>, kSinks> seen_checksum{};
  std::atomic<int> sink_calls{0};

  fe::NodeRegistry registry;
  fe_test::NodeHooks source;
  source.process = [&](fe::ProcessContext& ctx) {
    fe::Result<fe::WritableLease> lease = pool.acquire(kPayloadBytes);
    if (!lease.ok()) {
      return lease.status();
    }
    for (std::size_t i = 0; i < kPayloadBytes; ++i) {
      lease->data()[i] = static_cast<std::byte>((i * 13) & 0xFFU);
    }
    source_data.store(lease->data());
    fe::BufferHandle handle = std::move(lease).value().publish();
    expected_checksum = checksum(handle.data(), handle.size());
    fe::Packet packet;
    FE_RETURN_IF_ERROR(packet.add_payload(fe::BufferView(std::move(handle))));
    ctx.source_done();
    return ctx.emit(0, std::move(packet));
  };
  fe_test::add_type(registry, fe_test::describe("t.big_source", {}, {"out"}), source);

  for (int i = 0; i < kSinks; ++i) {
    fe_test::NodeHooks sink;
    sink.process = [&, i](fe::ProcessContext& ctx) {
      const fe::BufferView& view = ctx.input(0)->payload(0);
      seen_data[static_cast<std::size_t>(i)].store(view.data());
      seen_checksum[static_cast<std::size_t>(i)].store(checksum(view.data(), view.length()));
      sink_calls.fetch_add(1);
      return fe::Status();
    };
    fe_test::add_type(registry, fe_test::describe("t.sink" + std::to_string(i), {"in"}, {}), sink);
  }

  fe::GraphBuilder builder("fanout", registry);
  builder.add_node("src", "t.big_source");
  for (int i = 0; i < kSinks; ++i) {
    const std::string id = "sink" + std::to_string(i);
    builder.add_node(id, "t.sink" + std::to_string(i)).connect({"src", "out"}, {id, "in"});
  }
  fe::EngineOptions options;
  options.default_domain_workers = kSinks;
  const auto engine = fe_test::make_engine(std::move(options));
  const fe::Result<fe::SingleShotResult> result =
      engine->run_single_shot(fe_test::build(builder), {});
  REQUIRE(result.ok());

  CHECK(sink_calls.load() == kSinks);
  for (int i = 0; i < kSinks; ++i) {
    CHECK(seen_data[static_cast<std::size_t>(i)].load() == source_data.load());
    CHECK(seen_checksum[static_cast<std::size_t>(i)].load() == expected_checksum);
  }
  CHECK(stats.snapshot().copies == 0);
  CHECK(stats.snapshot().bytes_copied == 0);
  CHECK(fe::global_copy_stats().snapshot().copies == global_before);
  CHECK(pool.stats().in_use_blocks == 0);
}
