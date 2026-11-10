// Finalize (design §3): merging the corrected fragments into one point cloud, the outlier
// filter, the mesher (narrow-band TSDF and Marching Cubes) and the payloads between the
// Finalize nodes.
//
//   fragment_correction  "FEFC" u32 version (1), u32 fragment id, u32 store index (position
//                        in the fragment store's index), u32 world epoch, transform (9 f64
//                        rotation row-major, 3 f64 translation): corrected_world_from_world
//   cloud                "FECL" u32 version (1), f64 voxel_mm, u32 block count, blocks (i32 x
//                        y z, u32 voxel count, voxels: u16 index, u16 support, f32 position x
//                        y z, f32 normal x y z, f32 weight), the block layout of the preview
//                        deltas (flowengine_scanner/preview.h) with `frames` holding the
//                        support: the number of fragments that contributed to the voxel
//
// Merge. Every record of a fragment is moved by its correction and averaged into a voxel of
// the global grid (output resolution) with its weight: weighted mean position, summed
// weighted view directions, total weight and support. Normals are fitted once on the merged
// grid (NormalGrid at max(0.5 mm, voxel)) and oriented towards the summed view directions.
//
// Outlier filter (statistical, over voxel neighbourhoods). The wrong-laser-plane points of
// P2 (design §2.4) form small sheets 17 mm or more off the surface, repeated over frames, so
// weight and frame count do not separate them; their distance from the surface does. Voxels
// are binned into cells of cell_mm (1 mm), touching cells form connected components, and a
// voxel is kept when its component holds at least min_component_fraction of the voxels of the
// largest component and at least min_component_voxels. Cells in mm keep the linking distance
// independent of the output resolution. A legitimately separate piece smaller than 1 % of the
// largest one (a second object in the scan) is removed too. See scanner/README.md for the
// measurements behind the defaults.
//
// Mesher. A narrow-band TSDF on the vertices of a grid of mesh_voxel_mm: each oriented point
// adds the signed distance along its normal, d = n . (x - p), to the vertices within
// band_voxels of it (weight: point weight x (1 - r^2 / R^2)), truncated to +-band_voxels
// voxels. Marching Cubes runs per grid block over the cells whose eight corners have a
// weight; a cell edge's vertex is shared through a global edge key, so blocks share their
// boundary vertices (no cracks, no duplicates). The triangulation table is generated from
// the face rule "corners below the iso level are separated on an ambiguous face", which both
// cells of a face apply identically: every edge of the mesh has at most two triangles.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/fragments.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/preview.h"
#include "flowengine_scanner/voxel_grid.h"

namespace fe::scanner {

inline constexpr std::string_view kFragmentCorrectionDataType = "scan.fragment_correction";
inline constexpr std::string_view kCloudDataType = "scan.cloud";
inline constexpr std::uint32_t kFragmentCorrectionFormatVersion = 1;
inline constexpr std::uint32_t kCloudFormatVersion = 1;

struct FragmentCorrection {
  std::uint32_t fragment_id = 0;
  std::uint32_t index = 0;
  std::uint32_t world_epoch = 0;
  RigidTransform corrected_from_world;
};

std::vector<std::uint8_t> encode_fragment_correction(const FragmentCorrection& c);
Result<FragmentCorrection> decode_fragment_correction(const std::uint8_t* data, std::size_t size);

struct Cloud {
  double voxel_mm = 0.5;
  // By ascending coordinate (z, y, x); `frames` of a voxel is its support.
  std::vector<PreviewBlock> blocks;

  std::size_t voxel_count() const noexcept;
};

std::vector<std::uint8_t> encode_cloud(const Cloud& cloud);
Result<Cloud> decode_cloud(const std::uint8_t* data, std::size_t size);

struct MergeStats {
  std::uint64_t fragments = 0;
  std::uint64_t records = 0;
  // Sum of the record weights: the points the fragments fused.
  double points = 0;
  std::uint64_t voxels = 0;
  std::uint64_t with_normal = 0;
};

class CloudMerger {
 public:
  explicit CloudMerger(double voxel_mm);

  void add(const Fragment& fragment, const RigidTransform& corrected_from_world);
  // Fits the normals and returns the cloud; the merger is empty afterwards.
  Cloud finish();
  const MergeStats& stats() const noexcept { return stats_; }

 private:
  struct Voxel {
    std::array<float, 3> mean{};
    std::array<float, 3> view{};
    float weight = 0;
    std::uint32_t last_fragment = 0;
    std::uint16_t support = 0;
  };
  double voxel_mm_;
  BlockGrid<Voxel> grid_;
  MergeStats stats_;
};

struct OutlierOptions {
  // Voxels are binned into cells of max(cell_mm, voxel size) (mm, > 0); cells that touch
  // (26-neighbourhood) form one component, so voxels up to about two cells apart are linked
  // whatever the output resolution.
  double cell_mm = 1.0;
  // A component smaller than this fraction of the largest one (in voxels) is removed (0 .. 1).
  double min_component_fraction = 0.05;
  // ... or smaller than this many voxels.
  std::size_t min_component_voxels = 50;
};

Status validate_outlier_options(const OutlierOptions& options);

struct OutlierStats {
  std::uint64_t input = 0;
  std::uint64_t kept = 0;
  std::uint64_t removed = 0;
  std::uint64_t components = 0;
  std::uint64_t largest_component = 0;
  // The largest component that was removed (its margin to the threshold).
  std::uint64_t largest_removed_component = 0;
};

// The cloud without its outliers (blocks without voxels left are dropped).
Cloud filter_outliers(const Cloud& in, const OutlierOptions& options, OutlierStats& stats);

struct MeshOptions {
  // Grid of the TSDF vertices (mm, > 0); 0 = the cloud's voxel size.
  double mesh_voxel_mm = 0;
  // Half width of the narrow band in voxels (>= 1).
  int band_voxels = 2;
  // A cell is meshed when each of its corners has at least this TSDF weight (> 0).
  double min_weight = 0.5;
  // Voxels without a normal are skipped; their weight is capped at this many points.
  double max_point_weight = 64;
};

Status validate_mesh_options(const MeshOptions& options);

struct MeshStats {
  std::uint64_t points = 0;
  std::uint64_t tsdf_vertices = 0;
  std::uint64_t blocks = 0;
  std::uint64_t cells = 0;
  std::uint64_t vertices = 0;
  std::uint64_t triangles = 0;
  // Edge vertices reused by a neighbouring block (shared across block boundaries).
  std::uint64_t shared_boundary_vertices = 0;
};

// Meshes the oriented points of `cloud`: vertices in world coordinates, triangles wound
// counter-clockwise seen from the side the normals point to. Points within 16 TSDF cells of
// the grid limit (+-2^20 cells) are skipped.
TriangleMesh mesh_cloud(const Cloud& cloud, const MeshOptions& options, MeshStats& stats);

// Marching Cubes over one cube with corner values `values` (corner i at (i & 1, (i >> 1) & 1,
// (i >> 2) & 1)): corners below 0 are inside. The table entry of a configuration lists its
// triangles as cube edge triples, ending at -1; edge e joins the corners kCubeEdges[e].
inline constexpr std::array<std::array<int, 2>, 12> kCubeEdges = {{{0, 1},
                                                                   {2, 3},
                                                                   {4, 5},
                                                                   {6, 7},
                                                                   {0, 2},
                                                                   {1, 3},
                                                                   {4, 6},
                                                                   {5, 7},
                                                                   {0, 4},
                                                                   {1, 5},
                                                                   {2, 6},
                                                                   {3, 7}}};
using MarchingCubesTable = std::array<std::array<std::int8_t, 32>, 256>;
const MarchingCubesTable& marching_cubes_table();

// Binary little-endian PLY: float x y z per vertex, uchar-count int faces.
Status write_mesh_ply(const std::string& path, const TriangleMesh& mesh);

}  // namespace fe::scanner
