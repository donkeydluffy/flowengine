#include "internal/spill_store.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/copy_stats.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "internal/packet_codec.h"

namespace fe::detail {
namespace {

Status data_loss(const std::string& what, const std::string& path) {
  return {StatusCode::DataLoss, what + " (spill file '" + path + "')"};
}

}  // namespace

SpillStore::SpillStore(std::string file_prefix, SpillOptions limits, BufferPool restore_pool)
    : file_prefix_(std::move(file_prefix)),
      limits_(limits),
      restore_pool_(std::move(restore_pool)) {}

SpillStore::~SpillStore() {
  clear();
}

bool SpillStore::has_room(std::size_t payload_bytes) const noexcept {
  return records_.size() < limits_.max_packets &&
         (records_.empty() || bytes_ + payload_bytes <= limits_.max_bytes);
}

Result<SpillStore::Segment*> SpillStore::writable_segment() {
  if (!segments_.empty() && segments_.back().write_offset < kSegmentBytes) {
    return &segments_.back();
  }
  Segment segment;
  segment.number = next_segment_++;
  segment.path = file_prefix_ + "-" + std::to_string(segment.number) + ".spill";
  segment.file =
      std::fopen(segment.path.c_str(), "w+b");  // NOLINT(cppcoreguidelines-owning-memory)
  if (segment.file == nullptr) {
    return data_loss("cannot create spill file", segment.path);
  }
  segments_.push_back(std::move(segment));
  return &segments_.back();
}

const SpillStore::Segment* SpillStore::segment(std::uint64_t number) const noexcept {
  for (const Segment& candidate : segments_) {
    if (candidate.number == number) {
      return &candidate;
    }
  }
  return nullptr;
}

SpillStore::Segment* SpillStore::segment(std::uint64_t number) noexcept {
  for (Segment& candidate : segments_) {
    if (candidate.number == number) {
      return &candidate;
    }
  }
  return nullptr;
}

Status SpillStore::push(const Packet& packet, std::size_t payload_bytes) {
  ByteWriter meta;
  write_packet_header(meta, packet.header());
  write_metadata(meta, packet.metadata());
  meta.put(static_cast<std::uint32_t>(packet.payload_count()));
  for (std::size_t i = 0; i < packet.payload_count(); ++i) {
    write_payload_info(meta, packet.payload(i));
  }

  FE_ASSIGN_OR_RETURN(Segment * target, writable_segment());
  if (std::fseek(target->file, static_cast<long>(target->write_offset), SEEK_SET) != 0 ||
      std::fwrite(meta.bytes().data(), 1, meta.bytes().size(), target->file) !=
          meta.bytes().size()) {
    return data_loss("cannot write spill record", target->path);
  }
  for (std::size_t i = 0; i < packet.payload_count(); ++i) {
    const BufferView& view = packet.payload(i);
    if (std::fwrite(view.data(), 1, view.length(), target->file) != view.length()) {
      return data_loss("cannot write spilled payload", target->path);
    }
  }
  Record record;
  record.segment = target->number;
  record.offset = target->write_offset;
  record.meta_bytes = meta.bytes().size();
  record.payload_bytes = payload_bytes;
  record.control = is_control(packet);
  target->write_offset += meta.bytes().size() + payload_bytes;
  ++target->pending_records;
  records_.push_back(record);
  bytes_ += payload_bytes;
  control_ += record.control ? 1 : 0;
  return {};
}

std::uint64_t SpillStore::restore_pool_releases() const {
  const BufferPoolStats stats = restore_pool_.stats();
  return stats.acquisitions - stats.in_use_blocks;
}

bool SpillStore::may_restore() const {
  return !waiting_ || restore_pool_releases() != releases_at_wait_;
}

Result<bool> SpillStore::restore_payload(const Segment& source, const PayloadInfo& info,
                                         Packet& packet) const {
  const auto length = static_cast<std::size_t>(info.length);
  Result<WritableLease> acquired = restore_pool_.acquire(length);
  if (!acquired.ok() && acquired.status().code() == StatusCode::ResourceExhausted) {
    return false;
  }
  FE_ASSIGN_OR_RETURN(WritableLease lease, std::move(acquired));
  if (std::fread(lease.data(), 1, length, source.file) != length) {
    return data_loss("cannot read spilled payload", source.path);
  }
  restore_pool_.copy_stats().record(CopyReason::Spill, length);
  BufferView view(std::move(lease).publish());
  if (info.layout.rank > 0) {
    FE_ASSIGN_OR_RETURN(view, view.with_layout(info.layout));
  }
  FE_RETURN_IF_ERROR(packet.add_payload(view.with_plane(info.plane)));
  return true;
}

Result<PacketRef> SpillStore::pop() {
  // Read before acquiring: a buffer released after a failed acquire then counts as released.
  const std::uint64_t releases = restore_pool_releases();
  const Record record = records_.front();
  const Segment* source = segment(record.segment);
  if (source == nullptr) {
    return internal_error("spill record refers to a missing segment");
  }
  std::vector<std::uint8_t> meta(record.meta_bytes);
  if (std::fseek(source->file, static_cast<long>(record.offset), SEEK_SET) != 0 ||
      std::fread(meta.data(), 1, meta.size(), source->file) != meta.size()) {
    return data_loss("cannot read spill record", source->path);
  }
  ByteReader in(meta);
  auto packet = std::make_shared<Packet>();
  std::uint32_t payload_count = 0;
  if (!read_packet_header(in, packet->header()) || !read_metadata(in, packet->metadata()) ||
      !in.get(payload_count)) {
    return data_loss("corrupt spill record", source->path);
  }
  for (std::uint32_t i = 0; i < payload_count; ++i) {
    PayloadInfo info;
    if (!read_payload_info(in, info)) {
      return data_loss("corrupt spill record payload", source->path);
    }
    FE_ASSIGN_OR_RETURN(const bool restored, restore_payload(*source, info, *packet));
    if (!restored) {
      // The buffers already taken for this packet go back as it is dropped: they do not
      // count as a release that may make room.
      waiting_ = true;
      releases_at_wait_ = releases + packet->payload_count();
      return PacketRef();  // the restored packets still held downstream return buffers
    }
  }

  waiting_ = false;
  records_.pop_front();
  bytes_ -= record.payload_bytes;
  control_ -= record.control ? 1 : 0;
  release_read_segment(record.segment);
  return PacketRef(std::move(packet));
}

void SpillStore::release_read_segment(std::uint64_t number) noexcept {
  Segment* source = segment(number);
  if (source == nullptr || --source->pending_records > 0) {
    return;
  }
  if (source == &segments_.back()) {
    source->write_offset = 0;  // reuse the file for the next records
    return;
  }
  // FIFO: a fully read segment that is not the write segment is the oldest one.
  close_and_remove(segments_.front());
  segments_.pop_front();
}

void SpillStore::close_and_remove(Segment& segment) noexcept {
  if (segment.file != nullptr) {
    std::fclose(segment.file);  // NOLINT(cppcoreguidelines-owning-memory)
    segment.file = nullptr;
    std::remove(segment.path.c_str());
  }
}

void SpillStore::clear() noexcept {
  for (Segment& segment : segments_) {
    close_and_remove(segment);
  }
  segments_.clear();
  records_.clear();
  bytes_ = 0;
  control_ = 0;
  waiting_ = false;
}

}  // namespace fe::detail
