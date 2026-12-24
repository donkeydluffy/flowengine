#include "flowengine_scanner/mesh.h"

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

#include "flowengine_scanner/math.h"

namespace fe::scanner {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr std::uint32_t kLeafTriangles = 4;
constexpr std::size_t kTraversalStack = 64;

Vec3 min3(Vec3 a, Vec3 b) noexcept {
  return {std::min(a.x, b.x), std::min(a.y, b.y), std::min(a.z, b.z)};
}
Vec3 max3(Vec3 a, Vec3 b) noexcept {
  return {std::max(a.x, b.x), std::max(a.y, b.y), std::max(a.z, b.z)};
}

// Slab test of the ray against [lo, hi]; the entry distance, or nullopt when it misses
// (t_min, t_max).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
std::optional<double> hit_box(Vec3 lo, Vec3 hi, Vec3 origin, Vec3 inv_dir, double t_min,
                              double t_max) noexcept {
  double t0 = t_min;
  double t1 = t_max;
  for (std::size_t a = 0; a < 3; ++a) {
    double near_t = (lo[a] - origin[a]) * inv_dir[a];
    double far_t = (hi[a] - origin[a]) * inv_dir[a];
    if (near_t > far_t) {
      std::swap(near_t, far_t);
    }
    // NaN (0 * inf on a slab boundary) leaves the interval unchanged.
    t0 = std::max(t0, near_t);
    t1 = std::min(t1, far_t);
    if (t0 > t1) {
      return std::nullopt;
    }
  }
  return t0;
}

void add_quad(TriangleMesh& mesh, std::uint32_t a, std::uint32_t b, std::uint32_t c,
              std::uint32_t d) {
  mesh.triangles.push_back({a, b, c});
  mesh.triangles.push_back({a, c, d});
}

std::uint32_t add_vertex(TriangleMesh& mesh, Vec3 v) {
  mesh.vertices.push_back(v);
  return static_cast<std::uint32_t>(mesh.vertices.size() - 1);
}

}  // namespace

void TriangleMesh::append(const TriangleMesh& other) {
  const auto shift = static_cast<std::uint32_t>(vertices.size());
  vertices.insert(vertices.end(), other.vertices.begin(), other.vertices.end());
  for (const auto& t : other.triangles) {
    triangles.push_back({t[0] + shift, t[1] + shift, t[2] + shift});
  }
}

Status TriangleMesh::validate() const {
  for (const Vec3& v : vertices) {
    if (!std::isfinite(v.x) || !std::isfinite(v.y) || !std::isfinite(v.z)) {
      return invalid_argument_error("mesh: vertex coordinate is not finite");
    }
  }
  for (std::size_t i = 0; i < triangles.size(); ++i) {
    for (const std::uint32_t index : triangles[i]) {
      if (index >= vertices.size()) {
        return invalid_argument_error("mesh: triangle " + std::to_string(i) + " refers to vertex " +
                                      std::to_string(index) + " of " +
                                      std::to_string(vertices.size()));
      }
    }
  }
  return {};
}

Bvh::Bvh(const TriangleMesh& mesh) {
  std::vector<Triangle> source;
  std::vector<Vec3> centroids;
  source.reserve(mesh.triangles.size());
  centroids.reserve(mesh.triangles.size());
  for (std::size_t i = 0; i < mesh.triangles.size(); ++i) {
    const auto& t = mesh.triangles[i];
    const Vec3 a = mesh.vertices[t[0]];
    const Vec3 b = mesh.vertices[t[1]];
    const Vec3 c = mesh.vertices[t[2]];
    const Vec3 n = cross(b - a, c - a);
    if (!(norm(n) > 0)) {
      continue;  // degenerate: never hit
    }
    source.push_back({a, b - a, c - a, normalized(n), static_cast<std::uint32_t>(i)});
    centroids.push_back((a + b + c) / 3.0);
  }
  std::vector<std::uint32_t> order(source.size());
  for (std::size_t i = 0; i < order.size(); ++i) {
    order[i] = static_cast<std::uint32_t>(i);
  }
  if (source.empty()) {
    return;
  }
  struct Task {
    std::uint32_t node;
    std::uint32_t begin;
    std::uint32_t end;
  };
  nodes_.emplace_back();
  std::vector<Task> tasks{{0, 0, static_cast<std::uint32_t>(order.size())}};
  while (!tasks.empty()) {
    const Task task = tasks.back();
    tasks.pop_back();
    Vec3 lo{std::numeric_limits<double>::infinity(), std::numeric_limits<double>::infinity(),
            std::numeric_limits<double>::infinity()};
    Vec3 hi = -lo;
    Vec3 clo = lo;
    Vec3 chi = hi;
    for (std::uint32_t i = task.begin; i < task.end; ++i) {
      const Triangle& t = source[order[i]];
      lo = min3(lo, min3(t.v0, min3(t.v0 + t.e1, t.v0 + t.e2)));
      hi = max3(hi, max3(t.v0, max3(t.v0 + t.e1, t.v0 + t.e2)));
      clo = min3(clo, centroids[order[i]]);
      chi = max3(chi, centroids[order[i]]);
    }
    nodes_[task.node].lo = lo;
    nodes_[task.node].hi = hi;
    const std::uint32_t count = task.end - task.begin;
    const Vec3 extent = chi - clo;
    std::size_t axis = 0;
    if (extent.y > extent.x) {
      axis = 1;
    }
    if (extent.z > extent[axis]) {
      axis = 2;
    }
    if (count <= kLeafTriangles || !(extent[axis] > 0)) {
      nodes_[task.node].index = task.begin;
      nodes_[task.node].count = count;
      continue;
    }
    const std::uint32_t mid = task.begin + (count / 2);
    std::nth_element(order.begin() + task.begin, order.begin() + mid, order.begin() + task.end,
                     [&centroids, axis](std::uint32_t a, std::uint32_t b) {
                       return centroids[a][axis] < centroids[b][axis];
                     });
    const auto first_child = static_cast<std::uint32_t>(nodes_.size());
    nodes_[task.node].index = first_child;
    nodes_[task.node].count = 0;
    nodes_.emplace_back();
    nodes_.emplace_back();
    tasks.push_back({first_child, task.begin, mid});
    tasks.push_back({first_child + 1, mid, task.end});
  }
  triangles_.reserve(order.size());
  for (const std::uint32_t i : order) {
    triangles_.push_back(source[i]);
  }
}

Vec3 Bvh::bounds_min() const noexcept {
  return nodes_.empty() ? Vec3{} : nodes_[0].lo;
}
Vec3 Bvh::bounds_max() const noexcept {
  return nodes_.empty() ? Vec3{} : nodes_[0].hi;
}

std::optional<double> Bvh::entry(const Node& node, const Ray& ray, double t_max) noexcept {
  return hit_box(node.lo, node.hi, ray.origin, ray.inverse, ray.t_min, t_max);
}

int Bvh::children_far_first(const Node& node, const Ray& ray, double t_max,
                            std::array<std::uint32_t, 2>& out) const noexcept {
  const std::optional<double> ta = entry(nodes_[node.index], ray, t_max);
  const std::optional<double> tb = entry(nodes_[node.index + 1], ray, t_max);
  if (ta && tb) {
    const bool a_first = *ta <= *tb;
    out = a_first ? std::array<std::uint32_t, 2>{node.index + 1, node.index}
                  : std::array<std::uint32_t, 2>{node.index, node.index + 1};
    return 2;
  }
  if (ta || tb) {
    out[0] = ta ? node.index : node.index + 1;
    return 1;
  }
  return 0;
}

bool Bvh::hit_leaf(const Node& node, const Ray& ray, double& closest,
                   std::optional<RayHit>& best) const noexcept {
  bool hit = false;
  for (std::uint32_t i = node.index; i < node.index + node.count; ++i) {
    const Triangle& tri = triangles_[i];
    // Moller-Trumbore.
    const Vec3 p = cross(ray.direction, tri.e2);
    const double det = dot(tri.e1, p);
    if (det == 0) {
      continue;
    }
    const double inv_det = 1.0 / det;
    const Vec3 s = ray.origin - tri.v0;
    const double u = dot(s, p) * inv_det;
    const Vec3 q = cross(s, tri.e1);
    const double v = dot(ray.direction, q) * inv_det;
    const double t = dot(tri.e2, q) * inv_det;
    if (u < 0 || v < 0 || u + v > 1 || t <= ray.t_min || t >= closest) {
      continue;
    }
    closest = t;
    best = RayHit{t, tri.id, tri.normal};
    hit = true;
  }
  return hit;
}

template <bool AnyHit>
std::optional<RayHit> Bvh::traverse(const Ray& ray, double t_max) const {
  std::optional<RayHit> best;
  if (nodes_.empty()) {
    return best;
  }
  // Balanced median splits keep the depth (and so the stack) far below its size.
  std::array<std::uint32_t, kTraversalStack> stack{};
  std::size_t top = 0;
  stack[top++] = 0;
  double closest = t_max;
  while (top > 0) {
    const Node& node = nodes_[stack[--top]];
    if (!entry(node, ray, closest)) {
      continue;
    }
    if (node.count > 0) {
      if (hit_leaf(node, ray, closest, best) && AnyHit) {
        return best;
      }
      continue;
    }
    std::array<std::uint32_t, 2> children{};
    const int n = children_far_first(node, ray, closest, children);
    for (int k = 0; k < n && top < kTraversalStack; ++k) {
      stack[top++] = children[static_cast<std::size_t>(k)];
    }
  }
  return best;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
std::optional<RayHit> Bvh::intersect(Vec3 origin, Vec3 direction, double t_min,
                                     double t_max) const {
  const Ray ray{
      origin, direction, {1.0 / direction.x, 1.0 / direction.y, 1.0 / direction.z}, t_min};
  return traverse<false>(ray, t_max);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
bool Bvh::occluded(Vec3 origin, Vec3 direction, double t_min, double t_max) const {
  const Ray ray{
      origin, direction, {1.0 / direction.x, 1.0 / direction.y, 1.0 / direction.z}, t_min};
  return traverse<true>(ray, t_max).has_value();
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
TriangleMesh make_plane(double size_x, double size_y, int divisions) {
  TriangleMesh mesh;
  const int n = std::max(1, divisions);
  for (int j = 0; j <= n; ++j) {
    for (int i = 0; i <= n; ++i) {
      add_vertex(mesh, {size_x * ((static_cast<double>(i) / n) - 0.5),
                        size_y * ((static_cast<double>(j) / n) - 0.5), 0.0});
    }
  }
  const auto row = static_cast<std::uint32_t>(n + 1);
  for (std::uint32_t j = 0; j < static_cast<std::uint32_t>(n); ++j) {
    for (std::uint32_t i = 0; i < static_cast<std::uint32_t>(n); ++i) {
      const std::uint32_t a = (j * row) + i;
      add_quad(mesh, a, a + 1, a + 1 + row, a + row);
    }
  }
  return mesh;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
TriangleMesh make_sphere(Vec3 center, double radius, int rings, int segments) {
  TriangleMesh mesh;
  const int nr = std::max(2, rings);
  const int ns = std::max(3, segments);
  const std::uint32_t north = add_vertex(mesh, center + Vec3{0, 0, radius});
  const auto ring_vertex = [ns](int i, int j) {
    return static_cast<std::uint32_t>(1 + ((i - 1) * ns) + (j % ns));
  };
  for (int i = 1; i < nr; ++i) {
    const double theta = kPi * i / nr;
    for (int j = 0; j < ns; ++j) {
      const double phi = 2.0 * kPi * j / ns;
      add_vertex(mesh, center + (Vec3{std::sin(theta) * std::cos(phi),
                                      std::sin(theta) * std::sin(phi), std::cos(theta)} *
                                 radius));
    }
  }
  const std::uint32_t south = add_vertex(mesh, center - Vec3{0, 0, radius});
  for (int j = 0; j < ns; ++j) {
    mesh.triangles.push_back({north, ring_vertex(1, j), ring_vertex(1, j + 1)});
  }
  for (int i = 1; i + 1 < nr; ++i) {
    for (int j = 0; j < ns; ++j) {
      add_quad(mesh, ring_vertex(i, j), ring_vertex(i + 1, j), ring_vertex(i + 1, j + 1),
               ring_vertex(i, j + 1));
    }
  }
  for (int j = 0; j < ns; ++j) {
    mesh.triangles.push_back({south, ring_vertex(nr - 1, j + 1), ring_vertex(nr - 1, j)});
  }
  return mesh;
}

TriangleMesh make_box(Vec3 lo, Vec3 hi) {
  TriangleMesh mesh;
  const auto corner = [&](bool x, bool y, bool z) {
    return add_vertex(mesh, {x ? hi.x : lo.x, y ? hi.y : lo.y, z ? hi.z : lo.z});
  };
  // Each face gets its own four vertices, counter-clockwise from outside.
  const auto face = [&](std::array<std::array<bool, 3>, 4> c) {
    const std::uint32_t a = corner(c[0][0], c[0][1], c[0][2]);
    const std::uint32_t b = corner(c[1][0], c[1][1], c[1][2]);
    const std::uint32_t d = corner(c[2][0], c[2][1], c[2][2]);
    const std::uint32_t e = corner(c[3][0], c[3][1], c[3][2]);
    add_quad(mesh, a, b, d, e);
  };
  face({{{false, false, false}, {false, true, false}, {true, true, false}, {true, false, false}}});
  face({{{false, false, true}, {true, false, true}, {true, true, true}, {false, true, true}}});
  face({{{false, false, false}, {true, false, false}, {true, false, true}, {false, false, true}}});
  face({{{false, true, false}, {false, true, true}, {true, true, true}, {true, true, false}}});
  face({{{false, false, false}, {false, false, true}, {false, true, true}, {false, true, false}}});
  face({{{true, false, false}, {true, true, false}, {true, true, true}, {true, false, true}}});
  return mesh;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
TriangleMesh make_cylinder(Vec3 base_center, double radius, double height, int segments) {
  TriangleMesh mesh;
  const int ns = std::max(3, segments);
  const auto n = static_cast<std::uint32_t>(ns);
  for (int j = 0; j < ns; ++j) {
    const double phi = 2.0 * kPi * j / ns;
    add_vertex(mesh, base_center + Vec3{radius * std::cos(phi), radius * std::sin(phi), 0});
  }
  for (int j = 0; j < ns; ++j) {
    const double phi = 2.0 * kPi * j / ns;
    add_vertex(mesh, base_center + Vec3{radius * std::cos(phi), radius * std::sin(phi), height});
  }
  const std::uint32_t bottom = add_vertex(mesh, base_center);
  const std::uint32_t top = add_vertex(mesh, base_center + Vec3{0, 0, height});
  for (std::uint32_t j = 0; j < n; ++j) {
    const std::uint32_t k = (j + 1) % n;
    add_quad(mesh, j, k, n + k, n + j);
    mesh.triangles.push_back({top, n + j, n + k});
    mesh.triangles.push_back({bottom, k, j});
  }
  return mesh;
}

TriangleMesh make_test_part() {
  TriangleMesh part = make_box({-80, -60, 0}, {80, 60, 20});
  part.append(make_sphere({-30, 0, 20}, 40, 48, 96));
  part.append(make_cylinder({45, 25, 20}, 15, 45, 96));
  part.append(make_box({20, -50, 20}, {50, -20, 50}));
  return part;
}

}  // namespace fe::scanner
