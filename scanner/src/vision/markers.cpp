#include "flowengine_scanner/markers.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

#include "flowengine/status.h"

#include "flowengine_scanner/image.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/parallel.h"
#include "flowengine_scanner/payloads.h"
#include "image_sampling.h"

namespace fe::scanner {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kMaxBlock = 16;
constexpr std::size_t kMinRays = 24;
constexpr std::size_t kMaxRays = 720;
constexpr std::size_t kMinEdgePoints = 8;
constexpr double kWalkStep = 1.0;
constexpr double kRefineStep = 0.125;
// Around the first dark sample r0 of a ray: the inner level is sampled kInnerOffset px before
// it, the outside range starts kOuterStart px after it (past the edge's blur).
constexpr double kInnerOffset = 3.5;
constexpr double kOuterStart = 1.5;
constexpr double kEdgeHalfWindow = 1.5;
constexpr int kEdgeIterations = 3;
constexpr double kClearStep = 0.5;
// Robust sigma from the median absolute residual of a Gaussian.
constexpr double kMadToSigma = 1.4826;
constexpr double kOutlierSigmas = 3.0;
constexpr double kMinOutlierDistance = 0.05;

using Vector5 = std::array<double, 5>;
using Matrix5 = std::array<Vector5, 5>;

// Solves m x = b by Gaussian elimination with partial pivoting; false when singular.
bool solve5(Matrix5 m, Vector5 b, Vector5& x) {
  constexpr std::size_t kN = 5;
  for (std::size_t col = 0; col < kN; ++col) {
    std::size_t pivot = col;
    for (std::size_t r = col + 1; r < kN; ++r) {
      if (std::abs(m[r][col]) > std::abs(m[pivot][col])) {
        pivot = r;
      }
    }
    if (!(std::abs(m[pivot][col]) > 1e-12)) {
      return false;
    }
    std::swap(m[pivot], m[col]);
    std::swap(b[pivot], b[col]);
    for (std::size_t r = col + 1; r < kN; ++r) {
      const double f = m[r][col] / m[col][col];
      for (std::size_t c = col; c < kN; ++c) {
        m[r][c] -= f * m[col][c];
      }
      b[r] -= f * b[col];
    }
  }
  for (std::size_t i = kN; i-- > 0;) {
    double s = b[i];
    for (std::size_t c = i + 1; c < kN; ++c) {
      s -= m[i][c] * x[c];
    }
    x[i] = s / m[i][i];
  }
  return true;
}

// A x^2 + B xy + C y^2 + D x + E y + F = 0 on normalised coordinates.
struct Conic {
  double a = 0;
  double b = 0;
  double c = 0;
  double d = 0;
  double e = 0;
  double f = 0;

  double value(Vec2 p) const noexcept {
    return (a * p.x * p.x) + (b * p.x * p.y) + (c * p.y * p.y) + (d * p.x) + (e * p.y) + f;
  }
  Vec2 gradient(Vec2 p) const noexcept {
    return {(2.0 * a * p.x) + (b * p.y) + d, (b * p.x) + (2.0 * c * p.y) + e};
  }
  // Sampson (first-order geometric) distance.
  double distance(Vec2 p) const noexcept {
    const Vec2 g = gradient(p);
    const double gn = norm(g);
    return gn > 0 ? std::abs(value(p)) / gn : 0.0;
  }
};

// Weighted least squares with A + C = 1 over the points whose `use` flag is set.
bool fit_conic(const std::vector<Vec2>& q, const std::vector<double>& w,
               const std::vector<bool>& use, Conic& out) {
  Matrix5 m{};
  Vector5 rhs{};
  for (std::size_t i = 0; i < q.size(); ++i) {
    if (!use[i]) {
      continue;
    }
    const double x = q[i].x;
    const double y = q[i].y;
    const Vector5 r{(x * x) - (y * y), x * y, x, y, 1.0};
    const double t = -(y * y);
    for (std::size_t j = 0; j < r.size(); ++j) {
      for (std::size_t k = 0; k < r.size(); ++k) {
        m[j][k] += w[i] * r[j] * r[k];
      }
      rhs[j] += w[i] * r[j] * t;
    }
  }
  Vector5 x{};
  if (!solve5(m, rhs, x)) {
    return false;
  }
  out = {x[0], x[1], 1.0 - x[0], x[2], x[3], x[4]};
  return true;
}

// Geometry of an ellipse conic (normalised coordinates); false for another conic. With
// A + C = 1 and 4AC - B^2 > 0 both eigenvalues of [[A, B/2], [B/2, C]] are positive.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): outputs major, minor, then angle.
bool conic_to_ellipse(const Conic& k, Vec2& center, double& major, double& minor, double& angle) {
  const double det = (4.0 * k.a * k.c) - (k.b * k.b);
  if (!(det > 0)) {
    return false;
  }
  center = {((k.b * k.e) - (2.0 * k.c * k.d)) / det, ((k.b * k.d) - (2.0 * k.a * k.e)) / det};
  const double f0 = k.value(center);
  const double mean = 0.5 * (k.a + k.c);
  const double root = std::sqrt((0.25 * (k.a - k.c) * (k.a - k.c)) + (0.25 * k.b * k.b));
  const double l_small = mean - root;
  const double l_large = mean + root;
  if (!(l_small > 0) || !(f0 < 0)) {
    return false;
  }
  major = std::sqrt(-f0 / l_small);
  minor = std::sqrt(-f0 / l_large);
  // The major axis is the eigenvector of l_small: the better conditioned of two forms.
  Vec2 v{0.5 * k.b, l_small - k.a};
  const Vec2 alt{l_small - k.c, 0.5 * k.b};
  if (dot(alt, alt) > dot(v, v)) {
    v = alt;
  }
  angle = dot(v, v) > 0 ? std::atan2(v.y, v.x) : 0.0;
  if (angle > 0.5 * kPi) {
    angle -= kPi;
  } else if (angle <= -0.5 * kPi) {
    angle += kPi;
  }
  return true;
}

struct Component {
  std::vector<std::uint32_t> cells;
  int min_x = 0;
  int min_y = 0;
  int max_x = 0;
  int max_y = 0;
};

#ifdef __ARM_NEON
// The minima of 16 consecutive groups of `block` bytes (a power of two up to 16) at `p`, in
// order: log2(block) rounds of pairwise minima.
uint8x16_t group_min16(const std::uint8_t* p, int block) {
  std::array<uint8x16_t, kMaxBlock> v{};
  for (int i = 0; i < block; ++i) {
    v[static_cast<std::size_t>(i)] = vld1q_u8(p + (static_cast<std::ptrdiff_t>(i) * 16));
  }
  for (int n = block; n > 1; n /= 2) {
    for (int i = 0; i < n / 2; ++i) {
      const auto j = static_cast<std::size_t>(i);
      v[j] = vpminq_u8(v[2 * j], v[(2 * j) + 1]);
    }
  }
  return v[0];
}
#endif

// Cell (x, y) is set when every pixel of its block reaches the threshold. `simd` false
// forces the scalar path; both give the same cells.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): block, threshold, columns, row range.
void downsample_rows(const GrayImageView& image, int block, std::uint8_t threshold, int columns,
                     int cy0, int cy1, std::vector<std::uint8_t>& cells, bool simd) {
  std::vector<std::uint8_t> column_min(static_cast<std::size_t>(columns * block));
  const auto ublock = static_cast<std::size_t>(block);
#ifdef __ARM_NEON
  // Groups of 16 cells take 16 * block bytes of column minima.
  const bool pairwise = simd && (block & (block - 1)) == 0;
#else
  (void)simd;
#endif
  for (int cy = cy0; cy < cy1; ++cy) {
    std::fill(column_min.begin(), column_min.end(), std::uint8_t{255});
    for (int r = 0; r < block; ++r) {
      const std::uint8_t* row = image.row((cy * block) + r);
      for (std::size_t x = 0; x < column_min.size(); ++x) {
        column_min[x] = std::min(column_min[x], row[x]);
      }
    }
    std::uint8_t* out =
        cells.data() + (static_cast<std::size_t>(cy) * static_cast<std::size_t>(columns));
    int cx = 0;
#ifdef __ARM_NEON
    if (pairwise) {
      const uint8x16_t t = vdupq_n_u8(threshold);
      const uint8x16_t one = vdupq_n_u8(1);
      for (; cx + 16 <= columns; cx += 16) {
        const uint8x16_t m =
            group_min16(column_min.data() + (static_cast<std::size_t>(cx) * ublock), block);
        vst1q_u8(out + cx, vandq_u8(vcgeq_u8(m, t), one));
      }
    }
#endif
    for (; cx < columns; ++cx) {
      std::uint8_t m = 255;
      for (std::size_t i = 0; i < ublock; ++i) {
        m = std::min(m, column_min[(static_cast<std::size_t>(cx) * ublock) + i]);
      }
      out[cx] = m >= threshold ? 1 : 0;
    }
  }
}

// The 8-connected component of foreground cell `start` (cells: 1 = foreground, 2 = taken);
// marks its cells taken and keeps at most max_cells + 1 cell indices.
// NOLINTBEGIN(bugprone-easily-swappable-parameters): grid size, then cell.
Component flood(std::vector<std::uint8_t>& cells, int columns, int rows, std::size_t start,
                std::size_t max_cells, std::vector<std::uint32_t>& stack) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  Component c;
  c.min_x = c.max_x = static_cast<int>(start % static_cast<std::size_t>(columns));
  c.min_y = c.max_y = static_cast<int>(start / static_cast<std::size_t>(columns));
  cells[start] = 2;
  stack.assign(1, static_cast<std::uint32_t>(start));
  while (!stack.empty()) {
    const std::uint32_t i = stack.back();
    stack.pop_back();
    const auto x = static_cast<int>(i % static_cast<std::uint32_t>(columns));
    const auto y = static_cast<int>(i / static_cast<std::uint32_t>(columns));
    if (c.cells.size() <= max_cells) {
      c.cells.push_back(i);
    }
    c.min_x = std::min(c.min_x, x);
    c.max_x = std::max(c.max_x, x);
    c.min_y = std::min(c.min_y, y);
    c.max_y = std::max(c.max_y, y);
    for (int d = 0; d < 9; ++d) {
      const int nx = x + (d % 3) - 1;
      const int ny = y + (d / 3) - 1;
      if (nx < 0 || ny < 0 || nx >= columns || ny >= rows) {
        continue;
      }
      const std::size_t n = (static_cast<std::size_t>(ny) * static_cast<std::size_t>(columns)) +
                            static_cast<std::size_t>(nx);
      if (cells[n] == 1) {
        cells[n] = 2;
        stack.push_back(static_cast<std::uint32_t>(n));
      }
    }
  }
  return c;
}

std::vector<Component> components(std::vector<std::uint8_t>& cells, int columns, int rows,
                                  std::size_t max_cells) {
  std::vector<Component> out;
  std::vector<std::uint32_t> stack;
  for (std::size_t start = 0; start < cells.size(); ++start) {
    if (cells[start] == 1) {
      out.push_back(flood(cells, columns, rows, start, max_cells, stack));
    }
  }
  return out;
}

// What a ray from the component centre sees: the first sample below the threshold (r0), the
// level just inside it, and the mean and maximum of the outside range [r0 + kOuterStart,
// r0 + kOuterStart + clear_distance]. Invalid when there is no dark sample or a sample would
// leave the image.
struct RayProbe {
  bool valid = false;
  Vec2 direction;
  double r0 = 0;
  double inner = 0;
  double outer = 0;
  double outer_min = 0;
  double outer_max = 0;
};

bool inside(const GrayImageView& image, Vec2 p) noexcept {
  return p.x >= 0 && p.y >= 0 && p.x <= image.width - 1 && p.y <= image.height - 1;
}

// Samples taken per batch of sample_ray() calls.
constexpr std::size_t kBatch = 16;

// The first sample of the walk from r_start to r_end (kWalkStep steps) below `threshold`;
// -1 when there is none or the walk leaves the image first. It samples kWalkBatch steps
// ahead (positions outside the image clamp) and checks them in order.
// NOLINTBEGIN(bugprone-easily-swappable-parameters): walk from r_start to r_end.
double first_dark(const GrayImageView& image, double threshold, Vec2 c, Vec2 u, double r_start,
                  double r_end, bool simd) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  constexpr std::size_t kWalkBatch = 4;
  std::array<double, kWalkBatch> rs{};
  std::array<double, kWalkBatch> vs{};
  for (int step = 0;; step += static_cast<int>(kWalkBatch)) {
    std::size_t n = 0;
    for (; n < kWalkBatch; ++n) {
      const double r = r_start + ((step + static_cast<int>(n)) * kWalkStep);
      if (r > r_end) {
        break;
      }
      rs[n] = r;
    }
    detail::sample_ray(image, c, u, rs.data(), n, vs.data(), simd);
    for (std::size_t i = 0; i < n; ++i) {
      if (!inside(image, c + (u * rs[i]))) {
        return -1;
      }
      if (vs[i] < threshold) {
        return rs[i];
      }
    }
    if (n < kWalkBatch) {
      return -1;
    }
  }
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters): walk from r_start to r_end.
RayProbe probe_ray(const GrayImageView& image, const MarkerDetectorOptions& o, Vec2 c, Vec2 u,
                   double r_start, double r_end, bool simd) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  RayProbe p;
  p.direction = u;
  const double r0 = first_dark(image, o.threshold, c, u, r_start, r_end, simd);
  const double outer_end = r0 + kOuterStart + o.clear_distance;
  if (r0 < kInnerOffset + (2 * kClearStep) || !inside(image, c + (u * outer_end))) {
    return p;
  }
  p.r0 = r0;
  std::array<double, kBatch> rs{};
  std::array<double, kBatch> vs{};
  rs[0] = r0 - kInnerOffset;
  rs[1] = r0 - kInnerOffset - kClearStep;
  rs[2] = r0 - kInnerOffset - (2 * kClearStep);
  detail::sample_ray(image, c, u, rs.data(), 3, vs.data(), simd);
  p.inner = (vs[0] + vs[1] + vs[2]) / 3.0;
  double sum = 0;
  int n = 0;
  p.outer_min = 255;
  for (int step = 0;;) {
    std::size_t count = 0;
    for (; count < kBatch; ++count) {
      const double r = r0 + kOuterStart + ((step + static_cast<int>(count)) * kClearStep);
      if (r > outer_end) {
        break;
      }
      rs[count] = r;
    }
    detail::sample_ray(image, c, u, rs.data(), count, vs.data(), simd);
    for (std::size_t i = 0; i < count; ++i) {
      const double v = vs[i];
      sum += v;
      p.outer_min = std::min(p.outer_min, v);
      p.outer_max = std::max(p.outer_max, v);
      ++n;
    }
    if (count < kBatch) {
      break;
    }
    step += static_cast<int>(count);
  }
  p.outer = sum / n;
  p.valid = true;
  return p;
}

// The edge position on the ray: the centroid of the intensity drop -dI/dr over a window of
// +-kEdgeHalfWindow px centred on the edge (re-centred twice from the probe's first dark
// sample). For a symmetric edge blur (anti-aliasing, optics, interpolation) the centroid is
// the edge, and a linear background trend across the window (a stripe's flank, shading)
// cancels to first order because the window is centred.
struct EdgeSample {
  bool valid = false;
  Vec2 point;
  // The intensity drop across the window and its standard deviation along the ray (px).
  double drop = 0;
  double spread = 0;
};

constexpr std::size_t kRefineSteps = 24;
static_assert(static_cast<double>(kRefineSteps) * kRefineStep == 2.0 * kEdgeHalfWindow);

EdgeSample refine_edge(const GrayImageView& image, Vec2 c, const RayProbe& p, bool simd) {
  EdgeSample e;
  double center = p.r0 - (0.5 * kWalkStep);
  std::array<double, kRefineSteps + 1> rs{};
  std::array<double, kRefineSteps + 1> vs{};
  for (int iteration = 0; iteration < kEdgeIterations; ++iteration) {
    const double a = center - kEdgeHalfWindow;
    rs[0] = a;
    for (std::size_t i = 1; i <= kRefineSteps; ++i) {
      rs[i] = a + (static_cast<int>(i) * kRefineStep);
    }
    detail::sample_ray(image, c, p.direction, rs.data(), rs.size(), vs.data(), simd);
    double previous = vs[0];
    double sum_w = 0;
    double sum_wr = 0;
    double sum_wrr = 0;
    for (std::size_t i = 1; i <= kRefineSteps; ++i) {
      const double r = a + (static_cast<int>(i) * kRefineStep) - (0.5 * kRefineStep);
      const double drop = previous - vs[i];
      sum_w += drop;
      sum_wr += drop * r;
      sum_wrr += drop * r * r;
      previous = vs[i];
    }
    if (!(sum_w > 0)) {
      return e;
    }
    center = sum_wr / sum_w;
    e.drop = sum_w;
    e.spread = std::sqrt(std::max(0.0, (sum_wrr / sum_w) - (center * center)));
  }
  e.valid = true;
  e.point = c + (p.direction * center);
  return e;
}

// Centre (px) and mean level of a component's cells.
struct ComponentLevel {
  Vec2 center;
  double level = 0;
};

// NOLINTBEGIN(bugprone-easily-swappable-parameters): block size, then grid columns.
ComponentLevel component_level(const GrayImageView& image, int block, int columns,
                               const Component& comp) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  const int b = block;
  double sx = 0;
  double sy = 0;
  double level = 0;
  for (const std::uint32_t i : comp.cells) {
    const auto cx = static_cast<int>(i % static_cast<std::uint32_t>(columns));
    const auto cy = static_cast<int>(i / static_cast<std::uint32_t>(columns));
    sx += cx;
    sy += cy;
    double block_sum = 0;
    for (int y = 0; y < b; ++y) {
      const std::uint8_t* row = image.row((cy * b) + y) + (static_cast<std::ptrdiff_t>(cx) * b);
      for (int x = 0; x < b; ++x) {
        block_sum += row[x];
      }
    }
    level += block_sum / (b * b);
  }
  const auto n = static_cast<double>(comp.cells.size());
  const double half = 0.5 * (b - 1);
  return {{((sx / n) * b) + half, ((sy / n) * b) + half}, level / n};
}

// The median of `v` (reordered); v is not empty.
double median_of(std::vector<double>& v) {
  std::nth_element(v.begin(), v.begin() + static_cast<std::ptrdiff_t>(v.size() / 2), v.end());
  return v[v.size() / 2];
}

// Rays whose edge must not be used: the rays with a bright or uneven outside, an edge that is
// too wide or too weak, and the rays within reject_spread px of rim of them (light next to the
// rim reaches the edges of the neighbouring rays too, a stripe's flank).
// NOLINTBEGIN(bugprone-easily-swappable-parameters): levels (DN), then lengths (px).
std::vector<std::uint8_t> rejected_rays(const RayProbe* probes, const EdgeSample* samples,
                                        std::size_t rays, const MarkerDetectorOptions& o,
                                        double background, double height, double spread_limit,
                                        double perimeter) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  const double bright_limit = background + (o.background_tolerance * height);
  const auto spread = static_cast<std::size_t>(
      std::ceil(o.reject_spread / (perimeter / static_cast<double>(rays))));
  std::vector<std::uint8_t> rejected(rays, 0);
  for (std::size_t k = 0; k < rays; ++k) {
    const RayProbe& p = probes[k];
    const EdgeSample& e = samples[k];
    const bool bright =
        p.valid &&
        (p.outer_max > bright_limit || p.outer_max - p.outer_min > o.flatness_tolerance * height ||
         (e.valid &&
          (e.spread > spread_limit || e.drop < o.min_drop_fraction * (p.inner - p.outer))));
    if (!bright) {
      continue;
    }
    for (std::size_t d = 0; d <= std::min(spread, rays / 2); ++d) {
      rejected[(k + d) % rays] = 1;
      rejected[(k + rays - d) % rays] = 1;
    }
  }
  return rejected;
}

constexpr std::size_t kMinEllipsePoints = 6;

// One robust reweighting step of the ellipse fit: points whose distance from `conic` (px,
// `scale` px per unit) exceeds kOutlierSigmas robust sigmas (median absolute residual of the
// points in use) are dropped, and every point gets the weight 1 / |gradient|^2 (the
// algebraic residual scaled to a geometric one). Returns the number of points in use.
std::size_t reweight(const std::vector<Vec2>& q, double scale, const Conic& conic,
                     std::vector<double>& w, std::vector<bool>& use) {
  std::vector<double> residuals(q.size());
  std::vector<double> sorted;
  for (std::size_t i = 0; i < q.size(); ++i) {
    residuals[i] = conic.distance(q[i]) * scale;
    if (use[i]) {
      sorted.push_back(residuals[i]);
    }
  }
  const double sigma = kMadToSigma * median_of(sorted);
  const double limit = std::max(kOutlierSigmas * sigma, kMinOutlierDistance);
  std::size_t used = 0;
  for (std::size_t i = 0; i < q.size(); ++i) {
    use[i] = residuals[i] <= limit;
    used += use[i] ? 1 : 0;
    const Vec2 g = conic.gradient(q[i]);
    const double g2 = dot(g, g);
    w[i] = g2 > 0 ? 1.0 / g2 : 0.0;
  }
  return used;
}

// A candidate component's rays: their origin (the centre of its cells), how far they walk,
// how many there are and where they start in the frame's ray arrays.
struct RaySet {
  ComponentLevel level;
  double r_start = 0;
  double r_end = 0;
  double perimeter = 0;
  std::size_t first = 0;
  std::size_t rays = 0;
};

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): block size, then grid columns.
RaySet ray_set(const GrayImageView& image, int block, int columns, const Component& comp) {
  const int b = block;
  RaySet s;
  s.level = component_level(image, b, columns, comp);
  const auto n = static_cast<double>(comp.cells.size());
  // Search radius: the component's bounding box plus a block, and the clearance check.
  const double extent_x = (comp.max_x - comp.min_x + 1) * b;
  const double extent_y = (comp.max_y - comp.min_y + 1) * b;
  s.r_end = (0.5 * std::hypot(extent_x, extent_y)) + b + kOuterStart;
  // Start the walk inside the eroded core (half the radius of a disc of the cells' area).
  s.r_start = 0.5 * std::sqrt(n * b * b / kPi);
  s.perimeter = kPi * (extent_x + extent_y);
  s.rays = std::clamp(static_cast<std::size_t>(std::ceil(s.perimeter)), kMinRays, kMaxRays);
  return s;
}

// Ray k of a set: its probe, and its edge when the probe is valid.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): ray index, then outputs.
void trace_ray(const GrayImageView& image, const MarkerDetectorOptions& o, const RaySet& s,
               std::size_t k, RayProbe& probe, EdgeSample& sample, bool simd) {
  const double a = 2.0 * kPi * static_cast<double>(k) / static_cast<double>(s.rays);
  probe = probe_ray(image, o, s.level.center, {std::cos(a), std::sin(a)}, s.r_start, s.r_end, simd);
  sample = probe.valid ? refine_edge(image, s.level.center, probe, simd) : EdgeSample{};
}

// Fits the marker of a traced ray set; false when it is rejected.
bool fit_rays(const MarkerDetectorOptions& o, const RaySet& s, const RayProbe* probes,
              const EdgeSample* samples, Ellipse2D& out) {
  const std::size_t rays = s.rays;
  std::vector<double> outers;
  outers.reserve(rays);
  for (std::size_t k = 0; k < rays; ++k) {
    if (probes[k].valid) {
      outers.push_back(probes[k].outer);
    }
  }
  if (outers.size() < kMinEdgePoints) {
    return false;
  }
  // The marker's background: the median outer level. A ray whose outside is brighter than it
  // by more than the tolerance has a stripe or another bright structure next to the rim.
  const double background = median_of(outers);
  const double height = s.level.level - background;
  if (!(height > 0)) {
    return false;
  }
  std::vector<double> spreads;
  spreads.reserve(rays);
  for (std::size_t k = 0; k < rays; ++k) {
    if (samples[k].valid) {
      spreads.push_back(samples[k].spread);
    }
  }
  if (spreads.size() < kMinEdgePoints) {
    return false;
  }
  const double spread_limit = o.max_spread_ratio * median_of(spreads);
  const std::vector<std::uint8_t> rejected =
      rejected_rays(probes, samples, rays, o, background, height, spread_limit, s.perimeter);
  std::vector<Vec2> edges;
  edges.reserve(rays);
  for (std::size_t k = 0; k < rays; ++k) {
    const RayProbe& p = probes[k];
    if (p.valid && samples[k].valid && rejected[k] == 0 &&
        p.inner - p.outer >= o.min_edge_contrast * height) {
      edges.push_back(samples[k].point);
    }
  }
  const double min_edges = o.min_coverage * static_cast<double>(rays);
  Ellipse2D e;
  if (edges.size() < kMinEdgePoints || static_cast<double>(edges.size()) < min_edges ||
      !fit_ellipse(edges, e) || static_cast<double>(e.edge_points) < min_edges) {
    return false;
  }
  if (e.semi_minor < o.min_semi_minor || e.semi_minor < o.min_axis_ratio * e.semi_major ||
      e.residual > o.max_residual || norm(e.center - s.level.center) > s.r_end) {
    return false;
  }
  out = e;
  return true;
}

// Rays per task of the tracing phase: small tasks keep the threads balanced when one marker
// has many more rays than the others.
constexpr std::size_t kRaysPerTask = 48;

}  // namespace

bool fit_ellipse(const std::vector<Vec2>& points, Ellipse2D& out, int iterations) {
  if (points.size() < kMinEllipsePoints) {
    return false;
  }
  Vec2 mean;
  for (const Vec2& p : points) {
    mean = mean + p;
  }
  mean = mean / static_cast<double>(points.size());
  double spread = 0;
  for (const Vec2& p : points) {
    spread += dot(p - mean, p - mean);
  }
  const double scale = std::sqrt(spread / static_cast<double>(points.size()));
  if (!(scale > 0)) {
    return false;
  }
  std::vector<Vec2> q;
  q.reserve(points.size());
  for (const Vec2& p : points) {
    q.push_back((p - mean) / scale);
  }
  std::vector<double> w(q.size(), 1.0);
  std::vector<bool> use(q.size(), true);
  Conic conic;
  if (!fit_conic(q, w, use, conic)) {
    return false;
  }
  for (int it = 0; it < iterations; ++it) {
    if (reweight(q, scale, conic, w, use) < kMinEllipsePoints || !fit_conic(q, w, use, conic)) {
      return false;
    }
  }
  Vec2 center;
  double major = 0;
  double minor = 0;
  double angle = 0;
  if (!conic_to_ellipse(conic, center, major, minor, angle)) {
    return false;
  }
  double sum2 = 0;
  std::size_t used = 0;
  for (std::size_t i = 0; i < q.size(); ++i) {
    if (use[i]) {
      const double r = conic.distance(q[i]) * scale;
      sum2 += r * r;
      ++used;
    }
  }
  out.center = mean + (center * scale);
  out.semi_major = major * scale;
  out.semi_minor = minor * scale;
  out.angle = angle;
  out.residual = used > 0 ? std::sqrt(sum2 / static_cast<double>(used)) : 0.0;
  out.edge_points = static_cast<std::uint32_t>(used);
  return std::isfinite(out.center.x) && std::isfinite(out.center.y) &&
         std::isfinite(out.semi_major) && std::isfinite(out.semi_minor);
}

bool inside_ellipse(const Ellipse2D& e, Vec2 p, double margin) noexcept {
  const double a = e.semi_major + margin;
  const double b = e.semi_minor + margin;
  if (!(a > 0) || !(b > 0)) {
    return false;
  }
  const Vec2 d = p - e.center;
  const double reach = std::max(a, b);
  if (dot(d, d) > reach * reach) {
    return false;  // outside the bounding circle; skips the trigonometry
  }
  const double c = std::cos(e.angle);
  const double s = std::sin(e.angle);
  const double u = (d.x * c) + (d.y * s);
  const double v = (-d.x * s) + (d.y * c);
  return ((u * u) / (a * a)) + ((v * v) / (b * b)) <= 1.0;
}

Status validate_marker_options(const MarkerDetectorOptions& o) {
  if (o.threshold < 1 || o.threshold > 255 || o.block < 1 || o.block > kMaxBlock || o.bands == 0 ||
      o.min_cells == 0 || o.max_cells < o.min_cells) {
    return invalid_argument_error(
        "markers: threshold must be in [1, 255], block in [1, 16], bands >= 1, "
        "1 <= min_cells <= max_cells");
  }
  // In [0, 1]; false for NaN.
  const auto fraction = [](double v) { return v >= 0 && v <= 1; };
  if (!fraction(o.min_fill) || !fraction(o.min_axis_ratio) || !fraction(o.min_coverage) ||
      !(o.min_semi_minor >= 0) || !(o.max_residual > 0) || !fraction(o.min_edge_contrast) ||
      !(o.clear_distance >= 0) || !(o.background_tolerance > 0) || !(o.reject_spread >= 0) ||
      !(o.flatness_tolerance > 0) || !(o.max_spread_ratio >= 1) || !fraction(o.min_drop_fraction)) {
    return invalid_argument_error("markers: fractions must be in [0, 1], limits positive");
  }
  return {};
}

namespace detail {

Status detect_markers(const GrayImageView& image, const MarkerDetectorOptions& options,
                      std::vector<Ellipse2D>& out, TaskPool* pool, bool simd) {
  FE_RETURN_IF_ERROR(validate_marker_options(options));
  if (image.empty()) {
    return invalid_argument_error("markers: empty image");
  }
  out.clear();
  const int b = options.block;
  const int columns = image.width / b;
  const int rows = image.height / b;
  if (columns < 1 || rows < 1) {
    return {};
  }
  std::vector<std::uint8_t> cells(static_cast<std::size_t>(columns) *
                                  static_cast<std::size_t>(rows));
  const auto threshold = static_cast<std::uint8_t>(options.threshold);
  const std::size_t bands = std::min(options.bands, static_cast<std::size_t>(rows));
  run_tasks(pool, bands, [&](std::size_t band) {
    const auto r = static_cast<std::size_t>(rows);
    downsample_rows(image, b, threshold, columns, static_cast<int>((r * band) / bands),
                    static_cast<int>((r * (band + 1)) / bands), cells, simd);
  });

  std::vector<Component> candidates;
  for (Component& c : components(cells, columns, rows, options.max_cells)) {
    const std::size_t count = c.cells.size();
    const auto box = static_cast<double>((c.max_x - c.min_x + 1) * (c.max_y - c.min_y + 1));
    if (count >= options.min_cells && count <= options.max_cells &&
        static_cast<double>(count) >= options.min_fill * box) {
      candidates.push_back(std::move(c));
    }
  }
  // One task per kRaysPerTask rays of a candidate; the task that finishes a candidate's last
  // rays fits it (the fetch_sub orders the other tasks' rays before the fit).
  std::vector<RaySet> sets(candidates.size());
  std::vector<std::pair<std::size_t, std::size_t>> tasks;  // (candidate, first ray)
  std::size_t total_rays = 0;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    sets[i] = ray_set(image, b, columns, candidates[i]);
    sets[i].first = total_rays;
    total_rays += sets[i].rays;
    for (std::size_t k = 0; k < sets[i].rays; k += kRaysPerTask) {
      tasks.emplace_back(i, k);
    }
  }
  std::vector<RayProbe> probes(total_rays);
  std::vector<EdgeSample> samples(total_rays);
  std::vector<std::atomic<std::size_t>> pending(candidates.size());
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    pending[i].store((sets[i].rays + kRaysPerTask - 1) / kRaysPerTask, std::memory_order_relaxed);
  }
  std::vector<Ellipse2D> fitted(candidates.size());
  std::vector<std::uint8_t> ok(candidates.size(), 0);
  run_tasks(pool, tasks.size(), [&](std::size_t t) {
    const auto [i, first] = tasks[t];
    const RaySet& s = sets[i];
    const std::size_t last = std::min(s.rays, first + kRaysPerTask);
    for (std::size_t k = first; k < last; ++k) {
      trace_ray(image, options, s, k, probes[s.first + k], samples[s.first + k], simd);
    }
    if (pending[i].fetch_sub(1, std::memory_order_acq_rel) == 1) {
      ok[i] = fit_rays(options, s, &probes[s.first], &samples[s.first], fitted[i]) ? 1 : 0;
    }
  });
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    if (ok[i] != 0) {
      out.push_back(fitted[i]);
    }
  }
  return {};
}

}  // namespace detail

Status detect_markers(const GrayImageView& image, const MarkerDetectorOptions& options,
                      std::vector<Ellipse2D>& out, TaskPool* pool) {
  return detail::detect_markers(image, options, out, pool, true);
}

}  // namespace fe::scanner
