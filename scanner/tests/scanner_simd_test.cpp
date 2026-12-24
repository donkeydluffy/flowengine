// The SIMD paths of detect_markers() and extract_stripes() against their scalar paths: the
// outputs must be bit-identical (simulator frames, random images, odd widths and strides,
// every block size, extreme thresholds; with and without helper threads). On a target
// without SIMD kernels both paths are the scalar code and the test is trivially true.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <thread>
#include <vector>

#include "doctest/doctest.h"
#include "flowengine_scanner/image.h"
#include "flowengine_scanner/markers.h"
#include "flowengine_scanner/parallel.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/scene.h"
#include "flowengine_scanner/simulator.h"
#include "flowengine_scanner/stripes.h"

namespace {

using fe::scanner::Ellipse2D;
using fe::scanner::GrayImageView;
using fe::scanner::MarkerDetectorOptions;
using fe::scanner::StripeExtractorOptions;
using fe::scanner::StripePoint;
using fe::scanner::Stripes2D;
using fe::scanner::TaskPool;

std::uint64_t bits(double v) {
  std::uint64_t u = 0;
  std::memcpy(&u, &v, sizeof u);
  return u;
}

bool same(const Ellipse2D& a, const Ellipse2D& b) {
  return bits(a.center.x) == bits(b.center.x) && bits(a.center.y) == bits(b.center.y) &&
         bits(a.semi_major) == bits(b.semi_major) && bits(a.semi_minor) == bits(b.semi_minor) &&
         bits(a.angle) == bits(b.angle) && bits(a.residual) == bits(b.residual) &&
         a.edge_points == b.edge_points;
}

bool same(const StripePoint& a, const StripePoint& b) {
  return bits(a.center.x) == bits(b.center.x) && bits(a.center.y) == bits(b.center.y) &&
         bits(a.normal.x) == bits(b.normal.x) && bits(a.normal.y) == bits(b.normal.y) &&
         bits(a.width) == bits(b.width) && bits(a.strength) == bits(b.strength) &&
         a.segment == b.segment;
}

template <typename T>
bool same(const std::vector<T>& a, const std::vector<T>& b) {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (!same(a[i], b[i])) {
      return false;
    }
  }
  return true;
}

// A pool with three helper threads for the lifetime of the object.
class Workers {
 public:
  Workers() {
    for (int i = 0; i < 3; ++i) {
      threads_.emplace_back([this] { pool_.worker_loop(); });
    }
  }
  Workers(const Workers&) = delete;
  Workers& operator=(const Workers&) = delete;
  Workers(Workers&&) = delete;
  Workers& operator=(Workers&&) = delete;
  ~Workers() {
    pool_.request_stop();
    for (std::thread& t : threads_) {
      t.join();
    }
  }
  TaskPool* pool() { return &pool_; }

 private:
  TaskPool pool_;
  std::vector<std::thread> threads_;
};

// detect_markers() scalar without threads vs SIMD with and without `pool`; returns the number
// of ellipses.
std::size_t check_markers(const GrayImageView& image, const MarkerDetectorOptions& options,
                          TaskPool* pool) {
  std::vector<Ellipse2D> scalar;
  REQUIRE(fe::scanner::detail::detect_markers(image, options, scalar, nullptr, false).ok());
  for (TaskPool* p : {static_cast<TaskPool*>(nullptr), pool}) {
    std::vector<Ellipse2D> simd;
    REQUIRE(fe::scanner::detail::detect_markers(image, options, simd, p, true).ok());
    CHECK(same(scalar, simd));
  }
  return scalar.size();
}

// extract_stripes() scalar without threads vs SIMD with and without `pool`; returns the
// number of points.
std::size_t check_stripes(const GrayImageView& image, const StripeExtractorOptions& options,
                          TaskPool* pool) {
  Stripes2D scalar;
  REQUIRE(fe::scanner::detail::extract_stripes(image, options, scalar, nullptr, false).ok());
  for (TaskPool* p : {static_cast<TaskPool*>(nullptr), pool}) {
    Stripes2D simd;
    REQUIRE(fe::scanner::detail::extract_stripes(image, options, simd, p, true).ok());
    CHECK((simd.segment_count == scalar.segment_count && same(scalar.points, simd.points)));
  }
  return scalar.points.size();
}

// A view of `image` without its first `left` columns, `right` last columns and `top` rows:
// an odd width and a stride larger than the width.
GrayImageView crop(const GrayImageView& image, int left, int right, int top) {
  return {image.row(top) + left, image.width - left - right, image.height - top, image.stride};
}

// Every block size and the extreme thresholds on `view`.
void check_marker_options(const GrayImageView& view, TaskPool* pool) {
  MarkerDetectorOptions markers;
  for (int block = 1; block <= 16; ++block) {
    markers.block = block;
    for (const int threshold : {1, 128, 255}) {
      markers.threshold = threshold;
      (void)check_markers(view, markers, pool);
    }
  }
}

// Deterministic pseudo-random numbers (xorshift64).
class Random {
 public:
  std::uint32_t next(std::uint32_t bound) {
    state_ ^= state_ << 13U;
    state_ ^= state_ >> 7U;
    state_ ^= state_ << 17U;
    return static_cast<std::uint32_t>(state_ % bound);
  }

 private:
  std::uint64_t state_ = 0x9E3779B97F4A7C15ULL;
};

// Background noise below 120, bright discs (markers) and one column at 230 (a stripe).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): width, then height.
std::vector<std::uint8_t> random_image(Random& random, int width, int height) {
  const auto w = static_cast<std::size_t>(width);
  std::vector<std::uint8_t> pixels(w * static_cast<std::size_t>(height));
  for (std::uint8_t& p : pixels) {
    p = static_cast<std::uint8_t>(random.next(120));
  }
  for (int d = 0; d < 6; ++d) {
    const auto cx = static_cast<int>(random.next(static_cast<std::uint32_t>(width) + 1));
    const auto cy = static_cast<int>(random.next(static_cast<std::uint32_t>(height) + 1));
    const auto r = static_cast<int>(3 + random.next(25));
    for (int y = 0; y < height; ++y) {
      for (int x = 0; x < width; ++x) {
        if (((x - cx) * (x - cx)) + ((y - cy) * (y - cy)) < r * r) {
          pixels[(static_cast<std::size_t>(y) * w) + static_cast<std::size_t>(x)] =
              static_cast<std::uint8_t>(200 + random.next(56));
        }
      }
    }
  }
  const auto column = static_cast<std::size_t>(random.next(static_cast<std::uint32_t>(width)));
  for (int y = 0; y < height; ++y) {
    pixels[(static_cast<std::size_t>(y) * w) + column] = 230;
  }
  return pixels;
}

// Default options on a simulator image, which has markers and stripes, and on a crop of it.
void check_view(const GrayImageView& view, TaskPool* pool) {
  CHECK(check_markers(view, {}, pool) > 0);
  CHECK(check_stripes(view, {}, pool) > 0);
  (void)check_markers(crop(view, 5, 8, 3), {}, pool);
  (void)check_stripes(crop(view, 5, 8, 3), {}, pool);
}

// Two frames of `scene` (800 x 600): both images, and the option ranges on the left image of
// frame 0.
void check_scene(fe::scanner::ScenePreset scene, TaskPool* pool) {
  fe::scanner::SimulatorConfig config;
  config.width = 800;
  config.height = 600;
  config.frames = 2;
  config.scene = scene;
  const fe::Result<fe::scanner::Simulator> sim = fe::scanner::Simulator::create(config);
  REQUIRE(sim.ok());
  std::vector<fe::scanner::StereoFrame> frames(config.frames);
  for (std::uint64_t frame = 0; frame < config.frames; ++frame) {
    REQUIRE(sim->render(frame, frames[frame]).ok());
    check_view(frames[frame].left.view(), pool);
    check_view(frames[frame].right.view(), pool);
  }
  const GrayImageView left = frames[0].left.view();
  check_marker_options(left, pool);
  check_marker_options(crop(left, 1, 2, 0), pool);
  StripeExtractorOptions stripes;
  for (const int level : {0, 255}) {
    stripes.min_level = level;
    (void)check_stripes(left, stripes, pool);
  }
}

}  // namespace

TEST_CASE("SIMD and scalar recognition agree on simulator frames") {
  Workers workers;
  check_scene(fe::scanner::ScenePreset::TestPart, workers.pool());
  check_scene(fe::scanner::ScenePreset::Sphere, workers.pool());
}

TEST_CASE("SIMD and scalar recognition agree on random images") {
  Workers workers;
  Random random;
  // Widths around the 16-byte vectors and the 16-cell groups of the largest block.
  for (const int width : {1, 2, 15, 16, 17, 31, 33, 63, 65, 255, 257, 1599}) {
    const auto height = static_cast<int>(1 + random.next(200));
    CAPTURE(width);
    CAPTURE(height);
    std::vector<std::uint8_t> pixels = random_image(random, width, height);
    const GrayImageView view{pixels.data(), width, height, static_cast<std::size_t>(width)};
    check_marker_options(view, workers.pool());
    StripeExtractorOptions stripes;
    // 230: the bright column is exactly at min_level.
    for (const int level : {0, 60, 230, 255}) {
      stripes.min_level = level;
      (void)check_stripes(view, stripes, workers.pool());
    }
    // Uniform noise over the whole range, 255 included.
    for (std::uint8_t& p : pixels) {
      p = static_cast<std::uint8_t>(random.next(256));
    }
    check_marker_options(view, workers.pool());
    (void)check_stripes(view, {}, workers.pool());
  }
}
