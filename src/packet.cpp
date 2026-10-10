#include "flowengine/packet.h"

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <variant>

#include "flowengine/buffer_view.h"
#include "flowengine/status.h"

namespace fe {

Status Metadata::set(std::string_view key, MetadataValue value) {
  if (key.empty()) {
    return invalid_argument_error("metadata key must not be empty");
  }
  for (auto& entry : entries_) {
    if (entry.first == key) {
      entry.second = std::move(value);
      return {};
    }
  }
  if (entries_.size() >= kMaxEntries) {
    return resource_exhausted_error("metadata exceeds " + std::to_string(kMaxEntries) + " entries");
  }
  entries_.emplace_back(std::string(key), std::move(value));
  return {};
}

Status Metadata::set_bool(std::string_view key, bool value) {
  return set(key, MetadataValue(std::in_place_type<bool>, value));
}

Status Metadata::set_int(std::string_view key, std::int64_t value) {
  return set(key, MetadataValue(std::in_place_type<std::int64_t>, value));
}

Status Metadata::set_double(std::string_view key, double value) {
  return set(key, MetadataValue(std::in_place_type<double>, value));
}

Status Metadata::set_string(std::string_view key, std::string value) {
  return set(key, MetadataValue(std::in_place_type<std::string>, std::move(value)));
}

const MetadataValue* Metadata::find(std::string_view key) const noexcept {
  for (const auto& entry : entries_) {
    if (entry.first == key) {
      return &entry.second;
    }
  }
  return nullptr;
}

bool Metadata::erase(std::string_view key) noexcept {
  for (auto it = entries_.begin(); it != entries_.end(); ++it) {
    if (it->first == key) {
      entries_.erase(it);
      return true;
    }
  }
  return false;
}

Status Packet::add_payload(BufferView view) {
  if (!view.valid()) {
    return invalid_argument_error("packet payload view is empty");
  }
  if (payloads_.size() >= kMaxPayloads) {
    return resource_exhausted_error("packet exceeds " + std::to_string(kMaxPayloads) + " payloads");
  }
  payloads_.push_back(std::move(view));
  return {};
}

namespace {

constexpr std::uint64_t kFnvOffset = 1469598103934665603ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;

// FNV-1a over values written byte by byte, little-endian, so the hash does not depend on
// the platform's byte order.
class Fnv {
 public:
  void bytes(const std::byte* data, std::size_t size) noexcept {
    for (std::size_t i = 0; i < size; ++i) {
      byte(static_cast<std::uint8_t>(data[i]));
    }
  }
  void u64(std::uint64_t value) noexcept {
    for (unsigned i = 0; i < 8; ++i) {
      byte(static_cast<std::uint8_t>(value >> (8U * i)));
    }
  }
  void text(std::string_view value) noexcept {
    u64(value.size());
    bytes(reinterpret_cast<const std::byte*>(value.data()),  // NOLINT(*-reinterpret-cast)
          value.size());
  }
  std::uint64_t value() const noexcept { return hash_; }

 private:
  void byte(std::uint8_t value) noexcept {
    hash_ ^= value;
    hash_ *= kFnvPrime;
  }

  std::uint64_t hash_ = kFnvOffset;
};

}  // namespace

std::uint64_t packet_hash(const Packet& packet) noexcept {
  Fnv fnv;
  const PacketHeader& header = packet.header();
  fnv.u64(header.stream_key);
  fnv.u64(header.sequence);
  fnv.u64(static_cast<std::uint64_t>(header.event_time_ns));
  fnv.u64(header.schema_id);
  fnv.u64(header.schema_version);
  fnv.u64(static_cast<std::uint32_t>(header.flags) &
          ~static_cast<std::uint32_t>(PacketFlags::Replay));
  const auto& entries = packet.metadata().entries();
  fnv.u64(entries.size());
  for (const auto& [key, value] : entries) {
    fnv.text(key);
    fnv.u64(value.index());
    if (const auto* b = std::get_if<bool>(&value)) {
      fnv.u64(*b ? 1 : 0);
    } else if (const auto* i = std::get_if<std::int64_t>(&value)) {
      fnv.u64(static_cast<std::uint64_t>(*i));
    } else if (const auto* d = std::get_if<double>(&value)) {
      std::uint64_t bits = 0;
      std::memcpy(&bits, d, sizeof(bits));
      fnv.u64(bits);
    } else if (const auto* text = std::get_if<std::string>(&value)) {
      fnv.text(*text);
    }
  }
  fnv.u64(packet.payload_count());
  for (std::size_t i = 0; i < packet.payload_count(); ++i) {
    const BufferView& view = packet.payload(i);
    fnv.u64(view.length());
    if (view.data() != nullptr) {
      fnv.bytes(view.data(), view.length());
    }
  }
  return fnv.value();
}

std::string_view control_kind_name(ControlKind kind) noexcept {
  switch (kind) {
    case ControlKind::None:
      return "None";
    case ControlKind::Watermark:
      return "Watermark";
    case ControlKind::EndOfStream:
      return "EndOfStream";
    case ControlKind::Barrier:
      return "Barrier";
  }
  return "Unknown";
}

ControlKind control_kind(const Packet& packet) noexcept {
  if (packet.has_flag(PacketFlags::Barrier)) {
    return ControlKind::Barrier;
  }
  if (packet.has_flag(PacketFlags::EndOfStream)) {
    return ControlKind::EndOfStream;
  }
  if (packet.has_flag(PacketFlags::Watermark)) {
    return ControlKind::Watermark;
  }
  return ControlKind::None;
}

Packet make_watermark(std::int64_t time_ns) {
  Packet packet;
  packet.header().flags = PacketFlags::Watermark;
  packet.header().event_time_ns = time_ns;
  return packet;
}

Packet make_end_of_stream() {
  Packet packet;
  packet.header().flags = PacketFlags::EndOfStream;
  return packet;
}

Packet make_barrier(std::uint64_t id, std::string_view name) {
  Packet packet;
  packet.header().flags = PacketFlags::Barrier;
  packet.header().sequence = id;
  // A fresh packet has room for the entry; the key is not empty.
  (void)packet.metadata().set_string(kBarrierNameKey, std::string(name));
  return packet;
}

}  // namespace fe
