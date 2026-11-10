// Stereo reconstruction of laser stripes and markers (design §2.4, S-2 and S-4).
//
// reconstruct_laser (scan.laser_recon):
//   1. Every stripe point is undistorted to the normalized plane of its camera.
//   2. Matching a left point under a plane hypothesis: the point is intersected with the
//      laser plane (depth within [min_depth_mm, max_depth_mm]) and projected into the right
//      image; the nearest right stripe point within match_radius_px names the right segment.
//      The correspondence is the intersection of the left point's epipolar line with a line
//      fitted to that segment's points within line_fit_radius_px (normalized plane). The
//      hypothesis fails when there is no such stripe, the stripe runs within
//      min_epipolar_angle_deg of the epipolar line, the correspondence lies more than
//      max_disparity_error_px from the projection, or the right stripe direction differs by
//      more than max_tangent_angle_deg from the one the plane predicts (the plane's
//      intersection with the plane through the left camera centre and the left tangent).
//   3. Plane voting per left segment: up to max_voters points spread evenly over the segment
//      try every plane. The segment takes the plane with the most successful matches when
//      they reach min_vote_fraction of the voters (and min_votes) and the runner-up has at
//      most max_runner_up_ratio of them, and the right segment most of those matches named;
//      otherwise the segment is ambiguous (or unmatched) and dropped. Every point of the
//      segment is then matched on that plane, restricted to that right segment.
//   4. The 3D point is the midpoint of the closest approach of the two viewing rays (the
//      plane only disambiguates). Points farther than max_plane_distance_mm from their
//      plane, and points inside a marker ellipse of either image grown by marker_margin_px,
//      are dropped.
//
// reconstruct_markers (scan.marker_recon): a left and a right ellipse match when the right
// centre lies within max_epipolar_px of the left centre's epipolar line, the triangulated
// depth is within range, and the marker radius each ellipse implies at the triangulated
// point (semi-major axis x depth / focal length) fits the known marker radius within
// max_size_error. A wrong pairing of two markers on the same epipolar line meets at another
// depth and fails the size check. When an ellipse still has several candidates, the one with
// the smallest epipolar residual is kept if every other candidate's residual is at least
// min_residual_gap_px larger; otherwise the ellipse is ambiguous and dropped. The centre is
// then triangulated from the projections of the disc centres instead of the ellipse centres: each
// image's conic gives two candidate disc normals, the pair that agrees across the cameras is taken,
// and the disc centre's image is the pole of the normal's vanishing line with respect to the
// conic (the ellipse centre of a tilted disc is biased by up to ~0.1 px at 20 px radius).
//
// Both functions expect a calibration that passed validate_calibration().
#pragma once

#include <array>
#include <cstddef>
#include <optional>

#include "flowengine/status.h"

#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/payloads.h"

namespace fe::scanner {

struct LaserReconOptions {
  double min_depth_mm = 50.0;
  double max_depth_mm = 2000.0;
  double match_radius_px = 2.0;
  // Points of a left segment that vote (spread evenly over it); bounds the cost of step 2.
  std::size_t max_voters = 16;
  double min_vote_fraction = 0.5;
  std::size_t min_votes = 5;
  double max_runner_up_ratio = 0.25;
  double line_fit_radius_px = 3.0;
  double min_epipolar_angle_deg = 10.0;
  double max_disparity_error_px = 0.5;
  double max_tangent_angle_deg = 10.0;
  double max_plane_distance_mm = 0.5;
  double marker_margin_px = 2.5;
};

struct MarkerReconOptions {
  double min_depth_mm = 50.0;
  double max_depth_mm = 2000.0;
  double max_epipolar_px = 1.0;
  // Diameter of the markers (mm), and the accepted relative error of the radius each image
  // implies at the triangulated point (semi-major axis x depth / focal length, up to
  // 1 / cos(angle off the optical axis) larger away from the image centre).
  double marker_diameter_mm = 6.0;
  double max_size_error = 0.1;
  // A match is kept only when every other candidate of either ellipse has an epipolar
  // residual at least this much larger (px).
  double min_residual_gap_px = 0.25;
};

// InvalidArgument for out-of-range options.
Status validate_laser_recon_options(const LaserReconOptions& options);
Status validate_marker_recon_options(const MarkerReconOptions& options);

// Counters of one reconstruct_laser() call.
struct LaserReconStats {
  std::size_t segments = 0;
  std::size_t ambiguous_segments = 0;
  std::size_t unmatched_segments = 0;
  std::size_t points_in_markers = 0;
};

// Reconstructs the left/right stripes of one frame into out.points (left camera frame);
// out.frame is left.frame. InvalidArgument when left/right are not the left/right camera,
// their image sizes differ from the calibration's, or the calibration has no laser plane.
Status reconstruct_laser(const StereoCalibration& calibration, const Stripes2D& left,
                         const Stripes2D& right, const Markers2D& markers,
                         const LaserReconOptions& options, Points3D& out,
                         LaserReconStats* stats = nullptr);

// Matches and triangulates the markers of one frame into out.markers (left camera frame,
// ordered by left ellipse); out.frame is markers.frame.
Status reconstruct_markers(const StereoCalibration& calibration, const Markers2D& markers,
                           const MarkerReconOptions& options, Markers3D& out);

// The images of a marker's disc centre on the undistorted normalized plane of each camera:
// the ellipse centres corrected for the perspective bias of a tilted disc (the correction
// reconstruct_markers() triangulates from), left then right. nullopt when either outline is
// degenerate (e.g. a zero axis); then only the ellipse centres are known.
std::optional<std::array<Vec2, 2>> marker_disc_centers(const StereoCalibration& calibration,
                                                       const Ellipse2D& left,
                                                       const Ellipse2D& right);

// Midpoint of the closest approach of the left ray (0, 0, 0) + s (x_left, 1) and the right
// ray through the normalized right point (both in their camera frame), in the left camera
// frame. False when the rays are parallel or the point is behind either camera.
bool triangulate_midpoint(const RigidTransform& right_from_left, Vec2 left_normalized,
                          Vec2 right_normalized, Vec3& out) noexcept;

}  // namespace fe::scanner
