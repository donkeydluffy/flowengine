// Fragment merging, the outlier filter and the Finalize payloads
// (flowengine_scanner/finalize.h).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <numeric>
#include <string>
#include <string_view>
#include <unordered_set>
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

namespace fe::scanner {
namespace {

using detail::check_end;
using detail::check_header;
using detail::Reader;
using detail::Writer;

constexpr std::string_view kCorrectionMagic = "FEFC";
constexpr std::string_view kCloudMagic = "FECL";
constexpr std::size_t kCloudVoxelBytes = 32;
constexpr std::size_t kCloudBlockHeaderBytes = 16;
constexpr std::int32_t kMaxBlockCoord = 1 << 17;
constexpr std::uint16_t kMaxSupport = 65535;

void put_f32(Writer& w, float f) {
  std::uint32_t bits = 0;
  std::memcpy(&bits, &f, sizeof bits);
  w.u32(bits);
}

float get_f32(Reader& r) {
  const std::uint32_t bits = r.u32();
  float f = 0;
  std::memcpy(&f, &bits, sizeof f);
  return f;
}

// Union-find over component labels.
std::uint32_t find_root(std::vector<std::uint32_t>& parent, std::uint32_t x) {
  while (parent[x] != x) {
    parent[x] = parent[parent[x]];
    x = parent[x];
  }
  return x;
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

std::size_t Cloud::voxel_count() const noexcept {
  std::size_t n = 0;
  for (const PreviewBlock& b : blocks) {
    n += b.voxels.size();
  }
  return n;
}

std::vector<std::uint8_t> encode_cloud(const Cloud& cloud) {
  Writer w;
  w.reserve(20 + (cloud.blocks.size() * kCloudBlockHeaderBytes) +
            (cloud.voxel_count() * kCloudVoxelBytes));
  w.magic(kCloudMagic);
  w.u32(kCloudFormatVersion);
  w.f64(cloud.voxel_mm);
  w.u32(static_cast<std::uint32_t>(cloud.blocks.size()));
  for (const PreviewBlock& b : cloud.blocks) {
    w.i32(b.coord[0]);
    w.i32(b.coord[1]);
    w.i32(b.coord[2]);
    w.u32(static_cast<std::uint32_t>(b.voxels.size()));
    for (const PreviewVoxel& v : b.voxels) {
      w.u32(static_cast<std::uint32_t>(v.index) | (static_cast<std::uint32_t>(v.frames) << 16U));
      for (const float f : v.position) {
        put_f32(w, f);
      }
      for (const float f : v.normal) {
        put_f32(w, f);
      }
      put_f32(w, v.weight);
    }
  }
  return w.take();
}

namespace {

Status decode_cloud_block(Reader& r, PreviewBlock& b) {
  b.coord = {r.i32(), r.i32(), r.i32()};
  const std::uint32_t count = r.u32();
  if (!r.ok() || count == 0 || count > kGridBlockVoxels ||
      count > r.remaining() / kCloudVoxelBytes) {
    return invalid_argument_error("cloud: bad voxel count");
  }
  for (const std::int32_t c : b.coord) {
    if (c < -kMaxBlockCoord || c >= kMaxBlockCoord) {
      return invalid_argument_error("cloud: block coordinate out of range");
    }
  }
  b.voxels.resize(count);
  int previous = -1;
  for (PreviewVoxel& v : b.voxels) {
    const std::uint32_t head = r.u32();
    v.index = static_cast<std::uint16_t>(head & 0xFFFFU);
    v.frames = static_cast<std::uint16_t>(head >> 16U);
    for (float& f : v.position) {
      f = get_f32(r);
    }
    for (float& f : v.normal) {
      f = get_f32(r);
    }
    v.weight = get_f32(r);
    if (v.index >= kGridBlockVoxels || static_cast<int>(v.index) <= previous) {
      return invalid_argument_error("cloud: voxel indices not increasing");
    }
    previous = v.index;
  }
  return {};
}

}  // namespace

Result<Cloud> decode_cloud(const std::uint8_t* data, std::size_t size) {
  Reader r(data, size);
  FE_RETURN_IF_ERROR(check_header(r, kCloudMagic, kCloudFormatVersion, "cloud"));
  Cloud cloud;
  cloud.voxel_mm = r.f64();
  const std::uint32_t blocks = r.u32();
  if (!r.ok() || !(cloud.voxel_mm > 0) || blocks > r.remaining() / kCloudBlockHeaderBytes) {
    return invalid_argument_error("cloud: bad header");
  }
  cloud.blocks.resize(blocks);
  for (PreviewBlock& b : cloud.blocks) {
    FE_RETURN_IF_ERROR(decode_cloud_block(r, b));
  }
  FE_RETURN_IF_ERROR(check_end(r, "cloud"));
  return cloud;
}

// ---- CloudMerger ----

CloudMerger::CloudMerger(double voxel_mm) : voxel_mm_(voxel_mm) {}

void CloudMerger::add(const Fragment& fragment, const RigidTransform& corrected_from_world) {
  const double inverse = 1.0 / voxel_mm_;
  const std::uint32_t tag = static_cast<std::uint32_t>(stats_.fragments) + 1;
  for (const FragmentBlock& b : fragment.blocks) {
    for (const FragmentRecord& rec : b.records) {
      const DecodedRecord d = decode_record(rec, b.coord, fragment.voxel_mm);
      const Vec3 p = corrected_from_world.apply(d.position);
      const Vec3 view = corrected_from_world.apply_direction(d.view);
      VoxelCoord c;
      if (!voxel_of(p, inverse, c)) {
        continue;
      }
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
      ++stats_.records;
      stats_.points += d.weight;
    }
  }
  ++stats_.fragments;
}

Cloud CloudMerger::finish() {
  constexpr double kMinNormalCell = 0.5;
  NormalGrid normals(std::max(kMinNormalCell, voxel_mm_));
  const auto& blocks = grid_.blocks();
  const auto position = [this](const BlockCoord& coord, std::uint32_t local, const Voxel& v) {
    const VoxelCoord c = voxel_at(coord, local);
    return Vec3{(static_cast<double>(c[0]) * voxel_mm_) + v.mean[0],
                (static_cast<double>(c[1]) * voxel_mm_) + v.mean[1],
                (static_cast<double>(c[2]) * voxel_mm_) + v.mean[2]};
  };
  for (std::uint32_t b = 0; b < blocks.size(); ++b) {
    for_each_voxel(blocks[b].occupied, [&](std::uint32_t local) {
      normals.add(position(blocks[b].coord, local, grid_.voxels()[grid_.voxel_index(b, local)]));
    });
  }
  normals.fit();
  Cloud cloud;
  cloud.voxel_mm = voxel_mm_;
  for (const std::uint32_t b : grid_.sorted_blocks()) {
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
        ++stats_.with_normal;
      }
      pv.weight = v.weight;
      pv.frames = v.support;
      out.voxels.push_back(pv);
    });
    cloud.blocks.push_back(std::move(out));
  }
  stats_.voxels = grid_.voxel_count();
  grid_.clear();
  return cloud;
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

namespace {

// Cells of the outlier filter holding at least one voxel centre: their coordinates, voxel
// counts and the cell of each voxel (in cloud order).
struct OutlierCells {
  struct Cell {
    std::uint32_t id = 0;
  };
  BlockGrid<Cell> grid;
  std::vector<VoxelCoord> coords;
  std::vector<std::uint32_t> count;
  std::vector<std::uint32_t> cell_of_voxel;
};

void bin_cells(const Cloud& in, double cell, OutlierCells& cells) {
  const double inverse = 1.0 / cell;
  cells.cell_of_voxel.reserve(in.voxel_count());
  for (const PreviewBlock& b : in.blocks) {
    for (const PreviewVoxel& v : b.voxels) {
      const VoxelCoord c = voxel_at(b.coord, v.index);
      const Vec3 centre{(static_cast<double>(c[0]) + 0.5) * in.voxel_mm,
                        (static_cast<double>(c[1]) + 0.5) * in.voxel_mm,
                        (static_cast<double>(c[2]) + 0.5) * in.voxel_mm};
      VoxelCoord k;
      if (!voxel_of(centre, inverse, k)) {
        k = {0, 0, 0};
      }
      bool created = false;
      OutlierCells::Cell& entry = cells.grid.at(k, &created);
      if (created) {
        entry.id = static_cast<std::uint32_t>(cells.coords.size());
        cells.coords.push_back(k);
        cells.count.push_back(0);
      }
      ++cells.count[entry.id];
      cells.cell_of_voxel.push_back(entry.id);
    }
  }
}

// Union-find parents of the cells, linked over the 26-neighbourhood.
std::vector<std::uint32_t> link_cells(const OutlierCells& cells) {
  const std::size_t n = cells.coords.size();
  std::vector<std::uint32_t> parent(n);
  std::iota(parent.begin(), parent.end(), 0U);
  for (std::size_t i = 0; i < n; ++i) {
    const VoxelCoord& c = cells.coords[i];
    // Half the neighbourhood, the offsets after the centre (13) in z, y, x order: each pair
    // of neighbours is linked once.
    for (int d = 14; d < 27; ++d) {
      const int dx = (d % 3) - 1;
      const int dy = ((d / 3) % 3) - 1;
      const int dz = (d / 9) - 1;
      const OutlierCells::Cell* other = cells.grid.find({c[0] + dx, c[1] + dy, c[2] + dz});
      if (other == nullptr) {
        continue;
      }
      const std::uint32_t a = find_root(parent, static_cast<std::uint32_t>(i));
      const std::uint32_t b = find_root(parent, other->id);
      if (a != b) {
        parent[std::max(a, b)] = std::min(a, b);
      }
    }
  }
  return parent;
}

}  // namespace

Cloud filter_outliers(const Cloud& in, const OutlierOptions& options, OutlierStats& stats) {
  stats = OutlierStats{};
  OutlierCells cells;
  bin_cells(in, std::max(options.cell_mm, in.voxel_mm), cells);
  const std::vector<std::uint32_t>& cell_of_voxel = cells.cell_of_voxel;
  stats.input = cell_of_voxel.size();
  std::vector<std::uint32_t> parent = link_cells(cells);
  // Component sizes in voxels.
  const std::size_t n = cells.coords.size();
  std::vector<std::uint64_t> size(n, 0);
  for (std::size_t i = 0; i < n; ++i) {
    size[find_root(parent, static_cast<std::uint32_t>(i))] += cells.count[i];
  }
  std::uint64_t largest = 0;
  for (std::size_t i = 0; i < n; ++i) {
    if (size[i] > 0) {
      ++stats.components;
      largest = std::max(largest, size[i]);
    }
  }
  stats.largest_component = largest;
  const double keep_size = std::max(static_cast<double>(options.min_component_voxels),
                                    options.min_component_fraction * static_cast<double>(largest));
  for (std::size_t i = 0; i < n; ++i) {
    if (size[i] > 0 && static_cast<double>(size[i]) < keep_size) {
      stats.largest_removed_component = std::max(stats.largest_removed_component, size[i]);
    }
  }
  Cloud out;
  out.voxel_mm = in.voxel_mm;
  std::size_t i = 0;
  for (const PreviewBlock& b : in.blocks) {
    PreviewBlock kept;
    kept.coord = b.coord;
    for (const PreviewVoxel& v : b.voxels) {
      const std::uint32_t root = find_root(parent, cell_of_voxel[i++]);
      if (static_cast<double>(size[root]) < keep_size) {
        ++stats.removed;
        continue;
      }
      kept.voxels.push_back(v);
    }
    if (!kept.voxels.empty()) {
      out.blocks.push_back(std::move(kept));
    }
  }
  stats.kept = out.voxel_count();
  return out;
}

}  // namespace fe::scanner
