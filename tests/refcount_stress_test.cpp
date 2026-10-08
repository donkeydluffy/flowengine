// Concurrency stress for BufferHandle reference counting; meant to run under TSan.
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/copy_stats.h"

#include "doctest/doctest.h"
#include "test_support.h"

TEST_CASE("concurrent copy/release of shared handles keeps refcounts exact") {
  constexpr int kThreads = 8;
  constexpr int kIterations = 20000;
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(4096, 4, &stats);
  fe::BufferHandle shared = fe_test::make_filled(pool, 4096);

  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  std::atomic<std::uint64_t> observed{0};
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&shared, &observed] {
      for (int i = 0; i < kIterations; ++i) {
        const fe::BufferHandle copy =
            shared;  // NOLINT(performance-unnecessary-copy-initialization)
        const fe::BufferView view(copy);
        const fe::BufferHandle from_view = view.buffer();
        observed.fetch_add(static_cast<std::uint64_t>(from_view.data()[i % 4096]),
                           std::memory_order_relaxed);
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  CHECK(shared.use_count() == 1);
  CHECK(observed.load() > 0);
  CHECK(stats.snapshot().copies == 0);
  shared.reset();
  CHECK(pool.stats().in_use_blocks == 0);
}

TEST_CASE("last release on any thread recycles the buffer; acquire races stay bounded") {
  constexpr int kThreads = 8;
  constexpr int kRounds = 2000;
  const fe::BufferPool pool = fe_test::make_pool(256, 4);

  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  std::atomic<int> exhausted{0};
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&pool, &exhausted, t] {
      for (int r = 0; r < kRounds; ++r) {
        fe::Result<fe::WritableLease> lease = pool.acquire(64);
        if (!lease.ok()) {
          CHECK(lease.status().code() == fe::StatusCode::ResourceExhausted);
          exhausted.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        lease->data()[0] = static_cast<std::byte>(t);
        const fe::BufferHandle handle = std::move(lease).value().publish();
        fe::BufferHandle second = handle;
        // Hand one reference to a short-lived thread so the final release races.
        std::thread releaser([moved = std::move(second)]() mutable { moved.reset(); });
        CHECK(handle.data()[0] == static_cast<std::byte>(t));
        releaser.join();
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  const fe::BufferPoolStats stats = pool.stats();
  CHECK(stats.in_use_blocks == 0);
  CHECK(stats.allocated_blocks <= 4);
  CHECK(stats.acquisitions + static_cast<std::uint64_t>(exhausted.load()) ==
        static_cast<std::uint64_t>(kThreads) * kRounds);
}

TEST_CASE("resizing a lease while tracking reports are taken is race-free") {
  // Regression (TSan, FE_DEBUG_BUFFER_TRACKING): BufferBlock::size was written by
  // WritableLease::resize without synchronization while tracking_report() read it.
  const fe::BufferPool pool = fe_test::make_pool(256, 1);
  fe::Result<fe::WritableLease> lease = pool.acquire(16);
  REQUIRE(lease.ok());
  std::atomic<bool> done{false};
  std::thread reporter([&pool, &done] {
    while (!done.load()) {
      const fe::BufferTrackingReport report = pool.tracking_report();
      CHECK(report.outstanding.size() == (report.enabled ? 1U : 0U));
    }
  });
  for (std::size_t i = 0; i < 20000; ++i) {
    CHECK(lease->resize(i % 256).ok());
  }
  done.store(true);
  reporter.join();
}
