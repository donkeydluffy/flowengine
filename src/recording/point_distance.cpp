// Nearest-neighbour distances between point clouds: brute force for small clouds, a uniform
// grid (cells of about one target point each, stored as sorted index ranges) for large ones.
// The grid search visits cells in rings of growing Chebyshev distance around the query's
// cell and stops once the best distance found is no larger than the distance any unvisited
// ring can offer, so it is exact.
#include "recording/point_distance.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <vector>

namespace fe::recording::detail {

namespace {

double squared(const Point3& a, const Point3& b) noexcept {
  const double dx = static_cast<double>(a.x) - static_cast<double>(b.x);
  const double dy = static_cast<double>(a.y) - static_cast<double>(b.y);
  const double dz = static_cast<double>(a.z) - static_cast<double>(b.z);
  return (dx * dx) + (dy * dy) + (dz * dz);
}

double coordinate(const Point3& p, std::size_t axis) noexcept {
  switch (axis) {
    case 0:
      return p.x;
    case 1:
      return p.y;
    default:
      return p.z;
  }
}

class Grid {
 public:
  explicit Grid(const std::vector<Point3>& points) : points_(&points) {
    std::array<double, 3> max{};
    for (std::size_t axis = 0; axis < 3; ++axis) {
      min_[axis] = std::numeric_limits<double>::infinity();
      max[axis] = -std::numeric_limits<double>::infinity();
    }
    for (const Point3& p : points) {
      for (std::size_t axis = 0; axis < 3; ++axis) {
        min_[axis] = std::min(min_[axis], coordinate(p, axis));
        max[axis] = std::max(max[axis], coordinate(p, axis));
      }
    }
    // Cells of about one point each over the axes the cloud extends along.
    double volume = 1.0;
    double largest = 0.0;
    int extended = 0;
    for (std::size_t axis = 0; axis < 3; ++axis) {
      const double extent = max[axis] - min_[axis];
      largest = std::max(largest, extent);
      if (extent > 0.0) {
        volume *= extent;
        ++extended;
      }
    }
    const auto n = static_cast<double>(points.size());
    cell_ = extended == 0 ? 1.0 : std::pow(volume / n, 1.0 / extended);
    cell_ = std::max(cell_, largest * 1e-9);
    if (!(cell_ > 0.0) || !std::isfinite(cell_)) {
      cell_ = 1.0;
    }
    // At most 4 cells per point (plus a few): grow the cells until the grid fits.
    const double limit = (4.0 * n) + 64.0;
    for (;;) {
      double cells = 1.0;
      for (std::size_t axis = 0; axis < 3; ++axis) {
        dims_[axis] = static_cast<std::int64_t>(std::floor((max[axis] - min_[axis]) / cell_)) + 1;
        cells *= static_cast<double>(dims_[axis]);
      }
      if (cells <= limit) {
        break;
      }
      cell_ *= 1.25;
    }
    const auto count = static_cast<std::size_t>(dims_[0] * dims_[1] * dims_[2]);
    starts_.assign(count + 1, 0);
    std::vector<std::size_t> cell_of(points.size());
    for (std::size_t i = 0; i < points.size(); ++i) {
      cell_of[i] = index(cell_coordinates(points[i]));
      ++starts_[cell_of[i] + 1];
    }
    for (std::size_t c = 0; c < count; ++c) {
      starts_[c + 1] += starts_[c];
    }
    order_.resize(points.size());
    std::vector<std::size_t> fill(starts_.begin(), starts_.end() - 1);
    for (std::size_t i = 0; i < points.size(); ++i) {
      order_[fill[cell_of[i]]++] = i;
    }
  }

  // Squared distance from `q` to its nearest point.
  double nearest(const Point3& q) const {
    // A query farther from the grid than the grid's own extent along some axis would walk
    // rings that are almost all outside the grid (and its cell coordinates may not fit an
    // integer): scan the points instead.
    for (std::size_t axis = 0; axis < 3; ++axis) {
      const double at = std::floor((coordinate(q, axis) - min_[axis]) / cell_);
      const auto dims = static_cast<double>(dims_[axis]);
      if (!(at >= -dims && at < 2.0 * dims)) {
        return scan(q);
      }
    }
    const std::array<std::int64_t, 3> at = virtual_cell(q);
    std::int64_t first = 0;
    std::int64_t last = 0;
    for (std::size_t axis = 0; axis < 3; ++axis) {
      first = std::max({first, -at[axis], at[axis] - (dims_[axis] - 1)});
      last = std::max({last, at[axis], (dims_[axis] - 1) - at[axis]});
    }
    double best = std::numeric_limits<double>::infinity();
    for (std::int64_t ring = first; ring <= last; ++ring) {
      visit_ring(q, at, ring, best);
      const double reach = static_cast<double>(ring) * cell_;
      if (best <= reach * reach) {
        break;
      }
    }
    return best;
  }

 private:
  double scan(const Point3& q) const {
    double best = std::numeric_limits<double>::infinity();
    for (const Point3& p : *points_) {
      best = std::min(best, squared(q, p));
    }
    return best;
  }

  // Within a few grid extents of the grid (checked by nearest()).
  std::array<std::int64_t, 3> virtual_cell(const Point3& p) const noexcept {
    std::array<std::int64_t, 3> out{};
    for (std::size_t axis = 0; axis < 3; ++axis) {
      out[axis] = static_cast<std::int64_t>(std::floor((coordinate(p, axis) - min_[axis]) / cell_));
    }
    return out;
  }

  // A point's own cell (clamped against rounding at the upper edge).
  std::array<std::int64_t, 3> cell_coordinates(const Point3& p) const noexcept {
    std::array<std::int64_t, 3> out = virtual_cell(p);
    for (std::size_t axis = 0; axis < 3; ++axis) {
      out[axis] = std::clamp<std::int64_t>(out[axis], 0, dims_[axis] - 1);
    }
    return out;
  }

  std::size_t index(const std::array<std::int64_t, 3>& c) const noexcept {
    return static_cast<std::size_t>((((c[2] * dims_[1]) + c[1]) * dims_[0]) + c[0]);
  }

  void visit_cell(const Point3& q, const std::array<std::int64_t, 3>& c, double& best) const {
    const std::size_t at = index(c);
    for (std::size_t i = starts_[at]; i < starts_[at + 1]; ++i) {
      best = std::min(best, squared(q, (*points_)[order_[i]]));
    }
  }

  // The cells at Chebyshev distance `ring` from `at`, within the grid.
  void visit_ring(const Point3& q, const std::array<std::int64_t, 3>& at, std::int64_t ring,
                  double& best) const {
    const auto low = [&](std::size_t axis) { return std::max<std::int64_t>(0, at[axis] - ring); };
    const auto high = [&](std::size_t axis) {
      return std::min<std::int64_t>(dims_[axis] - 1, at[axis] + ring);
    };
    for (std::int64_t x = low(0); x <= high(0); ++x) {
      for (std::int64_t y = low(1); y <= high(1); ++y) {
        const bool edge = std::abs(x - at[0]) == ring || std::abs(y - at[1]) == ring;
        if (edge) {
          for (std::int64_t z = low(2); z <= high(2); ++z) {
            visit_cell(q, {x, y, z}, best);
          }
          continue;
        }
        for (const std::int64_t z : {at[2] - ring, at[2] + ring}) {
          if (z >= 0 && z < dims_[2]) {
            visit_cell(q, {x, y, z}, best);
          }
        }
      }
    }
  }

  // The cloud the grid was built over (outlives the grid).
  const std::vector<Point3>* points_;
  std::array<double, 3> min_{};
  std::array<std::int64_t, 3> dims_{};
  double cell_ = 1.0;
  std::vector<std::size_t> starts_;
  std::vector<std::size_t> order_;
};

// Sum and maximum over `from` of the distance to the nearest point of `to`.
struct Directed {
  double sum = 0.0;
  double max = 0.0;
  bool timed_out = false;
};

// How often the deadline is read, in query points.
constexpr std::size_t kDeadlineStride = 256;

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): from, then to.
Directed directed(const std::vector<Point3>& from, const std::vector<Point3>& to, bool brute,
                  std::chrono::steady_clock::time_point deadline) {
  Directed out;
  const auto expired = [&out, deadline](std::size_t i) {
    if (i % kDeadlineStride == 0 && deadline != std::chrono::steady_clock::time_point::max() &&
        std::chrono::steady_clock::now() >= deadline) {
      out.timed_out = true;
    }
    return out.timed_out;
  };
  const auto add = [&out](double best) {
    const double distance = std::sqrt(best);
    out.sum += distance;
    out.max = std::max(out.max, distance);
  };
  if (brute) {
    for (std::size_t i = 0; i < from.size() && !expired(i); ++i) {
      double best = std::numeric_limits<double>::infinity();
      for (const Point3& q : to) {
        best = std::min(best, squared(from[i], q));
      }
      add(best);
    }
    return out;
  }
  const Grid grid(to);
  for (std::size_t i = 0; i < from.size() && !expired(i); ++i) {
    add(grid.nearest(from[i]));
  }
  return out;
}

}  // namespace

CloudDistance cloud_distance(const std::vector<Point3>& a, const std::vector<Point3>& b,
                             std::uint64_t brute_force_pairs,
                             std::chrono::steady_clock::time_point deadline) {
  CloudDistance out;
  if (a.empty() || b.empty()) {
    return out;
  }
  const bool brute = static_cast<std::uint64_t>(a.size()) * b.size() <= brute_force_pairs;
  const Directed ab = directed(a, b, brute, deadline);
  const Directed ba = ab.timed_out ? Directed{0.0, 0.0, true} : directed(b, a, brute, deadline);
  out.timed_out = ab.timed_out || ba.timed_out;
  out.chamfer =
      ((ab.sum / static_cast<double>(a.size())) + (ba.sum / static_cast<double>(b.size()))) / 2.0;
  out.hausdorff = std::max(ab.max, ba.max);
  return out;
}

}  // namespace fe::recording::detail
