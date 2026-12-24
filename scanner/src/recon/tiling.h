// Tiles of the out-of-core Finalize (flowengine_scanner/finalize.h): runs of consecutive
// block coordinates in (z, y, x) order. Internal to fe_scanner.
#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>

#include "flowengine_scanner/voxel_grid.h"

namespace fe::scanner::detail {

// Key of a block coordinate whose order is the (z, y, x) order: 21 bits per axis, biased by
// 2^20 (block coordinates stay within +-2^17).
inline std::uint64_t order_key(const BlockCoord& c) noexcept {
  constexpr std::int64_t kBias = std::int64_t{1} << 20U;
  constexpr std::uint64_t kMask = (std::uint64_t{1} << 21U) - 1;
  const auto pack = [](std::int32_t v) {
    return static_cast<std::uint64_t>(static_cast<std::int64_t>(v) + kBias) & kMask;
  };
  return (pack(c[2]) << 42U) | (pack(c[1]) << 21U) | pack(c[0]);
}

inline constexpr std::uint64_t kMaxOrderKey = (std::uint64_t{1} << 63U) - 1;

// The (z, y, x) tuple of a key (keys between two block coordinates decode to the tuples
// between them).
inline std::array<std::int64_t, 3> order_tuple(std::uint64_t key) noexcept {
  constexpr std::int64_t kBias = std::int64_t{1} << 20U;
  constexpr std::uint64_t kMask = (std::uint64_t{1} << 21U) - 1;
  return {static_cast<std::int64_t>((key >> 42U) & kMask) - kBias,
          static_cast<std::int64_t>((key >> 21U) & kMask) - kBias,
          static_cast<std::int64_t>(key & kMask) - kBias};
}

// Block keys first .. last (inclusive).
struct KeyRange {
  std::uint64_t first = 0;
  std::uint64_t last = kMaxOrderKey;

  bool contains(std::uint64_t key) const noexcept { return key >= first && key <= last; }
};

// True when some (z, y, x) tuple of the box lo .. hi (inclusive per axis) lies between a and
// b in lexicographic order, from axis d on, with the tuple equal to a (tight_a) or b (tight_b)
// on the axes before d. At most 3 levels deep.
// NOLINTNEXTLINE(misc-no-recursion)
inline bool box_meets(const std::array<std::int64_t, 3>& lo, const std::array<std::int64_t, 3>& hi,
                      const std::array<std::int64_t, 3>& a, const std::array<std::int64_t, 3>& b,
                      std::size_t d, bool tight_a, bool tight_b) noexcept {
  if (d == 3) {
    return true;
  }
  const std::int64_t l = tight_a ? std::max(lo[d], a[d]) : lo[d];
  const std::int64_t u = tight_b ? std::min(hi[d], b[d]) : hi[d];
  if (l > u) {
    return false;
  }
  // A value strictly between the bounds frees the remaining axes.
  const bool at_a = tight_a && l == a[d];
  const bool at_b = tight_b && u == b[d];
  const std::int64_t bound_values =
      (at_a ? 1 : 0) + (at_b ? 1 : 0) - (at_a && at_b && l == u ? 1 : 0);
  if (u - l + 1 > bound_values) {
    return true;
  }
  return (at_a && box_meets(lo, hi, a, b, d + 1, true, tight_b && a[d] == b[d])) ||
         (at_b && box_meets(lo, hi, a, b, d + 1, tight_a && a[d] == b[d], true));
}

// True when a block within `radius_low` below and `radius_high` above `c` (per axis) has its
// key in `range`.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): radius below, then above.
inline bool near_range(const BlockCoord& c, std::int64_t radius_low, std::int64_t radius_high,
                       const KeyRange& range) noexcept {
  const std::uint64_t key = order_key(c);
  if (range.contains(key)) {
    return true;
  }
  const std::array<std::int64_t, 3> lo = {c[2] - radius_low, c[1] - radius_low, c[0] - radius_low};
  const std::array<std::int64_t, 3> hi = {c[2] + radius_high, c[1] + radius_high,
                                          c[0] + radius_high};
  return box_meets(lo, hi, order_tuple(range.first), order_tuple(range.last), 0, true, true);
}

// The same for the box lo .. hi (block coordinates, inclusive) grown by the radii.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): box low, high; radius below, above.
inline bool box_near_range(const BlockCoord& lo, const BlockCoord& hi, std::int64_t radius_low,
                           std::int64_t radius_high, const KeyRange& range) noexcept {
  const std::array<std::int64_t, 3> l = {lo[2] - radius_low, lo[1] - radius_low,
                                         lo[0] - radius_low};
  const std::array<std::int64_t, 3> h = {hi[2] + radius_high, hi[1] + radius_high,
                                         hi[0] + radius_high};
  return box_meets(l, h, order_tuple(range.first), order_tuple(range.last), 0, true, true);
}

// Cuts sorted (key, weight) pairs into ranges from one key to a later one that together
// contain every key; the key space between two ranges holds no key (budget 0: one range of
// the whole key space). A range holds the keys c with near_range(c, radius_low, radius_high,
// range), counting the empty key space inside it; a range's held weight stays within
// `budget` unless the keys a single key adds already exceed it.
class TilePlanner {
 public:
  using Keys = std::vector<std::pair<std::uint64_t, std::uint64_t>>;

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): radius below, then above.
  TilePlanner(const Keys& keys, std::int64_t radius_low, std::int64_t radius_high)
      : keys_(&keys), low_(radius_low), high_(radius_high), stamp_(keys.size(), 0) {}

  std::vector<KeyRange> plan(std::uint64_t budget) {
    const Keys& keys = *keys_;
    std::vector<KeyRange> tiles(1);
    if (budget == 0 || keys.empty()) {
      return tiles;
    }
    // Each step extends the last range by the key space after the previous key up to the
    // next one; a step that would exceed the budget starts a new range at the next key.
    tiles.back().first = keys.front().first;
    std::uint64_t weight = 0;
    for (std::size_t i = 0; i < keys.size(); ++i) {
      collect(i == 0 ? keys[i].first : keys[i - 1].first + 1, keys[i].first);
      auto tile = static_cast<std::uint32_t>(tiles.size());
      std::uint64_t added = added_weight(tile);
      if (weight > 0 && weight + added > budget) {
        tiles.back().last = keys[i - 1].first;
        tiles.push_back(KeyRange{keys[i].first, kMaxOrderKey});
        tile = static_cast<std::uint32_t>(tiles.size());
        collect(keys[i].first, keys[i].first);
        weight = 0;
        added = added_weight(tile);
      }
      for (const std::size_t j : near_) {
        stamp_[j] = tile;
      }
      weight += added;
    }
    tiles.back().last = keys.back().first;
    return tiles;
  }

 private:
  static std::uint64_t key_at(std::int64_t z, std::int64_t y, std::int64_t x) {
    const auto clamp = [](std::int64_t v) {
      return static_cast<std::int32_t>(std::min(std::max(v, kLow), kHigh));
    };
    return order_key({clamp(x), clamp(y), clamp(z)});
  }

  // The weight of the keys collected that tile `tile` does not hold yet.
  std::uint64_t added_weight(std::uint32_t tile) const {
    std::uint64_t added = 0;
    for (const std::size_t j : near_) {
      added += stamp_[j] == tile ? 0 : (*keys_)[j].second;
    }
    return added;
  }

  // The keys in from .. to whose neighbourhood meets the key space a .. b.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): first key, then last.
  void scan(std::uint64_t from, std::uint64_t to, const std::array<std::int64_t, 3>& a,
            const std::array<std::int64_t, 3>& b) {
    const Keys& keys = *keys_;
    auto it = std::lower_bound(keys.begin(), keys.end(),
                               std::pair<std::uint64_t, std::uint64_t>{from, 0});
    for (; it != keys.end() && it->first <= to; ++it) {
      const std::array<std::int64_t, 3> c = order_tuple(it->first);
      const std::array<std::int64_t, 3> lo = {c[0] - low_, c[1] - low_, c[2] - low_};
      const std::array<std::int64_t, 3> hi = {c[0] + high_, c[1] + high_, c[2] + high_};
      if (box_meets(lo, hi, a, b, 0, true, true)) {
        near_.push_back(static_cast<std::size_t>(it - keys.begin()));
      }
    }
  }

  // near_: the keys whose neighbourhood meets the key space first .. last. Candidates lie
  // within the radii of it per axis, in runs of consecutive keys.
  void collect(std::uint64_t first, std::uint64_t last) {
    near_.clear();
    const std::array<std::int64_t, 3> a = order_tuple(first);
    const std::array<std::int64_t, 3> b = order_tuple(last);
    if (a[0] != b[0]) {
      scan(key_at(a[0] - high_, kLow, kLow), key_at(b[0] + low_, kHigh, kHigh), a, b);
      return;
    }
    for (std::int64_t z = a[0] - high_; z <= a[0] + low_; ++z) {
      if (a[1] != b[1]) {
        scan(key_at(z, a[1] - high_, kLow), key_at(z, b[1] + low_, kHigh), a, b);
        continue;
      }
      for (std::int64_t y = a[1] - high_; y <= a[1] + low_; ++y) {
        scan(key_at(z, y, a[2] - high_), key_at(z, y, b[2] + low_), a, b);
      }
    }
  }

  static constexpr std::int64_t kLow = -(std::int64_t{1} << 20U);
  static constexpr std::int64_t kHigh = (std::int64_t{1} << 20U) - 1;

  const Keys* keys_;
  std::int64_t low_;
  std::int64_t high_;
  // stamp_[i]: the number of the last tile that holds key i (0: none).
  std::vector<std::uint32_t> stamp_;
  std::vector<std::size_t> near_;
};

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): radius below, then above.
inline std::vector<KeyRange> plan_tiles(const TilePlanner::Keys& keys, std::uint64_t budget,
                                        std::int64_t radius_low, std::int64_t radius_high) {
  return TilePlanner(keys, radius_low, radius_high).plan(budget);
}

// The (key, weight) pairs of a census: a grid whose "voxels" are block coordinates, sorted by
// key; `weight(cell)` gives a block's weight.
template <typename Cell, typename Weight>
std::vector<std::pair<std::uint64_t, std::uint64_t>> census_keys(const BlockGrid<Cell>& grid,
                                                                 const Weight& weight) {
  std::vector<std::pair<std::uint64_t, std::uint64_t>> keys;
  keys.reserve(grid.voxel_count());
  const auto& blocks = grid.blocks();
  for (std::uint32_t b = 0; b < blocks.size(); ++b) {
    for_each_voxel(blocks[b].occupied, [&](std::uint32_t local) {
      const VoxelCoord c = voxel_at(blocks[b].coord, local);
      const BlockCoord block = {static_cast<std::int32_t>(c[0]), static_cast<std::int32_t>(c[1]),
                                static_cast<std::int32_t>(c[2])};
      keys.emplace_back(order_key(block), weight(grid.voxels()[grid.voxel_index(b, local)]));
    });
  }
  std::sort(keys.begin(), keys.end());
  return keys;
}

}  // namespace fe::scanner::detail
