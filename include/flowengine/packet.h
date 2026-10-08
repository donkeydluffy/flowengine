// Packet = Header + Metadata + Payloads[] (PRD §11.1).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/buffer_view.h"
#include "flowengine/status.h"

namespace fe {

// Packet flags (bit set). 32 bits leave room for flags added by later milestones.
enum class PacketFlags : std::uint32_t {  // NOLINT(performance-enum-size)
  None = 0,
  Barrier = 1U << 0U,
  EndOfStream = 1U << 1U,
  Partial = 1U << 2U,
  Replay = 1U << 3U,
};

constexpr PacketFlags operator|(PacketFlags a, PacketFlags b) noexcept {
  return static_cast<PacketFlags>(static_cast<std::uint32_t>(a) | static_cast<std::uint32_t>(b));
}
constexpr PacketFlags operator&(PacketFlags a, PacketFlags b) noexcept {
  return static_cast<PacketFlags>(static_cast<std::uint32_t>(a) & static_cast<std::uint32_t>(b));
}
constexpr PacketFlags& operator|=(PacketFlags& a, PacketFlags b) noexcept {
  return a = a | b;
}
constexpr bool has_flag(PacketFlags set, PacketFlags flag) noexcept {
  return (set & flag) == flag && flag != PacketFlags::None;
}

// Distributed trace context carried across process/remote boundaries (FR-OBS-011),
// W3C trace-context compatible in size.
struct TraceContext {
  std::uint64_t trace_id_high = 0;
  std::uint64_t trace_id_low = 0;
  std::uint64_t span_id = 0;
  std::uint8_t trace_flags = 0;

  bool valid() const noexcept { return trace_id_high != 0 || trace_id_low != 0; }
};

// Fixed-size packet header. Identifiers are numeric; the engine interns names (run, stream,
// schema) to keep the header copyable without allocation. Zero means "unset".
struct PacketHeader {
  std::uint64_t packet_id = 0;
  std::uint64_t run_id = 0;
  std::uint64_t graph_revision = 0;
  std::uint32_t phase_id = 0;
  std::uint64_t config_epoch = 0;
  std::uint64_t membership_epoch = 0;
  std::uint64_t stream_key = 0;
  // Sequence / frame number within the stream.
  std::uint64_t sequence = 0;
  // Nanoseconds; event time comes from the source, ingest time from the engine clock.
  std::int64_t event_time_ns = 0;
  std::int64_t ingest_time_ns = 0;
  std::uint32_t schema_id = 0;
  std::uint32_t schema_version = 0;
  TraceContext trace;
  PacketFlags flags = PacketFlags::None;
};

using MetadataValue = std::variant<bool, std::int64_t, double, std::string>;

// Small typed key/value metadata. Bounded to kMaxEntries entries; keys are unique.
// Setters are named per type so integer literals never silently become bool or double.
class Metadata {
 public:
  static constexpr std::size_t kMaxEntries = 64;

  Status set_bool(std::string_view key, bool value);
  Status set_int(std::string_view key, std::int64_t value);
  Status set_double(std::string_view key, double value);
  Status set_string(std::string_view key, std::string value);

  // nullptr if absent.
  const MetadataValue* find(std::string_view key) const noexcept;
  // nullptr if absent or of a different type.
  template <typename T>
  const T* get(std::string_view key) const noexcept {
    const MetadataValue* value = find(key);
    return value != nullptr ? std::get_if<T>(value) : nullptr;
  }

  bool erase(std::string_view key) noexcept;
  std::size_t size() const noexcept { return entries_.size(); }
  bool empty() const noexcept { return entries_.empty(); }
  const std::vector<std::pair<std::string, MetadataValue>>& entries() const noexcept {
    return entries_;
  }

 private:
  Status set(std::string_view key, MetadataValue value);

  std::vector<std::pair<std::string, MetadataValue>> entries_;
};

// A unit of data flowing through the graph. Payload views reference shared, immutable
// buffers, so copying a Packet (e.g. for fan-out) never copies payload bytes.
class Packet {
 public:
  static constexpr std::size_t kMaxPayloads = 16;

  PacketHeader& header() noexcept { return header_; }
  const PacketHeader& header() const noexcept { return header_; }
  Metadata& metadata() noexcept { return metadata_; }
  const Metadata& metadata() const noexcept { return metadata_; }

  // Appends a payload view (e.g. one per image plane). Fails with InvalidArgument for an
  // empty view and ResourceExhausted beyond kMaxPayloads.
  Status add_payload(BufferView view);
  std::size_t payload_count() const noexcept { return payloads_.size(); }
  // Precondition: index < payload_count().
  const BufferView& payload(std::size_t index) const noexcept { return payloads_[index]; }
  const std::vector<BufferView>& payloads() const noexcept { return payloads_; }
  void clear_payloads() noexcept { payloads_.clear(); }

  bool has_flag(PacketFlags flag) const noexcept { return fe::has_flag(header_.flags, flag); }

 private:
  PacketHeader header_;
  Metadata metadata_;
  std::vector<BufferView> payloads_;
};

}  // namespace fe
