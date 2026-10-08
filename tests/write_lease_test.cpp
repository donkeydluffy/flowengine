#include <cstddef>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/copy_stats.h"

#include "doctest/doctest.h"
#include "test_support.h"

TEST_CASE("a unique handle becomes a writable lease without copying") {
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(256, 2, &stats);
  fe::BufferHandle handle = fe_test::make_filled(pool, 64);
  const std::byte* original = handle.data();

  fe::Result<fe::WritableLease> lease =
      fe::WritableLease::acquire(handle, fe::WritePolicy::RequireExclusive);
  REQUIRE(lease.ok());
  CHECK_FALSE(handle.valid());  // consumed on success
  CHECK(lease->data() == original);
  lease->data()[0] = std::byte{0xAB};

  const fe::BufferHandle republished = std::move(lease).value().publish();
  CHECK(republished.data()[0] == std::byte{0xAB});
  CHECK(stats.snapshot().copies == 0);
}

TEST_CASE("writable lease is denied while the buffer is shared") {
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(256, 2, &stats);
  fe::BufferHandle handle = fe_test::make_filled(pool, 64);
  const fe::BufferHandle reader = handle;
  CHECK(handle.use_count() == 2);

  const fe::Result<fe::WritableLease> lease =
      fe::WritableLease::acquire(handle, fe::WritePolicy::RequireExclusive);
  CHECK(lease.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(handle.valid());  // left untouched on failure
  CHECK(handle.use_count() == 2);
  CHECK(stats.snapshot().copies == 0);
}

TEST_CASE("copy-on-write copies a shared buffer and increments the copy counter") {
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(256, 2, &stats);
  fe::BufferHandle handle = fe_test::make_filled(pool, 64);
  const fe::BufferHandle reader = handle;

  fe::Result<fe::WritableLease> lease =
      fe::WritableLease::acquire(handle, fe::WritePolicy::CopyOnWrite);
  REQUIRE(lease.ok());
  CHECK_FALSE(handle.valid());
  CHECK(lease->data() != reader.data());
  CHECK(lease->size() == 64);
  CHECK(lease->data()[63] == reader.data()[63]);
  lease->data()[0] = std::byte{0xFF};
  CHECK(reader.data()[0] == std::byte{0});  // the shared original is unchanged
  CHECK(reader.use_count() == 1);

  const fe::CopyStatsSnapshot snap = stats.snapshot();
  CHECK(snap.copies == 1);
  CHECK(snap.cow_copies == 1);
  CHECK(snap.bytes_copied == 64);
}

TEST_CASE("copy-on-write fails cleanly when the pool is exhausted") {
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(256, 1, &stats);
  fe::BufferHandle handle = fe_test::make_filled(pool, 64);
  const fe::BufferHandle reader = handle;

  const fe::Result<fe::WritableLease> lease =
      fe::WritableLease::acquire(handle, fe::WritePolicy::CopyOnWrite);
  CHECK(lease.status().code() == fe::StatusCode::ResourceExhausted);
  CHECK(handle.valid());
  CHECK(stats.snapshot().copies == 0);
}

TEST_CASE("lease resize is bounded by capacity and empty handles are rejected") {
  const fe::BufferPool pool = fe_test::make_pool(128, 1);
  fe::Result<fe::WritableLease> lease = pool.acquire(16);
  REQUIRE(lease.ok());
  CHECK(lease->resize(128).ok());
  CHECK(lease->size() == 128);
  CHECK(lease->resize(129).code() == fe::StatusCode::OutOfRange);

  fe::BufferHandle empty;
  CHECK(fe::WritableLease::acquire(empty, fe::WritePolicy::CopyOnWrite).status().code() ==
        fe::StatusCode::InvalidArgument);
}

TEST_CASE("dropping an unpublished lease returns the buffer to the pool") {
  const fe::BufferPool pool = fe_test::make_pool(128, 1);
  {
    fe::Result<fe::WritableLease> lease = pool.acquire(16);
    REQUIRE(lease.ok());
    CHECK(pool.stats().in_use_blocks == 1);
  }
  CHECK(pool.stats().in_use_blocks == 0);
  CHECK(pool.acquire(16).ok());
}
