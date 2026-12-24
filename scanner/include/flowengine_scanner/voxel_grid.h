// The sparse block grid shared by preview fusion, fragment fusion, fragment merging, the
// outlier filter and the mesher.
//
// Voxels of an arbitrary size are grouped into blocks of kGridBlockSide^3; blocks live in an
// open-addressing hash (linear probing) keyed by their packed block coordinate
// (grid_block_key(), 21 bits per axis). Each block holds a dense index of its 512 voxels and an
// occupancy mask, so a voxel costs one block lookup and one array access. Voxel coordinates are
// kept within +-2^20 (block coordinates within +-2^17).
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "flowengine_scanner/math.h"

namespace fe::scanner {

inline constexpr std::int32_t kGridBlockSide = 8;
inline constexpr std::uint32_t kGridBlockVoxels = 512;
inline constexpr std::uint32_t kNoIndex = 0xFFFFFFFFU;
inline constexpr double kMaxGridCoord = 1048576.0;

using BlockCoord = std::array<std::int32_t, 3>;
using VoxelCoord = std::array<std::int64_t, 3>;
// One bit per voxel of a block.
using VoxelMask = std::array<std::uint64_t, kGridBlockVoxels / 64>;

// Packed key of a block coordinate: each axis biased by 2^20 into 21 bits.
inline std::uint64_t grid_block_key(const BlockCoord& coord) noexcept {
  constexpr std::uint64_t kBias = std::uint64_t{1} << 20U;
  constexpr std::uint64_t kMask = (std::uint64_t{1} << 21U) - 1;
  constexpr unsigned kBits = 21;
  const auto pack = [](std::int32_t c) {
    return (static_cast<std::uint64_t>(static_cast<std::int64_t>(c)) + kBias) & kMask;
  };
  return pack(coord[0]) | (pack(coord[1]) << kBits) | (pack(coord[2]) << (2 * kBits));
}

inline std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept {
  const std::int64_t q = a / b;
  return (a % b != 0 && a < 0) ? q - 1 : q;
}

// The voxel of world point `w` for voxels of 1 / `inverse` mm; false when it is out of range
// (or not finite).
inline bool voxel_of(Vec3 w, double inverse, VoxelCoord& v) noexcept {
  const double fx = std::floor(w.x * inverse);
  const double fy = std::floor(w.y * inverse);
  const double fz = std::floor(w.z * inverse);
  if (!(std::fabs(fx) < kMaxGridCoord) || !(std::fabs(fy) < kMaxGridCoord) ||
      !(std::fabs(fz) < kMaxGridCoord)) {
    return false;
  }
  v = {static_cast<std::int64_t>(fx), static_cast<std::int64_t>(fy), static_cast<std::int64_t>(fz)};
  return true;
}

inline BlockCoord block_of(const VoxelCoord& v) noexcept {
  return {static_cast<std::int32_t>(floor_div(v[0], kGridBlockSide)),
          static_cast<std::int32_t>(floor_div(v[1], kGridBlockSide)),
          static_cast<std::int32_t>(floor_div(v[2], kGridBlockSide))};
}

// x + 8 y + 64 z within the block.
inline std::uint32_t local_of(const VoxelCoord& v, const BlockCoord& b) noexcept {
  constexpr std::int64_t kSide = kGridBlockSide;
  return static_cast<std::uint32_t>((v[0] - (b[0] * kSide)) + (kSide * (v[1] - (b[1] * kSide))) +
                                    (kSide * kSide * (v[2] - (b[2] * kSide))));
}

inline VoxelCoord voxel_at(const BlockCoord& b, std::uint32_t local) noexcept {
  constexpr std::int64_t kSide = kGridBlockSide;
  return {(b[0] * kSide) + (local % kGridBlockSide),
          (b[1] * kSide) + ((local / kGridBlockSide) % kGridBlockSide),
          (b[2] * kSide) + (local / (kGridBlockSide * kGridBlockSide))};
}

inline std::uint32_t trailing_zeros(std::uint64_t bits) noexcept {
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
template <typename F>
void for_each_voxel(const VoxelMask& mask, const F& f) {
  constexpr std::uint32_t kBits = 64;
  for (std::uint32_t word = 0; word < mask.size(); ++word) {
    std::uint64_t bits = mask[word];
    while (bits != 0) {
      f((word * kBits) + trailing_zeros(bits));
      bits &= bits - 1;
    }
  }
}

inline void set_bit(VoxelMask& mask, std::uint32_t local) noexcept {
  mask[local / 64] |= std::uint64_t{1} << (local % 64);
}

// Normal of a point neighbourhood from its covariance `a` (symmetric): the eigenvector of the
// smallest eigenvalue, by the closed-form eigenvalues of a symmetric 3 x 3 matrix and the
// largest cross product of two rows of a - lambda I. False when the neighbourhood is close to
// a line (second eigenvalue below line_ratio times the first) or a point.
bool smallest_eigenvector(const Mat3& a, Vec3& out, double line_ratio = 0.01) noexcept;

// Sparse block grid of `Voxel`s (default-constructible).
template <typename Voxel>
class BlockGrid {
 public:
  struct Block {
    BlockCoord coord{};
    VoxelMask occupied{};
  };

  BlockGrid() { clear(); }

  void clear() {
    table_.assign(kInitialSlots, Slot{kEmptyKey, 0});
    mask_ = kInitialSlots - 1;
    blocks_.clear();
    index_.clear();
    voxels_.clear();
  }

  // Block index of a block coordinate, or kNoIndex.
  std::uint32_t find_block(const BlockCoord& coord) const {
    const std::uint64_t key = grid_block_key(coord);
    for (std::size_t s = mix(key) & mask_;; s = (s + 1) & mask_) {
      if (table_[s].key == key) {
        return table_[s].block;
      }
      if (table_[s].key == kEmptyKey) {
        return kNoIndex;
      }
    }
  }

  std::uint32_t find_or_add_block(const BlockCoord& coord) {
    const std::uint64_t key = grid_block_key(coord);
    std::size_t s = mix(key) & mask_;
    for (;; s = (s + 1) & mask_) {
      if (table_[s].key == key) {
        return table_[s].block;
      }
      if (table_[s].key == kEmptyKey) {
        break;
      }
    }
    const auto block = static_cast<std::uint32_t>(blocks_.size());
    blocks_.push_back(Block{coord, {}});
    index_.resize(index_.size() + kGridBlockVoxels, kNoIndex);
    table_[s] = Slot{key, block};
    if (blocks_.size() * 2 > table_.size()) {
      grow();
    }
    return block;
  }

  // Voxel index of voxel `local` of `block`, or kNoIndex.
  std::uint32_t voxel_index(std::uint32_t block, std::uint32_t local) const noexcept {
    return index_[(std::size_t{block} * kGridBlockVoxels) + local];
  }
  // Voxel `local` of `block`, created (default value) when absent; `created` says which.
  Voxel& voxel(std::uint32_t block, std::uint32_t local, bool* created = nullptr) {
    std::uint32_t& index = index_[(std::size_t{block} * kGridBlockVoxels) + local];
    const bool fresh = index == kNoIndex;
    if (fresh) {
      index = static_cast<std::uint32_t>(voxels_.size());
      voxels_.emplace_back();
      set_bit(blocks_[block].occupied, local);
    }
    if (created != nullptr) {
      *created = fresh;
    }
    return voxels_[index];
  }
  // The voxel at a voxel coordinate, or nullptr.
  const Voxel* find(const VoxelCoord& v) const {
    const BlockCoord b = block_of(v);
    const std::uint32_t block = find_block(b);
    if (block == kNoIndex) {
      return nullptr;
    }
    const std::uint32_t index = voxel_index(block, local_of(v, b));
    return index == kNoIndex ? nullptr : &voxels_[index];
  }
  Voxel* find(const VoxelCoord& v) {
    return const_cast<Voxel*>(std::as_const(*this).find(v));  // NOLINT(*-const-cast)
  }
  Voxel& at(const VoxelCoord& v, bool* created = nullptr) {
    const BlockCoord b = block_of(v);
    return voxel(find_or_add_block(b), local_of(v, b), created);
  }

  const std::vector<Block>& blocks() const noexcept { return blocks_; }
  const std::vector<Voxel>& voxels() const noexcept { return voxels_; }
  std::vector<Voxel>& voxels() noexcept { return voxels_; }
  std::size_t block_count() const noexcept { return blocks_.size(); }
  std::size_t voxel_count() const noexcept { return voxels_.size(); }

  // Block indices sorted by block coordinate (z, y, x): a deterministic output order.
  std::vector<std::uint32_t> sorted_blocks() const;

 private:
  struct Slot {
    std::uint64_t key = 0;
    std::uint32_t block = 0;
  };
  static constexpr std::uint64_t kEmptyKey = ~std::uint64_t{0};
  static constexpr std::size_t kInitialSlots = 1024;

  // Hash of a block key (its low bits pick the table slot).
  static std::size_t mix(std::uint64_t key) noexcept {
    constexpr std::uint64_t kMultiplier = 0x9E3779B97F4A7C15ULL;
    constexpr unsigned kShift = 32;
    std::uint64_t h = key * kMultiplier;
    h ^= h >> kShift;
    return static_cast<std::size_t>(h);
  }

  void grow() {
    std::vector<Slot> old = std::move(table_);
    table_.assign(old.size() * 2, Slot{kEmptyKey, 0});
    mask_ = table_.size() - 1;
    for (const Slot& slot : old) {
      if (slot.key == kEmptyKey) {
        continue;
      }
      std::size_t s = mix(slot.key) & mask_;
      while (table_[s].key != kEmptyKey) {
        s = (s + 1) & mask_;
      }
      table_[s] = slot;
    }
  }

  std::vector<Slot> table_;
  std::size_t mask_ = 0;
  std::vector<Block> blocks_;
  // kGridBlockVoxels voxel indices (kNoIndex when empty) per block.
  std::vector<std::uint32_t> index_;
  std::vector<Voxel> voxels_;
};

template <typename Voxel>
std::vector<std::uint32_t> BlockGrid<Voxel>::sorted_blocks() const {
  std::vector<std::uint32_t> order(blocks_.size());
  for (std::size_t i = 0; i < order.size(); ++i) {
    order[i] = static_cast<std::uint32_t>(i);
  }
  std::sort(order.begin(), order.end(), [this](std::uint32_t a, std::uint32_t b) {
    const BlockCoord& ca = blocks_[a].coord;
    const BlockCoord& cb = blocks_[b].coord;
    return std::array<std::int32_t, 3>{ca[2], ca[1], ca[0]} <
           std::array<std::int32_t, 3>{cb[2], cb[1], cb[0]};
  });
  return order;
}

// Point moments of a cell, relative to its corner: count, sums and sums of products.
struct Moments {
  double n = 0;
  std::array<double, 3> sum{};
  // xx, xy, xz, yy, yz, zz.
  std::array<double, 6> products{};

  void add(Vec3 p) noexcept {
    n += 1;
    sum[0] += p.x;
    sum[1] += p.y;
    sum[2] += p.z;
    products[0] += p.x * p.x;
    products[1] += p.x * p.y;
    products[2] += p.x * p.z;
    products[3] += p.y * p.y;
    products[4] += p.y * p.z;
    products[5] += p.z * p.z;
  }
  // Adds `o` whose coordinates are relative to a corner `shift` mm from this one's.
  void add_shifted(const Moments& o, Vec3 shift) noexcept;
  // The smallest-eigenvalue direction of the covariance; false with fewer than `min_samples`
  // points or a line-like (or point-like) spread (smallest_eigenvector's `line_ratio`).
  bool normal(Vec3& out, double min_samples, double line_ratio = 0.01) const noexcept;
};

// Normals of a point set through a grid of point moments at `cell_mm`: a point's normal is the
// smallest-eigenvalue direction of the points within its cell and the 26 neighbouring cells
// (the P4 preview fit when the points are the voxel means of a grid of the same size). A
// neighbourhood whose second eigenvalue is below `line_ratio` times the largest gets no normal.
class NormalGrid {
 public:
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): cell size, then line ratio.
  explicit NormalGrid(double cell_mm, double line_ratio = 0.01)
      : cell_(cell_mm), inverse_(1.0 / cell_mm), line_ratio_(line_ratio) {}

  void add(Vec3 p) {
    VoxelCoord c;
    if (voxel_of(p, inverse_, c)) {
      grid_.at(c).moments.add(p - corner(c));
    }
  }
  // Fits every cell's normal (call once after the last add()).
  void fit();
  // The unoriented normal at `p`; false when its cell has none.
  bool normal_at(Vec3 p, Vec3& out) const {
    VoxelCoord c;
    if (!voxel_of(p, inverse_, c)) {
      return false;
    }
    const Cell* cell = grid_.find(c);
    if (cell == nullptr || !cell->has_normal) {
      return false;
    }
    out = cell->normal;
    return true;
  }

 private:
  struct Cell {
    Moments moments;
    Vec3 normal;
    bool has_normal = false;
  };
  Vec3 corner(const VoxelCoord& c) const {
    return {static_cast<double>(c[0]) * cell_, static_cast<double>(c[1]) * cell_,
            static_cast<double>(c[2]) * cell_};
  }

  double cell_;
  double inverse_;
  double line_ratio_;
  BlockGrid<Cell> grid_;
};

}  // namespace fe::scanner
