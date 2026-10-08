// FE_DEBUG_BUFFER_TRACKING (FR-DATA-008). Self-skips when the library was built without it;
// CI builds a configuration with tracking ON.
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"

#include "doctest/doctest.h"
#include "test_support.h"

TEST_CASE("tracking report reflects the build configuration") {
  const fe::BufferPool pool = fe_test::make_pool(64, 1);
  CHECK(pool.tracking_report().enabled == fe::buffer_tracking_enabled());
}

TEST_CASE("debug tracking detects a leaked handle and reports outstanding buffers") {
  if (!fe::buffer_tracking_enabled()) {
    MESSAGE("FE_DEBUG_BUFFER_TRACKING is OFF; skipping");
    return;
  }
  fe_test::CapturingLogSink sink;
  fe::BufferHandle leaked;
  std::uint64_t leaked_id = 0;
  {
    const fe::BufferPool pool = fe_test::make_pool(64, 2, nullptr, nullptr, &sink);
    const fe::BufferHandle released = fe_test::make_filled(pool, 8);
    leaked = fe_test::make_filled(pool, 16);
    leaked_id = leaked.buffer_id();
    {
      const fe::BufferHandle extra = leaked;  // NOLINT(performance-unnecessary-copy-initialization)
      CHECK(extra.use_count() == 2);
    }

    fe::BufferTrackingReport report = pool.tracking_report();
    REQUIRE(report.enabled);
    CHECK(report.acquisitions == 2);
    CHECK(report.retains >= 1);
    CHECK(report.releases >= 1);
    CHECK(report.outstanding.size() == 2);
  }
  // `leaked` escaped the scope of the last BufferPool, which reported it on destruction.
  const std::vector<std::string> messages = sink.messages();
  REQUIRE(messages.size() == 1);
  CHECK(messages[0].find("1 outstanding buffer") != std::string::npos);
  CHECK(messages[0].find("id=" + std::to_string(leaked_id)) != std::string::npos);
  CHECK(messages[0].find("size=16") != std::string::npos);

  leaked.reset();  // storage (and the pool core) are freed now
}
