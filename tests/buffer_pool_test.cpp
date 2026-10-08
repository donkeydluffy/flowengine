#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"

#include "doctest/doctest.h"
#include "test_support.h"

TEST_CASE("acquire, fill and publish returns an immutable shared handle") {
  const fe::BufferPool pool = fe_test::make_pool(1024, 2);
  const fe::BufferHandle handle = fe_test::make_filled(pool, 100);
  REQUIRE(handle.valid());
  CHECK(handle.size() == 100);
  CHECK(handle.capacity() == 1024);
  CHECK(handle.use_count() == 1);
  CHECK(handle.memory_domain() == fe::MemoryDomain::HostHeap);
  CHECK(handle.data()[99] == static_cast<std::byte>(99));
  CHECK(reinterpret_cast<std::uintptr_t>(handle.data()) % 64 == 0);
  CHECK(pool.stats().in_use_blocks == 1);
}

TEST_CASE("pool exhaustion returns ResourceExhausted, not an abort") {
  const fe::BufferPool pool = fe_test::make_pool(256, 2);
  fe::Result<fe::WritableLease> a = pool.acquire(10);
  fe::Result<fe::WritableLease> b = pool.acquire(10);
  REQUIRE(a.ok());
  REQUIRE(b.ok());

  const fe::Result<fe::WritableLease> c = pool.acquire(10);
  CHECK_FALSE(c.ok());
  CHECK(c.status().code() == fe::StatusCode::ResourceExhausted);
  CHECK(pool.stats().acquire_failures == 1);

  // Releasing one buffer makes room again, reusing the pooled block.
  const std::uint64_t reused_id = a->buffer_id();
  {
    const fe::WritableLease dropped = std::move(a).value();
  }
  fe::Result<fe::WritableLease> d = pool.acquire(10);
  REQUIRE(d.ok());
  CHECK(d->buffer_id() == reused_id);
  CHECK(pool.stats().allocated_blocks == 2);
}

TEST_CASE("requests larger than every size class are rejected") {
  const fe::BufferPool pool = fe_test::make_pool(256, 1);
  const fe::Result<fe::WritableLease> lease = pool.acquire(257);
  CHECK(lease.status().code() == fe::StatusCode::InvalidArgument);
}

TEST_CASE("size classes serve the smallest fitting block") {
  fe::BufferPoolOptions options;
  options.size_classes = {{4096, 1, 0}, {64, 4, 2}};
  fe::Result<fe::BufferPool> pool = fe::BufferPool::create(std::move(options));
  REQUIRE(pool.ok());
  CHECK(pool->stats().allocated_blocks == 2);  // preallocated
  CHECK(pool->stats().capacity_blocks == 5);

  fe::Result<fe::WritableLease> small = pool->acquire(10);
  fe::Result<fe::WritableLease> large = pool->acquire(100);
  REQUIRE(small.ok());
  REQUIRE(large.ok());
  CHECK(small->capacity() == 64);
  CHECK(large->capacity() == 4096);
  CHECK(pool->acquire(4000).status().code() == fe::StatusCode::ResourceExhausted);
}

TEST_CASE("invalid pool options are rejected") {
  fe::BufferPoolOptions empty;
  CHECK(fe::BufferPool::create(empty).status().code() == fe::StatusCode::InvalidArgument);

  fe::BufferPoolOptions zero;
  zero.size_classes = {{0, 1, 0}};
  CHECK(fe::BufferPool::create(zero).status().code() == fe::StatusCode::InvalidArgument);

  fe::BufferPoolOptions duplicate;
  duplicate.size_classes = {{64, 1, 0}, {64, 2, 0}};
  CHECK(fe::BufferPool::create(duplicate).status().code() == fe::StatusCode::InvalidArgument);

  fe::BufferPoolOptions bad_alignment;
  bad_alignment.size_classes = {{64, 1, 0}};
  bad_alignment.alignment = 48;
  CHECK(fe::BufferPool::create(bad_alignment).status().code() == fe::StatusCode::InvalidArgument);

  fe::BufferPoolOptions too_many_prealloc;
  too_many_prealloc.size_classes = {{64, 1, 2}};
  CHECK(fe::BufferPool::create(too_many_prealloc).status().code() ==
        fe::StatusCode::InvalidArgument);

  fe::BufferPoolOptions device;
  device.size_classes = {{64, 1, 0}};
  device.memory_domain = fe::MemoryDomain::ExternalDevice;
  CHECK(fe::BufferPool::create(device).status().code() == fe::StatusCode::Unimplemented);
}

TEST_CASE("allocator failure surfaces as ResourceExhausted") {
  fe_test::CountingAllocator allocator;
  {
    const fe::BufferPool pool = fe_test::make_pool(128, 4, nullptr, &allocator);
    allocator.set_fail(true);
    const fe::Result<fe::WritableLease> lease = pool.acquire(16);
    CHECK(lease.status().code() == fe::StatusCode::ResourceExhausted);
    allocator.set_fail(false);
    CHECK(pool.acquire(16).ok());

    allocator.set_fail(true);
    fe::BufferPoolOptions options;
    options.size_classes = {{128, 2, 2}};
    options.hooks.allocator = &allocator;
    CHECK(fe::BufferPool::create(std::move(options)).status().code() ==
          fe::StatusCode::ResourceExhausted);
    allocator.set_fail(false);
  }
  // Pool core + every block went back to the injected allocator.
  CHECK(allocator.allocations() > 0);
  CHECK(allocator.allocations() == allocator.deallocations());
}

TEST_CASE("buffers keep their pool alive after the last BufferPool copy is gone") {
  fe_test::CountingAllocator allocator;
  fe::BufferHandle survivor;
  {
    const fe::BufferPool pool = fe_test::make_pool(64, 1, nullptr, &allocator);
    const fe::BufferPool copy = pool;  // NOLINT(performance-unnecessary-copy-initialization)
    CHECK(copy.name() == "test_pool");
    survivor = fe_test::make_filled(copy, 8);
  }
  CHECK(allocator.deallocations() == 0);
  CHECK(survivor.data()[7] == static_cast<std::byte>(7));
  survivor.reset();
  CHECK(allocator.deallocations() == allocator.allocations());
}

TEST_CASE("an empty BufferPool reports FailedPrecondition") {
  const fe::BufferPool pool;
  CHECK_FALSE(pool.valid());
  CHECK(pool.acquire(1).status().code() == fe::StatusCode::FailedPrecondition);
}
