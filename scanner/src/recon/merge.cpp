// Fragment merging (tiled), the outlier filter and the fragment correction payload
// (flowengine_scanner/finalize.h).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <numeric>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "../io/binary_io.h"
#include "flowengine_scanner/finalize.h"
#include "flowengine_scanner/fragments.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/preview.h"
#include "flowengine_scanner/voxel_grid.h"
#include "tiling.h"

namespace fe::scanner {
namespace {

using detail::check_end;
using detail::check_header;
using detail::KeyRange;
using detail::Reader;
using detail::Writer;

constexpr std::string_view kCorrectionMagic = "FEFC";
constexpr std::uint16_t kMaxSupport = 65535;
constexpr double kMinNormalCell = 0.5;

Status cancelled() {
  return {StatusCode::Cancelled, "cancelled"};
}

// Union-find over component labels.
std::uint32_t find_root(std::vector<std::uint32_t>& parent, std::uint32_t x) {
  while (parent[x] != x) {
    parent[x] = parent[parent[x]];
    x = parent[x];
  }
  return x;
}

// The voxels of one tile and its halo: records are averaged in the order they arrive, the
// normals are fitted on every voxel, the voxels of the tile's own blocks are emitted.
class MergeGrid {
 public:
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): voxel size, then line ratio.
  MergeGrid(double voxel_mm, double normal_line_ratio)
      : voxel_mm_(voxel_mm), normal_line_ratio_(normal_line_ratio) {}

  // Adds the records of `fragment` moved by `t` whose block passes `keep(block)`.
  template <typename Keep>
  void add(const Fragment& fragment, const RigidTransform& t, std::uint32_t tag, const Keep& keep) {
    const double inverse = 1.0 / voxel_mm_;
    for (const FragmentBlock& b : fragment.blocks) {
      for (const FragmentRecord& rec : b.records) {
        const DecodedRecord d = decode_record(rec, b.coord, fragment.voxel_mm);
        const Vec3 p = t.apply(d.position);
        VoxelCoord c;
        if (!voxel_of(p, inverse, c) || !keep(block_of(c))) {
          continue;
        }
        const Vec3 view = t.apply_direction(d.view);
        Voxel& v = grid_.at(c);
        const auto w = static_cast<float>(d.weight);
        v.weight += w;
        const float k = w / v.weight;
        const std::array<double, 3> o = {p.x - (static_cast<double>(c[0]) * voxel_mm_),
                                         p.y - (static_cast<double>(c[1]) * voxel_mm_),
                                         p.z - (static_cast<double>(c[2]) * voxel_mm_)};
        const std::array<double, 3> dv = {view.x, view.y, view.z};
        for (std::size_t i = 0; i < 3; ++i) {
          v.mean[i] += (static_cast<float>(o[i]) - v.mean[i]) * k;
          v.view[i] += static_cast<float>(dv[i]) * w;
        }
        if (v.last_fragment != tag) {
          v.last_fragment = tag;
          v.support = static_cast<std::uint16_t>(std::min<int>(v.support + 1, kMaxSupport));
        }
      }
    }
  }

  std::uint64_t voxel_count() const noexcept { return grid_.voxel_count(); }

  // Fits the normals and emits the blocks in `core` by ascending (z, y, x).
  Status emit(const KeyRange& core, CloudSink& sink, MergeStats& stats) {
    NormalGrid normals(std::max(kMinNormalCell, voxel_mm_), normal_line_ratio_);
    const auto& blocks = grid_.blocks();
    // Blocks in the order they were created, voxels by index: the order of the moments' sums.
    for (std::uint32_t b = 0; b < blocks.size(); ++b) {
      for_each_voxel(blocks[b].occupied, [&](std::uint32_t local) {
        normals.add(position(blocks[b].coord, local, grid_.voxels()[grid_.voxel_index(b, local)]));
      });
    }
    normals.fit();
    for (const std::uint32_t b : grid_.sorted_blocks()) {
      if (!core.contains(detail::order_key(blocks[b].coord))) {
        continue;
      }
      PreviewBlock out;
      out.coord = blocks[b].coord;
      for_each_voxel(blocks[b].occupied, [&](std::uint32_t local) {
        const Voxel& v = grid_.voxels()[grid_.voxel_index(b, local)];
        const Vec3 p = position(out.coord, local, v);
        PreviewVoxel pv;
        pv.index = static_cast<std::uint16_t>(local);
        pv.position = {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
        Vec3 n;
        if (normals.normal_at(p, n)) {
          if (dot(n, Vec3{v.view[0], v.view[1], v.view[2]}) < 0) {
            n = -n;
          }
          pv.normal = {static_cast<float>(n.x), static_cast<float>(n.y), static_cast<float>(n.z)};
          ++stats.with_normal;
        }
        pv.weight = v.weight;
        pv.frames = v.support;
        out.voxels.push_back(pv);
      });
      stats.voxels += out.voxels.size();
      FE_RETURN_IF_ERROR(sink.add_block(out));
    }
    return {};
  }

 private:
  struct Voxel {
    std::array<float, 3> mean{};
    std::array<float, 3> view{};
    float weight = 0;
    std::uint32_t last_fragment = 0;
    std::uint16_t support = 0;
  };

  Vec3 position(const BlockCoord& coord, std::uint32_t local, const Voxel& v) const {
    const VoxelCoord c = voxel_at(coord, local);
    return {(static_cast<double>(c[0]) * voxel_mm_) + v.mean[0],
            (static_cast<double>(c[1]) * voxel_mm_) + v.mean[1],
            (static_cast<double>(c[2]) * voxel_mm_) + v.mean[2]};
  }

  double voxel_mm_;
  double normal_line_ratio_;
  BlockGrid<Voxel> grid_;
};

// Blocks around a tile whose voxels can fall into the normal cells of the tile's voxels: a
// normal is fitted over 3 cells of max(0.5 mm, voxel) per axis, so voxels up to 2 cells
// plus a voxel (and one of float rounding) away count.
std::int64_t merge_halo_blocks(double voxel_mm) {
  const double cell = std::max(kMinNormalCell, voxel_mm);
  const auto reach = static_cast<std::int64_t>(std::ceil((2 * cell / voxel_mm) - 1e-9)) + 2;
  return (reach + kGridBlockSide - 1) / kGridBlockSide;
}

}  // namespace

std::vector<std::uint8_t> encode_fragment_correction(const FragmentCorrection& c) {
  Writer w;
  w.magic(kCorrectionMagic);
  w.u32(kFragmentCorrectionFormatVersion);
  w.u32(c.fragment_id);
  w.u32(c.index);
  w.u32(c.world_epoch);
  w.transform(c.corrected_from_world);
  return w.take();
}

Result<FragmentCorrection> decode_fragment_correction(const std::uint8_t* data, std::size_t size) {
  Reader r(data, size);
  FE_RETURN_IF_ERROR(
      check_header(r, kCorrectionMagic, kFragmentCorrectionFormatVersion, "fragment_correction"));
  FragmentCorrection c;
  c.fragment_id = r.u32();
  c.index = r.u32();
  c.world_epoch = r.u32();
  c.corrected_from_world = r.transform();
  FE_RETURN_IF_ERROR(check_end(r, "fragment_correction"));
  return c;
}

// ---- TiledMerge ----

struct TiledMerge::Impl {
  struct Entry {
    RigidTransform transform;
    // The blocks of its records (when it has any).
    BlockCoord lo{};
    BlockCoord hi{};
    bool any = false;
  };
  explicit Impl(double voxel) : voxel_mm(voxel) {}

  // Merges the fragments that meet `tile` and its halo, and emits the tile's blocks.
  Status merge_tile(const KeyRange& tile, std::int64_t halo, const MergeOptions& options,
                    const FragmentLoader& load, CloudSink& sink, const CancelCheck& cancel);

  double voxel_mm;
  std::vector<Entry> entries;
  // One "voxel" per block coordinate: the block's occupied voxels.
  BlockGrid<VoxelMask> census;
  std::uint64_t voxels = 0;
  MergeStats stats;
};

TiledMerge::TiledMerge(double voxel_mm) : impl_(std::make_unique<Impl>(voxel_mm)) {}
TiledMerge::TiledMerge(TiledMerge&& other) noexcept = default;
TiledMerge& TiledMerge::operator=(TiledMerge&& other) noexcept = default;
TiledMerge::~TiledMerge() = default;

double TiledMerge::voxel_mm() const noexcept {
  return impl_->voxel_mm;
}

std::uint64_t TiledMerge::voxel_count() const noexcept {
  return impl_->voxels;
}

std::uint64_t TiledMerge::block_count() const noexcept {
  return impl_->census.voxel_count();
}

const MergeStats& TiledMerge::stats() const noexcept {
  return impl_->stats;
}

void TiledMerge::add(const Fragment& fragment, const RigidTransform& corrected_from_world) {
  Impl& m = *impl_;
  const double inverse = 1.0 / m.voxel_mm;
  Impl::Entry entry;
  entry.transform = corrected_from_world;
  for (const FragmentBlock& b : fragment.blocks) {
    for (const FragmentRecord& rec : b.records) {
      const DecodedRecord d = decode_record(rec, b.coord, fragment.voxel_mm);
      VoxelCoord c;
      if (!voxel_of(corrected_from_world.apply(d.position), inverse, c)) {
        continue;
      }
      const BlockCoord block = block_of(c);
      VoxelMask& mask = m.census.at({block[0], block[1], block[2]});
      const std::uint32_t local = local_of(c, block);
      const std::uint64_t bit = std::uint64_t{1} << (local % 64);
      if ((mask[local / 64] & bit) == 0) {
        mask[local / 64] |= bit;
        ++m.voxels;
      }
      for (std::size_t k = 0; k < 3; ++k) {
        entry.lo[k] = entry.any ? std::min(entry.lo[k], block[k]) : block[k];
        entry.hi[k] = entry.any ? std::max(entry.hi[k], block[k]) : block[k];
      }
      entry.any = true;
      ++m.stats.records;
      m.stats.points += d.weight;
    }
  }
  m.entries.push_back(entry);
  ++m.stats.fragments;
}

Status TiledMerge::Impl::merge_tile(const KeyRange& tile, std::int64_t halo,
                                    const MergeOptions& options, const FragmentLoader& load,
                                    CloudSink& sink, const CancelCheck& cancel) {
  MergeGrid grid(voxel_mm, options.normal_line_ratio);
  // The membership of the last block asked (records come in runs of one block).
  std::uint64_t last_key = detail::kMaxOrderKey;
  bool last_keep = false;
  const auto keep = [&](const BlockCoord& block) {
    const std::uint64_t key = detail::order_key(block);
    if (key != last_key) {
      last_key = key;
      last_keep = detail::near_range(block, halo, halo, tile);
    }
    return last_keep;
  };
  for (std::size_t i = 0; i < entries.size(); ++i) {
    const Entry& e = entries[i];
    if (!e.any || !detail::box_near_range(e.lo, e.hi, halo, halo, tile)) {
      continue;
    }
    if (cancel && cancel()) {
      return cancelled();
    }
    Result<Fragment> fragment = load(i);
    FE_RETURN_IF_ERROR(fragment.status());
    ++stats.fragment_reads;
    grid.add(*fragment, e.transform, static_cast<std::uint32_t>(i + 1), keep);
  }
  stats.max_tile_voxels = std::max(stats.max_tile_voxels, grid.voxel_count());
  FE_RETURN_IF_ERROR(grid.emit(tile, sink, stats));
  ++stats.tiles;
  return {};
}

namespace {

std::uint64_t mask_voxels(const VoxelMask& mask) {
  std::uint64_t n = 0;
  for (std::uint64_t word : mask) {
    for (; word != 0; word &= word - 1) {
      ++n;
    }
  }
  return n;
}

}  // namespace

Status TiledMerge::run(const FragmentLoader& load, const MergeOptions& options, CloudSink& sink,
                       const CancelCheck& cancel) {
  Impl& m = *impl_;
  const std::int64_t halo = merge_halo_blocks(m.voxel_mm);
  const std::vector<KeyRange> tiles = detail::plan_tiles(detail::census_keys(m.census, mask_voxels),
                                                         options.tile_voxels, halo, halo);
  m.census = BlockGrid<VoxelMask>();
  for (const KeyRange& tile : tiles) {
    if (cancel && cancel()) {
      return cancelled();
    }
    FE_RETURN_IF_ERROR(m.merge_tile(tile, halo, options, load, sink, cancel));
  }
  return {};
}

// ---- CloudMerger ----

CloudMerger::CloudMerger(double voxel_mm) : merge_(voxel_mm) {}

void CloudMerger::add(const Fragment& fragment, const RigidTransform& corrected_from_world) {
  merge_.add(fragment, corrected_from_world);
  fragments_.push_back(fragment);
  stats_ = merge_.stats();
}

Cloud CloudMerger::finish(const MergeOptions& options) {
  CloudCollector out(merge_.voxel_mm());
  // In-memory fragments and sink: run() cannot fail.
  const Status status =
      merge_.run([this](std::size_t i) -> Result<Fragment> { return fragments_[i]; }, options, out);
  (void)status;
  stats_ = merge_.stats();
  merge_ = TiledMerge(merge_.voxel_mm());
  fragments_.clear();
  return std::move(out.cloud);
}

// ---- Outlier filter ----

Status validate_outlier_options(const OutlierOptions& options) {
  if (!(options.cell_mm > 0) || !std::isfinite(options.cell_mm)) {
    return invalid_argument_error("outlier filter: cell_mm must be positive");
  }
  if (std::isnan(options.min_component_fraction) || options.min_component_fraction < 0 ||
      options.min_component_fraction > 1) {
    return invalid_argument_error("outlier filter: min_component_fraction must be 0 .. 1");
  }
  return {};
}

VoxelCoord OutlierFilter::cell_coord(const BlockCoord& coord, std::uint32_t local) const {
  const VoxelCoord c = voxel_at(coord, local);
  const Vec3 centre{(static_cast<double>(c[0]) + 0.5) * voxel_mm_,
                    (static_cast<double>(c[1]) + 0.5) * voxel_mm_,
                    (static_cast<double>(c[2]) + 0.5) * voxel_mm_};
  VoxelCoord k;
  if (!voxel_of(centre, inverse_cell_, k)) {
    k = {0, 0, 0};
  }
  return k;
}

const OutlierFilter::Cell* OutlierFilter::cell_of(const BlockCoord& coord,
                                                  std::uint32_t local) const {
  return cells_.find(cell_coord(coord, local));
}

namespace {

// The union-find roots of a grid of cells whose `id`s are 0 .. n - 1: touching cells (half
// the 26-neighbourhood, the offsets after the centre (13) in z, y, x order, so each pair is
// linked once) share a root.
template <typename Grid>
std::vector<std::uint32_t> link_cells(const Grid& cells, std::size_t n) {
  std::vector<std::uint32_t> parent(n);
  std::iota(parent.begin(), parent.end(), 0U);
  const auto& blocks = cells.blocks();
  for (std::uint32_t b = 0; b < blocks.size(); ++b) {
    for_each_voxel(blocks[b].occupied, [&](std::uint32_t local) {
      const VoxelCoord c = voxel_at(blocks[b].coord, local);
      const std::uint32_t id = cells.voxels()[cells.voxel_index(b, local)].id;
      for (int d = 14; d < 27; ++d) {
        const auto* other =
            cells.find({c[0] + (d % 3) - 1, c[1] + ((d / 3) % 3) - 1, c[2] + (d / 9) - 1});
        if (other == nullptr) {
          continue;
        }
        const std::uint32_t ra = find_root(parent, id);
        const std::uint32_t rb = find_root(parent, other->id);
        if (ra != rb) {
          parent[std::max(ra, rb)] = std::min(ra, rb);
        }
      }
    });
  }
  return parent;
}

}  // namespace

Status OutlierFilter::count(CloudSource& in, const CancelCheck& cancel) {
  constexpr std::size_t kCancelBlocks = 4096;
  stats_ = OutlierStats{};
  cells_ = BlockGrid<Cell>();
  count_.clear();
  keep_.clear();
  voxel_mm_ = in.voxel_mm();
  inverse_cell_ = 1.0 / std::max(options_.cell_mm, voxel_mm_);
  PreviewBlock block;
  for (std::size_t i = 0; i < in.block_count(); ++i) {
    if (i % kCancelBlocks == 0 && cancel && cancel()) {
      return cancelled();
    }
    FE_RETURN_IF_ERROR(in.read_block(i, block));
    for (const PreviewVoxel& v : block.voxels) {
      bool created = false;
      Cell& cell = cells_.at(cell_coord(block.coord, v.index), &created);
      if (created) {
        cell.id = static_cast<std::uint32_t>(count_.size());
        count_.push_back(0);
      }
      ++count_[cell.id];
      ++stats_.input;
    }
  }
  const std::size_t n = count_.size();
  std::vector<std::uint32_t> parent = link_cells(cells_, n);
  // Component sizes in voxels.
  std::vector<std::uint64_t> size(n, 0);
  for (std::uint32_t i = 0; i < n; ++i) {
    size[find_root(parent, i)] += count_[i];
  }
  std::uint64_t largest = 0;
  for (std::size_t i = 0; i < n; ++i) {
    if (size[i] > 0) {
      ++stats_.components;
      largest = std::max(largest, size[i]);
    }
  }
  stats_.largest_component = largest;
  stats_.cells = n;
  const double keep_size = std::max(static_cast<double>(options_.min_component_voxels),
                                    options_.min_component_fraction * static_cast<double>(largest));
  for (std::size_t i = 0; i < n; ++i) {
    if (size[i] > 0 && static_cast<double>(size[i]) < keep_size) {
      stats_.largest_removed_component = std::max(stats_.largest_removed_component, size[i]);
    }
  }
  keep_.assign(n, false);
  for (std::uint32_t i = 0; i < n; ++i) {
    keep_[i] = !(static_cast<double>(size[find_root(parent, i)]) < keep_size);
    stats_.kept += keep_[i] ? count_[i] : 0;
  }
  stats_.removed = stats_.input - stats_.kept;
  return {};
}

bool OutlierFilter::keep_block(const PreviewBlock& block, PreviewBlock& out, std::uint64_t& voxel,
                               std::vector<std::uint64_t>* keep) const {
  out.coord = block.coord;
  out.voxels.clear();
  for (const PreviewVoxel& v : block.voxels) {
    const Cell* cell = cell_of(block.coord, v.index);
    if (cell == nullptr) {
      return false;
    }
    if (keep_[cell->id]) {
      out.voxels.push_back(v);
      if (keep != nullptr && voxel < stats_.input) {
        (*keep)[voxel / 64] |= std::uint64_t{1} << (voxel % 64);
      }
    }
    ++voxel;
  }
  return true;
}

Status OutlierFilter::filter(CloudSource& in, CloudSink& out, const CancelCheck& cancel,
                             std::vector<std::uint64_t>* keep) {
  constexpr std::size_t kCancelBlocks = 4096;
  const auto mismatch = [] {
    return Status{StatusCode::DataLoss, "outlier filter: the cloud changed between its passes"};
  };
  if (in.voxel_mm() != voxel_mm_) {
    return mismatch();
  }
  std::uint64_t kept = 0;
  std::uint64_t voxel = 0;
  if (keep != nullptr) {
    keep->assign((stats_.input + 63) / 64, 0);
  }
  PreviewBlock block;
  PreviewBlock out_block;
  for (std::size_t i = 0; i < in.block_count(); ++i) {
    if (i % kCancelBlocks == 0 && cancel && cancel()) {
      return cancelled();
    }
    FE_RETURN_IF_ERROR(in.read_block(i, block));
    if (!keep_block(block, out_block, voxel, keep)) {
      return mismatch();
    }
    if (!out_block.voxels.empty()) {
      kept += out_block.voxels.size();
      FE_RETURN_IF_ERROR(out.add_block(out_block));
    }
  }
  return kept == stats_.kept && voxel == stats_.input ? Status{} : mismatch();
}

Cloud filter_outliers(const Cloud& in, const OutlierOptions& options, OutlierStats& stats) {
  OutlierFilter filter(options);
  CloudView view(in);
  CloudCollector out(in.voxel_mm);
  // In-memory source and sink: neither pass can fail.
  Status status = filter.count(view);
  if (status.ok()) {
    status = filter.filter(view, out);
  }
  (void)status;
  stats = filter.stats();
  return std::move(out.cloud);
}

}  // namespace fe::scanner
