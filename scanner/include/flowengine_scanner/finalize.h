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
//   cloud_ref            "FECR" u32 version (1), f64 voxel_mm, u64 blocks, u64 voxels, u64
//                        file bytes, u32 length + path, u32 length + keep path, u32 length +
//                        scratch prefix: a cloud in a scratch file (the "cloud" layout) and
//                        optionally the voxels kept of it (a file of u64 little-endian words,
//                        bit i of word i / 64 for the i-th voxel in file order), the payload of
//                        a "scan.cloud" packet between the Finalize nodes
//
// Merge. Every record of a fragment is moved by its correction and averaged into a voxel of
// the global grid (output resolution) with its weight: weighted mean position, summed
// weighted view directions, total weight and support. Normals are fitted once on the merged
// grid (NormalGrid at max(0.5 mm, voxel), MergeOptions::normal_line_ratio) and oriented
// towards the summed view directions.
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
//
// Out of core. The stages hold a bounded spatial working set, not the whole scan:
//   - A tile is a run of consecutive blocks in (z, y, x) order, the order of the cloud and of
//     the mesh vertices. It is processed with the halo of blocks its stage reads around it:
//     the normal fit's 3 x 3 x 3 cells (merge), the TSDF band (mesher). The tiles are cut so
//     that a tile with its halo holds at most a budget of voxels (merge) or points (mesher),
//     counted exactly from the census, unless one block's neighbourhood alone exceeds the
//     budget; a tile with a z or y step also holds the halo of the empty rows it spans, so
//     flat surfaces give z slabs and more tiles. Inside the halo every value
//     is computed from the same inputs in the same order as with one tile, and the tiles are
//     written in output order, so the output does not depend on the tiling, byte for byte.
//   - Merge: add() counts the voxels per block (the census) and records each fragment's box;
//     run() reads, for each tile, the fragments whose box meets the tile and its halo again.
//   - Outlier filter: one table of the occupied cell_mm cells holds the global components
//     (not one entry per voxel); the cloud is read twice.
//   - Mesher: the edge vertices a tile creates stay in the edge table until no later tile
//     can share them, so the vertex numbers are those of one tile.
// The nodes keep the clouds between the stages in scratch files and stream the PLY files.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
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
inline constexpr std::uint32_t kCloudRefFormatVersion = 1;

// Returns true to stop a long computation (checked per tile, fragment read or block run).
using CancelCheck = std::function<bool()>;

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

// A cloud read block by block (blocks by ascending (z, y, x)).
class CloudSource {
 public:
  CloudSource() = default;
  CloudSource(const CloudSource&) = delete;
  CloudSource& operator=(const CloudSource&) = delete;
  CloudSource(CloudSource&&) = delete;
  CloudSource& operator=(CloudSource&&) = delete;
  virtual ~CloudSource() = default;

  virtual double voxel_mm() const = 0;
  virtual std::size_t block_count() const = 0;
  virtual BlockCoord block_coord(std::size_t i) const = 0;
  virtual Status read_block(std::size_t i, PreviewBlock& out) = 0;
};

// Receives a cloud's blocks by ascending (z, y, x).
class CloudSink {
 public:
  CloudSink() = default;
  CloudSink(const CloudSink&) = delete;
  CloudSink& operator=(const CloudSink&) = delete;
  CloudSink(CloudSink&&) = delete;
  CloudSink& operator=(CloudSink&&) = delete;
  virtual ~CloudSink() = default;

  virtual Status add_block(const PreviewBlock& block) = 0;
};

// A Cloud as a source (the cloud must outlive the view).
class CloudView final : public CloudSource {
 public:
  explicit CloudView(const Cloud& cloud) : cloud_(&cloud) {}
  double voxel_mm() const override { return cloud_->voxel_mm; }
  std::size_t block_count() const override { return cloud_->blocks.size(); }
  BlockCoord block_coord(std::size_t i) const override { return cloud_->blocks[i].coord; }
  Status read_block(std::size_t i, PreviewBlock& out) override;

 private:
  const Cloud* cloud_;
};

// Collects the blocks into `cloud`.
class CloudCollector final : public CloudSink {
 public:
  explicit CloudCollector(double voxel_mm) { cloud.voxel_mm = voxel_mm; }
  Status add_block(const PreviewBlock& block) override;

  Cloud cloud;
};

struct CloudFileRef {
  std::string path;
  // Empty: every voxel.
  std::string keep_path;
  // The receiver names its scratch files scratch_prefix + "-<name>.tmp".
  std::string scratch_prefix;
  double voxel_mm = 0.5;
  std::uint64_t blocks = 0;
  std::uint64_t voxels = 0;
  std::uint64_t bytes = 0;
};

std::vector<std::uint8_t> encode_cloud_ref(const CloudFileRef& ref);
Result<CloudFileRef> decode_cloud_ref(const std::uint8_t* data, std::size_t size);

// Writes a cloud to a file in the "cloud" layout (finish() patches the block count).
class CloudFileWriter final : public CloudSink {
 public:
  CloudFileWriter();
  ~CloudFileWriter() override;

  Status open(const std::string& path, double voxel_mm);
  Status add_block(const PreviewBlock& block) override;
  Status finish();
  std::uint64_t blocks() const noexcept { return blocks_; }
  std::uint64_t voxels() const noexcept { return voxels_; }
  std::uint64_t bytes() const noexcept;

 private:
  struct File;
  std::unique_ptr<File> file_;
  std::uint64_t blocks_ = 0;
  std::uint64_t voxels_ = 0;
};

// The size of a "cloud" file of `blocks` blocks and `voxels` voxels.
std::uint64_t cloud_file_bytes(std::uint64_t blocks, std::uint64_t voxels) noexcept;

// Reads a file in the "cloud" layout block by block; open() reads the block headers.
class CloudFileReader final : public CloudSource {
 public:
  CloudFileReader();
  ~CloudFileReader() override;

  // DataLoss for a file that does not hold a cloud.
  Status open(const std::string& path);
  double voxel_mm() const override { return voxel_mm_; }
  std::size_t block_count() const override { return index_.size(); }
  BlockCoord block_coord(std::size_t i) const override { return index_[i].coord; }
  std::uint32_t block_voxels(std::size_t i) const { return index_[i].voxels; }
  Status read_block(std::size_t i, PreviewBlock& out) override;
  std::uint64_t voxel_count() const noexcept { return voxels_; }

 private:
  struct Entry {
    BlockCoord coord{};
    std::uint32_t voxels = 0;
    std::uint64_t offset = 0;
  };
  struct File;
  std::unique_ptr<File> file_;
  double voxel_mm_ = 0.5;
  std::vector<Entry> index_;
  std::uint64_t voxels_ = 0;
  std::vector<std::uint8_t> buffer_;
};

struct MergeStats {
  std::uint64_t fragments = 0;
  std::uint64_t records = 0;
  // Sum of the record weights: the points the fragments fused.
  double points = 0;
  std::uint64_t voxels = 0;
  std::uint64_t with_normal = 0;
  // Tiles, fragment reads over all tiles (a fragment once per tile it meets), the most
  // voxels a tile held (with its halo).
  std::uint64_t tiles = 0;
  std::uint64_t fragment_reads = 0;
  std::uint64_t max_tile_voxels = 0;
};

struct MergeOptions {
  // Voxels per tile (without the halo); 0: one tile.
  std::uint64_t tile_voxels = 4'000'000;
  // A voxel gets no normal when the second eigenvalue of its normal cell's neighbourhood is
  // below this times the largest (NormalGrid's line_ratio). Stricter than the preview's 0.01:
  // at the outer fringe of a scan a neighbourhood can be one laser stripe, nearly a line,
  // whose fitted normal turns freely about the stripe and moves the mesh surface there by up
  // to about 1.3 mm. A voxel without a normal adds nothing to the mesh. See scanner/README.md.
  double normal_line_ratio = 0.1;
};

// Fragment `i` (in add() order) again, for TiledMerge::run().
using FragmentLoader = std::function<Result<Fragment>(std::size_t i)>;

// The tiled merge: add() every fragment (the census), then run() once.
class TiledMerge {
 public:
  explicit TiledMerge(double voxel_mm);
  TiledMerge(const TiledMerge&) = delete;
  TiledMerge& operator=(const TiledMerge&) = delete;
  TiledMerge(TiledMerge&& other) noexcept;
  TiledMerge& operator=(TiledMerge&& other) noexcept;
  ~TiledMerge();

  double voxel_mm() const noexcept;
  // Counts the voxels of the fragment's records moved by `corrected_from_world`.
  void add(const Fragment& fragment, const RigidTransform& corrected_from_world);
  // Distinct voxels and blocks counted so far.
  std::uint64_t voxel_count() const noexcept;
  std::uint64_t block_count() const noexcept;
  // Merges tile by tile into `sink` (weighted means, support, normals fitted on the merged
  // voxels and oriented towards the merged view direction); `load(i)` returns the fragment of
  // the i-th add(). Cancelled when `cancel` returns true.
  Status run(const FragmentLoader& load, const MergeOptions& options, CloudSink& sink,
             const CancelCheck& cancel = {});
  const MergeStats& stats() const noexcept;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};

// A TiledMerge of fragments held in memory.
class CloudMerger {
 public:
  explicit CloudMerger(double voxel_mm);

  void add(const Fragment& fragment, const RigidTransform& corrected_from_world);
  // Fits the normals and returns the cloud (one tile by default); the merger is empty
  // afterwards.
  Cloud finish(const MergeOptions& options = MergeOptions{0});
  const MergeStats& stats() const noexcept { return stats_; }

 private:
  TiledMerge merge_;
  std::vector<Fragment> fragments_;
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
  // Occupied cells (the size of the component table).
  std::uint64_t cells = 0;
};

// The global components of a cloud read twice: count() bins the voxels into cells and links
// them, filter() writes the kept voxels (blocks without voxels left are dropped).
class OutlierFilter {
 public:
  explicit OutlierFilter(const OutlierOptions& options) : options_(options) {}

  Status count(CloudSource& in, const CancelCheck& cancel = {});
  // The voxels filter() keeps (after count()).
  std::uint64_t kept() const noexcept { return stats_.kept; }
  // DataLoss when `in` is not the cloud count() read. With `keep`, bit i (of word i / 64) is
  // set for each kept voxel, i counting the voxels of `in` in order.
  Status filter(CloudSource& in, CloudSink& out, const CancelCheck& cancel = {},
                std::vector<std::uint64_t>* keep = nullptr);
  const OutlierStats& stats() const noexcept { return stats_; }

 private:
  struct Cell {
    std::uint32_t id = 0;
  };
  // The cell id of voxel `local` of block `coord` (by its centre).
  const Cell* cell_of(const BlockCoord& coord, std::uint32_t local) const;
  VoxelCoord cell_coord(const BlockCoord& coord, std::uint32_t local) const;
  // The kept voxels of `block` into `out`, numbered from `voxel` on (bits set in `keep`);
  // false when a voxel has no cell (the cloud changed between the passes).
  bool keep_block(const PreviewBlock& block, PreviewBlock& out, std::uint64_t& voxel,
                  std::vector<std::uint64_t>* keep) const;

  OutlierOptions options_;
  double voxel_mm_ = 0;
  double inverse_cell_ = 1;
  BlockGrid<Cell> cells_;
  // Per cell id: its voxels.
  std::vector<std::uint32_t> count_;
  // Per cell id: its component is kept.
  std::vector<bool> keep_;
  OutlierStats stats_;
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
  // Points per tile (without the halo); 0: one tile.
  std::uint64_t tile_points = 2'000'000;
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
  // Tiles, the most points a tile read (with its halo), the most edge vertices kept from one
  // tile for the next.
  std::uint64_t tiles = 0;
  std::uint64_t max_tile_points = 0;
  std::uint64_t max_carried_edges = 0;
};

// Receives a mesh as it is built: vertex i is the i-th vertex() call; a triangle refers to
// vertices already received.
class MeshSink {
 public:
  MeshSink() = default;
  MeshSink(const MeshSink&) = delete;
  MeshSink& operator=(const MeshSink&) = delete;
  MeshSink(MeshSink&&) = delete;
  MeshSink& operator=(MeshSink&&) = delete;
  virtual ~MeshSink() = default;

  virtual Status vertex(const Vec3& v) = 0;
  virtual Status triangle(const std::array<std::uint32_t, 3>& t) = 0;
};

// Meshes the oriented points of `cloud` tile by tile into `out`: vertices in world
// coordinates, triangles wound counter-clockwise seen from the side the normals point to.
// Points within 16 TSDF cells of the grid limit (+-2^20 cells) are skipped.
Status mesh_cloud(CloudSource& cloud, const MeshOptions& options, MeshSink& out, MeshStats& stats,
                  const CancelCheck& cancel = {});
// The same into a TriangleMesh.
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

// Binary little-endian PLY of a cloud in the layout of write_preview_ply()
// (flowengine_scanner/preview.h), streamed to every target at once; without targets it only
// counts.
class CloudPlyWriter final : public CloudSink {
 public:
  CloudPlyWriter();
  ~CloudPlyWriter() override;

  // Writes the header for `points` points.
  Status open(const std::vector<std::string>& targets, std::uint64_t points);
  Status add_block(const PreviewBlock& block) override;
  // FailedPrecondition when the points added differ from open()'s count.
  Status finish();
  // The size of each file.
  std::uint64_t bytes() const noexcept { return bytes_; }

 private:
  struct Files;
  std::unique_ptr<Files> files_;
  std::uint64_t points_ = 0;
  std::uint64_t added_ = 0;
  std::uint64_t bytes_ = 0;
};

// Binary little-endian PLY of a mesh: float x y z per vertex, uchar-count int faces. The
// vertices and the faces go to two scratch files (scratch prefix + "-vertices.tmp" and
// "-faces.tmp"); finish() writes each target (header, vertices, faces). The scratch files are
// removed by finish() and by the destructor. Without targets it only counts.
class MeshPlyWriter final : public MeshSink {
 public:
  MeshPlyWriter();
  MeshPlyWriter(const MeshPlyWriter&) = delete;
  MeshPlyWriter& operator=(const MeshPlyWriter&) = delete;
  MeshPlyWriter(MeshPlyWriter&&) = delete;
  MeshPlyWriter& operator=(MeshPlyWriter&&) = delete;
  ~MeshPlyWriter() override;

  Status open(const std::vector<std::string>& targets, const std::string& scratch_prefix);
  Status vertex(const Vec3& v) override;
  Status triangle(const std::array<std::uint32_t, 3>& t) override;
  Status finish();
  std::uint64_t vertices() const noexcept { return vertices_; }
  std::uint64_t triangles() const noexcept { return triangles_; }
  // The size of each target, and of the two scratch files together.
  std::uint64_t bytes() const noexcept;
  std::uint64_t scratch_bytes() const noexcept;

 private:
  struct Files;
  std::unique_ptr<Files> files_;
  std::uint64_t vertices_ = 0;
  std::uint64_t triangles_ = 0;
};

// Binary little-endian PLY: float x y z per vertex, uchar-count int faces (MeshPlyWriter
// with scratch files next to `path`).
Status write_mesh_ply(const std::string& path, const TriangleMesh& mesh);

}  // namespace fe::scanner
