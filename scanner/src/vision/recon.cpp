#include "flowengine_scanner/recon.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <utility>
#include <vector>

#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/markers.h"

namespace fe::scanner {

namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr double kDegree = kPi / 180.0;
constexpr std::int32_t kNoSegment = -1;

// Stripe points of one camera bucketed by pixel position, for radius queries. The grid keeps
// a compact copy of each point (centre, segment, index) in cell order, so a query reads
// contiguous memory.
class PointGrid {
 public:
  struct Entry {
    Vec2 center;
    std::uint32_t index = 0;
    std::uint32_t segment = 0;
  };

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): image width, then height.
  PointGrid(const std::vector<StripePoint>& points, int width, int height, double cell)
      : cell_(cell),
        width_(width),
        height_(height),
        columns_(static_cast<int>(std::ceil(width / cell)) + 1),
        rows_(static_cast<int>(std::ceil(height / cell)) + 1),
        start_((static_cast<std::size_t>(columns_) * static_cast<std::size_t>(rows_)) + 1, 0) {
    std::vector<std::uint32_t> cell_of(points.size());
    for (std::size_t i = 0; i < points.size(); ++i) {
      cell_of[i] =
          static_cast<std::uint32_t>(index(cell_x(points[i].center.x), cell_y(points[i].center.y)));
      ++start_[cell_of[i] + 1];
    }
    for (std::size_t c = 1; c < start_.size(); ++c) {
      start_[c] += start_[c - 1];
    }
    entries_.resize(points.size());
    std::vector<std::uint32_t> next(start_.begin(), start_.end() - 1);
    for (std::size_t i = 0; i < points.size(); ++i) {
      entries_[next[cell_of[i]]++] = {points[i].center, static_cast<std::uint32_t>(i),
                                      points[i].segment};
    }
  }

  // Calls visit(entry) for every point whose cell overlaps the square of half side r around
  // q (none when the square misses the image).
  template <typename Visit>
  void for_each_near(Vec2 q, double r, const Visit& visit) const {
    if (!(q.x + r >= 0) || !(q.y + r >= 0) || !(q.x - r <= width_) || !(q.y - r <= height_)) {
      return;
    }
    const int x0 = cell_x(q.x - r);
    const int x1 = cell_x(q.x + r);
    const int y0 = cell_y(q.y - r);
    const int y1 = cell_y(q.y + r);
    for (int y = y0; y <= y1; ++y) {
      const std::size_t row = index(0, y);
      const std::uint32_t end = start_[row + static_cast<std::size_t>(x1) + 1];
      for (std::uint32_t k = start_[row + static_cast<std::size_t>(x0)]; k < end; ++k) {
        visit(entries_[k]);
      }
    }
  }

  // The index of the nearest point within r of q whose segment is `segment` (any when
  // kNoSegment).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): radius, then segment.
  std::optional<std::uint32_t> nearest(Vec2 q, double r, std::int32_t segment) const {
    std::optional<std::uint32_t> best;
    double best_d2 = r * r;
    for_each_near(q, r, [&](const Entry& e) {
      if (segment != kNoSegment && e.segment != static_cast<std::uint32_t>(segment)) {
        return;
      }
      const Vec2 d = e.center - q;
      const double d2 = dot(d, d);
      if (d2 <= best_d2) {
        best_d2 = d2;
        best = e.index;
      }
    });
    return best;
  }

 private:
  int cell_x(double x) const noexcept { return clamp_cell(x / cell_, columns_); }
  int cell_y(double y) const noexcept { return clamp_cell(y / cell_, rows_); }
  // floor(c) clamped to [0, n - 1] before the conversion (NaN goes to 0), so coordinates
  // from a payload cannot overflow the int.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): coordinate in cells, then count.
  static int clamp_cell(double c, int n) noexcept {
    const double f = std::floor(c);
    if (!(f > 0)) {
      return 0;
    }
    return f >= n - 1 ? n - 1 : static_cast<int>(f);
  }
  std::size_t index(int x, int y) const noexcept {
    return (static_cast<std::size_t>(y) * static_cast<std::size_t>(columns_)) +
           static_cast<std::size_t>(x);
  }

  double cell_;
  double width_;
  double height_;
  int columns_;
  int rows_;
  // Entries of cell c: entries_[start_[c] .. start_[c + 1]); cells of a row are adjacent.
  std::vector<std::uint32_t> start_;
  std::vector<Entry> entries_;
};

// Normalized (undistorted) coordinates of every stripe point; nullopt where undistortion
// fails.
std::vector<std::optional<Vec2>> normalize_points(const CameraIntrinsics& camera,
                                                  const std::vector<StripePoint>& points) {
  std::vector<std::optional<Vec2>> out(points.size());
  for (std::size_t i = 0; i < points.size(); ++i) {
    Result<Vec2> n = pixel_to_normalized(camera, points[i].center);
    if (n.ok()) {
      out[i] = *n;
    }
  }
  return out;
}

// The epipolar line in the right normalized plane of a left normalized point: (a, b, c)
// with a x + b y + c = 0 for the right image (x, y) of any point on the left ray.
Vec3 epipolar_line(const RigidTransform& right_from_left, Vec2 left) noexcept {
  return cross(right_from_left.translation, right_from_left.rotation * Vec3{left.x, left.y, 1.0});
}

// The marker ellipses of one image grown by a margin, with bounding circles so that most
// points are rejected without the exact test.
class MarkerMask {
 public:
  MarkerMask(const std::vector<Ellipse2D>& ellipses, double margin)
      : ellipses_(&ellipses), margin_(margin) {
    reach2_.reserve(ellipses.size());
    for (const Ellipse2D& e : ellipses) {
      const double reach = std::max(e.semi_major, e.semi_minor) + margin;
      reach2_.push_back(reach * reach);
    }
  }

  bool contains(Vec2 p) const noexcept {
    for (std::size_t k = 0; k < reach2_.size(); ++k) {
      const Ellipse2D& e = (*ellipses_)[k];
      const Vec2 d = p - e.center;
      if (dot(d, d) <= reach2_[k] && inside_ellipse(e, p, margin_)) {
        return true;
      }
    }
    return false;
  }

 private:
  const std::vector<Ellipse2D>* ellipses_;
  double margin_;
  std::vector<double> reach2_;
};

bool same_size(const CameraIntrinsics& camera, const Stripes2D& s) noexcept {
  return s.width == camera.width && s.height == camera.height;
}

// A right stripe correspondence of a left point.
struct RightMatch {
  Vec2 normalized;
  Vec2 pixel;
  std::int32_t segment = kNoSegment;
};

// The laser reconstruction of one frame (state shared by the steps).
class LaserRecon {
 public:
  LaserRecon(const StereoCalibration& cal, const Stripes2D& left, const Stripes2D& right,
             const Markers2D& markers, const LaserReconOptions& o)
      : cal_(&cal),
        left_(&left),
        right_(&right),
        left_markers_(markers.left, o.marker_margin_px),
        right_markers_(markers.right, o.marker_margin_px),
        o_(o),
        sin_min_epipolar_(std::sin(o.min_epipolar_angle_deg * kDegree)),
        sin_max_tangent_(std::sin(o.max_tangent_angle_deg * kDegree)),
        left_n_(normalize_points(cal.left, left.points)),
        right_n_(normalize_points(cal.right, right.points)),
        grid_(right.points, right.width, right.height,
              std::max(o.match_radius_px, o.line_fit_radius_px)) {}

  void run(Points3D& out, LaserReconStats& stats) {
    const std::size_t n = left_->points.size();
    std::size_t begin = 0;
    while (begin < n) {
      std::size_t end = begin + 1;
      while (end < n && left_->points[end].segment == left_->points[begin].segment) {
        ++end;
      }
      ++stats.segments;
      reconstruct_segment(begin, end, out, stats);
      begin = end;
    }
  }

 private:
  // The point of the left normalized point n on plane p, or nullopt outside the depth range.
  std::optional<Vec3> on_plane(Vec2 n, std::size_t p) const {
    const Vec3 ray{n.x, n.y, 1.0};
    const LaserPlane& plane = cal_->laser_planes[p];
    const double denominator = dot(plane.normal, ray);
    if (std::abs(denominator) < std::numeric_limits<double>::epsilon()) {
      return std::nullopt;
    }
    const double z = -plane.offset / denominator;
    if (!(z >= o_.min_depth_mm) || !(z <= o_.max_depth_mm)) {
      return std::nullopt;
    }
    return ray * z;
  }

  std::optional<Vec2> predict_right(Vec3 x_left) const {
    return project(cal_->right, cal_->right_from_left.apply(x_left));
  }

  // The right correspondence of left point i under the hypothesis that it lies on `plane`:
  // the intersection of its epipolar line with a line fitted to the right stripe near the
  // plane's prediction. With `segment` == kNoSegment the stripe is the one of the nearest
  // right point within match_radius_px. nullopt when the hypothesis is inconsistent: no
  // stripe there, a stripe nearly parallel to the epipolar line, a correspondence farther
  // than max_disparity_error_px from the prediction, or a right stripe direction that
  // differs by more than max_tangent_angle_deg from the direction the plane predicts (the
  // 3D tangent is the plane's intersection with the plane through the left camera centre
  // and the left stripe's tangent).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): point, plane, then segment.
  std::optional<RightMatch> match_right(std::size_t i, std::size_t plane,
                                        std::int32_t segment) const {
    const std::optional<Vec2>& left_n = left_n_[i];
    if (!left_n) {
      return std::nullopt;
    }
    const std::optional<Vec3> x = on_plane(*left_n, plane);
    if (!x) {
      return std::nullopt;
    }
    const std::optional<Vec2> q = predict_right(*x);
    if (!q) {
      return std::nullopt;
    }
    const std::optional<std::uint32_t> nearest = grid_.nearest(*q, o_.match_radius_px, segment);
    if (!nearest) {
      return std::nullopt;
    }
    const std::uint32_t stripe = right_->points[*nearest].segment;
    // Line through the stripe's points near the prediction (normalized plane): moments about
    // the first point (one pass), then the principal direction of their covariance.
    std::size_t n = 0;
    Vec2 origin;
    double sx = 0;
    double sy = 0;
    double sxx = 0;
    double sxy = 0;
    double syy = 0;
    const double r2 = o_.line_fit_radius_px * o_.line_fit_radius_px;
    grid_.for_each_near(*q, o_.line_fit_radius_px, [&](const PointGrid::Entry& e) {
      const Vec2 d = e.center - *q;
      if (e.segment != stripe || !(dot(d, d) <= r2) || !right_n_[e.index]) {
        return;
      }
      if (n == 0) {
        origin = *right_n_[e.index];
      }
      const Vec2 v = *right_n_[e.index] - origin;
      sx += v.x;
      sy += v.y;
      sxx += v.x * v.x;
      sxy += v.x * v.y;
      syy += v.y * v.y;
      ++n;
    });
    if (n < 2) {
      return std::nullopt;
    }
    const double inv_n = 1.0 / static_cast<double>(n);
    const Vec2 mean = origin + (Vec2{sx, sy} * inv_n);
    const double cxx = sxx - (sx * sx * inv_n);
    const double cxy = sxy - (sx * sy * inv_n);
    const double cyy = syy - (sy * sy * inv_n);
    // u = (cos a, sin a) with tan 2a = 2 cxy / (cxx - cyy), the larger-eigenvalue direction.
    const double h = std::hypot(cxx - cyy, 2.0 * cxy);
    const double cos2 = h > 0 ? (cxx - cyy) / h : 1.0;
    const Vec2 u{std::sqrt(std::max(0.0, 0.5 * (1.0 + cos2))),
                 std::copysign(std::sqrt(std::max(0.0, 0.5 * (1.0 - cos2))), cxy)};
    const Vec3 l = epipolar_line(cal_->right_from_left, *left_n);
    const double ln = std::hypot(l.x, l.y);
    const double along = (l.x * u.x) + (l.y * u.y);
    if (!(ln > 0) || std::abs(along) < ln * sin_min_epipolar_) {
      return std::nullopt;
    }
    const double tau = -((l.x * mean.x) + (l.y * mean.y) + l.z) / along;
    RightMatch m;
    m.normalized = mean + (u * tau);
    m.pixel = normalized_to_pixel(cal_->right, m.normalized);
    m.segment = static_cast<std::int32_t>(stripe);
    if (!(norm(m.pixel - *q) <= o_.max_disparity_error_px)) {
      return std::nullopt;
    }
    // Predicted right stripe direction.
    const StripePoint& lp = left_->points[i];
    const Vec3 tangent_left{-lp.normal.y / cal_->left.fx, lp.normal.x / cal_->left.fy, 0.0};
    const Vec3 view_plane = cross(Vec3{left_n->x, left_n->y, 1.0}, tangent_left);
    const Vec3 t =
        cal_->right_from_left.apply_direction(cross(view_plane, cal_->laser_planes[plane].normal));
    const Vec3 xr = cal_->right_from_left.apply(*x);
    const Vec2 predicted{(t.x * xr.z) - (xr.x * t.z), (t.y * xr.z) - (xr.y * t.z)};
    const double pn = norm(predicted);
    if (!(pn > 0) || std::abs(cross(predicted / pn, u)) > sin_max_tangent_) {
      return std::nullopt;
    }
    return m;
  }

  void reconstruct_segment(std::size_t begin, std::size_t end, Points3D& out,
                           LaserReconStats& stats) {
    const std::size_t planes = cal_->laser_planes.size();
    // The voters: at most max_voters points spread evenly over the segment.
    const std::size_t length = end - begin;
    const std::size_t stride = (length + o_.max_voters - 1) / o_.max_voters;
    const std::size_t count = (length + stride - 1) / stride;
    // matched[k * planes + p]: the right segment matched by voter k on plane p.
    std::vector<std::int32_t> matched(count * planes, kNoSegment);
    std::vector<std::size_t> votes(planes, 0);
    for (std::size_t k = 0; k < count; ++k) {
      for (std::size_t p = 0; p < planes; ++p) {
        const std::optional<RightMatch> m = match_right(begin + (k * stride), p, kNoSegment);
        if (m) {
          matched[(k * planes) + p] = m->segment;
          ++votes[p];
        }
      }
    }
    std::size_t best = 0;
    for (std::size_t p = 1; p < planes; ++p) {
      if (votes[p] > votes[best]) {
        best = p;
      }
    }
    std::size_t runner_up = 0;
    for (std::size_t p = 0; p < planes; ++p) {
      if (p != best) {
        runner_up = std::max(runner_up, votes[p]);
      }
    }
    if (votes[best] == 0 || votes[best] < o_.min_votes ||
        static_cast<double>(votes[best]) < o_.min_vote_fraction * static_cast<double>(count)) {
      ++stats.unmatched_segments;
      return;
    }
    if (static_cast<double>(runner_up) >
        o_.max_runner_up_ratio * static_cast<double>(votes[best])) {
      ++stats.ambiguous_segments;
      return;
    }
    // The right segment most of the best plane's votes landed on.
    std::vector<std::int32_t> segments;
    segments.reserve(votes[best]);
    for (std::size_t k = 0; k < count; ++k) {
      if (matched[(k * planes) + best] != kNoSegment) {
        segments.push_back(matched[(k * planes) + best]);
      }
    }
    std::sort(segments.begin(), segments.end());
    std::int32_t right_segment = segments.front();
    std::size_t run_best = 0;
    for (std::size_t a = 0; a < segments.size();) {
      std::size_t b = a;
      while (b < segments.size() && segments[b] == segments[a]) {
        ++b;
      }
      if (b - a > run_best) {
        run_best = b - a;
        right_segment = segments[a];
      }
      a = b;
    }
    for (std::size_t i = begin; i < end; ++i) {
      reconstruct_point(i, best, right_segment, out, stats);
    }
  }

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): point, plane, then segment.
  void reconstruct_point(std::size_t i, std::size_t plane, std::int32_t right_segment,
                         Points3D& out, LaserReconStats& stats) const {
    const std::optional<Vec2>& left_n = left_n_[i];
    const std::optional<RightMatch> m = match_right(i, plane, right_segment);
    if (!left_n || !m) {
      return;
    }
    Vec3 point;
    if (!triangulate_midpoint(cal_->right_from_left, *left_n, m->normalized, point)) {
      return;
    }
    const double residual = std::abs(cal_->laser_planes[plane].signed_distance(point));
    if (!(residual <= o_.max_plane_distance_mm)) {
      return;
    }
    if (left_markers_.contains(left_->points[i].center) || right_markers_.contains(m->pixel)) {
      ++stats.points_in_markers;
      return;
    }
    out.points.push_back({point, static_cast<std::uint32_t>(plane), residual});
  }

  const StereoCalibration* cal_;
  const Stripes2D* left_;
  const Stripes2D* right_;
  MarkerMask left_markers_;
  MarkerMask right_markers_;
  LaserReconOptions o_;
  double sin_min_epipolar_;
  double sin_max_tangent_;
  std::vector<std::optional<Vec2>> left_n_;
  std::vector<std::optional<Vec2>> right_n_;
  PointGrid grid_;
};

// The outline of a marker on the normalized plane of its camera: the conic x^T q x = 0 of
// homogeneous normalized points x = (u, v, 1), from the pixel ellipse through the local
// (affine) linearization of the distortion at its centre.
struct NormalizedConic {
  Vec2 center;
  Mat3 q;
};

std::optional<NormalizedConic> normalized_conic(const CameraIntrinsics& camera,
                                                const Ellipse2D& e) {
  Result<Vec2> center = pixel_to_normalized(camera, e.center);
  if (!center.ok() || !(e.semi_major > 0) || !(e.semi_minor > 0)) {
    return std::nullopt;
  }
  std::array<double, 4> j{};
  distort(camera.distortion, *center, j);
  // pixel offset = a * normalized offset, a = diag(fx, fy) * j.
  const double a00 = camera.fx * j[0];
  const double a01 = camera.fx * j[1];
  const double a10 = camera.fy * j[2];
  const double a11 = camera.fy * j[3];
  // Pixel ellipse q^T s q = 1 around its centre.
  const double c = std::cos(e.angle);
  const double sn = std::sin(e.angle);
  const double ia = 1.0 / (e.semi_major * e.semi_major);
  const double ib = 1.0 / (e.semi_minor * e.semi_minor);
  const double s00 = (c * c * ia) + (sn * sn * ib);
  const double s01 = c * sn * (ia - ib);
  const double s11 = (sn * sn * ia) + (c * c * ib);
  // m = a^T s a.
  const double t00 = (s00 * a00) + (s01 * a10);
  const double t01 = (s00 * a01) + (s01 * a11);
  const double t10 = (s01 * a00) + (s11 * a10);
  const double t11 = (s01 * a01) + (s11 * a11);
  const double m00 = (a00 * t00) + (a10 * t10);
  const double m01 = (a00 * t01) + (a10 * t11);
  const double m11 = (a01 * t01) + (a11 * t11);
  const Vec2 u = *center;
  const Vec2 mu{(m00 * u.x) + (m01 * u.y), (m01 * u.x) + (m11 * u.y)};
  NormalizedConic out;
  out.center = u;
  out.q(0, 0) = m00;
  out.q(0, 1) = m01;
  out.q(1, 0) = m01;
  out.q(1, 1) = m11;
  out.q(0, 2) = -mu.x;
  out.q(2, 0) = -mu.x;
  out.q(1, 2) = -mu.y;
  out.q(2, 1) = -mu.y;
  out.q(2, 2) = dot(u, mu) - 1.0;
  return out;
}

// The two normals of the planes that cut the cone of `q` in a circle. With q's eigenvalues
// l1 >= l2 >= l3, q - l2 I = n v^T + v n^T for the plane normal n, so n and v are
// sqrt(l1 - l2) e1 +- sqrt(l2 - l3) e3 (unit length).
std::array<Vec3, 2> circle_normals(const Mat3& q) {
  const SymmetricEigen3 eigen = symmetric_eigen(q);
  const Vec3 e1{eigen.vectors(0, 0), eigen.vectors(1, 0), eigen.vectors(2, 0)};
  const Vec3 e3{eigen.vectors(0, 2), eigen.vectors(1, 2), eigen.vectors(2, 2)};
  const double a = std::sqrt(std::max(0.0, eigen.values.x - eigen.values.y));
  const double b = std::sqrt(std::max(0.0, eigen.values.y - eigen.values.z));
  return {normalized((e1 * a) + (e3 * b)), normalized((e1 * a) - (e3 * b))};
}

// The image of the circle's centre: the pole of the plane's vanishing line (normal n) with
// respect to the conic. nullopt when degenerate.
std::optional<Vec2> circle_center(const Mat3& q, Vec3 n) {
  Mat3 inverse;
  if (!invert(q, inverse)) {
    return std::nullopt;
  }
  const Vec3 c = inverse * n;
  if (!(std::abs(c.z) > 0)) {
    return std::nullopt;
  }
  return Vec2{c.x / c.z, c.y / c.z};
}

// The projections of the marker's centre in both images: the ellipse centres corrected for
// the perspective bias of a tilted disc. Each image's conic gives two candidate disc normals;
// the pair that agrees best across the cameras is used. nullopt when either conic is
// degenerate (the caller keeps the ellipse centres).
std::optional<std::pair<Vec2, Vec2>> disc_centers(const StereoCalibration& cal,
                                                  const Ellipse2D& left, const Ellipse2D& right) {
  const std::optional<NormalizedConic> l = normalized_conic(cal.left, left);
  const std::optional<NormalizedConic> r = normalized_conic(cal.right, right);
  if (!l || !r) {
    return std::nullopt;
  }
  const std::array<Vec3, 2> nl = circle_normals(l->q);
  const std::array<Vec3, 2> nr = circle_normals(r->q);
  const Mat3 left_from_right = transpose(cal.right_from_left.rotation);
  double best = -1;
  std::size_t bi = 0;
  std::size_t bk = 0;
  for (std::size_t i = 0; i < 2; ++i) {
    for (std::size_t k = 0; k < 2; ++k) {
      const double agreement = std::abs(dot(nl[i], left_from_right * nr[k]));
      if (agreement > best) {
        best = agreement;
        bi = i;
        bk = k;
      }
    }
  }
  const std::optional<Vec2> cl = circle_center(l->q, nl[bi]);
  const std::optional<Vec2> cr = circle_center(r->q, nr[bk]);
  if (!cl || !cr) {
    return std::nullopt;
  }
  return std::make_pair(*cl, *cr);
}

// Distance of the right normalized point from the left one's epipolar line, in right pixels
// (normalized distance times fx; the distortion is already removed).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): left, then right.
double epipolar_distance_px(const StereoCalibration& cal, Vec2 left, Vec2 right) noexcept {
  const Vec3 l = epipolar_line(cal.right_from_left, left);
  const double ln = std::hypot(l.x, l.y);
  return ln > 0 ? std::abs((l.x * right.x) + (l.y * right.y) + l.z) / ln * cal.right.fx
                : std::numeric_limits<double>::infinity();
}

// Whether an ellipse of semi-major axis `e.semi_major` px fits a disc of the configured
// diameter centred at `c` (camera frame): the image scale is f / z across the viewing
// direction and up to f / (z cos theta) along it (theta the angle off the optical axis), so
// the implied radius semi_major z / f lies between r and r / cos theta, within the tolerance.
bool plausible_size(const CameraIntrinsics& camera, const Ellipse2D& e, Vec3 c,
                    const MarkerReconOptions& o) noexcept {
  const double distance = norm(c);
  if (!(c.z > 0) || !(distance > 0)) {
    return false;
  }
  const double radius = 0.5 * o.marker_diameter_mm;
  const double implied = e.semi_major * c.z / std::max(camera.fx, camera.fy);
  const double cos_theta = c.z / distance;
  return implied >= radius * (1.0 - o.max_size_error) &&
         implied <= radius * (1.0 + o.max_size_error) / cos_theta;
}

bool positive(double v) noexcept {
  return v > 0 && std::isfinite(v);
}

// lo <= v <= hi (false for NaN).
bool in_range(double v, double lo, double hi) noexcept {
  return v >= lo && v <= hi;
}

}  // namespace

Status validate_laser_recon_options(const LaserReconOptions& o) {
  if (!positive(o.min_depth_mm) || !(o.max_depth_mm > o.min_depth_mm) ||
      !positive(o.match_radius_px) || !in_range(o.min_vote_fraction, 0, 1) || o.max_voters == 0 ||
      !in_range(o.max_runner_up_ratio, 0, 1) || o.max_runner_up_ratio == 1 ||
      !positive(o.line_fit_radius_px) || !in_range(o.min_epipolar_angle_deg, 0, 90) ||
      o.min_epipolar_angle_deg == 90 || !positive(o.max_disparity_error_px) ||
      !positive(o.max_tangent_angle_deg) || !(o.max_tangent_angle_deg <= 90) ||
      !positive(o.max_plane_distance_mm) || !(o.marker_margin_px >= 0)) {
    return invalid_argument_error("laser reconstruction option out of range");
  }
  return {};
}

Status validate_marker_recon_options(const MarkerReconOptions& o) {
  if (!positive(o.min_depth_mm) || !(o.max_depth_mm > o.min_depth_mm) ||
      !positive(o.max_epipolar_px) || !positive(o.marker_diameter_mm) ||
      !positive(o.max_size_error) || !(o.max_size_error < 1) || !(o.min_residual_gap_px >= 0)) {
    return invalid_argument_error("marker reconstruction option out of range");
  }
  return {};
}

std::optional<std::array<Vec2, 2>> marker_disc_centers(const StereoCalibration& calibration,
                                                       const Ellipse2D& left,
                                                       const Ellipse2D& right) {
  const std::optional<std::pair<Vec2, Vec2>> c = disc_centers(calibration, left, right);
  if (!c) {
    return std::nullopt;
  }
  return std::array<Vec2, 2>{c->first, c->second};
}

bool triangulate_midpoint(const RigidTransform& right_from_left, Vec2 left_normalized,
                          Vec2 right_normalized, Vec3& out) noexcept {
  const Mat3 rt = transpose(right_from_left.rotation);
  const Vec3 c = -(rt * right_from_left.translation);
  const Vec3 dl{left_normalized.x, left_normalized.y, 1.0};
  const Vec3 dr = rt * Vec3{right_normalized.x, right_normalized.y, 1.0};
  const Vec3 w = -c;
  const double a = dot(dl, dl);
  const double b = dot(dl, dr);
  const double cc = dot(dr, dr);
  const double d = dot(dl, w);
  const double e = dot(dr, w);
  const double denominator = (a * cc) - (b * b);
  if (!(denominator > 1e-12 * a * cc)) {
    return false;
  }
  const double s = ((b * e) - (cc * d)) / denominator;
  const double t = ((a * e) - (b * d)) / denominator;
  if (!(s > 0) || !(t > 0)) {
    return false;
  }
  out = ((dl * s) + (c + (dr * t))) * 0.5;
  return true;
}

Status reconstruct_laser(const StereoCalibration& calibration, const Stripes2D& left,
                         const Stripes2D& right, const Markers2D& markers,
                         const LaserReconOptions& options, Points3D& out, LaserReconStats* stats) {
  FE_RETURN_IF_ERROR(validate_laser_recon_options(options));
  if (left.camera != kLeftCamera || right.camera != kRightCamera) {
    return invalid_argument_error("laser reconstruction needs the left and the right stripes");
  }
  if (!same_size(calibration.left, left) || !same_size(calibration.right, right)) {
    return invalid_argument_error("stripe image size differs from the calibration");
  }
  if (calibration.laser_planes.empty()) {
    return invalid_argument_error("calibration has no laser plane");
  }
  out.frame = left.frame;
  out.points.clear();
  LaserReconStats local;
  LaserRecon(calibration, left, right, markers, options).run(out, stats ? *stats : local);
  return {};
}

namespace {

// Normalized centres of the ellipses; nullopt where undistortion fails.
std::vector<std::optional<Vec2>> normalized_centers(const CameraIntrinsics& camera,
                                                    const std::vector<Ellipse2D>& ellipses) {
  std::vector<std::optional<Vec2>> n(ellipses.size());
  for (std::size_t i = 0; i < ellipses.size(); ++i) {
    Result<Vec2> r = pixel_to_normalized(camera, ellipses[i].center);
    if (r.ok()) {
      n[i] = *r;
    }
  }
  return n;
}

struct MarkerCandidate {
  std::size_t left = 0;
  std::size_t right = 0;
  Vec3 center;
  double residual = 0;
};

// The pairing of left ellipse i with right ellipse k, when it passes the epipolar, depth and
// size checks.
std::optional<MarkerCandidate> pair_markers(const StereoCalibration& cal, const Markers2D& markers,
                                            const MarkerReconOptions& o, std::size_t i, Vec2 left_n,
                                            std::size_t k, Vec2 right_n) {
  const double residual = epipolar_distance_px(cal, left_n, right_n);
  if (!(residual <= o.max_epipolar_px)) {
    return std::nullopt;
  }
  Vec3 c;
  if (!triangulate_midpoint(cal.right_from_left, left_n, right_n, c) || c.z < o.min_depth_mm ||
      c.z > o.max_depth_mm) {
    return std::nullopt;
  }
  if (!plausible_size(cal.left, markers.left[i], c, o) ||
      !plausible_size(cal.right, markers.right[k], cal.right_from_left.apply(c), o)) {
    return std::nullopt;
  }
  return MarkerCandidate{i, k, c, residual};
}

std::vector<MarkerCandidate> marker_candidates(const StereoCalibration& cal,
                                               const Markers2D& markers,
                                               const MarkerReconOptions& o) {
  const std::vector<std::optional<Vec2>> left_n = normalized_centers(cal.left, markers.left);
  const std::vector<std::optional<Vec2>> right_n = normalized_centers(cal.right, markers.right);
  std::vector<MarkerCandidate> candidates;
  for (std::size_t i = 0; i < left_n.size(); ++i) {
    for (std::size_t k = 0; k < right_n.size(); ++k) {
      const std::optional<Vec2>& l = left_n[i];
      const std::optional<Vec2>& r = right_n[k];
      if (!l || !r) {
        continue;
      }
      if (const std::optional<MarkerCandidate> c = pair_markers(cal, markers, o, i, *l, k, *r)) {
        candidates.push_back(*c);
      }
    }
  }
  return candidates;
}

}  // namespace

Status reconstruct_markers(const StereoCalibration& calibration, const Markers2D& markers,
                           const MarkerReconOptions& options, Markers3D& out) {
  FE_RETURN_IF_ERROR(validate_marker_recon_options(options));
  out.frame = markers.frame;
  out.markers.clear();
  const std::vector<MarkerCandidate> candidates = marker_candidates(calibration, markers, options);
  // A candidate is kept when every other candidate of its left or its right ellipse has an
  // epipolar residual at least min_residual_gap_px larger.
  const auto unambiguous = [&](const MarkerCandidate& c) {
    return std::none_of(candidates.begin(), candidates.end(), [&](const MarkerCandidate& d) {
      return &d != &c && (d.left == c.left || d.right == c.right) &&
             d.residual < c.residual + options.min_residual_gap_px;
    });
  };
  for (const MarkerCandidate& c : candidates) {
    if (!unambiguous(c)) {
      continue;
    }
    Vec3 center = c.center;
    double residual = c.residual;
    const std::optional<std::pair<Vec2, Vec2>> corrected =
        disc_centers(calibration, markers.left[c.left], markers.right[c.right]);
    Vec3 refined;
    if (corrected && triangulate_midpoint(calibration.right_from_left, corrected->first,
                                          corrected->second, refined)) {
      center = refined;
      residual = epipolar_distance_px(calibration, corrected->first, corrected->second);
    }
    out.markers.push_back({center, markers.left[c.left], markers.right[c.right], residual});
  }
  return {};
}

}  // namespace fe::scanner
