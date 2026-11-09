// Per-frame payloads of the recognition and reconstruction nodes (design §2.3), and their
// versioned little-endian binary encodings.
//
//   Stripes2D  one camera's laser stripe centres          (scan.laser_extract)
//   Markers2D  both cameras' marker ellipses               (scan.marker_detect)
//   Points3D   reconstructed laser points, left camera     (scan.laser_recon)
//   Markers3D  reconstructed marker centres, left camera   (scan.marker_recon)
//
// Pixel coordinates follow image.h (integer coordinates at pixel centres). 3D coordinates are
// millimetres in the left camera frame.
//
// Encodings (all integers and IEEE-754 doubles little-endian; every one starts with a 4-byte
// magic and a u32 version, currently 1):
//   stripes2d  "FES2" u64 frame, u32 camera (0 left, 1 right), i32 width, i32 height,
//              u32 segment count, u32 point count, points (f64 centre u v, f64 normal u v,
//              f64 width, f64 strength, u32 segment)
//   markers2d  "FEM2" u64 frame, i32 width, i32 height, then for the left and the right
//              camera: u32 count, ellipses
//   points3d   "FEP3" u64 frame, u32 count, points (f64 x y z, u32 plane, f64 residual)
//   markers3d  "FEM3" u64 frame, u32 count, markers (f64 x y z, ellipse left, ellipse right,
//              f64 epipolar residual)
//   ellipse    f64 centre u v, f64 semi-major, f64 semi-minor, f64 angle, f64 residual,
//              u32 edge points
// A decoder rejects another magic, a newer version, truncated input, trailing bytes, counts
// larger than the input can hold, a camera other than 0 / 1, and a stripe point whose segment
// is not below the segment count.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/math.h"

namespace fe::scanner {

inline constexpr std::string_view kStripes2DDataType = "scan.stripes2d";
inline constexpr std::string_view kMarkers2DDataType = "scan.markers2d";
inline constexpr std::string_view kPoints3DDataType = "scan.points3d";
inline constexpr std::string_view kMarkers3DDataType = "scan.markers3d";

inline constexpr std::uint32_t kStripes2DFormatVersion = 1;
inline constexpr std::uint32_t kMarkers2DFormatVersion = 1;
inline constexpr std::uint32_t kPoints3DFormatVersion = 1;
inline constexpr std::uint32_t kMarkers3DFormatVersion = 1;

inline constexpr std::uint32_t kLeftCamera = 0;
inline constexpr std::uint32_t kRightCamera = 1;

// A sub-pixel point on the centre line of a laser stripe.
struct StripePoint {
  Vec2 center;
  // Unit normal of the stripe (across it), in pixels.
  Vec2 normal;
  // Estimated Gaussian sigma of the stripe profile across the stripe (px).
  double width = 0;
  // Ridge strength: minus the second derivative across the stripe (DN / px^2), after the
  // Gaussian smoothing of the extractor.
  double strength = 0;
  // Linked segment, 0 .. Stripes2D::segment_count - 1.
  std::uint32_t segment = 0;
};

// One camera's stripe points of a frame, grouped by segment (ascending) and ordered along each
// segment.
struct Stripes2D {
  std::uint64_t frame = 0;
  std::uint32_t camera = kLeftCamera;
  std::int32_t width = 0;
  std::int32_t height = 0;
  std::uint32_t segment_count = 0;
  std::vector<StripePoint> points;
};

// A marker outline fitted as an ellipse.
struct Ellipse2D {
  Vec2 center;
  double semi_major = 0;
  double semi_minor = 0;
  // Angle of the major axis from the +u axis, radians in (-pi/2, pi/2].
  double angle = 0;
  // Quality: RMS distance of the edge points from the fitted ellipse (px).
  double residual = 0;
  // Edge points the fit used.
  std::uint32_t edge_points = 0;
};

// Both cameras' markers of a frame.
struct Markers2D {
  std::uint64_t frame = 0;
  std::int32_t width = 0;
  std::int32_t height = 0;
  std::vector<Ellipse2D> left;
  std::vector<Ellipse2D> right;
};

struct LaserPoint3D {
  // Left camera frame (mm).
  Vec3 point;
  // Index of the calibrated laser plane the point lies on.
  std::uint32_t plane = 0;
  // Quality: distance of the triangulated point from its laser plane (mm).
  double residual = 0;
};

struct Points3D {
  std::uint64_t frame = 0;
  std::vector<LaserPoint3D> points;
};

struct Marker3D {
  // Left camera frame (mm).
  Vec3 center;
  // The 2D observations the centre was triangulated from (for bundle adjustment).
  Ellipse2D left;
  Ellipse2D right;
  // Quality: distance of the right centre from the left centre's epipolar line (px).
  double epipolar_residual = 0;
};

struct Markers3D {
  std::uint64_t frame = 0;
  std::vector<Marker3D> markers;
};

std::vector<std::uint8_t> encode_stripes2d(const Stripes2D& stripes);
Result<Stripes2D> decode_stripes2d(const std::uint8_t* data, std::size_t size);

std::vector<std::uint8_t> encode_markers2d(const Markers2D& markers);
Result<Markers2D> decode_markers2d(const std::uint8_t* data, std::size_t size);

std::vector<std::uint8_t> encode_points3d(const Points3D& points);
Result<Points3D> decode_points3d(const std::uint8_t* data, std::size_t size);

std::vector<std::uint8_t> encode_markers3d(const Markers3D& markers);
Result<Markers3D> decode_markers3d(const std::uint8_t* data, std::size_t size);

}  // namespace fe::scanner
