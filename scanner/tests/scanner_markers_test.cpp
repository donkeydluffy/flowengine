// scan.marker_detect's algorithm (detect_markers, fit_ellipse) against the simulator's ground
// truth.
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "doctest/doctest.h"
#include "flowengine_scanner/markers.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/simulator.h"
#include "scanner_eval.h"

namespace {

using fe::scanner::Ellipse2D;
using fe::scanner::Simulator;
using fe::scanner::SimulatorConfig;

constexpr std::uint64_t kFrames[] = {0, 250, 500, 750, 1000, 1250, 1500, 1750};

// Markers the detector must find: semi-minor axis >= 3 px (half the default 4 px block's
// diagonal plus margin) and viewed at most ~70 degrees off their normal.
constexpr double kMinSemiMinor = 3.0;
constexpr double kMinViewCosine = 0.35;

scan_eval::MarkerMetrics measure(double noise) {
  SimulatorConfig config;
  config.width = 1600;
  config.height = 1200;
  config.seed = 5;
  config.noise_sigma = noise;
  const fe::Result<Simulator> sim = Simulator::create(config);
  REQUIRE(sim.ok());
  const fe::scanner::MarkerDetectorOptions options;
  scan_eval::MarkerMetrics metrics;
  for (const std::uint64_t frame : kFrames) {
    const scan_eval::EvalFrame f = scan_eval::render_eval_frame(*sim, frame);
    const fe::scanner::StereoFrame background = scan_eval::render_background(*sim, frame);
    std::vector<Ellipse2D> left;
    std::vector<Ellipse2D> right;
    REQUIRE(fe::scanner::detect_markers(f.full.left.view(), options, left).ok());
    REQUIRE(fe::scanner::detect_markers(f.full.right.view(), options, right).ok());
    scan_eval::add_marker_metrics(left, true, f, background, *sim, kMinSemiMinor, kMinViewCosine,
                                  metrics);
    scan_eval::add_marker_metrics(right, false, f, background, *sim, kMinSemiMinor, kMinViewCosine,
                                  metrics);
  }
  return metrics;
}

}  // namespace

TEST_CASE("fit_ellipse recovers an exact ellipse") {
  const fe::scanner::Vec2 c{12.3, -4.5};
  const double a = 7.0;
  const double b = 3.0;
  const double angle = 0.6;
  std::vector<fe::scanner::Vec2> points;
  for (int i = 0; i < 40; ++i) {
    const double t = 2.0 * scan_eval::kPi * i / 40.0;
    const double x = a * std::cos(t);
    const double y = b * std::sin(t);
    points.push_back({c.x + (x * std::cos(angle)) - (y * std::sin(angle)),
                      c.y + (x * std::sin(angle)) + (y * std::cos(angle))});
  }
  Ellipse2D e;
  REQUIRE(fe::scanner::fit_ellipse(points, e));
  CHECK(e.center.x == doctest::Approx(c.x).epsilon(1e-9));
  CHECK(e.center.y == doctest::Approx(c.y).epsilon(1e-9));
  CHECK(e.semi_major == doctest::Approx(a).epsilon(1e-9));
  CHECK(e.semi_minor == doctest::Approx(b).epsilon(1e-9));
  CHECK(e.angle == doctest::Approx(angle).epsilon(1e-9));
  CHECK(e.residual < 1e-9);
  CHECK(fe::scanner::inside_ellipse(e, c, 0.0));
  CHECK_FALSE(fe::scanner::inside_ellipse(e, {c.x, c.y + 3.5}, 0.0));
  CHECK(fe::scanner::inside_ellipse(e, {c.x, c.y + 3.5}, 1.0));
}

TEST_CASE("marker_detect: centres vs truth at 1600x1200" * doctest::test_suite("accuracy")) {
  for (const double noise : {0.0, 2.0}) {
    const scan_eval::MarkerMetrics m = measure(noise);
    scan_eval::print_marker_metrics(noise > 0 ? "1600x1200 noise 2" : "1600x1200 noise 0", m);
    // Every clean marker found and within the accuracy target. Markers whose rim a stripe or
    // a shading step touches are reported, not gated: the edge points next to the other
    // structure are dropped, and the fit to the rest of the rim is less accurate.
    CHECK(m.found_clean == m.clean);
    CHECK(m.errors.max() < (noise > 0 ? 0.1 : 0.05));
    CHECK(m.found_touched >= m.touched - (m.touched / 50));
    CHECK(m.false_detections == 0);
  }
}
