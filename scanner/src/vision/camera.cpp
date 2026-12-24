#include "flowengine_scanner/camera.h"

#include <array>
#include <cmath>
#include <cstddef>
#include <optional>
#include <string>
#include <string_view>

#include "flowengine/status.h"

#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"

namespace fe::scanner {
namespace {

constexpr int kMaxUndistortIterations = 50;
constexpr int kMinImageSize = 16;
constexpr int kMaxImageSize = 65536;
constexpr double kUnitTolerance = 1e-6;

bool finite(double v) noexcept {
  return std::isfinite(v);
}

Status check_camera(const CameraIntrinsics& c, std::string_view name) {
  const std::string prefix = "calibration: " + std::string(name) + " camera ";
  if (c.width < kMinImageSize || c.width > kMaxImageSize || c.height < kMinImageSize ||
      c.height > kMaxImageSize) {
    return invalid_argument_error(prefix + "image size " + std::to_string(c.width) + "x" +
                                  std::to_string(c.height) + " out of range");
  }
  const Distortion& d = c.distortion;
  for (const double v : {c.fx, c.fy, c.cx, c.cy, d.k1, d.k2, d.p1, d.p2, d.k3}) {
    if (!finite(v)) {
      return invalid_argument_error(prefix + "has a non-finite parameter");
    }
  }
  if (!(c.fx > 0) || !(c.fy > 0)) {
    return invalid_argument_error(prefix + "focal length must be positive");
  }
  if (c.cx < -0.5 || c.cy < -0.5 || c.cx > c.width - 0.5 || c.cy > c.height - 0.5) {
    return invalid_argument_error(prefix + "principal point outside the image");
  }
  return {};
}

}  // namespace

Vec2 distort(const Distortion& d, Vec2 undistorted) noexcept {
  std::array<double, 4> jacobian{};
  return distort(d, undistorted, jacobian);
}

Vec2 distort(const Distortion& d, Vec2 undistorted, std::array<double, 4>& jacobian) noexcept {
  const double x = undistorted.x;
  const double y = undistorted.y;
  const double r2 = (x * x) + (y * y);
  const double radial = 1.0 + (r2 * (d.k1 + (r2 * (d.k2 + (r2 * d.k3)))));
  // d(radial)/d(r2)
  const double dradial = d.k1 + (r2 * ((2.0 * d.k2) + (3.0 * d.k3 * r2)));
  const Vec2 out{(x * radial) + (2.0 * d.p1 * x * y) + (d.p2 * (r2 + (2.0 * x * x))),
                 (y * radial) + (d.p1 * (r2 + (2.0 * y * y))) + (2.0 * d.p2 * x * y)};
  // d(r2)/dx = 2x, d(r2)/dy = 2y.
  jacobian[0] = radial + (x * dradial * 2.0 * x) + (2.0 * d.p1 * y) + (d.p2 * 6.0 * x);
  jacobian[1] = (x * dradial * 2.0 * y) + (2.0 * d.p1 * x) + (d.p2 * 2.0 * y);
  jacobian[2] = (y * dradial * 2.0 * x) + (d.p1 * 2.0 * x) + (2.0 * d.p2 * y);
  jacobian[3] = radial + (y * dradial * 2.0 * y) + (d.p1 * 6.0 * y) + (2.0 * d.p2 * x);
  return out;
}

Result<Vec2> undistort(const Distortion& d, Vec2 distorted) {
  Vec2 p = distorted;
  for (int i = 0; i < kMaxUndistortIterations; ++i) {
    std::array<double, 4> j{};
    const Vec2 f = distort(d, p, j) - distorted;
    if (std::abs(f.x) < 1e-15 && std::abs(f.y) < 1e-15) {
      return p;
    }
    const double det = (j[0] * j[3]) - (j[1] * j[2]);
    if (!(std::abs(det) > 1e-12)) {
      break;
    }
    const Vec2 step{((j[3] * f.x) - (j[1] * f.y)) / det, ((j[0] * f.y) - (j[2] * f.x)) / det};
    p = p - step;
    if (!std::isfinite(p.x) || !std::isfinite(p.y)) {
      break;
    }
    if (std::abs(step.x) < 1e-16 && std::abs(step.y) < 1e-16) {
      return p;
    }
  }
  const Vec2 residual = distort(d, p) - distorted;
  if (std::isfinite(p.x) && std::isfinite(p.y) && norm(residual) < 1e-12) {
    return p;
  }
  return failed_precondition_error("undistortion did not converge");
}

std::optional<Vec2> project(const CameraIntrinsics& camera, Vec3 p) noexcept {
  if (!(p.z > 0)) {
    return std::nullopt;
  }
  return normalized_to_pixel(camera, {p.x / p.z, p.y / p.z});
}

Vec2 normalized_to_pixel(const CameraIntrinsics& camera, Vec2 undistorted) noexcept {
  const Vec2 d = distort(camera.distortion, undistorted);
  return {(camera.fx * d.x) + camera.cx, (camera.fy * d.y) + camera.cy};
}

Result<Vec2> pixel_to_normalized(const CameraIntrinsics& camera, Vec2 pixel) {
  if (!(camera.fx != 0) || !(camera.fy != 0)) {
    return invalid_argument_error("camera focal length is zero");
  }
  const Vec2 distorted{(pixel.x - camera.cx) / camera.fx, (pixel.y - camera.cy) / camera.fy};
  return undistort(camera.distortion, distorted);
}

Result<Vec3> unproject(const CameraIntrinsics& camera, Vec2 pixel) {
  FE_ASSIGN_OR_RETURN(const Vec2 n, pixel_to_normalized(camera, pixel));
  return Vec3{n.x, n.y, 1.0};
}

bool in_image(const CameraIntrinsics& camera, Vec2 pixel) noexcept {
  return pixel.x >= -0.5 && pixel.y >= -0.5 && pixel.x < camera.width - 0.5 &&
         pixel.y < camera.height - 0.5;
}

LaserPlane transform_plane(const RigidTransform& t, const LaserPlane& plane) noexcept {
  // A point X' = R X + t lies on the plane when dot(n, X) + d = 0, i.e.
  // dot(R n, X') + d - dot(R n, t) = 0.
  const Vec3 n = t.apply_direction(plane.normal);
  return {n, plane.offset - dot(n, t.translation)};
}

Status validate_calibration(const StereoCalibration& calibration, std::size_t min_planes) {
  FE_RETURN_IF_ERROR(check_camera(calibration.left, "left"));
  FE_RETURN_IF_ERROR(check_camera(calibration.right, "right"));
  const RigidTransform& t = calibration.right_from_left;
  for (std::size_t i = 0; i < 3; ++i) {
    for (std::size_t j = 0; j < 3; ++j) {
      if (!finite(t.rotation(i, j))) {
        return invalid_argument_error("calibration: non-finite rotation");
      }
    }
    if (!finite(t.translation[i])) {
      return invalid_argument_error("calibration: non-finite translation");
    }
  }
  const Mat3 gram = transpose(t.rotation) * t.rotation;
  if (frobenius_norm(gram - Mat3::identity()) > kUnitTolerance ||
      std::abs(determinant(t.rotation) - 1.0) > kUnitTolerance) {
    return invalid_argument_error("calibration: right_from_left is not a rotation");
  }
  if (!(norm(t.translation) > 0)) {
    return invalid_argument_error("calibration: zero stereo baseline");
  }
  if (calibration.laser_planes.size() < min_planes) {
    return invalid_argument_error(
        "calibration: " + std::to_string(calibration.laser_planes.size()) +
        " laser planes, need at least " + std::to_string(min_planes));
  }
  for (std::size_t i = 0; i < calibration.laser_planes.size(); ++i) {
    const LaserPlane& p = calibration.laser_planes[i];
    if (!finite(p.normal.x) || !finite(p.normal.y) || !finite(p.normal.z) || !finite(p.offset)) {
      return invalid_argument_error("calibration: laser plane " + std::to_string(i) +
                                    " is not finite");
    }
    if (std::abs(norm(p.normal) - 1.0) > kUnitTolerance) {
      return invalid_argument_error("calibration: laser plane " + std::to_string(i) +
                                    " normal is not a unit vector");
    }
  }
  return {};
}

}  // namespace fe::scanner
