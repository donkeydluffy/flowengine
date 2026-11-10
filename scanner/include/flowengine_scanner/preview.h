// Preview fusion (design §2.4 S-6①): a sparse voxel grid that averages the posed laser points
// of every frame in the world frame, and PreviewDelta, the payload scan.preview_fusion sends
// to the renderer.
//
// Grid. Voxels of voxel_mm (>= kMinPreviewVoxelMm) are grouped into blocks of
// kPreviewBlockSide^3 voxels. Blocks live in an open-addressing hash (linear probing) keyed by
// their integer block coordinate; a block holds a dense index of its 512 voxels, so a point
// costs one block lookup (usually the previous point's block) and one array access. A voxel
// keeps the running mean of its points, the sum of the unit directions from its points to the
// camera, its weight (points fused), the number of distinct frames that added points, and its
// normal.
//
// Normals. Points3D carries no normal, and one stripe only gives the surface's tangent along
// the stripe. The normal of a voxel is fitted when its block is emitted: the eigenvector of the
// smallest eigenvalue of the covariance of the voxel means within normal_radius voxels on each
// axis (3 x 3 x 3 for radius 1), oriented towards the sensor (positive dot product with the
// summed view directions). Only voxels that received points since the last delta are refitted;
// fewer than 4 neighbourhood means, or a neighbourhood that is close to a line, keep the
// previous normal (zero until a first fit succeeds).
//
// Deltas. Every block that changed since the previous delta is sent with its full contents
// (every voxel), never as an increment, so applying a delta replaces those blocks. Merging two
// consecutive deltas (merge_preview_deltas(), the Coalesce function of the graph output) keeps
// every block of either, the newer contents winning: a consumer that applies every delta it
// receives ends with exactly the producer's blocks, however many deltas were merged. A delta
// with `reset` set tells the consumer to drop every block first (a new world epoch, or the
// first delta of a run). Deltas are numbered from 1 per producer; a delta covers
// [first_delta, last_delta], and the consumer sees a gap when first_delta is not its previous
// last_delta + 1 (PreviewMirror checks it).
//
// Encoding (little-endian; IEEE-754): "FEPV" u32 version (1), u64 frame, u32 world epoch,
// u32 flags (bit 0 reset), f64 voxel_mm, u64 first_delta, u64 last_delta, u32 block count,
// blocks (i32 x y z, u32 voxel count, voxels: u16 index, u16 frames, f32 position x y z,
// f32 normal x y z, f32 weight). A decoder rejects another magic, a newer version, truncated
// input, trailing bytes, unknown flags, a non-positive voxel size, first_delta == 0 or
// first_delta > last_delta, a block coordinate outside (-2^20, 2^20), a block without voxels,
// voxel indices >= 512 or not strictly increasing, a voxel with 0 frames, and a block that
// appears twice.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/math.h"
#include "flowengine_scanner/payloads.h"

namespace fe::scanner {

inline constexpr std::string_view kPreviewDeltaDataType = "scan.preview_delta";
inline constexpr std::uint32_t kPreviewDeltaFormatVersion = 1;
inline constexpr std::int32_t kPreviewBlockSide = 8;
inline constexpr std::uint32_t kPreviewBlockVoxels = 512;
inline constexpr double kMinPreviewVoxelMm = 0.5;
// Encoded size of one voxel and of a block's header.
inline constexpr std::size_t kPreviewVoxelBytes = 32;
inline constexpr std::size_t kPreviewBlockHeaderBytes = 16;

struct PreviewVoxel {
  // x + 8 y + 64 z within the block.
  std::uint16_t index = 0;
  // World frame (mm): the mean of the voxel's points.
  std::array<float, 3> position{};
  // Unit normal towards the sensor; zero while unknown.
  std::array<float, 3> normal{};
  // Points fused into the voxel.
  float weight = 0;
  // Distinct frames that contributed points (saturates at 65535), >= 1.
  std::uint16_t frames = 1;
};

inline bool operator==(const PreviewVoxel& a, const PreviewVoxel& b) noexcept {
  return a.index == b.index && a.position == b.position && a.normal == b.normal &&
         a.weight == b.weight && a.frames == b.frames;
}

struct PreviewBlock {
  // Block coordinate: floor(world / (kPreviewBlockSide * voxel_mm)) per axis.
  std::array<std::int32_t, 3> coord{};
  // Every voxel of the block, by ascending index.
  std::vector<PreviewVoxel> voxels;
};

inline bool operator==(const PreviewBlock& a, const PreviewBlock& b) noexcept {
  return a.coord == b.coord && a.voxels == b.voxels;
}

struct PreviewDelta {
  // The newest posed frame whose points are included.
  std::uint64_t frame = 0;
  std::uint32_t world_epoch = 0;
  // Drop every block before applying this delta.
  bool reset = false;
  double voxel_mm = kMinPreviewVoxelMm;
  // Producer delta numbers this delta covers (merged deltas cover several).
  std::uint64_t first_delta = 1;
  std::uint64_t last_delta = 1;
  std::vector<PreviewBlock> blocks;
};

std::vector<std::uint8_t> encode_preview_delta(const PreviewDelta& delta);
Result<PreviewDelta> decode_preview_delta(const std::uint8_t* data, std::size_t size);

// The delta that applying `queued` and then `incoming` amounts to: every block of either (the
// incoming contents win), frame, epoch and voxel size of `incoming`, the reset flag of either,
// first_delta of `queued` and last_delta of `incoming`. When `incoming` resets, `queued`'s
// blocks are not kept. InvalidArgument when either does not decode, when incoming.first_delta
// is not queued.last_delta + 1, or when `incoming` does not reset but has another epoch or
// voxel size. Copies block bytes without decoding the voxels.
Result<std::vector<std::uint8_t>> merge_preview_deltas(const std::uint8_t* queued,
                                                       std::size_t queued_size,
                                                       const std::uint8_t* incoming,
                                                       std::size_t incoming_size);

// Hash of a block's contents (coordinate and voxels, as encoded). The digest of a set of
// blocks is the sum of their hashes (mod 2^64), independent of their order.
std::uint64_t preview_block_hash(const PreviewBlock& block);
std::uint64_t preview_digest(const std::vector<PreviewBlock>& blocks);

// Binary little-endian PLY of every voxel: float x y z nx ny nz weight, ushort frames.
Status write_preview_ply(const std::string& path, const std::vector<PreviewBlock>& blocks);

struct PreviewFusionOptions {
  double voxel_mm = kMinPreviewVoxelMm;
  // Neighbourhood of the normal fit, in voxels on each axis (1: 3 x 3 x 3), 1 .. 3.
  int normal_radius = 1;
};

// InvalidArgument for out-of-range options.
Status validate_preview_fusion_options(const PreviewFusionOptions& options);

struct PreviewFusionStats {
  std::uint64_t frames_fused = 0;
  // Lost frames (not fused).
  std::uint64_t frames_lost = 0;
  std::uint64_t points_fused = 0;
  // Points too far from the origin for the block coordinates (|world| > 2^20 voxels).
  std::uint64_t points_rejected = 0;
  // State clears (world epoch changes and clear()).
  std::uint64_t resets = 0;
  std::uint64_t deltas = 0;
};

class PreviewFusion {
 public:
  explicit PreviewFusion(PreviewFusionOptions options = {});

  const PreviewFusionOptions& options() const noexcept { return options_; }

  // Fuses one frame's points (left camera frame) with its pose. A pose of another world epoch
  // than the state's first clears the state (even when the frame is lost). Lost frames are
  // not fused: returns false.
  bool integrate(const FramePose& pose, const Points3D& points);

  // The blocks changed since the previous delta, with their full contents (normals refitted
  // where points arrived). Returns false and leaves `out` alone when there is nothing to send
  // (no block changed and no reset pending). The first delta, and the first after a clear,
  // has `reset` set.
  bool take_delta(PreviewDelta& out);

  // Empties the grid; the next delta resets the consumer. Delta numbering continues.
  void clear();

  // Every block with its full contents as last sent (or as it would be sent now for blocks
  // changed since the last delta, without refitting their normals).
  void snapshot(std::vector<PreviewBlock>& out) const;

  std::uint32_t world_epoch() const noexcept { return epoch_; }
  std::size_t block_count() const noexcept { return blocks_.size(); }
  std::size_t voxel_count() const noexcept { return voxels_.size(); }
  const PreviewFusionStats& stats() const noexcept { return stats_; }

 private:
  struct Voxel {
    // Running mean of the points, relative to the voxel's corner (mm).
    std::array<float, 3> mean{};
    // Sum of the unit directions from the points to the camera.
    std::array<float, 3> view{};
    std::array<float, 3> normal{};
    float weight = 0;
    // Weight at the last normal fit.
    float fitted_weight = 0;
    // The low 32 bits of the last frame that added points, and the distinct frames.
    std::uint32_t last_frame = 0;
    std::uint16_t frames = 0;
  };
  // One bit per voxel of a block.
  using VoxelMask = std::array<std::uint64_t, kPreviewBlockVoxels / 64>;
  struct Block {
    std::array<std::int32_t, 3> coord{};
    bool dirty = false;
    // Voxels that exist, and voxels that received points since the last delta.
    VoxelMask occupied{};
    VoxelMask touched{};
  };
  struct Slot {
    std::uint64_t key = 0;
    std::uint32_t block = 0;
  };

  static constexpr std::uint32_t kNone = 0xFFFFFFFFU;

  // Block index of a block coordinate, or kNone.
  std::uint32_t find_block(const std::array<std::int32_t, 3>& coord) const;
  std::uint32_t find_or_add_block(const std::array<std::int32_t, 3>& coord);
  void grow_table();
  // A block and its 26 neighbours (x fastest, -1 .. 1 per axis; the block itself is
  // kCentre): block index, kNone when absent, kUnknown until looked up.
  using Neighbours = std::array<std::uint32_t, 27>;
  static constexpr std::uint32_t kUnknown = 0xFFFFFFFEU;
  static constexpr std::size_t kCentre = 13;
  std::uint32_t neighbour(std::uint32_t block, Neighbours& blocks, std::size_t which) const;
  // Refits the normal of voxel `local` of `block` (`blocks`: its neighbours, filled lazily).
  void fit_normal(std::uint32_t block, Neighbours& blocks, std::uint32_t local);
  void fill_block(std::uint32_t block, PreviewBlock& out) const;

  PreviewFusionOptions options_;
  std::uint32_t epoch_ = 0;
  bool has_epoch_ = false;
  bool pending_reset_ = true;
  std::uint64_t next_delta_ = 1;
  std::uint64_t last_frame_ = 0;
  std::vector<Slot> table_;
  std::size_t table_mask_ = 0;
  std::vector<Block> blocks_;
  // kPreviewBlockVoxels voxel indices (kNone when empty) per block.
  std::vector<std::uint32_t> voxel_index_;
  std::vector<Voxel> voxels_;
  std::vector<std::uint32_t> dirty_;
  PreviewFusionStats stats_;
};

// A consumer's copy of the preview: applies deltas in arrival order.
class PreviewMirror {
 public:
  // FailedPrecondition when the delta does not follow the previous one (first_delta is not
  // the previous last_delta + 1): deltas were lost and the copy is incomplete. The delta is
  // applied anyway.
  Status apply(const PreviewDelta& delta);

  std::uint64_t digest() const noexcept { return digest_; }
  std::size_t voxel_count() const noexcept { return voxels_; }
  std::uint64_t last_delta() const noexcept { return last_delta_; }
  // Blocks by packed coordinate.
  const std::unordered_map<std::uint64_t, PreviewBlock>& blocks() const noexcept { return blocks_; }
  void clear();

 private:
  std::unordered_map<std::uint64_t, PreviewBlock> blocks_;
  std::unordered_map<std::uint64_t, std::uint64_t> hashes_;
  std::uint64_t digest_ = 0;
  std::size_t voxels_ = 0;
  std::uint64_t last_delta_ = 0;
};

// The packed key PreviewMirror uses for a block coordinate (21 bits per axis).
std::uint64_t preview_block_key(const std::array<std::int32_t, 3>& coord) noexcept;

}  // namespace fe::scanner
