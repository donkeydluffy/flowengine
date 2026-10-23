// Segment files of a recording: chunk assembly, the summary (index) and footer, segment
// rolling, capacity, retention, the disk-full policy and the write bandwidth limit
// (FR-REC-005). Used by the recorder's writer thread only; not thread-safe.
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/status.h"

#include "recording/format.h"

namespace fe::recording::detail {

// Writer counters, read by the recorder for RecorderStats.
struct WriterStats {
  std::uint64_t bytes_written = 0;
  std::uint64_t chunks_written = 0;
  std::uint64_t segments_written = 0;
  std::uint64_t segments_deleted = 0;
  std::uint64_t disk_full = 0;
  std::uint64_t throttled_ns = 0;
};

// What the recorder must do after a failed write.
enum class WriteFailure : std::uint8_t {
  None = 0,
  // The chunk was dropped; record packets as HeaderOnly from now on (DiskFullPolicy).
  Degrade = 1,
  // The recording cannot continue.
  Stop = 2,
};

class SegmentWriter {
 public:
  struct Config {
    std::shared_ptr<RecordingStorage> storage;
    std::string directory;
    RecordingLimits limits;
    std::shared_ptr<RecordingCodec> compression;
    std::shared_ptr<RecordingCodec> encryption;
    // Metadata written at the start of every segment ("fe.segment.index" is added).
    StringPairs metadata;
    // The recorder clock (segment ages for retention).
    std::function<std::int64_t()> clock;
    // Counters stored in each segment's summary (optional).
    std::function<std::vector<std::pair<std::string, std::uint64_t>>()> statistics;
  };

  explicit SegmentWriter(Config config);
  SegmentWriter(const SegmentWriter&) = delete;
  SegmentWriter& operator=(const SegmentWriter&) = delete;
  SegmentWriter(SegmentWriter&&) = delete;
  SegmentWriter& operator=(SegmentWriter&&) = delete;
  ~SegmentWriter();

  // Creates the directory and the first segment.
  Status open();

  // Header records, written at once (after the open chunk) and repeated at the start of
  // every later segment and in each summary.
  Status add_graph(const RecordedGraph& graph);
  Status add_plan(const RecordedPlan& plan);
  Status add_channel(const RecordedChannel& channel);
  Status add_membership(const RecordedMembership& membership);
  Status add_source(const RecordedGraphSource& source);

  // The open chunk: the caller encodes entries into chunk() and reports each with
  // note_entry(); `channel` is the packet channel (0 for other entries).
  ByteWriter& chunk() noexcept { return chunk_; }
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): sequence, time, channel.
  void note_entry(std::uint64_t sequence, std::int64_t time_ns, std::uint32_t channel, bool packet);
  std::size_t chunk_bytes() const noexcept { return chunk_.bytes().size(); }
  bool chunk_empty() const noexcept { return open_.entries == 0; }
  // Packet entries, entries and the first sequence of the open chunk (lost if it cannot
  // be written; its entries have consecutive sequences).
  std::uint32_t chunk_packets() const noexcept { return open_.packets; }
  std::uint32_t chunk_entries() const noexcept { return open_.entries; }
  std::uint64_t chunk_first_sequence() const noexcept { return open_.first_sequence; }

  // Writes the open chunk (no-op when empty). On a failure the chunk is discarded and the
  // reason is reported through `failure` (the returned status says why).
  Status flush_chunk(WriteFailure& failure);
  // Closes the open segment with its summary and footer.
  Status close();

  const WriterStats& stats() const noexcept { return stats_; }
  // The last flush_chunk() discarded its chunk (it was not written).
  bool last_chunk_lost() const noexcept { return last_chunk_lost_; }

 private:
  struct Segment {
    std::uint32_t index = 0;
    std::string path;
    std::uint64_t bytes = 0;
    std::int64_t closed_ns = 0;
    // Chunks written into it.
    std::size_t chunks = 0;
  };

  Status open_segment();
  // `final`: the recording ends (no segment follows; retention counts this one).
  Status close_segment(bool final);
  // After a failed write: closes the open file without a summary and continues in a new
  // segment on the next write.
  void abandon_segment() noexcept;
  // Header records of a new segment or summary.
  std::vector<std::uint8_t> header_records() const;
  // Writes `bytes` to the open file under the bandwidth limit; counts them.
  Status write(const std::vector<std::uint8_t>& bytes);
  // Applies retention after a segment was closed.
  void apply_retention(bool final);
  // Deletes the oldest closed segment; false when there is none.
  bool drop_oldest();
  std::uint64_t total_bytes() const noexcept;
  // The open chunk as a Chunk record (codecs applied).
  Status encode_chunk(std::vector<std::uint8_t>& record);
  // ResourceExhausted when `record_bytes` (and the summary) would exceed max_total_bytes.
  Status check_capacity(std::size_t record_bytes) const;
  // Writes the record, applying DropOldestSegment on a full disk.
  Status write_with_policy(const std::vector<std::uint8_t>& record);
  // DropOldestSegment: deletes the oldest segment (the open one when no other is left);
  // false when there is nothing to delete.
  Result<bool> make_room();
  // Writes the record once and indexes it (no policy).
  Status write_chunk(const std::vector<std::uint8_t>& record);
  Status add_header(Op op, std::vector<std::uint8_t> body);

  Config config_;
  std::unique_ptr<RecordingFile> file_;
  Segment current_;
  std::deque<Segment> closed_;
  std::uint32_t next_index_ = 1;
  // The open segment's chunks (offsets within it) for its index.
  std::vector<ChunkInfo> index_;
  // Header records in first-seen order, by op.
  std::vector<std::pair<Op, std::vector<std::uint8_t>>> headers_;
  ByteWriter chunk_;
  ChunkInfo open_;
  std::set<std::uint32_t> open_channels_;
  bool degraded_ = false;
  bool last_chunk_lost_ = false;
  // Steady-clock time of the last ClockSync record.
  std::int64_t last_sync_ns_ = 0;
  // Bandwidth limit: the steady-clock time the next write may start.
  std::int64_t write_allowed_ns_ = 0;
  WriterStats stats_;
};

}  // namespace fe::recording::detail
