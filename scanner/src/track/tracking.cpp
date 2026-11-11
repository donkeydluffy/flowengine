#include "flowengine_scanner/tracking.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <limits>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/payloads.h"

namespace fe::scanner {
namespace {

constexpr std::size_t kNone = static_cast<std::size_t>(-1);
// Coordinates beyond this (mm) are treated as invalid input (keeps the grid cells in range).
constexpr double kMaxCoordinate = 1e7;
// Grid cell index bits per axis.
constexpr unsigned kCellBits = 21;
constexpr std::int64_t kCellOffset = std::int64_t{1} << (kCellBits - 1);
constexpr std::uint64_t kCellMask = (std::uint64_t{1} << kCellBits) - 1;
// Cells per axis searched around a point's cell.
constexpr std::int64_t kSide = 3;
// Refinement: iterations with the wide gate, then with inlier_mm.
constexpr int kRefineIterations = 4;
constexpr double kWideGateFactor = 4.0;
constexpr double kScoreGateFactor = 2.0;

bool usable(Vec3 p) {
  return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z) &&
         std::abs(p.x) < kMaxCoordinate && std::abs(p.y) < kMaxCoordinate &&
         std::abs(p.z) < kMaxCoordinate;
}

std::int64_t cell_of(double v, double cell) {
  return static_cast<std::int64_t>(std::floor(v / cell));
}

std::uint64_t cell_key(std::int64_t x, std::int64_t y, std::int64_t z) {
  const auto pack = [](std::int64_t v) {
    return static_cast<std::uint64_t>(v + kCellOffset) & kCellMask;
  };
  return (pack(x) << (2 * kCellBits)) | (pack(y) << kCellBits) | pack(z);
}

double huber_weight(double residual, double threshold) {
  return residual <= threshold ? 1.0 : threshold / residual;
}

bool finite_option(double v) {
  return std::isfinite(v) && v > 0;
}

// lo <= v <= hi (false for NaN).
bool within(double v, double lo, double hi) {
  return v >= lo && v <= hi;
}

// Hypotheses sharing this many assignments are the same pose.
constexpr std::size_t kSamePose = 3;
// A relocalized pose whose residual exceeds max_residual_mm is kept for the pose only (no map
// update) when the residual is at most this many times max_residual_mm, it has at least this
// many times min_markers inliers, and the best distinct other hypothesis scores at most this
// fraction of it (see tracking.h). Measured at loop closure: residual up to 0.203 mm, at least
// 12 inliers, the other hypothesis at most 0.4 of the best.
constexpr double kPoseOnlyResidualFactor = 2.0;
constexpr std::size_t kPoseOnlyInlierFactor = 2;
constexpr double kPoseOnlyAmbiguityRatio = 0.5;

// Distances between every two frame markers (row-major n x n; NaN when one is unusable).
std::vector<double> pairwise_distances(const std::vector<Vec3>& points) {
  const std::size_t n = points.size();
  std::vector<double> dist(n * n, std::numeric_limits<double>::quiet_NaN());
  for (std::size_t i = 0; i < n; ++i) {
    for (std::size_t j = i + 1; j < n; ++j) {
      if (usable(points[i]) && usable(points[j])) {
        dist[(i * n) + j] = dist[(j * n) + i] = norm(points[i] - points[j]);
      }
    }
  }
  return dist;
}

// Keeps the distances within the signature radius (NaN, e.g. the diagonal of
// pairwise_distances, never is), ascending, at most signature_neighbours of them.
void keep_nearest(std::vector<double>& distances, const TrackingOptions& o) {
  distances.erase(std::remove_if(distances.begin(), distances.end(),
                                 [&](double d) { return !(d <= o.signature_radius_mm); }),
                  distances.end());
  std::sort(distances.begin(), distances.end());
  distances.resize(std::min(distances.size(), o.signature_neighbours));
}

// (count, signature index) of the signatures containing at least two of `distances` (within
// tol), most votes first, then by index.
void signature_votes(const std::vector<std::vector<double>>& signatures,
                     const std::vector<double>& distances, double tol,
                     std::vector<std::pair<std::size_t, std::size_t>>& votes) {
  votes.clear();
  for (std::size_t s = 0; s < signatures.size(); ++s) {
    const std::vector<double>& signature = signatures[s];
    std::size_t count = 0;
    for (const double d : distances) {
      const auto it = std::lower_bound(signature.begin(), signature.end(), d - tol);
      count += it != signature.end() && *it <= d + tol ? 1 : 0;
    }
    if (count >= 2) {
      votes.emplace_back(count, s);
    }
  }
  std::sort(votes.begin(), votes.end(), [](const auto& a, const auto& b) {
    return a.first != b.first ? a.first > b.first : a.second < b.second;
  });
}

// Base markers of the triangles: the (at most k) frame markers with the fewest, but some,
// candidates, in frame order.
std::vector<std::size_t> base_markers(const std::vector<std::vector<std::size_t>>& candidates,
                                      std::size_t k) {
  std::vector<std::size_t> base;
  for (std::size_t i = 0; i < candidates.size(); ++i) {
    if (!candidates[i].empty()) {
      base.push_back(i);
    }
  }
  std::stable_sort(base.begin(), base.end(), [&](std::size_t a, std::size_t b) {
    return candidates[a].size() < candidates[b].size();
  });
  base.resize(std::min(base.size(), k));
  std::sort(base.begin(), base.end());
  return base;
}

}  // namespace

Status validate_tracking_options(const TrackingOptions& o) {
  if (o.min_markers < 3) {
    return invalid_argument_error("tracking: min_markers must be at least 3");
  }
  if (o.min_bootstrap_markers < o.min_markers) {
    return invalid_argument_error("tracking: min_bootstrap_markers must be >= min_markers");
  }
  if (!finite_option(o.match_gate_mm) || !finite_option(o.inlier_mm) ||
      !finite_option(o.huber_mm) || !finite_option(o.max_residual_mm) ||
      !finite_option(o.signature_radius_mm) || !finite_option(o.signature_tolerance_mm) ||
      !finite_option(o.min_triangle_side_mm) || !finite_option(o.consistency_mm)) {
    return invalid_argument_error("tracking: distances and thresholds must be finite and > 0");
  }
  if (kWideGateFactor * o.inlier_mm > o.match_gate_mm || o.consistency_mm > o.match_gate_mm) {
    return invalid_argument_error(
        "tracking: 4 x inlier_mm and consistency_mm must not exceed match_gate_mm");
  }
  if (!within(o.ambiguity_ratio, 0, 1) || o.ambiguity_ratio == 0 ||
      !within(o.keyframe_overlap, 0, 1)) {
    return invalid_argument_error(
        "tracking: ambiguity_ratio must be in (0, 1], keyframe_overlap in [0, 1]");
  }
  if (o.min_observations < 1 || o.signature_neighbours < 2 || o.base_markers < 3 ||
      o.max_candidates < 1 || o.max_hypotheses < 1) {
    return invalid_argument_error(
        "tracking: min_observations, signature_neighbours, base_markers, max_candidates and "
        "max_hypotheses are too small");
  }
  return {};
}

MarkerTracker::MarkerTracker(TrackingOptions options) : options_(options) {}

void MarkerTracker::reset() {
  markers_.clear();
  confirmed_ = 0;
  keyframes_.clear();
  keyframe_ids_.clear();
  has_previous_ = false;
  grid_.clear();
  grid_dirty_ = true;
  signatures_.clear();
  signature_markers_.clear();
  signatures_valid_ = false;
  ++epoch_;
}

void MarkerTracker::rebuild_grid() {
  grid_.clear();
  const double cell = options_.match_gate_mm;
  for (std::size_t i = 0; i < markers_.size(); ++i) {
    const Vec3 p = markers_[i].position;
    grid_[cell_key(cell_of(p.x, cell), cell_of(p.y, cell), cell_of(p.z, cell))].push_back(i);
  }
  grid_dirty_ = false;
}

MarkerTracker::Nearest MarkerTracker::nearest(Vec3 p, double radius, bool targets_only) const {
  Nearest result;
  if (!usable(p)) {
    return result;
  }
  const double cell = options_.match_gate_mm;
  const std::int64_t cx = cell_of(p.x, cell);
  const std::int64_t cy = cell_of(p.y, cell);
  const std::int64_t cz = cell_of(p.z, cell);
  double best = std::numeric_limits<double>::infinity();
  // The 3 x 3 x 3 cells around p's cell: the radius is at most one cell.
  for (std::int64_t k = 0; k < kSide * kSide * kSide; ++k) {
    const auto it = grid_.find(cell_key(cx + (k / (kSide * kSide)) - 1,
                                        cy + ((k / kSide) % kSide) - 1, cz + (k % kSide) - 1));
    if (it == grid_.end()) {
      continue;
    }
    for (const std::size_t i : it->second) {
      const double d = norm(markers_[i].position - p);
      if (d > radius || (targets_only && !is_target(markers_[i]))) {
        continue;
      }
      ++result.count;
      if (d < best) {
        best = d;
        result.index = i;
      }
    }
  }
  result.distance = best;
  return result;
}

std::vector<MarkerTracker::Match> MarkerTracker::match_all(const std::vector<Vec3>& points,
                                                           const RigidTransform& world_from_camera,
                                                           double gate) const {
  std::vector<Match> matches;
  std::vector<std::size_t> claims(markers_.size(), 0);
  for (std::size_t i = 0; i < points.size(); ++i) {
    const Nearest n = nearest(world_from_camera.apply(points[i]), gate, true);
    if (n.count == 1) {
      matches.push_back({i, n.index});
      ++claims[n.index];
    }
  }
  // One to one: a map marker claimed by two frame markers matches neither.
  matches.erase(std::remove_if(matches.begin(), matches.end(),
                               [&](const Match& m) { return claims[m.marker] > 1; }),
                matches.end());
  return matches;
}

bool MarkerTracker::refine(const std::vector<Vec3>& points, RigidTransform initial,
                           Fit& fit) const {
  RigidTransform t = initial;
  std::vector<Vec3> source;
  std::vector<Vec3> target;
  std::vector<double> weights;
  for (int iteration = 0; iteration < kRefineIterations; ++iteration) {
    const double gate = iteration == 0 ? kWideGateFactor * options_.inlier_mm : options_.inlier_mm;
    const std::vector<Match> matches = match_all(points, t, gate);
    if (matches.size() < options_.min_markers) {
      return false;
    }
    source.clear();
    target.clear();
    weights.clear();
    for (const Match& m : matches) {
      source.push_back(points[m.observed]);
      target.push_back(markers_[m.marker].position);
      const double r = norm(t.apply(points[m.observed]) - markers_[m.marker].position);
      weights.push_back(huber_weight(r, options_.huber_mm));
    }
    Result<RigidTransform> fitted = kabsch(source, target, weights);
    if (!fitted.ok()) {
      return false;
    }
    t = *fitted;
  }
  std::vector<Match> inliers = match_all(points, t, options_.inlier_mm);
  if (inliers.size() < options_.min_markers) {
    return false;
  }
  double sum = 0;
  weights.clear();
  for (const Match& m : inliers) {
    const double r = norm(t.apply(points[m.observed]) - markers_[m.marker].position);
    sum += r * r;
    weights.push_back(huber_weight(r, options_.huber_mm));
  }
  fit.world_from_camera = t;
  fit.inliers = std::move(inliers);
  fit.weights = std::move(weights);
  fit.rms = std::sqrt(sum / static_cast<double>(fit.inliers.size()));
  return true;
}

bool MarkerTracker::fast_path(const std::vector<Vec3>& points, Fit& fit) {
  const std::vector<Match> matches = match_all(points, previous_, options_.match_gate_mm);
  if (matches.size() < options_.min_markers) {
    return false;
  }
  std::vector<Vec3> source;
  std::vector<Vec3> target;
  for (const Match& m : matches) {
    source.push_back(points[m.observed]);
    target.push_back(markers_[m.marker].position);
  }
  Result<RigidTransform> initial = kabsch(source, target);
  return initial.ok() && refine(points, *initial, fit) && fit.rms <= options_.max_residual_mm;
}

void MarkerTracker::build_signatures() {
  if (signatures_valid_ && signature_size_ == markers_.size() &&
      signature_confirmed_ == confirmed_) {
    return;
  }
  signature_markers_.clear();
  for (std::size_t i = 0; i < markers_.size(); ++i) {
    if (is_target(markers_[i])) {
      signature_markers_.push_back(i);
    }
  }
  signatures_.assign(signature_markers_.size(), {});
  for (std::size_t a = 0; a < signature_markers_.size(); ++a) {
    const Vec3 pa = markers_[signature_markers_[a]].position;
    std::vector<double>& s = signatures_[a];
    for (std::size_t b = 0; b < signature_markers_.size(); ++b) {
      const double d = norm(markers_[signature_markers_[b]].position - pa);
      if (b != a && d <= options_.signature_radius_mm) {
        s.push_back(d);
      }
    }
    std::sort(s.begin(), s.end());
  }
  signatures_valid_ = true;
  signature_size_ = markers_.size();
  signature_confirmed_ = confirmed_;
}

// A hypothesis: a pose, the target marker each frame marker lands on (kNone: none within the
// score gate) and how many land.
struct MarkerTracker::Hypothesis {
  RigidTransform pose;
  std::vector<std::size_t> assignment;
  std::size_t score = 0;
};

// Three frame markers (indices into the frame) and their distances.
struct MarkerTracker::Triangle {
  std::array<std::size_t, 3> markers{};
  double ab = 0;
  double ac = 0;
  double bc = 0;
};

// Two hypotheses that assign at least kSamePose frame markers to the same map markers are the
// same pose (three correspondences fix a rigid pose; noise makes their 3-point fits differ)
// unless the shared correspondences are collinear: a rotation about that line keeps them and
// moves the other frame markers, so the poses must also agree on every frame marker.
bool MarkerTracker::same_pose(const std::vector<Vec3>& points, const Hypothesis& h1,
                              const Hypothesis& h2) const {
  std::size_t shared = 0;
  for (std::size_t i = 0; i < h1.assignment.size(); ++i) {
    shared += h1.assignment[i] != kNone && h1.assignment[i] == h2.assignment[i] ? 1 : 0;
  }
  if (shared < kSamePose) {
    return false;
  }
  return std::all_of(points.begin(), points.end(), [&](Vec3 p) {
    return !usable(p) || norm(h1.pose.apply(p) - h2.pose.apply(p)) <= options_.match_gate_mm;
  });
}

// Of two hypotheses with the same pose, the higher score is kept.
void MarkerTracker::add_distinct(const std::vector<Vec3>& points, const Hypothesis& h,
                                 std::vector<Hypothesis>& distinct) const {
  for (Hypothesis& d : distinct) {
    if (same_pose(points, d, h)) {
      if (h.score > d.score) {
        d = h;
      }
      return;
    }
  }
  distinct.push_back(h);
}

std::size_t MarkerTracker::find_candidates(
    const std::vector<Vec3>& points, const std::vector<double>& dist,
    std::vector<std::vector<std::size_t>>& candidates) const {
  const std::size_t n = points.size();
  candidates.assign(n, {});
  std::vector<double> neighbours;
  std::vector<std::pair<std::size_t, std::size_t>> votes;
  std::size_t non_distinctive = 0;
  for (std::size_t i = 0; i < n; ++i) {
    const auto row = dist.begin() + static_cast<std::ptrdiff_t>(i * n);
    neighbours.assign(row, row + static_cast<std::ptrdiff_t>(n));
    keep_nearest(neighbours, options_);
    if (neighbours.size() < 2) {
      continue;
    }
    signature_votes(signatures_, neighbours, options_.signature_tolerance_mm, votes);
    if (votes.size() > options_.max_candidates &&
        votes[options_.max_candidates].first == votes[0].first) {
      // More equally good candidates than are kept: cutting them at an arbitrary place could
      // leave only a wrong one, so the marker is not used (a repetitive layout).
      ++non_distinctive;
      continue;
    }
    votes.resize(std::min(votes.size(), options_.max_candidates));
    for (const auto& vote : votes) {
      candidates[i].push_back(signature_markers_[vote.second]);
    }
  }
  return non_distinctive;
}

void MarkerTracker::score_hypothesis(const std::vector<Vec3>& points, Hypothesis& h) const {
  h.assignment.assign(points.size(), kNone);
  h.score = 0;
  for (std::size_t i = 0; i < points.size(); ++i) {
    const Nearest near =
        nearest(h.pose.apply(points[i]), kScoreGateFactor * options_.inlier_mm, true);
    if (near.count == 1) {
      h.assignment[i] = near.index;
      ++h.score;
    }
  }
}

void MarkerTracker::triangle_hypotheses(const std::vector<Vec3>& points, const Triangle& frame,
                                        const std::vector<std::vector<std::size_t>>& candidates,
                                        std::vector<Hypothesis>& distinct,
                                        TrackingStats& stats) const {
  const double tol = options_.signature_tolerance_mm;
  const auto [a, b, c] = frame.markers;
  const auto off = [&](std::size_t m1, std::size_t m2, double side) {
    return std::abs(norm(markers_[m1].position - markers_[m2].position) - side) > tol;
  };
  Hypothesis h;
  for (const std::size_t ma : candidates[a]) {
    for (const std::size_t mb : candidates[b]) {
      if (mb == ma || off(ma, mb, frame.ab)) {
        continue;
      }
      for (const std::size_t mc : candidates[c]) {
        if (stats.hypotheses >= options_.max_hypotheses) {
          return;
        }
        if (mc == ma || mc == mb || off(ma, mc, frame.ac) || off(mb, mc, frame.bc)) {
          continue;
        }
        ++stats.hypotheses;
        Result<RigidTransform> t =
            kabsch({points[a], points[b], points[c]},
                   {markers_[ma].position, markers_[mb].position, markers_[mc].position});
        if (t.ok()) {
          h.pose = *t;
          score_hypothesis(points, h);
          add_distinct(points, h, distinct);
        }
      }
    }
  }
}

bool MarkerTracker::relocalize(const std::vector<Vec3>& points, Fit& fit, TrackingStats& stats) {
  build_signatures();
  const std::size_t n = points.size();
  const std::vector<double> dist = pairwise_distances(points);
  // Candidates of each frame marker: map markers (indices into markers_) whose signatures
  // contain at least two of its distances.
  std::vector<std::vector<std::size_t>> candidates;
  const std::size_t non_distinctive = find_candidates(points, dist, candidates);
  const std::vector<std::size_t> base = base_markers(candidates, options_.base_markers);
  std::vector<Hypothesis> distinct;
  const double min_side = options_.min_triangle_side_mm;
  for (std::size_t x = 0; x < base.size(); ++x) {
    for (std::size_t y = x + 1; y < base.size(); ++y) {
      for (std::size_t z = y + 1; z < base.size(); ++z) {
        Triangle t;
        t.markers = {base[x], base[y], base[z]};
        const auto [a, b, c] = t.markers;
        t.ab = dist[(a * n) + b];
        t.ac = dist[(a * n) + c];
        t.bc = dist[(b * n) + c];
        if (t.ab >= min_side && t.ac >= min_side && t.bc >= min_side &&
            norm(cross(points[b] - points[a], points[c] - points[a])) >= min_side * min_side) {
          triangle_hypotheses(points, t, candidates, distinct, stats);
        }
      }
    }
  }
  if (distinct.empty()) {
    if (non_distinctive > 0) {
      stats.path = TrackingPath::Ambiguous;
    }
    return false;
  }
  return choose_hypothesis(points, distinct, fit, stats);
}

bool MarkerTracker::choose_hypothesis(const std::vector<Vec3>& points,
                                      const std::vector<Hypothesis>& distinct, Fit& fit,
                                      TrackingStats& stats) const {
  std::size_t best = 0;
  for (std::size_t i = 1; i < distinct.size(); ++i) {
    if (distinct[i].score > distinct[best].score) {
      best = i;
    }
  }
  for (std::size_t i = 0; i < distinct.size(); ++i) {
    if (i != best && !same_pose(points, distinct[i], distinct[best])) {
      stats.second_score = std::max(stats.second_score, distinct[i].score);
    }
  }
  stats.best_score = distinct[best].score;
  if (stats.best_score < options_.min_markers) {
    return false;
  }
  if (static_cast<double>(stats.second_score) >
      options_.ambiguity_ratio * static_cast<double>(stats.best_score)) {
    stats.path = TrackingPath::Ambiguous;
    return false;
  }
  return refine(points, distinct[best].pose, fit);
}

bool MarkerTracker::pose_only_acceptable(const Fit& fit, const TrackingStats& stats) const {
  return fit.rms <= kPoseOnlyResidualFactor * options_.max_residual_mm &&
         fit.inliers.size() >= kPoseOnlyInlierFactor * options_.min_markers &&
         static_cast<double>(stats.second_score) <=
             kPoseOnlyAmbiguityRatio * static_cast<double>(stats.best_score);
}

void MarkerTracker::set_marker_ids(const Fit& fit, FramePose& pose) const {
  for (const Match& match : fit.inliers) {
    pose.marker_ids[match.observed] = markers_[match.marker].id;
  }
}

std::vector<bool> MarkerTracker::crowded(const std::vector<Vec3>& points) const {
  std::vector<bool> result(points.size(), false);
  for (std::size_t i = 0; i < points.size(); ++i) {
    for (std::size_t j = i + 1; j < points.size(); ++j) {
      if (usable(points[i]) && usable(points[j]) &&
          norm(points[i] - points[j]) <= options_.match_gate_mm) {
        result[i] = true;
        result[j] = true;
      }
    }
  }
  return result;
}

void MarkerTracker::bootstrap(const Markers3D& markers, FramePose& pose) {
  std::vector<Vec3> points;
  points.reserve(markers.markers.size());
  for (const Marker3D& m : markers.markers) {
    points.push_back(m.center);
  }
  // Markers too close to another one of the frame are left out: they could not be matched.
  const std::vector<bool> skip = crowded(points);
  std::size_t count = 0;
  for (std::size_t i = 0; i < points.size(); ++i) {
    count += usable(points[i]) && !skip[i] ? 1 : 0;
  }
  if (count < options_.min_bootstrap_markers) {
    return;
  }
  Keyframe keyframe;
  keyframe.frame = markers.frame;
  for (std::size_t i = 0; i < markers.markers.size(); ++i) {
    const Marker3D& m = markers.markers[i];
    if (!usable(m.center) || skip[i]) {
      continue;
    }
    MapMarker marker;
    marker.id = static_cast<std::uint32_t>(markers_.size());
    marker.position = m.center;
    marker.weight = 1;
    marker.observations = 1;
    marker.confirmed = options_.min_observations <= 1;
    marker.first_frame = markers.frame;
    marker.last_frame = markers.frame;
    confirmed_ += marker.confirmed ? 1 : 0;
    markers_.push_back(marker);
    pose.marker_ids[i] = marker.id;
    keyframe.observations.push_back({marker.id, m});
    keyframe_ids_.push_back(marker.id);
  }
  grid_dirty_ = true;
  keyframes_.push_back(std::move(keyframe));
  pose.status = TrackingStatus::Ok;
  pose.inliers = static_cast<std::uint32_t>(count);
  pose.keyframe = true;
  has_previous_ = true;
  previous_ = RigidTransform{};
  previous_frame_ = markers.frame;
}

void MarkerTracker::update_map(const Markers3D& markers, const std::vector<Vec3>& points,
                               const Fit& fit, FramePose& pose) {
  const RigidTransform& t = fit.world_from_camera;
  const std::uint64_t frame = markers.frame;
  std::vector<bool> matched(points.size(), false);
  std::vector<std::uint32_t> seen;
  const auto observe = [&](MapMarker& m, Vec3 position, double weight) {
    if (m.last_frame >= frame) {
      return;  // A repeated (or older) frame is not a further observation.
    }
    m.position = ((m.position * m.weight) + (position * weight)) / (m.weight + weight);
    m.weight += weight;
    ++m.observations;
    m.last_frame = frame;
    if (!m.confirmed && m.observations >= options_.min_observations) {
      m.confirmed = true;
      ++confirmed_;
    }
  };
  for (std::size_t k = 0; k < fit.inliers.size(); ++k) {
    const Match& match = fit.inliers[k];
    MapMarker& m = markers_[match.marker];
    observe(m, t.apply(points[match.observed]), fit.weights[k]);
    matched[match.observed] = true;
    pose.marker_ids[match.observed] = m.id;
    seen.push_back(m.id);
  }
  // Unmatched markers: a further observation of a candidate, or a new candidate (not from a
  // marker crowded by another of this frame: the pair would block each other's matches).
  const std::vector<bool> skip = crowded(points);
  for (std::size_t i = 0; i < points.size(); ++i) {
    const Vec3 world = t.apply(points[i]);
    if (matched[i] || !usable(world)) {
      continue;
    }
    const Nearest n = nearest(world, options_.match_gate_mm, false);
    if (n.index != kNone) {
      MapMarker& m = markers_[n.index];
      if (n.count == 1 && !m.confirmed && n.distance <= options_.consistency_mm) {
        observe(m, world, 1.0);
      }
      continue;
    }
    if (skip[i]) {
      continue;
    }
    MapMarker marker;
    marker.id = static_cast<std::uint32_t>(markers_.size());
    marker.position = world;
    marker.weight = 1;
    marker.observations = 1;
    marker.confirmed = options_.min_observations <= 1;
    marker.first_frame = frame;
    marker.last_frame = frame;
    confirmed_ += marker.confirmed ? 1 : 0;
    markers_.push_back(marker);
  }
  grid_dirty_ = true;

  // Keyframe: the seen set changed enough since the last keyframe.
  std::sort(seen.begin(), seen.end());
  std::vector<std::uint32_t> common;
  std::set_intersection(seen.begin(), seen.end(), keyframe_ids_.begin(), keyframe_ids_.end(),
                        std::back_inserter(common));
  const std::size_t union_size = seen.size() + keyframe_ids_.size() - common.size();
  const double overlap =
      union_size == 0 ? 1.0 : static_cast<double>(common.size()) / static_cast<double>(union_size);
  if (keyframes_.empty() || overlap < options_.keyframe_overlap) {
    Keyframe keyframe;
    keyframe.frame = frame;
    keyframe.world_from_camera = t;
    for (const Match& match : fit.inliers) {
      keyframe.observations.push_back({markers_[match.marker].id, markers.markers[match.observed]});
    }
    keyframes_.push_back(std::move(keyframe));
    keyframe_ids_ = std::move(seen);
    pose.keyframe = true;
  }
}

void MarkerTracker::track(const Markers3D& markers, FramePose& pose, TrackingStats* stats) {
  TrackingStats local;
  TrackingStats& s = stats != nullptr ? *stats : local;
  s = TrackingStats{};
  pose = FramePose{};
  pose.frame = markers.frame;
  pose.world_epoch = epoch_;
  pose.marker_ids.assign(markers.markers.size(), kNoMarkerId);
  if (markers.markers.size() > kMaxFrameMarkers) {
    has_previous_ = false;
    s.path = TrackingPath::TooManyMarkers;
    return;
  }
  if (markers_.empty()) {
    bootstrap(markers, pose);
    s.path =
        pose.status == TrackingStatus::Ok ? TrackingPath::Bootstrap : TrackingPath::TooFewMarkers;
    return;
  }
  std::vector<Vec3> points;
  points.reserve(markers.markers.size());
  std::size_t count = 0;
  for (const Marker3D& m : markers.markers) {
    points.push_back(m.center);
    count += usable(m.center) ? 1 : 0;
  }
  const bool predictable = has_previous_ && markers.frame > previous_frame_ &&
                           markers.frame - previous_frame_ <= options_.max_prediction_gap;
  has_previous_ = false;
  if (count < options_.min_markers) {
    s.path = TrackingPath::TooFewMarkers;
    return;
  }
  if (grid_dirty_) {
    rebuild_grid();
  }
  Fit fit;
  bool posed = false;
  if (predictable) {
    posed = fast_path(points, fit);
    s.fast_path_failed = !posed;
    pose.status = TrackingStatus::Ok;
    s.path = TrackingPath::FastPath;
  }
  bool pose_only = false;
  if (!posed) {
    s.path = TrackingPath::RelocalizationFailed;
    posed = relocalize(points, fit, s);
    pose.status = TrackingStatus::Relocalized;
    if (posed && !(fit.rms <= options_.max_residual_mm)) {
      pose_only = pose_only_acceptable(fit, s);
      posed = pose_only;
    }
    if (posed) {
      s.path = pose_only ? TrackingPath::RelocalizedPoseOnly : TrackingPath::Relocalized;
    }
  }
  if (!posed) {
    pose.status = TrackingStatus::Lost;
    return;
  }
  pose.world_from_camera = fit.world_from_camera;
  pose.residual_mm = fit.rms;
  pose.inliers = static_cast<std::uint32_t>(fit.inliers.size());
  if (pose_only) {
    // The pose is reported, the map learns nothing from it (no observation, no candidate, no
    // keyframe): its residual says the map and the frame disagree beyond the usual gate.
    set_marker_ids(fit, pose);
  } else {
    update_map(markers, points, fit, pose);
  }
  has_previous_ = true;
  previous_ = fit.world_from_camera;
  previous_frame_ = markers.frame;
}

}  // namespace fe::scanner
