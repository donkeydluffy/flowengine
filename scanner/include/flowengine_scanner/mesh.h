// Triangle meshes for the simulator: a bounding volume hierarchy for ray casting, procedural
// shapes, and a minimal PLY reader (ASCII and binary little-endian; vertex x/y/z and face
// vertex index lists, other properties skipped, polygons triangulated as fans). Units are
// millimetres.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/math.h"

namespace fe::scanner {

struct TriangleMesh {
  std::vector<Vec3> vertices;
  // Counter-clockwise seen from outside: the geometric normal cross(b - a, c - a) points out.
  std::vector<std::array<std::uint32_t, 3>> triangles;

  // Appends `other` (its indices shifted).
  void append(const TriangleMesh& other);
  // InvalidArgument when an index is out of range or a coordinate is not finite.
  Status validate() const;
};

struct RayHit {
  double t = 0;
  std::uint32_t triangle = 0;
  // Unit geometric normal of the hit triangle (its winding's outward side).
  Vec3 normal;
};

// Bounding volume hierarchy over a mesh's triangles. Rays are origin + t * direction with
// t in (t_min, t_max); `direction` need not be normalized (t is in its units).
class Bvh {
 public:
  Bvh() = default;
  // Builds over `mesh` (copied into a traversal-friendly layout; the mesh need not outlive
  // the BVH). The mesh must be valid (TriangleMesh::validate()).
  explicit Bvh(const TriangleMesh& mesh);

  std::optional<RayHit> intersect(Vec3 origin, Vec3 direction, double t_min, double t_max) const;
  // Whether any triangle is hit with t in (t_min, t_max).
  bool occluded(Vec3 origin, Vec3 direction, double t_min, double t_max) const;

  std::size_t triangle_count() const noexcept { return triangles_.size(); }
  std::size_t node_count() const noexcept { return nodes_.size(); }
  // Axis-aligned bounds of the mesh (both zero for an empty mesh).
  Vec3 bounds_min() const noexcept;
  Vec3 bounds_max() const noexcept;

 private:
  struct Node {
    Vec3 lo;
    Vec3 hi;
    // Leaf: first triangle and count (> 0). Inner node: index of the first child (the
    // second follows it) and count 0.
    std::uint32_t index = 0;
    std::uint32_t count = 0;
  };
  struct Triangle {
    Vec3 v0;
    Vec3 e1;
    Vec3 e2;
    Vec3 normal;
    std::uint32_t id = 0;
  };

  struct Ray {
    Vec3 origin;
    Vec3 direction;
    Vec3 inverse;  // 1 / direction, per component
    double t_min = 0;
  };

  // Entry distance of `ray` into the node's box before t_max.
  static std::optional<double> entry(const Node& node, const Ray& ray, double t_max) noexcept;
  // The children of inner `node` the ray enters before t_max, the farther first (so the
  // nearer is popped first); returns how many were written to `out`.
  int children_far_first(const Node& node, const Ray& ray, double t_max,
                         std::array<std::uint32_t, 2>& out) const noexcept;
  // Updates `best` and `closest` with the leaf's triangles hit before `closest`; true when
  // one was.
  bool hit_leaf(const Node& node, const Ray& ray, double& closest,
                std::optional<RayHit>& best) const noexcept;
  template <bool AnyHit>
  std::optional<RayHit> traverse(const Ray& ray, double t_max) const;

  std::vector<Node> nodes_;
  std::vector<Triangle> triangles_;
};

// ---- Procedural shapes (mm) ----

// A size_x by size_y rectangle at z = 0 centred on the origin, normal +z, split into
// divisions x divisions quads.
TriangleMesh make_plane(double size_x, double size_y, int divisions);
// A UV sphere.
TriangleMesh make_sphere(Vec3 center, double radius, int rings, int segments);
// An axis-aligned box.
TriangleMesh make_box(Vec3 lo, Vec3 hi);
// A capped cylinder along +z from `base_center` with `height`.
TriangleMesh make_cylinder(Vec3 base_center, double radius, double height, int segments);
// The composite test part: a 160 x 120 x 20 mm slab on z = 0 with a 40 mm-radius spherical
// dome, a 15 mm-radius, 45 mm-high cylindrical post that occludes its surroundings from
// oblique views, and a 30 mm cube; flat, curved and self-occluding regions.
TriangleMesh make_test_part();

// ---- PLY ----

// Parses a PLY file's bytes. InvalidArgument for malformed or unsupported content
// (big-endian binary, missing x/y/z or vertex_indices, out-of-range indices).
Result<TriangleMesh> parse_ply(const std::uint8_t* data, std::size_t size);
// Reads and parses a PLY file (Unavailable when it cannot be read).
Result<TriangleMesh> load_ply(const std::string& path);

}  // namespace fe::scanner
