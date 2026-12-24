// Marker-based tracking (design §2.4 S-5): the pose of every frame against an incrementally
// built map of the retro-reflective markers, used by scan.tracking.
//
// World frame: the left camera frame of the first frame with at least
// TrackingOptions::min_bootstrap_markers markers (its pose is the identity, status Ok). Its
// markers seed the map. A reset (MarkerTracker::reset()) empties the map and starts a new world
// epoch; the next such frame defines the new world.
//
// Per frame (Markers3D in the left camera frame):
//   1. Fewer than min_markers markers, or more than kMaxFrameMarkers: Lost.
//   2. Fast path, when the previous frame had a pose and at most max_prediction_gap frames
//      passed since it: predict each marker in the world with that pose, take the map marker
//      within match_gate_mm (none when two are, or when two frame markers claim the same one),
//      fit (Kabsch), then match again with the fitted pose and refine (below). Status Ok.
//      There is no ambiguity check here: with a regular layout of spacing s, motion of more
//      than about s/2 between predicted and true positions can snap to the neighbouring
//      markers. The prediction assumes motion well below the marker spacing.
//   3. Otherwise, or when the fast path fails: relocalization. Each frame marker gets a
//      signature, its distances to its signature_neighbours nearest frame markers; map markers
//      whose own distances to the other map markers (within signature_radius_mm) reproduce at
//      least two of them within signature_tolerance_mm are its candidates (the max_candidates
//      with the most such distances; a frame marker with more than max_candidates equally good
//      candidates is not used, since any cut could keep only wrong ones). Every triangle of
//      the base_markers frame markers with the fewest candidates (sides >=
//      min_triangle_side_mm) and every assignment of candidates that reproduces its three sides
//      gives a hypothesis (Kabsch on 3 points, at most max_hypotheses), scored by the frame
//      markers it brings within 2 x inlier_mm of exactly one map marker. The enumeration order
//      is fixed (a deterministic RANSAC: no random sampling). Two hypotheses are the same pose
//      when they send at least three frame markers to the same map markers and move no frame
//      marker more than match_gate_mm apart (noise makes their 3-point fits differ; the second
//      condition separates poses that share only collinear correspondences, e.g. a flip about
//      a line of markers). The best is refined; it is rejected as
//      ambiguous when a different pose scores more than ambiguity_ratio of it (a symmetric
//      layout gives several equally good poses: Lost, never a guess). Status Relocalized.
//   Refinement: Kabsch with Huber weights (huber_mm) on the matches within inlier_mm,
//   repeated; the frame is Lost when fewer than min_markers inliers remain or their RMS
//   distance exceeds max_residual_mm. Exception, for a relocalized pose only (fixed rules, no
//   option): a residual above max_residual_mm and at most 2 x max_residual_mm is accepted
//   when the pose has at least 2 x min_markers inliers and the best distinct other hypothesis
//   scores at most half of it (stricter than ambiguity_ratio). The frame is Relocalized (path
//   RelocalizedPoseOnly) with its pose, residual, inliers and marker IDs, but the map is not
//   updated from it (step 4 is skipped: no observation, no candidate, no keyframe). This is
//   the loop closure of a drifted map: old and new map markers disagree by the drift, so a
//   correct pose fits them only to about 0.2 mm. Measured on the loop over the Strip scene at
//   0.2 px of noise (synthetic and rendered): 12 to 19 inliers, the next hypothesis at most
//   0.4 of the best, residual 0.150 to 0.203 mm, every pose within the drift of the truth.
//   Adding such a frame's markers to the map would spread the disagreement into it.
//   4. Map growth (posed frames only): a matched map marker moves to the weighted mean of its
//      observations (weight: the Huber weight of the fit). An unmatched marker farther than
//      match_gate_mm from every map marker becomes a candidate, or adds an observation to the
//      candidate within consistency_mm. Frame markers within match_gate_mm of another marker of
//      the same frame never start a candidate (a duplicate or a ghost would block the spot). A
//      marker is observed only from a frame newer than its last observation (a repeated frame
//      adds nothing). A candidate with min_observations observations joins
//      the map (is confirmed). Until min_markers markers are confirmed, poses are fitted to the
//      candidates too (the frame after the world frame has nothing else).
//   5. Keyframes: a posed frame is kept as a keyframe when the set of map markers it sees has
//      a Jaccard overlap below keyframe_overlap with that of the last keyframe; its
//      observations (marker ID and both 2D ellipses) are recorded for bundle adjustment.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/payloads.h"

namespace fe::scanner {

// Frames with more markers are Lost (bounds the relocalization's n x n distance table).
inline constexpr std::size_t kMaxFrameMarkers = 1024;

struct TrackingOptions {
  // Common markers a pose needs (>= 3).
  std::size_t min_markers = 4;
  // Markers the frame that defines the world needs (>= min_markers).
  std::size_t min_bootstrap_markers = 6;
  // Frames since the previous posed frame the fast path still predicts from.
  std::uint64_t max_prediction_gap = 3;
  // Fast path: nearest-neighbour gate around the predicted position. Keep it below half the
  // minimum marker spacing.
  double match_gate_mm = 6.0;
  // A match counts as an inlier of a fitted pose within this distance.
  double inlier_mm = 0.5;
  // Huber threshold of the refinement and map weights.
  double huber_mm = 0.01;
  // RMS distance of the inliers above which a pose is rejected (a relocalized pose up to twice
  // this is kept for the pose only; see the file comment).
  double max_residual_mm = 0.15;
  // Relocalization.
  double signature_radius_mm = 400.0;
  double signature_tolerance_mm = 0.5;
  // Distances of a frame marker's signature: to its nearest frame markers, at most this many.
  std::size_t signature_neighbours = 8;
  // Frame markers whose triangles are tried (those with the fewest candidates first).
  std::size_t base_markers = 12;
  double min_triangle_side_mm = 10.0;
  std::size_t max_candidates = 8;
  std::size_t max_hypotheses = 4000;
  double ambiguity_ratio = 0.6;
  // Map growth.
  double consistency_mm = 0.5;
  std::uint32_t min_observations = 2;
  // Keyframes: Jaccard overlap of the seen marker sets below which a new keyframe starts.
  double keyframe_overlap = 0.7;
};

// InvalidArgument for out-of-range options.
Status validate_tracking_options(const TrackingOptions& options);

// A map marker (or a candidate that has not been confirmed yet).
struct MapMarker {
  // Stable within a world epoch; assigned in creation order from 0.
  std::uint32_t id = 0;
  // World frame (mm): the weighted mean of the observations.
  Vec3 position;
  double weight = 0;
  std::uint32_t observations = 0;
  bool confirmed = false;
  std::uint64_t first_frame = 0;
  std::uint64_t last_frame = 0;
};

// A marker of a keyframe: the map marker it matched and its reconstruction (3D centre in the
// camera frame and both 2D ellipses).
struct MarkerObservation {
  std::uint32_t marker_id = 0;
  Marker3D marker;
};

struct Keyframe {
  std::uint64_t frame = 0;
  RigidTransform world_from_camera;
  std::vector<MarkerObservation> observations;
};

// How the last frame was handled (diagnostics).
enum class TrackingPath : std::uint8_t {
  TooFewMarkers = 0,
  Bootstrap = 1,
  FastPath = 2,
  Relocalized = 3,
  // Relocalization found no hypothesis, too few inliers or a residual too high.
  RelocalizationFailed = 4,
  // Relocalization found two distinct poses that both explain the frame.
  Ambiguous = 5,
  // More than kMaxFrameMarkers markers.
  TooManyMarkers = 6,
  // Relocalized with a residual above max_residual_mm: the pose is reported, the map is not
  // updated (see the file comment).
  RelocalizedPoseOnly = 7,
};

struct TrackingStats {
  TrackingPath path = TrackingPath::TooFewMarkers;
  // The fast path was tried and failed (relocalization followed).
  bool fast_path_failed = false;
  std::size_t hypotheses = 0;
  // Inliers of the best and of the best distinct other relocalization hypothesis.
  std::size_t best_score = 0;
  std::size_t second_score = 0;
};

class MarkerTracker {
 public:
  explicit MarkerTracker(TrackingOptions options = {});

  const TrackingOptions& options() const noexcept { return options_; }

  // Tracks one frame: fills `pose` (status, pose, residual, inliers, keyframe, one marker ID
  // per marker of `markers`) and updates the map. pose.frame = markers.frame.
  void track(const Markers3D& markers, FramePose& pose, TrackingStats* stats = nullptr);

  // Empties the map, the candidates and the keyframes, forgets the previous pose and starts a
  // new world epoch.
  void reset();

  // Replaces the state with an exported one (a checkpoint restore): the map, the candidates
  // and the keyframes of `epoch`; the previous pose is forgotten (the next frame
  // relocalizes). InvalidArgument when marker IDs are not 0, 1, 2, ... in order or a keyframe
  // names an unknown marker.
  Status restore(std::uint32_t epoch, std::vector<MapMarker> markers,
                 std::vector<Keyframe> keyframes);

  std::uint32_t world_epoch() const noexcept { return epoch_; }
  // Every map marker and candidate, in ID order.
  const std::vector<MapMarker>& markers() const noexcept { return markers_; }
  std::size_t confirmed_count() const noexcept { return confirmed_; }
  const std::vector<Keyframe>& keyframes() const noexcept { return keyframes_; }

 private:
  struct Match {
    std::size_t observed = 0;
    std::size_t marker = 0;
  };
  struct Fit {
    RigidTransform world_from_camera;
    std::vector<Match> inliers;
    std::vector<double> weights;
    double rms = 0;
  };
  struct Nearest {
    // Index into markers_, or npos when none is within the radius.
    std::size_t index = static_cast<std::size_t>(-1);
    double distance = 0;
    // Markers within the radius.
    std::size_t count = 0;
  };

  bool use_candidates() const noexcept { return confirmed_ < options_.min_markers; }
  bool is_target(const MapMarker& m) const noexcept { return m.confirmed || use_candidates(); }
  void rebuild_grid();
  // The nearest marker to `p` within `radius` (<= match_gate_mm): a target marker, or any
  // marker when `targets_only` is false.
  Nearest nearest(Vec3 p, double radius, bool targets_only) const;
  bool fast_path(const std::vector<Vec3>& points, Fit& fit);
  // Relocalization (see the file comment); the helpers are in tracking.cpp.
  struct Hypothesis;
  struct Triangle;
  bool relocalize(const std::vector<Vec3>& points, Fit& fit, TrackingStats& stats);
  // Fills the candidate map markers of every frame marker; returns how many frame markers
  // were skipped as non-distinctive.
  std::size_t find_candidates(const std::vector<Vec3>& points, const std::vector<double>& dist,
                              std::vector<std::vector<std::size_t>>& candidates) const;
  void score_hypothesis(const std::vector<Vec3>& points, Hypothesis& h) const;
  void triangle_hypotheses(const std::vector<Vec3>& points, const Triangle& frame,
                           const std::vector<std::vector<std::size_t>>& candidates,
                           std::vector<Hypothesis>& distinct, TrackingStats& stats) const;
  bool choose_hypothesis(const std::vector<Vec3>& points, const std::vector<Hypothesis>& distinct,
                         Fit& fit, TrackingStats& stats) const;
  // A relocalized fit over the residual gate that is still kept for the pose only.
  bool pose_only_acceptable(const Fit& fit, const TrackingStats& stats) const;
  // The map marker ID of every inlier, without updating the map.
  void set_marker_ids(const Fit& fit, FramePose& pose) const;
  bool same_pose(const std::vector<Vec3>& points, const Hypothesis& h1, const Hypothesis& h2) const;
  void add_distinct(const std::vector<Vec3>& points, const Hypothesis& h,
                    std::vector<Hypothesis>& distinct) const;
  // Per frame marker: another usable frame marker is within match_gate_mm.
  std::vector<bool> crowded(const std::vector<Vec3>& points) const;
  // Matches every point within `gate` of a target marker under `world_from_camera`, one to
  // one.
  std::vector<Match> match_all(const std::vector<Vec3>& points,
                               const RigidTransform& world_from_camera, double gate) const;
  // Refines from an initial pose into `fit`; false when it does not converge (too few matches
  // or a degenerate fit). The residual is not gated here: fit.rms is the inliers' RMS.
  bool refine(const std::vector<Vec3>& points, RigidTransform initial, Fit& fit) const;
  void build_signatures();
  void update_map(const Markers3D& markers, const std::vector<Vec3>& points, const Fit& fit,
                  FramePose& pose);
  void bootstrap(const Markers3D& markers, FramePose& pose);

  TrackingOptions options_;
  std::uint32_t epoch_ = 0;
  std::vector<MapMarker> markers_;
  std::size_t confirmed_ = 0;
  std::vector<Keyframe> keyframes_;
  std::vector<std::uint32_t> keyframe_ids_;
  bool has_previous_ = false;
  RigidTransform previous_;
  std::uint64_t previous_frame_ = 0;
  // Spatial hash of markers_ (cell size match_gate_mm), rebuilt when positions changed.
  std::unordered_map<std::uint64_t, std::vector<std::size_t>> grid_;
  bool grid_dirty_ = true;
  // Relocalization signatures of the target markers: sorted distances to their neighbours,
  // rebuilt when the target set changed.
  std::vector<std::vector<double>> signatures_;
  std::vector<std::size_t> signature_markers_;
  bool signatures_valid_ = false;
  std::size_t signature_size_ = 0;
  std::size_t signature_confirmed_ = 0;
};

// The tracker state exported at the Finalize freeze (design §2.3) and written to checkpoints:
//   marker_map  "FEMM" u32 version (1), u32 world epoch, u32 count, markers (u32 id, f64 x y z,
//               f64 weight, u32 observations, u32 flags (bit 0 confirmed), u64 first frame,
//               u64 last frame), in ID order
//   marker_obs  "FEMO" u32 version (1), u32 world epoch, u32 keyframe count, keyframes (u64
//               frame, transform world_from_camera (9 f64 rotation row-major, 3 f64
//               translation), u32 count, marker IDs (u32), u32 byte count + a markers3d
//               encoding of the observations: 3D centres in the camera frame and both 2D
//               ellipses)
// Decoders reject another magic, a newer version, truncated input, trailing bytes, unknown
// flags, IDs out of order and an ID count other than the observation count.
inline constexpr std::string_view kMarkerMapDataType = "scan.marker_map";
inline constexpr std::string_view kMarkerObsDataType = "scan.marker_obs";
inline constexpr std::uint32_t kMarkerMapFormatVersion = 1;
inline constexpr std::uint32_t kMarkerObsFormatVersion = 1;

struct MarkerMapExport {
  std::uint32_t world_epoch = 0;
  std::vector<MapMarker> markers;
};

struct MarkerObsExport {
  std::uint32_t world_epoch = 0;
  std::vector<Keyframe> keyframes;
};

std::vector<std::uint8_t> encode_marker_map(const MarkerMapExport& map);
Result<MarkerMapExport> decode_marker_map(const std::uint8_t* data, std::size_t size);
std::vector<std::uint8_t> encode_marker_obs(const MarkerObsExport& obs);
Result<MarkerObsExport> decode_marker_obs(const std::uint8_t* data, std::size_t size);

}  // namespace fe::scanner
