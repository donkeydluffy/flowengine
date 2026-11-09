#include "recording/writer.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "recording/format.h"

namespace fe::recording::detail {
namespace {

// Upper bound of one index entry without its channel list, and of the statistics record.
constexpr std::uint64_t kIndexEntryBytes = 96;
constexpr std::uint64_t kStatisticsBytes = 4096;

constexpr std::int64_t kClockSyncInterval = 1'000'000'000;

ClockSync clock_sync() {
  ClockSync sync;
  sync.steady_ns = fe::detail::monotonic_ns();
  sync.system_ns = std::chrono::duration_cast<std::chrono::nanoseconds>(
                       std::chrono::system_clock::now().time_since_epoch())
                       .count();
  return sync;
}

}  // namespace

SegmentWriter::SegmentWriter(Config config) : config_(std::move(config)) {}

SegmentWriter::~SegmentWriter() {
  if (file_ != nullptr) {
    (void)file_->close();
  }
}

Status SegmentWriter::open() {
  FE_RETURN_IF_ERROR(config_.storage->create_directory(config_.directory));
  // Format 1.6: the codecs, with their versions, head every segment and summary.
  for (const auto& [codec, encryption] :
       {std::pair{config_.compression, false}, std::pair{config_.encryption, true}}) {
    if (codec != nullptr) {
      FE_RETURN_IF_ERROR(add_header(
          Op::Codec, encode_codec(RecordedCodec{codec->id(), encryption, std::string(codec->name()),
                                                codec->version()})));
    }
  }
  return open_segment();
}

std::uint64_t SegmentWriter::total_bytes() const noexcept {
  std::uint64_t total = current_.bytes;
  for (const Segment& segment : closed_) {
    total += segment.bytes;
  }
  return total;
}

std::vector<std::uint8_t> SegmentWriter::header_records() const {
  std::vector<std::uint8_t> out;
  for (const auto& [op, body] : headers_) {
    append_record(out, op, body);
  }
  return out;
}

Status SegmentWriter::open_segment() {
  current_ = Segment{};
  current_.index = next_index_++;
  current_.path = config_.directory + "/" + segment_name(current_.index);
  FE_ASSIGN_OR_RETURN(file_, config_.storage->create(current_.path));
  index_.clear();
  ++stats_.segments_written;
  std::vector<std::uint8_t> bytes = file_header();
  StringPairs metadata = config_.metadata;
  metadata.emplace_back("fe.segment.index", std::to_string(current_.index));
  append_record(bytes, Op::Metadata, encode_metadata(metadata));
  const std::vector<std::uint8_t> headers = header_records();
  bytes.insert(bytes.end(), headers.begin(), headers.end());
  append_record(bytes, Op::ClockSync, encode_clock(clock_sync()));
  last_sync_ns_ = fe::detail::monotonic_ns();
  Status status = write(bytes);
  // On disk at once: a reader of the active recording (recording.timeline right after
  // recording.start) finds the header, not an empty file, before the first chunk is written.
  if (status.ok()) {
    status = file_->flush();
  }
  if (!status.ok()) {
    abandon_segment();
  }
  return status;
}

Status SegmentWriter::close_segment(bool final) {
  if (file_ == nullptr) {
    return {};
  }
  std::vector<std::uint8_t> summary = header_records();
  append_record(summary, Op::ClockSync, encode_clock(clock_sync()));
  if (config_.statistics) {
    append_record(summary, Op::Statistics, encode_statistics(config_.statistics()));
  }
  append_record(summary, Op::Index, encode_index(index_));
  const std::uint64_t summary_offset = current_.bytes;
  append_record(summary, Op::Footer, encode_footer(summary_offset));
  Status status = write(summary);
  if (status.ok()) {
    status = file_->flush();
  }
  const Status closed = file_->close();
  file_.reset();
  current_.closed_ns = config_.clock();
  current_.chunks = index_.size();
  closed_.push_back(current_);
  apply_retention(final);
  return status.ok() ? closed : status;
}

Status SegmentWriter::close() {
  WriteFailure failure = WriteFailure::None;
  Status status = flush_chunk(failure);
  if (file_ == nullptr) {
    apply_retention(true);  // the last segment was closed by a roll
  }
  const Status closed = close_segment(true);
  return status.ok() ? closed : status;
}

void SegmentWriter::apply_retention(bool final) {
  const RecordingLimits& limits = config_.limits;
  const std::int64_t now = config_.clock();
  // Until the recording ends, a segment is open (or about to be) besides the closed ones.
  const std::size_t open = final ? 0 : 1;
  while (!closed_.empty()) {
    const bool too_many = limits.max_segments > 0 && closed_.size() + open > limits.max_segments;
    const bool too_old =
        limits.retention_ns > 0 && closed_.front().closed_ns < now - limits.retention_ns;
    if (!too_many && !too_old) {
      break;
    }
    (void)drop_oldest();
  }
}

bool SegmentWriter::drop_oldest() {
  if (closed_.empty()) {
    return false;
  }
  (void)config_.storage->remove(closed_.front().path);
  closed_.pop_front();
  ++stats_.segments_deleted;
  return true;
}

Status SegmentWriter::write(const std::vector<std::uint8_t>& bytes) {
  const std::uint64_t rate = config_.limits.write_bytes_per_second;
  if (rate > 0) {
    std::int64_t now = fe::detail::monotonic_ns();
    if (write_allowed_ns_ > now) {
      std::this_thread::sleep_for(std::chrono::nanoseconds(write_allowed_ns_ - now));
      stats_.throttled_ns += static_cast<std::uint64_t>(write_allowed_ns_ - now);
      now = write_allowed_ns_;
    }
    const auto cost = static_cast<std::int64_t>(static_cast<double>(bytes.size()) * 1e9 /
                                                static_cast<double>(rate));
    write_allowed_ns_ = std::max(write_allowed_ns_, now) + cost;
  }
  FE_RETURN_IF_ERROR(file_->write(bytes.data(), bytes.size()));
  current_.bytes += bytes.size();
  stats_.bytes_written += bytes.size();
  return {};
}

Status SegmentWriter::add_header(Op op, std::vector<std::uint8_t> body) {
  std::vector<std::uint8_t> record;
  append_record(record, op, body);
  headers_.emplace_back(op, std::move(body));
  if (file_ == nullptr) {
    return {};  // written at the start of the next segment
  }
  // Header records go between chunks: the open chunk is written first by the caller.
  return write(record);
}

Status SegmentWriter::add_graph(const RecordedGraph& graph) {
  return add_header(Op::Graph, encode_graph(graph));
}

Status SegmentWriter::add_plan(const RecordedPlan& plan) {
  return add_header(Op::Plan, encode_plan(plan));
}

Status SegmentWriter::add_channel(const RecordedChannel& channel) {
  return add_header(Op::Channel, encode_channel(channel));
}

Status SegmentWriter::add_membership(const RecordedMembership& membership) {
  return add_header(Op::Membership, encode_membership(membership));
}

Status SegmentWriter::add_source(const RecordedGraphSource& source) {
  return add_header(Op::Source, encode_source(source));
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): sequence, time, channel.
void SegmentWriter::note_entry(std::uint64_t sequence, std::int64_t time_ns, std::uint32_t channel,
                               bool packet) {
  if (open_.entries == 0) {
    open_.first_sequence = sequence;
    open_.min_time_ns = time_ns;
    open_.max_time_ns = time_ns;
  }
  open_.last_sequence = sequence;
  open_.min_time_ns = std::min(open_.min_time_ns, time_ns);
  open_.max_time_ns = std::max(open_.max_time_ns, time_ns);
  ++open_.entries;
  if (packet) {
    ++open_.packets;
    open_channels_.insert(channel);
  }
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void SegmentWriter::abandon_segment() noexcept {
  // The file may end in a partial record: readers stop before it.
  (void)file_->close();
  file_.reset();
  current_.closed_ns = config_.clock();
  current_.chunks = index_.size();
  closed_.push_back(current_);
}

Status SegmentWriter::write_chunk(const std::vector<std::uint8_t>& record) {
  const std::uint64_t offset = current_.bytes;
  Status status = write(record);
  if (status.ok()) {
    status = file_->flush();
  }
  if (!status.ok()) {
    abandon_segment();
    return status;
  }
  ChunkInfo indexed = open_;
  indexed.offset = offset;
  index_.push_back(std::move(indexed));
  ++stats_.chunks_written;
  // Keep the steady -> system clock mapping fresh in long segments.
  if (fe::detail::monotonic_ns() - last_sync_ns_ >= kClockSyncInterval) {
    std::vector<std::uint8_t> sync;
    append_record(sync, Op::ClockSync, encode_clock(clock_sync()));
    last_sync_ns_ = fe::detail::monotonic_ns();
    if (!write(sync).ok()) {
      abandon_segment();  // the chunk is safe; the next one starts a new segment
    }
  }
  return {};
}

Status SegmentWriter::encode_chunk(std::vector<std::uint8_t>& record) {
  std::vector<std::uint8_t> stored = chunk_.take();
  open_.raw_bytes = stored.size();
  open_.channels.assign(open_channels_.begin(), open_channels_.end());
  // A chunk larger than readers decode compressed is stored as it is (format.h).
  const bool compress =
      config_.compression != nullptr && open_.raw_bytes <= kMaxCompressedChunkBytes;
  for (const auto& [codec, apply] :
       {std::pair{config_.compression, compress}, std::pair{config_.encryption, true}}) {
    if (codec != nullptr && apply) {
      std::vector<std::uint8_t> encoded;
      FE_RETURN_IF_ERROR(codec->encode(stored, encoded));
      stored = std::move(encoded);
    }
  }
  open_.compression = compress ? config_.compression->id() : 0;
  open_.encryption = config_.encryption != nullptr ? config_.encryption->id() : 0;
  open_.stored_bytes = stored.size();
  ByteWriter body;
  encode_chunk_header(body, open_);
  body.put_raw(stored.data(), stored.size());
  append_record(record, Op::Chunk, body.bytes());
  return {};
}

Status SegmentWriter::check_capacity(std::size_t record_bytes) const {
  const std::uint64_t limit = config_.limits.max_total_bytes;
  const std::uint64_t summary = kStatisticsBytes + kFooterBytes + header_records().size() +
                                ((index_.size() + 1) * kIndexEntryBytes) +
                                (4 * open_.channels.size());
  if (limit != kUnboundedCapacity && total_bytes() + record_bytes + summary > limit) {
    return resource_exhausted_error("recording capacity (" + std::to_string(limit) +
                                    " bytes) reached");
  }
  return {};
}

Status SegmentWriter::write_with_policy(const std::vector<std::uint8_t>& record) {
  while (true) {
    // A segment is opened lazily; opening it on a full disk falls under the policy too.
    Status status = file_ == nullptr ? open_segment() : Status();
    if (status.ok()) {
      status = check_capacity(record.size());
    }
    if (status.ok()) {
      status = write_chunk(record);
    }
    if (status.code() != StatusCode::ResourceExhausted) {
      return status;  // written, or an error no policy covers
    }
    ++stats_.disk_full;
    if (config_.limits.disk_full != DiskFullPolicy::DropOldestSegment) {
      return status;
    }
    FE_ASSIGN_OR_RETURN(const bool freed, make_room());
    if (!freed) {
      return status;
    }
  }
}

Result<bool> SegmentWriter::make_room() {
  // Only a segment holding chunks frees room: segments abandoned before their first chunk
  // (e.g. reopened on a full disk) are deleted without counting, so a disk that stays full
  // ends in a failure instead of an endless open/delete loop.
  while (!closed_.empty()) {
    const bool data = closed_.front().chunks > 0;
    (void)drop_oldest();
    if (data) {
      return true;
    }
  }
  if (file_ == nullptr || index_.empty()) {
    return false;  // nothing left to drop
  }
  // Nothing older is left: close the open segment and drop it.
  FE_RETURN_IF_ERROR(close_segment(false));
  return drop_oldest();
}

Status SegmentWriter::flush_chunk(WriteFailure& failure) {
  failure = WriteFailure::None;
  last_chunk_lost_ = false;
  if (open_.entries == 0) {
    return {};
  }
  std::vector<std::uint8_t> record;
  Status status = encode_chunk(record);
  if (status.ok()) {
    status = write_with_policy(record);
  }
  chunk_ = ByteWriter();
  open_ = ChunkInfo();
  open_channels_.clear();
  last_chunk_lost_ = !status.ok();
  if (status.ok() && current_.bytes >= config_.limits.segment_bytes) {
    // The next segment is opened with the next chunk (under the disk-full policy).
    status = close_segment(false);
    failure = status.ok() ? WriteFailure::None : WriteFailure::Stop;
    return status;
  }
  if (status.ok()) {
    return status;
  }
  failure = status.code() == StatusCode::ResourceExhausted &&
                    config_.limits.disk_full == DiskFullPolicy::DegradeLevel && !degraded_
                ? WriteFailure::Degrade
                : WriteFailure::Stop;
  degraded_ = degraded_ || failure == WriteFailure::Degrade;
  return status;
}

}  // namespace fe::recording::detail
