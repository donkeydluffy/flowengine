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

namespace fe::detail {
namespace {

// Metadata value tags in the record format.
enum class ValueTag : std::uint8_t { Bool = 0, Int = 1, Double = 2, String = 3 };

class Writer {
 public:
  template <typename T>
  void put(T value) {
    static_assert(std::is_trivially_copyable_v<T>);
    std::array<std::byte, sizeof(T)> raw{};
    std::memcpy(raw.data(), &value, sizeof(T));
    bytes_.insert(bytes_.end(), raw.begin(), raw.end());
  }
  void put_text(const std::string& text) {
    put(static_cast<std::uint64_t>(text.size()));
    const auto* begin =
        reinterpret_cast<const std::byte*>(text.data());  // NOLINT(*-reinterpret-cast)
    bytes_.insert(bytes_.end(), begin, begin + text.size());
  }
  const std::vector<std::byte>& bytes() const noexcept { return bytes_; }

 private:
  std::vector<std::byte> bytes_;
};

class Reader {
 public:
  explicit Reader(const std::vector<std::byte>& bytes) noexcept : bytes_(&bytes) {}

  template <typename T>
  bool get(T& value) noexcept {
    static_assert(std::is_trivially_copyable_v<T>);
    if (bytes_->size() - offset_ < sizeof(T)) {
      return false;
    }
    std::memcpy(&value, bytes_->data() + offset_, sizeof(T));
    offset_ += sizeof(T);
    return true;
  }
  bool get_text(std::string& text) {
    std::uint64_t size = 0;
    if (!get(size) || bytes_->size() - offset_ < size) {
      return false;
    }
    text.assign(
        reinterpret_cast<const char*>(bytes_->data() + offset_),  // NOLINT(*-reinterpret-cast)
        static_cast<std::size_t>(size));
    offset_ += static_cast<std::size_t>(size);
    return true;
  }

 private:
  const std::vector<std::byte>* bytes_;
  std::size_t offset_ = 0;
};

void write_header(Writer& out, const PacketHeader& header) {
  out.put(header.packet_id);
  out.put(header.run_id);
  out.put(header.graph_revision);
  out.put(header.phase_id);
  out.put(header.config_epoch);
  out.put(header.membership_epoch);
  out.put(header.stream_key);
  out.put(header.sequence);
  out.put(header.event_time_ns);
  out.put(header.ingest_time_ns);
  out.put(header.schema_id);
  out.put(header.schema_version);
  out.put(header.trace.trace_id_high);
  out.put(header.trace.trace_id_low);
  out.put(header.trace.span_id);
  out.put(header.trace.trace_flags);
  out.put(static_cast<std::uint32_t>(header.flags));
}

bool read_header(Reader& in, PacketHeader& header) {
  std::uint32_t flags = 0;
  const bool ok =
      in.get(header.packet_id) && in.get(header.run_id) && in.get(header.graph_revision) &&
      in.get(header.phase_id) && in.get(header.config_epoch) && in.get(header.membership_epoch) &&
      in.get(header.stream_key) && in.get(header.sequence) && in.get(header.event_time_ns) &&
      in.get(header.ingest_time_ns) && in.get(header.schema_id) && in.get(header.schema_version) &&
      in.get(header.trace.trace_id_high) && in.get(header.trace.trace_id_low) &&
      in.get(header.trace.span_id) && in.get(header.trace.trace_flags) && in.get(flags);
  header.flags = static_cast<PacketFlags>(flags);
  return ok;
}

void write_metadata(Writer& out, const Metadata& metadata) {
  out.put(static_cast<std::uint32_t>(metadata.size()));
  for (const auto& [key, value] : metadata.entries()) {
    out.put_text(key);
    if (const auto* flag = std::get_if<bool>(&value)) {
      out.put(ValueTag::Bool);
      out.put(static_cast<std::uint8_t>(*flag ? 1 : 0));
    } else if (const auto* integer = std::get_if<std::int64_t>(&value)) {
      out.put(ValueTag::Int);
      out.put(*integer);
    } else if (const auto* real = std::get_if<double>(&value)) {
      out.put(ValueTag::Double);
      out.put(*real);
    } else {
      out.put(ValueTag::String);
      out.put_text(std::get<std::string>(value));
    }
  }
}

bool read_metadata(Reader& in, Metadata& metadata) {
  std::uint32_t count = 0;
  if (!in.get(count)) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    std::string key;
    ValueTag tag = ValueTag::Bool;
    if (!in.get_text(key) || !in.get(tag)) {
      return false;
    }
    Status status;
    switch (tag) {
      case ValueTag::Bool: {
        std::uint8_t flag = 0;
        if (!in.get(flag)) {
          return false;
        }
        status = metadata.set_bool(key, flag != 0);
        break;
      }
      case ValueTag::Int: {
        std::int64_t value = 0;
        if (!in.get(value)) {
          return false;
        }
        status = metadata.set_int(key, value);
        break;
      }
      case ValueTag::Double: {
        double value = 0.0;
        if (!in.get(value)) {
          return false;
        }
        status = metadata.set_double(key, value);
        break;
      }
      case ValueTag::String: {
        std::string value;
        if (!in.get_text(value)) {
          return false;
        }
        status = metadata.set_string(key, std::move(value));
        break;
      }
      default:
        return false;
    }
    if (!status.ok()) {
      return false;
    }
  }
  return true;
}

struct PayloadInfo {
  std::uint32_t plane = 0;
  std::uint64_t length = 0;
  ViewLayout layout;
};

void write_payload_info(Writer& out, const BufferView& view) {
  out.put(view.plane());
  out.put(static_cast<std::uint64_t>(view.length()));
  const ViewLayout& layout = view.layout();
  out.put(layout.rank);
  out.put(static_cast<std::uint64_t>(layout.element_size));
  for (std::size_t i = 0; i < kMaxViewRank; ++i) {
    out.put(static_cast<std::uint64_t>(layout.dims[i]));
    out.put(static_cast<std::uint64_t>(layout.strides[i]));
  }
}

bool read_payload_info(Reader& in, PayloadInfo& info) {
  std::uint64_t element_size = 0;
  if (!in.get(info.plane) || !in.get(info.length) || !in.get(info.layout.rank) ||
      !in.get(element_size)) {
    return false;
  }
  info.layout.element_size = static_cast<std::size_t>(element_size);
  for (std::size_t i = 0; i < kMaxViewRank; ++i) {
    std::uint64_t dim = 0;
    std::uint64_t stride = 0;
    if (!in.get(dim) || !in.get(stride)) {
      return false;
    }
    info.layout.dims[i] = static_cast<std::size_t>(dim);
    info.layout.strides[i] = static_cast<std::size_t>(stride);
  }
  return info.layout.rank <= kMaxViewRank;
}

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
  Writer meta;
  write_header(meta, packet.header());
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

Result<PacketRef> SpillStore::pop() {
  const Record record = records_.front();
  const Segment* source = segment(record.segment);
  if (source == nullptr) {
    return internal_error("spill record refers to a missing segment");
  }
  std::vector<std::byte> meta(record.meta_bytes);
  if (std::fseek(source->file, static_cast<long>(record.offset), SEEK_SET) != 0 ||
      std::fread(meta.data(), 1, meta.size(), source->file) != meta.size()) {
    return data_loss("cannot read spill record", source->path);
  }
  Reader in(meta);
  auto packet = std::make_shared<Packet>();
  std::uint32_t payload_count = 0;
  if (!read_header(in, packet->header()) || !read_metadata(in, packet->metadata()) ||
      !in.get(payload_count)) {
    return data_loss("corrupt spill record", source->path);
  }
  for (std::uint32_t i = 0; i < payload_count; ++i) {
    PayloadInfo info;
    if (!read_payload_info(in, info)) {
      return data_loss("corrupt spill record payload", source->path);
    }
    const auto length = static_cast<std::size_t>(info.length);
    FE_ASSIGN_OR_RETURN(WritableLease lease, restore_pool_.acquire(length));
    if (std::fread(lease.data(), 1, length, source->file) != length) {
      return data_loss("cannot read spilled payload", source->path);
    }
    restore_pool_.copy_stats().record(CopyReason::Spill, length);
    BufferView view(std::move(lease).publish());
    if (info.layout.rank > 0) {
      FE_ASSIGN_OR_RETURN(view, view.with_layout(info.layout));
    }
    FE_RETURN_IF_ERROR(packet->add_payload(view.with_plane(info.plane)));
  }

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
}

}  // namespace fe::detail
