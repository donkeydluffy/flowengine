#include "internal/packet_codec.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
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

// Metadata value tags.
enum class ValueTag : std::uint8_t { Bool = 0, Int = 1, Double = 2, String = 3 };

Status corrupt(const char* what) {
  return {StatusCode::DataLoss, std::string("corrupt packet record: ") + what};
}

}  // namespace

bool ByteReader::get_text(std::string& text) {
  std::uint64_t size = 0;
  const std::uint8_t* raw = nullptr;
  if (!get(size) || size > size_ - offset_ || !get_raw(static_cast<std::size_t>(size), raw)) {
    return false;
  }
  text.assign(reinterpret_cast<const char*>(raw),  // NOLINT(*-reinterpret-cast)
              static_cast<std::size_t>(size));
  return true;
}

bool ByteReader::get_blob(std::vector<std::uint8_t>& blob) {
  std::uint64_t size = 0;
  const std::uint8_t* raw = nullptr;
  if (!get(size) || size > size_ - offset_ || !get_raw(static_cast<std::size_t>(size), raw)) {
    return false;
  }
  blob.assign(raw, raw + size);
  return true;
}

bool ByteReader::get_raw(std::size_t size, const std::uint8_t*& out) noexcept {
  if (size_ - offset_ < size) {
    return false;
  }
  out = data_ + offset_;
  offset_ += size;
  return true;
}

void write_packet_header(ByteWriter& out, const PacketHeader& header) {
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

bool read_packet_header(ByteReader& in, PacketHeader& header) {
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

void write_metadata(ByteWriter& out, const Metadata& metadata) {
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

bool read_metadata(ByteReader& in, Metadata& metadata) {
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

void write_payload_info(ByteWriter& out, const BufferView& view) {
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

bool read_payload_info(ByteReader& in, PayloadInfo& info) {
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

Result<BufferView> restore_payload(const BufferPool& pool, const PayloadInfo& info,
                                   const std::uint8_t* data) {
  const auto length = static_cast<std::size_t>(info.length);
  FE_ASSIGN_OR_RETURN(WritableLease lease, pool.acquire(length));
  if (length > 0) {
    std::memcpy(lease.data(), data, length);
  }
  pool.copy_stats().record(CopyReason::Spill, length);
  BufferView view(std::move(lease).publish());
  if (info.layout.rank > 0) {
    FE_ASSIGN_OR_RETURN(view, view.with_layout(info.layout));
  }
  return view.with_plane(info.plane);
}

void write_packet(ByteWriter& out, const Packet& packet) {
  write_packet_header(out, packet.header());
  write_metadata(out, packet.metadata());
  out.put(static_cast<std::uint32_t>(packet.payload_count()));
  for (std::size_t i = 0; i < packet.payload_count(); ++i) {
    const BufferView& view = packet.payload(i);
    write_payload_info(out, view);
    out.put_raw(view.data(), view.length());
  }
}

Result<PacketRef> read_packet(ByteReader& in, const BufferPool& pool) {
  auto packet = std::make_shared<Packet>();
  std::uint32_t payloads = 0;
  if (!read_packet_header(in, packet->header()) || !read_metadata(in, packet->metadata()) ||
      !in.get(payloads)) {
    return corrupt("header");
  }
  for (std::uint32_t i = 0; i < payloads; ++i) {
    PayloadInfo info;
    const std::uint8_t* bytes = nullptr;
    if (!read_payload_info(in, info) || !in.get_raw(static_cast<std::size_t>(info.length), bytes)) {
      return corrupt("payload");
    }
    FE_ASSIGN_OR_RETURN(BufferView view, restore_payload(pool, info, bytes));
    FE_RETURN_IF_ERROR(packet->add_payload(std::move(view)));
  }
  return PacketRef(std::move(packet));
}

}  // namespace fe::detail
