// Camera model: distortion, its Jacobian, projection and unprojection round trips.
#include <array>
#include <cmath>
#include <optional>

#include "doctest/doctest.h"
#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/random.h"

namespace {

using fe::scanner::CameraIntrinsics;
using fe::scanner::Vec2;
using fe::scanner::Vec3;

CameraIntrinsics test_camera() {
  CameraIntrinsics c;
  c.width = 1600;
  c.height = 1200;
  c.fx = 2000;
  c.fy = 2010;
  c.cx = 801.3;
  c.cy = 597.8;
  c.distortion = {-0.12, 0.18, 0.0009, -0.0006, -0.05};
  return c;
}

}  // namespace

TEST_CASE("distortion Jacobian matches finite differences") {
  const fe::scanner::Distortion d = test_camera().distortion;
  fe::scanner::Rng rng(11);
  for (int i = 0; i < 200; ++i) {
    const Vec2 p{rng.uniform(-0.5, 0.5), rng.uniform(-0.4, 0.4)};
    std::array<double, 4> j{};
    fe::scanner::distort(d, p, j);
    constexpr double kH = 1e-7;
    const Vec2 dx =
        (fe::scanner::distort(d, {p.x + kH, p.y}) - fe::scanner::distort(d, {p.x - kH, p.y})) /
        (2 * kH);
    const Vec2 dy =
        (fe::scanner::distort(d, {p.x, p.y + kH}) - fe::scanner::distort(d, {p.x, p.y - kH})) /
        (2 * kH);
    CHECK(j[0] == doctest::Approx(dx.x).epsilon(1e-7));
    CHECK(j[2] == doctest::Approx(dx.y).epsilon(1e-7).scale(1));
    CHECK(j[1] == doctest::Approx(dy.x).epsilon(1e-7).scale(1));
    CHECK(j[3] == doctest::Approx(dy.y).epsilon(1e-7));
  }
}

TEST_CASE("unproject inverts project over the whole image, with distortion") {
  const CameraIntrinsics camera = test_camera();
  double worst_pixel = 0;
  double worst_ray = 0;
  for (int y = 0; y <= camera.height; y += 25) {
    for (int x = 0; x <= camera.width; x += 25) {
      const Vec2 pixel{x - 0.5, y - 0.5};
      const fe::Result<Vec3> ray = fe::scanner::unproject(camera, pixel);
      REQUIRE(ray.ok());
      CHECK(ray->z == 1.0);
      const std::optional<Vec2> back = fe::scanner::project(camera, *ray * 300.0);
      REQUIRE(back.has_value());
      worst_pixel = std::max(worst_pixel, fe::scanner::norm(*back - pixel));
    }
  }
  fe::scanner::Rng rng(12);
  for (int i = 0; i < 2000; ++i) {
    const Vec3 p{rng.uniform(-110, 110), rng.uniform(-85, 85), rng.uniform(250, 350)};
    const std::optional<Vec2> pixel = fe::scanner::project(camera, p);
    REQUIRE(pixel.has_value());
    const fe::Result<Vec3> ray = fe::scanner::unproject(camera, *pixel);
    REQUIRE(ray.ok());
    worst_ray = std::max(worst_ray, fe::scanner::norm(*ray - (p / p.z)));
  }
  MESSAGE("worst pixel round trip error " << worst_pixel << " px, ray error " << worst_ray);
  CHECK(worst_pixel < 1e-9);
  CHECK(worst_ray < 1e-12);
}

TEST_CASE("projection basics") {
  CameraIntrinsics camera = test_camera();
  camera.distortion = {};
  const std::optional<Vec2> center = fe::scanner::project(camera, {0, 0, 100});
  REQUIRE(center.has_value());
  CHECK(center->x == camera.cx);
  CHECK(center->y == camera.cy);
  CHECK_FALSE(fe::scanner::project(camera, {0, 0, 0}).has_value());
  CHECK_FALSE(fe::scanner::project(camera, {1, 1, -5}).has_value());
  CHECK(fe::scanner::in_image(camera, {-0.5, -0.5}));
  CHECK_FALSE(fe::scanner::in_image(camera, {1599.5, 3}));
  CHECK_FALSE(fe::scanner::in_image(camera, {-0.51, 3}));
}

TEST_CASE("undistortion reports failure instead of a wrong answer") {
  const fe::scanner::Distortion d{-0.4, 0.0, 0, 0, 0};
  CHECK(fe::scanner::undistort(d, {0.2, 0.1}).ok());
  CHECK_FALSE(fe::scanner::undistort(d, {std::nan(""), 0.1}).ok());
  CHECK_FALSE(fe::scanner::undistort(d, {1e300, 1e300}).ok());
}

TEST_CASE("laser planes transform between frames") {
  fe::scanner::Rng rng(13);
  const fe::scanner::RigidTransform t{fe::scanner::so3_exp({0.3, -0.2, 1.1}), {10, -20, 5}};
  const fe::scanner::LaserPlane plane{fe::scanner::normalized({0.2, 0.9, -0.1}), 42};
  const fe::scanner::LaserPlane moved = fe::scanner::transform_plane(t, plane);
  for (int i = 0; i < 20; ++i) {
    // A point on the plane stays on the transformed plane.
    Vec3 p{rng.uniform(-50, 50), rng.uniform(-50, 50), rng.uniform(-50, 50)};
    p = p - (plane.normal * plane.signed_distance(p));
    CHECK(std::abs(plane.signed_distance(p)) < 1e-12);
    CHECK(std::abs(moved.signed_distance(t.apply(p))) < 1e-12);
  }
}
