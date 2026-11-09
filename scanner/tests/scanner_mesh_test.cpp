// Meshes: BVH ray casting against procedural shapes, the PLY reader, marker placement.
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <limits>
#include <optional>
#include <string>
#include <vector>

#include "doctest/doctest.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/random.h"
#include "flowengine_scanner/scene.h"

namespace {

using fe::scanner::Bvh;
using fe::scanner::RayHit;
using fe::scanner::TriangleMesh;
using fe::scanner::Vec3;

constexpr double kInf = std::numeric_limits<double>::infinity();

// Brute-force closest hit, for comparison with the BVH.
std::optional<double> brute_force(const TriangleMesh& mesh, Vec3 o, Vec3 d) {
  std::optional<double> best;
  for (const auto& t : mesh.triangles) {
    const Vec3 a = mesh.vertices[t[0]];
    const Vec3 e1 = mesh.vertices[t[1]] - a;
    const Vec3 e2 = mesh.vertices[t[2]] - a;
    const Vec3 p = fe::scanner::cross(d, e2);
    const double det = fe::scanner::dot(e1, p);
    if (det == 0) {
      continue;
    }
    const Vec3 s = o - a;
    const double u = fe::scanner::dot(s, p) / det;
    const Vec3 q = fe::scanner::cross(s, e1);
    const double v = fe::scanner::dot(d, q) / det;
    const double tt = fe::scanner::dot(e2, q) / det;
    if (u >= 0 && v >= 0 && u + v <= 1 && tt > 0 && (!best || tt < *best)) {
      best = tt;
    }
  }
  return best;
}

}  // namespace

TEST_CASE("ray casting against procedural shapes") {
  const TriangleMesh plane = fe::scanner::make_plane(100, 50, 4);
  REQUIRE(plane.validate().ok());
  const Bvh plane_bvh(plane);
  std::optional<RayHit> hit = plane_bvh.intersect({10, 5, 30}, {0, 0, -1}, 0, kInf);
  REQUIRE(hit.has_value());
  CHECK(hit->t == doctest::Approx(30));
  CHECK(hit->normal.z == doctest::Approx(1));
  CHECK_FALSE(plane_bvh.intersect({60, 0, 30}, {0, 0, -1}, 0, kInf).has_value());  // beside
  CHECK_FALSE(plane_bvh.intersect({10, 5, 30}, {0, 0, 1}, 0, kInf).has_value());   // away
  CHECK_FALSE(plane_bvh.intersect({10, 5, 30}, {0, 0, -1}, 0, 29).has_value());    // t_max

  const TriangleMesh sphere = fe::scanner::make_sphere({0, 0, 0}, 50, 64, 128);
  const Bvh sphere_bvh(sphere);
  fe::scanner::Rng rng(21);
  for (int i = 0; i < 200; ++i) {
    const Vec3 dir = fe::scanner::normalized({rng.normal(), rng.normal(), rng.normal()});
    // From outside towards the centre: hit at 200 - r, within the faceting sagitta.
    hit = sphere_bvh.intersect(dir * 200.0, -dir, 0, kInf);
    REQUIRE(hit.has_value());
    CHECK(std::abs(hit->t - 150.0) < 0.1);
    CHECK(fe::scanner::dot(hit->normal, dir) > 0.99);
    // From the centre outwards: the inside of the shell, back-facing.
    hit = sphere_bvh.intersect({0, 0, 0}, dir, 0, kInf);
    REQUIRE(hit.has_value());
    CHECK(fe::scanner::dot(hit->normal, dir) > 0.99);
  }

  const TriangleMesh box = fe::scanner::make_box({-10, -20, -30}, {10, 20, 30});
  const Bvh box_bvh(box);
  const std::vector<std::pair<Vec3, Vec3>> axes = {
      {{1, 0, 0}, {10, 0, 0}},   {{-1, 0, 0}, {-10, 0, 0}}, {{0, 1, 0}, {0, 20, 0}},
      {{0, -1, 0}, {0, -20, 0}}, {{0, 0, 1}, {0, 0, 30}},   {{0, 0, -1}, {0, 0, -30}}};
  for (const auto& [axis, face] : axes) {
    hit = box_bvh.intersect(axis * 100.0, -axis, 0, kInf);
    REQUIRE(hit.has_value());
    CHECK(fe::scanner::norm((axis * 100.0) - (axis * hit->t) - face) < 1e-9);
    CHECK(fe::scanner::norm(hit->normal - axis) < 1e-12);  // outward
  }
  CHECK(box_bvh.occluded({0, 0, 100}, {0, 0, -1}, 0, kInf));
  CHECK_FALSE(box_bvh.occluded({0, 0, 100}, {0, 0, -1}, 0, 69));

  // The test part: the post top at z = 65 above its centre, the slab elsewhere, and the post
  // hiding the slab from a low oblique view.
  const TriangleMesh part = fe::scanner::make_test_part();
  REQUIRE(part.validate().ok());
  const Bvh part_bvh(part);
  hit = part_bvh.intersect({45, 25, 200}, {0, 0, -1}, 0, kInf);
  REQUIRE(hit.has_value());
  CHECK(hit->t == doctest::Approx(135));
  hit = part_bvh.intersect({70, -55, 200}, {0, 0, -1}, 0, kInf);
  REQUIRE(hit.has_value());
  CHECK(hit->t == doctest::Approx(180));  // slab top
  CHECK(part_bvh.occluded({75, 25, 20}, Vec3{-100, 25, 40} - Vec3{75, 25, 20}, 1e-6, 1.0));
  CHECK_FALSE(part_bvh.occluded({75, 25, 20}, Vec3{75, 25, 300} - Vec3{75, 25, 20}, 1e-6, 1.0));

  // The BVH agrees with brute force on random rays.
  for (int i = 0; i < 500; ++i) {
    const Vec3 o{rng.uniform(-150, 150), rng.uniform(-150, 150), rng.uniform(-50, 200)};
    const Vec3 target{rng.uniform(-80, 80), rng.uniform(-60, 60), rng.uniform(0, 65)};
    const Vec3 d = target - o;
    const std::optional<RayHit> fast = part_bvh.intersect(o, d, 0, kInf);
    const std::optional<double> slow = brute_force(part, o, d);
    REQUIRE(fast.has_value() == slow.has_value());
    if (fast) {
      CHECK(fast->t == doctest::Approx(*slow).epsilon(1e-12));
    }
  }
}

TEST_CASE("PLY reader: ASCII and binary little-endian round trips") {
  // Two triangles and a quad (triangulated as a fan), plus extra properties and an element
  // the reader skips.
  const std::string ascii =
      "ply\n"
      "format ascii 1.0\n"
      "comment written by the test\n"
      "element vertex 5\n"
      "property float x\n"
      "property float y\n"
      "property float z\n"
      "property uchar red\n"
      "element face 2\n"
      "property list uchar int vertex_indices\n"
      "element edge 1\n"
      "property int vertex1\n"
      "property int vertex2\n"
      "end_header\n"
      "0 0 0 255\n"
      "1 0 0 255\n"
      "1 1 0 255\n"
      "0 1 0.5 255\n"
      "-1.25 2.5e1 3 7\n"
      "3 0 1 2\n"
      "4 0 2 3 4\n"
      "0 1\n";
  const std::string path = "scanner_mesh_test_ascii.ply";
  REQUIRE(
      fe::scanner::write_file(path, std::vector<std::uint8_t>(ascii.begin(), ascii.end())).ok());
  const fe::Result<TriangleMesh> mesh = fe::scanner::load_ply(path);
  std::remove(path.c_str());
  REQUIRE(mesh.ok());
  REQUIRE(mesh->vertices.size() == 5);
  CHECK(mesh->vertices[4].x == -1.25);
  CHECK(mesh->vertices[4].y == 25.0);
  CHECK(mesh->vertices[3].z == 0.5);
  REQUIRE(mesh->triangles.size() == 3);
  CHECK(mesh->triangles[1] == std::array<std::uint32_t, 3>{0, 2, 3});
  CHECK(mesh->triangles[2] == std::array<std::uint32_t, 3>{0, 3, 4});

  // Binary: the test part, written with double coordinates and int indices.
  const TriangleMesh part = fe::scanner::make_test_part();
  std::string header = "ply\nformat binary_little_endian 1.0\nelement vertex " +
                       std::to_string(part.vertices.size()) +
                       "\nproperty double x\nproperty double y\nproperty double z\n"
                       "element face " +
                       std::to_string(part.triangles.size()) +
                       "\nproperty list uchar uint vertex_indices\nend_header\n";
  std::vector<std::uint8_t> bytes(header.begin(), header.end());
  const auto put = [&bytes](const void* p, std::size_t n) {
    // The test runs on little-endian hosts (every supported platform).
    const auto* b = static_cast<const std::uint8_t*>(p);
    bytes.insert(bytes.end(), b, b + n);
  };
  for (const Vec3& v : part.vertices) {
    put(&v.x, 8);
    put(&v.y, 8);
    put(&v.z, 8);
  }
  for (const auto& t : part.triangles) {
    const std::uint8_t three = 3;
    put(&three, 1);
    put(t.data(), 12);
  }
  const fe::Result<TriangleMesh> back = fe::scanner::parse_ply(bytes.data(), bytes.size());
  REQUIRE(back.ok());
  REQUIRE(back->vertices.size() == part.vertices.size());
  REQUIRE(back->triangles == part.triangles);
  for (std::size_t i = 0; i < part.vertices.size(); ++i) {
    CHECK(back->vertices[i].x == part.vertices[i].x);
    CHECK(back->vertices[i].z == part.vertices[i].z);
  }

  // Malformed input.
  const auto parse = [](const std::string& text) {
    return fe::scanner::parse_ply(reinterpret_cast<const std::uint8_t*>(text.data()), text.size());
  };
  CHECK_FALSE(parse("plx\n").ok());
  CHECK_FALSE(parse("ply\nformat binary_big_endian 1.0\nelement vertex 0\nend_header\n").ok());
  CHECK_FALSE(
      parse("ply\nformat ascii 1.0\nelement vertex 1\nproperty float x\nend_header\n0\n").ok());
  CHECK_FALSE(parse("ply\nformat ascii 1.0\nelement vertex 1\nproperty float x\nproperty float y\n"
                    "property float z\nelement face 1\nproperty list uchar int vertex_indices\n"
                    "end_header\n0 0 0\n3 0 0 1\n")
                  .ok());  // index out of range
  // An element without properties and a huge count is rejected, not looped over.
  CHECK_FALSE(parse("ply\nformat ascii 1.0\nelement junk 18446744073709551615\n"
                    "element vertex 0\nproperty float x\nproperty float y\nproperty float z\n"
                    "end_header\n")
                  .ok());
  // A count larger than the body is rejected before anything is reserved.
  CHECK_FALSE(parse("ply\nformat ascii 1.0\nelement vertex 1000000000\nproperty float x\n"
                    "property float y\nproperty float z\nend_header\n0 0 0\n")
                  .ok());
  // Binary face indices must be integers (2.5 is not truncated to 2).
  {
    std::string text =
        "ply\nformat binary_little_endian 1.0\nelement vertex 3\n"
        "property float x\nproperty float y\nproperty float z\nelement face 1\n"
        "property list uchar float vertex_indices\nend_header\n";
    std::vector<std::uint8_t> body(text.begin(), text.end());
    const auto put_float = [&body](float f) {
      const auto* b = reinterpret_cast<const std::uint8_t*>(&f);
      body.insert(body.end(), b, b + sizeof(f));
    };
    for (int i = 0; i < 9; ++i) {
      put_float(static_cast<float>(i));
    }
    body.push_back(3);
    put_float(0.0F);
    put_float(1.0F);
    put_float(2.5F);
    CHECK_FALSE(fe::scanner::parse_ply(body.data(), body.size()).ok());
    body[body.size() - 2] = 0x00;  // 2.5F = 0x40200000 -> 0x40000000 = 2.0F
    REQUIRE(fe::scanner::parse_ply(body.data(), body.size()).ok());
  }
  CHECK_FALSE(bytes.empty());
  CHECK_FALSE(fe::scanner::parse_ply(bytes.data(), bytes.size() - 1).ok());  // truncated
  CHECK(fe::scanner::load_ply("does_not_exist.ply").status().code() == fe::StatusCode::Unavailable);
}

TEST_CASE("markers are deterministic, spaced and on the surface") {
  const TriangleMesh part = fe::scanner::make_test_part();
  const Bvh bvh(part);
  fe::scanner::MarkerOptions options;
  const std::vector<fe::scanner::Marker> a = fe::scanner::place_markers(part, bvh, options, 5);
  const std::vector<fe::scanner::Marker> b = fe::scanner::place_markers(part, bvh, options, 5);
  const std::vector<fe::scanner::Marker> c = fe::scanner::place_markers(part, bvh, options, 6);
  MESSAGE("test part markers: " << a.size());
  REQUIRE(a.size() > 30);
  REQUIRE(a.size() == b.size());
  bool differs = a.size() != c.size();
  for (std::size_t i = 0; i < a.size(); ++i) {
    CHECK(a[i].id == i);
    CHECK(a[i].center.x == b[i].center.x);
    CHECK(a[i].center.y == b[i].center.y);
    if (i < c.size() && a[i].center.x != c[i].center.x) {
      differs = true;
    }
    for (std::size_t j = 0; j < i; ++j) {
      CHECK(fe::scanner::norm(a[i].center - a[j].center) >= options.min_spacing_mm);
    }
    // On the surface, facing outwards: a ray down the normal hits right at the marker.
    const std::optional<RayHit> hit =
        bvh.intersect(a[i].center + (a[i].normal * 5.0), -a[i].normal, 0, kInf);
    REQUIRE(hit.has_value());
    CHECK(hit->t == doctest::Approx(5.0).epsilon(1e-6));
    CHECK(a[i].normal.z >= -0.1);
  }
  CHECK(differs);
}
