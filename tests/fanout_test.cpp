// P0 acceptance #8 (PRD §24.1): one 4 MiB payload fanned out in-process to 4 read-only
// consumers is never copied, and its buffer returns to the pool once everyone releases it.
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/copy_stats.h"
#include "flowengine/packet.h"

#include "doctest/doctest.h"
#include "test_support.h"

namespace {

constexpr std::size_t kPayloadBytes = std::size_t{4} << 20U;  // 4 MiB
constexpr int kConsumers = 4;

std::uint64_t checksum(const std::byte* data, std::size_t size) {
  std::uint64_t sum = 0;
  for (std::size_t i = 0; i < size; ++i) {
    sum = (sum * 31) + static_cast<std::uint64_t>(data[i]);
  }
  return sum;
}

}  // namespace

TEST_CASE("acceptance #8: 4 MiB fan-out to 4 read-only consumers copies nothing") {
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(kPayloadBytes, 1, &stats);
  const std::uint64_t global_copies_before = fe::global_copy_stats().snapshot().copies;

  std::uint64_t expected_checksum = 0;
  std::uint64_t buffer_id = 0;
  std::array<std::uint64_t, kConsumers> seen_checksum{};
  std::array<const std::byte*, kConsumers> seen_data{};
  const std::byte* source_data = nullptr;
  {
    // Source: direct-fill a pooled buffer, then publish it as immutable.
    fe::Result<fe::WritableLease> lease = pool.acquire(kPayloadBytes);
    REQUIRE(lease.ok());
    for (std::size_t i = 0; i < kPayloadBytes; ++i) {
      lease->data()[i] = static_cast<std::byte>((i * 7) & 0xFFU);
    }
    source_data = lease->data();
    buffer_id = lease->buffer_id();
    fe::BufferHandle published = std::move(lease).value().publish();
    expected_checksum = checksum(published.data(), published.size());

    fe::Packet packet;
    packet.header().packet_id = 42;
    REQUIRE(packet.add_payload(fe::BufferView(std::move(published))).ok());

    // Fan-out: every consumer receives its own Packet copy (shared BufferHandle).
    std::vector<std::thread> consumers;
    consumers.reserve(kConsumers);
    std::atomic<int> started{0};
    for (int c = 0; c < kConsumers; ++c) {
      consumers.emplace_back([c, delivered = packet, &started, &seen_checksum, &seen_data] {
        started.fetch_add(1);
        while (started.load() < kConsumers) {
          std::this_thread::yield();  // read concurrently
        }
        const fe::BufferView& view = delivered.payload(0);
        seen_data[static_cast<std::size_t>(c)] = view.data();
        seen_checksum[static_cast<std::size_t>(c)] = checksum(view.data(), view.length());
      });
    }
    CHECK(packet.payload(0).buffer().use_count() >= 2);
    for (std::thread& consumer : consumers) {
      consumer.join();
    }
    CHECK(pool.stats().in_use_blocks == 1);
  }

  for (int c = 0; c < kConsumers; ++c) {
    CHECK(seen_data[static_cast<std::size_t>(c)] == source_data);
    CHECK(seen_checksum[static_cast<std::size_t>(c)] == expected_checksum);
  }
  CHECK(stats.snapshot().copies == 0);
  CHECK(stats.snapshot().bytes_copied == 0);
  CHECK(fe::global_copy_stats().snapshot().copies == global_copies_before);

  // Every reference released: the block is back in the pool and gets reused.
  const fe::BufferPoolStats after = pool.stats();
  CHECK(after.in_use_blocks == 0);
  CHECK(after.allocated_blocks == 1);
  fe::Result<fe::WritableLease> again = pool.acquire(kPayloadBytes);
  REQUIRE(again.ok());
  CHECK(again->buffer_id() == buffer_id);
}
