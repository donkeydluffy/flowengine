#include "flowengine_scanner/evaluation.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <unordered_map>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"

namespace fe::scanner {
namespace {

std::uint64_t cell_key(const std::array<std::int64_t, 3>& c) noexcept {
  constexpr std::int64_t kBias = std::int64_t{1} << 20U;
  constexpr std::uint64_t kMask = (std::uint64_t{1} << 21U) - 1;
  return (static_cast<std::uint64_t>(c[0] + kBias) & kMask) |
         ((static_cast<std::uint64_t>(c[1] + kBias) & kMask) << 21U) |
         ((static_cast<std::uint64_t>(c[2] + kBias) & kMask) << 42U);
}

std::array<std::int64_t, 3> cell_index(Vec3 p, double cell) noexcept {
  return {static_cast<std::int64_t>(std::floor(p.x / cell)),
          static_cast<std::int64_t>(std::floor(p.y / cell)),
          static_cast<std::int64_t>(std::floor(p.z / cell))};
}

}  // namespace

MeshDistance::MeshDistance(const TriangleMesh& mesh, double cell) : mesh_(&mesh), cell_(cell) {
  for (std::uint32_t t = 0; t < mesh.triangles.size(); ++t) {
    Vec3 lo{1e300, 1e300, 1e300};
    Vec3 hi{-1e300, -1e300, -1e300};
    for (const std::uint32_t v : mesh.triangles[t]) {
      const Vec3 p = mesh.vertices[v];
      lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
      hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
    }
    const std::array<std::int64_t, 3> a = cell_of(lo);
    const std::array<std::int64_t, 3> b = cell_of(hi);
    for (std::int64_t z = a[2]; z <= b[2]; ++z) {
      for (std::int64_t y = a[1]; y <= b[1]; ++y) {
        for (std::int64_t x = a[0]; x <= b[0]; ++x) {
          grid_[cell_key({x, y, z})].push_back(t);
        }
      }
    }
  }
}

std::array<std::int64_t, 3> MeshDistance::cell_of(Vec3 p) const noexcept {
  return cell_index(p, cell_);
}

double MeshDistance::distance(Vec3 p, Vec3& normal, int max_rings) const {
  const std::array<std::int64_t, 3> c = cell_of(p);
  double best = 1e300;
  for (std::int64_t ring = 0; ring <= max_rings; ++ring) {
    for (std::int64_t z = c[2] - ring; z <= c[2] + ring; ++z) {
      for (std::int64_t y = c[1] - ring; y <= c[1] + ring; ++y) {
        for (std::int64_t x = c[0] - ring; x <= c[0] + ring; ++x) {
          if (std::max({std::llabs(x - c[0]), std::llabs(y - c[1]), std::llabs(z - c[2])}) ==
              ring) {
            scan_cell({x, y, z}, p, best, normal);
          }
        }
      }
    }
    // Every triangle within ring * cell has been seen.
    if (best <= static_cast<double>(ring) * cell_) {
      break;
    }
  }
  return best;
}

void MeshDistance::scan_cell(const std::array<std::int64_t, 3>& c, Vec3 p, double& best,
                             Vec3& normal) const {
  const auto found = grid_.find(cell_key(c));
  if (found == grid_.end()) {
    return;
  }
  for (const std::uint32_t t : found->second) {
    const auto& tri = mesh_->triangles[t];
    const Vec3 a = mesh_->vertices[tri[0]];
    const Vec3 b = mesh_->vertices[tri[1]];
    const Vec3 cc = mesh_->vertices[tri[2]];
    const double d = norm(p - closest_on_triangle(p, a, b, cc));
    if (d < best) {
      best = d;
      normal = normalized(cross(b - a, cc - a));
    }
  }
}

Vec3 MeshDistance::closest_on_triangle(Vec3 p, Vec3 a, Vec3 b, Vec3 c) noexcept {
  const Vec3 ab = b - a;
  const Vec3 ac = c - a;
  const Vec3 ap = p - a;
  const double d1 = dot(ab, ap);
  const double d2 = dot(ac, ap);
  if (d1 <= 0 && d2 <= 0) {
    return a;
  }
  const Vec3 bp = p - b;
  const double d3 = dot(ab, bp);
  const double d4 = dot(ac, bp);
  if (d3 >= 0 && d4 <= d3) {
    return b;
  }
  const double vc = (d1 * d4) - (d3 * d2);
  if (vc <= 0 && d1 >= 0 && d3 <= 0) {
    return a + (ab * (d1 / (d1 - d3)));
  }
  const Vec3 cp = p - c;
  const double d5 = dot(ab, cp);
  const double d6 = dot(ac, cp);
  if (d6 >= 0 && d5 <= d6) {
    return c;
  }
  const double vb = (d5 * d2) - (d1 * d6);
  if (vb <= 0 && d2 >= 0 && d6 <= 0) {
    return a + (ac * (d2 / (d2 - d6)));
  }
  const double va = (d3 * d6) - (d5 * d4);
  if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) {
    return b + ((c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6))));
  }
  const double denom = 1.0 / (va + vb + vc);
  return a + (ab * (vb * denom)) + (ac * (vc * denom));
}

Result<RigidTransform> align_trajectory(const std::vector<RigidTransform>& estimates,
                                        const std::vector<RigidTransform>& truths) {
  if (estimates.empty() || estimates.size() != truths.size()) {
    return invalid_argument_error("align_trajectory: empty or mismatched pose lists");
  }
  std::vector<Vec3> source;
  std::vector<Vec3> target;
  const std::array<Vec3, 4> axes = {Vec3{0, 0, 0}, Vec3{100, 0, 0}, Vec3{0, 100, 0},
                                    Vec3{0, 0, 100}};
  for (std::size_t i = 0; i < estimates.size(); ++i) {
    for (const Vec3& a : axes) {
      source.push_back(estimates[i].apply(a));
      target.push_back(truths[i].apply(a));
    }
  }
  return kabsch(source, target);
}

PointLookup::PointLookup(double radius) : radius_(radius) {}

std::array<std::int64_t, 3> PointLookup::cell_of(Vec3 p) const noexcept {
  return cell_index(p, radius_);
}

void PointLookup::add(Vec3 p) {
  cells_[cell_key(cell_of(p))].push_back(p);
  ++count_;
}

double PointLookup::nearest(Vec3 p) const {
  const std::array<std::int64_t, 3> c = cell_of(p);
  double best = 2 * radius_;
  for (std::int64_t dz = -1; dz <= 1; ++dz) {
    for (std::int64_t dy = -1; dy <= 1; ++dy) {
      for (std::int64_t dx = -1; dx <= 1; ++dx) {
        const auto found = cells_.find(cell_key({c[0] + dx, c[1] + dy, c[2] + dz}));
        if (found == cells_.end()) {
          continue;
        }
        for (const Vec3& q : found->second) {
          best = std::min(best, norm(q - p));
        }
      }
    }
  }
  return best;
}

std::vector<std::uint32_t> boundary_hops(const TriangleMesh& mesh, std::uint32_t max_hops) {
  // Edges keyed by (lower, higher) vertex, with their triangle count.
  std::unordered_map<std::uint64_t, std::uint32_t> edges;
  for (const auto& t : mesh.triangles) {
    for (std::size_t e = 0; e < 3; ++e) {
      const std::uint64_t a = t[e];
      const std::uint64_t b = t[(e + 1) % 3];
      ++edges[(std::min(a, b) << 32U) | std::max(a, b)];
    }
  }
  const std::size_t n = mesh.vertices.size();
  std::vector<std::vector<std::uint32_t>> neighbours(n);
  std::vector<std::uint32_t> hops(n, max_hops + 1);
  std::vector<std::uint32_t> queue;
  const auto seed = [&](std::uint32_t v) {
    if (hops[v] != 0) {
      hops[v] = 0;
      queue.push_back(v);
    }
  };
  for (const auto& [key, count] : edges) {
    const auto a = static_cast<std::uint32_t>(key >> 32U);
    const auto b = static_cast<std::uint32_t>(key & 0xFFFFFFFFU);
    neighbours[a].push_back(b);
    neighbours[b].push_back(a);
    if (count == 1) {
      seed(a);
      seed(b);
    }
  }
  // Breadth first from the boundary vertices, up to max_hops.
  for (std::size_t i = 0; i < queue.size(); ++i) {
    const std::uint32_t v = queue[i];
    if (hops[v] == max_hops) {
      continue;
    }
    for (const std::uint32_t w : neighbours[v]) {
      if (hops[w] > hops[v] + 1) {
        hops[w] = hops[v] + 1;
        queue.push_back(w);
      }
    }
  }
  return hops;
}

bool PointLookup::near(Vec3 p) const {
  const std::array<std::int64_t, 3> c = cell_of(p);
  for (std::int64_t dz = -1; dz <= 1; ++dz) {
    for (std::int64_t dy = -1; dy <= 1; ++dy) {
      for (std::int64_t dx = -1; dx <= 1; ++dx) {
        const auto found = cells_.find(cell_key({c[0] + dx, c[1] + dy, c[2] + dz}));
        if (found == cells_.end()) {
          continue;
        }
        for (const Vec3& q : found->second) {
          if (norm(q - p) <= radius_) {
            return true;
          }
        }
      }
    }
  }
  return false;
}

}  // namespace fe::scanner
