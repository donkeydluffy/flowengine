// NUMA node of buffer memory (FR-DATA-012): BufferHandle::numa_node() and the platform query
// behind it. Robust to machines with one or many nodes and to systems that refuse the query
// (a seccomp filter, a kernel without NUMA support): those report -1, never an error.
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"

#include "doctest/doctest.h"
#include "platform/numa.h"
#include "test_support.h"

namespace {

// Platforms with a NUMA query (src/platform/numa_linux.cpp, numa_windows.cpp).
#if (defined(__linux__) && !defined(__ANDROID__)) || defined(_WIN32)
constexpr bool kNumaQuery = true;
#else
constexpr bool kNumaQuery = false;
#endif

// Whether the platform answers the query here: the node of memory this thread has written.
bool query_works() {
  const std::vector<int> written(1024, 1);
  return fe::platform::memory_numa_node(written.data()) >= 0;
}

// Whether `node` is a NUMA node this machine reports (-1, unknown, is always acceptable).
bool plausible(std::int32_t node) {
  if (node == -1) {
    return true;
  }
  if (node < 0) {
    return false;
  }
#if defined(__linux__) && !defined(__ANDROID__)
  const std::ifstream online("/sys/devices/system/node/node" + std::to_string(node) + "/cpulist");
  return online.good();
#else
  return true;
#endif
}

fe::BufferPool aligned_pool(std::size_t alignment, std::size_t block_size) {
  fe::BufferPoolOptions options;
  options.name = "numa_pool";
  options.alignment = alignment;
  options.size_classes.push_back({block_size, 4, 1});
  fe::Result<fe::BufferPool> pool = fe::BufferPool::create(std::move(options));
  REQUIRE(pool.ok());
  return std::move(pool).value();
}

}  // namespace

TEST_CASE("an empty handle, lease and view report an unknown NUMA node") {
  CHECK(fe::BufferHandle().numa_node() == -1);
  CHECK(fe::WritableLease().numa_node() == -1);
  CHECK(fe::BufferView().numa_node() == -1);
  CHECK(fe::platform::memory_numa_node(nullptr) == -1);
}

TEST_CASE("a block's NUMA node is read once and shared by its lease, handles and views") {
  // 4 KiB alignment puts the payload on a page of its own, apart from the block header.
  for (const std::size_t alignment : {std::size_t{64}, std::size_t{4096}}) {
    CAPTURE(alignment);
    const fe::BufferPool pool = aligned_pool(alignment, 64 * 1024);
    for (int round = 0; round < 3; ++round) {
      fe::Result<fe::WritableLease> lease = pool.acquire(1024);
      REQUIRE(lease.ok());
      const std::int32_t node = lease->numa_node();
      CHECK(plausible(node));
      if (!kNumaQuery) {
        CHECK(node == -1);
      } else if (query_works()) {
        // Every pooled block has been touched, so it has a node.
        CHECK(node >= 0);
      }
      const fe::BufferHandle handle = std::move(lease).value().publish();
      const fe::BufferHandle copy = handle;
      CHECK(handle.numa_node() == node);
      CHECK(copy.numa_node() == node);
      CHECK(fe::BufferView(handle).numa_node() == node);
    }
  }
}

TEST_CASE("buffers from a user allocator are queried like the default allocator's") {
  fe_test::CountingAllocator allocator;
  const fe::BufferPool pool = fe_test::make_pool(4096, 2, nullptr, &allocator);
  const fe::BufferHandle buffer = fe_test::make_filled(pool, 4096);
  CHECK(plausible(buffer.numa_node()));
  if (!kNumaQuery) {
    CHECK(buffer.numa_node() == -1);
  } else if (query_works()) {
    CHECK(buffer.numa_node() >= 0);
  }
}

TEST_CASE("the tracking report lists each outstanding buffer's NUMA node") {
  const fe::BufferPool pool = fe_test::make_pool(256, 2);
  const fe::BufferHandle buffer = fe_test::make_filled(pool, 256);
  const fe::BufferTrackingReport report = pool.tracking_report();
  if (!report.enabled) {
    CHECK(report.outstanding.empty());
    return;
  }
  REQUIRE(report.outstanding.size() == 1);
  CHECK(report.outstanding[0].numa_node == buffer.numa_node());
}
