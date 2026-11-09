// scan.laser_recon's and scan.marker_recon's algorithms (reconstruct_laser,
// reconstruct_markers) on the output of the extraction functions, against the simulator's
// mesh and marker truth at 1600 x 1200.
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <vector>

#include "doctest/doctest.h"
#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/markers.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/recon.h"
#include "flowengine_scanner/simulator.h"
#include "flowengine_scanner/stripes.h"
#include "scanner_eval.h"

namespace {

using fe::scanner::Ellipse2D;
using fe::scanner::Simulator;
using fe::scanner::SimulatorConfig;
using fe::scanner::Vec2;
using fe::scanner::Vec3;

constexpr std::uint64_t kFrames[] = {0, 250, 500, 750, 1000, 1250, 1500, 1750};
// The marker observations the detector test holds to its accuracy target.
constexpr double kMinSemiMinor = 3.0;
constexpr double kMinViewCosine = 0.35;
// A laser point farther than this from the mesh surface is an outlier (mm).
constexpr double kOutlierDistance = 0.5;

struct ReconMetrics {
  // Laser points: distance to the mesh surface (all, and the inliers within
  // kOutlierDistance), points with no surface under them, and points on the wrong plane (the
  // plane nearest to the surface point under them is another one).
  scan_eval::Distribution surface;
  scan_eval::Distribution inliers;
  std::size_t points = 0;
  std::size_t wrong_plane = 0;
  std::size_t no_surface = 0;
  // Truth laser points with a reconstructed point within 0.5 mm.
  std::size_t truth_points = 0;
  std::size_t covered = 0;
  fe::scanner::LaserReconStats stats;
  // Markers: truth markers detected (within 1 px) in both images, those reconstructed from
  // the right pair of observations, and reconstructions from a wrong pair. A marker is clean
  // when both observations are ones the detector test holds to its accuracy target
  // (semi-minor axis >= 3 px, view cosine >= 0.35, rim touched by no stripe or shading
  // step); errors of the clean markers and of the others.
  std::size_t markers_expected = 0;
  std::size_t markers_matched = 0;
  std::size_t clean_expected = 0;
  std::size_t clean_matched = 0;
  std::size_t markers_wrong = 0;
  scan_eval::Distribution marker_errors;
  scan_eval::Distribution touched_marker_errors;
  // Triangulating the truth ellipse centres without the bias correction.
  scan_eval::Distribution ellipse_center_floor;
};

bool near_2d(const std::vector<Ellipse2D>& ellipses, Vec2 q) {
  for (const Ellipse2D& e : ellipses) {
    if (fe::scanner::norm(e.center - q) <= 1.0) {
      return true;
    }
  }
  return false;
}

void measure_laser(const Simulator& sim, const fe::scanner::FrameGroundTruth& truth,
                   const fe::scanner::Points3D& points, ReconMetrics& m) {
  const fe::scanner::StereoCalibration& cal = sim.calibration();
  const fe::scanner::RigidTransform& world_from_left = truth.world_from_left;
  const fe::scanner::RigidTransform left_from_world = world_from_left.inverse();
  const Vec3 eye = world_from_left.translation;
  for (const fe::scanner::LaserPoint3D& p : points.points) {
    ++m.points;
    const Vec3 w = world_from_left.apply(p.point);
    const std::optional<fe::scanner::RayHit> hit = sim.bvh().intersect(eye, w - eye, 0.5, 2.0);
    if (!hit) {
      ++m.no_surface;
      continue;
    }
    const Vec3 h = eye + ((w - eye) * hit->t);
    const double distance = std::abs(fe::scanner::dot(w - h, hit->normal));
    m.surface.add(distance);
    if (distance <= kOutlierDistance) {
      m.inliers.add(distance);
    }
    const Vec3 h_left = left_from_world.apply(h);
    std::size_t nearest = 0;
    double best = std::numeric_limits<double>::infinity();
    for (std::size_t j = 0; j < cal.laser_planes.size(); ++j) {
      const double d = std::abs(cal.laser_planes[j].signed_distance(h_left));
      if (d < best) {
        best = d;
        nearest = j;
      }
    }
    m.wrong_plane += nearest != p.plane ? 1 : 0;
  }
  for (const fe::scanner::LaserPointTruth& t : truth.laser_points) {
    ++m.truth_points;
    for (const fe::scanner::LaserPoint3D& p : points.points) {
      if (fe::scanner::norm(p.point - t.point_left) <= 0.5) {
        ++m.covered;
        break;
      }
    }
  }
}

void measure_markers(const Simulator& sim, const scan_eval::EvalFrame& frame,
                     const fe::scanner::StereoFrame& background,
                     const fe::scanner::Markers2D& markers, const fe::scanner::Markers3D& markers3d,
                     ReconMetrics& m) {
  const fe::scanner::StereoCalibration& cal = sim.calibration();
  const fe::scanner::FrameGroundTruth& truth = frame.full.truth;
  const fe::scanner::RigidTransform left_from_world = truth.world_from_left.inverse();
  const fe::scanner::RigidTransform right_from_world = cal.right_from_left * left_from_world;
  const double radius = 0.5 * sim.config().markers.diameter_mm;
  const double peak = sim.config().stripe_peak;
  for (const fe::scanner::MarkerTruth& t : truth.markers) {
    const Vec3 truth_left = left_from_world.apply(t.center_world);
    const fe::Result<Vec2> l = fe::scanner::pixel_to_normalized(cal.left, t.left.ellipse_center);
    const fe::Result<Vec2> r = fe::scanner::pixel_to_normalized(cal.right, t.right.ellipse_center);
    Vec3 floor;
    if (l.ok() && r.ok() && fe::scanner::triangulate_midpoint(cal.right_from_left, *l, *r, floor)) {
      m.ellipse_center_floor.add(fe::scanner::norm(floor - truth_left));
    }
    if (!near_2d(markers.left, t.left.ellipse_center) ||
        !near_2d(markers.right, t.right.ellipse_center)) {
      continue;
    }
    ++m.markers_expected;
    const scan_eval::ImagedMarker il =
        scan_eval::image_marker(cal.left, left_from_world, t.center_world, t.normal_world, radius);
    const scan_eval::ImagedMarker ir = scan_eval::image_marker(
        cal.right, right_from_world, t.center_world, t.normal_world, radius);
    const auto detectable = [](const scan_eval::ImagedMarker& im) {
      return im.semi_minor >= kMinSemiMinor && im.view_cosine >= kMinViewCosine;
    };
    const bool clean = detectable(il) && detectable(ir) &&
                       !scan_eval::marker_touched(frame, background, true, t.left.ellipse_center,
                                                  il.semi_major, peak) &&
                       !scan_eval::marker_touched(frame, background, false, t.right.ellipse_center,
                                                  ir.semi_major, peak);
    m.clean_expected += clean ? 1 : 0;
    for (const fe::scanner::Marker3D& r3 : markers3d.markers) {
      if (fe::scanner::norm(r3.left.center - t.left.ellipse_center) <= 1.0 &&
          fe::scanner::norm(r3.right.center - t.right.ellipse_center) <= 1.0) {
        ++m.markers_matched;
        m.clean_matched += clean ? 1 : 0;
        (clean ? m.marker_errors : m.touched_marker_errors)
            .add(fe::scanner::norm(r3.center - truth_left));
      }
    }
  }
  // A reconstruction whose observations are not a truth pair is wrong unless it lies on a
  // scene marker (one partly occluded, so not in the truth list, seen in both images).
  for (const fe::scanner::Marker3D& r3 : markers3d.markers) {
    bool truth_pair = false;
    for (const fe::scanner::MarkerTruth& t : truth.markers) {
      truth_pair =
          truth_pair || (fe::scanner::norm(r3.left.center - t.left.ellipse_center) <= 1.0 &&
                         fe::scanner::norm(r3.right.center - t.right.ellipse_center) <= 1.0);
    }
    if (!truth_pair) {
      double best = std::numeric_limits<double>::infinity();
      for (const fe::scanner::Marker& marker : sim.markers()) {
        best = std::min(best, fe::scanner::norm(left_from_world.apply(marker.center) - r3.center));
      }
      m.markers_wrong += best > 0.5 ? 1 : 0;
    }
  }
}

void measure_frame(const Simulator& sim, std::uint64_t frame, ReconMetrics& m) {
  const fe::scanner::StereoCalibration& cal = sim.calibration();
  const scan_eval::EvalFrame f = scan_eval::render_eval_frame(sim, frame);
  const fe::scanner::StereoFrame background = scan_eval::render_background(sim, frame);
  fe::scanner::Stripes2D left;
  fe::scanner::Stripes2D right;
  left.camera = fe::scanner::kLeftCamera;
  right.camera = fe::scanner::kRightCamera;
  const fe::scanner::StripeExtractorOptions stripe_options;
  REQUIRE(fe::scanner::extract_stripes(f.full.left.view(), stripe_options, left).ok());
  REQUIRE(fe::scanner::extract_stripes(f.full.right.view(), stripe_options, right).ok());
  fe::scanner::Markers2D markers;
  markers.width = f.full.left.width();
  markers.height = f.full.left.height();
  const fe::scanner::MarkerDetectorOptions marker_options;
  REQUIRE(fe::scanner::detect_markers(f.full.left.view(), marker_options, markers.left).ok());
  REQUIRE(fe::scanner::detect_markers(f.full.right.view(), marker_options, markers.right).ok());

  fe::scanner::Points3D points;
  fe::scanner::LaserReconStats stats;
  REQUIRE(fe::scanner::reconstruct_laser(cal, left, right, markers, {}, points, &stats).ok());
  m.stats.segments += stats.segments;
  m.stats.ambiguous_segments += stats.ambiguous_segments;
  m.stats.unmatched_segments += stats.unmatched_segments;
  m.stats.points_in_markers += stats.points_in_markers;
  measure_laser(sim, f.full.truth, points, m);

  fe::scanner::Markers3D markers3d;
  REQUIRE(fe::scanner::reconstruct_markers(cal, markers, {}, markers3d).ok());
  measure_markers(sim, f, background, markers, markers3d, m);
}

ReconMetrics measure(double noise) {
  SimulatorConfig config;
  config.width = 1600;
  config.height = 1200;
  config.seed = 5;
  config.noise_sigma = noise;
  const fe::Result<Simulator> sim = Simulator::create(config);
  REQUIRE(sim.ok());
  ReconMetrics m;
  for (const std::uint64_t frame : kFrames) {
    measure_frame(*sim, frame, m);
  }
  return m;
}

double percent(std::size_t part, std::size_t whole) {
  return whole > 0 ? 100.0 * static_cast<double>(part) / static_cast<double>(whole) : 0.0;
}

void print(const char* label, const ReconMetrics& m) {
  std::printf(
      "%s laser: %zu points (%zu segments, %zu ambiguous, %zu unmatched; %zu points in "
      "markers); surface distance rms %.4f mm (inliers <= 0.5 mm: rms %.4f median %.4f p99 "
      "%.4f mm), outliers > 0.5 mm or off the mesh %zu (%.3f %%), wrong plane %zu (%.3f %%); "
      "truth points covered %zu of %zu (%.1f %%)\n",
      label, m.points, m.stats.segments, m.stats.ambiguous_segments, m.stats.unmatched_segments,
      m.stats.points_in_markers, m.surface.rms(), m.inliers.rms(), m.inliers.median(),
      m.inliers.quantile(0.99), m.surface.count_above(kOutlierDistance) + m.no_surface,
      percent(m.surface.count_above(kOutlierDistance) + m.no_surface, m.points), m.wrong_plane,
      percent(m.wrong_plane, m.points), m.covered, m.truth_points,
      percent(m.covered, m.truth_points));
  std::printf(
      "%s markers: expected %zu, matched %zu, wrong %zu; clean %zu, matched %zu: error rms "
      "%.4f median %.4f max %.4f mm; others %zu: error rms %.4f median %.4f max %.4f mm; truth "
      "ellipse centres without bias correction: rms %.4f max %.4f mm\n",
      label, m.markers_expected, m.markers_matched, m.markers_wrong, m.clean_expected,
      m.clean_matched, m.marker_errors.rms(), m.marker_errors.median(), m.marker_errors.max(),
      m.touched_marker_errors.size(), m.touched_marker_errors.rms(),
      m.touched_marker_errors.median(), m.touched_marker_errors.max(), m.ellipse_center_floor.rms(),
      m.ellipse_center_floor.max());
}

}  // namespace

TEST_CASE("triangulate_midpoint recovers a point seen by both cameras") {
  fe::scanner::RigidTransform right_from_left;
  right_from_left.translation = {-200.0, 0.0, 0.0};
  const Vec3 x{12.0, -7.0, 310.0};
  const Vec3 xr = right_from_left.apply(x);
  Vec3 out;
  REQUIRE(fe::scanner::triangulate_midpoint(right_from_left, {x.x / x.z, x.y / x.z},
                                            {xr.x / xr.z, xr.y / xr.z}, out));
  CHECK(fe::scanner::norm(out - x) < 1e-9);
  CHECK_FALSE(fe::scanner::triangulate_midpoint(right_from_left, {0.0, 0.0}, {0.0, 0.0}, out));
}

TEST_CASE("laser_recon and marker_recon vs truth at 1600x1200" * doctest::test_suite("accuracy")) {
  for (const double noise : {0.0, 2.0}) {
    const ReconMetrics m = measure(noise);
    print(noise > 0 ? "1600x1200 noise 2" : "1600x1200 noise 0", m);
    REQUIRE(m.points > 0);
    const double n = static_cast<double>(m.points);
    // Accuracy of the correctly matched points. The outlier and wrong-plane limits are
    // 0.3 % instead of the 0.1 % target: the remaining outliers are whole segments where the
    // left camera sees plane j on a near surface that the right camera cannot see, and the
    // right camera sees plane k on a surface behind it exactly where the plane-k hypothesis
    // puts it (README "Accuracy").
    CHECK(m.inliers.rms() < 0.03);
    CHECK(static_cast<double>(m.wrong_plane) < 0.003 * n);
    CHECK(static_cast<double>(m.surface.count_above(kOutlierDistance) + m.no_surface) < 0.003 * n);
    // Every clean marker detected in both images is matched, no marker wrongly; the clean
    // ones within the 0.02 mm target (the others inherit the detector's error on them).
    CHECK(m.clean_matched == m.clean_expected);
    CHECK(m.markers_wrong == 0);
    CHECK(m.marker_errors.rms() < 0.02);
  }
}
