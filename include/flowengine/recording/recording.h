// Recording (PRD §16.1, FR-REC-001..007, FR-SEC-008, NFR-DET-001): the optional fe_recording
// module (FE_WITH_RECORDING). fe_core never depends on it.
//
// A Recorder writes selected packets, the engine's timeline and consistency metadata into a
// recording: a directory of self-describing segment files in the chunked, indexed container
// format of docs/recording-format.md, read back with flowengine/recording/reader.h.
//
//   auto recorder = fe::recording::Recorder::create(policy).value();
//   fe::EngineOptions options;
//   options.hooks.packet_tap = recorder->tap();     // packets (FR-REC-001)
//   options.hooks.log_sink = recorder->log_sink();  // log timeline (optional)
//   auto engine = fe::Engine::create(options).value();
//   recorder->attach(*engine);                      // event timeline, anomaly triggers
//   ... run graphs / Run Plans ...
//   engine.reset();                                 // the tap must outlive the engine
//   recorder->stop();
//
// Real-time path (FR-REC-007). The tap runs on engine workers with the instance's
// scheduling lock held; it only filters, then appends the shared PacketRef (never a payload
// copy) to a pre-record ring or to a bounded queue, under the recorder's own lock. A
// dedicated writer thread drains the queue into chunks and files. When the queue fills up
// faster than the writer drains it (slow disk, bandwidth limit), RecordingLimits::overflow
// decides: drop and count, degrade the level, or stop. Every loss and degradation is
// counted (RecorderStats), marked in the file (a Loss or LevelChange entry where it
// happened) and published as an EventKind::Recording event. Memory is bounded by the queue
// and ring limits plus one chunk.
//
// Levels (FR-REC-002). Packet levels are cumulative: HeaderOnly (PacketHeader, payload count
// and size), HeaderMetadata (+ Metadata), FullPayload (+ payload layouts and bytes).
// ArtifactManifest records the metadata of committed artifacts (and the recording then holds a
// reference on each in the engine's catalog, by its absolute directory, for as long as that
// directory exists, FR-ART-004: flowengine/artifact.h "Reference counting"; a recording on
// another RecordingStorage than local files holds them only until the next cleanup looks for
// its directory), Timeline the engine's event
// stream (config commits, Operations, run states, Run Plan audit, alerts, ...) and, through
// log_sink(), its log records. Config commits are always recorded (the Config Epoch
// timeline is consistency metadata).
//
// Triggers (FR-REC-003/004). In RecordMode::Triggered, packets are kept in a per-channel
// ring holding the last TriggerOptions::pre_window_ns (bounded by packets and bytes); an
// anomaly (an error event of the engine, or trigger()) writes the ring's packets of the last
// pre_window_ns and then records live for post_window_ns. The timeline, metadata and
// artifact manifests are recorded continuously in both modes.
//
// Resource control (FR-REC-005). Every recording has an explicit capacity:
// RecordingLimits::max_total_bytes is a number of bytes or kUnboundedCapacity, and a policy
// that sets neither is refused. Chunks can be compressed (RecordingPolicy::compression, e.g.
// lz_chunk_codec(): the SDK's "fe.lz"); format 1.6 names every codec with its version.
//
// Not implemented in this release: expression filters (FR-REC-003), a shipped encryption
// codec (RecordingCodec is the extension point; encryption is left to a vetted
// implementation plugged in there), access control and secure deletion of recordings
// (FR-SEC-008).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/codec.h"
#include "flowengine/engine.h"
#include "flowengine/log.h"
#include "flowengine/packet_tap.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

namespace fe::recording {

namespace detail {
class RecorderCore;
}  // namespace detail

// flowengine/recording/reader.h.
struct RecordedGraphSource;

// What a recording point records (FR-REC-002).
enum class RecordLevel : std::uint8_t {
  HeaderOnly = 0,
  HeaderMetadata = 1,
  FullPayload = 2,
  ArtifactManifest = 3,
  Timeline = 4,
};

std::string_view record_level_name(RecordLevel level) noexcept;
// HeaderOnly, HeaderMetadata or FullPayload.
constexpr bool is_packet_level(RecordLevel level) noexcept {
  return level <= RecordLevel::FullPayload;
}

// Where a recording point observes the graph (FR-REC-001).
enum class PointKind : std::uint8_t {
  // Packets a node emits on an output port (once per packet, whatever the port's fan-out).
  OutputPort = 0,
  // Packets pushed towards a node's input port (each upstream edge).
  InputPort = 1,
  // Packets pushed into one edge.
  Edge = 2,
  // Everything of a Run Plan phase: the packets of every output port (OutputPort semantics)
  // of the phase's graph, or its artifacts / timeline.
  Phase = 3,
  // As Phase, for every graph instance and phase.
  Run = 4,
};

std::string_view point_kind_name(PointKind kind) noexcept;

struct RecordingPoint {
  PointKind kind = PointKind::Run;
  // Only graphs with this name; empty = any graph.
  std::string graph;
  // OutputPort / InputPort: node ID and port ID.
  std::string node;
  std::string port;
  // Edge: edge ID (GraphEdge::id, or "input:<name>->node.port" / "node.port->output:<name>"
  // for graph input and output bindings).
  std::string edge;
  // Phase: the Run Plan phase.
  PhaseKind phase = PhaseKind::Main;
  // Packet levels for every kind; ArtifactManifest and Timeline for Phase and Run only.
  RecordLevel level = RecordLevel::HeaderMetadata;
};

// Filters applied to data packets of every point (FR-REC-003). Control packets
// (watermarks, End-of-Stream, barriers) are not filtered (see RecordingPolicy).
struct RecordFilter {
  // Only these stream keys (PacketHeader::stream_key); empty = any.
  std::vector<std::uint64_t> stream_keys;
  // Only packets whose string metadata `device_key` is one of `devices`; empty = any.
  std::string device_key = "device";
  std::vector<std::string> devices;
  // Frame IDs (PacketHeader::sequence) and event times, inclusive.
  std::uint64_t min_frame = 0;
  std::uint64_t max_frame = std::numeric_limits<std::uint64_t>::max();
  std::int64_t min_event_time_ns = std::numeric_limits<std::int64_t>::min();
  std::int64_t max_event_time_ns = std::numeric_limits<std::int64_t>::max();
  // Keep one of every `sample_every` (>= 1) packets that passed the other filters, per
  // channel (the first is kept).
  std::uint32_t sample_every = 1;
};

enum class RecordMode : std::uint8_t {
  // Every packet that passes the filters is recorded.
  Continuous = 0,
  // Packets are pre-recorded in a ring and written around anomalies (FR-REC-004).
  Triggered = 1,
};

struct TriggerOptions {
  // Packets before (pre) and after (post) a trigger that are written, in nanoseconds of the
  // recorder clock (RecorderOptions::clock); both >= 0.
  std::int64_t pre_window_ns = 5'000'000'000;
  std::int64_t post_window_ns = 5'000'000'000;
  // Bounds of each channel's ring (>= 1): the oldest packets are evicted beyond them.
  // FullPayload rings hold payload references, so `ring_bytes` bounds the payload memory
  // they keep alive.
  std::size_t ring_packets = 4096;
  std::size_t ring_bytes = std::size_t{64} << 20U;
  // Anomaly trigger: an engine event carrying an error (Event::error) or of Error severity
  // (requires Recorder::attach()). With `error_codes`, only errors with one of these codes.
  bool on_error_events = true;
  std::vector<StatusCode> error_codes;
};

// What the tap does when the writer queue is full (FR-REC-007).
enum class OverflowPolicy : std::uint8_t {
  // Drop the arriving record and count it.
  DropNewest = 0,
  // Lower the packet level as the queue fills (half full: HeaderMetadata at most, three
  // quarters: HeaderOnly), drop when full; the level comes back once the queue drained
  // below a quarter.
  DegradeLevel = 1,
  // Stop the recording (RecorderStats::stop_reason is ResourceExhausted).
  StopRecording = 2,
};

// What the writer does when the recording reaches max_total_bytes or the storage reports
// that it is full (FR-REC-005).
enum class DiskFullPolicy : std::uint8_t {
  StopRecording = 0,
  // Delete the oldest complete segment and continue (stops when there is none left).
  DropOldestSegment = 1,
  // Record packets as HeaderOnly from now on (stops when that does not fit either).
  DegradeLevel = 2,
};

std::string_view overflow_policy_name(OverflowPolicy policy) noexcept;
std::string_view disk_full_policy_name(DiskFullPolicy policy) noexcept;

// RecordingLimits::max_total_bytes of a recording that may grow without bound: it must be
// said explicitly (FR-REC-005).
inline constexpr std::uint64_t kUnboundedCapacity = std::numeric_limits<std::uint64_t>::max();

// Resource control (FR-REC-005). Sizes are bytes; 0 = unbounded where noted.
struct RecordingLimits {
  // Writer queue: records and the bytes they hold (payload bytes of FullPayload records,
  // an estimate for the others), both >= 1.
  std::size_t queue_records = 4096;
  std::size_t queue_bytes = std::size_t{64} << 20U;
  OverflowPolicy overflow = OverflowPolicy::DegradeLevel;
  // A chunk is written once it holds `chunk_bytes` or is `chunk_interval_ns` old (steady
  // clock, whatever RecorderOptions::clock is), so a crash loses at most that much (>= 1
  // each).
  std::size_t chunk_bytes = std::size_t{1} << 20U;
  std::int64_t chunk_interval_ns = 100'000'000;
  // A new segment file is started once the current one exceeds `segment_bytes` (>= 4096).
  std::uint64_t segment_bytes = std::uint64_t{256} << 20U;
  // Capacity of the whole recording in bytes, on the storage (after compression), and what
  // happens when it is reached. Required: 0 (the default) is refused by validate_policy();
  // kUnboundedCapacity lets the recording grow until the storage is full.
  std::uint64_t max_total_bytes = 0;
  DiskFullPolicy disk_full = DiskFullPolicy::StopRecording;
  // Retention: complete segments beyond the newest `max_segments` (0 = no limit) or closed
  // more than `retention_ns` ago (recorder clock; 0 = kept) are deleted when a segment is
  // closed.
  std::uint32_t max_segments = 0;
  std::int64_t retention_ns = 0;
  // Write bandwidth (0 = unlimited); the writer thread waits, the tap never does.
  std::uint64_t write_bytes_per_second = 0;
};

// Chunk transform (compression or encryption, FR-REC-005). Called on the writer thread
// (encode) and by readers (decode). Codec ids 1..1023 are reserved for codecs shipped with
// the SDK, 0 means none; this release ships kLzChunkCodecId ("fe.lz"), which readers know
// without ReaderOptions::codecs.
class RecordingCodec {
 public:
  RecordingCodec() = default;
  virtual ~RecordingCodec() = default;
  RecordingCodec(const RecordingCodec&) = delete;
  RecordingCodec& operator=(const RecordingCodec&) = delete;
  RecordingCodec(RecordingCodec&&) = delete;
  RecordingCodec& operator=(RecordingCodec&&) = delete;

  // Stable id stored in each chunk (> 0).
  virtual std::uint32_t id() const noexcept = 0;
  virtual std::string_view name() const noexcept = 0;
  virtual Status encode(const std::vector<std::uint8_t>& input,
                        std::vector<std::uint8_t>& output) = 0;
  virtual Status decode(const std::vector<std::uint8_t>& input,
                        std::vector<std::uint8_t>& output) = 0;
  // Version of the encoded format, stored with the name in format 1.6 recordings; a reader
  // refuses a chunk whose codec has another version (FailedPrecondition).
  virtual std::uint32_t version() const noexcept { return 1; }
  // decode() into at most `max_output` bytes (the chunk's raw length, when it is known):
  // DataLoss beyond. Readers call this one. The default decodes, then checks the size, so it
  // bounds nothing while decoding: a codec that can should override it (chunk_codec() does).
  virtual Status decode_bounded(const std::vector<std::uint8_t>& input, std::size_t max_output,
                                std::vector<std::uint8_t>& output);
};

// The chunk codec id of the SDK's "fe.lz" compression (flowengine/codec.h).
inline constexpr std::uint32_t kLzChunkCodecId = 1;
// A RecordingCodec that applies `codec` (e.g. one of a CodecRegistry) under the chunk codec
// id `id` (1..1023 are reserved for the SDK's codecs; others for codecs of the application,
// which readers then need in ReaderOptions::codecs). Its version is the codec's.
std::shared_ptr<RecordingCodec> chunk_codec(std::shared_ptr<const Codec> codec, std::uint32_t id);
// chunk_codec(lz_codec(), kLzChunkCodecId).
std::shared_ptr<RecordingCodec> lz_chunk_codec();

// An append-only file of a RecordingStorage.
class RecordingFile {
 public:
  RecordingFile() = default;
  virtual ~RecordingFile() = default;
  RecordingFile(const RecordingFile&) = delete;
  RecordingFile& operator=(const RecordingFile&) = delete;
  RecordingFile(RecordingFile&&) = delete;
  RecordingFile& operator=(RecordingFile&&) = delete;

  // ResourceExhausted when the storage is full (the disk-full policy applies), any other
  // error stops the recording.
  virtual Status write(const std::uint8_t* data, std::size_t size) = 0;
  virtual Status flush() = 0;
  virtual Status close() = 0;
};

// Where segment files go. Used from the writer thread only.
class RecordingStorage {
 public:
  RecordingStorage() = default;
  virtual ~RecordingStorage() = default;
  RecordingStorage(const RecordingStorage&) = delete;
  RecordingStorage& operator=(const RecordingStorage&) = delete;
  RecordingStorage(RecordingStorage&&) = delete;
  RecordingStorage& operator=(RecordingStorage&&) = delete;

  virtual Status create_directory(const std::string& path) = 0;
  virtual Result<std::unique_ptr<RecordingFile>> create(const std::string& path) = 0;
  virtual Status remove(const std::string& path) = 0;
};

// Local files (std::fopen); a full disk is reported as ResourceExhausted, and an existing
// file is never overwritten (AlreadyExists).
std::shared_ptr<RecordingStorage> local_storage();

struct RecordingPolicy {
  // Directory of the segment files ("segment-000001.ferec", ...); created if missing.
  std::string directory;
  // At least one point.
  std::vector<RecordingPoint> points;
  RecordFilter filter;
  // Record the control packets of packet points (needed to replay event time and stream
  // ends faithfully); they bypass filters, sampling and the trigger window.
  bool record_control = true;
  RecordMode mode = RecordMode::Continuous;
  TriggerOptions trigger;
  RecordingLimits limits;
  // Applied to each chunk in this order; null = none. The capacity counts the stored
  // (compressed) bytes.
  std::shared_ptr<RecordingCodec> compression;
  std::shared_ptr<RecordingCodec> encryption;
  // Masking (FR-SEC-008): metadata values of these keys are recorded as "<redacted>".
  std::vector<std::string> redact_metadata_keys;
  // Extra consistency metadata (NFR-DET-001), e.g. {"random_seed", "42"}; keys must not
  // start with "fe.".
  std::vector<std::pair<std::string, std::string>> user_metadata;
  // Log records below this level are not recorded by log_sink().
  LogLevel timeline_log_level = LogLevel::Info;
};

// Checks a policy without creating anything: InvalidArgument naming the problem.
Status validate_policy(const RecordingPolicy& policy);

struct RecorderOptions {
  // Null = local_storage().
  std::shared_ptr<RecordingStorage> storage;
  // Time base of record times, trigger windows and retention, nanoseconds; null = the steady
  // clock (the engine's monotonic clock, Event::time_ns). Called with the recorder's lock
  // held, from any thread.
  std::function<std::int64_t()> clock;
  // Where log_sink() forwards every record; null = default_log_sink().
  LogSink* forward_log_sink = nullptr;
  // How the recorder's events and log records name the recording: every occurrence of
  // RecordingPolicy::directory in their messages and errors (the storage's errors name its
  // files) is replaced by it. Empty = the directory (nothing is replaced). The Control API
  // sets the recording's name, so its events never show the data directory.
  std::string name;
  // Called once when the recording stops by itself (RecorderStats::stop_reason), after its
  // stop event was published, from the thread that stopped it: the writer, the event pump or
  // a graph thread inside the packet tap. It must not block, nor call the recorder or the
  // engine; hand Recorder::stop() to another thread to release the recording.
  std::function<void()> on_stopped;
};

enum class RecorderState : std::uint8_t {
  Recording = 0,
  // stop() was called, or the recording stopped itself (RecorderStats::stop_reason).
  Stopped = 1,
};

struct RecorderStats {
  RecorderState state = RecorderState::Recording;
  // Why a recording stopped by itself (overflow, disk full, write error); OK otherwise.
  Status stop_reason;
  // Packet level cap now in effect (FullPayload when not degraded).
  RecordLevel level_cap = RecordLevel::FullPayload;

  // Packets that reached a channel, were filtered out (stream key, device, frame, time),
  // sampled out, recorded (written into a chunk), dropped (queue overflow, stop, disk
  // full), recorded below their channel's level (degraded: the level cap, or a FullPayload
  // packet with a payload outside host memory, e.g. GpuDevice, which is recorded at
  // HeaderMetadata because the recorder never reads device memory), and evicted from a ring.
  std::uint64_t packets_seen = 0;
  std::uint64_t packets_filtered = 0;
  std::uint64_t packets_sampled_out = 0;
  std::uint64_t packets_recorded = 0;
  std::uint64_t packets_dropped = 0;
  std::uint64_t packets_degraded = 0;
  std::uint64_t ring_evicted = 0;
  // Timeline entries and artifact manifests recorded, dropped, and events the recorder's
  // subscription lost (Gap).
  std::uint64_t timeline_recorded = 0;
  std::uint64_t timeline_dropped = 0;
  std::uint64_t events_lost = 0;
  std::uint64_t artifacts_recorded = 0;
  std::uint64_t triggers = 0;

  // Current and peak writer queue, and the current rings.
  std::size_t queue_records = 0;
  std::size_t queue_bytes = 0;
  std::size_t peak_queue_records = 0;
  std::size_t peak_queue_bytes = 0;
  std::size_t ring_packets = 0;
  std::size_t ring_bytes = 0;

  // Writer.
  std::uint64_t bytes_written = 0;
  std::uint64_t chunks_written = 0;
  std::uint64_t segments_written = 0;
  std::uint64_t segments_deleted = 0;
  std::uint64_t disk_full = 0;
  // Time the writer waited for the bandwidth limit.
  std::uint64_t throttled_ns = 0;
};

// One recording. Thread-safe. The pointers returned by tap() and log_sink() stay valid for
// the recorder's lifetime; as RuntimeHooks members they require the recorder to outlive the
// engine and every graph instance created from it.
class Recorder {
 public:
  // Validates the policy (validate_policy()), creates the directory and the first segment
  // (its metadata) and starts the writer thread. The storage's error otherwise (with local
  // files: AlreadyExists when the directory already holds a recording).
  static Result<std::unique_ptr<Recorder>> create(RecordingPolicy policy,
                                                  RecorderOptions options = {});

  Recorder(const Recorder&) = delete;
  Recorder& operator=(const Recorder&) = delete;
  Recorder(Recorder&&) = delete;
  Recorder& operator=(Recorder&&) = delete;
  // stop().
  ~Recorder();

  // For EngineOptions::hooks.packet_tap / hooks.log_sink.
  PacketTap* tap() noexcept;
  LogSink* log_sink() noexcept;

  // Subscribes to the engine's event stream (replaying its retained history): Timeline and
  // ArtifactManifest points, the Config Epoch timeline, anomaly triggers, and the
  // recorder's own Recording / DiskPressure events. Once per recorder (FailedPrecondition
  // otherwise, and once stopped).
  Status attach(Engine& engine);
  // Records a Run Plan's name, revision and phase graphs (consistency metadata).
  Status describe(const RunPlan& plan);
  // Records where a graph revision came from (format 1.5; once per distinct source).
  // FailedPrecondition once stopped.
  Status describe_source(const RecordedGraphSource& source);

  // Anomaly trigger (FR-REC-004): marks the recording at this time with `reason` and, in
  // Triggered mode, writes the pre-window and records the post-window. FailedPrecondition
  // once stopped.
  Status trigger(std::string reason);

  // Stops recording: drains the queue, writes the last chunk, the index and the footer of
  // the open segment, and joins the writer. Idempotent; returns the stop reason (OK for a
  // recording that ended normally).
  Status stop();
  RecorderStats stats() const;
  // The directory being written.
  const std::string& directory() const noexcept;

 private:
  explicit Recorder(std::shared_ptr<detail::RecorderCore> core) noexcept;

  std::shared_ptr<detail::RecorderCore> core_;
};

}  // namespace fe::recording
