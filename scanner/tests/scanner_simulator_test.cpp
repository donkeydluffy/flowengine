// Simulator acceptance (P1): rendered stripes and markers agree with the ground truth, the
// ground truth agrees with the calibration, and rendering is deterministic.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <vector>

#include "doctest/doctest.h"
#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/image.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/simulator.h"

namespace {

using fe::scanner::GrayImage;
using fe::scanner::Simulator;
using fe::scanner::SimulatorConfig;
using fe::scanner::Vec2;
using fe::scanner::Vec3;

constexpr double kPi = 3.14159265358979323846;
// Frames spread over one orbit (20 s at 120 fps).
constexpr std::uint64_t kFrames[] = {0, 400, 800, 1200, 1600, 2000};

SimulatorConfig test_config() {
  SimulatorConfig config;
  config.width = 640;
  config.height = 480;
  config.seed = 3;
  return config;
}

struct ErrorStats {
  double max = 0;
  double sum2 = 0;
  std::size_t n = 0;

  void add(double e) {
    max = std::max(max, std::abs(e));
    sum2 += e * e;
    ++n;
  }
  double rms() const { return n > 0 ? std::sqrt(sum2 / static_cast<double>(n)) : 0.0; }
};

// 0 outside the image.
double pixel(const GrayImage& image, int x, int y) {
  if (x < 0 || y < 0 || x >= image.width() || y >= image.height()) {
    return 0.0;
  }
  return image.at(x, y);
}

// Offset along the stripe normal of the intensity-weighted centroid of the pixels within
// 4 sigma across the stripe at `p0`, tapered along it by a Gaussian of 1 px (cut at 3 px):
// a hard window along the stripe alone biases the estimate by up to ~0.09 px from pixels
// entering and leaving it (background `bg` subtracted when given).
double stripe_offset(const GrayImage& image, const GrayImage* bg, Vec2 p0, Vec2 tangent,
                     double sigma) {
  const Vec2 normal{-tangent.y, tangent.x};
  const double half_across = 4.0 * sigma;
  const double half_along = 3.0;
  const auto radius = static_cast<int>(std::ceil(half_across + half_along)) + 1;
  const auto cx = static_cast<int>(std::lround(p0.x));
  const auto cy = static_cast<int>(std::lround(p0.y));
  double sw = 0;
  double swd = 0;
  for (int y = cy - radius; y <= cy + radius; ++y) {
    for (int x = cx - radius; x <= cx + radius; ++x) {
      const Vec2 r = Vec2{static_cast<double>(x), static_cast<double>(y)} - p0;
      const double d = fe::scanner::dot(r, normal);
      const double along = fe::scanner::dot(r, tangent);
      if (std::abs(d) > half_across || std::abs(along) > half_along) {
        continue;
      }
      const double w = (pixel(image, x, y) - (bg != nullptr ? pixel(*bg, x, y) : 0.0)) *
                       std::exp(-0.5 * along * along);
      sw += w;
      swd += w * d;
    }
  }
  return sw > 0 ? swd / sw : 1e9;
}

// Centroid of the marker coverage (image minus background, over marker level minus
// background) in a window of `radius` px around `p0`.
Vec2 marker_centroid(const GrayImage& image, const GrayImage& bg, Vec2 p0, int radius,
                     double level) {
  const auto cx = static_cast<int>(std::lround(p0.x));
  const auto cy = static_cast<int>(std::lround(p0.y));
  double sw = 0;
  Vec2 s;
  for (int y = cy - radius; y <= cy + radius; ++y) {
    for (int x = cx - radius; x <= cx + radius; ++x) {
      if (x < 0 || y < 0 || x >= image.width() || y >= image.height()) {
        continue;
      }
      const double b = pixel(bg, x, y);
      const double w = (pixel(image, x, y) - b) / (level - b);
      sw += w;
      s = s + (Vec2{static_cast<double>(x), static_cast<double>(y)} * w);
    }
  }
  return s / sw;
}

// Area centroid of the exactly projected (distorted) outline of a disc.
Vec2 exact_outline_centroid(const fe::scanner::CameraIntrinsics& camera, Vec3 center, Vec3 normal,
                            double radius) {
  const Vec3 u = fe::scanner::normalized(
      fe::scanner::cross(normal, std::abs(normal.x) < 0.9 ? Vec3{1, 0, 0} : Vec3{0, 1, 0}));
  const Vec3 v = fe::scanner::cross(normal, u);
  constexpr int kPoints = 3600;
  std::vector<Vec2> poly;
  for (int k = 0; k < kPoints; ++k) {
    const double phi = 2.0 * kPi * k / kPoints;
    const std::optional<Vec2> p = fe::scanner::project(
        camera, center + (u * (radius * std::cos(phi))) + (v * (radius * std::sin(phi))));
    poly.push_back(p.value_or(Vec2{}));
  }
  double area = 0;
  Vec2 c;
  for (std::size_t i = 0; i < poly.size(); ++i) {
    const Vec2 a = poly[i] - poly[0];
    const Vec2 b = poly[(i + 1) % poly.size()] - poly[0];
    const double cr = fe::scanner::cross(a, b);
    area += cr;
    c = c + ((a + b) * cr);
  }
  return poly[0] + (c / (3.0 * area));
}

}  // namespace

TEST_CASE("(a) ground-truth laser points lie on the rendered stripes") {
  const fe::Result<Simulator> sim = Simulator::create(test_config());
  REQUIRE(sim.ok());
  const double sigma = sim->config().stripe_sigma_px;
  ErrorStats clean;
  ErrorStats noisy;
  for (const std::uint64_t frame : kFrames) {
    for (std::uint32_t plane = 0; plane < sim->calibration().laser_planes.size(); ++plane) {
      // One plane at a time, nothing else: crossings and markers would bias the centroid.
      fe::scanner::RenderOptions only_stripe;
      only_stripe.background = false;
      only_stripe.markers = false;
      only_stripe.noise = false;
      only_stripe.planes = {plane};
      fe::scanner::StereoFrame f;
      REQUIRE(sim->render(frame, f, only_stripe).ok());
      for (const fe::scanner::LaserPointTruth& p : f.truth.laser_points) {
        CHECK(p.plane == plane);
        const double el = stripe_offset(f.left, nullptr, p.pixel_left, p.tangent_left, sigma);
        const double er = stripe_offset(f.right, nullptr, p.pixel_right, p.tangent_right, sigma);
        clean.add(el);
        clean.add(er);
      }
      if (frame > 800) {
        continue;
      }
      // With background and noise: subtract the noise-free background image.
      fe::scanner::RenderOptions with_noise;
      with_noise.markers = false;
      with_noise.planes = {plane};
      fe::scanner::RenderOptions background_only;
      background_only.markers = false;
      background_only.laser = false;
      background_only.noise = false;
      fe::scanner::StereoFrame n;
      fe::scanner::StereoFrame b;
      REQUIRE(sim->render(frame, n, with_noise).ok());
      REQUIRE(sim->render(frame, b, background_only).ok());
      for (const fe::scanner::LaserPointTruth& p : n.truth.laser_points) {
        noisy.add(stripe_offset(n.left, &b.left, p.pixel_left, p.tangent_left, sigma));
        noisy.add(stripe_offset(n.right, &b.right, p.pixel_right, p.tangent_right, sigma));
      }
    }
  }
  MESSAGE("stripe centroid vs truth, noise off: " << clean.n << " points, max " << clean.max
                                                  << " px, rms " << clean.rms());
  MESSAGE("stripe centroid vs truth, noise sigma "
          << sim->config().noise_sigma << " DN: " << noisy.n << " points, max " << noisy.max
          << " px, rms " << noisy.rms());
  CHECK(clean.n > 500);
  CHECK(clean.max < 0.1);
  CHECK(noisy.n > 200);
  CHECK(noisy.max < 0.2);
  CHECK(noisy.rms() < 0.05);
}

TEST_CASE("(b) visible markers' intensity centroids match the truth ellipse centres") {
  const fe::Result<Simulator> sim = Simulator::create(test_config());
  REQUIRE(sim.ok());
  const fe::scanner::StereoCalibration& cal = sim->calibration();
  const double radius_mm = 0.5 * sim->config().markers.diameter_mm;
  ErrorStats centroid;
  ErrorStats outline;
  ErrorStats perspective;
  std::size_t skipped = 0;
  for (const std::uint64_t frame : kFrames) {
    fe::scanner::RenderOptions markers_only;
    markers_only.laser = false;
    markers_only.noise = false;
    fe::scanner::RenderOptions background_only = markers_only;
    background_only.markers = false;
    fe::scanner::StereoFrame f;
    fe::scanner::StereoFrame b;
    REQUIRE(sim->render(frame, f, markers_only).ok());
    REQUIRE(sim->render(frame, b, background_only).ok());
    CHECK(f.truth.markers.size() >= 3);
    const fe::scanner::RigidTransform left_from_world = f.truth.world_from_left.inverse();
    for (const fe::scanner::MarkerTruth& m : f.truth.markers) {
      const Vec3 c_left = left_from_world.apply(m.center_world);
      const Vec3 n_left = left_from_world.apply_direction(m.normal_world);
      const Vec3 c_right = cal.right_from_left.apply(c_left);
      const Vec3 n_right = cal.right_from_left.apply_direction(n_left);
      const auto window = [&](double depth) {
        return static_cast<int>(std::ceil(cal.left.fx * radius_mm / depth)) + 4;
      };
      // Skip a marker another one (visible or not) projects next to in either image: the
      // window would include both.
      bool crowded = false;
      for (const fe::scanner::Marker& other : sim->markers()) {
        if (other.id == m.id) {
          continue;
        }
        const Vec3 o_left = left_from_world.apply(other.center);
        const std::optional<Vec2> ol = fe::scanner::project(cal.left, o_left);
        const std::optional<Vec2> orr =
            fe::scanner::project(cal.right, cal.right_from_left.apply(o_left));
        crowded =
            crowded ||
            (ol && fe::scanner::norm(*ol - m.left.ellipse_center) < 2.0 * window(c_left.z)) ||
            (orr && fe::scanner::norm(*orr - m.right.ellipse_center) < 2.0 * window(c_right.z));
      }
      if (crowded) {
        ++skipped;
        continue;
      }
      const Vec2 l = marker_centroid(f.left, b.left, m.left.ellipse_center, window(c_left.z),
                                     sim->config().marker_level);
      const Vec2 r = marker_centroid(f.right, b.right, m.right.ellipse_center, window(c_right.z),
                                     sim->config().marker_level);
      centroid.add(fe::scanner::norm(l - m.left.ellipse_center));
      centroid.add(fe::scanner::norm(r - m.right.ellipse_center));
      // How far the local-affine ellipse model is from the exactly distorted outline.
      outline.add(fe::scanner::norm(exact_outline_centroid(cal.left, c_left, n_left, radius_mm) -
                                    m.left.ellipse_center));
      outline.add(fe::scanner::norm(exact_outline_centroid(cal.right, c_right, n_right, radius_mm) -
                                    m.right.ellipse_center));
      perspective.add(fe::scanner::norm(m.left.ellipse_center - m.left.projected_center));
    }
  }
  MESSAGE("marker centroid vs truth ellipse centre (noise off): "
          << centroid.n << " observations, max " << centroid.max << " px, rms " << centroid.rms()
          << " (" << skipped << " crowded skipped)");
  MESSAGE("affine ellipse model vs exact distorted outline centroid: max " << outline.max << " px");
  MESSAGE("ellipse centre vs projected 3D centre (perspective bias): max " << perspective.max
                                                                           << " px");
  CHECK(centroid.n > 20);
  CHECK(centroid.max < 0.05);
  CHECK(outline.max < 0.01);
}

TEST_CASE("a marker facing the camera far outside its field of view is not drawn") {
  // Loop frames 170, 171, 192 and 193: a strip marker facing the left camera lies ~89 degrees
  // off its axis. It used to become an ellipse covering the whole left image.
  // Fraction of the pixels at or above the detector's marker threshold (128):
  const auto lit_fraction = [](const GrayImage& image) {
    const auto lit = std::count_if(image.pixels().begin(), image.pixels().end(),
                                   [](std::uint8_t v) { return v >= 128; });
    return static_cast<double>(lit) / static_cast<double>(image.pixels().size());
  };
  SimulatorConfig config;
  config.width = 640;
  config.height = 480;
  config.scene = fe::scanner::ScenePreset::Strip;
  config.trajectory.kind = fe::scanner::TrajectoryKind::Loop;
  config.fps = 15;
  config.markers.min_spacing_mm = 40;
  const fe::Result<Simulator> sim = Simulator::create(config);
  REQUIRE(sim.ok());
  fe::scanner::RenderOptions markers_only;
  markers_only.background = false;
  markers_only.laser = false;
  markers_only.noise = false;
  for (const std::uint64_t frame : {170, 171, 192, 193}) {
    const fe::scanner::RigidTransform left_from_world = sim->rig_pose(frame).inverse();
    double max_off_axis = 0;
    for (const fe::scanner::Marker& m : sim->markers()) {
      const Vec3 c = left_from_world.apply(m.center);
      const Vec3 n = left_from_world.apply_direction(m.normal);
      if (c.z > 0 && -fe::scanner::dot(n, c) > 0.1 * fe::scanner::norm(c)) {
        max_off_axis = std::max(max_off_axis, std::atan2(std::hypot(c.x, c.y), c.z));
      }
    }
    CHECK(max_off_axis > 89.0 * kPi / 180.0);  // the case is still exercised
    fe::scanner::StereoFrame f;
    REQUIRE(sim->render(frame, f, markers_only).ok());
    CHECK(f.truth.markers.size() >= 10);
    CHECK(lit_fraction(f.left) < 0.05);
    CHECK(lit_fraction(f.right) < 0.05);
  }
  // The right camera: the strip scene on the default orbit, frame 0, used to be covered whole.
  SimulatorConfig orbit_config;
  orbit_config.width = 640;
  orbit_config.height = 480;
  orbit_config.scene = fe::scanner::ScenePreset::Strip;
  const fe::Result<Simulator> orbit = Simulator::create(orbit_config);
  REQUIRE(orbit.ok());
  fe::scanner::StereoFrame f;
  REQUIRE(orbit->render(0, f, markers_only).ok());
  CHECK(lit_fraction(f.left) < 0.05);
  CHECK(lit_fraction(f.right) < 0.05);
}

TEST_CASE("(c) truth 3D points project to the truth 2D points through the calibration") {
  const fe::Result<Simulator> sim = Simulator::create(test_config());
  REQUIRE(sim.ok());
  const fe::scanner::StereoCalibration& cal = sim->calibration();
  REQUIRE(cal.laser_planes.size() == 7);
  std::size_t points = 0;
  std::size_t markers = 0;
  std::vector<bool> planes_seen(cal.laser_planes.size(), false);
  for (const std::uint64_t frame : kFrames) {
    fe::scanner::RenderOptions no_background;
    no_background.background = false;
    fe::scanner::StereoFrame f;
    REQUIRE(sim->render(frame, f, no_background).ok());
    for (const fe::scanner::LaserPointTruth& p : f.truth.laser_points) {
      const std::optional<Vec2> l = fe::scanner::project(cal.left, p.point_left);
      const std::optional<Vec2> r =
          fe::scanner::project(cal.right, cal.right_from_left.apply(p.point_left));
      REQUIRE(l.has_value());
      REQUIRE(r.has_value());
      CHECK(fe::scanner::norm(*l - p.pixel_left) < 1e-6);
      CHECK(fe::scanner::norm(*r - p.pixel_right) < 1e-6);
      REQUIRE(p.plane < cal.laser_planes.size());
      CHECK(std::abs(cal.laser_planes[p.plane].signed_distance(p.point_left)) < 1e-6);
      CHECK(std::abs(fe::scanner::norm(p.tangent_left) - 1.0) < 1e-12);
      planes_seen[p.plane] = true;
      ++points;
    }
    const fe::scanner::RigidTransform left_from_world = f.truth.world_from_left.inverse();
    for (const fe::scanner::MarkerTruth& m : f.truth.markers) {
      const Vec3 c = left_from_world.apply(m.center_world);
      const std::optional<Vec2> l = fe::scanner::project(cal.left, c);
      const std::optional<Vec2> r = fe::scanner::project(cal.right, cal.right_from_left.apply(c));
      REQUIRE(l.has_value());
      REQUIRE(r.has_value());
      CHECK(fe::scanner::norm(*l - m.left.projected_center) < 1e-6);
      CHECK(fe::scanner::norm(*r - m.right.projected_center) < 1e-6);
      ++markers;
    }
    CHECK(f.truth.time_s == doctest::Approx(static_cast<double>(frame) / 120.0));
  }
  MESSAGE(points << " laser truth points and " << markers << " marker observations checked");
  CHECK(points > 500);
  CHECK(markers > 20);
  CHECK(std::count(planes_seen.begin(), planes_seen.end(), true) == 7);
}

TEST_CASE("(d) the same seed renders identical bytes, another seed different ones") {
  SimulatorConfig config = test_config();
  config.width = 320;
  config.height = 240;
  config.seed = 7;
  const fe::Result<Simulator> a = Simulator::create(config);
  const fe::Result<Simulator> b = Simulator::create(config);
  config.seed = 8;
  const fe::Result<Simulator> c = Simulator::create(config);
  REQUIRE(a.ok());
  REQUIRE(b.ok());
  REQUIRE(c.ok());
  fe::scanner::StereoFrame fa;
  fe::scanner::StereoFrame fa2;
  fe::scanner::StereoFrame fb;
  fe::scanner::StereoFrame fc;
  REQUIRE(a->render(5, fa).ok());
  REQUIRE(a->render(5, fa2).ok());
  REQUIRE(b->render(5, fb).ok());
  REQUIRE(c->render(5, fc).ok());
  CHECK(fa.left.pixels() == fa2.left.pixels());
  CHECK(fa.left.pixels() == fb.left.pixels());
  CHECK(fa.right.pixels() == fb.right.pixels());
  CHECK(fe::scanner::encode_ground_truth(fa.truth) == fe::scanner::encode_ground_truth(fb.truth));
  CHECK(fa.left.pixels() != fc.left.pixels());
  CHECK(fa.right.pixels() != fc.right.pixels());
  // Left and right noise are independent.
  CHECK(fa.left.pixels() != fa.right.pixels());
  // Same seed, other frame: different noise.
  fe::scanner::StereoFrame other;
  REQUIRE(a->render(6, other).ok());
  CHECK(other.left.pixels() != fa.left.pixels());
}

TEST_CASE("rig geometry, trajectory and configuration checks") {
  const fe::Result<Simulator> sim = Simulator::create(test_config());
  REQUIRE(sim.ok());
  const fe::scanner::StereoCalibration& cal = sim->calibration();
  // Baseline 200 mm; the optical axes converge at 300 mm in front of the rig centre.
  CHECK(fe::scanner::norm(cal.right_from_left.inverse().translation) == doctest::Approx(200));
  const Vec3 meet_left{0, 0, std::sqrt((300.0 * 300.0) + (100.0 * 100.0))};
  const Vec3 in_right = cal.right_from_left.apply(meet_left);
  CHECK(std::abs(in_right.x) < 1e-9);
  CHECK(std::abs(in_right.y) < 1e-9);
  // The rig keeps the working distance to the look-at point and moves smoothly.
  for (std::uint64_t frame = 0; frame < 2400; frame += 97) {
    const fe::scanner::RigidTransform p0 = sim->rig_pose(frame);
    const fe::scanner::RigidTransform p1 = sim->rig_pose(frame + 1);
    CHECK(fe::scanner::norm(p1.translation - p0.translation) < 2.0);  // mm per frame
    CHECK(fe::scanner::norm(
              fe::scanner::so3_log(fe::scanner::transpose(p0.rotation) * p1.rotation)) < 0.01);
  }
  SimulatorConfig bad = test_config();
  bad.width = 8;
  CHECK(Simulator::create(bad).status().code() == fe::StatusCode::InvalidArgument);
  bad = test_config();
  bad.laser_planes = 0;
  CHECK_FALSE(Simulator::create(bad).ok());
  bad = test_config();
  bad.fps = 0;
  CHECK_FALSE(Simulator::create(bad).ok());
  bad = test_config();
  bad.ply_path = "missing.ply";
  CHECK(Simulator::create(bad).status().code() == fe::StatusCode::Unavailable);
}
