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

namespace fe::scanner {
namespace {

constexpr std::uint64_t kEmptyKey = ~std::uint64_t{0};
constexpr std::size_t kInitialSlots = 1024;
// Voxel coordinates are kept within +-2^20 (block coordinates within +-2^17).
constexpr double kMaxVoxelCoord = 1048576.0;
constexpr int kMaxNormalRadius = 3;
constexpr int kMaxFrames = 65535;
// A voxel's normal is refitted when its weight has grown by this factor since the last fit
// (or while it has none).
constexpr float kRefitGrowth = 2.0F;
// Fewer neighbourhood means than this give no normal.
constexpr std::size_t kMinNormalSamples = 4;
// A neighbourhood whose second eigenvalue is below this fraction of the first is a line.
constexpr double kLineRatio = 0.01;
constexpr std::uint64_t kMixMultiplier = 0x9E3779B97F4A7C15ULL;
constexpr unsigned kMixShift = 32;

std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept {
  const std::int64_t q = a / b;
  return (a % b != 0 && a < 0) ? q - 1 : q;
}

// Hash of a block key (its low bits pick the table slot).
std::size_t mix(std::uint64_t key) noexcept {
  std::uint64_t h = key * kMixMultiplier;
  h ^= h >> kMixShift;
  return static_cast<std::size_t>(h);
}

constexpr std::uint32_t kMaskBits = 64;

std::uint32_t trailing_zeros(std::uint64_t bits) noexcept {
#if defined(__GNUC__) || defined(__clang__)
  return static_cast<std::uint32_t>(__builtin_ctzll(bits));
#else
  std::uint32_t n = 0;
  while ((bits & 1U) == 0) {
    bits >>= 1U;
    ++n;
  }
  return n;
#endif
}

// Calls f(local) for every set bit of `mask`, in ascending order.
template <typename Mask, typename F>
void for_each_voxel(const Mask& mask, const F& f) {
  for (std::uint32_t word = 0; word < mask.size(); ++word) {
    std::uint64_t bits = mask[word];
    while (bits != 0) {
      f((word * kMaskBits) + trailing_zeros(bits));
      bits &= bits - 1;
    }
  }
}

std::uint32_t local_index(std::int64_t lx, std::int64_t ly, std::int64_t lz) noexcept {
  constexpr std::int64_t kSide = kPreviewBlockSide;
  return static_cast<std::uint32_t>(lx + (kSide * ly) + (kSide * kSide * lz));
}

// Normal of a point neighbourhood from its covariance `a` (symmetric): the eigenvector of the
// smallest eigenvalue, by the closed-form eigenvalues of a symmetric 3 x 3 matrix and the
// largest cross product of two rows of a - lambda I. False when the neighbourhood is close to
// a line (second eigenvalue below kLineRatio times the first) or a point.
bool smallest_eigenvector(const Mat3& a, Vec3& out) noexcept {
  constexpr double kTwoThirdsPi = 2.0943951023931957;
  constexpr double kSix = 6.0;
  const double p1 = (a(0, 1) * a(0, 1)) + (a(0, 2) * a(0, 2)) + (a(1, 2) * a(1, 2));
  const double q = trace(a) / 3.0;
  const double d0 = a(0, 0) - q;
  const double d1 = a(1, 1) - q;
  const double d2 = a(2, 2) - q;
  const double p2 = (d0 * d0) + (d1 * d1) + (d2 * d2) + (2.0 * p1);
  const double p = std::sqrt(p2 / kSix);
  if (!(p > 0)) {
    return false;
  }
  const Mat3 b = (a - (Mat3::identity() * q)) * (1.0 / p);
  const double r = std::clamp(determinant(b) / 2.0, -1.0, 1.0);
  const double phi = std::acos(r) / 3.0;
  const double largest = q + (2.0 * p * std::cos(phi));
  const double smallest = q + (2.0 * p * std::cos(phi + kTwoThirdsPi));
  const double middle = (3.0 * q) - largest - smallest;
  if (!(middle > kLineRatio * largest)) {
    return false;
  }
  const Mat3 m = a - (Mat3::identity() * smallest);
  const Vec3 c01 = cross(m.row(0), m.row(1));
  const Vec3 c02 = cross(m.row(0), m.row(2));
  const Vec3 c12 = cross(m.row(1), m.row(2));
  const double n01 = dot(c01, c01);
  const double n02 = dot(c02, c02);
  const double n12 = dot(c12, c12);
  Vec3 best = c12;
  if (n01 >= n02 && n01 >= n12) {
    best = c01;
  } else if (n02 >= n12) {
    best = c02;
  }
  const double length = norm(best);
  if (!(length > 0)) {
    return false;
  }
  out = best / length;
  return true;
}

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

PreviewFusion::PreviewFusion(PreviewFusionOptions options)
    : options_(options),
      table_(kInitialSlots, Slot{kEmptyKey, 0}),
      table_mask_(kInitialSlots - 1) {}

std::uint32_t PreviewFusion::find_block(const std::array<std::int32_t, 3>& coord) const {
  const std::uint64_t key = preview_block_key(coord);
  for (std::size_t s = mix(key) & table_mask_;; s = (s + 1) & table_mask_) {
    const Slot& slot = table_[s];
    if (slot.key == key) {
      return slot.block;
    }
    if (slot.key == kEmptyKey) {
      return kNone;
    }
  }
}

std::uint32_t PreviewFusion::find_or_add_block(const std::array<std::int32_t, 3>& coord) {
  const std::uint64_t key = preview_block_key(coord);
  std::size_t s = mix(key) & table_mask_;
  for (;; s = (s + 1) & table_mask_) {
    if (table_[s].key == key) {
      return table_[s].block;
    }
    if (table_[s].key == kEmptyKey) {
      break;
    }
  }
  const auto block = static_cast<std::uint32_t>(blocks_.size());
  Block b;
  b.coord = coord;
  blocks_.push_back(b);
  voxel_index_.resize(voxel_index_.size() + kPreviewBlockVoxels, kNone);
  table_[s] = Slot{key, block};
  if (blocks_.size() * 2 > table_.size()) {
    grow_table();
  }
  return block;
}

void PreviewFusion::grow_table() {
  std::vector<Slot> old = std::move(table_);
  table_.assign(old.size() * 2, Slot{kEmptyKey, 0});
  table_mask_ = table_.size() - 1;
  for (const Slot& slot : old) {
    if (slot.key == kEmptyKey) {
      continue;
    }
    std::size_t s = mix(slot.key) & table_mask_;
    while (table_[s].key != kEmptyKey) {
      s = (s + 1) & table_mask_;
    }
    table_[s] = slot;
  }
}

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
  std::uint32_t block = kNone;
  std::array<std::int32_t, 3> block_coord{};
  for (const LaserPoint3D& point : points.points) {
    const Vec3 w = pose.world_from_camera.apply(point.point);
    const double fx = std::floor(w.x * inverse);
    const double fy = std::floor(w.y * inverse);
    const double fz = std::floor(w.z * inverse);
    // Also rejects NaN.
    if (!(std::fabs(fx) < kMaxVoxelCoord) || !(std::fabs(fy) < kMaxVoxelCoord) ||
        !(std::fabs(fz) < kMaxVoxelCoord)) {
      ++stats_.points_rejected;
      continue;
    }
    const auto x = static_cast<std::int64_t>(fx);
    const auto y = static_cast<std::int64_t>(fy);
    const auto z = static_cast<std::int64_t>(fz);
    const std::array<std::int32_t, 3> coord = {
        static_cast<std::int32_t>(floor_div(x, kPreviewBlockSide)),
        static_cast<std::int32_t>(floor_div(y, kPreviewBlockSide)),
        static_cast<std::int32_t>(floor_div(z, kPreviewBlockSide))};
    if (block == kNone || coord != block_coord) {
      block = find_or_add_block(coord);
      block_coord = coord;
    }
    const std::uint32_t local = local_index(x - (std::int64_t{coord[0]} * kPreviewBlockSide),
                                            y - (std::int64_t{coord[1]} * kPreviewBlockSide),
                                            z - (std::int64_t{coord[2]} * kPreviewBlockSide));
    std::uint32_t& index = voxel_index_[(std::size_t{block} * kPreviewBlockVoxels) + local];
    Block& owner = blocks_[block];
    if (index == kNone) {
      index = static_cast<std::uint32_t>(voxels_.size());
      voxels_.emplace_back();
      owner.occupied[local / kMaskBits] |= std::uint64_t{1} << (local % kMaskBits);
    }
    owner.touched[local / kMaskBits] |= std::uint64_t{1} << (local % kMaskBits);
    Voxel& v = voxels_[index];
    if (v.frames == 0 || v.last_frame != frame) {
      v.last_frame = frame;
      v.frames = static_cast<std::uint16_t>(std::min<int>(v.frames + 1, kMaxFrames));
    }
    v.weight += 1.0F;
    const float k = 1.0F / v.weight;
    const Vec3 offset = w - Vec3{fx * size, fy * size, fz * size};
    const Vec3 view = normalized(camera - w);
    const std::array<double, 3> o = {offset.x, offset.y, offset.z};
    const std::array<double, 3> d = {view.x, view.y, view.z};
    for (std::size_t i = 0; i < 3; ++i) {
      v.mean[i] += (static_cast<float>(o[i]) - v.mean[i]) * k;
      v.view[i] += static_cast<float>(d[i]);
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
    const std::array<std::int32_t, 3>& c = blocks_[block].coord;
    const auto offset = [which](std::size_t divisor) {
      return static_cast<std::int32_t>((which / divisor) % 3) - 1;
    };
    blocks[which] = find_block({c[0] + offset(1), c[1] + offset(3), c[2] + offset(9)});
  }
  return blocks[which];
}

void PreviewFusion::fit_normal(std::uint32_t block, Neighbours& blocks, std::uint32_t local) {
  constexpr int kSide = kPreviewBlockSide;
  const double size = options_.voxel_mm;
  const int lx = static_cast<int>(local % kSide);
  const int ly = static_cast<int>((local / kSide) % kSide);
  const int lz = static_cast<int>(local / (kSide * kSide));
  const int r = options_.normal_radius;
  // Means relative to the voxel's corner (small numbers): their sum and the sums of their
  // products xx, xy, xz, yy, yz, zz.
  std::array<double, 3> sum{};
  std::array<double, 6> products{};
  std::size_t n = 0;
  // Which neighbouring block (-1, 0, 1 per axis) holds coordinate l + d, and where in it.
  const auto split = [](int l, int d, int& block) {
    const int c = l + d;
    block = 1;
    if (c < 0) {
      block = 0;
    } else if (c >= kSide) {
      block = 2;
    }
    return c - ((block - 1) * kSide);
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
        if (b == kNone) {
          continue;
        }
        const std::uint32_t index =
            voxel_index_[(std::size_t{b} * kPreviewBlockVoxels) + local_index(nx, ny, nz)];
        if (index == kNone) {
          continue;
        }
        const Voxel& v = voxels_[index];
        const double cx = (dx * size) + v.mean[0];
        const double cy = (dy * size) + v.mean[1];
        const double cz = (dz * size) + v.mean[2];
        sum[0] += cx;
        sum[1] += cy;
        sum[2] += cz;
        products[0] += cx * cx;
        products[1] += cx * cy;
        products[2] += cx * cz;
        products[3] += cy * cy;
        products[4] += cy * cz;
        products[5] += cz * cz;
        ++n;
      }
    }
  }
  if (n < kMinNormalSamples) {
    return;
  }
  const double inv = 1.0 / static_cast<double>(n);
  const std::array<double, 3> m = {sum[0] * inv, sum[1] * inv, sum[2] * inv};
  Mat3 covariance;
  covariance(0, 0) = (products[0] * inv) - (m[0] * m[0]);
  covariance(0, 1) = (products[1] * inv) - (m[0] * m[1]);
  covariance(0, 2) = (products[2] * inv) - (m[0] * m[2]);
  covariance(1, 1) = (products[3] * inv) - (m[1] * m[1]);
  covariance(1, 2) = (products[4] * inv) - (m[1] * m[2]);
  covariance(2, 2) = (products[5] * inv) - (m[2] * m[2]);
  covariance(1, 0) = covariance(0, 1);
  covariance(2, 0) = covariance(0, 2);
  covariance(2, 1) = covariance(1, 2);
  Vec3 normal;
  if (!smallest_eigenvector(covariance, normal)) {
    return;
  }
  Voxel& v = voxels_[voxel_index_[(std::size_t{block} * kPreviewBlockVoxels) + local]];
  if (dot(normal, Vec3{v.view[0], v.view[1], v.view[2]}) < 0) {
    normal = -normal;
  }
  v.normal = {static_cast<float>(normal.x), static_cast<float>(normal.y),
              static_cast<float>(normal.z)};
}

void PreviewFusion::fill_block(std::uint32_t block, PreviewBlock& out) const {
  const double size = options_.voxel_mm;
  const std::array<std::int32_t, 3>& coord = blocks_[block].coord;
  out.coord = coord;
  out.voxels.clear();
  const std::size_t base = std::size_t{block} * kPreviewBlockVoxels;
  for_each_voxel(blocks_[block].occupied, [&](std::uint32_t local) {
    const Voxel& v = voxels_[voxel_index_[base + local]];
    const std::array<std::int64_t, 3> voxel = {
        (std::int64_t{coord[0]} * kPreviewBlockSide) + (local % kPreviewBlockSide),
        (std::int64_t{coord[1]} * kPreviewBlockSide) +
            ((local / kPreviewBlockSide) % kPreviewBlockSide),
        (std::int64_t{coord[2]} * kPreviewBlockSide) +
            (local / (kPreviewBlockSide * kPreviewBlockSide))};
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
    const std::size_t base = std::size_t{block} * kPreviewBlockVoxels;
    neighbours.fill(kUnknown);
    neighbours[kCentre] = block;
    VoxelMask touched{};
    std::swap(touched, blocks_[block].touched);
    for_each_voxel(touched, [&](std::uint32_t local) {
      Voxel& v = voxels_[voxel_index_[base + local]];
      if (v.weight >= kRefitGrowth * v.fitted_weight || v.normal == std::array<float, 3>{}) {
        v.fitted_weight = v.weight;
        fit_normal(block, neighbours, local);
      }
    });
    fill_block(block, out.blocks[b]);
    blocks_[block].dirty = false;
  }
  dirty_.clear();
  pending_reset_ = false;
  ++stats_.deltas;
  return true;
}

void PreviewFusion::clear() {
  table_.assign(kInitialSlots, Slot{kEmptyKey, 0});
  table_mask_ = kInitialSlots - 1;
  blocks_.clear();
  voxel_index_.clear();
  voxels_.clear();
  dirty_.clear();
  pending_reset_ = true;
  ++stats_.resets;
}

void PreviewFusion::snapshot(std::vector<PreviewBlock>& out) const {
  out.resize(blocks_.size());
  for (std::size_t b = 0; b < blocks_.size(); ++b) {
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
