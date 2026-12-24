// The mesher: narrow-band TSDF from oriented points and Marching Cubes per block
// (flowengine_scanner/finalize.h).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/finalize.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/voxel_grid.h"
#include "tiling.h"

namespace fe::scanner {
namespace {

using CornerPos = std::array<int, 3>;

CornerPos corner_pos(int i) {
  return {i & 1, (i >> 1) & 1, (i >> 2) & 1};
}

int edge_of(int a, int b) {
  for (std::size_t e = 0; e < kCubeEdges.size(); ++e) {
    if ((kCubeEdges[e][0] == a && kCubeEdges[e][1] == b) ||
        (kCubeEdges[e][0] == b && kCubeEdges[e][1] == a)) {
      return static_cast<int>(e);
    }
  }
  return -1;
}

// The four corners of each cube face, counter-clockwise seen from outside the cube.
std::array<std::array<int, 4>, 6> face_corners() {
  std::array<std::array<int, 4>, 6> faces{};
  for (int f = 0; f < 6; ++f) {
    const int axis = f / 2;
    const int side = f % 2;
    std::array<double, 3> normal{};
    normal[static_cast<std::size_t>(axis)] = side == 1 ? 1.0 : -1.0;
    std::array<double, 3> u{};
    u[static_cast<std::size_t>((axis + 1) % 3)] = 1.0;
    // v = normal x u, so (u, v, normal) is right-handed.
    const std::array<double, 3> v = {(normal[1] * u[2]) - (normal[2] * u[1]),
                                     (normal[2] * u[0]) - (normal[0] * u[2]),
                                     (normal[0] * u[1]) - (normal[1] * u[0])};
    std::vector<std::pair<double, int>> corners;
    for (int c = 0; c < 8; ++c) {
      const CornerPos p = corner_pos(c);
      if (p[static_cast<std::size_t>(axis)] != side) {
        continue;
      }
      double du = 0;
      double dv = 0;
      for (std::size_t k = 0; k < 3; ++k) {
        du += (p[k] - 0.5) * u[k];
        dv += (p[k] - 0.5) * v[k];
      }
      corners.emplace_back(std::atan2(dv, du), c);
    }
    std::sort(corners.begin(), corners.end());
    for (std::size_t k = 0; k < 4; ++k) {
      faces[static_cast<std::size_t>(f)][k] = corners[k].second;
    }
  }
  return faces;
}

// Polygons (cube edge loops) of configuration `config` (bit i set: corner i inside).
std::vector<std::vector<int>> loops_of(int config, const std::array<std::array<int, 4>, 6>& faces) {
  std::array<int, 12> next{};
  next.fill(-1);
  const auto inside = [config](int c) { return ((config >> c) & 1) != 0; };
  for (const auto& face : faces) {
    // Crossings in counter-clockwise order: (edge, entering the inside).
    std::vector<std::pair<int, bool>> crossings;
    for (std::size_t k = 0; k < 4; ++k) {
      const int a = face[k];
      const int b = face[(k + 1) % 4];
      if (inside(a) != inside(b)) {
        crossings.emplace_back(edge_of(a, b), inside(b));
      }
    }
    // Each entry is joined to the next exit: the inside corners between them are cut off on
    // their own (an ambiguous face separates its two inside corners).
    for (std::size_t k = 0; k < crossings.size(); ++k) {
      if (crossings[k].second) {
        const auto& exit = crossings[(k + 1) % crossings.size()];
        next[static_cast<std::size_t>(crossings[k].first)] = exit.first;
      }
    }
  }
  std::vector<std::vector<int>> loops;
  std::array<bool, 12> used{};
  for (int e = 0; e < 12; ++e) {
    if (next[static_cast<std::size_t>(e)] < 0 || used[static_cast<std::size_t>(e)]) {
      continue;
    }
    std::vector<int> loop;
    for (int x = e; !used[static_cast<std::size_t>(x)]; x = next[static_cast<std::size_t>(x)]) {
      used[static_cast<std::size_t>(x)] = true;
      loop.push_back(x);
    }
    loops.push_back(std::move(loop));
  }
  return loops;
}

// Bit f set: cube edge e lies on face f (faces 2 * axis + side).
int faces_of_edge(int e) {
  const CornerPos a = corner_pos(kCubeEdges[static_cast<std::size_t>(e)][0]);
  const CornerPos b = corner_pos(kCubeEdges[static_cast<std::size_t>(e)][1]);
  int faces = 0;
  for (int axis = 0; axis < 3; ++axis) {
    const auto k = static_cast<std::size_t>(axis);
    if (a[k] == b[k]) {
      faces |= 1 << ((2 * axis) + a[k]);
    }
  }
  return faces;
}

// Triangulates the polygon `loop` (cube edges, in order) without a diagonal between two edges
// of one cube face: such a diagonal would lie in the face, where the neighbouring cell may
// draw the same one, giving an edge of four triangles. Every other mesh edge is either a face
// segment (one triangle in each of the two cells) or a diagonal inside the cell. Appends the
// triangles to `out`; false when no such triangulation exists. The recursion (backtracking
// over ears) is at most 12 deep, a polygon has at most 12 cube edges, and it runs only while
// the table is built.
// NOLINTNEXTLINE(misc-no-recursion)
bool triangulate(const std::vector<int>& loop, std::vector<std::array<int, 3>>& out) {
  const std::size_t n = loop.size();
  if (n < 3) {
    return n == 0;
  }
  if (n == 3) {
    out.push_back({loop[0], loop[1], loop[2]});
    return true;
  }
  // Cut off an ear (i-1, i, i+1) whose diagonal (i-1, i+1) joins edges of no common face.
  for (std::size_t i = 0; i < n; ++i) {
    const int prev = loop[(i + n - 1) % n];
    const int next = loop[(i + 1) % n];
    if ((faces_of_edge(prev) & faces_of_edge(next)) != 0) {
      continue;
    }
    std::vector<int> rest;
    for (std::size_t k = 0; k < n; ++k) {
      if (k != i) {
        rest.push_back(loop[k]);
      }
    }
    std::vector<std::array<int, 3>> tail;
    if (triangulate(rest, tail)) {
      out.push_back({prev, loop[i], next});
      out.insert(out.end(), tail.begin(), tail.end());
      return true;
    }
  }
  return false;
}

// Orientation of the loops: with only corner 0 inside, the triangle must face away from
// corner 0; true when loops_of() winds the other way.
template <typename Faces>
bool loops_reversed(const Faces& faces) {
  const std::vector<std::vector<int>> loops = loops_of(1, faces);
  const auto mid = [](int e) {
    const CornerPos a = corner_pos(kCubeEdges[static_cast<std::size_t>(e)][0]);
    const CornerPos b = corner_pos(kCubeEdges[static_cast<std::size_t>(e)][1]);
    return Vec3{(a[0] + b[0]) * 0.5, (a[1] + b[1]) * 0.5, (a[2] + b[2]) * 0.5};
  };
  const std::vector<int>& l = loops.front();
  const Vec3 n = cross(mid(l[1]) - mid(l[0]), mid(l[2]) - mid(l[0]));
  return dot(n, Vec3{1, 1, 1}) < 0;
}

// The triangles of one loop: triangulate(), else (not reached for the 256 configurations,
// scanner_finalize_test checks the table) a fan, so that the table stays complete.
std::vector<std::array<int, 3>> loop_triangles(const std::vector<int>& loop) {
  std::vector<std::array<int, 3>> triangles;
  if (!triangulate(loop, triangles)) {
    triangles.clear();
    for (std::size_t i = 1; i + 1 < loop.size(); ++i) {
      triangles.push_back({loop[0], loop[i], loop[i + 1]});
    }
  }
  return triangles;
}

MarchingCubesTable build_table() {
  const auto faces = face_corners();
  const bool reverse = loops_reversed(faces);
  MarchingCubesTable table{};
  for (int config = 0; config < 256; ++config) {
    auto& row = table[static_cast<std::size_t>(config)];
    row.fill(-1);
    std::size_t k = 0;
    for (const std::vector<int>& loop : loops_of(config, faces)) {
      for (const std::array<int, 3>& t : loop_triangles(loop)) {
        const std::array<int, 3> tri = reverse ? std::array<int, 3>{t[0], t[2], t[1]} : t;
        for (std::size_t i = 0; i < 3 && k + 1 < row.size(); ++i) {
          row[k++] = static_cast<std::int8_t>(tri[i]);
        }
      }
    }
  }
  return table;
}

struct TsdfVertex {
  float sum = 0;
  float weight = 0;
};

// TSDF vertices stay within +-kMaxTsdfCoord: points whose voxel is closer than the band to
// the grid limit (+-2^20) are skipped, so edge_key() never wraps.
constexpr std::int64_t kTsdfMargin = 16;
constexpr std::int64_t kMaxTsdfCoord = (std::int64_t{1} << 20U) - 1;
constexpr std::int64_t kEdgeBias = std::int64_t{1} << 20U;
constexpr std::uint64_t kEdgeMask = (std::uint64_t{1} << 21U) - 1;

// Key of the cell edge from vertex v (21 bits per coordinate biased by 2^20; the axis selects
// the map the key goes into).
std::uint64_t edge_key(const VoxelCoord& v) {
  const auto pack = [](std::int64_t c) {
    return static_cast<std::uint64_t>(c + kEdgeBias) & kEdgeMask;
  };
  return pack(v[0]) | (pack(v[1]) << 21U) | (pack(v[2]) << 42U);
}

// The vertex an edge key starts at.
VoxelCoord edge_start(std::uint64_t key) {
  const auto unpack = [key](unsigned shift) {
    return static_cast<std::int64_t>((key >> shift) & kEdgeMask) - kEdgeBias;
  };
  return {unpack(0), unpack(21), unpack(42)};
}

BlockCoord block_coord_of(const VoxelCoord& v) {
  const BlockCoord b = block_of(v);
  return {b[0], b[1], b[2]};
}

// The axis along which two corners of a cube edge differ.
int edge_axis(const CornerPos& a, const CornerPos& b) {
  if (a[0] != b[0]) {
    return 0;
  }
  return a[1] != b[1] ? 1 : 2;
}

// Cube edge k of a table row (row[k] >= 0).
std::size_t row_edge(const std::array<std::int8_t, 32>& row, std::size_t k) {
  return static_cast<std::uint8_t>(row[k]);
}

// Narrow-band TSDF of the oriented points: each TSDF vertex within (band + 0.5) h of a point
// and within band h of its tangent plane gets the signed plane distance, weighted by the
// point's weight (capped) and an Epanechnikov falloff.
class TsdfBuilder {
 public:
  TsdfBuilder(const MeshOptions& options, double h)
      : h_(h),
        inverse_(1.0 / h),
        band_(options.band_voxels),
        radius_((options.band_voxels + 0.5) * h),
        truncation_(options.band_voxels * h),
        max_point_weight_(options.max_point_weight) {}

  // The TSDF vertex a point's splat starts from (its "base"); false for a point without a
  // normal or too close to the grid limit.
  bool base_of(const PreviewVoxel& v, VoxelCoord& base) const {
    const Vec3 n{v.normal[0], v.normal[1], v.normal[2]};
    if (!(norm(n) > 0.5) ||
        !voxel_of({v.position[0], v.position[1], v.position[2]}, inverse_, base)) {
      return false;
    }
    return std::all_of(base.begin(), base.end(), [](std::int64_t c) {
      return c >= -kMaxTsdfCoord + kTsdfMargin && c <= kMaxTsdfCoord - kTsdfMargin;
    });
  }

  // Adds the point `v` (base_of() true) to the vertices within the band.
  void splat(const PreviewVoxel& v, const VoxelCoord& base, BlockGrid<TsdfVertex>& tsdf) const {
    const Vec3 p{v.position[0], v.position[1], v.position[2]};
    const Vec3 n{v.normal[0], v.normal[1], v.normal[2]};
    const double w = std::min<double>(v.weight, max_point_weight_);
    const double r2_max = radius_ * radius_;
    for (std::int64_t z = base[2] - band_; z <= base[2] + band_ + 1; ++z) {
      for (std::int64_t y = base[1] - band_; y <= base[1] + band_ + 1; ++y) {
        for (std::int64_t x = base[0] - band_; x <= base[0] + band_ + 1; ++x) {
          const Vec3 r = Vec3{static_cast<double>(x) * h_, static_cast<double>(y) * h_,
                              static_cast<double>(z) * h_} -
                         p;
          const double r2 = dot(r, r);
          const double d = dot(r, n);
          if (r2 >= r2_max || std::fabs(d) > truncation_) {
            continue;
          }
          const double k = w * (1.0 - (r2 / r2_max));
          TsdfVertex& t = tsdf.at({x, y, z});
          t.sum += static_cast<float>(k * d);
          t.weight += static_cast<float>(k);
        }
      }
    }
  }

 private:
  double h_;
  double inverse_;
  int band_;
  double radius_;
  double truncation_;
  double max_point_weight_;
};

// Marching Cubes over the TSDF, one cell at a time. A vertex on a cell edge is created once
// and shared by every cell (in any block and any tile) that has the edge, through a global
// edge key; prune() drops the edges no later cell can have.
class CubeMarcher {
 public:
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): grid spacing, then minimum weight.
  CubeMarcher(double h, double min_weight, MeshSink& out, MeshStats& stats)
      : h_(h),
        min_weight_(min_weight),
        table_(&marching_cubes_table()),
        out_(&out),
        stats_(&stats) {}

  void set_tsdf(const BlockGrid<TsdfVertex>* tsdf) { tsdf_ = tsdf; }
  const Status& status() const noexcept { return status_; }

  // The cell with lowest corner `origin`, a TSDF vertex of the block with key `block`.
  void cell(const VoxelCoord& origin, std::uint64_t block) {
    std::array<double, 8> values{};
    int config = 0;
    for (int i = 0; i < 8; ++i) {
      const CornerPos o = corner_pos(i);
      if (!value_at({origin[0] + o[0], origin[1] + o[1], origin[2] + o[2]},
                    values[static_cast<std::size_t>(i)])) {
        return;
      }
      if (values[static_cast<std::size_t>(i)] < 0) {
        config |= 1 << i;
      }
    }
    if (config == 0 || config == 255 || !status_.ok()) {
      return;
    }
    ++stats_->cells;
    std::array<std::uint32_t, 12> vertex{};
    const auto& row = (*table_)[static_cast<std::size_t>(config)];
    for (std::size_t k = 0; k < row.size() && row[k] >= 0; ++k) {
      const std::size_t e = row_edge(row, k);
      vertex[e] = edge_vertex(origin, e, values, block);
    }
    for (std::size_t k = 0; k + 2 < row.size() && row[k] >= 0 && status_.ok(); k += 3) {
      status_ = out_->triangle(
          {vertex[row_edge(row, k)], vertex[row_edge(row, k + 1)], vertex[row_edge(row, k + 2)]});
      ++stats_->triangles;
    }
  }

  // Drops the edges whose start vertex lies in a block with key <= `last`: every cell that
  // has such an edge has its origin in that block or before it in (z, y, x) order.
  void prune(std::uint64_t last) {
    std::uint64_t kept = 0;
    for (auto& edges : edges_) {
      for (auto it = edges.begin(); it != edges.end();) {
        if (detail::order_key(block_coord_of(edge_start(it->first))) <= last) {
          it = edges.erase(it);
        } else {
          ++it;
        }
      }
      kept += edges.size();
    }
    stats_->max_carried_edges = std::max(stats_->max_carried_edges, kept);
  }

 private:
  bool value_at(const VoxelCoord& c, double& out) const {
    const TsdfVertex* t = tsdf_->find(c);
    if (t == nullptr || t->weight < min_weight_) {
      return false;
    }
    out = t->sum / t->weight;
    // A value of exactly 0 would put a vertex on a corner shared by several edges.
    if (out == 0) {
      out = 1e-9 * h_;
    }
    return true;
  }

  Vec3 corner_point(const VoxelCoord& origin, const CornerPos& o) const {
    return {static_cast<double>(origin[0] + o[0]) * h_, static_cast<double>(origin[1] + o[1]) * h_,
            static_cast<double>(origin[2] + o[2]) * h_};
  }

  std::uint32_t edge_vertex(const VoxelCoord& origin, std::size_t e,
                            const std::array<double, 8>& values, std::uint64_t block) {
    const int ca = kCubeEdges[e][0];
    const int cb = kCubeEdges[e][1];
    const CornerPos pa = corner_pos(ca);
    const CornerPos pb = corner_pos(cb);
    const CornerPos& lo = ca < cb ? pa : pb;
    const VoxelCoord start = {origin[0] + lo[0], origin[1] + lo[1], origin[2] + lo[2]};
    auto& edges = edges_[static_cast<std::size_t>(edge_axis(pa, pb))];
    const std::uint64_t key = edge_key(start);
    const auto found = edges.find(key);
    if (found != edges.end()) {
      if (found->second.second != block) {
        ++stats_->shared_boundary_vertices;
      }
      return found->second.first;
    }
    const double va = values[static_cast<std::size_t>(ca)];
    const double vb = values[static_cast<std::size_t>(cb)];
    const double t = va / (va - vb);
    const Vec3 a = corner_point(origin, pa);
    const Vec3 c = corner_point(origin, pb);
    // PLY face indices are signed 32-bit.
    if (stats_->vertices >= std::uint64_t{0x7FFFFFFF} && status_.ok()) {
      status_ = out_of_range_error("mesh: more than 2^31 - 1 vertices");
    }
    const auto index = static_cast<std::uint32_t>(stats_->vertices++);
    if (status_.ok()) {
      status_ = out_->vertex(a + ((c - a) * t));
    }
    edges.emplace(key, std::make_pair(index, block));
    return index;
  }

  const BlockGrid<TsdfVertex>* tsdf_ = nullptr;
  double h_;
  double min_weight_;
  const MarchingCubesTable* table_;
  MeshSink* out_;
  MeshStats* stats_;
  Status status_;
  // Per axis: edge key -> (vertex, key of the block whose cell created it).
  std::array<std::unordered_map<std::uint64_t, std::pair<std::uint32_t, std::uint64_t>>, 3> edges_;
};

// Collects a mesh in memory.
class MeshCollector final : public MeshSink {
 public:
  Status vertex(const Vec3& v) override {
    mesh.vertices.push_back(v);
    return {};
  }
  Status triangle(const std::array<std::uint32_t, 3>& t) override {
    mesh.triangles.push_back(t);
    return {};
  }

  TriangleMesh mesh;
};

// The TSDF tiles of a cloud: tile_points points per tile by their base block.
class TiledMesher {
 public:
  TiledMesher(CloudSource& cloud, const MeshOptions& options, double h)
      : cloud_(&cloud),
        tsdf_(options, h),
        h_(h),
        // A tile's cells read the vertices of its blocks and one more (the far corners); a
        // vertex gets splats from points whose base is band + 1 below to band above it.
        reach_low_((options.band_voxels + 1 + kGridBlockSide - 1) / kGridBlockSide),
        reach_high_(1 + (options.band_voxels / kGridBlockSide)) {}

  // The points with a normal per base block, cut into tiles; counts the points. The tiles
  // need the blocks by ascending (z, y, x).
  Status plan(std::uint64_t tile_points, MeshStats& stats, const CancelCheck& cancel) {
    BlockGrid<std::uint32_t> census;
    FE_RETURN_IF_ERROR(count_points(census, stats, cancel));
    const BlockGrid<std::uint32_t> cover = cover_of(census);
    census = BlockGrid<std::uint32_t>();
    tiles_ = detail::plan_tiles(detail::census_keys(cover, [](std::uint32_t n) { return n; }),
                                tile_points, reach_high_, reach_low_);
    return {};
  }

  // The points per base block (and their number in `stats`).
  Status count_points(BlockGrid<std::uint32_t>& census, MeshStats& stats,
                      const CancelCheck& cancel) {
    PreviewBlock block;
    for (std::size_t i = 0; i < cloud_->block_count(); ++i) {
      if (i % kCancelBlocks == 0 && cancel && cancel()) {
        return {StatusCode::Cancelled, "cancelled"};
      }
      if (i > 0 && detail::order_key(cloud_->block_coord(i - 1)) >=
                       detail::order_key(cloud_->block_coord(i))) {
        return invalid_argument_error("cloud blocks are not in ascending (z, y, x) order");
      }
      FE_RETURN_IF_ERROR(cloud_->read_block(i, block));
      for (const PreviewVoxel& v : block.voxels) {
        const Vec3 n{v.normal[0], v.normal[1], v.normal[2]};
        stats.points += norm(n) > 0.5 ? 1 : 0;
        VoxelCoord base;
        if (tsdf_.base_of(v, base)) {
          const BlockCoord b = block_of(base);
          ++census.at({b[0], b[1], b[2]});
        }
      }
    }
    return {};
  }

  // The blocks the tiles must contain, those that can have TSDF vertices: the blocks within
  // reach of a base block (weight 0) and the base blocks (weight: their points).
  BlockGrid<std::uint32_t> cover_of(const BlockGrid<std::uint32_t>& census) const {
    BlockGrid<std::uint32_t> cover;
    const auto& blocks = census.blocks();
    for (std::uint32_t b = 0; b < blocks.size(); ++b) {
      for_each_voxel(blocks[b].occupied, [&](std::uint32_t local) {
        const VoxelCoord c = voxel_at(blocks[b].coord, local);
        for (std::int64_t dz = -reach_high_; dz <= reach_low_; ++dz) {
          for (std::int64_t dy = -reach_high_; dy <= reach_low_; ++dy) {
            for (std::int64_t dx = -reach_high_; dx <= reach_low_; ++dx) {
              cover.at({c[0] + dx, c[1] + dy, c[2] + dz});
            }
          }
        }
        cover.at(c) += census.voxels()[census.voxel_index(b, local)];
      });
    }
    return cover;
  }

  const std::vector<detail::KeyRange>& tiles() const noexcept { return tiles_; }

  // The TSDF of the points a tile needs; returns how many.
  Result<std::uint64_t> build(const detail::KeyRange& tile, BlockGrid<TsdfVertex>& tsdf,
                              const CancelCheck& cancel) {
    const auto [first, last] = cloud_blocks(tile);
    std::uint64_t points = 0;
    // The membership of the last base block asked (points come in runs of one block).
    std::uint64_t last_key = detail::kMaxOrderKey;
    bool last_keep = false;
    PreviewBlock block;
    for (std::size_t i = first; i < last; ++i) {
      if (i % kCancelBlocks == 0 && cancel && cancel()) {
        return Status{StatusCode::Cancelled, "cancelled"};
      }
      const auto [lo, hi] = base_blocks(cloud_->block_coord(i));
      if (!detail::box_near_range(lo, hi, reach_high_, reach_low_, tile)) {
        continue;
      }
      FE_RETURN_IF_ERROR(cloud_->read_block(i, block));
      for (const PreviewVoxel& v : block.voxels) {
        VoxelCoord base;
        if (!tsdf_.base_of(v, base)) {
          continue;
        }
        const BlockCoord b = block_coord_of(base);
        const std::uint64_t key = detail::order_key(b);
        if (key != last_key) {
          last_key = key;
          last_keep = detail::near_range(b, reach_high_, reach_low_, tile);
        }
        if (last_keep) {
          tsdf_.splat(v, base, tsdf);
          ++points;
        }
      }
    }
    return points;
  }

 private:
  static constexpr std::size_t kCancelBlocks = 4096;

  // The base blocks the points of cloud block `c` can have (one cloud voxel of margin for
  // positions rounded onto a voxel face).
  std::pair<BlockCoord, BlockCoord> base_blocks(const BlockCoord& c) const {
    const double voxel = cloud_->voxel_mm();
    std::pair<BlockCoord, BlockCoord> box;
    for (std::size_t k = 0; k < 3; ++k) {
      const double from = ((static_cast<double>(c[k]) * kGridBlockSide) - 1) * voxel;
      const double to = ((static_cast<double>(c[k] + 1) * kGridBlockSide) + 1) * voxel;
      box.first[k] = static_cast<std::int32_t>(
          floor_div(static_cast<std::int64_t>(std::floor(from / h_)), kGridBlockSide));
      box.second[k] = static_cast<std::int32_t>(
          floor_div(static_cast<std::int64_t>(std::floor(to / h_)), kGridBlockSide));
    }
    return box;
  }

  // The cloud blocks [first, last) whose z can hold points the tile needs.
  std::pair<std::size_t, std::size_t> cloud_blocks(const detail::KeyRange& tile) const {
    const double voxel = cloud_->voxel_mm();
    const std::int64_t z_lo = detail::order_tuple(tile.first)[0] - reach_low_;
    const std::int64_t z_hi = detail::order_tuple(tile.last)[0] + reach_high_;
    const double block_mm = kGridBlockSide * voxel;
    const double tsdf_block_mm = kGridBlockSide * h_;
    const auto lowest = static_cast<std::int64_t>(
        std::floor(((static_cast<double>(z_lo) * tsdf_block_mm) - (2 * voxel)) / block_mm));
    const auto highest = static_cast<std::int64_t>(
        std::floor(((static_cast<double>(z_hi + 1) * tsdf_block_mm) + (2 * voxel)) / block_mm));
    std::size_t first = 0;
    std::size_t last = cloud_->block_count();
    // Blocks are sorted by z first.
    std::size_t a = 0;
    std::size_t b = last;
    while (a < b) {
      const std::size_t m = a + ((b - a) / 2);
      if (cloud_->block_coord(m)[2] < lowest) {
        a = m + 1;
      } else {
        b = m;
      }
    }
    first = a;
    b = last;
    while (a < b) {
      const std::size_t m = a + ((b - a) / 2);
      if (cloud_->block_coord(m)[2] <= highest) {
        a = m + 1;
      } else {
        b = m;
      }
    }
    last = a;
    return {first, last};
  }

  CloudSource* cloud_;
  TsdfBuilder tsdf_;
  double h_;
  std::int64_t reach_low_;
  std::int64_t reach_high_;
  std::vector<detail::KeyRange> tiles_;
};

}  // namespace

const MarchingCubesTable& marching_cubes_table() {
  static const MarchingCubesTable kTable = build_table();
  return kTable;
}

Status validate_mesh_options(const MeshOptions& options) {
  if (!(options.mesh_voxel_mm >= 0) || !std::isfinite(options.mesh_voxel_mm)) {
    return invalid_argument_error("mesher: mesh_voxel_mm must be >= 0");
  }
  if (options.band_voxels < 1 || options.band_voxels > 8) {
    return invalid_argument_error("mesher: band_voxels must be 1 .. 8");
  }
  if (!(options.min_weight > 0) || !(options.max_point_weight > 0)) {
    return invalid_argument_error("mesher: min_weight and max_point_weight must be positive");
  }
  return {};
}

Status mesh_cloud(CloudSource& cloud, const MeshOptions& options, MeshSink& out, MeshStats& stats,
                  const CancelCheck& cancel) {
  stats = MeshStats{};
  const double h = options.mesh_voxel_mm > 0 ? options.mesh_voxel_mm : cloud.voxel_mm();
  TiledMesher mesher(cloud, options, h);
  FE_RETURN_IF_ERROR(mesher.plan(options.tile_points, stats, cancel));
  CubeMarcher marcher(h, options.min_weight, out, stats);
  for (const detail::KeyRange& tile : mesher.tiles()) {
    if (cancel && cancel()) {
      return {StatusCode::Cancelled, "cancelled"};
    }
    BlockGrid<TsdfVertex> tsdf;
    FE_ASSIGN_OR_RETURN(const std::uint64_t points, mesher.build(tile, tsdf, cancel));
    stats.max_tile_points = std::max(stats.max_tile_points, points);
    marcher.set_tsdf(&tsdf);
    const auto& blocks = tsdf.blocks();
    for (const std::uint32_t b : tsdf.sorted_blocks()) {
      const std::uint64_t key = detail::order_key(blocks[b].coord);
      if (!tile.contains(key)) {
        continue;
      }
      ++stats.blocks;
      for_each_voxel(blocks[b].occupied, [&](std::uint32_t local) {
        ++stats.tsdf_vertices;
        marcher.cell(voxel_at(blocks[b].coord, local), key);
      });
      FE_RETURN_IF_ERROR(marcher.status());
    }
    marcher.prune(tile.last);
    ++stats.tiles;
  }
  return marcher.status();
}

TriangleMesh mesh_cloud(const Cloud& cloud, const MeshOptions& options, MeshStats& stats) {
  const auto key = [](const PreviewBlock& b) { return detail::order_key(b.coord); };
  const bool sorted = std::is_sorted(
      cloud.blocks.begin(), cloud.blocks.end(),
      [&key](const PreviewBlock& a, const PreviewBlock& b) { return key(a) < key(b); });
  Cloud copy;
  if (!sorted) {
    copy = cloud;
    std::sort(copy.blocks.begin(), copy.blocks.end(),
              [&key](const PreviewBlock& a, const PreviewBlock& b) { return key(a) < key(b); });
  }
  CloudView view(sorted ? cloud : copy);
  MeshCollector out;
  // In-memory source and sink, blocks in order: meshing cannot fail.
  const Status status = mesh_cloud(view, options, out, stats);
  (void)status;
  return std::move(out.mesh);
}

}  // namespace fe::scanner
