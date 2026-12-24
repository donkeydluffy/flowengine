// Stereo laser scanner simulator: renders the left and right 8-bit images of a hand-held
// scanner moving around a mesh with markers, plus each frame's ground truth.
//
// Rig: two convergent cameras `baseline_mm` apart whose optical axes meet at
// `working_distance_mm` in front of the rig centre (the midpoint between them), and a laser
// emitter at the rig centre projecting `laser_planes` planes as two crossing families of
// parallel-looking lines (tilted +/- laser_tilt_deg from the image vertical, laser_spacing_mm
// apart at the working distance). Frame of the rig centre: x towards the right camera, y
// down, z forward. The rig pose reported for a frame is the left camera's (world_from_left).
//
// Images (pixel convention in image.h), composited per pixel from:
//   background  the object lit from the rig: object_ambient + object_diffuse * cos(incidence)
//               where a pixel's ray hits the mesh, empty_level elsewhere;
//   laser       for every laser plane, the curve where it meets the surface, kept where the
//               emitter lights it (first hit from the emitter, front side) and the camera sees
//               it (front-facing, unoccluded); drawn as stripe_peak * exp(-d^2 / 2 sigma^2) of
//               the distance d from the pixel centre to the projected curve (a polyline
//               through exact projections of surface points less than ~0.5 px apart), the
//               maximum over overlapping stripes, added to the background;
//   markers     discs at marker_level blended by their anti-aliased coverage (16 x 16
//               subsamples on edge pixels) over background and laser, so a laser crossing a
//               marker leaves it uniformly bright. The outline is the exact perspective
//               ellipse on the undistorted normalized plane, mapped through the distortion's
//               local affine approximation at its centre (FrameGroundTruth's ellipse_center is
//               the centre of exactly this ellipse). Partly occluded markers are drawn where
//               visible but are not reported in the ground truth;
//   noise       Gaussian with sigma noise_sigma (DN) from a PRNG seeded by (seed, frame,
//               camera), then rounded and clamped to 0..255.
// Rendering is deterministic: the same configuration and frame give the same bytes.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/image.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/scene.h"

namespace fe::scanner {

struct RigOptions {
  double baseline_mm = 200.0;
  double working_distance_mm = 300.0;
  // Focal length in pixels = focal_scale * image width (1.25: ~44 degrees horizontal FOV).
  double focal_scale = 1.25;
  Distortion left_distortion{-0.08, 0.12, 0.0005, -0.0003, 0.0};
  Distortion right_distortion{-0.07, 0.10, -0.0004, 0.0002, 0.0};
  double laser_tilt_deg = 30.0;
  double laser_spacing_mm = 20.0;
  // Full opening angle of each laser fan.
  double laser_fan_deg = 70.0;
};

enum class TrajectoryKind : std::uint8_t {
  // Smooth orbit of the rig centre around the scene's look-at point: azimuth advances one
  // turn every orbit_period_s, elevation oscillates around elevation_deg, and the look-at
  // point wanders over the part; the rig always faces the look-at point from
  // working_distance_mm.
  Orbit = 0,
  // A closed sweep over a long object (the Strip preset): the point under the rig runs once
  // every loop_period_s around a racetrack centred on the look-at point, two straight rows of
  // loop_length_mm along x at y = -loop_radius_mm (towards +x) and +loop_radius_mm (back)
  // joined by half circles, from the start of the first row; frames beyond one period go
  // round again (back over the start: the loop closes). The rig looks down -z from
  // working_distance_mm above the look-at point, its x axis along +x, tilted about x by
  // elevation_amplitude_deg sin(2 pi t / elevation_period_s). Each frame sees only the
  // markers near the rig, so the map grows as the sweep goes and the start is seen again
  // only when the loop closes.
  Loop = 1,
};

struct TrajectoryOptions {
  TrajectoryKind kind = TrajectoryKind::Orbit;
  double orbit_period_s = 20.0;
  double elevation_deg = 50.0;
  double elevation_amplitude_deg = 12.0;
  double elevation_period_s = 7.0;
  double wander_mm = 25.0;
  double loop_period_s = 30.0;
  double loop_length_mm = 600.0;
  double loop_radius_mm = 100.0;
};

struct SimulatorConfig {
  ScenePreset scene = ScenePreset::TestPart;
  // When non-empty, the mesh is read from this PLY file instead of the preset.
  std::string ply_path;
  int width = 1600;
  int height = 1200;
  int laser_planes = 7;
  std::uint64_t frames = 600;
  double fps = 120.0;
  std::uint64_t seed = 1;
  double noise_sigma = 2.0;
  RigOptions rig;
  TrajectoryOptions trajectory;
  MarkerOptions markers;
  double stripe_sigma_px = 1.2;
  double stripe_peak = 200.0;
  double marker_level = 250.0;
  double object_ambient = 8.0;
  double object_diffuse = 32.0;
  double empty_level = 2.0;
  // Ground-truth laser points: spacing along the stripe in the left image, at least
  // laser_truth_margin_px from either end of the visible run (and from the image border) in
  // both images, on a locally straight stripe (the stripe within 4 sigma along it, either
  // side, stays within laser_truth_max_bend_px of the tangent line: no corners or tight
  // bends, where a centre across the stripe is ill-defined), at most laser_truth_per_plane
  // per plane and frame.
  double laser_truth_spacing_px = 8.0;
  double laser_truth_margin_px = 4.0;
  double laser_truth_max_bend_px = 0.25;
  std::uint32_t laser_truth_per_plane = 256;
};

// What render() draws (all on by default). Tests switch parts off to isolate them.
struct RenderOptions {
  bool background = true;
  bool laser = true;
  bool markers = true;
  bool noise = true;
  // Laser planes drawn; empty = all. Ground truth lists only drawn planes' points.
  std::vector<std::uint32_t> planes;
};

struct StereoFrame {
  GrayImage left;
  GrayImage right;
  FrameGroundTruth truth;
};

class Simulator {
 public:
  // Builds the scene (mesh, BVH, markers), the rig calibration and the trajectory.
  // InvalidArgument for out-of-range settings (size < 16 px, no laser plane, fps <= 0, ...);
  // load_ply()'s errors for a PLY scene.
  static Result<Simulator> create(SimulatorConfig config);

  const SimulatorConfig& config() const noexcept { return config_; }
  // The calibration of the simulated rig (exact: the images are rendered with it).
  const StereoCalibration& calibration() const noexcept { return calibration_; }
  const TriangleMesh& mesh() const noexcept { return mesh_; }
  const Bvh& bvh() const noexcept { return bvh_; }
  const std::vector<Marker>& markers() const noexcept { return markers_; }

  // Rig pose (world_from_left) at `frame` (frame / fps seconds into the trajectory; frames
  // beyond config().frames continue the trajectory).
  RigidTransform rig_pose(std::uint64_t frame) const noexcept;
  // Renders `frame` into `out` (images resized as needed).
  Status render(std::uint64_t frame, StereoFrame& out, const RenderOptions& options = {}) const;
  // Upper bound of encode_ground_truth(out.truth).size() for any frame.
  std::size_t max_ground_truth_bytes() const noexcept;

 private:
  Simulator() = default;
  // rig_pose() of the Loop trajectory at `time` seconds.
  RigidTransform loop_pose(double time) const noexcept;

  SimulatorConfig config_;
  TriangleMesh mesh_;
  Bvh bvh_;
  std::vector<Marker> markers_;
  StereoCalibration calibration_;
  // A laser fan in the rig centre frame: rays from the emitter (the origin) along
  // cos(a) * central + sin(a) * along for |a| <= laser_fan_deg / 2.
  struct LaserFan {
    Vec3 central;
    Vec3 along;
  };

  // Left camera frame -> rig centre frame.
  RigidTransform center_from_left_;
  std::vector<LaserFan> fans_;
  Vec3 look_at_;
};

}  // namespace fe::scanner
