#include "flowengine/recording/reader.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <ios>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/hooks.h"
#include "flowengine/recording/recording.h"
#include "flowengine/status.h"

#include "internal/engine_access.h"
#include "recording/format.h"

namespace fe::recording {
namespace {

namespace fs = std::filesystem;
using detail::ByteReader;
using detail::Op;

struct RawRecord {
  Op op = Op::Metadata;
  std::vector<std::uint8_t> body;
};

// Reads the record at `offset`; `why` says what is wrong when it returns false.
bool read_record(std::ifstream& in, std::uint64_t offset, std::uint64_t file_size,
                 RawRecord& record, std::string& why) {
  if (file_size - offset < detail::kRecordHeaderBytes) {
    why = "partial record header";
    return false;
  }
  std::vector<std::uint8_t> header(detail::kRecordHeaderBytes);
  in.clear();
  in.seekg(static_cast<std::streamoff>(offset));
  if (!in.read(reinterpret_cast<char*>(header.data()),  // NOLINT(*-reinterpret-cast)
               static_cast<std::streamsize>(header.size()))) {
    why = "cannot read record header";
    return false;
  }
  ByteReader fields(header);
  std::uint8_t op = 0;
  std::uint8_t reserved = 0;
  std::uint32_t crc = 0;
  std::uint64_t length = 0;
  (void)(fields.get(op) && fields.get(reserved) && fields.get(reserved) && fields.get(reserved) &&
         fields.get(crc) && fields.get(length));
  if (length > file_size - offset - detail::kRecordHeaderBytes) {
    why = "partial record";
    return false;
  }
  record.op = static_cast<Op>(op);
  record.body.resize(static_cast<std::size_t>(length));
  if (length > 0 &&
      !in.read(reinterpret_cast<char*>(record.body.data()),  // NOLINT(*-reinterpret-cast)
               static_cast<std::streamsize>(length))) {
    why = "cannot read record";
    return false;
  }
  if (detail::crc32(record.body.data(), record.body.size()) != crc) {
    why = "CRC mismatch";
    return false;
  }
  return true;
}

Status corrupt(const std::string& path, const std::string& what) {
  return {StatusCode::DataLoss, "recording '" + path + "': " + what};
}

// Adds `item` to `items` unless an equal one (same name and revision) is there: segments
// repeat the header records.
template <typename T>
void add_unique(std::vector<T>& items, T item) {
  const bool known = std::any_of(items.begin(), items.end(), [&](const T& existing) {
    return existing.name == item.name && existing.revision == item.revision;
  });
  if (!known) {
    items.push_back(std::move(item));
  }
}

// Every segment repeats the Membership records known when it was opened.
void add_membership(RecordingInfo& info, RecordedMembership membership) {
  const bool known = std::any_of(info.memberships.begin(), info.memberships.end(),
                                 [&](const RecordedMembership& existing) {
                                   return existing.graph == membership.graph &&
                                          existing.graph_revision == membership.graph_revision &&
                                          existing.plan_run_id == membership.plan_run_id &&
                                          existing.phase == membership.phase &&
                                          existing.membership_epoch == membership.membership_epoch;
                                 });
  if (!known) {
    info.memberships.push_back(std::move(membership));
  }
}

// Every segment repeats the Source records known when it was opened.
void add_source(RecordingInfo& info, RecordedGraphSource source) {
  const bool known = std::any_of(
      info.sources.begin(), info.sources.end(), [&](const RecordedGraphSource& existing) {
        return existing.graph == source.graph && existing.graph_revision == source.graph_revision &&
               existing.source_revision == source.source_revision &&
               existing.membership_epoch == source.membership_epoch;
      });
  if (!known) {
    info.sources.push_back(std::move(source));
  }
}

// Every segment repeats the Codec records.
void add_codec(RecordingInfo& info, RecordedCodec codec) {
  const bool known =
      std::any_of(info.codecs.begin(), info.codecs.end(), [&](const RecordedCodec& existing) {
        return existing.id == codec.id && existing.encryption == codec.encryption;
      });
  if (!known) {
    info.codecs.push_back(std::move(codec));
  }
}

// Counters are cumulative: a later segment's replace an earlier one's.
void set_statistics(RecordingInfo& info,
                    std::vector<std::pair<std::string, std::uint64_t>> statistics) {
  info.statistics = std::move(statistics);
}

// Collects the records of one segment into `info`.
class SegmentScanner {
 public:
  SegmentScanner(RecordingInfo& info, std::size_t segment, std::string path)
      : info_(&info), segment_(segment), path_(std::move(path)) {}

  // `segments`: how many the recording has. The last one after at least one other may have
  // just been created by a writer rolling over: while still empty it holds nothing yet
  // (truncated), not damage.
  Status scan(std::size_t segments) {
    SegmentInfo& segment = info_->segments[segment_];
    in_.open(path_, std::ios::binary);
    std::error_code error;
    size_ = fs::file_size(path_, error);
    if (!in_ || error) {
      return {StatusCode::NotFound, "cannot open recording segment '" + path_ + "'"};
    }
    segment.size = size_;
    if (size_ == 0 && segment_ > 0 && segment_ + 1 == segments) {
      info_->truncated = true;
      segment.truncation = "no segment header yet";
      return {};
    }
    FE_RETURN_IF_ERROR(check_header());
    // The first record is the segment's metadata.
    RawRecord record;
    std::string why;
    std::uint64_t offset = detail::kFileHeaderBytes;
    if (read_record(in_, offset, size_, record, why) && record.op == Op::Metadata) {
      FE_RETURN_IF_ERROR(apply(record, offset));
      offset += detail::kRecordHeaderBytes + record.body.size();
    }
    std::uint64_t summary = 0;
    if (read_footer(summary) && summary >= offset) {
      // A damaged summary falls back to scanning the records (the chunks may be intact).
      const Mark mark = this->mark();
      if (read_summary(summary).ok()) {
        segment.complete = true;
        return {};
      }
      rollback(mark);
    }
    return scan_records(offset);
  }

 private:
  // What the info held before a summary was read (rolled back if it is damaged).
  struct Mark {
    std::size_t graphs, plans, channels, clock_syncs, chunks, memberships, sources, codecs;
    std::vector<std::pair<std::string, std::uint64_t>> statistics;
  };
  Mark mark() const {
    return {info_->graphs.size(),      info_->plans.size(),  info_->channels.size(),
            info_->clock_syncs.size(), info_->chunks.size(), info_->memberships.size(),
            info_->sources.size(),     info_->codecs.size(), info_->statistics};
  }
  void rollback(const Mark& mark) {
    info_->graphs.resize(mark.graphs);
    info_->plans.resize(mark.plans);
    info_->channels.resize(mark.channels);
    info_->clock_syncs.resize(mark.clock_syncs);
    info_->chunks.resize(mark.chunks);
    info_->memberships.resize(mark.memberships);
    info_->sources.resize(mark.sources);
    info_->codecs.resize(mark.codecs);
    info_->statistics = mark.statistics;
  }

  // Complete segment: the summary repeats every header record and holds the index.
  Status read_summary(std::uint64_t offset) {
    RawRecord record;
    std::string why;
    while (offset < size_ - detail::kFooterBytes) {
      if (!read_record(in_, offset, size_, record, why)) {
        return corrupt(path_, "summary: " + why);
      }
      FE_RETURN_IF_ERROR(apply(record, offset));
      offset += detail::kRecordHeaderBytes + record.body.size();
    }
    return {};
  }

  // Segment not closed: every complete record up to the first damaged or partial one.
  Status scan_records(std::uint64_t offset) {
    SegmentInfo& segment = info_->segments[segment_];
    info_->truncated = true;
    segment.truncation = "no footer";
    RawRecord record;
    std::string why;
    while (offset < size_) {
      if (!read_record(in_, offset, size_, record, why)) {
        segment.ignored_bytes = size_ - offset;
        segment.truncation = why + " at offset " + std::to_string(offset);
        return {};
      }
      if (record.op != Op::Index && record.op != Op::Statistics && record.op != Op::Footer) {
        FE_RETURN_IF_ERROR(apply(record, offset));
      }
      offset += detail::kRecordHeaderBytes + record.body.size();
    }
    return {};
  }

  Status check_header() {
    std::vector<std::uint8_t> header(detail::kFileHeaderBytes);
    if (size_ < header.size() ||
        !in_.read(reinterpret_cast<char*>(header.data()),  // NOLINT(*-reinterpret-cast)
                  static_cast<std::streamsize>(header.size()))) {
      return corrupt(path_, "no segment header");
    }
    if (!std::equal(detail::kMagic.begin(), detail::kMagic.end(), header.begin())) {
      return invalid_argument_error("'" + path_ + "' is not a flowengine recording");
    }
    ByteReader fields(header);
    const std::uint8_t* magic = nullptr;
    std::uint16_t major = 0;
    std::uint16_t minor = 0;
    std::uint32_t flags = 0;
    (void)(fields.get_raw(detail::kMagic.size(), magic) && fields.get(major) && fields.get(minor) &&
           fields.get(flags));
    if (major != kFormatMajor) {
      return failed_precondition_error("recording '" + path_ + "' has format version " +
                                       std::to_string(major) + "." + std::to_string(minor) +
                                       "; this SDK reads " + std::to_string(kFormatMajor) + ".x");
    }
    if ((flags & detail::kFlagLittleEndian) == 0) {
      return failed_precondition_error("recording '" + path_ + "' is not little-endian");
    }
    if (segment_ == 0) {
      info_->format_major = major;
      info_->format_minor = minor;
    }
    return {};
  }

  bool read_footer(std::uint64_t& summary) {
    if (size_ < detail::kFileHeaderBytes + detail::kFooterBytes) {
      return false;
    }
    RawRecord record;
    std::string why;
    const std::uint64_t at = size_ - detail::kFooterBytes;
    if (!read_record(in_, at, size_, record, why) || record.op != Op::Footer) {
      return false;
    }
    ByteReader body(record.body);
    return detail::decode_footer(body, summary) && summary <= at;
  }

  // Decodes a header, index or chunk record into the info; false when it is malformed.
  bool decode(const RawRecord& record, std::uint64_t offset) {
    ByteReader body(record.body);
    switch (record.op) {
      case Op::Metadata: {
        detail::StringPairs metadata;
        const bool ok = detail::decode_metadata(body, metadata);
        if (ok && segment_ == 0 && info_->metadata.empty()) {
          info_->metadata = std::move(metadata);
        }
        return ok;
      }
      case Op::Graph: {
        RecordedGraph graph;
        if (!detail::decode_graph(body, graph)) {
          return false;
        }
        add_unique(info_->graphs, std::move(graph));
        return true;
      }
      case Op::Plan: {
        RecordedPlan plan;
        if (!detail::decode_plan(body, plan)) {
          return false;
        }
        add_unique(info_->plans, std::move(plan));
        return true;
      }
      case Op::Channel: {
        RecordedChannel channel;
        if (!detail::decode_channel(body, channel)) {
          return false;
        }
        if (info_->channel(channel.id) == nullptr) {
          info_->channels.push_back(std::move(channel));
        }
        return true;
      }
      case Op::Membership: {
        RecordedMembership membership;
        if (!detail::decode_membership(body, membership)) {
          return false;
        }
        add_membership(*info_, std::move(membership));
        return true;
      }
      case Op::Source: {
        RecordedGraphSource source;
        if (!detail::decode_source(body, source)) {
          return false;
        }
        add_source(*info_, std::move(source));
        return true;
      }
      case Op::Codec: {
        RecordedCodec codec;
        bool known = true;
        if (!detail::decode_codec(body, codec, known)) {
          return false;
        }
        if (known) {
          add_codec(*info_, std::move(codec));
        }
        return true;
      }
      case Op::ClockSync: {
        ClockSync sync;
        if (!detail::decode_clock(body, sync)) {
          return false;
        }
        info_->clock_syncs.push_back(sync);
        return true;
      }
      case Op::Statistics: {
        std::vector<std::pair<std::string, std::uint64_t>> statistics;
        if (!detail::decode_statistics(body, statistics)) {
          return false;
        }
        set_statistics(*info_, std::move(statistics));
        return true;
      }
      case Op::Index:
        return decode_index(body);
      case Op::Chunk:
        return decode_chunk(body, offset);
      default:
        return true;  // Footer, or a record of a later minor version
    }
  }

  bool decode_index(ByteReader& body) {
    std::vector<ChunkInfo> chunks;
    if (!detail::decode_index(body, chunks)) {
      return false;
    }
    for (ChunkInfo& chunk : chunks) {
      chunk.segment = segment_;
      info_->chunks.push_back(std::move(chunk));
    }
    return true;
  }

  bool decode_chunk(ByteReader& body, std::uint64_t offset) {
    ChunkInfo chunk;
    if (!detail::decode_chunk_header(body, chunk)) {
      return false;
    }
    chunk.segment = segment_;
    chunk.offset = offset;
    chunk.stored_bytes = body.remaining();
    info_->chunks.push_back(std::move(chunk));
    return true;
  }

  Status apply(const RawRecord& record, std::uint64_t offset) {
    return decode(record, offset)
               ? Status()
               : corrupt(path_, "malformed record at offset " + std::to_string(offset));
  }

  RecordingInfo* info_;
  std::size_t segment_;
  std::string path_;
  std::ifstream in_;
  std::uint64_t size_ = 0;
};

// The decoder of chunk codec `id`: one of ReaderOptions::codecs, else the SDK's.
std::shared_ptr<RecordingCodec> find_codec(
    const std::vector<std::shared_ptr<RecordingCodec>>& codecs, std::uint32_t id) {
  const auto codec = std::find_if(codecs.begin(), codecs.end(), [id](const auto& candidate) {
    return candidate != nullptr && candidate->id() == id;
  });
  if (codec != codecs.end()) {
    return *codec;
  }
  return id == kLzChunkCodecId ? lz_chunk_codec() : nullptr;
}

// Undoes the chunk's encryption, then its compression. The compression decodes to the raw
// length of the chunk header (CRC-checked with the record), never more.
Status decode_stored(const std::vector<std::shared_ptr<RecordingCodec>>& codecs,
                     const RecordingInfo& info, const std::string& path, const ChunkInfo& chunk,
                     std::vector<std::uint8_t>& stored) {
  bool coded = false;
  for (const auto& [chunk_id, chunk_encryption] :
       {std::pair{chunk.encryption, true}, std::pair{chunk.compression, false}}) {
    const std::uint32_t id = chunk_id;
    const bool encryption = chunk_encryption;
    if (id == 0) {
      continue;
    }
    const std::shared_ptr<RecordingCodec> codec = find_codec(codecs, id);
    if (codec == nullptr) {
      return failed_precondition_error("recording '" + path + "' needs codec " +
                                       std::to_string(id) + " (ReaderOptions::codecs)");
    }
    // Format 1.6 names the version the chunk was written with.
    const auto recorded = std::find_if(
        info.codecs.begin(), info.codecs.end(),
        [&](const RecordedCodec& c) { return c.id == id && c.encryption == encryption; });
    if (recorded != info.codecs.end() &&
        (recorded->version != codec->version() || recorded->name != codec->name())) {
      return failed_precondition_error(
          "recording '" + path + "' was written with codec " + std::to_string(id) + " '" +
          recorded->name + "' version " + std::to_string(recorded->version) + "; this reader's '" +
          std::string(codec->name()) + "' is version " + std::to_string(codec->version()));
    }
    // The writer compresses no chunk above kMaxCompressedChunkBytes: a header that claims more
    // is not one it wrote, and is not decoded.
    if (!encryption && chunk.raw_bytes > detail::kMaxCompressedChunkBytes) {
      return corrupt(path, "compressed chunk claims " + std::to_string(chunk.raw_bytes) +
                               " raw bytes, more than " +
                               std::to_string(detail::kMaxCompressedChunkBytes));
    }
    const std::size_t bound = encryption ? std::numeric_limits<std::size_t>::max()
                                         : static_cast<std::size_t>(chunk.raw_bytes);
    std::vector<std::uint8_t> decoded;
    FE_RETURN_IF_ERROR(codec->decode_bounded(stored, bound, decoded));
    stored = std::move(decoded);
    coded = true;
  }
  if (coded && stored.size() != chunk.raw_bytes) {
    return corrupt(path, "chunk decoded to " + std::to_string(stored.size()) + " bytes, " +
                             std::to_string(chunk.raw_bytes) + " expected");
  }
  return {};
}

bool chunk_matches(const ChunkInfo& chunk, const ReadQuery& query) {
  if (chunk.max_time_ns < query.from_time_ns || chunk.min_time_ns > query.to_time_ns ||
      chunk.last_sequence < query.from_sequence || chunk.first_sequence > query.to_sequence) {
    return false;
  }
  if (query.timeline || query.markers || query.channels.empty()) {
    return true;
  }
  return std::any_of(query.channels.begin(), query.channels.end(), [&](std::uint32_t channel) {
    return std::binary_search(chunk.channels.begin(), chunk.channels.end(), channel);
  });
}

bool entry_matches(const RecordingEntry& entry, const ReadQuery& query) {
  if (entry.time_ns < query.from_time_ns || entry.time_ns > query.to_time_ns ||
      entry.sequence < query.from_sequence || entry.sequence > query.to_sequence) {
    return false;
  }
  switch (entry.kind) {
    case EntryKind::Packet:
      return query.packets &&
             (query.channels.empty() || std::find(query.channels.begin(), query.channels.end(),
                                                  entry.packet.channel) != query.channels.end());
    case EntryKind::Timeline:
    case EntryKind::Debug:
      return query.timeline;
    default:
      return query.markers;
  }
}

}  // namespace

// ---- RecordingInfo ----

std::string RecordingInfo::metadata_value(std::string_view key) const {
  for (const auto& [name, value] : metadata) {
    if (name == key) {
      return value;
    }
  }
  return {};
}

std::uint64_t RecordingInfo::statistic(std::string_view key) const {
  for (const auto& [name, value] : statistics) {
    if (name == key) {
      return value;
    }
  }
  return 0;
}

const RecordedChannel* RecordingInfo::channel(std::uint32_t id) const noexcept {
  for (const RecordedChannel& candidate : channels) {
    if (candidate.id == id) {
      return &candidate;
    }
  }
  return nullptr;
}

std::string_view entry_kind_name(EntryKind kind) noexcept {
  switch (kind) {
    case EntryKind::Packet:
      return "Packet";
    case EntryKind::Timeline:
      return "Timeline";
    case EntryKind::Loss:
      return "Loss";
    case EntryKind::Trigger:
      return "Trigger";
    case EntryKind::Artifact:
      return "Artifact";
    case EntryKind::LevelChange:
      return "LevelChange";
    case EntryKind::Debug:
      return "Debug";
  }
  return "Unknown";
}

std::string_view loss_reason_name(LossReason reason) noexcept {
  switch (reason) {
    case LossReason::QueueFull:
      return "QueueFull";
    case LossReason::Stopped:
      return "Stopped";
    case LossReason::DiskFull:
      return "DiskFull";
    case LossReason::EventGap:
      return "EventGap";
  }
  return "Unknown";
}

// ---- Reader ----

RecordingReader::~RecordingReader() = default;

Result<std::unique_ptr<RecordingReader>> RecordingReader::open(const std::string& path,
                                                               ReaderOptions options) {
  std::error_code error;
  std::vector<std::string> files;
  if (fs::is_directory(path, error)) {
    for (const fs::directory_entry& entry : fs::directory_iterator(path, error)) {
      if (entry.path().extension() == ".ferec") {
        files.push_back(entry.path().string());
      }
    }
    // Segment numbers in name order; longer names (beyond 999999) come later.
    std::sort(files.begin(), files.end(), [](const std::string& a, const std::string& b) {
      return a.size() != b.size() ? a.size() < b.size() : a < b;
    });
    if (files.empty()) {
      return not_found_error("no recording segment in '" + path + "'");
    }
  } else if (fs::exists(path, error)) {
    files.push_back(path);
  } else {
    return not_found_error("recording '" + path + "' does not exist");
  }
  std::unique_ptr<RecordingReader> reader(new RecordingReader());
  if (!options.pool.valid()) {
    FE_ASSIGN_OR_RETURN(options.pool, fe::detail::restore_pool("recording_reader", RuntimeHooks{}));
  }
  reader->options_ = std::move(options);
  RecordingInfo& info = reader->info_;
  for (std::size_t i = 0; i < files.size(); ++i) {
    SegmentInfo segment;
    segment.path = files[i];
    info.segments.push_back(std::move(segment));
    SegmentScanner scanner(info, i, files[i]);
    FE_RETURN_IF_ERROR(scanner.scan(files.size()));
  }
  bool first = true;
  for (const ChunkInfo& chunk : info.chunks) {
    info.entries += chunk.entries;
    info.packets += chunk.packets;
    if (first) {
      info.first_sequence = chunk.first_sequence;
      info.min_time_ns = chunk.min_time_ns;
      info.max_time_ns = chunk.max_time_ns;
      first = false;
    }
    info.first_sequence = std::min(info.first_sequence, chunk.first_sequence);
    info.last_sequence = std::max(info.last_sequence, chunk.last_sequence);
    info.min_time_ns = std::min(info.min_time_ns, chunk.min_time_ns);
    info.max_time_ns = std::max(info.max_time_ns, chunk.max_time_ns);
  }
  return reader;
}

Result<std::vector<RecordingEntry>> RecordingReader::read_chunk(std::size_t index,
                                                                const ReadQuery& query) const {
  if (index >= info_.chunks.size()) {
    return out_of_range_error("chunk " + std::to_string(index) + " of " +
                              std::to_string(info_.chunks.size()));
  }
  const ChunkInfo& chunk = info_.chunks[index];
  const SegmentInfo& segment = info_.segments[chunk.segment];
  std::ifstream in(segment.path, std::ios::binary);
  RawRecord record;
  std::string why;
  if (!in || !read_record(in, chunk.offset, segment.size, record, why) || record.op != Op::Chunk) {
    return corrupt(segment.path, "chunk at offset " + std::to_string(chunk.offset) + ": " +
                                     (why.empty() ? "not a chunk" : why));
  }
  ByteReader body(record.body);
  ChunkInfo header;
  if (!detail::decode_chunk_header(body, header)) {
    return corrupt(segment.path, "malformed chunk at offset " + std::to_string(chunk.offset));
  }
  std::vector<std::uint8_t> raw(record.body.begin() + static_cast<std::ptrdiff_t>(body.offset()),
                                record.body.end());
  FE_RETURN_IF_ERROR(decode_stored(options_.codecs, info_, segment.path, header, raw));
  std::vector<RecordingEntry> entries;
  ByteReader in_chunk(raw);
  while (!in_chunk.at_end()) {
    RecordingEntry entry;
    bool known = true;
    const Status decoded = detail::decode_entry(in_chunk, options_.pool, entry, known);
    if (decoded.code() == StatusCode::ResourceExhausted) {
      // A chunk's payloads are restored at once, and what reads them (a replay's graph) may
      // hold them meanwhile: nothing can wait for a buffer here.
      return Status(StatusCode::ResourceExhausted,
                    "recording '" + segment.path + "': chunk at offset " +
                        std::to_string(chunk.offset) + ": the reader's pool has no free buffer " +
                        "for a recorded payload (" + decoded.message() +
                        "); a chunk's payloads are restored at once and stay alive while the "
                        "packets are held: give ReaderOptions::pool more max_blocks");
    }
    FE_RETURN_IF_ERROR(decoded);
    if (known && entry_matches(entry, query)) {
      entries.push_back(std::move(entry));
    }
  }
  return entries;
}

Result<std::vector<RecordingEntry>> RecordingReader::read_all(const ReadQuery& query) const {
  std::vector<RecordingEntry> entries;
  RecordingCursor cursor = this->cursor(query);
  RecordingEntry entry;
  while (true) {
    FE_ASSIGN_OR_RETURN(const bool more, cursor.next(entry));
    if (!more) {
      return entries;
    }
    entries.push_back(std::move(entry));
  }
}

RecordingCursor RecordingReader::cursor(ReadQuery query) const {
  return {this, std::move(query)};
}

// ---- Cursor ----

RecordingCursor::RecordingCursor(const RecordingReader* reader, ReadQuery query) noexcept
    : reader_(reader), query_(std::move(query)) {}

void RecordingCursor::reset_position() noexcept {
  chunk_ = 0;
  pending_.clear();
  next_entry_ = 0;
}

void RecordingCursor::seek_time(std::int64_t time_ns) {
  query_.from_time_ns = time_ns;
  reset_position();
}

void RecordingCursor::seek_sequence(std::uint64_t sequence) {
  query_.from_sequence = sequence;
  reset_position();
}

Result<bool> RecordingCursor::next(RecordingEntry& entry) {
  const std::vector<ChunkInfo>& chunks = reader_->info().chunks;
  while (next_entry_ >= pending_.size()) {
    pending_.clear();
    next_entry_ = 0;
    while (chunk_ < chunks.size() && !chunk_matches(chunks[chunk_], query_)) {
      ++chunk_;
    }
    if (chunk_ >= chunks.size()) {
      return false;
    }
    FE_ASSIGN_OR_RETURN(pending_, reader_->read_chunk(chunk_++, query_));
  }
  entry = std::move(pending_[next_entry_++]);
  return true;
}

}  // namespace fe::recording
