// Fragment fusion (flowengine_scanner/fragments.h).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/fragments.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/voxel_grid.h"

namespace fe::scanner {
namespace {

constexpr double kOffsetUnits = 65536.0;
constexpr double kOctSteps = 65535.0;
constexpr double kMaxWeight = 65535.0;

double sign_not_zero(double v) noexcept {
  return v < 0 ? -1.0 : 1.0;
}

std::uint16_t quantize_snorm(double v) noexcept {
  const double q = std::round(((std::clamp(v, -1.0, 1.0) * 0.5) + 0.5) * kOctSteps);
  return static_cast<std::uint16_t>(q);
}

double dequantize_snorm(std::uint16_t q) noexcept {
  return ((static_cast<double>(q) / kOctSteps) * 2.0) - 1.0;
}

// Inlier map markers of a frame, ascending.
std::vector<std::uint32_t> inlier_markers(const FramePose& pose) {
  std::vector<std::uint32_t> ids;
  for (const std::uint32_t id : pose.marker_ids) {
    if (id != kNoMarkerId) {
      ids.push_back(id);
    }
  }
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  return ids;
}

double jaccard(const std::vector<std::uint32_t>& a, const std::vector<std::uint32_t>& b) {
  if (a.empty() && b.empty()) {
    return 1.0;
  }
  std::size_t common = 0;
  std::size_t i = 0;
  std::size_t j = 0;
  while (i < a.size() && j < b.size()) {
    if (a[i] == b[j]) {
      ++common;
      ++i;
      ++j;
    } else if (a[i] < b[j]) {
      ++i;
    } else {
      ++j;
    }
  }
  return static_cast<double>(common) / static_cast<double>(a.size() + b.size() - common);
}

}  // namespace

std::size_t Fragment::record_count() const noexcept {
  std::size_t n = 0;
  for (const FragmentBlock& b : blocks) {
    n += b.records.size();
  }
  return n;
}

std::array<std::uint16_t, 2> encode_octahedral(Vec3 unit) noexcept {
  const double l1 = std::fabs(unit.x) + std::fabs(unit.y) + std::fabs(unit.z);
  if (!(l1 > 0)) {
    return {quantize_snorm(0), quantize_snorm(0)};
  }
  double u = unit.x / l1;
  double v = unit.y / l1;
  if (unit.z < 0) {
    const double fu = (1.0 - std::fabs(v)) * sign_not_zero(u);
    const double fv = (1.0 - std::fabs(u)) * sign_not_zero(v);
    u = fu;
    v = fv;
  }
  return {quantize_snorm(u), quantize_snorm(v)};
}

Vec3 decode_octahedral(const std::array<std::uint16_t, 2>& code) noexcept {
  const double u = dequantize_snorm(code[0]);
  const double v = dequantize_snorm(code[1]);
  Vec3 n{u, v, 1.0 - std::fabs(u) - std::fabs(v)};
  if (n.z < 0) {
    const double x = (1.0 - std::fabs(v)) * sign_not_zero(u);
    const double y = (1.0 - std::fabs(u)) * sign_not_zero(v);
    n.x = x;
    n.y = y;
  }
  return normalized(n);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): position, then view direction.
FragmentRecord make_record(Vec3 position, Vec3 view, double weight,
                           const std::array<std::int32_t, 3>& coord, double voxel_mm) noexcept {
  const double extent = kRecordBlockSide * voxel_mm;
  const std::array<double, 3> p = {position.x, position.y, position.z};
  FragmentRecord r;
  for (std::size_t i = 0; i < 3; ++i) {
    const double t = (p[i] - (coord[i] * extent)) / extent * kOffsetUnits;
    r.offset[i] = static_cast<std::uint16_t>(std::clamp(std::floor(t), 0.0, kOffsetUnits - 1));
  }
  r.view = encode_octahedral(view);
  r.weight = static_cast<std::uint16_t>(std::clamp(std::round(weight), 1.0, kMaxWeight));
  return r;
}

DecodedRecord decode_record(const FragmentRecord& record, const std::array<std::int32_t, 3>& coord,
                            double voxel_mm) noexcept {
  const double extent = kRecordBlockSide * voxel_mm;
  const double unit = extent / kOffsetUnits;
  DecodedRecord d;
  d.position = {(coord[0] * extent) + ((record.offset[0] + 0.5) * unit),
                (coord[1] * extent) + ((record.offset[1] + 0.5) * unit),
                (coord[2] * extent) + ((record.offset[2] + 0.5) * unit)};
  d.view = decode_octahedral(record.view);
  d.weight = record.weight;
  return d;
}

Status validate_fragment_options(const FragmentOptions& options) {
  if (std::isnan(options.voxel_mm) || options.voxel_mm < kMinOutputVoxelMm ||
      options.voxel_mm > kMaxOutputVoxelMm) {
    return invalid_argument_error("fragment fusion: voxel_mm must be 0.05 .. 10");
  }
  if (std::isnan(options.min_marker_overlap) || options.min_marker_overlap < 0 ||
      options.min_marker_overlap > 1) {
    return invalid_argument_error("fragment fusion: min_marker_overlap must be 0 .. 1");
  }
  if (options.max_duration_ns <= 0) {
    return invalid_argument_error("fragment fusion: max_duration_ns must be positive");
  }
  if (options.max_voxels < 1) {
    return invalid_argument_error("fragment fusion: max_voxels must be at least 1");
  }
  return {};
}

FragmentFusion::FragmentFusion(FragmentOptions options) : options_(options) {}

bool FragmentFusion::add(const PosedFrame& frame, std::int64_t event_time_ns) {
  const FramePose& pose = frame.pose;
  bool closed = false;
  if (open_.active && pose.world_epoch != open_.epoch) {
    ++stats_.closed_by_epoch;
    close_open();
    closed = true;
  }
  if (pose.status == TrackingStatus::Lost) {
    ++stats_.frames_lost;
    return closed;
  }
  const std::vector<std::uint32_t> markers = inlier_markers(pose);
  if (open_.active) {
    if (jaccard(open_.start_markers, markers) < options_.min_marker_overlap) {
      ++stats_.closed_by_markers;
      close_open();
      closed = true;
    } else if (event_time_ns - open_.first_time_ns > options_.max_duration_ns) {
      ++stats_.closed_by_time;
      close_open();
      closed = true;
    }
  }
  if (!open_.active) {
    start(frame, event_time_ns, markers);
  }
  integrate(frame);
  if (open_.grid.voxel_count() >= options_.max_voxels) {
    ++stats_.closed_by_voxels;
    close_open();
    closed = true;
  }
  return closed;
}

bool FragmentFusion::close() {
  if (!open_.active) {
    return false;
  }
  close_open();
  return true;
}

void FragmentFusion::start(const PosedFrame& frame, std::int64_t event_time_ns,
                           const std::vector<std::uint32_t>& markers) {
  open_.active = true;
  open_.epoch = frame.pose.world_epoch;
  open_.first_frame = frame.pose.frame;
  open_.last_frame = frame.pose.frame;
  open_.frames = 0;
  open_.first_time_ns = event_time_ns;
  open_.start_markers = markers;
  open_.markers.clear();
  open_.grid.clear();
}

void FragmentFusion::integrate(const PosedFrame& frame) {
  const FramePose& pose = frame.pose;
  const RigidTransform& t = pose.world_from_camera;
  for (std::size_t i = 0; i < pose.marker_ids.size() && i < frame.markers.markers.size(); ++i) {
    const std::uint32_t id = pose.marker_ids[i];
    if (id == kNoMarkerId) {
      continue;
    }
    MarkerSum& m = open_.markers[id];
    m.sum = m.sum + t.apply(frame.markers.markers[i].center);
    ++m.count;
  }
  const double size = options_.voxel_mm;
  const double inverse = 1.0 / size;
  const Vec3 camera = t.translation;
  std::uint32_t block = kNoIndex;
  BlockCoord block_coord{};
  for (const LaserPoint3D& point : frame.points.points) {
    const Vec3 w = t.apply(point.point);
    VoxelCoord v;
    if (!voxel_of(w, inverse, v)) {
      ++stats_.points_rejected;
      continue;
    }
    const BlockCoord coord = block_of(v);
    if (block == kNoIndex || coord != block_coord) {
      block = open_.grid.find_or_add_block(coord);
      block_coord = coord;
    }
    Voxel& vox = open_.grid.voxel(block, local_of(v, coord));
    vox.weight += 1.0F;
    const float k = 1.0F / vox.weight;
    const Vec3 offset = w - Vec3{static_cast<double>(v[0]) * size, static_cast<double>(v[1]) * size,
                                 static_cast<double>(v[2]) * size};
    const Vec3 view = normalized(camera - w);
    const std::array<double, 3> o = {offset.x, offset.y, offset.z};
    const std::array<double, 3> d = {view.x, view.y, view.z};
    for (std::size_t i = 0; i < 3; ++i) {
      vox.mean[i] += (static_cast<float>(o[i]) - vox.mean[i]) * k;
      vox.view[i] += static_cast<float>(d[i]);
    }
    ++stats_.points_fused;
  }
  open_.last_frame = pose.frame;
  ++open_.frames;
  ++stats_.frames_fused;
}

void FragmentFusion::close_open() {
  if (pending_.active) {
    Fragment done;
    while (!step_pending(static_cast<std::size_t>(-1), done)) {
    }
    ready_.push_back(std::move(done));
  }
  Fragment& f = pending_.fragment;
  f = Fragment{};
  f.id = next_id_++;
  f.world_epoch = open_.epoch;
  f.first_frame = open_.first_frame;
  f.last_frame = open_.last_frame;
  f.frames = open_.frames;
  f.voxel_mm = options_.voxel_mm;
  f.markers.reserve(open_.markers.size());
  for (const auto& entry : open_.markers) {
    FragmentMarker m;
    m.id = entry.first;
    m.position = entry.second.sum / static_cast<double>(entry.second.count);
    m.observations = entry.second.count;
    f.markers.push_back(m);
  }
  std::sort(f.markers.begin(), f.markers.end(),
            [](const FragmentMarker& a, const FragmentMarker& b) { return a.id < b.id; });
  std::swap(pending_.grid, open_.grid);
  pending_.order = pending_.grid.sorted_blocks();
  pending_.next = 0;
  pending_.record_blocks.clear();
  pending_.active = true;
  open_.active = false;
  open_.grid.clear();
  ++stats_.fragments;
}

bool FragmentFusion::finish_step(std::size_t max_blocks, Fragment& out) {
  if (!ready_.empty()) {
    out = std::move(ready_.front());
    ready_.erase(ready_.begin());
    return true;
  }
  return step_pending(max_blocks, out);
}

bool FragmentFusion::step_pending(std::size_t max_blocks, Fragment& out) {
  if (!pending_.active) {
    return false;
  }
  const double size = options_.voxel_mm;
  Fragment& f = pending_.fragment;
  const auto& blocks = pending_.grid.blocks();
  std::size_t done = 0;
  while (pending_.next < pending_.order.size() && done < max_blocks) {
    const std::uint32_t b = pending_.order[pending_.next++];
    ++done;
    const BlockCoord coord = blocks[b].coord;
    // A grid block (8^3 voxels) lies inside one record block (16^3).
    const std::array<std::int32_t, 3> rc = {
        static_cast<std::int32_t>(floor_div(coord[0], kRecordBlockSide / kGridBlockSide)),
        static_cast<std::int32_t>(floor_div(coord[1], kRecordBlockSide / kGridBlockSide)),
        static_cast<std::int32_t>(floor_div(coord[2], kRecordBlockSide / kGridBlockSide))};
    const std::uint64_t key = grid_block_key(rc);
    auto found = pending_.record_blocks.find(key);
    if (found == pending_.record_blocks.end()) {
      found = pending_.record_blocks.emplace(key, f.blocks.size()).first;
      f.blocks.push_back(FragmentBlock{rc, {}});
    }
    FragmentBlock& target = f.blocks[found->second];
    for_each_voxel(blocks[b].occupied, [&](std::uint32_t local) {
      const Voxel& v = pending_.grid.voxels()[pending_.grid.voxel_index(b, local)];
      const VoxelCoord c = voxel_at(coord, local);
      const Vec3 p{(static_cast<double>(c[0]) * size) + v.mean[0],
                   (static_cast<double>(c[1]) * size) + v.mean[1],
                   (static_cast<double>(c[2]) * size) + v.mean[2]};
      target.records.push_back(
          make_record(p, normalized(Vec3{v.view[0], v.view[1], v.view[2]}), v.weight, rc, size));
    });
  }
  if (pending_.next < pending_.order.size()) {
    return false;
  }
  std::sort(f.blocks.begin(), f.blocks.end(), [](const FragmentBlock& a, const FragmentBlock& b) {
    return std::array<std::int32_t, 3>{a.coord[2], a.coord[1], a.coord[0]} <
           std::array<std::int32_t, 3>{b.coord[2], b.coord[1], b.coord[0]};
  });
  stats_.records += f.record_count();
  out = std::move(f);
  pending_.active = false;
  pending_.grid.clear();
  pending_.order.clear();
  pending_.record_blocks.clear();
  return true;
}

}  // namespace fe::scanner
