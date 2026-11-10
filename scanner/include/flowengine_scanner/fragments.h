// Fragment fusion and storage (design §2.1, §2.3 S-6②): runs of posed frames that see about
// the same markers are fused at the output resolution into fragments, written to an
// append-only store on disk during Main and merged with a rigid correction each in Finalize.
//
// Fragment. A fragment holds the frames from its first frame until a frame whose set of
// inlier map markers has a Jaccard overlap below min_marker_overlap with the first frame's,
// whose event time is more than max_duration_ns after the first frame's, or that would make
// it exceed max_voxels voxels; that frame starts the next fragment. Lost frames are skipped;
// a frame of another world epoch closes the fragment and starts one in the new epoch. Points
// are fused in voxels of voxel_mm: the mean of the points, the mean unit direction from the
// points to the camera (the view direction) and the weight (points fused).
//
// Markers of a fragment: every map marker that was an inlier of at least one of its frames,
// with the mean of its world positions over those frames (frame pose x camera-frame
// observation). The poses were fitted to the map as it stood when the frames were tracked,
// so these are that map's coordinates within the pose residual: the "old" coordinates of
// the Kabsch correction after bundle adjustment.
//
// Compact record (12 bytes): a voxel in its record block (kRecordBlockSide^3 voxels):
//   u16 x y z   offset in the block, in units of block extent / 65536 (decoded at the unit's
//               centre: at most 1/131072 of the extent off, 0.06 um for 0.5 mm voxels)
//   u16 u v     octahedral encoding of the unit view direction, each on [-1, 1] in 65535 steps
//   u16 weight  points fused, saturated at 65535
// The record stores the view direction, not a normal: within one fragment the stripes are
// sparse at 0.1-0.2 mm (a voxel neighbourhood is mostly a line), so normals are fitted in
// Finalize on the merged grid and oriented with the merged view directions.
//
// Encoding of a fragment (little-endian): "FEFR" u32 version (1), u32 id, u32 world epoch,
// u64 first frame, u64 last frame, u32 frames fused, f64 voxel_mm, u32 marker count, markers
// (u32 id, f64 x y z, u32 observations), u32 block count, blocks (i32 x y z, u32 record
// count, records). A decoder rejects another magic, a newer version, truncated input,
// trailing bytes, a non-positive voxel size, first frame > last frame, a block coordinate
// outside [-2^16, 2^16), an empty block, a marker listed twice and a weight of 0.
//
// Store file. "FEFS" u32 version (1); then one entry per fragment, "FRAG" u32 size u64
// checksum (FNV-1a 64 of the payload) and the payload (a fragment encoding); then, once the
// store is finished, the index "FIDX" u32 count and per fragment u32 id, u32 world epoch, u64
// first frame, u64 last frame, u64 payload offset, u32 payload size, u32 records, u32
// markers, u64 checksum; and a 24-byte footer: u64 index offset, u64 checksum of the index
// (FNV-1a 64 from "FIDX" to the footer), u32 count, "FEND". Crash safety: every fragment is
// appended with its own checksum and written to the OS (fflush) before the next one; the
// footer is written last and the file is fsync'ed by finish(). open() trusts only a file
// with a valid footer and index; recover() scans an unfinished file from the start and keeps
// every complete fragment whose checksum holds (a crash loses at most the fragment being
// written).
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/voxel_grid.h"

namespace fe::scanner {

inline constexpr std::string_view kFragmentDataType = "scan.fragment";
inline constexpr std::uint32_t kFragmentFormatVersion = 1;
inline constexpr std::uint32_t kFragmentStoreFormatVersion = 1;
inline constexpr std::int32_t kRecordBlockSide = 16;
inline constexpr std::size_t kFragmentRecordBytes = 12;
inline constexpr double kMinOutputVoxelMm = 0.05;
inline constexpr double kMaxOutputVoxelMm = 10.0;

// The 12-byte record (see the file comment).
struct FragmentRecord {
  std::array<std::uint16_t, 3> offset{};
  std::array<std::uint16_t, 2> view{};
  std::uint16_t weight = 1;
};

struct FragmentBlock {
  // floor(world / (kRecordBlockSide * voxel_mm)) per axis.
  std::array<std::int32_t, 3> coord{};
  std::vector<FragmentRecord> records;
};

struct FragmentMarker {
  std::uint32_t id = 0;
  // Mean world position over the fragment's frames that had the marker as an inlier.
  Vec3 position;
  std::uint32_t observations = 0;
};

struct Fragment {
  // Increasing per run from 0, across world epochs.
  std::uint32_t id = 0;
  std::uint32_t world_epoch = 0;
  std::uint64_t first_frame = 0;
  std::uint64_t last_frame = 0;
  std::uint32_t frames = 0;
  double voxel_mm = 0.5;
  // By ascending ID.
  std::vector<FragmentMarker> markers;
  // By ascending coordinate (z, y, x); records in voxel order within a block.
  std::vector<FragmentBlock> blocks;

  std::size_t record_count() const noexcept;
};

// A record decoded: world position (mm), unit view direction and weight.
struct DecodedRecord {
  Vec3 position;
  Vec3 view;
  double weight = 0;
};

// Octahedral encoding of a unit vector into two u16 (and back).
std::array<std::uint16_t, 2> encode_octahedral(Vec3 unit) noexcept;
Vec3 decode_octahedral(const std::array<std::uint16_t, 2>& code) noexcept;

// The record of a point in block `coord` (records of points outside the block are clamped).
FragmentRecord make_record(Vec3 position, Vec3 view, double weight,
                           const std::array<std::int32_t, 3>& coord, double voxel_mm) noexcept;
DecodedRecord decode_record(const FragmentRecord& record, const std::array<std::int32_t, 3>& coord,
                            double voxel_mm) noexcept;

std::vector<std::uint8_t> encode_fragment(const Fragment& fragment);
Result<Fragment> decode_fragment(const std::uint8_t* data, std::size_t size);

struct FragmentOptions {
  // Output point spacing (mm), kMinOutputVoxelMm .. kMaxOutputVoxelMm (0.5, 0.2 or 0.1).
  double voxel_mm = 0.5;
  // Jaccard overlap of a frame's inlier markers with the fragment's first frame's below which
  // the frame starts a new fragment, 0 .. 1.
  double min_marker_overlap = 0.5;
  // A frame more than this after the fragment's first frame starts a new one (ns, > 0).
  std::int64_t max_duration_ns = 2'000'000'000;
  // A fragment closes once it holds this many voxels (>= 1).
  std::size_t max_voxels = std::size_t{1} << 20U;
};

// InvalidArgument for out-of-range options.
Status validate_fragment_options(const FragmentOptions& options);

struct FragmentStats {
  std::uint64_t frames_fused = 0;
  std::uint64_t frames_lost = 0;
  std::uint64_t points_fused = 0;
  // Points too far from the origin (|world| > 2^20 voxels) or not finite.
  std::uint64_t points_rejected = 0;
  std::uint64_t fragments = 0;
  std::uint64_t records = 0;
  // Why fragments closed.
  std::uint64_t closed_by_markers = 0;
  std::uint64_t closed_by_time = 0;
  std::uint64_t closed_by_voxels = 0;
  std::uint64_t closed_by_epoch = 0;
};

class FragmentFusion {
 public:
  explicit FragmentFusion(FragmentOptions options = {});

  const FragmentOptions& options() const noexcept { return options_; }

  // Adds one posed frame (event time in ns). When the frame closes the open fragment, that
  // fragment is moved to the pending one (encode it with finish_step()); a pending fragment
  // not finished yet is finished first, synchronously. Returns true when it closed one.
  bool add(const PosedFrame& frame, std::int64_t event_time_ns);
  // Closes the open fragment (end of the scan); false when it is empty.
  bool close();

  // Converts up to `max_blocks` grid blocks of the pending fragment into records; returns
  // true and fills `out` once the pending fragment is complete. Bounded steps keep the
  // per-frame cost of closing a large fragment small.
  bool finish_step(std::size_t max_blocks, Fragment& out);
  bool has_pending() const noexcept { return pending_.active; }

  const FragmentStats& stats() const noexcept { return stats_; }
  std::size_t open_voxels() const noexcept { return open_.grid.voxel_count(); }

 private:
  struct Voxel {
    // Running mean of the points relative to the voxel's corner (mm), summed view directions.
    std::array<float, 3> mean{};
    std::array<float, 3> view{};
    float weight = 0;
  };
  struct MarkerSum {
    Vec3 sum;
    std::uint32_t count = 0;
  };
  struct Open {
    bool active = false;
    std::uint32_t epoch = 0;
    std::uint64_t first_frame = 0;
    std::uint64_t last_frame = 0;
    std::uint32_t frames = 0;
    std::int64_t first_time_ns = 0;
    std::vector<std::uint32_t> start_markers;
    std::unordered_map<std::uint32_t, MarkerSum> markers;
    BlockGrid<Voxel> grid;
  };
  struct Pending {
    bool active = false;
    Fragment fragment;
    BlockGrid<Voxel> grid;
    std::vector<std::uint32_t> order;
    std::size_t next = 0;
    // Record blocks by packed coordinate -> index into fragment.blocks.
    std::unordered_map<std::uint64_t, std::size_t> record_blocks;
  };

  void start(const PosedFrame& frame, std::int64_t event_time_ns,
             const std::vector<std::uint32_t>& markers);
  void integrate(const PosedFrame& frame);
  // Moves the open fragment to pending (finishing a previous pending one synchronously).
  void close_open();
  // finish_step() of the pending fragment only (not of ready_).
  bool step_pending(std::size_t max_blocks, Fragment& out);

  FragmentOptions options_;
  Open open_;
  Pending pending_;
  // Finished synchronously because another fragment closed before it was complete.
  std::vector<Fragment> ready_;
  std::uint32_t next_id_ = 0;
  FragmentStats stats_;
};

// One fragment of a store's index.
struct FragmentIndexEntry {
  std::uint32_t id = 0;
  std::uint32_t world_epoch = 0;
  std::uint64_t first_frame = 0;
  std::uint64_t last_frame = 0;
  // Of the payload (after its 16-byte entry header).
  std::uint64_t offset = 0;
  std::uint32_t size = 0;
  std::uint32_t records = 0;
  std::uint32_t markers = 0;
  std::uint64_t checksum = 0;
};

std::uint64_t fnv1a64(const std::uint8_t* data, std::size_t size,
                      std::uint64_t seed = 0xcbf29ce484222325ULL) noexcept;

// Appends fragments to a store file (see the file comment). Not thread-safe.
class FragmentStoreWriter {
 public:
  FragmentStoreWriter() = default;
  FragmentStoreWriter(const FragmentStoreWriter&) = delete;
  FragmentStoreWriter& operator=(const FragmentStoreWriter&) = delete;
  FragmentStoreWriter(FragmentStoreWriter&& other) noexcept;
  FragmentStoreWriter& operator=(FragmentStoreWriter&& other) noexcept;
  ~FragmentStoreWriter();

  // Creates (truncates) `path` and writes the file header.
  Status open(const std::string& path);
  // Appends one fragment encoding (checked with decode_fragment()).
  Status append(const std::uint8_t* payload, std::size_t size);
  // Writes the index and the footer, flushes, fsyncs and closes the file.
  Status finish();
  // Closes without an index (the file is left unfinished).
  void abandon() noexcept;

  bool is_open() const noexcept { return file_ != nullptr; }
  bool finished() const noexcept { return finished_; }
  const std::string& path() const noexcept { return path_; }
  const std::vector<FragmentIndexEntry>& index() const noexcept { return index_; }
  std::uint64_t bytes() const noexcept { return offset_; }

 private:
  Status write(const void* data, std::size_t size);

  std::FILE* file_ = nullptr;
  std::string path_;
  std::uint64_t offset_ = 0;
  bool finished_ = false;
  std::vector<FragmentIndexEntry> index_;
};

// Reads a store file. Thread-compatible (one reader per thread).
class FragmentStoreReader {
 public:
  // A finished store: DataLoss for a missing or bad footer or index, entries beyond the file
  // or overlapping; NotFound when the file does not exist.
  static Result<FragmentStoreReader> open(const std::string& path);
  // Any store, finished or not: scans the entries from the start and keeps the complete ones
  // whose checksum holds, stopping at the first that does not.
  static Result<FragmentStoreReader> recover(const std::string& path);

  const std::vector<FragmentIndexEntry>& index() const noexcept { return index_; }
  std::uint64_t file_size() const noexcept { return size_; }
  // The payload of index entry `i`, its checksum verified (DataLoss otherwise).
  Result<std::vector<std::uint8_t>> read(std::size_t i) const;
  Result<Fragment> fragment(std::size_t i) const;
  // The markers of index entry `i`, read from the start of its payload only (the records are
  // not read, so the payload checksum is not verified; fragment() verifies it). DataLoss for a
  // payload whose header does not decode or does not match the index entry.
  Result<std::vector<FragmentMarker>> markers(std::size_t i) const;

 private:
  std::string path_;
  std::uint64_t size_ = 0;
  std::vector<FragmentIndexEntry> index_;
};

}  // namespace fe::scanner
