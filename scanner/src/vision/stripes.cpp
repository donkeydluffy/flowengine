#include "flowengine_scanner/stripes.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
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
constexpr double kDegree = kPi / 180.0;
constexpr int kMaxRadius = 12;
constexpr std::size_t kMaxTaps = (2 * kMaxRadius) + 1;
constexpr int kMaxMoves = 2;
// Grid cell of the point index (px).
constexpr int kCell = 4;
constexpr double kHalfPixel = 0.5;
constexpr double kOffsetSlack = 1e-9;

// Separable Gaussian-weighted local quadratic fit: f(x0 + k) sampled at k = -r..r gives
// f = sum h0 f, f' = sum h1 f, f'' = sum h2 f (exact for quadratics).
struct Kernels {
  int radius = 0;
  std::array<double, kMaxTaps> h0{};
  std::array<double, kMaxTaps> h1{};
  std::array<double, kMaxTaps> h2{};
};

Kernels make_kernels(double sigma) {
  Kernels k;
  k.radius = std::min(kMaxRadius, static_cast<int>(std::ceil(3.0 * sigma)));
  std::array<double, kMaxTaps> g{};
  double s0 = 0;
  double s2 = 0;
  double s4 = 0;
  for (int tap = 0; tap <= 2 * k.radius; ++tap) {
    const auto idx = static_cast<std::size_t>(tap);
    const double d = tap - k.radius;
    g[idx] = std::exp(-(d * d) / (2.0 * sigma * sigma));
    s0 += g[idx];
    s2 += d * d * g[idx];
    s4 += d * d * d * d * g[idx];
  }
  const double mean2 = s2 / s0;
  const double c2 = 2.0 / (s4 - (mean2 * s2));
  for (int tap = 0; tap <= 2 * k.radius; ++tap) {
    const auto idx = static_cast<std::size_t>(tap);
    const double d = tap - k.radius;
    k.h0[idx] = g[idx] / s0;
    k.h1[idx] = d * g[idx] / s2;
    k.h2[idx] = c2 * ((d * d) - mean2) * g[idx];
  }
  return k;
}

struct Derivatives {
  double i = 0;
  double ix = 0;
  double iy = 0;
  double ixx = 0;
  double ixy = 0;
  double iyy = 0;
};

// Precondition: the window lies inside the image.
Derivatives derivatives(const GrayImageView& image, int x, int y, const Kernels& k) {
  const int r = k.radius;
  Derivatives d;
  for (int ty = 0; ty <= 2 * r; ++ty) {
    const std::uint8_t* row = image.row(y + ty - r) + x - r;
    double a = 0;
    double b = 0;
    double c = 0;
    for (int tx = 0; tx <= 2 * r; ++tx) {
      const auto t = static_cast<std::size_t>(tx);
      const double v = row[tx];
      a += k.h0[t] * v;
      b += k.h1[t] * v;
      c += k.h2[t] * v;
    }
    const auto t = static_cast<std::size_t>(ty);
    d.i += k.h0[t] * a;
    d.ix += k.h0[t] * b;
    d.ixx += k.h0[t] * c;
    d.iy += k.h1[t] * a;
    d.ixy += k.h1[t] * b;
    d.iyy += k.h2[t] * a;
  }
  return d;
}

struct Candidate {
  Vec2 center;
  Vec2 normal;
  double width = 0;
  double strength = 0;
  int px = 0;
  int py = 0;
};

struct Context {
  const GrayImageView* image = nullptr;
  const StripeExtractorOptions* options = nullptr;
  Kernels kernels;
  // Seeds and windows stay this far from the border.
  int margin = 0;
  // false forces the scalar seed scan (tests compare the two).
  bool simd = true;
};

// The stripe point of a Steger response whose centre lies in pixel (x, y): centre offset t
// along the unit normal n (l1 the second derivative across the stripe); false when the
// profile fails the symmetry or width check.
bool stripe_point(const Context& c, int x, int y, const Derivatives& d, Vec2 n, double t, double l1,
                  Candidate& out) {
  const GrayImageView& image = *c.image;
  const StripeExtractorOptions& o = *c.options;
  const Vec2 center{x + (n.x * t), y + (n.y * t)};
  const double peak = d.i + (t * ((d.ix * n.x) + (d.iy * n.y))) + (0.5 * t * t * l1);
  const double a = detail::sample_bilinear(image, center + (n * o.profile_distance));
  const double b = detail::sample_bilinear(image, center - (n * o.profile_distance));
  const double height = peak - (0.5 * (a + b));
  if (!(height > 0) || std::abs(a - b) > o.max_asymmetry * (peak - std::min(a, b))) {
    return false;
  }
  const double width = std::sqrt(height / -l1);
  if (width < o.min_width || width > o.max_width) {
    return false;
  }
  // Normals point to +u (or +v for horizontal stripes) so that they compare by sign.
  if (n.x < 0 || (n.x == 0 && n.y < 0)) {
    n = -n;
  }
  out = {center, n, width, -l1, x, y};
  return true;
}

// Steger at pixel (x, y), moving to the pixel that contains the centre; false when the
// search leaves the valid area, does not settle, or the response fails a shape check.
bool refine(const Context& c, int x, int y, Candidate& out) {
  const GrayImageView& image = *c.image;
  const StripeExtractorOptions& o = *c.options;
  for (int move = 0; move <= kMaxMoves; ++move) {
    if (x < c.margin || y < c.margin || x >= image.width - c.margin ||
        y >= image.height - c.margin) {
      return false;
    }
    const Derivatives d = derivatives(image, x, y, c.kernels);
    const double mean = 0.5 * (d.ixx + d.iyy);
    const double half_diff = 0.5 * (d.ixx - d.iyy);
    const double root = std::sqrt((half_diff * half_diff) + (d.ixy * d.ixy));
    const double l1 = mean - root;
    const double l2 = mean + root;
    if (!(l1 < 0) || -l1 < o.min_strength || std::abs(l2) > o.max_eigen_ratio * -l1) {
      return false;
    }
    // Eigenvector of l1: the better conditioned of the two forms.
    Vec2 n{l1 - d.iyy, d.ixy};
    const Vec2 alt{d.ixy, l1 - d.ixx};
    if (dot(alt, alt) > dot(n, n)) {
      n = alt;
    }
    const double len = norm(n);
    if (!(len > 0)) {
      return false;
    }
    n = n / len;
    const double t = -((d.ix * n.x) + (d.iy * n.y)) / l1;
    const Vec2 offset = n * t;
    if (std::abs(offset.x) <= kHalfPixel + kOffsetSlack &&
        std::abs(offset.y) <= kHalfPixel + kOffsetSlack) {
      return stripe_point(c, x, y, d, n, t, l1, out);
    }
    x += std::clamp(static_cast<int>(std::lround(offset.x)), -1, 1);
    y += std::clamp(static_cast<int>(std::lround(offset.y)), -1, 1);
  }
  return false;
}

// The first x in [x, end) whose pixel may reach `level`: with `simd`, runs of 16 pixels all
// below it are skipped (most of the image); else x itself.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): from x to end.
int skip_dark(const std::uint8_t* row, int x, int end, std::uint8_t level, bool simd) {
#ifdef __ARM_NEON
  if (simd) {
    while (x + 16 <= end && vmaxvq_u8(vld1q_u8(row + x)) < level) {
      x += 16;
    }
  }
#else
  (void)row;
  (void)end;
  (void)level;
  (void)simd;
#endif
  return x;
}

// Seeds and Steger points of rows [y0, y1).
void extract_band(const Context& c, int y0, int y1, std::vector<Candidate>& out) {
  const GrayImageView& image = *c.image;
  const StripeExtractorOptions& o = *c.options;
  const int p = o.probe;
  const auto level = static_cast<std::uint8_t>(std::clamp(o.min_level, 0, 255));
  const int contrast = o.min_contrast;
  for (int y = y0; y < y1; ++y) {
    const std::uint8_t* row = image.row(y);
    const std::uint8_t* up = image.row(y - 1);
    const std::uint8_t* down = image.row(y + 1);
    const std::uint8_t* far_up = image.row(y - p);
    const std::uint8_t* far_down = image.row(y + p);
    const int end = image.width - c.margin;
    for (int x = skip_dark(row, c.margin, end, level, c.simd); x < end;
         x = skip_dark(row, x + 1, end, level, c.simd)) {
      const std::uint8_t v = row[x];
      if (v < level) {
        continue;
      }
      const bool row_peak =
          v >= row[x - 1] && v > row[x + 1] && v - std::max(row[x - p], row[x + p]) >= contrast;
      const bool column_peak =
          v >= up[x] && v > down[x] && v - std::max(far_up[x], far_down[x]) >= contrast;
      if (!row_peak && !column_peak) {
        continue;
      }
      Candidate candidate;
      if (refine(c, x, y, candidate)) {
        out.push_back(candidate);
      }
    }
  }
}

// Points bucketed into kCell x kCell pixel cells.
class Grid {
 public:
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): width, height, then point count.
  Grid(int width, int height, std::size_t points)
      : columns_((width + kCell - 1) / kCell),
        rows_((height + kCell - 1) / kCell),
        head_(static_cast<std::size_t>(columns_) * static_cast<std::size_t>(rows_), -1),
        next_(points, -1) {}

  int columns() const noexcept { return columns_; }
  int rows() const noexcept { return rows_; }
  std::int32_t head(int cx, int cy) const noexcept { return head_[index(cx, cy)]; }
  std::int32_t next(std::int32_t i) const noexcept { return next_[static_cast<std::size_t>(i)]; }

  // Returns the point already stored for pixel (px, py), or -1 after inserting `i`
  // (< the point count given to the constructor).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): point, then its pixel (x, y).
  std::int32_t insert(std::int32_t i, int px, int py, const std::vector<Candidate>& points) {
    const std::size_t cell = index(px / kCell, py / kCell);
    for (std::int32_t j = head_[cell]; j >= 0; j = next_[static_cast<std::size_t>(j)]) {
      const Candidate& q = points[static_cast<std::size_t>(j)];
      if (q.px == px && q.py == py) {
        return j;
      }
    }
    next_[static_cast<std::size_t>(i)] = head_[cell];
    head_[cell] = i;
    return -1;
  }

 private:
  std::size_t index(int cx, int cy) const noexcept {
    return (static_cast<std::size_t>(cy) * static_cast<std::size_t>(columns_)) +
           static_cast<std::size_t>(cx);
  }

  int columns_;
  int rows_;
  std::vector<std::int32_t> head_;
  std::vector<std::int32_t> next_;
};

// Calls f(j) for every point j in the cells within `reach` cells of point p's cell.
template <typename F>
void for_neighbours(const Grid& grid, const Candidate& p, int reach, const F& f) {
  const int cx = p.px / kCell;
  const int cy = p.py / kCell;
  for (int y = std::max(0, cy - reach); y <= std::min(grid.rows() - 1, cy + reach); ++y) {
    for (int x = std::max(0, cx - reach); x <= std::min(grid.columns() - 1, cx + reach); ++x) {
      for (std::int32_t j = grid.head(x, y); j >= 0; j = grid.next(j)) {
        f(static_cast<std::size_t>(j));
      }
    }
  }
}

std::size_t find_root(std::vector<std::size_t>& parent, std::size_t i) {
  while (parent[i] != i) {
    parent[i] = parent[parent[i]];
    i = parent[i];
  }
  return i;
}

// Union-find over the kept points: neighbours closer than link_distance with similar normals
// and a small offset across the stripe join. Returns the parent array (roots are the
// smallest index of their component).
std::vector<std::size_t> link_points(const std::vector<Candidate>& points,
                                     const std::vector<bool>& keep, const Grid& grid,
                                     const StripeExtractorOptions& options) {
  std::vector<std::size_t> parent(points.size());
  std::iota(parent.begin(), parent.end(), std::size_t{0});
  const double link_cos = std::cos(options.link_angle_deg * kDegree);
  const double link_r2 = options.link_distance * options.link_distance;
  const int link_reach = static_cast<int>(std::ceil(options.link_distance / kCell));
  for (std::size_t i = 0; i < points.size(); ++i) {
    if (!keep[i]) {
      continue;
    }
    const Candidate& p = points[i];
    for_neighbours(grid, p, link_reach, [&](std::size_t j) {
      if (j <= i || !keep[j]) {
        return;
      }
      const Candidate& q = points[j];
      const Vec2 d = q.center - p.center;
      if (dot(d, d) <= link_r2 && dot(p.normal, q.normal) >= link_cos &&
          std::abs(dot(d, p.normal)) <= options.link_offset) {
        const std::size_t a = find_root(parent, i);
        const std::size_t b = find_root(parent, j);
        if (a != b) {
          parent[std::max(a, b)] = std::min(a, b);
        }
      }
    });
  }
  return parent;
}

// Kept points per component root.
std::vector<std::size_t> component_sizes(std::vector<std::size_t>& parent,
                                         const std::vector<bool>& keep) {
  std::vector<std::size_t> size(parent.size(), 0);
  for (std::size_t i = 0; i < parent.size(); ++i) {
    if (keep[i]) {
      ++size[find_root(parent, i)];
    }
  }
  return size;
}

}  // namespace

Status validate_stripe_options(const StripeExtractorOptions& o) {
  if (!(o.sigma >= 0.5) || !(o.sigma <= 4.0)) {
    return invalid_argument_error("stripes: sigma must be in [0.5, 4]");
  }
  if (o.probe < 1 || o.probe > kMaxRadius || o.bands == 0) {
    return invalid_argument_error("stripes: probe must be in [1, 12] and bands >= 1");
  }
  if (!(o.profile_distance > 0) || !(o.crossing_radius >= 0) || !(o.link_distance > 0) ||
      !(o.link_offset > 0) || !(o.crossing_angle_deg > 0) || !(o.link_angle_deg > 0) ||
      !(o.max_width > o.min_width) || !(o.max_asymmetry > 0) || !(o.max_eigen_ratio > 0)) {
    return invalid_argument_error("stripes: distances, angles and limits must be positive");
  }
  return {};
}

namespace {

// Steps 1-3: seeds and Steger points per band of rows, concatenated in band order.
std::vector<Candidate> candidate_points(const Context& c, TaskPool* pool) {
  const int first = c.margin;
  const int last = c.image->height - c.margin;
  const std::size_t bands =
      std::min(c.options->bands, static_cast<std::size_t>(std::max(1, last - first)));
  std::vector<std::vector<Candidate>> per_band(bands);
  run_tasks(pool, bands, [&](std::size_t b) {
    const auto span = static_cast<std::size_t>(last - first);
    const int y0 = first + static_cast<int>((span * b) / bands);
    const int y1 = first + static_cast<int>((span * (b + 1)) / bands);
    extract_band(c, y0, y1, per_band[b]);
  });
  std::vector<Candidate> points;
  for (const std::vector<Candidate>& band : per_band) {
    points.insert(points.end(), band.begin(), band.end());
  }
  return points;
}

// Step 4: clears keep[i] for the points near a crossing. Only points of provisional segments
// long enough to be stripes can mark a crossing, so isolated spurious points do not erase
// stripe points around them. Read-only on the grid, so the points are checked in parallel
// chunks.
void drop_crossings(const std::vector<Candidate>& points, const Grid& grid,
                    const StripeExtractorOptions& options, TaskPool* pool,
                    std::vector<bool>& keep) {
  std::vector<std::size_t> parent = link_points(points, keep, grid, options);
  const std::vector<std::size_t> size = component_sizes(parent, keep);
  std::vector<bool> credible(points.size(), false);
  for (std::size_t i = 0; i < points.size(); ++i) {
    credible[i] = keep[i] && size[find_root(parent, i)] >= options.min_segment_points;
  }
  const double crossing_cos = std::cos(options.crossing_angle_deg * kDegree);
  const double crossing_r2 = options.crossing_radius * options.crossing_radius;
  const int crossing_reach = static_cast<int>(std::ceil(options.crossing_radius / kCell));
  const auto near_crossing = [&](std::size_t i) {
    const Candidate& p = points[i];
    bool found = false;
    for_neighbours(grid, p, crossing_reach, [&](std::size_t j) {
      if (found || j == i || !credible[j]) {
        return;
      }
      const Vec2 d = points[j].center - p.center;
      found = dot(d, d) <= crossing_r2 && std::abs(dot(p.normal, points[j].normal)) < crossing_cos;
    });
    return found;
  };
  std::vector<std::uint8_t> crossing(points.size(), 0);
  const std::size_t chunks = std::min<std::size_t>(options.bands, points.size());
  run_tasks(pool, chunks, [&](std::size_t chunk) {
    const std::size_t begin = (points.size() * chunk) / chunks;
    const std::size_t end = (points.size() * (chunk + 1)) / chunks;
    for (std::size_t i = begin; i < end; ++i) {
      crossing[i] = keep[i] && near_crossing(i) ? 1 : 0;
    }
  });
  for (std::size_t i = 0; i < points.size(); ++i) {
    if (crossing[i] != 0) {
      keep[i] = false;
    }
  }
}

// Step 5: the final segments, linked again without the crossing points, long enough,
// numbered by their first point; each lists its point indices.
std::vector<std::vector<std::size_t>> final_segments(const std::vector<Candidate>& points,
                                                     const std::vector<bool>& keep,
                                                     const Grid& grid,
                                                     const StripeExtractorOptions& options) {
  std::vector<std::size_t> parent = link_points(points, keep, grid, options);
  const std::vector<std::size_t> size = component_sizes(parent, keep);
  std::vector<std::int64_t> segment_of_root(points.size(), -1);
  std::vector<std::vector<std::size_t>> segments;
  for (std::size_t i = 0; i < points.size(); ++i) {
    if (!keep[i]) {
      continue;
    }
    const std::size_t root = find_root(parent, i);
    if (size[root] < options.min_segment_points) {
      continue;
    }
    if (segment_of_root[root] < 0) {
      segment_of_root[root] = static_cast<std::int64_t>(segments.size());
      segments.emplace_back();
    }
    segments[static_cast<std::size_t>(segment_of_root[root])].push_back(i);
  }
  return segments;
}

// Appends the points of each segment to out, ordered along the segment's principal direction
// (mean of the doubled-angle tangents).
void emit_segments(const std::vector<Candidate>& points,
                   const std::vector<std::vector<std::size_t>>& segments, Stripes2D& out) {
  std::size_t total = 0;
  for (const std::vector<std::size_t>& s : segments) {
    total += s.size();
  }
  out.points.reserve(total);
  std::vector<std::pair<double, std::size_t>> order;
  for (std::size_t s = 0; s < segments.size(); ++s) {
    const std::vector<std::size_t>& members = segments[s];
    double c2 = 0;
    double s2 = 0;
    for (const std::size_t i : members) {
      const Vec2 t{-points[i].normal.y, points[i].normal.x};
      c2 += (t.x * t.x) - (t.y * t.y);
      s2 += 2.0 * t.x * t.y;
    }
    const double half = 0.5 * std::atan2(s2, c2);
    const Vec2 axis{std::cos(half), std::sin(half)};
    order.clear();
    for (const std::size_t i : members) {
      order.emplace_back(dot(points[i].center, axis), i);
    }
    std::sort(order.begin(), order.end());
    for (const auto& [key, i] : order) {
      const Candidate& p = points[i];
      out.points.push_back(
          {p.center, p.normal, p.width, p.strength, static_cast<std::uint32_t>(s)});
    }
  }
  out.segment_count = static_cast<std::uint32_t>(segments.size());
}

}  // namespace

namespace detail {

Status extract_stripes(const GrayImageView& image, const StripeExtractorOptions& options,
                       Stripes2D& out, TaskPool* pool, bool simd) {
  FE_RETURN_IF_ERROR(validate_stripe_options(options));
  if (image.empty()) {
    return invalid_argument_error("stripes: empty image");
  }
  out.width = image.width;
  out.height = image.height;
  out.points.clear();
  out.segment_count = 0;

  Context c;
  c.image = &image;
  c.options = &options;
  c.kernels = make_kernels(options.sigma);
  c.margin = std::max(c.kernels.radius, options.probe) + 1;
  c.simd = simd;
  if (image.width <= 2 * c.margin || image.height <= 2 * c.margin) {
    return {};
  }
  const std::vector<Candidate> points = candidate_points(c, pool);

  // One point per pixel: a later seed that settled on a stored pixel is dropped.
  Grid grid(image.width, image.height, points.size());
  std::vector<bool> keep(points.size(), true);
  for (std::size_t i = 0; i < points.size(); ++i) {
    keep[i] = grid.insert(static_cast<std::int32_t>(i), points[i].px, points[i].py, points) < 0;
  }
  drop_crossings(points, grid, options, pool, keep);
  emit_segments(points, final_segments(points, keep, grid, options), out);
  return {};
}

}  // namespace detail

Status extract_stripes(const GrayImageView& image, const StripeExtractorOptions& options,
                       Stripes2D& out, TaskPool* pool) {
  return detail::extract_stripes(image, options, out, pool, true);
}

}  // namespace fe::scanner
