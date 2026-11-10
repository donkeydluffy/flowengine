#include "flowengine_scanner/scene.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/random.h"

namespace fe::scanner {
namespace {

constexpr double kPi = 3.14159265358979323846;
constexpr int kRimPoints = 8;
constexpr double kRimTolerance = 0.3;  // mm
constexpr double kRimProbe = 2.0;      // mm above the disc the rim probe starts
constexpr double kRimMinCosine = 0.8;  // ~37 degrees
constexpr double kMinNormalZ = -0.1;

struct PresetName {
  std::string_view name;
  ScenePreset preset;
};
constexpr std::array<PresetName, 5> kPresetNames{{{"plane", ScenePreset::Plane},
                                                  {"sphere", ScenePreset::Sphere},
                                                  {"box", ScenePreset::Box},
                                                  {"test_part", ScenePreset::TestPart},
                                                  {"strip", ScenePreset::Strip}}};

// Whether a disc of `radius` at `center` facing `normal` lies on the surface: eight rim
// points are within kRimTolerance of it, on faces close to the disc's orientation.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
bool rests_on_surface(const Bvh& bvh, Vec3 center, Vec3 normal, double radius) {
  const Vec3 e1 =
      normalized(cross(normal, std::abs(normal.x) < 0.9 ? Vec3{1, 0, 0} : Vec3{0, 1, 0}));
  const Vec3 e2 = cross(normal, e1);
  for (int k = 0; k < kRimPoints; ++k) {
    const double phi = 2.0 * kPi * k / kRimPoints;
    const Vec3 rim = center + (e1 * (radius * std::cos(phi))) + (e2 * (radius * std::sin(phi)));
    const std::optional<RayHit> hit =
        bvh.intersect(rim + (normal * kRimProbe), -normal, 0, kRimProbe + 1.0);
    if (!hit || std::abs(hit->t - kRimProbe) > kRimTolerance ||
        dot(hit->normal, normal) < kRimMinCosine) {
      return false;
    }
  }
  return true;
}

// The Strip preset: a plane displaced by two crossed sine waves (2 x 0.92 mm quads).
TriangleMesh make_strip() {
  constexpr double kSizeX = 960;
  constexpr double kSizeY = 440;
  constexpr double kAmplitude = 10;
  TriangleMesh mesh = make_plane(kSizeX, kSizeY, 480);
  for (Vec3& v : mesh.vertices) {
    v.z = kAmplitude * std::sin(2.0 * kPi * v.x / 150.0) * std::sin(2.0 * kPi * v.y / 110.0);
  }
  return mesh;
}

}  // namespace

std::string_view scene_preset_name(ScenePreset preset) noexcept {
  for (const PresetName& p : kPresetNames) {
    if (p.preset == preset) {
      return p.name;
    }
  }
  return "unknown";
}

Result<ScenePreset> parse_scene_preset(std::string_view name) {
  for (const PresetName& p : kPresetNames) {
    if (p.name == name) {
      return p.preset;
    }
  }
  return invalid_argument_error("unknown scene preset '" + std::string(name) +
                                "' (plane, sphere, box, test_part, strip)");
}

TriangleMesh make_preset_mesh(ScenePreset preset) {
  switch (preset) {
    case ScenePreset::Plane:
      return make_plane(400, 400, 8);
    case ScenePreset::Sphere:
      return make_sphere({0, 0, 60}, 60, 64, 128);
    case ScenePreset::Box:
      return make_box({-60, -45, 0}, {60, 45, 60});
    case ScenePreset::TestPart:
      return make_test_part();
    case ScenePreset::Strip:
      return make_strip();
  }
  return make_test_part();
}

std::vector<Marker> place_markers(const TriangleMesh& mesh, const Bvh& bvh,
                                  const MarkerOptions& options, std::uint64_t seed) {
  std::vector<Marker> markers;
  // Area-weighted triangle sampling.
  std::vector<double> cumulative;
  std::vector<Vec3> normals;
  cumulative.reserve(mesh.triangles.size());
  normals.reserve(mesh.triangles.size());
  double total = 0;
  for (const auto& t : mesh.triangles) {
    const Vec3 a = mesh.vertices[t[0]];
    const Vec3 n = cross(mesh.vertices[t[1]] - a, mesh.vertices[t[2]] - a);
    total += 0.5 * norm(n);
    cumulative.push_back(total);
    normals.push_back(normalized(n));
  }
  if (!(total > 0) || options.max_count == 0) {
    return markers;
  }
  const double radius = options.diameter_mm * 0.5;
  const double min_spacing2 = options.min_spacing_mm * options.min_spacing_mm;
  Rng rng(mix_seed(seed, 0x6D61726B657273ULL));  // "markers"
  for (std::uint32_t attempt = 0; attempt < options.attempts && markers.size() < options.max_count;
       ++attempt) {
    const double pick = rng.uniform() * total;
    const auto it = std::upper_bound(cumulative.begin(), cumulative.end(), pick);
    const auto index = static_cast<std::size_t>(std::min<std::ptrdiff_t>(
        it - cumulative.begin(), static_cast<std::ptrdiff_t>(cumulative.size()) - 1));
    double u = rng.uniform();
    double v = rng.uniform();
    if (u + v > 1) {
      u = 1 - u;
      v = 1 - v;
    }
    const auto& t = mesh.triangles[index];
    const Vec3 a = mesh.vertices[t[0]];
    const Vec3 center = a + ((mesh.vertices[t[1]] - a) * u) + ((mesh.vertices[t[2]] - a) * v);
    const Vec3 normal = normals[index];
    if (normal.z < kMinNormalZ) {
      continue;
    }
    bool too_close = false;
    for (const Marker& m : markers) {
      const Vec3 d = m.center - center;
      if (dot(d, d) < min_spacing2) {
        too_close = true;
        break;
      }
    }
    if (too_close) {
      continue;
    }
    // Nothing in front of the disc.
    if (bvh.occluded(center + (normal * 1e-3), normal, 0,
                     std::numeric_limits<double>::infinity())) {
      continue;
    }
    if (!rests_on_surface(bvh, center, normal, radius)) {
      continue;
    }
    markers.push_back({static_cast<std::uint32_t>(markers.size()), center, normal});
  }
  return markers;
}

}  // namespace fe::scanner
