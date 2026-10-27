// Recording container format (docs/recording-format.md): constants, CRC-32 and the
// encoding of every record. Shared by the writer and the reader. Values are little-endian
// (the native order of every supported platform, checked by the file header's flag);
// packet headers, metadata and payload layouts use the engine's packet codec.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/packet.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/status.h"

#include "internal/packet_codec.h"

namespace fe::recording::detail {

using fe::detail::ByteReader;
using fe::detail::ByteWriter;

// File header: magic, major and minor version (u16 each), flags (u32).
inline constexpr std::array<std::uint8_t, 8> kMagic = {0x89, 'F', 'E', 'R', 'E', 'C', '\r', '\n'};
inline constexpr std::size_t kFileHeaderBytes = 16;
inline constexpr std::uint32_t kFlagLittleEndian = 1;
// Record header: op (u8), 3 reserved bytes, CRC-32 of the body (u32), body length (u64).
inline constexpr std::size_t kRecordHeaderBytes = 16;
// Footer record body: summary offset (u64), then the magic again.
inline constexpr std::size_t kFooterBodyBytes = 16;
inline constexpr std::size_t kFooterBytes = kRecordHeaderBytes + kFooterBodyBytes;

// Top-level records.
enum class Op : std::uint8_t {
  Metadata = 1,
  Graph = 2,
  Channel = 3,
  Chunk = 4,
  Plan = 5,
  ClockSync = 6,
  Index = 7,
  Statistics = 8,
  Footer = 9,
  // Format 1.3.
  Membership = 10,
  // Format 1.5.
  Source = 11,
  // Format 1.6.
  Codec = 12,
};

// Entries inside a chunk: type (u8), sequence (u64), time (i64), body length (u64), body.
enum class Inner : std::uint8_t {
  Packet = 1,
  Timeline = 2,
  Loss = 3,
  Trigger = 4,
  Artifact = 5,
  LevelChange = 6,
  // Format 1.1.
  Debug = 7,
  // Format 1.2: a Debug body whose action is a packet intervention (DebugAction::Injected
  // and later). A type of its own because a 1.1 reader rejects Debug entries with these
  // actions; it skips unknown types.
  Intervention = 8,
};
inline constexpr std::size_t kInnerHeaderBytes = 25;
// The largest chunk the writer compresses, and the largest raw length a reader decodes a
// compressed chunk to: a larger chunk is stored as it is (its codec id 0), so a file of N bytes
// never makes a reader allocate more than this per chunk, whatever its header claims.
inline constexpr std::uint64_t kMaxCompressedChunkBytes = std::uint64_t{1} << 30U;

std::uint32_t crc32(const std::uint8_t* data, std::size_t size) noexcept;

std::vector<std::uint8_t> file_header();
// Appends one top-level record (header + body) to `out`.
void append_record(std::vector<std::uint8_t>& out, Op op, const std::vector<std::uint8_t>& body);

// Top-level record bodies.
using StringPairs = std::vector<std::pair<std::string, std::string>>;
std::vector<std::uint8_t> encode_metadata(const StringPairs& metadata);
std::vector<std::uint8_t> encode_graph(const RecordedGraph& graph);
std::vector<std::uint8_t> encode_plan(const RecordedPlan& plan);
std::vector<std::uint8_t> encode_channel(const RecordedChannel& channel);
std::vector<std::uint8_t> encode_membership(const RecordedMembership& membership);
std::vector<std::uint8_t> encode_source(const RecordedGraphSource& source);
std::vector<std::uint8_t> encode_codec(const RecordedCodec& codec);
std::vector<std::uint8_t> encode_clock(const ClockSync& clock);
std::vector<std::uint8_t> encode_statistics(
    const std::vector<std::pair<std::string, std::uint64_t>>& statistics);
std::vector<std::uint8_t> encode_index(const std::vector<ChunkInfo>& chunks);
std::vector<std::uint8_t> encode_footer(std::uint64_t summary_offset);

bool decode_metadata(ByteReader& in, StringPairs& metadata);
bool decode_graph(ByteReader& in, RecordedGraph& graph);
bool decode_plan(ByteReader& in, RecordedPlan& plan);
bool decode_channel(ByteReader& in, RecordedChannel& channel);
bool decode_membership(ByteReader& in, RecordedMembership& membership);
bool decode_source(ByteReader& in, RecordedGraphSource& source);
// `known` false for a role this version does not know (a later minor version's): the record
// is well formed and skipped.
bool decode_codec(ByteReader& in, RecordedCodec& codec, bool& known);
bool decode_clock(ByteReader& in, ClockSync& clock);
bool decode_statistics(ByteReader& in,
                       std::vector<std::pair<std::string, std::uint64_t>>& statistics);
// Chunk offsets are relative to the segment; `segment` is set by the caller.
bool decode_index(ByteReader& in, std::vector<ChunkInfo>& chunks);
bool decode_footer(ByteReader& in, std::uint64_t& summary_offset);

// Chunk record body: this header, then the stored (encoded) entries.
void encode_chunk_header(ByteWriter& out, const ChunkInfo& chunk);
bool decode_chunk_header(ByteReader& in, ChunkInfo& chunk);

// Chunk entries.
struct PacketFields {
  std::uint32_t channel = 0;
  RecordLevel level = RecordLevel::HeaderOnly;
  bool degraded = false;
  bool control = false;
  PacketHeader header;
  std::uint32_t payload_count = 0;
  std::uint64_t payload_bytes = 0;
  // HeaderMetadata and above.
  const Metadata* metadata = nullptr;
  // FullPayload: the payload views are written.
  const Packet* payloads = nullptr;
};
void encode_packet(ByteWriter& out, std::uint64_t sequence, std::int64_t time_ns,
                   const PacketFields& packet);
void encode_timeline(ByteWriter& out, std::uint64_t sequence, std::int64_t time_ns,
                     const TimelineEntry& entry);
void encode_loss(ByteWriter& out, std::uint64_t sequence, std::int64_t time_ns,
                 const LossRecord& loss);
void encode_trigger(ByteWriter& out, std::uint64_t sequence, std::int64_t time_ns,
                    const TriggerRecord& trigger);
void encode_artifact(ByteWriter& out, std::uint64_t sequence, std::int64_t time_ns,
                     const ArtifactInfo& artifact);
void encode_level_change(ByteWriter& out, std::uint64_t sequence, std::int64_t time_ns,
                         const LevelChangeRecord& change);
void encode_debug(ByteWriter& out, std::uint64_t sequence, std::int64_t time_ns,
                  const DebugRecord& record);

// Decodes the next entry of a chunk. Sets `known` false (and skips it) for an entry type
// this version does not know. FullPayload payloads are restored into `pool`. DataLoss for
// corrupt input.
Status decode_entry(ByteReader& in, const BufferPool& pool, RecordingEntry& entry, bool& known);

// "segment-000001.ferec".
std::string segment_name(std::uint32_t index);

}  // namespace fe::recording::detail
