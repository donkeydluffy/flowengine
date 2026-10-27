// Input Group runtime: buffers, watermarks, policies and bundle assembly shared by the
// built-in matchers (see internal/input_group.h; matchers in input_group_matchers.cpp).
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "internal/edge_queue.h"
#include "internal/input_group.h"

namespace fe::detail {
namespace {

constexpr std::int64_t kMinTime = std::numeric_limits<std::int64_t>::min();

// a - b for b >= 0, saturating above kNoWatermark.
std::int64_t minus(std::int64_t a, std::int64_t b) noexcept {
  if (a == kNoWatermark) {
    return kNoWatermark;
  }
  if (a < kMinTime + 1 + b) {
    return kMinTime + 1;
  }
  return a - b;
}

Result<std::uint64_t> read_header(const Packet& packet, PacketField::Source source) {
  const PacketHeader& header = packet.header();
  switch (source) {
    case PacketField::Source::Sequence:
      return header.sequence;
    case PacketField::Source::StreamKey:
      return header.stream_key;
    case PacketField::Source::EventTime:
      return static_cast<std::uint64_t>(header.event_time_ns);
    case PacketField::Source::IngestTime:
      return static_cast<std::uint64_t>(header.ingest_time_ns);
    case PacketField::Source::PacketId:
      return header.packet_id;
    case PacketField::Source::Metadata:
      break;
  }
  return internal_error("not a header field");
}

// Admission order must increase within a port and be unique in the group (custom
// matchers locate candidates by it). Empty when it does, else what is wrong.
std::string_view admission_order_error(const GroupSnapshot& snapshot) {
  std::vector<std::uint64_t> seqs;
  for (const GroupSnapshot::Port& port : snapshot.ports) {
    for (std::size_t i = 1; i < port.seq.size(); ++i) {
      if (port.seq[i] <= port.seq[i - 1]) {
        return "not increasing";
      }
    }
    seqs.insert(seqs.end(), port.seq.begin(), port.seq.end());
  }
  std::sort(seqs.begin(), seqs.end());
  return std::adjacent_find(seqs.begin(), seqs.end()) != seqs.end() ? "not unique" : "";
}

}  // namespace

Result<std::int64_t> read_integer(const Packet& packet, const PacketField& field) {
  if (field.source != PacketField::Source::Metadata) {
    FE_ASSIGN_OR_RETURN(const auto value, read_header(packet, field.source));
    return static_cast<std::int64_t>(value);
  }
  const auto* value = packet.metadata().get<std::int64_t>(field.key);
  if (value == nullptr) {
    return invalid_argument_error("metadata '" + field.key + "' is missing or not an integer");
  }
  return *value;
}

Status append_key(const Packet& packet, const PacketField& field, std::string& out) {
  if (field.source != PacketField::Source::Metadata) {
    FE_ASSIGN_OR_RETURN(const auto value, read_header(packet, field.source));
    out += 'u' + std::to_string(value);
  } else {
    const MetadataValue* value = packet.metadata().find(field.key);
    if (value == nullptr) {
      return invalid_argument_error("metadata '" + field.key + "' is missing");
    }
    if (const auto* flag = std::get_if<bool>(value)) {
      out += *flag ? "b1" : "b0";
    } else if (const auto* integer = std::get_if<std::int64_t>(value)) {
      out += 'i' + std::to_string(*integer);
    } else if (const auto* real = std::get_if<double>(value)) {
      std::uint64_t bits = 0;
      std::memcpy(&bits, real, sizeof bits);
      out += 'd' + std::to_string(bits);
    } else if (const auto* text = std::get_if<std::string>(value)) {
      out += 's' + std::to_string(text->size()) + ':' + *text;
    }
  }
  out += '\x1f';
  return {};
}

std::uint64_t hash_key(const std::string& text) noexcept {
  std::uint64_t hash = 1469598103934665603ULL;
  for (const char c : text) {
    hash ^= static_cast<unsigned char>(c);
    hash *= 1099511628211ULL;
  }
  return hash;
}

// ---- Construction ----

InputGroupRuntime::InputGroupRuntime(const NodeDescriptor& descriptor, std::size_t index,
                                     const InputGroupSpec& spec)
    : index_(index), id_(spec.id), config_(spec.config), node_inputs_(descriptor.inputs.size()) {
  for (std::size_t local = 0; local < spec.ports.size(); ++local) {
    Port port;
    port.id = spec.ports[local];
    port.node_port = descriptor.input_index(port.id);
    port.role = config_.role_of(port.id);
    switch (port.role) {
      case PortRole::Required:
        required_.push_back(local);
        normal_.push_back(local);
        break;
      case PortRole::Optional:
        normal_.push_back(local);
        break;
      case PortRole::Side:
        side_.push_back(local);
        break;
      case PortRole::Event:
        event_.push_back(local);
        break;
    }
    if (port.id == config_.primary_port) {
      primary_ = local;
    }
    PacketRef fallback;
    for (const DefaultInput& entry : config_.defaults) {
      if (entry.port == port.id) {
        fallback = std::make_shared<const Packet>(entry.packet);
      }
    }
    defaults_.push_back(std::move(fallback));
    ports_.push_back(std::move(port));
  }
  if (config_.late == LatePolicy::SideOutput) {
    late_output_port_ = descriptor.output_index(config_.late_output_port);
  }
}

// ---- Matcher hook defaults ----

bool InputGroupRuntime::duplicates(const GroupPacket& a, const GroupPacket& b) const {
  return uses_time() && a.time == b.time;
}

bool InputGroupRuntime::matcher_late(std::size_t /*local*/, const GroupPacket& /*packet*/) const {
  return false;
}

Status InputGroupRuntime::extract_matcher(std::size_t /*local*/, GroupPacket& /*packet*/) const {
  return {};
}

std::uint64_t InputGroupRuntime::bundle_key(const GroupPacket* /*reference*/,
                                            const MatchBundle& out) const {
  const auto first = std::find_if(out.inputs.begin(), out.inputs.end(),
                                  [](const auto& port) { return !port.empty(); });
  return first != out.inputs.end() ? first->front()->header().stream_key : 0;
}

bool InputGroupRuntime::evaluates_missing(MatchReason reason) const {
  return reason != MatchReason::Event && reason != MatchReason::Passthrough &&
         reason != MatchReason::Late;
}

std::int64_t InputGroupRuntime::earliest_bundle_time(std::int64_t time) const {
  return time;
}

std::size_t InputGroupRuntime::consumed_count(const Picks& picks) const {
  std::size_t count = 0;
  for (std::size_t local = 0; local < picks.size(); ++local) {
    count += consumes(local) ? picks[local].size() : 0;
  }
  return count;
}

bool InputGroupRuntime::consumes(std::size_t local) const {
  return ports_[local].role != PortRole::Side;
}

bool InputGroupRuntime::reopen(std::size_t /*local*/, const GroupPacket& /*packet*/,
                               ReopenedWindow& /*window*/) const {
  return false;
}

// ---- Watermarks and helpers ----

bool InputGroupRuntime::is_normal(std::size_t local) const noexcept {
  const PortRole role = ports_[local].role;
  return role == PortRole::Required || role == PortRole::Optional;
}

std::int64_t InputGroupRuntime::progress(std::size_t local) const noexcept {
  const Port& port = ports_[local];
  std::int64_t watermark = port.explicit_watermark;
  if (config_.watermark == WatermarkSource::EventTime && uses_time() &&
      port.observed_max != kNoWatermark) {
    watermark = std::max(watermark, minus(port.observed_max, config_.max_out_of_order_ns));
  }
  return watermark;
}

std::int64_t InputGroupRuntime::port_watermark(std::size_t local) const noexcept {
  return ports_[local].closed ? kForever : progress(local);
}

std::int64_t InputGroupRuntime::group_watermark() const noexcept {
  const std::vector<std::size_t>& ports = required_.empty() ? normal_ : required_;
  if (ports.empty()) {
    return kNoWatermark;
  }
  std::int64_t watermark = kForever;
  for (const std::size_t local : ports) {
    watermark = std::min(watermark, port_watermark(local));
  }
  return watermark;
}

bool InputGroupRuntime::same_epoch(const GroupPacket& a, const GroupPacket& b) noexcept {
  return a.config_epoch == b.config_epoch && a.membership_epoch == b.membership_epoch;
}

bool InputGroupRuntime::epoch_before(const GroupPacket& a, const GroupPacket& b) noexcept {
  if (a.config_epoch != b.config_epoch) {
    return a.config_epoch < b.config_epoch;
  }
  return a.membership_epoch < b.membership_epoch;
}

bool InputGroupRuntime::all_closed(const std::vector<std::size_t>& locals) const noexcept {
  return std::all_of(locals.begin(), locals.end(),
                     [this](std::size_t local) { return ports_[local].closed; });
}

std::vector<std::size_t> InputGroupRuntime::missing_required(const Picks& picks) const {
  std::vector<std::size_t> missing;
  for (const std::size_t local : required_) {
    if (picks[local].empty()) {
      missing.push_back(local);
    }
  }
  return missing;
}

std::int64_t InputGroupRuntime::oldest_ingest(const Picks& picks) const noexcept {
  std::int64_t oldest = kForever;
  for (std::size_t local = 0; local < picks.size(); ++local) {
    for (const std::size_t position : picks[local]) {
      oldest = std::min(oldest, ports_[local].packets[position].ingest_ns);
    }
  }
  return oldest;
}

std::size_t InputGroupRuntime::last_arrival_port(const Picks& picks) const noexcept {
  std::size_t best = kNoIndex;
  std::uint64_t best_seq = 0;
  for (std::size_t local = 0; local < picks.size(); ++local) {
    for (const std::size_t position : picks[local]) {
      const std::uint64_t seq = ports_[local].packets[position].seq;
      if (best == kNoIndex || seq > best_seq) {
        best = local;
        best_seq = seq;
      }
    }
  }
  return best;
}

bool InputGroupRuntime::timed_out(std::int64_t since_ns, std::int64_t now) const noexcept {
  return config_.timeout_ns > 0 && since_ns != kForever && now - since_ns >= config_.timeout_ns;
}

bool InputGroupRuntime::timeout_applies() const noexcept {
  return config_.timeout_ns > 0 && config_.missing != MissingPolicy::Wait;
}

bool InputGroupRuntime::may_resolve(MatchReason reason) const noexcept {
  return config_.missing != MissingPolicy::Wait ||
         (reason != MatchReason::Timeout && reason != MatchReason::EndOfInput);
}

std::string InputGroupRuntime::describe() const {
  return "input group '" + id_ + "' (" + std::string(matcher_kind_name(config_.matcher)) + ")";
}

// ---- Ingestion ----

Status InputGroupRuntime::extract(std::size_t local, GroupPacket& packet) const {
  const Packet& data = *packet.packet;
  const Port& port = ports_[local];
  const auto error = [&](const Status& status) {
    return Status(status.code(), describe() + ": packet on port '" + port.id +
                                     "' cannot be matched: " + status.message());
  };
  if (config_.epoch_rule != EpochRule::Ignore) {
    packet.config_epoch = data.header().config_epoch;
    if (config_.epoch_rule == EpochRule::SameConfigAndMembershipEpoch) {
      packet.membership_epoch = data.header().membership_epoch;
    }
  }
  if (uses_time() && (is_normal(local) || port.role == PortRole::Side)) {
    Result<std::int64_t> time = read_integer(data, config_.timestamp_field);
    if (!time.ok()) {
      return error(time.status());
    }
    packet.time = *time;
  }
  const Status status = extract_matcher(local, packet);
  return status.ok() ? status : error(status);
}

bool InputGroupRuntime::wants(std::size_t local) const {
  const Port& port = ports_[local];
  if (port.role == PortRole::Side) {
    return true;
  }
  if (port.role == PortRole::Event) {
    return port.packets.empty();
  }
  return normal_demand(local) > 0;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): port, size, time.
bool InputGroupRuntime::fits(std::size_t local, std::size_t bytes, std::int64_t time,
                             bool timed) const {
  std::size_t packets = total_packets_;
  std::size_t buffered = total_bytes_;
  const Port& port = ports_[local];
  if (port.role == PortRole::Side && !uses_time()) {
    // The arriving value replaces the buffered one.
    packets -= port.packets.size();
    for (const GroupPacket& packet : port.packets) {
      buffered -= packet.bytes;
    }
  }
  // Every other empty port keeps room for one packet.
  std::size_t reserved = 0;
  for (std::size_t other = 0; other < ports_.size(); ++other) {
    if (other != local && ports_[other].packets.empty()) {
      ++reserved;
    }
  }
  if (packets + 1 + reserved > config_.max_packets) {
    return false;
  }
  if (config_.max_bytes != 0 && buffered + bytes > config_.max_bytes) {
    return false;
  }
  if (timed && config_.max_time_span_ns > 0) {
    std::int64_t low = time;
    std::int64_t high = time;
    for (const std::size_t other : normal_) {
      for (const GroupPacket& packet : ports_[other].packets) {
        low = std::min(low, packet.time);
        high = std::max(high, packet.time);
      }
    }
    if (static_cast<std::uint64_t>(high) - static_cast<std::uint64_t>(low) >
        static_cast<std::uint64_t>(config_.max_time_span_ns)) {
      return false;
    }
  }
  return true;
}

bool InputGroupRuntime::must_wait(std::size_t local, const Packet& packet,
                                  std::size_t bytes) const {
  if (config_.overflow != OverflowPolicy::Block) {
    return false;
  }
  if (config_.max_bytes != 0 && bytes > config_.max_bytes) {
    return false;  // can never fit: admit() fails the run
  }
  std::int64_t time = 0;
  bool timed = uses_time() && is_normal(local) && config_.max_time_span_ns > 0;
  if (timed) {
    Result<std::int64_t> value = read_integer(packet, config_.timestamp_field);
    if (!value.ok()) {
      return false;  // admit() reports the missing field
    }
    time = *value;
    const std::int64_t threshold = progress(local);
    timed = threshold == kNoWatermark || time >= threshold;  // a late packet never joins the span
  }
  return !fits(local, bytes, time, timed);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): port, packet, size, time.
Status InputGroupRuntime::admit(std::size_t local, PacketRef packet, std::size_t bytes,
                                std::int64_t now, std::vector<SideOutput>& side,
                                std::int64_t due_ns) {
  GroupPacket entry;
  entry.packet = std::move(packet);
  entry.bytes = bytes;
  entry.ingest_ns = now;
  entry.due_ns = due_ns;
  entry.seq = next_seq_++;
  changed_ = true;
  FE_RETURN_IF_ERROR(extract(local, entry));
  ++candidates_;
  Port& port = ports_[local];
  if (is_normal(local)) {
    const std::int64_t threshold = progress(local);
    const bool time_late = uses_time() && threshold != kNoWatermark && entry.time < threshold;
    if (time_late || matcher_late(local, entry)) {
      return handle_late(local, std::move(entry), side);
    }
    if (uses_time()) {
      port.observed_max = std::max(port.observed_max, entry.time);
    }
    FE_ASSIGN_OR_RETURN(const bool keep, handle_duplicate(local, entry));
    if (!keep) {
      return {};
    }
  } else if (port.role == PortRole::Side && !uses_time()) {
    while (!port.packets.empty()) {
      discard(local, 0);  // superseded value
    }
  }
  FE_ASSIGN_OR_RETURN(const bool fits_now, make_room(local, entry, /*in_port=*/true));
  if (fits_now) {
    push(local, std::move(entry));
  }
  return {};
}

Status InputGroupRuntime::handle_late(std::size_t local, GroupPacket packet,
                                      std::vector<SideOutput>& side) {
  ++late_;
  switch (config_.late) {
    case LatePolicy::Drop:
      ++dropped_;
      return {};
    case LatePolicy::SideOutput:
      side.push_back(SideOutput{late_output_port_, std::move(packet.packet)});
      return {};
    case LatePolicy::ReopenWindow: {
      ReopenedWindow window;
      window.local = local;
      if (!reopen(local, packet, window)) {
        ++dropped_;
        return {};
      }
      // A reopened window is buffered like any packet: the overflow policy applies.
      FE_ASSIGN_OR_RETURN(const bool room, make_room(local, packet, /*in_port=*/false));
      if (!room) {
        return {};
      }
      total_packets_ += 1;
      total_bytes_ += packet.bytes;
      peak_packets_ = std::max(peak_packets_, total_packets_);
      peak_bytes_ = std::max(peak_bytes_, total_bytes_);
      window.packet = std::move(packet);
      reopened_.push_back(std::move(window));
      return {};
    }
    case LatePolicy::Fail:
      break;
  }
  const std::int64_t watermark = progress(local);
  return out_of_range_error(
      describe() + ": late packet on port '" + ports_[local].id + "' (time " +
      std::to_string(packet.time) + ", watermark " +
      (watermark == kNoWatermark ? std::string("none") : std::to_string(watermark)) +
      "); late policy Fail");
}

Result<bool> InputGroupRuntime::handle_duplicate(std::size_t local, const GroupPacket& packet) {
  Port& port = ports_[local];
  std::vector<std::size_t> found;
  for (std::size_t i = 0; i < port.packets.size(); ++i) {
    if (same_epoch(port.packets[i], packet) && duplicates(port.packets[i], packet)) {
      found.push_back(i);
    }
  }
  if (found.empty()) {
    return true;
  }
  ++duplicates_;
  switch (config_.duplicate) {
    case DuplicatePolicy::KeepAll:
      return true;
    case DuplicatePolicy::KeepFirst:
      ++dropped_;
      return false;
    case DuplicatePolicy::KeepLast:
      for (auto it = found.rbegin(); it != found.rend(); ++it) {
        discard(local, *it);
      }
      return true;
    case DuplicatePolicy::Fail:
      break;
  }
  return Status(StatusCode::AlreadyExists,
                describe() + ": duplicate packet on port '" + port.id + "'; duplicate policy Fail");
}

Result<bool> InputGroupRuntime::make_room(std::size_t local, const GroupPacket& packet,
                                          bool in_port) {
  // The time span bounds the port buffers; a reopened late window is outside them.
  const bool timed = in_port && uses_time() && is_normal(local);
  if (fits(local, packet.bytes, packet.time, timed)) {
    return true;
  }
  ++overflows_;
  const bool never_fits = config_.max_bytes != 0 && packet.bytes > config_.max_bytes;
  switch (config_.overflow) {
    case OverflowPolicy::DropOldest:
      while (!never_fits && !fits(local, packet.bytes, packet.time, timed) && evict_oldest()) {
      }
      if (!never_fits && fits(local, packet.bytes, packet.time, timed)) {
        return true;
      }
      ++dropped_;
      return false;
    case OverflowPolicy::DropNewest:
      ++dropped_;
      return false;
    case OverflowPolicy::Block:
    case OverflowPolicy::Fail:
      break;
  }
  if (never_fits) {
    return resource_exhausted_error(describe() + ": packet of " + std::to_string(packet.bytes) +
                                    " bytes on port '" + ports_[local].id + "' exceeds max_bytes " +
                                    std::to_string(config_.max_bytes));
  }
  return resource_exhausted_error(describe() + " is full (max_packets " +
                                  std::to_string(config_.max_packets) + ", max_bytes " +
                                  std::to_string(config_.max_bytes) + ", max_time_span_ns " +
                                  std::to_string(config_.max_time_span_ns) + "); overflow policy " +
                                  std::string(overflow_policy_name(config_.overflow)));
}

bool InputGroupRuntime::evict_oldest() {
  std::size_t best_port = kNoIndex;
  std::uint64_t best_seq = 0;
  for (std::size_t local = 0; local < ports_.size(); ++local) {
    const Port& port = ports_[local];
    // A blocked port's barrier is held by the alignment and never evicted.
    if (!port.blocked && !port.packets.empty() &&
        (best_port == kNoIndex || port.packets.front().seq < best_seq)) {
      best_port = local;
      best_seq = port.packets.front().seq;
    }
  }
  if (best_port == kNoIndex) {
    return false;
  }
  discard(best_port, 0);
  return true;
}

void InputGroupRuntime::push(std::size_t local, GroupPacket packet) {
  total_packets_ += 1;
  total_bytes_ += packet.bytes;
  peak_packets_ = std::max(peak_packets_, total_packets_);
  peak_bytes_ = std::max(peak_bytes_, total_bytes_);
  ports_[local].packets.push_back(std::move(packet));
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): port, then position.
void InputGroupRuntime::discard(std::size_t local, std::size_t position) {
  Port& port = ports_[local];
  const GroupPacket& packet = port.packets[position];
  if (!packet.used) {
    ++dropped_;
  }
  total_packets_ -= 1;
  total_bytes_ -= packet.bytes;
  port.packets.erase(port.packets.begin() + static_cast<std::ptrdiff_t>(position));
  ++removals_;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): port, then position.
void InputGroupRuntime::drop_late(std::size_t local, std::size_t position) {
  ++late_;
  discard(local, position);
}

void InputGroupRuntime::remove_picks(Picks& picks, bool all_ports) {
  for (std::size_t local = 0; local < picks.size(); ++local) {
    if (!all_ports && !consumes(local)) {
      continue;
    }
    std::vector<std::size_t>& positions = picks[local];
    std::sort(positions.begin(), positions.end());
    for (auto it = positions.rbegin(); it != positions.rend(); ++it) {
      discard(local, *it);
    }
    positions.clear();
  }
}

void InputGroupRuntime::discard_picks(Picks& picks) {
  remove_picks(picks, false);
}

// ---- Bundles ----

bool InputGroupRuntime::side_eligible(const GroupPacket& candidate, const GroupPacket* reference,
                                      std::int64_t ref_time) const {
  if (reference != nullptr && config_.epoch_rule != EpochRule::Ignore &&
      !same_epoch(candidate, *reference)) {
    // Never a newer epoch; an older one only across epochs.
    if (!config_.side_inputs_cross_epoch || epoch_before(*reference, candidate)) {
      return false;
    }
  }
  return !uses_time() || candidate.time <= ref_time;
}

void InputGroupRuntime::attach_side_inputs(const GroupPacket* reference, std::int64_t ref_time,
                                           MatchBundle& out) {
  for (const std::size_t local : side_) {
    Port& port = ports_[local];
    std::size_t best = kNoIndex;
    for (std::size_t i = 0; i < port.packets.size(); ++i) {
      const GroupPacket& candidate = port.packets[i];
      if (!side_eligible(candidate, reference, ref_time)) {
        continue;
      }
      // The latest value (in time for time-based groups, else in arrival order).
      if (best == kNoIndex || !uses_time() || candidate.time >= port.packets[best].time) {
        best = i;
      }
    }
    if (best != kNoIndex) {
      GroupPacket& chosen = port.packets[best];
      if (!chosen.used) {
        chosen.used = true;
        ++delivered_;
      }
      out.inputs[port.node_port].push_back(chosen.packet);
    }
  }
}

void InputGroupRuntime::record_bundle(const MatchBundle& out, std::int64_t oldest_ingest,
                                      std::int64_t now) {
  ++bundles_;
  if (out.info.reason == MatchReason::Timeout) {
    ++timeouts_;
  }
  if (out.info.partial) {
    ++partial_;
  } else if (out.info.defaulted) {
    ++defaulted_;
  } else {
    ++complete_;
  }
  if (oldest_ingest != kForever) {
    const auto waited = static_cast<std::uint64_t>(std::max<std::int64_t>(0, now - oldest_ingest));
    total_wait_ns_ += waited;
    max_wait_ns_ = std::max(max_wait_ns_, waited);
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): reason, port, time are distinct.
void InputGroupRuntime::fill_bundle(Picks& picks, MatchReason reason, std::size_t trigger_local,
                                    std::int64_t ref_time, std::int64_t now, MatchBundle& out) {
  out.inputs.assign(node_inputs_, {});
  out.info = MatchInfo{};
  out.info.group = index_;
  out.info.group_id = id_;
  out.info.matcher = config_.matcher;
  out.info.reason = reason;
  out.info.trigger_port =
      trigger_local == kNoIndex ? NodeDescriptor::kNoPort : ports_[trigger_local].node_port;
  out.info.time_ns = ref_time == kForever ? 0 : ref_time;
  out.due_ns = kNever;
  const GroupPacket* reference = nullptr;
  for (std::size_t local = 0; local < picks.size(); ++local) {
    for (const std::size_t position : picks[local]) {
      GroupPacket& packet = ports_[local].packets[position];
      if (!packet.used) {
        packet.used = true;
        ++delivered_;
        out.due_ns = std::min(out.due_ns, packet.due_ns);
      }
      out.inputs[ports_[local].node_port].push_back(packet.packet);
      if (reference == nullptr) {
        reference = &packet;
      }
    }
  }
  fill_missing(picks, reason, out);
  attach_side_inputs(reference, ref_time, out);
  out.info.key = bundle_key(reference, out);
  record_bundle(out, oldest_ingest(picks), now);
  out.consumed = consumed_count(picks);
  discard_picks(picks);
}

void InputGroupRuntime::fill_missing(const Picks& picks, MatchReason reason, MatchBundle& out) {
  if (!evaluates_missing(reason)) {
    return;
  }
  for (const std::size_t local : missing_required(picks)) {
    if (config_.missing == MissingPolicy::UseDefault && defaults_[local] != nullptr) {
      out.inputs[ports_[local].node_port].push_back(defaults_[local]);
      out.info.defaulted = true;
    } else {
      out.info.partial = true;
    }
  }
}

Status InputGroupRuntime::fail_incomplete(const std::vector<std::size_t>& missing,
                                          MatchReason reason) const {
  std::string ports;
  for (const std::size_t local : missing) {
    ports += (ports.empty() ? "'" : ", '") + ports_[local].id + "'";
  }
  const std::string message = describe() + ": incomplete match (missing Required port(s) " + ports +
                              ") resolved by " + std::string(match_reason_name(reason)) +
                              "; missing policy FailRun";
  if (reason == MatchReason::Timeout) {
    return {StatusCode::DeadlineExceeded, message};
  }
  return failed_precondition_error(message);
}

Result<PollResult> InputGroupRuntime::resolve_incomplete(Picks& picks, MatchReason reason,
                                                         std::size_t trigger_local,
                                                         std::int64_t ref_time, std::int64_t now,
                                                         MatchBundle& out) {
  ++incomplete_;
  if (reason == MatchReason::Timeout && config_.missing != MissingPolicy::EmitPartial &&
      config_.missing != MissingPolicy::UseDefault) {
    ++timeouts_;  // bundles count their timeout in record_bundle
  }
  switch (config_.missing) {
    case MissingPolicy::Wait:
    case MissingPolicy::DropIncomplete:
      discard_picks(picks);
      return PollResult::Progress;
    case MissingPolicy::EmitPartial:
    case MissingPolicy::UseDefault:
      fill_bundle(picks, reason, trigger_local, ref_time, now, out);
      return PollResult::Bundle;
    case MissingPolicy::FailRun:
      break;
  }
  return fail_incomplete(missing_required(picks), reason);
}

bool InputGroupRuntime::poll_event(std::int64_t now, MatchBundle& out) {
  std::size_t best = kNoIndex;
  for (const std::size_t local : event_) {
    const Port& port = ports_[local];
    if (!port.packets.empty() &&
        (best == kNoIndex || port.packets.front().seq < ports_[best].packets.front().seq)) {
      best = local;
    }
  }
  if (best == kNoIndex) {
    return false;
  }
  Picks picks = empty_picks();
  picks[best].push_back(0);
  fill_bundle(picks, MatchReason::Event, best, kForever, now, out);
  return true;
}

bool InputGroupRuntime::poll_reopened(std::int64_t now, MatchBundle& out) {
  if (reopened_.empty()) {
    return false;
  }
  ReopenedWindow window = std::move(reopened_.front());
  reopened_.pop_front();
  total_packets_ -= 1;
  total_bytes_ -= window.packet.bytes;
  out.inputs.assign(node_inputs_, {});
  out.info = MatchInfo{};
  out.info.group = index_;
  out.info.group_id = id_;
  out.info.matcher = config_.matcher;
  out.info.reason = MatchReason::Late;
  out.info.trigger_port = ports_[window.local].node_port;
  out.info.time_ns = window.start_ns;
  out.info.window_start_ns = window.start_ns;
  out.info.window_end_ns = window.end_ns;
  out.info.key = window.packet.packet->header().stream_key;
  out.inputs[ports_[window.local].node_port].push_back(window.packet.packet);
  out.consumed = 1;
  out.due_ns = window.packet.due_ns;
  ++delivered_;
  record_bundle(out, window.packet.ingest_ns, now);
  return true;
}

void InputGroupRuntime::prune_side_history() {
  if (!uses_time() || side_.empty()) {
    return;
  }
  // Side values older than the newest one at or before every possible future bundle time
  // can never be attached again.
  std::int64_t low = group_watermark();
  for (const std::size_t local : normal_) {
    for (const GroupPacket& packet : ports_[local].packets) {
      low = low == kNoWatermark ? packet.time : std::min(low, packet.time);
    }
  }
  if (low == kNoWatermark) {
    return;
  }
  low = earliest_bundle_time(low);
  for (const std::size_t local : side_) {
    Port& port = ports_[local];
    std::int64_t keep_from = kNoWatermark;
    for (const GroupPacket& packet : port.packets) {
      if (packet.time <= low) {
        keep_from = std::max(keep_from, packet.time);
      }
    }
    for (std::size_t i = port.packets.size(); i-- > 0;) {
      if (port.packets[i].time < keep_from) {
        discard(local, i);
      }
    }
  }
}

Result<PollResult> InputGroupRuntime::poll(std::int64_t now, MatchBundle& out) {
  if (!changed_ && reopened_.empty() && now < next_deadline()) {
    return PollResult::Idle;  // nothing admitted, closed or timed out since the last Idle
  }
  const std::uint64_t removals = removals_;
  if (poll_reopened(now, out) || poll_event(now, out)) {
    return PollResult::Bundle;
  }
  FE_ASSIGN_OR_RETURN(PollResult result, match(now, out));
  prune_side_history();
  if (result == PollResult::Idle && removals_ != removals) {
    result = PollResult::Progress;  // room was freed: ingest again
  }
  changed_ = result != PollResult::Idle;
  return result;
}

std::int64_t InputGroupRuntime::next_deadline() const {
  return timeout_applies() ? match_deadline() : kNever;
}

void InputGroupRuntime::close() {
  changed_ = true;
  for (Port& port : ports_) {
    port.closed = true;
  }
}

void InputGroupRuntime::close_port(std::size_t local) {
  changed_ = true;
  ports_[local].closed = true;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): port, then time.
void InputGroupRuntime::advance_watermark(std::size_t local, std::int64_t watermark) {
  Port& port = ports_[local];
  port.explicit_watermark = std::max(port.explicit_watermark, watermark);
  changed_ = true;
}

#ifdef FE_HAVE_DEBUG
void InputGroupRuntime::visit_buffered(
    const std::function<bool(const std::string& port, const GroupPacket& packet)>& visit) const {
  for (const Port& port : ports_) {
    for (const GroupPacket& packet : port.packets) {
      if (!visit(port.id, packet)) {
        return;
      }
    }
  }
}
#endif

std::size_t InputGroupRuntime::clear() {
  std::size_t discarded = reopened_.size();
  reopened_.clear();
  for (Port& port : ports_) {
    // Packets already delivered (reused values, side inputs) were consumed.
    discarded += static_cast<std::size_t>(
        std::count_if(port.packets.begin(), port.packets.end(),
                      [](const GroupPacket& packet) { return !packet.used; }));
    port.packets.clear();
    port.observed_max = kNoWatermark;
    port.explicit_watermark = kNoWatermark;
    port.closed = false;
    port.blocked = false;
  }
  total_packets_ = 0;
  total_bytes_ = 0;
  changed_ = true;
  reset_matcher();
  return discarded;
}

InputGroupMetrics InputGroupRuntime::metrics() const {
  InputGroupMetrics m;
  m.group = id_;
  m.matcher = config_.matcher;
  m.candidates = candidates_;
  m.bundles = bundles_;
  m.complete = complete_;
  m.partial = partial_;
  m.defaulted = defaulted_;
  m.incomplete = incomplete_;
  m.timeouts = timeouts_;
  m.late = late_;
  m.duplicates = duplicates_;
  m.overflows = overflows_;
  m.delivered = delivered_;
  m.dropped = dropped_;
  const std::uint64_t resolved = delivered_ + dropped_;
  m.match_success_rate =
      resolved == 0 ? 0.0 : static_cast<double>(delivered_) / static_cast<double>(resolved);
  m.total_wait_ns = total_wait_ns_;
  m.max_wait_ns = max_wait_ns_;
  m.buffered_packets = total_packets_;
  m.buffered_bytes = total_bytes_;
  m.peak_packets = peak_packets_;
  m.peak_bytes = peak_bytes_;
  m.max_packets = config_.max_packets;
  m.max_bytes = config_.max_bytes;
  m.watermark_ns = group_watermark();
  return m;
}

GroupSnapshot InputGroupRuntime::snapshot(std::int64_t now) const {
  GroupSnapshot snapshot;
  snapshot.group = id_;
  snapshot.matcher = config_.matcher;
  for (const Port& port : ports_) {
    GroupSnapshot::Port state;
    for (const GroupPacket& packet : port.packets) {
      state.packets.push_back(packet.packet);
      state.used.push_back(packet.used);
      state.seq.push_back(packet.seq);
      state.age_ns.push_back(std::max<std::int64_t>(0, now - packet.ingest_ns));
    }
    state.observed_max = port.observed_max;
    state.explicit_watermark = port.explicit_watermark;
    state.closed = port.closed;
    state.blocked = port.blocked;
    snapshot.ports.push_back(std::move(state));
  }
  snapshot_matcher(snapshot);
  return snapshot;
}

Status InputGroupRuntime::check_snapshot(const GroupSnapshot& snapshot) const {
  const std::string_view order = admission_order_error(snapshot);
  if (!order.empty()) {
    return invalid_argument_error(describe() + ": snapshot admission order is " +
                                  std::string(order));
  }
  return check_matcher_state(snapshot);
}

Status InputGroupRuntime::restore(const GroupSnapshot& snapshot, std::int64_t now) {
  if (snapshot.group != id_ || snapshot.matcher != config_.matcher ||
      snapshot.ports.size() != ports_.size()) {
    return invalid_argument_error(describe() + ": snapshot of group '" + snapshot.group + "' (" +
                                  std::string(matcher_kind_name(snapshot.matcher)) +
                                  ") does not match");
  }
  // Validate every packet and the matcher state before changing anything.
  FE_RETURN_IF_ERROR(check_snapshot(snapshot));
  std::vector<std::vector<GroupPacket>> restored(ports_.size());
  for (std::size_t local = 0; local < ports_.size(); ++local) {
    const GroupSnapshot::Port& state = snapshot.ports[local];
    for (std::size_t i = 0; i < state.packets.size(); ++i) {
      GroupPacket entry;
      entry.packet = state.packets[i];
      entry.bytes = payload_bytes(*entry.packet);
      entry.used = i < state.used.size() && state.used[i];
      entry.seq = i < state.seq.size() ? state.seq[i] : i;
      entry.ingest_ns = i < state.age_ns.size() ? now - state.age_ns[i] : now;
      FE_RETURN_IF_ERROR(extract(local, entry));
      restored[local].push_back(std::move(entry));
    }
  }
  (void)clear();
  for (std::size_t local = 0; local < ports_.size(); ++local) {
    const GroupSnapshot::Port& state = snapshot.ports[local];
    Port& port = ports_[local];
    for (GroupPacket& entry : restored[local]) {
      next_seq_ = std::max(next_seq_, entry.seq + 1);  // keeps the cross-port arrival order
      push(local, std::move(entry));
    }
    port.observed_max = state.observed_max;
    port.explicit_watermark = state.explicit_watermark;
    port.closed = state.closed;
    port.blocked = state.blocked;
  }
  return restore_matcher(snapshot);
}

}  // namespace fe::detail
