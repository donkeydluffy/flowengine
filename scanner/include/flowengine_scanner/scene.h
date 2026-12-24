// Simulated scenes: a mesh (a procedural preset or a PLY file) with its BVH and the
// retro-reflective markers stuck on it.
#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"

namespace fe::scanner {

// A non-coded circular retro-reflective marker: a flat disc tangent to the surface.
struct Marker {
  std::uint32_t id = 0;
  Vec3 center;
  // Unit surface normal (the side the disc faces).
  Vec3 normal;
};

struct MarkerOptions {
  double diameter_mm = 6.0;
  // Minimum distance between marker centres.
  double min_spacing_mm = 20.0;
  std::uint32_t max_count = 400;
  // Candidate positions tried (area-uniform on the mesh) before giving up on max_count.
  std::uint32_t attempts = 20000;
};

// Places markers on `mesh` deterministically from `seed`. A candidate is kept when it is at
// least min_spacing_mm from every kept marker, faces outwards with nothing in front of it
// along its normal (not inside or under other geometry), does not face downwards
// (normal.z >= -0.1: the presets are scanned from above), and the whole disc rests on the
// surface (eight rim points within 0.3 mm of it, on faces within ~37 degrees of the normal).
// IDs are 0, 1, ... in placement order.
std::vector<Marker> place_markers(const TriangleMesh& mesh, const Bvh& bvh,
                                  const MarkerOptions& options, std::uint64_t seed);

enum class ScenePreset : std::uint8_t {
  // A 400 x 400 mm plane at z = 0.
  Plane = 0,
  // A sphere of radius 60 mm centred at (0, 0, 60).
  Sphere = 1,
  // A 120 x 90 x 60 mm box on z = 0.
  Box = 2,
  // make_test_part().
  TestPart = 3,
  // A 960 x 440 mm wavy plate, z = 10 sin(2 pi x / 150) sin(2 pi y / 110) mm: a long object
  // for the loop trajectory (TrajectoryKind::Loop); the waves make in-plane drift visible as a
  // distance to the surface.
  Strip = 4,
};

std::string_view scene_preset_name(ScenePreset preset) noexcept;
// Inverse of scene_preset_name(); InvalidArgument for an unknown name.
Result<ScenePreset> parse_scene_preset(std::string_view name);
TriangleMesh make_preset_mesh(ScenePreset preset);

}  // namespace fe::scanner
