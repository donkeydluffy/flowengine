// Preview fusion: the sparse voxel grid, its deltas, the consumer mirror and the PLY export
// (flowengine_scanner/preview.h).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/preview.h"
#include "flowengine_scanner/voxel_grid.h"

namespace fe::scanner {
namespace {

constexpr int kMaxNormalRadius = 3;
constexpr int kMaxFrames = 65535;
// A voxel's normal is refitted when its weight has grown by this factor since the last fit
// (or while it has none).
constexpr float kRefitGrowth = 2.0F;
// Fewer neighbourhood means than this give no normal.
constexpr std::size_t kMinNormalSamples = 4;

}  // namespace

Status validate_preview_fusion_options(const PreviewFusionOptions& options) {
  if (!(options.voxel_mm >= kMinPreviewVoxelMm) || !std::isfinite(options.voxel_mm)) {
    return invalid_argument_error("preview fusion: voxel_mm must be at least 0.5");
  }
  if (options.normal_radius < 1 || options.normal_radius > kMaxNormalRadius) {
    return invalid_argument_error("preview fusion: normal_radius must be 1 .. 3");
  }
  return {};
}

PreviewFusion::PreviewFusion(PreviewFusionOptions options) : options_(options) {}

bool PreviewFusion::integrate(const FramePose& pose, const Points3D& points) {
  if (!has_epoch_ || pose.world_epoch != epoch_) {
    if (has_epoch_) {
      clear();
    }
    has_epoch_ = true;
    epoch_ = pose.world_epoch;
  }
  if (pose.status == TrackingStatus::Lost) {
    ++stats_.frames_lost;
    return false;
  }
  const double size = options_.voxel_mm;
  const double inverse = 1.0 / size;
  const Vec3 camera = pose.world_from_camera.translation;
  const auto frame = static_cast<std::uint32_t>(pose.frame);
  std::uint32_t block = kNoIndex;
  BlockCoord block_coord{};
  for (const LaserPoint3D& point : points.points) {
    const Vec3 w = pose.world_from_camera.apply(point.point);
    VoxelCoord v;
    if (!voxel_of(w, inverse, v)) {
      ++stats_.points_rejected;
      continue;
    }
    const BlockCoord coord = block_of(v);
    if (block == kNoIndex || coord != block_coord) {
      block = grid_.find_or_add_block(coord);
      block_coord = coord;
      if (state_.size() < grid_.block_count()) {
        state_.resize(grid_.block_count());
      }
    }
    const std::uint32_t local = local_of(v, coord);
    BlockState& owner = state_[block];
    set_bit(owner.touched, local);
    Voxel& vox = grid_.voxel(block, local);
    if (vox.frames == 0 || vox.last_frame != frame) {
      vox.last_frame = frame;
      vox.frames = static_cast<std::uint16_t>(std::min<int>(vox.frames + 1, kMaxFrames));
    }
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
    if (!owner.dirty) {
      owner.dirty = true;
      dirty_.push_back(block);
    }
    ++stats_.points_fused;
  }
  last_frame_ = pose.frame;
  ++stats_.frames_fused;
  return true;
}

std::uint32_t PreviewFusion::neighbour(std::uint32_t block, Neighbours& blocks,
                                       std::size_t which) const {
  if (blocks[which] == kUnknown) {
    const BlockCoord& c = grid_.blocks()[block].coord;
    const auto offset = [which](std::size_t divisor) {
      return static_cast<std::int32_t>((which / divisor) % 3) - 1;
    };
    blocks[which] = grid_.find_block({c[0] + offset(1), c[1] + offset(3), c[2] + offset(9)});
  }
  return blocks[which];
}

void PreviewFusion::fit_normal(std::uint32_t block, Neighbours& blocks, std::uint32_t local) {
  constexpr int kSide = kGridBlockSide;
  const double size = options_.voxel_mm;
  const int lx = static_cast<int>(local % kSide);
  const int ly = static_cast<int>((local / kSide) % kSide);
  const int lz = static_cast<int>(local / (kSide * kSide));
  const int r = options_.normal_radius;
  // Means relative to the voxel's corner (small numbers).
  Moments moments;
  // Which neighbouring block (-1, 0, 1 per axis) holds coordinate l + d, and where in it.
  const auto split = [](int l, int d, int& b) {
    const int c = l + d;
    b = 1;
    if (c < 0) {
      b = 0;
    } else if (c >= kSide) {
      b = 2;
    }
    return c - ((b - 1) * kSide);
  };
  for (int dz = -r; dz <= r; ++dz) {
    int bz = 0;
    const int nz = split(lz, dz, bz);
    for (int dy = -r; dy <= r; ++dy) {
      int by = 0;
      const int ny = split(ly, dy, by);
      for (int dx = -r; dx <= r; ++dx) {
        int bx = 0;
        const int nx = split(lx, dx, bx);
        const std::uint32_t b =
            neighbour(block, blocks,
                      static_cast<std::size_t>(bz * 9) + static_cast<std::size_t>(by * 3) +
                          static_cast<std::size_t>(bx));
        if (b == kNoIndex) {
          continue;
        }
        const std::uint32_t index = grid_.voxel_index(
            b, static_cast<std::uint32_t>(nx + (kSide * ny) + (kSide * kSide * nz)));
        if (index == kNoIndex) {
          continue;
        }
        const Voxel& v = grid_.voxels()[index];
        moments.add(
            Vec3{(dx * size) + v.mean[0], (dy * size) + v.mean[1], (dz * size) + v.mean[2]});
      }
    }
  }
  Vec3 normal;
  if (!moments.normal(normal, kMinNormalSamples)) {
    return;
  }
  Voxel& v = grid_.voxels()[grid_.voxel_index(block, local)];
  if (dot(normal, Vec3{v.view[0], v.view[1], v.view[2]}) < 0) {
    normal = -normal;
  }
  v.normal = {static_cast<float>(normal.x), static_cast<float>(normal.y),
              static_cast<float>(normal.z)};
}

void PreviewFusion::fill_block(std::uint32_t block, PreviewBlock& out) const {
  const double size = options_.voxel_mm;
  const BlockCoord& coord = grid_.blocks()[block].coord;
  out.coord = coord;
  out.voxels.clear();
  for_each_voxel(grid_.blocks()[block].occupied, [&](std::uint32_t local) {
    const Voxel& v = grid_.voxels()[grid_.voxel_index(block, local)];
    const VoxelCoord voxel = voxel_at(coord, local);
    PreviewVoxel p;
    p.index = static_cast<std::uint16_t>(local);
    for (std::size_t i = 0; i < 3; ++i) {
      p.position[i] = static_cast<float>((static_cast<double>(voxel[i]) * size) + v.mean[i]);
    }
    p.normal = v.normal;
    p.weight = v.weight;
    p.frames = v.frames;
    out.voxels.push_back(p);
  });
}

bool PreviewFusion::take_delta(PreviewDelta& out) {
  if (dirty_.empty() && !pending_reset_) {
    return false;
  }
  out.frame = last_frame_;
  out.world_epoch = epoch_;
  out.reset = pending_reset_;
  out.voxel_mm = options_.voxel_mm;
  out.first_delta = next_delta_;
  out.last_delta = next_delta_;
  ++next_delta_;
  out.blocks.resize(dirty_.size());
  Neighbours neighbours{};
  for (std::size_t b = 0; b < dirty_.size(); ++b) {
    const std::uint32_t block = dirty_[b];
    neighbours.fill(kUnknown);
    neighbours[kCentre] = block;
    VoxelMask touched{};
    std::swap(touched, state_[block].touched);
    for_each_voxel(touched, [&](std::uint32_t local) {
      Voxel& v = grid_.voxels()[grid_.voxel_index(block, local)];
      if (v.weight >= kRefitGrowth * v.fitted_weight || v.normal == std::array<float, 3>{}) {
        v.fitted_weight = v.weight;
        fit_normal(block, neighbours, local);
      }
    });
    fill_block(block, out.blocks[b]);
    state_[block].dirty = false;
  }
  dirty_.clear();
  pending_reset_ = false;
  ++stats_.deltas;
  return true;
}

void PreviewFusion::clear() {
  grid_.clear();
  state_.clear();
  dirty_.clear();
  pending_reset_ = true;
  ++stats_.resets;
}

void PreviewFusion::snapshot(std::vector<PreviewBlock>& out) const {
  out.resize(grid_.block_count());
  for (std::size_t b = 0; b < grid_.block_count(); ++b) {
    fill_block(static_cast<std::uint32_t>(b), out[b]);
  }
}

Status PreviewMirror::apply(const PreviewDelta& delta) {
  Status status;
  if (delta.first_delta != last_delta_ + 1) {
    status = failed_precondition_error("preview: delta " + std::to_string(delta.first_delta) +
                                       " follows delta " + std::to_string(last_delta_) +
                                       "; deltas were lost");
  }
  if (delta.reset) {
    blocks_.clear();
    hashes_.clear();
    digest_ = 0;
    voxels_ = 0;
  }
  for (const PreviewBlock& block : delta.blocks) {
    const std::uint64_t key = preview_block_key(block.coord);
    const std::uint64_t hash = preview_block_hash(block);
    auto found = blocks_.find(key);
    if (found != blocks_.end()) {
      digest_ -= hashes_[key];
      voxels_ -= found->second.voxels.size();
      found->second = block;
    } else {
      blocks_.emplace(key, block);
    }
    hashes_[key] = hash;
    digest_ += hash;
    voxels_ += block.voxels.size();
  }
  last_delta_ = delta.last_delta;
  return status;
}

void PreviewMirror::clear() {
  blocks_.clear();
  hashes_.clear();
  digest_ = 0;
  voxels_ = 0;
  last_delta_ = 0;
}

Status write_preview_ply(const std::string& path, const std::vector<PreviewBlock>& blocks) {
  std::size_t count = 0;
  for (const PreviewBlock& b : blocks) {
    count += b.voxels.size();
  }
  const std::string header =
      "ply\nformat binary_little_endian 1.0\ncomment FlowEngine scan.preview_fusion\n"
      "element vertex " +
      std::to_string(count) +
      "\nproperty float x\nproperty float y\nproperty float z\nproperty float nx\n"
      "property float ny\nproperty float nz\nproperty float weight\nproperty ushort frames\n"
      "end_header\n";
  constexpr std::size_t kVertexBytes = (7 * sizeof(float)) + sizeof(std::uint16_t);
  std::vector<std::uint8_t> bytes(header.size() + (count * kVertexBytes));
  std::memcpy(bytes.data(), header.data(), header.size());
  std::size_t pos = header.size();
  const auto put = [&bytes, &pos](std::uint32_t bits, unsigned size) {
    for (unsigned i = 0; i < size; ++i) {
      bytes[pos++] = static_cast<std::uint8_t>((bits >> (8U * i)) & 0xFFU);
    }
  };
  const auto put_float = [&put](float f) {
    std::uint32_t bits = 0;
    std::memcpy(&bits, &f, sizeof bits);
    put(bits, 4);
  };
  for (const PreviewBlock& b : blocks) {
    for (const PreviewVoxel& v : b.voxels) {
      for (const float f : v.position) {
        put_float(f);
      }
      for (const float f : v.normal) {
        put_float(f);
      }
      put_float(v.weight);
      put(v.frames, 2);
    }
  }
  return write_file(path, bytes);
}

}  // namespace fe::scanner
