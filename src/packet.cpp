#include "flowengine/packet.h"

#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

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
