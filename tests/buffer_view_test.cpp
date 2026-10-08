#include "flowengine/buffer_view.h"

#include <cstddef>
#include <cstdint>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/copy_stats.h"

#include "doctest/doctest.h"
#include "test_support.h"

namespace {

bool inside(const fe::BufferHandle& buffer, const std::byte* ptr) {
  return ptr >= buffer.data() && ptr < buffer.data() + buffer.size();
}

}  // namespace

TEST_CASE("views, slices, layouts and ROIs never copy payload bytes") {
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(640 * 480, 1, &stats);
  const fe::BufferHandle image = fe_test::make_filled(pool, 640 * 480);

  const fe::BufferView whole(image);
  CHECK(whole.length() == image.size());
  CHECK(whole.data() == image.data());

  fe::Result<fe::BufferView> slice = whole.slice(1000, 2000);
  REQUIRE(slice.ok());
  CHECK(slice->data() == image.data() + 1000);
  CHECK(inside(image, slice->data()));

  fe::Result<fe::ViewLayout> layout = fe::ViewLayout::packed({480, 640}, 1);
  REQUIRE(layout.ok());
  CHECK(layout->strides[0] == 640);
  CHECK(layout->strides[1] == 1);
  CHECK(layout->is_packed());
  fe::Result<fe::BufferView> shaped = whole.with_layout(*layout);
  REQUIRE(shaped.ok());

  fe::Result<fe::BufferView> roi = shaped->roi({10, 20}, {100, 50});
  REQUIRE(roi.ok());
  CHECK(roi->data() == image.data() + (10 * 640) + 20);
  CHECK(roi->layout().dims[0] == 100);
  CHECK(roi->layout().dims[1] == 50);
  CHECK(roi->layout().strides[0] == 640);
  CHECK_FALSE(roi->layout().is_packed());
  CHECK(roi->length() == (99 * 640) + 50);
  CHECK(inside(image, roi->data()));

  CHECK(image.use_count() == 5);  // whole, slice, shaped, roi + original
  CHECK(stats.snapshot().copies == 0);
}

TEST_CASE("plane views describe multi-plane payloads over one buffer (NV12)") {
  const fe::BufferPool pool = fe_test::make_pool(1 << 12, 1);
  const std::size_t width = 32;
  const std::size_t height = 16;
  const fe::BufferHandle frame = fe_test::make_filled(pool, width * height * 3 / 2);

  fe::Result<fe::BufferView> y_bytes = fe::BufferView::create(frame, 0, width * height);
  fe::Result<fe::BufferView> uv_bytes =
      fe::BufferView::create(frame, width * height, width * height / 2);
  REQUIRE(y_bytes.ok());
  REQUIRE(uv_bytes.ok());
  fe::Result<fe::ViewLayout> y_layout = fe::ViewLayout::packed({height, width}, 1);
  fe::Result<fe::ViewLayout> uv_layout = fe::ViewLayout::packed({height / 2, width / 2, 2}, 1);
  REQUIRE(y_layout.ok());
  REQUIRE(uv_layout.ok());

  fe::Result<fe::BufferView> y = y_bytes->with_layout(*y_layout);
  fe::Result<fe::BufferView> uv = uv_bytes->with_layout(*uv_layout);
  REQUIRE(y.ok());
  REQUIRE(uv.ok());
  const fe::BufferView y_plane = y->with_plane(0);
  const fe::BufferView uv_plane = uv->with_plane(1);
  CHECK(y_plane.plane() == 0);
  CHECK(uv_plane.plane() == 1);
  CHECK(uv_plane.data() == frame.data() + (width * height));
  CHECK(uv_plane.layout().rank == 3);
}

TEST_CASE("views reject out-of-range windows") {
  const fe::BufferPool pool = fe_test::make_pool(256, 1);
  const fe::BufferHandle buffer = fe_test::make_filled(pool, 100);

  CHECK(fe::BufferView::create(buffer, 90, 11).status().code() == fe::StatusCode::OutOfRange);
  CHECK(fe::BufferView::create(buffer, SIZE_MAX, 2).status().code() == fe::StatusCode::OutOfRange);
  CHECK(fe::BufferView::create(fe::BufferHandle{}, 0, 0).status().code() ==
        fe::StatusCode::InvalidArgument);

  const fe::BufferView whole(buffer);
  CHECK(whole.slice(50, 51).status().code() == fe::StatusCode::OutOfRange);
  fe::Result<fe::ViewLayout> too_big = fe::ViewLayout::packed({10, 11}, 1);
  REQUIRE(too_big.ok());
  CHECK(whole.with_layout(*too_big).status().code() == fe::StatusCode::OutOfRange);

  fe::Result<fe::ViewLayout> grid = fe::ViewLayout::packed({10, 10}, 1);
  REQUIRE(grid.ok());
  fe::Result<fe::BufferView> shaped = whole.with_layout(*grid);
  REQUIRE(shaped.ok());
  CHECK(shaped->roi({5, 5}, {6, 1}).status().code() == fe::StatusCode::OutOfRange);
  CHECK(shaped->roi({0}, {1}).status().code() == fe::StatusCode::InvalidArgument);
  CHECK(whole.roi({0}, {1}).status().code() == fe::StatusCode::FailedPrecondition);

  CHECK(fe::ViewLayout::packed({}, 1).status().code() == fe::StatusCode::InvalidArgument);
  CHECK(fe::ViewLayout::packed({1, 2, 3, 4, 5}, 1).status().code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(fe::ViewLayout::strided({2, 2}, {4}, 1).status().code() == fe::StatusCode::InvalidArgument);
  CHECK(fe::ViewLayout::packed({SIZE_MAX, 2}, 2).status().code() ==
        fe::StatusCode::InvalidArgument);
}

TEST_CASE("strided layouts describe padded rows") {
  fe::Result<fe::ViewLayout> padded = fe::ViewLayout::strided({4, 3}, {16, 4}, 4);
  REQUIRE(padded.ok());
  CHECK(padded->element_count() == 12);
  CHECK(padded->span_bytes() == (3 * 16) + (2 * 4) + 4);
  CHECK_FALSE(padded->is_packed());
}

TEST_CASE("copy_payload packs an ROI and records an explicit copy") {
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(256, 3, &stats);
  const fe::BufferHandle grid = fe_test::make_filled(pool, 100);  // byte i == i
  fe::Result<fe::ViewLayout> layout = fe::ViewLayout::packed({10, 10}, 1);
  REQUIRE(layout.ok());
  fe::Result<fe::BufferView> shaped = fe::BufferView(grid).with_layout(*layout);
  REQUIRE(shaped.ok());
  fe::Result<fe::BufferView> roi = shaped->roi({2, 3}, {2, 4});
  REQUIRE(roi.ok());

  fe::Result<fe::BufferHandle> copy = fe::copy_payload(*roi, pool);
  REQUIRE(copy.ok());
  REQUIRE(copy->size() == 8);
  const std::uint8_t expected[] = {23, 24, 25, 26, 33, 34, 35, 36};
  for (std::size_t i = 0; i < 8; ++i) {
    CHECK(copy->data()[i] == static_cast<std::byte>(expected[i]));
  }
  const fe::CopyStatsSnapshot snap = stats.snapshot();
  CHECK(snap.copies == 1);
  CHECK(snap.explicit_copies == 1);
  CHECK(snap.bytes_copied == 8);

  // Contiguous slices copy their byte range as-is.
  fe::Result<fe::BufferView> slice = fe::BufferView(grid).slice(10, 5);
  REQUIRE(slice.ok());
  fe::Result<fe::BufferHandle> slice_copy = fe::copy_payload(*slice, pool);
  REQUIRE(slice_copy.ok());
  REQUIRE(slice_copy->size() == 5);
  CHECK(slice_copy->data()[0] == std::byte{10});
  CHECK(slice_copy->data()[4] == std::byte{14});
  CHECK(stats.snapshot().copies == 2);
  CHECK(stats.snapshot().bytes_copied == 13);
}

TEST_CASE("broadcast (zero-stride) layouts are allowed but element counts may not overflow") {
  // Regression: a zero stride keeps the span tiny, so an overflowing element count used to
  // pass validation and make copy_payload allocate a wrapped (too small) size.
  CHECK(fe::ViewLayout::strided({SIZE_MAX, SIZE_MAX}, {0, 0}, 1).status().code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(fe::ViewLayout::strided({(SIZE_MAX / 2) + 1, 2}, {0, 0}, 1).status().code() ==
        fe::StatusCode::InvalidArgument);

  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(64, 2, &stats);
  const fe::BufferHandle value = fe_test::make_filled(pool, 2);  // bytes {0, 1}
  fe::Result<fe::ViewLayout> broadcast = fe::ViewLayout::strided({4}, {0}, 2);
  REQUIRE(broadcast.ok());
  CHECK(broadcast->span_bytes() == 2);
  fe::Result<fe::BufferView> view = fe::BufferView(value).with_layout(*broadcast);
  REQUIRE(view.ok());
  fe::Result<fe::BufferHandle> packed = fe::copy_payload(*view, pool);
  REQUIRE(packed.ok());
  REQUIRE(packed->size() == 8);
  for (std::size_t i = 0; i < 8; ++i) {
    CHECK(packed->data()[i] == static_cast<std::byte>(i % 2));
  }
}

TEST_CASE("roi origin must lie inside the parent even for an empty extent") {
  // Regression: origin == dims with extent 0, or a dims == 1 axis with a huge stride, used
  // to place the view offset past (or wrapped around) the buffer.
  const fe::BufferPool pool = fe_test::make_pool(64, 1);
  const fe::BufferView whole(fe_test::make_filled(pool, 64));

  fe::Result<fe::ViewLayout> rows = fe::ViewLayout::strided({2, 4}, {40, 1}, 1);
  REQUIRE(rows.ok());
  fe::Result<fe::BufferView> shaped = whole.with_layout(*rows);
  REQUIRE(shaped.ok());
  CHECK(shaped->roi({2, 0}, {0, 4}).status().code() == fe::StatusCode::OutOfRange);
  fe::Result<fe::BufferView> empty = shaped->roi({1, 0}, {0, 4});
  REQUIRE(empty.ok());
  CHECK(empty->length() == 0);
  CHECK(empty->offset() + empty->length() <= whole.length());

  fe::Result<fe::ViewLayout> single = fe::ViewLayout::strided({1, 4}, {SIZE_MAX, 1}, 1);
  REQUIRE(single.ok());
  fe::Result<fe::BufferView> single_view = whole.with_layout(*single);
  REQUIRE(single_view.ok());
  CHECK(single_view->roi({1, 0}, {0, 4}).status().code() == fe::StatusCode::OutOfRange);
}
