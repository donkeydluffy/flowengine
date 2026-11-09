// Pinhole cameras with radial-tangential (Brown-Conrady, OpenCV order) distortion, laser
// planes, and the stereo rig calibration. Pixel coordinates follow image.h (integer
// coordinates at pixel centres). Camera frames: x right, y down, z forward (optical axis).
#pragma once

#include <array>
#include <cstddef>
#include <optional>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"

namespace fe::scanner {

// With r^2 = x^2 + y^2 on the undistorted normalized plane (x, y) = (X/Z, Y/Z):
//   radial = 1 + k1 r^2 + k2 r^4 + k3 r^6
//   x_d = x radial + 2 p1 x y + p2 (r^2 + 2 x^2)
//   y_d = y radial + p1 (r^2 + 2 y^2) + 2 p2 x y
struct Distortion {
  double k1 = 0;
  double k2 = 0;
  double p1 = 0;
  double p2 = 0;
  double k3 = 0;
};

struct CameraIntrinsics {
  int width = 0;
  int height = 0;
  double fx = 0;
  double fy = 0;
  double cx = 0;
  double cy = 0;
  Distortion distortion;
};

// Distorts an undistorted normalized point.
Vec2 distort(const Distortion& d, Vec2 undistorted) noexcept;
// As distort(), also returning the 2x2 Jacobian d(distorted)/d(undistorted), row-major.
Vec2 distort(const Distortion& d, Vec2 undistorted, std::array<double, 4>& jacobian) noexcept;
// Inverts distort() by Newton iteration from `distorted`. FailedPrecondition when it does
// not converge (a point far outside the region where the model is invertible).
Result<Vec2> undistort(const Distortion& d, Vec2 distorted);

// Pixel of the camera-frame point `p`; nullopt when p.z <= 0. The pixel may lie outside the
// image (see in_image()).
std::optional<Vec2> project(const CameraIntrinsics& camera, Vec3 p) noexcept;
// Pixel of an undistorted normalized point.
Vec2 normalized_to_pixel(const CameraIntrinsics& camera, Vec2 undistorted) noexcept;
// Undistorted normalized point of a pixel (undistort()'s errors).
Result<Vec2> pixel_to_normalized(const CameraIntrinsics& camera, Vec2 pixel);
// Viewing ray of a pixel: the camera-frame direction (x, y, 1) through it.
Result<Vec3> unproject(const CameraIntrinsics& camera, Vec2 pixel);
// Whether `pixel` lies in [-0.5, width - 0.5) x [-0.5, height - 0.5).
bool in_image(const CameraIntrinsics& camera, Vec2 pixel) noexcept;

// The plane {X : dot(normal, X) + offset = 0}, `normal` of unit length.
struct LaserPlane {
  Vec3 normal{0, 0, 1};
  double offset = 0;

  double signed_distance(Vec3 x) const noexcept { return dot(normal, x) + offset; }
};

// The plane expressed in another frame: `t` maps this plane's frame to the target frame.
LaserPlane transform_plane(const RigidTransform& t, const LaserPlane& plane) noexcept;

// Calibration of a stereo laser scanner. Laser planes are expressed in the left camera frame.
struct StereoCalibration {
  CameraIntrinsics left;
  CameraIntrinsics right;
  // Maps left camera coordinates to right camera coordinates.
  RigidTransform right_from_left;
  std::vector<LaserPlane> laser_planes;
};

// Checks the values of a calibration (decode_calibration() checks only the structure):
// every number finite; image sizes 16..65536 px; fx, fy > 0; the principal point inside the
// image; right_from_left a rotation (orthonormal within 1e-6, determinant +1) with a non-zero
// baseline; every laser plane normal of unit length within 1e-6. `min_planes` is the number
// of laser planes the caller needs. InvalidArgument naming the first bad value.
Status validate_calibration(const StereoCalibration& calibration, std::size_t min_planes = 0);

}  // namespace fe::scanner
