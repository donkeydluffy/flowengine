// Accuracy evaluation of the P2 recognition and reconstruction functions against the
// simulator's ground truth, shared by the scanner tests (header-only, test code).
#pragma once

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/image.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/random.h"
#include "flowengine_scanner/scene.h"
#include "flowengine_scanner/simulator.h"

namespace scan_eval {

using fe::scanner::Ellipse2D;
using fe::scanner::FrameGroundTruth;
using fe::scanner::GrayImage;
using fe::scanner::Vec2;
using fe::scanner::Vec3;

constexpr double kPi = 3.14159265358979323846;

// Sorted copy statistics.
struct Distribution {
  std::vector<double> values;

  void add(double v) { values.push_back(v); }
  std::size_t size() const { return values.size(); }
  double quantile(double q) const {
    if (values.empty()) {
      return 0.0;
    }
    std::vector<double> v = values;
    std::sort(v.begin(), v.end());
    const auto i = static_cast<std::size_t>(std::floor(q * static_cast<double>(v.size() - 1)));
    return v[i];
  }
  double median() const { return quantile(0.5); }
  double max() const {
    return values.empty() ? 0.0 : *std::max_element(values.begin(), values.end());
  }
  double rms() const {
    if (values.empty()) {
      return 0.0;
    }
    double s = 0;
    for (const double v : values) {
      s += v * v;
    }
    return std::sqrt(s / static_cast<double>(values.size()));
  }
  std::size_t count_above(double limit) const {
    return static_cast<std::size_t>(
        std::count_if(values.begin(), values.end(), [&](double v) { return v > limit; }));
  }
};

// The images of one frame: the full render, and the laser and the markers rendered alone
// (no background, no noise) for the exclusion zones and the precision check.
struct EvalFrame {
  fe::scanner::StereoFrame full;
  fe::scanner::StereoFrame laser_only;
  fe::scanner::StereoFrame markers_only;
};

inline EvalFrame render_eval_frame(const fe::scanner::Simulator& sim, std::uint64_t frame) {
  EvalFrame f;
  fe::scanner::RenderOptions laser;
  laser.background = false;
  laser.markers = false;
  laser.noise = false;
  fe::scanner::RenderOptions markers;
  markers.background = false;
  markers.laser = false;
  markers.noise = false;
  if (!sim.render(frame, f.full).ok() || !sim.render(frame, f.laser_only, laser).ok() ||
      !sim.render(frame, f.markers_only, markers).ok()) {
    std::fprintf(stderr, "render of frame %llu failed\n", static_cast<unsigned long long>(frame));
  }
  return f;
}

inline double sample(const GrayImage& image, Vec2 p) {
  const double x = std::clamp(p.x, 0.0, image.width() - 1.0);
  const double y = std::clamp(p.y, 0.0, image.height() - 1.0);
  const int x0 = std::min(static_cast<int>(x), image.width() - 2);
  const int y0 = std::min(static_cast<int>(y), image.height() - 2);
  const double fx = x - x0;
  const double fy = y - y0;
  const double top = (image.at(x0, y0) * (1 - fx)) + (image.at(x0 + 1, y0) * fx);
  const double bottom = (image.at(x0, y0 + 1) * (1 - fx)) + (image.at(x0 + 1, y0 + 1) * fx);
  return (top * (1 - fy)) + (bottom * fy);
}

// Any marker pixel (coverage above ~8 %) within `radius` px of p.
inline bool near_marker(const GrayImage& markers_only, Vec2 p, int radius) {
  const auto cx = static_cast<int>(std::lround(p.x));
  const auto cy = static_cast<int>(std::lround(p.y));
  for (int y = cy - radius; y <= cy + radius; ++y) {
    for (int x = cx - radius; x <= cx + radius; ++x) {
      if (x >= 0 && y >= 0 && x < markers_only.width() && y < markers_only.height() &&
          markers_only.at(x, y) > 20) {
        return true;
      }
    }
  }
  return false;
}

// Another stripe within `radius` px: a circle of that radius around p crosses more than two
// bright runs of the laser-only image (a single straight stripe crosses it twice).
inline bool near_crossing(const GrayImage& laser_only, Vec2 p, double radius, double level) {
  constexpr int kSamples = 180;
  std::vector<bool> bright(kSamples);
  for (int i = 0; i < kSamples; ++i) {
    const double a = 2.0 * kPi * i / kSamples;
    bright[static_cast<std::size_t>(i)] =
        sample(laser_only, {p.x + (radius * std::cos(a)), p.y + (radius * std::sin(a))}) >= level;
  }
  int runs = 0;
  bool all = true;
  for (std::size_t i = 0; i < bright.size(); ++i) {
    const bool previous = bright[(i + bright.size() - 1) % bright.size()];
    runs += (bright[i] && !previous) ? 1 : 0;
    all = all && bright[i];
  }
  return all || runs > 2;
}

// Stripe extraction against the truth laser points of one camera.
struct StripeMetrics {
  std::size_t truth = 0;
  // Truth points away from markers and stripe crossings (the extractor drops those by
  // design), and how many of them / of all have an extracted centre within the limit.
  std::size_t evaluated = 0;
  std::size_t hits_evaluated = 0;
  std::size_t hits_all = 0;
  // Perpendicular errors of evaluated truth points that have an extracted centre within
  // 1 px across and 0.75 px along the stripe.
  Distribution errors;
  // The same for truth points within 7 px of another stripe (not evaluated).
  Distribution crossing_errors;
  // Extracted points, and those with no stripe under them in the laser-only image.
  std::size_t extracted = 0;
  std::size_t off_stripe = 0;

  double recall_evaluated() const {
    return evaluated > 0 ? static_cast<double>(hits_evaluated) / static_cast<double>(evaluated)
                         : 0.0;
  }
  double recall_all() const {
    return truth > 0 ? static_cast<double>(hits_all) / static_cast<double>(truth) : 0.0;
  }
  double off_stripe_fraction() const {
    return extracted > 0 ? static_cast<double>(off_stripe) / static_cast<double>(extracted) : 0.0;
  }
};

inline void add_stripe_metrics(const fe::scanner::Stripes2D& stripes, const FrameGroundTruth& truth,
                               const EvalFrame& frame, double stripe_peak, double hit_limit,
                               StripeMetrics& m) {
  const bool left = stripes.camera == fe::scanner::kLeftCamera;
  const GrayImage& laser = left ? frame.laser_only.left : frame.laser_only.right;
  const GrayImage& markers = left ? frame.markers_only.left : frame.markers_only.right;
  for (const fe::scanner::LaserPointTruth& t : truth.laser_points) {
    const Vec2 q = left ? t.pixel_left : t.pixel_right;
    const Vec2 tangent = left ? t.tangent_left : t.tangent_right;
    const Vec2 normal{-tangent.y, tangent.x};
    double best = std::numeric_limits<double>::infinity();
    for (const fe::scanner::StripePoint& p : stripes.points) {
      const Vec2 d = p.center - q;
      if (std::abs(fe::scanner::dot(d, tangent)) <= 0.75) {
        best = std::min(best, std::abs(fe::scanner::dot(d, normal)));
      }
    }
    ++m.truth;
    const bool hit = best <= hit_limit;
    m.hits_all += hit ? 1 : 0;
    if (near_marker(markers, q, 6)) {
      continue;
    }
    if (near_crossing(laser, q, 7.0, 0.5 * stripe_peak)) {
      if (best <= 1.0) {
        m.crossing_errors.add(best);
      }
      continue;
    }
    ++m.evaluated;
    m.hits_evaluated += hit ? 1 : 0;
    if (best <= 1.0) {
      m.errors.add(best);
    }
  }
  for (const fe::scanner::StripePoint& p : stripes.points) {
    ++m.extracted;
    if (sample(laser, p.center) < 0.5 * stripe_peak) {
      ++m.off_stripe;
    }
  }
}

inline void print_stripe_metrics(const char* label, const StripeMetrics& m) {
  std::printf(
      "%s: truth %zu, evaluated %zu, recall(<=0.3px) evaluated %.4f all %.4f, error median "
      "%.4f p95 %.4f max %.4f px; near crossings: %zu matched, p95 %.4f max %.4f px; extracted "
      "%zu, "
      "off-stripe %zu (%.4f)\n",
      label, m.truth, m.evaluated, m.recall_evaluated(), m.recall_all(), m.errors.median(),
      m.errors.quantile(0.95), m.errors.max(), m.crossing_errors.size(),
      m.crossing_errors.quantile(0.95), m.crossing_errors.max(), m.extracted, m.off_stripe,
      m.off_stripe_fraction());
}

// Marker detection against the truth ellipse centres of one camera.
struct MarkerMetrics {
  // Truth markers (fully visible, view cosine >= 0.1), and those the detector is expected to
  // find: semi-minor axis (estimated from the marker's distance and tilt) of at least
  // min_semi_minor px and view cosine of at least min_view_cosine.
  std::size_t truth = 0;
  std::size_t detectable = 0;
  std::size_t found_detectable = 0;
  std::size_t found_oblique = 0;
  // Detectable markers whose rim is touched (within kRimClearance px) by a stripe or by a
  // step of the surface's shading (a silhouette or a crease of the part), how many of them are
  // found, and the centre errors of the matched clean and touched ones.
  std::size_t clean = 0;
  std::size_t found_clean = 0;
  std::size_t touched = 0;
  std::size_t found_touched = 0;
  std::size_t touched_by_stripe = 0;
  std::size_t touched_by_edge = 0;
  Distribution errors;
  Distribution touched_errors;
  // Detections, and those not on any scene marker (fully visible or not).
  std::size_t detections = 0;
  std::size_t false_detections = 0;
};

// A stripe or a shading step closer than this to a marker's rim (px) touches the marker.
constexpr int kRimClearance = 3;
// A shading step: neighbouring background pixels differing by more than this (DN).
constexpr int kShadingStep = 4;

// Estimated image of a marker of radius `radius` mm seen by a camera.
struct ImagedMarker {
  Vec2 center;
  double semi_major = 0;
  double semi_minor = 0;
  double view_cosine = 0;
  bool in_front = false;
};

inline ImagedMarker image_marker(const fe::scanner::CameraIntrinsics& camera,
                                 const fe::scanner::RigidTransform& camera_from_world,
                                 Vec3 center_world, Vec3 normal_world, double radius) {
  ImagedMarker m;
  const Vec3 c = camera_from_world.apply(center_world);
  const Vec3 n = camera_from_world.apply_direction(normal_world);
  if (!(c.z > 0)) {
    return m;
  }
  const std::optional<Vec2> pixel = fe::scanner::project(camera, c);
  if (!pixel) {
    return m;
  }
  m.in_front = true;
  m.center = *pixel;
  m.view_cosine = std::abs(fe::scanner::dot(n, c)) / fe::scanner::norm(c);
  m.semi_major = camera.fx * radius / fe::scanner::norm(c);
  m.semi_minor = m.semi_major * m.view_cosine;
  return m;
}

// The pixels around the marker imaged at `center` that lie within kRimClearance px of it
// (markers-only level >= 128 at most kRimClearance px away, below 20 itself).
inline std::vector<std::pair<int, int>> rim_ring(const GrayImage& markers_only, Vec2 center,
                                                 double semi_major) {
  const int reach = static_cast<int>(std::ceil(semi_major)) + kRimClearance + 2;
  const auto cx = static_cast<int>(std::lround(center.x));
  const auto cy = static_cast<int>(std::lround(center.y));
  const auto marker_at = [&](int x, int y) {
    return x >= 0 && y >= 0 && x < markers_only.width() && y < markers_only.height() &&
           std::abs(x - cx) <= reach - kRimClearance && std::abs(y - cy) <= reach - kRimClearance &&
           markers_only.at(x, y) >= 128;
  };
  std::vector<std::pair<int, int>> ring;
  for (int y = cy - reach; y <= cy + reach; ++y) {
    for (int x = cx - reach; x <= cx + reach; ++x) {
      if (x < 1 || y < 1 || x >= markers_only.width() - 1 || y >= markers_only.height() - 1 ||
          markers_only.at(x, y) >= 20) {
        continue;
      }
      bool near = false;
      for (int dy = -kRimClearance; dy <= kRimClearance && !near; ++dy) {
        for (int dx = -kRimClearance; dx <= kRimClearance && !near; ++dx) {
          near = marker_at(x + dx, y + dy);
        }
      }
      if (near) {
        ring.emplace_back(x, y);
      }
    }
  }
  return ring;
}

// A stripe core (laser-only level >= half the peak) on the ring, or under the marker.
inline bool touched_by_stripe(const GrayImage& laser_only, const GrayImage& markers_only,
                              const std::vector<std::pair<int, int>>& ring, Vec2 center,
                              double semi_major, double stripe_peak) {
  for (const auto& [x, y] : ring) {
    if (laser_only.at(x, y) >= 0.5 * stripe_peak) {
      return true;
    }
  }
  const auto r = static_cast<int>(std::ceil(semi_major));
  const auto cx = static_cast<int>(std::lround(center.x));
  const auto cy = static_cast<int>(std::lround(center.y));
  for (int y = std::max(0, cy - r); y <= std::min(laser_only.height() - 1, cy + r); ++y) {
    for (int x = std::max(0, cx - r); x <= std::min(laser_only.width() - 1, cx + r); ++x) {
      if (markers_only.at(x, y) >= 128 && laser_only.at(x, y) >= 0.5 * stripe_peak) {
        return true;
      }
    }
  }
  return false;
}

// A shading step on the ring: a pixel whose background differs from a 4-neighbour by more
// than kShadingStep (smooth shading changes by far less per pixel).
inline bool touched_by_edge(const GrayImage& background_only,
                            const std::vector<std::pair<int, int>>& ring) {
  for (const auto& [x, y] : ring) {
    const int v = background_only.at(x, y);
    if (std::abs(v - background_only.at(x + 1, y)) > kShadingStep ||
        std::abs(v - background_only.at(x - 1, y)) > kShadingStep ||
        std::abs(v - background_only.at(x, y + 1)) > kShadingStep ||
        std::abs(v - background_only.at(x, y - 1)) > kShadingStep) {
      return true;
    }
  }
  return false;
}

// Whether a stripe or a shading step touches the rim of the marker imaged at `center` in one
// camera (the classification add_marker_metrics() uses).
inline bool marker_touched(const EvalFrame& frame, const fe::scanner::StereoFrame& background_only,
                           bool left, Vec2 center, double semi_major, double stripe_peak) {
  const GrayImage& laser = left ? frame.laser_only.left : frame.laser_only.right;
  const GrayImage& markers = left ? frame.markers_only.left : frame.markers_only.right;
  const GrayImage& background = left ? background_only.left : background_only.right;
  const std::vector<std::pair<int, int>> ring = rim_ring(markers, center, semi_major);
  return touched_by_stripe(laser, markers, ring, center, semi_major, stripe_peak) ||
         touched_by_edge(background, ring);
}

// The background alone (no laser, no markers, no noise): its shading steps are silhouettes
// and creases of the part.
inline fe::scanner::StereoFrame render_background(const fe::scanner::Simulator& sim,
                                                  std::uint64_t frame) {
  fe::scanner::StereoFrame f;
  fe::scanner::RenderOptions options;
  options.laser = false;
  options.markers = false;
  options.noise = false;
  if (!sim.render(frame, f, options).ok()) {
    std::fprintf(stderr, "render of frame %llu failed\n", static_cast<unsigned long long>(frame));
  }
  return f;
}

inline void add_marker_metrics(const std::vector<Ellipse2D>& detections, bool left,
                               const EvalFrame& frame,
                               const fe::scanner::StereoFrame& background_only,
                               const fe::scanner::Simulator& sim, double min_semi_minor,
                               double min_view_cosine, MarkerMetrics& m) {
  const FrameGroundTruth& truth = frame.full.truth;
  const fe::scanner::StereoCalibration& cal = sim.calibration();
  const fe::scanner::RigidTransform left_from_world = truth.world_from_left.inverse();
  const fe::scanner::RigidTransform camera_from_world =
      left ? left_from_world : cal.right_from_left * left_from_world;
  const fe::scanner::CameraIntrinsics& camera = left ? cal.left : cal.right;
  const GrayImage& laser = left ? frame.laser_only.left : frame.laser_only.right;
  const GrayImage& markers = left ? frame.markers_only.left : frame.markers_only.right;
  const GrayImage& background = left ? background_only.left : background_only.right;
  const double radius = 0.5 * sim.config().markers.diameter_mm;
  for (const fe::scanner::MarkerTruth& t : truth.markers) {
    const Vec2 q = left ? t.left.ellipse_center : t.right.ellipse_center;
    const ImagedMarker im =
        image_marker(camera, camera_from_world, t.center_world, t.normal_world, radius);
    double best = std::numeric_limits<double>::infinity();
    for (const Ellipse2D& e : detections) {
      best = std::min(best, fe::scanner::norm(e.center - q));
    }
    ++m.truth;
    const bool found = best <= 1.0;
    if (im.semi_minor >= min_semi_minor && im.view_cosine >= min_view_cosine) {
      ++m.detectable;
      m.found_detectable += found ? 1 : 0;
      const std::vector<std::pair<int, int>> ring = rim_ring(markers, q, im.semi_major);
      const bool stripe =
          touched_by_stripe(laser, markers, ring, q, im.semi_major, sim.config().stripe_peak);
      const bool edge = touched_by_edge(background, ring);
      if (stripe || edge) {
        ++m.touched;
        m.touched_by_stripe += stripe ? 1 : 0;
        m.touched_by_edge += edge ? 1 : 0;
        m.found_touched += found ? 1 : 0;
        if (found) {
          m.touched_errors.add(best);
        }
      } else {
        ++m.clean;
        m.found_clean += found ? 1 : 0;
        if (found) {
          m.errors.add(best);
        }
      }
    } else {
      m.found_oblique += found ? 1 : 0;
    }
  }
  for (const Ellipse2D& e : detections) {
    ++m.detections;
    bool on_marker = false;
    for (const fe::scanner::Marker& marker : sim.markers()) {
      const ImagedMarker im =
          image_marker(camera, camera_from_world, marker.center, marker.normal, radius);
      if (im.in_front && fe::scanner::norm(e.center - im.center) <= im.semi_major + 2.0) {
        on_marker = true;
        break;
      }
    }
    m.false_detections += on_marker ? 0 : 1;
  }
}

inline void print_marker_metrics(const char* label, const MarkerMetrics& m) {
  std::printf(
      "%s: truth %zu, detectable %zu, found %zu (oblique ones found %zu of %zu); clean %zu, "
      "found %zu, centre error median %.4f rms %.4f max %.4f px; touched %zu (stripe %zu, "
      "shading edge %zu), found %zu, centre error median %.4f rms %.4f max %.4f px; detections "
      "%zu, false %zu\n",
      label, m.truth, m.detectable, m.found_detectable, m.found_oblique, m.truth - m.detectable,
      m.clean, m.found_clean, m.errors.median(), m.errors.rms(), m.errors.max(), m.touched,
      m.touched_by_stripe, m.touched_by_edge, m.found_touched, m.touched_errors.median(),
      m.touched_errors.rms(), m.touched_errors.max(), m.detections, m.false_detections);
}

// A frame's markers built from the truth: every scene marker in front of both cameras, inside
// both images and facing the left camera (cos >= 0.35), in the left camera frame with Gaussian
// noise `sigma` (mm) per axis; the ellipses are the exact projections of the centre (zero axes,
// so bundle adjustment uses the centres as they are). `ids` receives the scene marker IDs.
inline fe::scanner::Markers3D synthetic_markers(const fe::scanner::Simulator& sim,
                                                std::uint64_t trajectory_frame,
                                                std::uint64_t sequence, double sigma,
                                                std::vector<std::uint32_t>* ids) {
  const fe::scanner::StereoCalibration& cal = sim.calibration();
  const fe::scanner::RigidTransform left_from_world = sim.rig_pose(trajectory_frame).inverse();
  fe::scanner::Rng rng(fe::scanner::mix_seed(17, trajectory_frame, sequence));
  fe::scanner::Markers3D out;
  out.frame = sequence;
  if (ids != nullptr) {
    ids->clear();
  }
  for (const fe::scanner::Marker& m : sim.markers()) {
    const Vec3 p = left_from_world.apply(m.center);
    const Vec3 n = left_from_world.apply_direction(m.normal);
    if (p.z < 50 || -dot(n, fe::scanner::normalized(p)) < 0.35) {
      continue;
    }
    const std::optional<fe::scanner::Vec2> l = fe::scanner::project(cal.left, p);
    const std::optional<fe::scanner::Vec2> r =
        fe::scanner::project(cal.right, cal.right_from_left.apply(p));
    if (!l || !r || !fe::scanner::in_image(cal.left, *l) || !fe::scanner::in_image(cal.right, *r)) {
      continue;
    }
    fe::scanner::Marker3D marker;
    marker.center = p + Vec3{sigma * rng.normal(), sigma * rng.normal(), sigma * rng.normal()};
    marker.left.center = *l;
    marker.right.center = *r;
    out.markers.push_back(marker);
    if (ids != nullptr) {
      ids->push_back(m.id);
    }
  }
  return out;
}

}  // namespace scan_eval
