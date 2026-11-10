// The mesher: narrow-band TSDF from oriented points and Marching Cubes per block
// (flowengine_scanner/finalize.h).
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/finalize.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/voxel_grid.h"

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

// Key of the cell edge from vertex v (21 bits per coordinate biased by 2^20; the axis selects
// the map the key goes into).
std::uint64_t edge_key(const VoxelCoord& v) {
  constexpr std::int64_t kBias = std::int64_t{1} << 20U;
  constexpr std::uint64_t kMask = (std::uint64_t{1} << 21U) - 1;
  const auto pack = [](std::int64_t c) { return static_cast<std::uint64_t>(c + kBias) & kMask; };
  return pack(v[0]) | (pack(v[1]) << 21U) | (pack(v[2]) << 42U);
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

  // Adds the points with a normal; returns how many.
  std::uint64_t add(const Cloud& cloud, BlockGrid<TsdfVertex>& tsdf) const {
    std::uint64_t points = 0;
    for (const PreviewBlock& b : cloud.blocks) {
      for (const PreviewVoxel& v : b.voxels) {
        const Vec3 n{v.normal[0], v.normal[1], v.normal[2]};
        if (!(norm(n) > 0.5)) {
          continue;
        }
        ++points;
        splat({v.position[0], v.position[1], v.position[2]}, n,
              std::min<double>(v.weight, max_point_weight_), tsdf);
      }
    }
    return points;
  }

 private:
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): point, then its normal.
  void splat(const Vec3& p, const Vec3& n, double w, BlockGrid<TsdfVertex>& tsdf) const {
    VoxelCoord base;
    if (!voxel_of(p, inverse_, base)) {
      return;
    }
    for (const std::int64_t c : base) {
      if (c < -kMaxTsdfCoord + kTsdfMargin || c > kMaxTsdfCoord - kTsdfMargin) {
        return;
      }
    }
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

  double h_;
  double inverse_;
  int band_;
  double radius_;
  double truncation_;
  double max_point_weight_;
};

// Marching Cubes over the TSDF, one cell at a time. A vertex on a cell edge is created once
// and shared by every cell (in any block) that has the edge, through a global edge key.
class CubeMarcher {
 public:
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): grid spacing, then minimum weight.
  CubeMarcher(const BlockGrid<TsdfVertex>& tsdf, double h, double min_weight, TriangleMesh& mesh,
              MeshStats& stats)
      : tsdf_(&tsdf),
        h_(h),
        min_weight_(min_weight),
        table_(&marching_cubes_table()),
        mesh_(&mesh),
        stats_(&stats) {}

  // The cell with lowest corner `origin`, a TSDF vertex of block `block`.
  void cell(const VoxelCoord& origin, std::uint32_t block) {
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
    if (config == 0 || config == 255) {
      return;
    }
    ++stats_->cells;
    std::array<std::uint32_t, 12> vertex{};
    const auto& row = (*table_)[static_cast<std::size_t>(config)];
    for (std::size_t k = 0; k < row.size() && row[k] >= 0; ++k) {
      const std::size_t e = row_edge(row, k);
      vertex[e] = edge_vertex(origin, e, values, block);
    }
    for (std::size_t k = 0; k + 2 < row.size() && row[k] >= 0; k += 3) {
      mesh_->triangles.push_back(
          {vertex[row_edge(row, k)], vertex[row_edge(row, k + 1)], vertex[row_edge(row, k + 2)]});
    }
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
                            const std::array<double, 8>& values, std::uint32_t block) {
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
    const auto index = static_cast<std::uint32_t>(mesh_->vertices.size());
    mesh_->vertices.push_back(a + ((c - a) * t));
    edges.emplace(key, std::make_pair(index, block));
    return index;
  }

  const BlockGrid<TsdfVertex>* tsdf_;
  double h_;
  double min_weight_;
  const MarchingCubesTable* table_;
  TriangleMesh* mesh_;
  MeshStats* stats_;
  // Per axis: edge key -> (vertex, block that created it).
  std::array<std::unordered_map<std::uint64_t, std::pair<std::uint32_t, std::uint32_t>>, 3> edges_;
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

TriangleMesh mesh_cloud(const Cloud& cloud, const MeshOptions& options, MeshStats& stats) {
  stats = MeshStats{};
  const double h = options.mesh_voxel_mm > 0 ? options.mesh_voxel_mm : cloud.voxel_mm;
  BlockGrid<TsdfVertex> tsdf;
  stats.points = TsdfBuilder(options, h).add(cloud, tsdf);
  stats.tsdf_vertices = tsdf.voxel_count();
  TriangleMesh mesh;
  CubeMarcher marcher(tsdf, h, options.min_weight, mesh, stats);
  const auto& blocks = tsdf.blocks();
  for (const std::uint32_t b : tsdf.sorted_blocks()) {
    ++stats.blocks;
    for_each_voxel(blocks[b].occupied,
                   [&](std::uint32_t local) { marcher.cell(voxel_at(blocks[b].coord, local), b); });
  }
  stats.vertices = mesh.vertices.size();
  stats.triangles = mesh.triangles.size();
  return mesh;
}

Status write_mesh_ply(const std::string& path, const TriangleMesh& mesh) {
  const std::string header =
      "ply\nformat binary_little_endian 1.0\ncomment FlowEngine scan.mesher\n"
      "element vertex " +
      std::to_string(mesh.vertices.size()) +
      "\nproperty float x\nproperty float y\nproperty float z\n"
      "element face " +
      std::to_string(mesh.triangles.size()) +
      "\nproperty list uchar int vertex_indices\nend_header\n";
  std::vector<std::uint8_t> bytes(header.size() + (mesh.vertices.size() * 12) +
                                  (mesh.triangles.size() * 13));
  std::memcpy(bytes.data(), header.data(), header.size());
  std::size_t pos = header.size();
  const auto put32 = [&bytes, &pos](std::uint32_t bits) {
    for (unsigned i = 0; i < 4; ++i) {
      bytes[pos++] = static_cast<std::uint8_t>((bits >> (8U * i)) & 0xFFU);
    }
  };
  for (const Vec3& v : mesh.vertices) {
    for (const double c : {v.x, v.y, v.z}) {
      const auto f = static_cast<float>(c);
      std::uint32_t bits = 0;
      std::memcpy(&bits, &f, sizeof bits);
      put32(bits);
    }
  }
  for (const auto& t : mesh.triangles) {
    bytes[pos++] = 3;
    for (const std::uint32_t i : t) {
      put32(i);
    }
  }
  return write_file(path, bytes);
}

}  // namespace fe::scanner
