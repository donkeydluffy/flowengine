// Bundle adjustment of the marker map (design §3, scan.bundle_adjust) and the rigid correction
// of each fragment.
//
// Variables: the keyframe poses world_from_camera (6-DoF; the first keyframe is held fixed, the
// gauge: the world frame stays the tracker's) and the marker positions (3-DoF, world). Scale is
// fixed by the stereo baseline of the calibration.
//
// Residual: per keyframe observation and camera, the projection of the marker (pinhole with
// distortion, camera.h) minus the observed image of the marker's centre, in pixels. The
// observed image is not the ellipse centre: the outline of a tilted disc is centred up to
// ~0.1 px away from the projection of the disc's centre. marker_image_centers() applies the
// correction scan.marker_recon uses for triangulation (the pole of the disc's vanishing line
// with respect to the outline conic, recon.h); an observation whose outline is degenerate keeps
// its ellipse centres. Loss: Huber on the length of each camera's 2D residual (huber_px).
//
// Solver: Levenberg-Marquardt (Marquardt scaling of the diagonal, Nielsen's damping update) on
// the IRLS normal equations. The poses are Schur-eliminated: each pose's 6x6 block couples only
// to the markers it observes, so the reduced system lives on the 3 x markers unknowns. Markers
// are bounded by the object (hundreds to a few thousand) while keyframes grow with the scan's
// length, so 3M < 6K for a long scan; the reduced system is never formed: preconditioned
// conjugate gradients (block-Jacobi, the 3x3 diagonal blocks of the Schur complement) apply it
// as H_mm x - H_mp H_pp^-1 H_pm x, one pass over the observations per product. Memory: one 6x3
// coupling block per observation, a 6x6 inverse per pose, 3x3 blocks per marker.
//
// Determinism: single-threaded, every sum in a fixed order (observations in input order), so
// the same input gives bit-identical output.
//
// Fragment correction: the rigid transform (weighted Kabsch, weights = observations) from a
// fragment's marker positions in the tracking map to the adjusted positions of the same
// markers. Fewer than three adjusted markers, or markers whose spread across their best line is
// below min_spread_mm (near-collinear: the rotation about the line is not determined), give the
// identity.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <string_view>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/fragments.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/tracking.h"

namespace fe::scanner {

struct BaObservation {
  // Indices into BaProblem::poses and BaProblem::points.
  std::uint32_t pose = 0;
  std::uint32_t point = 0;
  // The observed image of the marker centre in the left and the right camera (px).
  Vec2 left;
  Vec2 right;
};

struct BaProblem {
  // world_from_camera (left camera); poses[0] is held fixed.
  std::vector<RigidTransform> poses;
  // World (mm).
  std::vector<Vec3> points;
  std::vector<BaObservation> observations;
};

struct BaOptions {
  // Levenberg-Marquardt iterations (accepted or rejected steps), >= 0.
  std::size_t max_iterations = 50;
  // Huber threshold on a camera's residual length (px, > 0).
  double huber_px = 0.5;
  // Initial damping (> 0) relative to the diagonal of the normal equations.
  double initial_lambda = 1e-4;
  // Stop when an accepted step lowers the cost by less than this fraction (>= 0).
  double function_tolerance = 1e-10;
  // Conjugate gradients per step (>= 1) and the relative residual that ends them (> 0).
  std::size_t max_pcg_iterations = 500;
  double pcg_tolerance = 1e-8;
};

// InvalidArgument for out-of-range options.
Status validate_ba_options(const BaOptions& options);

struct BaSummary {
  std::size_t iterations = 0;
  std::size_t accepted = 0;
  std::size_t pcg_iterations = 0;
  // Huber cost (half the sum of the per-camera losses, px^2) and RMS reprojection error over
  // every camera observation (px), before and after.
  double cost_before = 0;
  double cost_after = 0;
  double rms_before_px = 0;
  double rms_after_px = 0;
  // The last accepted step met function_tolerance, or the step became negligible against the
  // values (1e-12 relative: no further progress at any damping). False: max_iterations or the
  // damping limit ended the loop.
  bool converged = false;
};

// Called at every iteration and every conjugate-gradient step; returning true aborts with
// StatusCode::Cancelled (the problem keeps the last accepted values).
using BaCancel = std::function<bool()>;

// Adjusts problem.poses (except poses[0]) and problem.points in place. InvalidArgument for bad
// options, an index out of range, or an observation that does not project into both cameras
// at the start (behind a camera); Cancelled when `cancel` returns true.
Result<BaSummary> bundle_adjust(const StereoCalibration& calibration, BaProblem& problem,
                                const BaOptions& options, const BaCancel& cancel = {});

// A point's pixels in the left and the right camera.
struct StereoPixel {
  Vec2 left;
  Vec2 right;
};

// The pixels of world point `p` seen from world_from_camera; nullopt when it is behind either
// camera.
std::optional<StereoPixel> project_stereo(const StereoCalibration& calibration,
                                          const RigidTransform& world_from_camera, Vec3 p) noexcept;

// The observed images of a marker's centre (see the file comment) from its two ellipses.
StereoPixel marker_image_centers(const StereoCalibration& calibration, const Marker3D& marker);

// The problem of one world epoch's export: every keyframe of `obs` (poses in keyframe order) and
// every map marker that a kept keyframe observes. Keyframes with fewer than `min_markers`
// observations of known markers are left out (their pose would not be determined).
struct BaInput {
  BaProblem problem;
  // Per problem point: its index in map.markers.
  std::vector<std::uint32_t> map_index;
  // Per problem pose: its index in obs.keyframes.
  std::vector<std::uint32_t> keyframe_index;
  // Per problem observation: the triangulated marker centre (camera frame), for
  // ba_consistency_mm().
  std::vector<Vec3> observed_camera;
  std::size_t keyframes_skipped = 0;
  std::size_t observations_skipped = 0;
};

Result<BaInput> build_ba_input(const StereoCalibration& calibration, const MarkerMapExport& map,
                               const MarkerObsExport& obs, std::size_t min_markers = 3);

// RMS over the observations of |pose x observed camera-frame centre - point| (mm): how well
// the poses and the map agree with the triangulated markers.
double ba_consistency_mm(const BaInput& input);

// The map with the adjusted positions of the problem's points (IDs, weights, counts, flags
// and frames unchanged; markers outside the problem keep their positions).
MarkerMapExport adjusted_map(const MarkerMapExport& map, const BaInput& input);
// The keyframes with their adjusted poses (left-out keyframes keep theirs).
MarkerObsExport adjusted_keyframes(const MarkerObsExport& obs, const BaInput& input);

struct FragmentFit {
  RigidTransform corrected_from_world;
  // False: the identity (too few adjusted markers or a degenerate layout).
  bool fitted = false;
  std::size_t markers = 0;
  // RMS and maximum distance of the corrected markers from their adjusted positions (mm).
  double rms_mm = 0;
  double max_mm = 0;
  // Largest displacement the correction applies to one of the fragment's markers (mm).
  double max_shift_mm = 0;
};

// The rigid correction of a fragment whose markers (tracking-map coordinates) are `markers`;
// `adjusted` maps a marker ID to its adjusted position, nullptr when the marker was not
// adjusted.
FragmentFit fit_fragment_correction(const std::vector<FragmentMarker>& markers,
                                    const std::function<const Vec3*(std::uint32_t)>& adjusted,
                                    double min_spread_mm = 5.0);

}  // namespace fe::scanner
