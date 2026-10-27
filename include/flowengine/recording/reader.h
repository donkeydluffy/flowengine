// Reading recordings (flowengine/recording/recording.h, docs/recording-format.md): the
// metadata, the chunk index, and the recorded entries in recording order, filtered by
// channel (recording point x observed edge), time and sequence, with seek. Replay
// (B6) is built on this API.
//
// A recording is a directory of segment files, or a single segment file. Segments that
// were not closed (a crash, a cut-off copy) are read up to their last complete record:
// RecordingInfo::truncated is set and SegmentInfo says where. Readers accept every format
// version with the same major version and skip records they do not know (NFR-COMP-003).
#pragma once

#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/debug.h"
#include "flowengine/event.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/recording/recording.h"
#include "flowengine/status.h"

namespace fe::recording {

// Format version this SDK writes; readers accept any minor version of this major version.
inline constexpr std::uint16_t kFormatMajor = 1;
inline constexpr std::uint16_t kFormatMinor = 6;

struct RecordedPort {
  std::string id;
  std::string data_type;
  std::uint32_t schema_id = 0;
  std::uint32_t schema_version = 0;
};

struct RecordedNode {
  std::string id;
  std::string type_id;
  SemVer version;
  std::string implementation_version;
  std::vector<RecordedPort> inputs;
  std::vector<RecordedPort> outputs;
};

struct RecordedEdge {
  std::string id;
  std::string from_node;
  std::string from_port;
  std::string to_node;
  std::string to_port;
};

// A graph revision seen by the recording (consistency metadata, FR-REC-006).
struct RecordedGraph {
  std::string name;
  std::uint64_t revision = 0;
  std::vector<RecordedNode> nodes;
  std::vector<RecordedEdge> edges;
};

struct RecordedPhase {
  PhaseKind phase = PhaseKind::Main;
  std::string graph;
  std::uint64_t graph_revision = 0;
};

// A Run Plan described with Recorder::describe().
struct RecordedPlan {
  std::string name;
  std::uint64_t revision = 0;
  std::vector<RecordedPhase> phases;
};

// A channel: one recording point observing one edge of one graph revision (and phase).
// Packets of OutputPort / Phase / Run points were emitted by from_node.from_port; InputPort
// and Edge packets travelled the edge to to_node.to_port.
struct RecordedChannel {
  std::uint32_t id = 0;
  // The point (index into RecordingPolicy::points) and its definition.
  std::uint32_t point = 0;
  PointKind point_kind = PointKind::Run;
  RecordLevel level = RecordLevel::HeaderMetadata;
  std::string graph;
  std::uint64_t graph_revision = 0;
  std::optional<PhaseKind> phase;
  std::uint64_t plan_run_id = 0;
  std::string edge;
  std::string from_node;
  std::string from_port;
  std::string to_node;
  std::string to_port;
};

// The Membership Epoch of a graph instance whose edges were offered to the recorder (format
// 1.3; FR-REC-006): one per graph revision, Run, phase and epoch.
struct RecordedMembership {
  std::string graph;
  std::uint64_t graph_revision = 0;
  std::uint64_t plan_run_id = 0;
  std::optional<PhaseKind> phase;
  std::uint64_t membership_epoch = 0;
  // Record time (recorder clock) when the recorder first saw the instance.
  std::int64_t time_ns = 0;
};

// Where a recorded graph revision came from (format 1.5; FR-REC-006), as the application that
// loaded it tells the recorder (Recorder::describe_source()): the control plane names the
// repository revision of the graph document, which outlives the process-local
// GraphRevision::revision() numbers a recording otherwise holds.
struct RecordedGraphSource {
  std::string graph;
  std::uint64_t graph_revision = 0;
  // The revision of the document the graph was loaded from.
  std::uint64_t source_revision = 0;
  // The Membership Epoch of the instance that ran the revision.
  std::uint64_t membership_epoch = 0;
};

// A chunk codec the recording was written with (format 1.6): ChunkInfo::compression and
// ::encryption name it by `id`.
struct RecordedCodec {
  std::uint32_t id = 0;
  // Compression (false) or encryption (true).
  bool encryption = false;
  std::string name;
  std::uint32_t version = 0;
};

// Steady clock and system clock (since the epoch) read together, nanoseconds: maps record
// times (recorder clock, by default the steady clock) to wall time (FR-REC-006).
struct ClockSync {
  std::int64_t steady_ns = 0;
  std::int64_t system_ns = 0;
};

// One chunk of a segment, from the index (or from the chunk itself when the segment has no
// index). Times are record times of the recorder clock.
struct ChunkInfo {
  std::size_t segment = 0;
  std::uint64_t offset = 0;
  std::uint64_t first_sequence = 0;
  std::uint64_t last_sequence = 0;
  std::int64_t min_time_ns = 0;
  std::int64_t max_time_ns = 0;
  std::uint32_t entries = 0;
  std::uint32_t packets = 0;
  std::uint64_t stored_bytes = 0;
  std::uint64_t raw_bytes = 0;
  std::uint32_t compression = 0;
  std::uint32_t encryption = 0;
  // Channels with packets in the chunk, increasing.
  std::vector<std::uint32_t> channels;
};

struct SegmentInfo {
  std::string path;
  std::uint64_t size = 0;
  // Closed with its index and footer.
  bool complete = false;
  // Not complete: bytes after the last complete record (ignored), and why reading stopped.
  std::uint64_t ignored_bytes = 0;
  std::string truncation;
};

struct RecordingInfo {
  // Format version of the first segment.
  std::uint16_t format_major = 0;
  std::uint16_t format_minor = 0;
  // Consistency metadata of the first segment, in record order: "fe.engine.version",
  // "fe.platform", "fe.arch", "fe.compiler", "fe.recording.id", "fe.policy.*", ... and
  // RecordingPolicy::user_metadata (FR-REC-006, NFR-DET-001).
  std::vector<std::pair<std::string, std::string>> metadata;
  std::vector<RecordedGraph> graphs;
  std::vector<RecordedPlan> plans;
  std::vector<RecordedChannel> channels;
  std::vector<ClockSync> clock_syncs;
  // The recorder's cumulative counters ("packets_dropped", ...) as stored when the last
  // complete segment was closed (empty when no segment is complete).
  std::vector<std::pair<std::string, std::uint64_t>> statistics;
  std::vector<SegmentInfo> segments;
  std::vector<ChunkInfo> chunks;
  // Some segment was not complete.
  bool truncated = false;
  std::uint64_t entries = 0;
  std::uint64_t packets = 0;
  std::uint64_t first_sequence = 0;
  std::uint64_t last_sequence = 0;
  std::int64_t min_time_ns = 0;
  std::int64_t max_time_ns = 0;
  // Membership Epochs of the graph instances recorded (format 1.3; empty in older
  // recordings, whose packet headers still carry the epoch they were stamped with).
  std::vector<RecordedMembership> memberships;
  // Sources of graph revisions (format 1.5; empty in older recordings and for graphs whose
  // source no one described).
  std::vector<RecordedGraphSource> sources;
  // Chunk codecs (format 1.6; empty in older recordings, which name their codecs only by the
  // ids of their chunks and the "fe.policy.compression" / "fe.policy.encryption" metadata).
  std::vector<RecordedCodec> codecs;

  // The metadata value of `key`, or empty.
  std::string metadata_value(std::string_view key) const;
  // The statistic `key`, or 0.
  std::uint64_t statistic(std::string_view key) const;
  // nullptr if absent.
  const RecordedChannel* channel(std::uint32_t id) const noexcept;
};

enum class EntryKind : std::uint8_t {
  Packet = 0,
  // An engine event, or a log record (TimelineEntry::log).
  Timeline = 1,
  // Records lost here (LossRecord).
  Loss = 2,
  Trigger = 3,
  Artifact = 4,
  // The packet level cap changed (degradation or recovery).
  LevelChange = 5,
  // A debug session acted: a stop, a resume, the debug taint of a run (DebugRecord; format
  // 1.1, skipped by 1.0 readers), or a packet intervention (format 1.2 Intervention entries,
  // skipped by 1.0 and 1.1 readers).
  Debug = 6,
};

std::string_view entry_kind_name(EntryKind kind) noexcept;

struct RecordedPacket {
  std::uint32_t channel = 0;
  // The level written (below the channel's level when degraded).
  RecordLevel level = RecordLevel::HeaderOnly;
  bool degraded = false;
  bool control = false;
  // Payloads of the packet as emitted (present in `packet` for FullPayload only).
  std::uint32_t payload_count = 0;
  std::uint64_t payload_bytes = 0;
  // Header, metadata (HeaderMetadata and above) and payloads (FullPayload), the payload
  // bytes copied into ReaderOptions::pool buffers (recorded as CopyReason::Spill there).
  PacketRef packet;
};

struct TimelineEntry {
  // A log record from Recorder::log_sink() (event.kind Alert, severity = log level), else
  // an event of the engine's event stream.
  bool log = false;
  // Kind, severity, times, context, component, message and error (code and message). The
  // typed payloads (Event::config, ::operation, ...) are summarized in `details`.
  Event event;
  // E.g. {"config.epoch", "3"}, {"operation.state", "Succeeded"}, {"run_event", "PhaseFailed"}.
  std::vector<std::pair<std::string, std::string>> details;
};

enum class LossReason : std::uint8_t {
  // The writer queue was full (OverflowPolicy::DropNewest / DegradeLevel).
  QueueFull = 0,
  // The recording stopped with records still arriving or queued.
  Stopped = 1,
  // The disk-full policy dropped records (or a segment).
  DiskFull = 2,
  // The recorder's event subscription lost events.
  EventGap = 3,
};

std::string_view loss_reason_name(LossReason reason) noexcept;

struct LossRecord {
  // Packet channel concerned; 0 = timeline or several channels.
  std::uint32_t channel = 0;
  std::uint64_t count = 0;
  LossReason reason = LossReason::QueueFull;
};

struct TriggerRecord {
  std::string reason;
  // The packet window written for it (record times).
  std::int64_t window_from_ns = 0;
  std::int64_t window_to_ns = 0;
};

struct LevelChangeRecord {
  RecordLevel level = RecordLevel::FullPayload;
  std::string reason;
};

// An EventKind::Debug event (flowengine/debug.h). Recorded whatever the policy's points, like
// config commits: a recording of a debug-tainted run says so (DebugAction::Tainted).
struct DebugRecord {
  // The event's engine sequence, monotonic and wall times.
  std::uint64_t engine_sequence = 0;
  std::int64_t time_ns = 0;
  std::int64_t wall_time_ns = 0;
  DebugAction action = DebugAction::Stopped;
  std::uint64_t run_id = 0;
  std::uint64_t plan_run_id = 0;
  std::optional<PhaseKind> phase;
  std::string graph;
  std::string node;
  std::string edge;
  std::uint64_t stop = 0;
  std::uint64_t breakpoint = 0;
  StopPoint point = StopPoint::BeforeActivation;
  std::optional<StepKind> step;
  bool has_packet = false;
  std::uint64_t packet_id = 0;
  std::uint64_t packet_sequence = 0;
  std::string message;
};

// One recorded entry; the member matching `kind` is set.
struct RecordingEntry {
  EntryKind kind = EntryKind::Packet;
  // Recording sequence (increasing in file order) and record time (recorder clock; for
  // packets the time they were pushed; non-decreasing per channel).
  std::uint64_t sequence = 0;
  std::int64_t time_ns = 0;
  RecordedPacket packet;
  TimelineEntry timeline;
  LossRecord loss;
  TriggerRecord trigger;
  ArtifactInfo artifact;
  LevelChangeRecord level_change;
  DebugRecord debug;
};

struct ReadQuery {
  // Packet channels to read; empty = all. Other entries are not filtered by channel.
  std::vector<std::uint32_t> channels;
  // Inclusive bounds of record time and sequence.
  std::int64_t from_time_ns = std::numeric_limits<std::int64_t>::min();
  std::int64_t to_time_ns = std::numeric_limits<std::int64_t>::max();
  std::uint64_t from_sequence = 0;
  std::uint64_t to_sequence = std::numeric_limits<std::uint64_t>::max();
  // Entry kinds to read: packets, timeline, and the rest (loss, trigger, artifact, level).
  bool packets = true;
  bool timeline = true;
  bool markers = true;
};

struct ReaderOptions {
  // Pool FullPayload payloads are restored into; invalid = one with lazily allocated size
  // classes up to 256 MiB per payload. A chunk's payloads are restored at once and stay
  // alive while the packets are held (a replay's graph forwards them zero-copy): a chunk
  // they do not fit fails the read with ResourceExhausted naming this option.
  BufferPool pool;
  // Decoders of the chunk codecs the recording uses (matched by id). The SDK's codecs (ids
  // 1..1023, e.g. kLzChunkCodecId) are known without being listed; a codec listed here takes
  // precedence over a built-in one of the same id. A chunk whose codec has another version
  // than the recording names (format 1.6) is refused with FailedPrecondition.
  std::vector<std::shared_ptr<RecordingCodec>> codecs;
};

class RecordingReader;

// Iterates the entries of a query in recording order, one chunk in memory at a time.
// Not thread-safe; the reader must outlive it.
class RecordingCursor {
 public:
  // The next matching entry into `entry`: true, or false at the end. DataLoss for a corrupt
  // chunk, FailedPrecondition for a codec missing from ReaderOptions::codecs.
  Result<bool> next(RecordingEntry& entry);
  // Continues with the first matching entry at or after record time `time_ns` / recording
  // sequence `sequence` (later bounds of the query still apply).
  void seek_time(std::int64_t time_ns);
  void seek_sequence(std::uint64_t sequence);

 private:
  friend class RecordingReader;
  RecordingCursor(const RecordingReader* reader, ReadQuery query) noexcept;

  void reset_position() noexcept;

  const RecordingReader* reader_;
  ReadQuery query_;
  std::size_t chunk_ = 0;
  std::vector<RecordingEntry> pending_;
  std::size_t next_entry_ = 0;
};

class RecordingReader {
 public:
  // `path` is a recording directory or one segment file. NotFound when it does not exist
  // or holds no segment, InvalidArgument for a file that is not a recording,
  // FailedPrecondition for an unsupported major version, DataLoss when not even the
  // segment header is readable.
  static Result<std::unique_ptr<RecordingReader>> open(const std::string& path,
                                                       ReaderOptions options = {});

  RecordingReader(const RecordingReader&) = delete;
  RecordingReader& operator=(const RecordingReader&) = delete;
  RecordingReader(RecordingReader&&) = delete;
  RecordingReader& operator=(RecordingReader&&) = delete;
  ~RecordingReader();

  const RecordingInfo& info() const noexcept { return info_; }
  RecordingCursor cursor(ReadQuery query = {}) const;
  // Every matching entry.
  Result<std::vector<RecordingEntry>> read_all(const ReadQuery& query = {}) const;
  // The entries of chunk `index` (of info().chunks) that match `query`.
  Result<std::vector<RecordingEntry>> read_chunk(std::size_t index, const ReadQuery& query) const;

 private:
  RecordingReader() = default;

  RecordingInfo info_;
  ReaderOptions options_;
};

// Writes `entries`, read from `source`, as a new recording into `directory` (created; one
// that exists already is refused with AlreadyExists): one segment holding the source's
// consistency metadata ("fe.format" and "fe.segment.index" are this recording's own) followed
// by `metadata`, its graphs and plans, the channels the packet entries name, and the entries
// in the given order, renumbered from 1 (record times kept). Used for the recording subset
// of a repro bundle (flowengine/control/repro.h).
Status write_recording_subset(
    const RecordingReader& source, const std::vector<RecordingEntry>& entries,
    const std::string& directory,
    const std::vector<std::pair<std::string, std::string>>& metadata = {});

}  // namespace fe::recording
