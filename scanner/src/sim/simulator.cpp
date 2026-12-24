#include "flowengine_scanner/simulator.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/image.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/random.h"
#include "flowengine_scanner/scene.h"

namespace fe::scanner {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDegree = kPi / 180.0;
constexpr int kMinImageSize = 16;
constexpr int kMaxImageSize = 16384;
constexpr int kMaxLaserPlanes = 64;
// Base angular step of a laser fan, in units of 1 / fx: ~0.45 px at the working distance.
constexpr double kFanStepPixels = 0.45;
// Stripe samples are refined until neighbours are this close in every camera seeing both.
constexpr double kMaxSampleGapPx = 0.5;
// Neighbouring samples farther apart than this in an image belong to different runs.
constexpr double kMaxLinkGapPx = 1.0;
constexpr int kMaxRefineDepth = 10;
// Gaussian stripe profile drawn out to this many sigma.
constexpr double kStripeExtentSigma = 4.0;
// Offset along a ray before testing occlusion (mm, relative to the ray length 1).
constexpr double kRayEpsilon = 1e-6;
// Minimum cosine between a surface normal and the direction to a camera to count as seen.
constexpr double kMinViewCosine = 0.05;
constexpr double kMinMarkerViewCosine = 0.1;
// Markers: rim points tested for visibility, and how far above the disc they are lifted
// (the flat disc may dip below a curved surface by a fraction of a millimetre).
constexpr int kMarkerRimPoints = 8;
constexpr double kMarkerLift = 0.3;
constexpr int kCoverageSubsamples = 16;
constexpr double kCoverageMargin = 0.75;  // > half a pixel diagonal

double clamp_byte(double v) noexcept {
  return std::min(255.0, std::max(0.0, v));
}

struct Camera {
  const CameraIntrinsics* intrinsics = nullptr;
  RigidTransform from_world;
  RigidTransform to_world;
};

struct StripeSample {
  double angle = 0;
  bool hit = false;
  Vec3 point;  // world
  std::array<bool, 2> visible{};
  std::array<Vec2, 2> pixel{};
};

struct SceneView {
  const Bvh* bvh = nullptr;
  std::array<Camera, 2> cameras;
};

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
bool sees(const SceneView& view, std::size_t cam, Vec3 point, Vec3 normal) {
  const Vec3 to_cam = view.cameras[cam].to_world.translation - point;
  const double distance = norm(to_cam);
  if (!(dot(normal, to_cam) > kMinViewCosine * distance)) {
    return false;
  }
  return !view.bvh->occluded(point, to_cam, kRayEpsilon, 1.0);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
StripeSample cast_laser(const SceneView& view, Vec3 emitter, Vec3 central, Vec3 along,
                        double angle) {
  StripeSample s;
  s.angle = angle;
  const Vec3 dir = (central * std::cos(angle)) + (along * std::sin(angle));
  const std::optional<RayHit> hit =
      view.bvh->intersect(emitter, dir, 0, std::numeric_limits<double>::infinity());
  if (!hit || dot(hit->normal, dir) >= 0) {
    return s;  // nothing lit, or the back of a surface
  }
  s.hit = true;
  s.point = emitter + (dir * hit->t);
  for (std::size_t c = 0; c < 2; ++c) {
    if (!sees(view, c, s.point, hit->normal)) {
      continue;
    }
    const std::optional<Vec2> px =
        project(*view.cameras[c].intrinsics, view.cameras[c].from_world.apply(s.point));
    if (px) {
      s.visible[c] = true;
      s.pixel[c] = *px;
    }
  }
  return s;
}

bool needs_split(const StripeSample& a, const StripeSample& b) {
  for (std::size_t c = 0; c < 2; ++c) {
    if (a.visible[c] && b.visible[c] && norm(a.pixel[c] - b.pixel[c]) > kMaxSampleGapPx) {
      return true;
    }
  }
  return false;
}

bool linked(const StripeSample& a, const StripeSample& b, std::size_t c) {
  return a.visible[c] && b.visible[c] && norm(a.pixel[c] - b.pixel[c]) <= kMaxLinkGapPx;
}

// Samples one laser fan densely enough that linked neighbours are < kMaxSampleGapPx apart.
std::vector<StripeSample> sample_fan(const SceneView& view, Vec3 emitter, Vec3 central, Vec3 along,
                                     double half_fan, double step) {
  std::vector<StripeSample> out;
  const auto base = static_cast<int>(std::ceil(2.0 * half_fan / step));
  struct Interval {
    StripeSample lo;
    StripeSample hi;
    int depth;
  };
  std::vector<Interval> stack;
  StripeSample previous = cast_laser(view, emitter, central, along, -half_fan);
  out.push_back(previous);
  for (int i = 1; i <= base; ++i) {
    const double angle = -half_fan + (2.0 * half_fan * i / base);
    const StripeSample next = cast_laser(view, emitter, central, along, angle);
    stack.push_back({previous, next, 0});
    while (!stack.empty()) {
      const Interval interval = stack.back();
      stack.pop_back();
      if (interval.depth < kMaxRefineDepth && needs_split(interval.lo, interval.hi)) {
        const StripeSample mid = cast_laser(view, emitter, central, along,
                                            0.5 * (interval.lo.angle + interval.hi.angle));
        stack.push_back({mid, interval.hi, interval.depth + 1});
        stack.push_back({interval.lo, mid, interval.depth + 1});
      } else {
        out.push_back(interval.hi);
      }
    }
    previous = next;
  }
  return out;
}

// Distance from p to the segment [a, b].
double segment_distance(Vec2 p, Vec2 a, Vec2 b) noexcept {
  const Vec2 ab = b - a;
  const double len2 = dot(ab, ab);
  double t = len2 > 0 ? dot(p - a, ab) / len2 : 0.0;
  t = std::min(1.0, std::max(0.0, t));
  return norm(p - (a + (ab * t)));
}

// The pixels [floor(lo), ceil(hi)] clipped to [0, size - 1]; false when none (or lo/hi are
// NaN). Clipped in double: a point near the camera plane projects far beyond int range.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
bool clip_range(double lo, double hi, int size, int& first, int& last) noexcept {
  const double f = std::max(0.0, std::floor(lo));
  const double l = std::min(static_cast<double>(size - 1), std::ceil(hi));
  if (!(lo <= hi) || !(f <= l)) {
    return false;
  }
  first = static_cast<int>(f);
  last = static_cast<int>(l);
  return true;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
void draw_segment(std::vector<float>& laser, int width, int height, Vec2 a, Vec2 b, double sigma,
                  double peak) {
  const double extent = kStripeExtentSigma * sigma;
  int x0 = 0;
  int x1 = 0;
  int y0 = 0;
  int y1 = 0;
  if (!clip_range(std::min(a.x, b.x) - extent, std::max(a.x, b.x) + extent, width, x0, x1) ||
      !clip_range(std::min(a.y, b.y) - extent, std::max(a.y, b.y) + extent, height, y0, y1)) {
    return;
  }
  const double inv = -1.0 / (2.0 * sigma * sigma);
  for (int y = y0; y <= y1; ++y) {
    for (int x = x0; x <= x1; ++x) {
      const double d = segment_distance({static_cast<double>(x), static_cast<double>(y)}, a, b);
      if (d > extent) {
        continue;
      }
      const auto value = static_cast<float>(peak * std::exp(d * d * inv));
      float& pixel = laser[(static_cast<std::size_t>(y) * static_cast<std::size_t>(width)) +
                           static_cast<std::size_t>(x)];
      pixel = std::max(pixel, value);
    }
  }
}

// Per-camera run bookkeeping of a fan's samples.
struct Runs {
  std::vector<int> run;        // -1 when not visible
  std::vector<double> arc;     // pixel arc length from the start of the run
  std::vector<double> length;  // per run
};

Runs find_runs(const std::vector<StripeSample>& samples, std::size_t cam) {
  Runs r;
  r.run.assign(samples.size(), -1);
  r.arc.assign(samples.size(), 0.0);
  for (std::size_t i = 0; i < samples.size(); ++i) {
    if (!samples[i].visible[cam]) {
      continue;
    }
    if (i > 0 && linked(samples[i - 1], samples[i], cam)) {
      r.run[i] = r.run[i - 1];
      r.arc[i] = r.arc[i - 1] + norm(samples[i].pixel[cam] - samples[i - 1].pixel[cam]);
      r.length.back() = r.arc[i];
    } else {
      r.run[i] = static_cast<int>(r.length.size());
      r.length.push_back(0.0);
    }
  }
  return r;
}

// Whether the run through sample i of camera `cam` stays within `max_bend` px of its tangent
// line for `reach` px of arc on either side.
// NOLINTBEGIN(bugprone-easily-swappable-parameters)
bool locally_straight(const std::vector<StripeSample>& samples, const Runs& runs, std::size_t cam,
                      std::size_t i, double reach, double max_bend) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  const Vec2 p = samples[i].pixel[cam];
  const Vec2 d = samples[i + 1].pixel[cam] - samples[i - 1].pixel[cam];
  const Vec2 t = d / norm(d);
  const auto deviation = [&](std::size_t j) {
    return std::abs(cross(t, samples[j].pixel[cam] - p));
  };
  for (std::size_t j = i;
       j > 0 && runs.run[j - 1] == runs.run[i] && runs.arc[i] - runs.arc[j - 1] <= reach; --j) {
    if (deviation(j - 1) > max_bend) {
      return false;
    }
  }
  for (std::size_t j = i + 1;
       j < samples.size() && runs.run[j] == runs.run[i] && runs.arc[j] - runs.arc[i] <= reach;
       ++j) {
    if (deviation(j) > max_bend) {
      return false;
    }
  }
  return true;
}

bool inside_with_margin(const CameraIntrinsics& camera, Vec2 p, double margin) noexcept {
  return p.x >= margin - 0.5 && p.y >= margin - 0.5 && p.x <= camera.width - 0.5 - margin &&
         p.y <= camera.height - 0.5 - margin;
}

// A marker's outline in one image.
struct EllipseImage {
  Vec2 projected_center;
  Vec2 center;
  // Inside: (q - center)^T Q (q - center) <= 1, Q symmetric (q00, q01, q11).
  double q00 = 0;
  double q01 = 0;
  double q11 = 0;
  double half_width = 0;
  double half_height = 0;
  double min_semi_axis = 0;
};

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
std::optional<EllipseImage> marker_ellipse(const CameraIntrinsics& k, Vec3 center, Vec3 normal,
                                           double radius) {
  const Vec3 u =
      normalized(cross(normal, std::abs(normal.x) < 0.9 ? Vec3{1, 0, 0} : Vec3{0, 1, 0}));
  const Vec3 v = cross(normal, u);
  // Plane coordinates (a, b, 1) -> homogeneous normalized image coordinates.
  const Mat3 h = Mat3::from_columns(u, v, center);
  Mat3 h_inv;
  if (!invert(h, h_inv, 1e-12)) {
    return std::nullopt;
  }
  const Mat3 conic = transpose(h_inv) * Mat3::diagonal({1, 1, -radius * radius}) * h_inv;
  const double a = conic(0, 0);
  const double b = 0.5 * (conic(0, 1) + conic(1, 0));
  const double c = conic(1, 1);
  const double d = 0.5 * (conic(0, 2) + conic(2, 0));
  const double e = 0.5 * (conic(1, 2) + conic(2, 1));
  const double f = conic(2, 2);
  const double det2 = (a * c) - (b * b);
  if (!(std::abs(det2) > 0)) {
    return std::nullopt;
  }
  // Centre: [a b; b c] x = -(d, e).
  const Vec2 cn{((-d * c) + (e * b)) / det2, ((-e * a) + (d * b)) / det2};
  const double scale = -((d * cn.x) + (e * cn.y)) - f;  // b^T M^-1 b - f
  const double s00 = a / scale;
  const double s01 = b / scale;
  const double s11 = c / scale;
  if (!(s00 > 0) || !((s00 * s11) - (s01 * s01) > 0)) {
    return std::nullopt;  // not an ellipse (the disc is edge-on or behind the camera)
  }
  std::array<double, 4> j{};
  const Vec2 dist = distort(k.distortion, cn, j);
  EllipseImage out;
  out.center = {(k.fx * dist.x) + k.cx, (k.fy * dist.y) + k.cy};
  // Pixel offset = A * normalized offset, A = diag(fx, fy) * J.
  const double a00 = k.fx * j[0];
  const double a01 = k.fx * j[1];
  const double a10 = k.fy * j[2];
  const double a11 = k.fy * j[3];
  const double adet = (a00 * a11) - (a01 * a10);
  if (!(std::abs(adet) > 0)) {
    return std::nullopt;
  }
  // B = A^-1; Q = B^T S B.
  const double b00 = a11 / adet;
  const double b01 = -a01 / adet;
  const double b10 = -a10 / adet;
  const double b11 = a00 / adet;
  // S B
  const double sb00 = (s00 * b00) + (s01 * b10);
  const double sb01 = (s00 * b01) + (s01 * b11);
  const double sb10 = (s01 * b00) + (s11 * b10);
  const double sb11 = (s01 * b01) + (s11 * b11);
  out.q00 = (b00 * sb00) + (b10 * sb10);
  out.q01 = (b00 * sb01) + (b10 * sb11);
  out.q11 = (b01 * sb01) + (b11 * sb11);
  const double qdet = (out.q00 * out.q11) - (out.q01 * out.q01);
  if (!(qdet > 0)) {
    return std::nullopt;
  }
  out.half_width = std::sqrt(out.q11 / qdet);
  out.half_height = std::sqrt(out.q00 / qdet);
  const double half_trace = 0.5 * (out.q00 + out.q11);
  const double lambda_max = half_trace + std::sqrt(std::max(0.0, (half_trace * half_trace) - qdet));
  out.min_semi_axis = 1.0 / std::sqrt(lambda_max);
  const std::optional<Vec2> projected = project(k, center);
  if (!projected) {
    return std::nullopt;
  }
  out.projected_center = *projected;
  return out;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
double ellipse_value(const EllipseImage& e, double x, double y) noexcept {
  const double dx = x - e.center.x;
  const double dy = y - e.center.y;
  return (e.q00 * dx * dx) + (2.0 * e.q01 * dx * dy) + (e.q11 * dy * dy);
}

double pixel_coverage(const EllipseImage& e, int x, int y) noexcept {
  const double s = std::sqrt(ellipse_value(e, x, y));
  if ((1.0 - s) * e.min_semi_axis > kCoverageMargin) {
    return 1.0;
  }
  if ((s - 1.0) * e.min_semi_axis > kCoverageMargin) {
    return 0.0;
  }
  int inside = 0;
  for (int j = 0; j < kCoverageSubsamples; ++j) {
    const double sy = y - 0.5 + ((j + 0.5) / kCoverageSubsamples);
    for (int i = 0; i < kCoverageSubsamples; ++i) {
      const double sx = x - 0.5 + ((i + 0.5) / kCoverageSubsamples);
      if (ellipse_value(e, sx, sy) <= 1.0) {
        ++inside;
      }
    }
  }
  return static_cast<double>(inside) / (kCoverageSubsamples * kCoverageSubsamples);
}

enum class MarkerVisibility : std::uint8_t { None, Partial, Full };

MarkerVisibility marker_visibility(const SceneView& view, std::size_t cam, const Marker& m,
                                   double radius) {
  const Vec3 cam_center = view.cameras[cam].to_world.translation;
  const Vec3 to_cam = cam_center - m.center;
  if (!(dot(m.normal, to_cam) > kMinMarkerViewCosine * norm(to_cam))) {
    return MarkerVisibility::None;
  }
  const Vec3 e1 =
      normalized(cross(m.normal, std::abs(m.normal.x) < 0.9 ? Vec3{1, 0, 0} : Vec3{0, 1, 0}));
  const Vec3 e2 = cross(m.normal, e1);
  int visible = 0;
  for (int k = 0; k <= kMarkerRimPoints; ++k) {
    Vec3 p = m.center;
    if (k > 0) {
      const double phi = 2.0 * kPi * k / kMarkerRimPoints;
      p = p + (e1 * (radius * std::cos(phi))) + (e2 * (radius * std::sin(phi)));
    }
    p = p + (m.normal * kMarkerLift);
    if (!view.bvh->occluded(p, cam_center - p, kRayEpsilon, 1.0)) {
      ++visible;
    }
  }
  if (visible == kMarkerRimPoints + 1) {
    return MarkerVisibility::Full;
  }
  return visible > 0 ? MarkerVisibility::Partial : MarkerVisibility::None;
}

// Draws a marker's coverage into `coverage` (max over markers). For a partly occluded marker
// each covered pixel's ray is tested against the scene.
void draw_marker(std::vector<float>& coverage, const SceneView& view, std::size_t cam,
                 const EllipseImage& e, const Marker& m, bool partial) {
  const CameraIntrinsics& k = *view.cameras[cam].intrinsics;
  int x0 = 0;
  int x1 = 0;
  int y0 = 0;
  int y1 = 0;
  if (!clip_range(e.center.x - e.half_width - 1, e.center.x + e.half_width + 1, k.width, x0, x1) ||
      !clip_range(e.center.y - e.half_height - 1, e.center.y + e.half_height + 1, k.height, y0,
                  y1)) {
    return;
  }
  const Camera& camera = view.cameras[cam];
  const Vec3 n_cam = camera.from_world.apply_direction(m.normal);
  const Vec3 c_cam = camera.from_world.apply(m.center);
  for (int y = y0; y <= y1; ++y) {
    for (int x = x0; x <= x1; ++x) {
      double cov = pixel_coverage(e, x, y);
      if (cov <= 0) {
        continue;
      }
      if (partial) {
        const Result<Vec3> ray = unproject(k, {static_cast<double>(x), static_cast<double>(y)});
        const double denom = ray.ok() ? dot(n_cam, *ray) : 0.0;
        if (!(std::abs(denom) > 0)) {
          continue;
        }
        const Vec3 p_cam = *ray * (dot(n_cam, c_cam) / denom);
        const Vec3 p = camera.to_world.apply(p_cam) + (m.normal * kMarkerLift);
        if (view.bvh->occluded(p, camera.to_world.translation - p, kRayEpsilon, 1.0)) {
          cov = 0;
        }
      }
      float& pixel = coverage[(static_cast<std::size_t>(y) * static_cast<std::size_t>(k.width)) +
                              static_cast<std::size_t>(x)];
      pixel = std::max(pixel, static_cast<float>(cov));
    }
  }
}

Status render_background(const SceneView& view, std::size_t cam, const SimulatorConfig& config,
                         std::vector<float>& base) {
  const Camera& camera = view.cameras[cam];
  const CameraIntrinsics& k = *camera.intrinsics;
  for (int y = 0; y < k.height; ++y) {
    for (int x = 0; x < k.width; ++x) {
      FE_ASSIGN_OR_RETURN(const Vec3 ray,
                          unproject(k, {static_cast<double>(x), static_cast<double>(y)}));
      const Vec3 dir = camera.to_world.apply_direction(ray);
      const std::optional<RayHit> hit = view.bvh->intersect(
          camera.to_world.translation, dir, 0, std::numeric_limits<double>::infinity());
      double value = config.empty_level;
      if (hit) {
        const double cosine = std::max(0.0, -dot(hit->normal, dir) / norm(dir));
        value = config.object_ambient + (config.object_diffuse * cosine);
      }
      base[(static_cast<std::size_t>(y) * static_cast<std::size_t>(k.width)) +
           static_cast<std::size_t>(x)] = static_cast<float>(value);
    }
  }
  return {};
}

// One camera's layers before composition.
struct Layers {
  std::vector<float> base;
  std::vector<float> laser;
  std::vector<float> coverage;
};

// Whether sample i of a fan qualifies as laser ground truth in camera `cam`: inside a run,
// at least the margin away from both run ends and the image border, and locally straight.
bool usable_truth_sample(const SceneView& view, const std::vector<StripeSample>& samples,
                         const Runs& runs, std::size_t cam, std::size_t i,
                         const SimulatorConfig& config) {
  // At least a sliver: the tangent uses both neighbours.
  const double margin = std::max(config.laser_truth_margin_px, 1e-9);
  const double border = config.laser_truth_margin_px + (3.0 * config.stripe_sigma_px);
  const double reach = 4.0 * config.stripe_sigma_px;
  const int r = runs.run[i];
  return r >= 0 && runs.arc[i] >= margin &&
         runs.length[static_cast<std::size_t>(r)] - runs.arc[i] >= margin &&
         inside_with_margin(*view.cameras[cam].intrinsics, samples[i].pixel[cam], border) &&
         locally_straight(samples, runs, cam, i, reach, config.laser_truth_max_bend_px);
}

// Indices of a fan's ground-truth samples: usable in both cameras, at least
// laser_truth_spacing_px apart along the left run, thinned to laser_truth_per_plane.
std::vector<std::size_t> pick_laser_truth(const SceneView& view,
                                          const std::vector<StripeSample>& samples,
                                          const SimulatorConfig& config) {
  const std::array<Runs, 2> runs{find_runs(samples, 0), find_runs(samples, 1)};
  std::vector<std::size_t> picked;
  int last_run = -1;
  double last_arc = 0;
  for (std::size_t i = 0; i < samples.size(); ++i) {
    if (!usable_truth_sample(view, samples, runs[0], 0, i, config) ||
        !usable_truth_sample(view, samples, runs[1], 1, i, config)) {
      continue;
    }
    if (runs[0].run[i] == last_run && runs[0].arc[i] - last_arc < config.laser_truth_spacing_px) {
      continue;
    }
    last_run = runs[0].run[i];
    last_arc = runs[0].arc[i];
    picked.push_back(i);
  }
  const std::size_t cap = config.laser_truth_per_plane;
  const std::size_t stride = cap == 0 ? 0 : (picked.size() + cap - 1) / cap;
  std::vector<std::size_t> kept;
  for (std::size_t k = 0; stride > 0 && k < picked.size(); k += stride) {
    kept.push_back(picked[k]);
  }
  return kept;
}

// One laser fan in world coordinates.
struct WorldFan {
  Vec3 emitter;
  Vec3 central;
  Vec3 along;
};

// Draws one fan's stripe into both cameras' laser layers and appends its ground truth.
void render_fan(const SceneView& view, const WorldFan& fan, std::uint32_t plane,
                const SimulatorConfig& config, std::array<Layers, 2>& layers,
                FrameGroundTruth& truth) {
  const double half_fan = 0.5 * config.rig.laser_fan_deg * kDegree;
  const double step = kFanStepPixels / view.cameras[0].intrinsics->fx;
  const std::vector<StripeSample> samples =
      sample_fan(view, fan.emitter, fan.central, fan.along, half_fan, step);
  for (std::size_t c = 0; c < 2; ++c) {
    for (std::size_t i = 0; i + 1 < samples.size(); ++i) {
      if (linked(samples[i], samples[i + 1], c)) {
        draw_segment(layers[c].laser, config.width, config.height, samples[i].pixel[c],
                     samples[i + 1].pixel[c], config.stripe_sigma_px, config.stripe_peak);
      }
    }
  }
  for (const std::size_t i : pick_laser_truth(view, samples, config)) {
    LaserPointTruth t;
    t.plane = plane;
    t.point_left = view.cameras[0].from_world.apply(samples[i].point);
    t.pixel_left = samples[i].pixel[0];
    t.pixel_right = samples[i].pixel[1];
    const Vec2 dl = samples[i + 1].pixel[0] - samples[i - 1].pixel[0];
    const Vec2 dr = samples[i + 1].pixel[1] - samples[i - 1].pixel[1];
    t.tangent_left = dl / norm(dl);
    t.tangent_right = dr / norm(dr);
    truth.laser_points.push_back(t);
  }
}

// Half-angle (radians) of the cone about the optical axis through the image's farthest corner;
// it contains the whole image (the distortion is close to radial and monotonic).
double field_of_view_half_angle(const CameraIntrinsics& k) {
  const double right = k.width - 0.5;
  const double bottom = k.height - 0.5;
  double tangent = 0;
  for (const Vec2 corner :
       {Vec2{-0.5, -0.5}, Vec2{right, -0.5}, Vec2{-0.5, bottom}, Vec2{right, bottom}}) {
    const Result<Vec2> n = pixel_to_normalized(k, corner);
    if (!n.ok()) {
      return kPi;  // unknown: no limit
    }
    tangent = std::max(tangent, norm(*n));
  }
  return std::atan(tangent);
}

// Whether no point of a disc of radius `radius` centred at `center` (camera frame) lies inside
// the cone through the image's corners. The lens does not image such a disc, and the
// distortion model, fitted inside the field of view, is meaningless out there: linearized at a
// disc about 89 degrees off axis it gave an ellipse of ~1e15 px that covered the whole image.
bool outside_field_of_view(const CameraIntrinsics& k, Vec3 center, double radius) {
  const double off_axis = std::atan2(std::hypot(center.x, center.y), center.z);
  const double disc = std::asin(std::min(1.0, radius / norm(center)));
  return off_axis - disc > field_of_view_half_angle(k);
}

// Images marker `m` in camera `cam`: draws its coverage and returns its outline when the
// whole disc is visible (nullopt when hidden, partly occluded, outside the field of view or
// degenerate).
std::optional<EllipseImage> image_marker(const SceneView& view, std::size_t cam, const Marker& m,
                                         double radius, std::vector<float>& coverage) {
  const Camera& camera = view.cameras[cam];
  const Vec3 center = camera.from_world.apply(m.center);
  if (!(center.z > 0) || outside_field_of_view(*camera.intrinsics, center, radius)) {
    return std::nullopt;
  }
  const MarkerVisibility visibility = marker_visibility(view, cam, m, radius);
  if (visibility == MarkerVisibility::None) {
    return std::nullopt;
  }
  const std::optional<EllipseImage> ellipse = marker_ellipse(
      *camera.intrinsics, center, camera.from_world.apply_direction(m.normal), radius);
  if (!ellipse) {
    return std::nullopt;
  }
  draw_marker(coverage, view, cam, *ellipse, m, visibility == MarkerVisibility::Partial);
  if (visibility != MarkerVisibility::Full) {
    return std::nullopt;
  }
  return ellipse;
}

// Whether an outline's bounding box lies at least a pixel inside the image.
bool ellipse_inside(const CameraIntrinsics& k, const EllipseImage& e) noexcept {
  return inside_with_margin(k, {e.center.x - e.half_width, e.center.y - e.half_height}, 1.0) &&
         inside_with_margin(k, {e.center.x + e.half_width, e.center.y + e.half_height}, 1.0);
}

// Draws one marker into both cameras' coverage layers; reports it in `truth` when it is fully
// visible and inside both images.
void render_marker(const SceneView& view, const Marker& m, double radius,
                   std::array<Layers, 2>& layers, FrameGroundTruth& truth) {
  const std::optional<EllipseImage> left = image_marker(view, 0, m, radius, layers[0].coverage);
  const std::optional<EllipseImage> right = image_marker(view, 1, m, radius, layers[1].coverage);
  if (!left || !right || !ellipse_inside(*view.cameras[0].intrinsics, *left) ||
      !ellipse_inside(*view.cameras[1].intrinsics, *right)) {
    return;
  }
  MarkerTruth t;
  t.id = m.id;
  t.center_world = m.center;
  t.normal_world = m.normal;
  t.left = {left->projected_center, left->center};
  t.right = {right->projected_center, right->center};
  truth.markers.push_back(t);
}

// Composes the layers (markers over the lit scene), adds sensor noise and quantizes.
void compose(const Layers& layers, const SimulatorConfig& config, bool noise, std::uint64_t seed,
             GrayImage& image) {
  if (image.width() != config.width || image.height() != config.height) {
    image = GrayImage(config.width, config.height);
  }
  Rng rng(seed);
  std::uint8_t* dst = image.data();
  for (std::size_t i = 0; i < layers.base.size(); ++i) {
    const double lit = static_cast<double>(layers.base[i]) + static_cast<double>(layers.laser[i]);
    const double cov = layers.coverage[i];
    double value = lit;
    if (cov > 0) {
      value = ((1.0 - cov) * lit) + (cov * std::max(lit, config.marker_level));
    }
    if (noise) {
      value += config.noise_sigma * rng.normal();
    }
    dst[i] = static_cast<std::uint8_t>(std::floor(clamp_byte(value) + 0.5));
  }
}

}  // namespace

Result<Simulator> Simulator::create(SimulatorConfig config) {
  if (config.width < kMinImageSize || config.height < kMinImageSize ||
      config.width > kMaxImageSize || config.height > kMaxImageSize) {
    return invalid_argument_error("simulator: image size must be within " +
                                  std::to_string(kMinImageSize) + ".." +
                                  std::to_string(kMaxImageSize) + " px");
  }
  if (config.laser_planes < 1 || config.laser_planes > kMaxLaserPlanes) {
    return invalid_argument_error("simulator: laser_planes must be within 1.." +
                                  std::to_string(kMaxLaserPlanes));
  }
  if (!(config.fps > 0) || !(config.noise_sigma >= 0) || !(config.stripe_sigma_px >= 0.3) ||
      !(config.rig.baseline_mm > 0) || !(config.rig.working_distance_mm > 0) ||
      !(config.rig.focal_scale > 0) || !(config.rig.laser_fan_deg > 0) ||
      !(config.rig.laser_fan_deg < 170) || !(config.markers.diameter_mm > 0) ||
      !(config.laser_truth_spacing_px > 0) || !(config.laser_truth_margin_px >= 0) ||
      !(config.laser_truth_max_bend_px > 0)) {
    return invalid_argument_error(
        "simulator: fps, baseline, working distance, focal scale, marker diameter and truth "
        "spacing must be > 0, noise >= 0, stripe sigma >= 0.3 px, laser fan in (0, 170) deg");
  }
  if (config.trajectory.kind == TrajectoryKind::Loop &&
      (!(config.trajectory.loop_period_s > 0) || !(config.trajectory.loop_length_mm >= 0) ||
       !(config.trajectory.loop_radius_mm > 0))) {
    return invalid_argument_error(
        "simulator: a loop trajectory needs loop_period_s > 0, loop_length_mm >= 0 and "
        "loop_radius_mm > 0");
  }
  Simulator sim;
  if (config.ply_path.empty()) {
    sim.mesh_ = make_preset_mesh(config.scene);
  } else {
    FE_ASSIGN_OR_RETURN(sim.mesh_, load_ply(config.ply_path));
  }
  FE_RETURN_IF_ERROR(sim.mesh_.validate());
  if (sim.mesh_.triangles.empty()) {
    return invalid_argument_error("simulator: the mesh has no triangles");
  }
  sim.bvh_ = Bvh(sim.mesh_);
  sim.markers_ = place_markers(sim.mesh_, sim.bvh_, config.markers, config.seed);
  sim.look_at_ = (sim.bvh_.bounds_min() + sim.bvh_.bounds_max()) * 0.5;

  // Cameras.
  const RigOptions& rig = config.rig;
  CameraIntrinsics left;
  left.width = config.width;
  left.height = config.height;
  left.fx = rig.focal_scale * config.width;
  left.fy = left.fx;
  left.cx = (config.width - 1) * 0.5;
  left.cy = (config.height - 1) * 0.5;
  CameraIntrinsics right = left;
  left.distortion = rig.left_distortion;
  right.distortion = rig.right_distortion;
  const double half_baseline = rig.baseline_mm * 0.5;
  const auto convergent = [&](double x) {
    const Vec3 z = normalized(Vec3{-x, 0, rig.working_distance_mm});
    const Vec3 y{0, 1, 0};
    return RigidTransform{Mat3::from_columns(cross(y, z), y, z), Vec3{x, 0, 0}};
  };
  sim.center_from_left_ = convergent(-half_baseline);
  const RigidTransform center_from_right = convergent(half_baseline);
  sim.calibration_.left = left;
  sim.calibration_.right = right;
  sim.calibration_.right_from_left = center_from_right.inverse() * sim.center_from_left_;

  // Laser planes: two families of lines crossing at the working distance.
  const RigidTransform left_from_center = sim.center_from_left_.inverse();
  const int family_a = (config.laser_planes + 1) / 2;
  const int family_b = config.laser_planes / 2;
  const double tilt = rig.laser_tilt_deg * kDegree;
  for (int family = 0; family < 2; ++family) {
    const int count = family == 0 ? family_a : family_b;
    const double theta = family == 0 ? tilt : -tilt;
    const Vec3 line_dir{std::sin(theta), std::cos(theta), 0};
    const Vec3 perpendicular{std::cos(theta), -std::sin(theta), 0};
    for (int i = 0; i < count; ++i) {
      const double offset = (i - ((count - 1) * 0.5)) * rig.laser_spacing_mm;
      const Vec3 through = Vec3{0, 0, rig.working_distance_mm} + (perpendicular * offset);
      const Vec3 normal = normalized(cross(line_dir, through));
      sim.fans_.push_back({normalized(through), line_dir});
      sim.calibration_.laser_planes.push_back(transform_plane(left_from_center, {normal, 0.0}));
    }
  }
  sim.config_ = std::move(config);
  return sim;
}

RigidTransform Simulator::rig_pose(std::uint64_t frame) const noexcept {
  const TrajectoryOptions& t = config_.trajectory;
  const double time = static_cast<double>(frame) / config_.fps;
  if (t.kind == TrajectoryKind::Loop) {
    return loop_pose(time);
  }
  const double azimuth = t.orbit_period_s > 0 ? 2.0 * kPi * time / t.orbit_period_s : 0.0;
  const double elevation =
      (t.elevation_deg +
       (t.elevation_period_s > 0
            ? t.elevation_amplitude_deg * std::sin(2.0 * kPi * time / t.elevation_period_s)
            : 0.0)) *
      kDegree;
  const Vec3 target = look_at_ + Vec3{t.wander_mm * std::cos(2.0 * kPi * time / 11.0),
                                      0.8 * t.wander_mm * std::sin(2.0 * kPi * time / 13.0), 0};
  const Vec3 out{std::cos(elevation) * std::cos(azimuth), std::cos(elevation) * std::sin(azimuth),
                 std::sin(elevation)};
  const Vec3 position = target + (out * config_.rig.working_distance_mm);
  const Vec3 z = -out;
  const Vec3 x = normalized(cross(z, Vec3{0, 0, 1}));
  const Vec3 y = cross(z, x);
  const RigidTransform world_from_center{Mat3::from_columns(x, y, z), position};
  return world_from_center * center_from_left_;
}

RigidTransform Simulator::loop_pose(double time) const noexcept {
  const TrajectoryOptions& t = config_.trajectory;
  const double straight = t.loop_length_mm;
  const double radius = t.loop_radius_mm;
  const double turn = kPi * radius;
  const double perimeter = (2.0 * straight) + (2.0 * turn);
  const double phase = time / t.loop_period_s;
  // Arc length from the start of the first row.
  const double s = (phase - std::floor(phase)) * perimeter;
  Vec3 ground;
  if (s < straight) {
    ground = {s - (0.5 * straight), -radius, 0};
  } else if (s < straight + turn) {
    const double a = ((s - straight) / radius) - (0.5 * kPi);
    ground = {(0.5 * straight) + (radius * std::cos(a)), radius * std::sin(a), 0};
  } else if (s < (2.0 * straight) + turn) {
    ground = {(1.5 * straight) + turn - s, radius, 0};
  } else {
    const double a = ((s - (2.0 * straight) - turn) / radius) + (0.5 * kPi);
    ground = {(-0.5 * straight) + (radius * std::cos(a)), radius * std::sin(a), 0};
  }
  const double tilt =
      t.elevation_period_s > 0
          ? t.elevation_amplitude_deg * kDegree * std::sin(2.0 * kPi * time / t.elevation_period_s)
          : 0.0;
  // Looking down: x along +x, y along -y, z along -z; then tilted about x.
  const Mat3 down = Mat3::from_columns({1, 0, 0}, {0, -1, 0}, {0, 0, -1});
  const Mat3 rotation = so3_exp({tilt, 0, 0}) * down;
  const Vec3 position =
      look_at_ + ground - ((rotation * Vec3{0, 0, 1}) * config_.rig.working_distance_mm);
  return RigidTransform{rotation, position} * center_from_left_;
}

std::size_t Simulator::max_ground_truth_bytes() const noexcept {
  return encoded_ground_truth_size(
      markers_.size(), static_cast<std::size_t>(config_.laser_truth_per_plane) * fans_.size());
}

Status Simulator::render(std::uint64_t frame, StereoFrame& out,
                         const RenderOptions& options) const {
  const auto pixels =
      static_cast<std::size_t>(config_.width) * static_cast<std::size_t>(config_.height);
  const RigidTransform world_from_left = rig_pose(frame);
  const RigidTransform left_from_world = world_from_left.inverse();
  const RigidTransform right_from_world = calibration_.right_from_left * left_from_world;

  SceneView view;
  view.bvh = &bvh_;
  view.cameras[0] = {&calibration_.left, left_from_world, world_from_left};
  view.cameras[1] = {&calibration_.right, right_from_world, right_from_world.inverse()};

  out.truth = FrameGroundTruth{};
  out.truth.frame = frame;
  out.truth.time_s = static_cast<double>(frame) / config_.fps;
  out.truth.world_from_left = world_from_left;

  std::array<Layers, 2> layers;
  for (std::size_t c = 0; c < 2; ++c) {
    layers[c].base.assign(pixels, 0.0F);
    layers[c].laser.assign(pixels, 0.0F);
    layers[c].coverage.assign(pixels, 0.0F);
    if (options.background) {
      FE_RETURN_IF_ERROR(render_background(view, c, config_, layers[c].base));
    }
  }

  if (options.laser) {
    const RigidTransform world_from_center = world_from_left * center_from_left_.inverse();
    for (std::uint32_t plane = 0; plane < fans_.size(); ++plane) {
      const bool wanted =
          options.planes.empty() ||
          std::find(options.planes.begin(), options.planes.end(), plane) != options.planes.end();
      if (wanted) {
        const WorldFan fan{world_from_center.translation,
                           world_from_center.apply_direction(fans_[plane].central),
                           world_from_center.apply_direction(fans_[plane].along)};
        render_fan(view, fan, plane, config_, layers, out.truth);
      }
    }
  }

  if (options.markers) {
    const double radius = 0.5 * config_.markers.diameter_mm;
    for (const Marker& m : markers_) {
      render_marker(view, m, radius, layers, out.truth);
    }
  }

  const std::array<GrayImage*, 2> images{&out.left, &out.right};
  const bool noise = options.noise && config_.noise_sigma > 0;
  for (std::size_t c = 0; c < 2; ++c) {
    compose(layers[c], config_, noise, mix_seed(config_.seed, frame, c), *images[c]);
  }
  return {};
}

}  // namespace fe::scanner
