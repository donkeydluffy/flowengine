// Accuracy evaluation against the simulator's ground truth (tests and tools): distances to a
// triangle mesh, the alignment of an estimated trajectory with the true one, and a point hash
// for coverage lookups.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"

namespace fe::scanner {

// Closest points on a triangle mesh through a uniform grid of triangle bounding boxes. Keeps a
// pointer to the mesh, which must outlive it.
class MeshDistance {
 public:
  explicit MeshDistance(const TriangleMesh& mesh, double cell = 4.0);

  // Distance from p to the mesh and the outward normal of the closest triangle (searches up to
  // `max_rings` cells away; 1e300 when nothing is that close).
  double distance(Vec3 p, Vec3& normal, int max_rings = 3) const;

  // Ericson, Real-Time Collision Detection, 5.1.5.
  static Vec3 closest_on_triangle(Vec3 p, Vec3 a, Vec3 b, Vec3 c) noexcept;

 private:
  std::array<std::int64_t, 3> cell_of(Vec3 p) const noexcept;
  // Updates best / normal with the triangles listed in cell c.
  void scan_cell(const std::array<std::int64_t, 3>& c, Vec3 p, double& best, Vec3& normal) const;

  const TriangleMesh* mesh_;
  double cell_;
  std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> grid_;
};

// The rigid transform that best maps the estimated camera poses onto the true ones: Kabsch
// over each camera centre and three points 100 mm along its axes. InvalidArgument for empty or
// mismatched lists.
Result<RigidTransform> align_trajectory(const std::vector<RigidTransform>& estimates,
                                        const std::vector<RigidTransform>& truths);

// Per vertex, the number of mesh edges to the nearest boundary vertex (an end of an edge with
// one triangle): 0 on the boundary, max_hops + 1 when farther than max_hops or when its
// component has no boundary. The mesh must be valid (TriangleMesh::validate()).
std::vector<std::uint32_t> boundary_hops(const TriangleMesh& mesh, std::uint32_t max_hops);

// Points hashed on a grid of `radius` for "is there a point within radius of p" queries.
class PointLookup {
 public:
  explicit PointLookup(double radius);

  void add(Vec3 p);
  bool near(Vec3 p) const;
  // Distance to the nearest point, exact up to the radius; above it when none is that close.
  double nearest(Vec3 p) const;
  std::size_t size() const noexcept { return count_; }

 private:
  std::array<std::int64_t, 3> cell_of(Vec3 p) const noexcept;

  double radius_;
  std::size_t count_ = 0;
  std::unordered_map<std::uint64_t, std::vector<Vec3>> cells_;
};

}  // namespace fe::scanner
