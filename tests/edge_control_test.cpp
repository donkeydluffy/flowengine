// Control packets in edge queues (FR-QUEUE-003/005), white box: under every queue-full
// policy, Watermark, End-of-Stream and Barrier packets are never dropped, sampled,
// coalesced or evicted, keep their place among the data packets, and never count against
// the queue bounds.
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "internal/edge_queue.h"

namespace {

using fe::ControlKind;
using fe::QueueFullPolicy;

fe::PacketRef data(std::uint64_t id) {
  fe::Packet packet;
  packet.header().sequence = id;
  return std::make_shared<const fe::Packet>(std::move(packet));
}

fe::PacketRef watermark(std::int64_t time) {
  return std::make_shared<const fe::Packet>(fe::make_watermark(time));
}

// One input or output element: data (sequence) or a control packet (watermark time or
// barrier id).
struct Item {
  ControlKind kind = ControlKind::None;
  std::int64_t value = 0;
};

Item describe(const fe::Packet& packet) {
  const ControlKind kind = fe::control_kind(packet);
  switch (kind) {
    case ControlKind::None:
      return {kind, static_cast<std::int64_t>(packet.header().sequence)};
    case ControlKind::Watermark:
      return {kind, packet.header().event_time_ns};
    case ControlKind::Barrier:
      return {kind, static_cast<std::int64_t>(packet.header().sequence)};
    case ControlKind::EndOfStream:
      break;
  }
  return {kind, 0};
}

// d0 d1 W2 d2 d3 B1 d4 W5 W6 d6 d7 W8 d8 d9 EOS (9 data packets): watermark W follows
// every data packet with a sequence below W and precedes those at or above it.
std::vector<fe::PacketRef> input_sequence() {
  return {data(0), data(1),      watermark(2),
          data(2), data(3),      std::make_shared<const fe::Packet>(fe::make_barrier(1, "b")),
          data(4), watermark(5), watermark(6),
          data(6), data(7),      watermark(8),
          data(8), data(9),      std::make_shared<const fe::Packet>(fe::make_end_of_stream())};
}

fe::BufferPool restore_pool() {
  fe::BufferPoolOptions options;
  options.size_classes = {{1024, 4, 0}};
  fe::Result<fe::BufferPool> pool = fe::BufferPool::create(std::move(options));
  REQUIRE(pool.ok());
  return std::move(pool).value();
}

// Pushes the whole input into an edge with `options`, then drains it.
std::vector<Item> run(const fe::EdgeOptions& options) {
  std::uint64_t arrivals = 0;
  const std::string prefix =
      (std::filesystem::temp_directory_path() / "fe-edge-control-test").string();
  fe::detail::EdgeQueue edge(
      "e", options, fe::detail::SpillEnvironment{prefix, restore_pool(), nullptr, {}}, arrivals);
  for (const fe::PacketRef& packet : input_sequence()) {
    const fe::Result<fe::detail::PushOutcome> outcome = edge.push(packet, 0);
    if (fe::is_control(*packet)) {
      INFO(outcome.status().to_string());
      REQUIRE(outcome.ok());  // never refused, whatever the policy
      CHECK(*outcome != fe::detail::PushOutcome::Dropped);
    } else if (!outcome.ok()) {
      CHECK(options.policy == QueueFullPolicy::Fail);  // only Fail refuses data
    }
    CHECK(edge.data_size() <= options.max_packets);
  }
  std::vector<Item> out;
  while (!edge.empty()) {
    fe::Result<fe::PacketRef> packet = edge.take(0, 0);
    REQUIRE(packet.ok());
    out.push_back(describe(**packet));
    CHECK(edge.data_size() <= options.max_packets);
  }
  CHECK(edge.staged() == 0);
  return out;
}

void check_order(const std::vector<Item>& out) {
  std::vector<std::int64_t> watermarks;
  int barriers = 0;
  int ends = 0;
  std::int64_t last_data = -1;
  std::int64_t watermark_floor = -1;  // no data below it may follow
  bool after_barrier = false;
  for (std::size_t i = 0; i < out.size(); ++i) {
    const Item& item = out[i];
    switch (item.kind) {
      case ControlKind::None:
        CHECK(ends == 0);
        CHECK(item.value > last_data);  // data keeps its order
        CHECK(item.value >= watermark_floor);
        CHECK((item.value >= 4) == after_barrier);  // d0..d3 before B1, d4.. after
        last_data = item.value;
        break;
      case ControlKind::Watermark:
        watermarks.push_back(item.value);
        watermark_floor = item.value;
        break;
      case ControlKind::Barrier:
        ++barriers;
        after_barrier = true;
        CHECK(item.value == 1);
        break;
      case ControlKind::EndOfStream:
        ++ends;
        CHECK(i + 1 == out.size());
        break;
    }
  }
  CHECK(barriers == 1);
  CHECK(ends == 1);
  // Watermarks that end up back to back in the queue (W5 W6, or around dropped data) merge
  // into the latest; the latest watermark always arrives.
  REQUIRE_FALSE(watermarks.empty());
  CHECK(watermarks.front() == 2);
  CHECK(watermarks.back() == 8);
  for (std::size_t i = 1; i < watermarks.size(); ++i) {
    CHECK(watermarks[i] > watermarks[i - 1]);
  }
}

}  // namespace

TEST_CASE("control packets survive every queue-full policy in order") {
  for (const QueueFullPolicy policy :
       {QueueFullPolicy::Block, QueueFullPolicy::DropOldest, QueueFullPolicy::DropNewest,
        QueueFullPolicy::LatestOnly, QueueFullPolicy::Sample, QueueFullPolicy::Coalesce,
        QueueFullPolicy::SpillToDisk, QueueFullPolicy::Fail}) {
    for (const std::size_t capacity : {std::size_t{1}, std::size_t{2}}) {
      CAPTURE(fe::queue_full_policy_name(policy));
      CAPTURE(capacity);
      fe::EdgeOptions options = fe::EdgeOptions::with_policy(policy, capacity);
      options.spill.max_packets = 3;  // small, so the spill store fills up as well
      const std::vector<Item> out = run(options);
      check_order(out);
      std::size_t kept = 0;
      for (const Item& item : out) {
        kept += item.kind == ControlKind::None ? 1 : 0;
      }
      if (policy == QueueFullPolicy::Block || policy == QueueFullPolicy::SpillToDisk) {
        CHECK(kept == 9);  // lossless policies keep every data packet
      }
    }
  }
}

TEST_CASE("back-to-back watermarks merge into the latest") {
  std::uint64_t arrivals = 0;
  fe::detail::EdgeQueue edge("e", fe::EdgeOptions::with_policy(QueueFullPolicy::Block, 1),
                             fe::detail::SpillEnvironment{"unused", restore_pool(), nullptr, {}},
                             arrivals);
  REQUIRE(edge.push(data(0), 0).ok());
  for (std::int64_t time = 1; time <= 100; ++time) {
    REQUIRE(edge.push(watermark(time), 0).ok());
  }
  REQUIRE(edge.push(watermark(50), 0).ok());  // an older watermark never lowers it
  CHECK(edge.size() == 2);
  CHECK(edge.data_size() == 1);
  CHECK(edge.accepts_activation() == false);  // full of data, control does not count
  REQUIRE(edge.take(0, 0).ok());
  CHECK(edge.accepts_activation());
  fe::Result<fe::PacketRef> merged = edge.take(0, 0);
  REQUIRE(merged.ok());
  CHECK(fe::control_kind(**merged) == ControlKind::Watermark);
  CHECK((*merged)->header().event_time_ns == 100);
  const fe::EdgeMetrics metrics = edge.metrics(0);
  CHECK(metrics.peak_depth == 1);
  CHECK(metrics.dropped == 0);
}

TEST_CASE("control packet helpers") {
  const fe::Packet mark = fe::make_watermark(42);
  CHECK(fe::control_kind(mark) == ControlKind::Watermark);
  CHECK(mark.header().event_time_ns == 42);
  const fe::Packet end = fe::make_end_of_stream();
  CHECK(fe::control_kind(end) == ControlKind::EndOfStream);
  const fe::Packet barrier = fe::make_barrier(7, "ckpt");
  CHECK(fe::control_kind(barrier) == ControlKind::Barrier);
  CHECK(barrier.header().sequence == 7);
  const std::string* name = barrier.metadata().get<std::string>(fe::kBarrierNameKey);
  REQUIRE(name != nullptr);
  CHECK(*name == "ckpt");
  CHECK_FALSE(fe::is_control(fe::Packet{}));
  CHECK(fe::control_kind_name(ControlKind::Barrier) == "Barrier");
}

TEST_CASE("watermarks around dropped data never pile up") {
  for (const QueueFullPolicy policy : {QueueFullPolicy::LatestOnly, QueueFullPolicy::DropOldest,
                                       QueueFullPolicy::Sample, QueueFullPolicy::Coalesce}) {
    CAPTURE(fe::queue_full_policy_name(policy));
    std::uint64_t arrivals = 0;
    fe::detail::EdgeQueue edge("e", fe::EdgeOptions::with_policy(policy, 1),
                               fe::detail::SpillEnvironment{"unused", restore_pool(), nullptr, {}},
                               arrivals);
    // A producer emitting data then a watermark, with a consumer that never takes.
    for (std::int64_t i = 0; i < 1000; ++i) {
      REQUIRE(edge.push(data(static_cast<std::uint64_t>(i)), 0).ok());
      REQUIRE(edge.push(watermark(i + 1), 0).ok());
    }
    CHECK(edge.size() <= 3);  // bounded: at most data, watermark, data/watermark
    std::int64_t last = 0;
    while (!edge.empty()) {
      fe::Result<fe::PacketRef> packet = edge.take(0, 0);
      REQUIRE(packet.ok());
      if (fe::control_kind(**packet) == ControlKind::Watermark) {
        last = (*packet)->header().event_time_ns;
      }
    }
    CHECK(last == 1000);  // the latest watermark survives
  }
}

TEST_CASE("Coalesce counts merges as coalesced and byte-bound evictions as dropped") {
  const fe::BufferPool pool = restore_pool();
  const auto sized = [&pool](std::uint64_t id, std::size_t bytes) {
    fe::Packet packet;
    packet.header().sequence = id;
    fe::Result<fe::WritableLease> lease = pool.acquire(bytes);
    REQUIRE(lease.ok());
    REQUIRE(packet.add_payload(fe::BufferView(std::move(lease).value().publish())).ok());
    return std::make_shared<const fe::Packet>(std::move(packet));
  };
  fe::EdgeOptions options = fe::EdgeOptions::with_policy(QueueFullPolicy::Coalesce, 3);
  options.max_bytes = 100;
  // The merge keeps both payloads, so the merged packet outgrows the byte bound.
  options.coalesce = [](const fe::Packet& queued,
                        const fe::Packet& incoming) -> fe::Result<fe::Packet> {
    fe::Packet merged = incoming;
    FE_RETURN_IF_ERROR(merged.add_payload(queued.payload(0)));
    return merged;
  };
  std::uint64_t arrivals = 0;
  fe::detail::EdgeQueue edge(
      "e", options, fe::detail::SpillEnvironment{"unused", restore_pool(), nullptr, {}}, arrivals);
  REQUIRE(edge.push(sized(0, 40), 0).ok());
  REQUIRE(edge.push(sized(1, 40), 0).ok());
  // 40 more bytes do not fit: merged into packet 1 (80 bytes), then packet 0 is evicted.
  REQUIRE(edge.push(sized(2, 40), 0).ok());
  const fe::EdgeMetrics metrics = edge.metrics(0);
  CHECK(metrics.pushed == 3);
  CHECK(metrics.coalesced == 1);
  CHECK(metrics.dropped == 1);
  CHECK(metrics.depth == 1);
  CHECK(metrics.bytes == 80);
  fe::Result<fe::PacketRef> packet = edge.take(0, 0);
  REQUIRE(packet.ok());
  CHECK((*packet)->header().sequence == 2);
}
