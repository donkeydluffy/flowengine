// Per-frame ground truth of the simulator, and its versioned little-endian binary encoding
// (also of the stereo calibration).
//
// Encodings (all integers and IEEE-754 doubles little-endian):
//   calibration  "FESC" magic, u32 version (1), camera left, camera right,
//                rigid transform right_from_left, u32 plane count, planes (normal, offset)
//   ground truth "FEGT" magic, u32 version (1), u64 frame, f64 time_s, rigid transform
//                world_from_left, u32 marker count, markers, u32 laser point count, points
//   camera       i32 width, i32 height, f64 fx fy cx cy k1 k2 p1 p2 k3
//   transform    9 f64 rotation (row-major), 3 f64 translation
// A decoder rejects another magic, a newer version, truncated input and trailing bytes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"

namespace fe::scanner {

// One camera's view of a marker.
struct MarkerImageTruth {
  // Projection of the marker's 3D centre.
  Vec2 projected_center;
  // Centre of the projected disc outline: the ellipse centre on the undistorted normalized
  // plane, mapped to pixels through the distortion. Differs from projected_center by the
  // perspective bias of a tilted disc.
  Vec2 ellipse_center;
};

// A marker fully visible (centre and rim unoccluded, front-facing) in both cameras.
struct MarkerTruth {
  std::uint32_t id = 0;
  Vec3 center_world;
  Vec3 normal_world;
  MarkerImageTruth left;
  MarkerImageTruth right;
};

// A laser point lit by the emitter and visible in both cameras, sampled at least a few
// pixels away from either end of its continuous stripe run in each image.
struct LaserPointTruth {
  std::uint32_t plane = 0;
  // The surface point in the left camera frame.
  Vec3 point_left;
  // Exact projections (with distortion).
  Vec2 pixel_left;
  Vec2 pixel_right;
  // Unit tangent of the stripe at the point in each image.
  Vec2 tangent_left;
  Vec2 tangent_right;
};

struct FrameGroundTruth {
  std::uint64_t frame = 0;
  // Exposure time from the start of the trajectory (frame / fps).
  double time_s = 0;
  // Rig pose: maps left camera coordinates to world coordinates.
  RigidTransform world_from_left;
  std::vector<MarkerTruth> markers;
  std::vector<LaserPointTruth> laser_points;
};

inline constexpr std::uint32_t kCalibrationFormatVersion = 1;
inline constexpr std::uint32_t kGroundTruthFormatVersion = 1;

std::vector<std::uint8_t> encode_calibration(const StereoCalibration& calibration);
Result<StereoCalibration> decode_calibration(const std::uint8_t* data, std::size_t size);

std::vector<std::uint8_t> encode_ground_truth(const FrameGroundTruth& truth);
Result<FrameGroundTruth> decode_ground_truth(const std::uint8_t* data, std::size_t size);
// Encoded size of a ground truth with this many markers and laser points.
std::size_t encoded_ground_truth_size(std::size_t markers, std::size_t laser_points) noexcept;

// Whole-file helpers (binary). Unavailable when the file cannot be opened, read or written.
Status write_file(const std::string& path, const std::vector<std::uint8_t>& bytes);
Result<std::vector<std::uint8_t>> read_file(const std::string& path);

}  // namespace fe::scanner
