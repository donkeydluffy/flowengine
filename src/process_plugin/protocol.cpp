#include "process_plugin/protocol.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/codec.h"
#include "flowengine/config.h"
#include "flowengine/copy_stats.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/crc32c.h"
#include "internal/engine_access.h"
#include "internal/packet_codec.h"
#include "platform/transport.h"
#include "process_plugin/transport_stats.h"

namespace fe::process_plugin {

using detail::ByteReader;
using detail::ByteWriter;

namespace {

// ParamValue tags.
enum class ValueTag : std::uint8_t {
  Bool = 0,
  Int = 1,
  Double = 2,
  String = 3,
  Ints = 4,
  Doubles = 5,
  Strings = 6,
  Secret = 7,
};

constexpr std::uint8_t kMaxConcurrencyModel = 6;
constexpr std::uint8_t kMaxThreadModel = 2;
constexpr std::uint8_t kMaxStateKind = 5;
constexpr std::uint8_t kMaxRecovery = 3;
constexpr std::uint8_t kMaxSourceRecovery = 2;
constexpr std::uint8_t kMaxSideEffect = 3;
constexpr std::uint8_t kMaxDeterminism = 3;
// RemoteBlob: process plugin and remote ports cannot declare GpuDevice (payloads cross as bytes).
constexpr std::uint8_t kMaxMemoryDomain = 5;
constexpr std::uint8_t kMaxTrafficClass = 3;
constexpr std::uint8_t kMaxFanIn = 1;
constexpr std::uint8_t kMaxParamType = 7;
constexpr std::uint8_t kMaxUpdateMode = 2;
constexpr std::uint8_t kMaxParamCategory = 5;
constexpr std::uint8_t kMaxOperationMode = 1;
constexpr std::uint8_t kMaxPortRole = 3;
constexpr std::uint8_t kMaxMissingPolicy = 4;
constexpr std::uint8_t kMaxDuplicatePolicy = 3;
constexpr std::uint8_t kMaxLatePolicy = 3;
constexpr std::uint8_t kMaxOverflowPolicy = 3;
constexpr std::uint8_t kMaxEpochRule = 2;
constexpr std::uint8_t kMaxWatermarkSource = 1;
constexpr std::uint8_t kMaxFieldSource = 5;
constexpr std::uint8_t kMaxMatcher = 7;
constexpr std::uint8_t kMaxMatchReason = 7;
constexpr std::uint8_t kMaxPlacement = 2;
constexpr std::uint8_t kMaxCoreClass = 2;
constexpr std::uint8_t kMaxCpuPolicy = 2;
constexpr std::uint8_t kMaxQos = 3;
constexpr std::uint8_t kMaxBoundary = 5;

template <typename E>
void put_enum(ByteWriter& out, E value) {
  out.put(static_cast<std::uint8_t>(value));
}

// Reads an enumerator in 0..max.
template <typename E>
bool get_enum(ByteReader& in, E& value, std::uint8_t max) {
  std::uint8_t raw = 0;
  if (!in.get(raw) || raw > max) {
    return false;
  }
  value = static_cast<E>(raw);
  return true;
}

void put_size(ByteWriter& out, std::size_t value) {
  out.put(static_cast<std::uint64_t>(value));
}

bool get_size(ByteReader& in, std::size_t& value) {
  std::uint64_t raw = 0;
  if (!in.get(raw) || raw > static_cast<std::uint64_t>(SIZE_MAX)) {
    return false;
  }
  value = static_cast<std::size_t>(raw);
  return true;
}

void put_optional_double(ByteWriter& out, const std::optional<double>& value) {
  put_bool(out, value.has_value());
  out.put(value.value_or(0.0));
}

bool get_optional_double(ByteReader& in, std::optional<double>& value) {
  bool has = false;
  double raw = 0.0;
  if (!get_bool(in, has) || !in.get(raw)) {
    return false;
  }
  value = has ? std::optional<double>(raw) : std::nullopt;
  return true;
}

void put_spec(ByteWriter& out, const ParamSpec& spec) {
  out.put_text(spec.id);
  out.put_text(spec.display_name);
  put_enum(out, spec.type);
  put_bool(out, spec.default_value.has_value());
  if (spec.default_value.has_value()) {
    put_value(out, *spec.default_value);
  }
  put_optional_double(out, spec.min);
  put_optional_double(out, spec.max);
  put_size(out, spec.max_items);
  out.put_text(spec.unit);
  put_strings(out, spec.enum_values);
  out.put_text(spec.help);
  put_bool(out, spec.sensitive);
  put_enum(out, spec.update_mode);
  put_enum(out, spec.category);
  put_bool(out, spec.immediate_safe);
}

bool get_spec(ByteReader& in, ParamSpec& spec) {
  bool has_default = false;
  if (!in.get_text(spec.id) || !in.get_text(spec.display_name) ||
      !get_enum(in, spec.type, kMaxParamType) || !get_bool(in, has_default)) {
    return false;
  }
  if (has_default) {
    ParamValue value;
    if (!get_value(in, value)) {
      return false;
    }
    spec.default_value = std::move(value);
  }
  return get_optional_double(in, spec.min) && get_optional_double(in, spec.max) &&
         get_size(in, spec.max_items) && in.get_text(spec.unit) &&
         get_strings(in, spec.enum_values) && in.get_text(spec.help) &&
         get_bool(in, spec.sensitive) && get_enum(in, spec.update_mode, kMaxUpdateMode) &&
         get_enum(in, spec.category, kMaxParamCategory) && get_bool(in, spec.immediate_safe);
}

void put_specs(ByteWriter& out, const std::vector<ParamSpec>& specs) {
  out.put(static_cast<std::uint32_t>(specs.size()));
  for (const ParamSpec& spec : specs) {
    put_spec(out, spec);
  }
}

bool get_specs(ByteReader& in, std::vector<ParamSpec>& specs) {
  std::uint32_t count = 0;
  if (!in.get(count)) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    ParamSpec spec;
    if (!get_spec(in, spec)) {
      return false;
    }
    specs.push_back(std::move(spec));
  }
  return true;
}

void put_port(ByteWriter& out, const PortDescriptor& port) {
  out.put_text(port.id);
  out.put_text(port.display_name);
  out.put_text(port.data_type);
  out.put(port.schema_id);
  out.put(port.schema_version);
  put_enum(out, port.memory_domain);
  put_enum(out, port.traffic_class);
  put_bool(out, port.required);
  put_enum(out, port.fan_in);
}

bool get_port(ByteReader& in, PortDescriptor& port) {
  return in.get_text(port.id) && in.get_text(port.display_name) && in.get_text(port.data_type) &&
         in.get(port.schema_id) && in.get(port.schema_version) &&
         get_enum(in, port.memory_domain, kMaxMemoryDomain) &&
         get_enum(in, port.traffic_class, kMaxTrafficClass) && get_bool(in, port.required) &&
         get_enum(in, port.fan_in, kMaxFanIn);
}

void put_field(ByteWriter& out, const PacketField& field) {
  put_enum(out, field.source);
  out.put_text(field.key);
}

bool get_field(ByteReader& in, PacketField& field) {
  return get_enum(in, field.source, kMaxFieldSource) && in.get_text(field.key);
}

void put_group(ByteWriter& out, const InputGroupDescriptor& group) {
  out.put_text(group.id);
  put_strings(out, group.ports);
  out.put(static_cast<std::uint32_t>(group.matchers.size()));
  for (const MatcherKind kind : group.matchers) {
    put_enum(out, kind);
  }
  const InputGroupConfig& c = group.defaults;
  put_enum(out, c.matcher);
  out.put(static_cast<std::uint32_t>(c.roles.size()));
  for (const PortRoleBinding& role : c.roles) {
    out.put_text(role.port);
    put_enum(out, role.role);
  }
  out.put(static_cast<std::uint32_t>(c.key_fields.size()));
  for (const PacketField& field : c.key_fields) {
    put_field(out, field);
  }
  put_field(out, c.timestamp_field);
  out.put_text(c.primary_port);
  out.put(c.tolerance_ns);
  out.put(c.timeout_ns);
  out.put(c.max_out_of_order_ns);
  put_enum(out, c.missing);
  put_enum(out, c.duplicate);
  put_enum(out, c.late);
  put_enum(out, c.overflow);
  put_enum(out, c.epoch_rule);
  put_enum(out, c.watermark);
  put_size(out, c.max_packets);
  put_size(out, c.max_bytes);
  put_bool(out, c.allow_reuse);
  put_size(out, group.limits.max_packets);
  put_size(out, group.limits.max_bytes);
}

bool get_group(ByteReader& in, InputGroupDescriptor& group) {
  std::uint32_t matchers = 0;
  if (!in.get_text(group.id) || !get_strings(in, group.ports) || !in.get(matchers)) {
    return false;
  }
  // Custom matchers are not available to plugins (ABI version 1).
  for (std::uint32_t i = 0; i < matchers; ++i) {
    MatcherKind kind = MatcherKind::ZipByOrder;
    if (!get_enum(in, kind, kMaxMatcher)) {
      return false;
    }
    group.matchers.push_back(kind);
  }
  InputGroupConfig& c = group.defaults;
  std::uint32_t roles = 0;
  if (!get_enum(in, c.matcher, kMaxMatcher) || !in.get(roles)) {
    return false;
  }
  for (std::uint32_t i = 0; i < roles; ++i) {
    PortRoleBinding role;
    if (!in.get_text(role.port) || !get_enum(in, role.role, kMaxPortRole)) {
      return false;
    }
    c.roles.push_back(std::move(role));
  }
  std::uint32_t fields = 0;
  if (!in.get(fields)) {
    return false;
  }
  for (std::uint32_t i = 0; i < fields; ++i) {
    PacketField field;
    if (!get_field(in, field)) {
      return false;
    }
    c.key_fields.push_back(std::move(field));
  }
  return get_field(in, c.timestamp_field) && in.get_text(c.primary_port) &&
         in.get(c.tolerance_ns) && in.get(c.timeout_ns) && in.get(c.max_out_of_order_ns) &&
         get_enum(in, c.missing, kMaxMissingPolicy) &&
         get_enum(in, c.duplicate, kMaxDuplicatePolicy) && get_enum(in, c.late, kMaxLatePolicy) &&
         get_enum(in, c.overflow, kMaxOverflowPolicy) &&
         get_enum(in, c.epoch_rule, kMaxEpochRule) &&
         get_enum(in, c.watermark, kMaxWatermarkSource) && get_size(in, c.max_packets) &&
         get_size(in, c.max_bytes) && get_bool(in, c.allow_reuse) &&
         get_size(in, group.limits.max_packets) && get_size(in, group.limits.max_bytes);
}

void put_selector(ByteWriter& out, const CpuSelector& s) {
  put_u32s(out, s.logical_cpus);
  out.put(s.physical_cores);
  put_enum(out, s.core_class);
  out.put(s.numa_node);
  put_bool(out, s.avoid_smt_siblings);
  put_bool(out, s.prefer_same_llc);
  put_u32s(out, s.include);
  put_u32s(out, s.exclude);
}

bool get_selector(ByteReader& in, CpuSelector& s) {
  return get_u32s(in, s.logical_cpus) && in.get(s.physical_cores) &&
         get_enum(in, s.core_class, kMaxCoreClass) && in.get(s.numa_node) &&
         get_bool(in, s.avoid_smt_siblings) && get_bool(in, s.prefer_same_llc) &&
         get_u32s(in, s.include) && get_u32s(in, s.exclude);
}

// A transport kind (u8). A kind this build does not know reads as Unknown: the field is
// informational, and a newer peer may name a transport added after this version.
bool get_transport_kind(ByteReader& in, platform::TransportKind& kind) {
  std::uint8_t raw = 0;
  if (!in.get(raw)) {
    return false;
  }
  kind = raw <= platform::kMaxTransportKind ? static_cast<platform::TransportKind>(raw)
                                            : platform::TransportKind::Unknown;
  return true;
}

// A connection's role (u8). Unlike the transport kind it decides what the host does with the
// connection: an unknown role is malformed.
bool get_channel_role(ByteReader& in, ChannelRole& role) {
  std::uint8_t raw = 0;
  if (!in.get(raw) || raw > static_cast<std::uint8_t>(ChannelRole::Data)) {
    return false;
  }
  role = static_cast<ChannelRole>(raw);
  return true;
}

Status corrupt(const std::string& what) {
  return {StatusCode::DataLoss, "plugin host protocol violation: " + what};
}

// The header of a payload chunk (version 6; layout at the top of protocol.h).
using ChunkHeader = std::array<std::uint8_t, kChunkHeaderSize>;
constexpr std::size_t kChunkCrcOffset = kChunkHeaderSize - sizeof(std::uint32_t);

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the payload's number, then the chunk's.
ChunkHeader chunk_header(std::uint64_t sequence, std::uint32_t index, const std::byte* data,
                         std::size_t size) {
  ChunkHeader header{};
  const auto length = static_cast<std::uint32_t>(size);
  std::memcpy(header.data(), &sequence, sizeof(sequence));
  std::memcpy(header.data() + 8, &index, sizeof(index));
  std::memcpy(header.data() + 12, &length, sizeof(length));
  const std::uint32_t crc =
      detail::crc32c(data, size, detail::crc32c(header.data(), kChunkCrcOffset));
  std::memcpy(header.data() + kChunkCrcOffset, &crc, sizeof(crc));
  return header;
}

// The shared memory messages (C13), which the channel serves itself.
bool shared_memory_message(MessageType type) noexcept {
  return type == MessageType::ShmAttach || type == MessageType::ShmDetach ||
         type == MessageType::ShmAttached || type == MessageType::ShmRelease;
}

void put_location(ByteWriter& out, const PayloadLocation& location) {
  put_enum(out, location.place);
  out.put(location.segment);
  out.put(location.block);
  out.put(location.offset);
}

bool get_location(ByteReader& in, PayloadLocation& location) {
  return get_enum(in, location.place, kMaxPayloadPlace) && in.get(location.segment) &&
         in.get(location.block) && in.get(location.offset);
}

}  // namespace

bool known_message_type(std::uint16_t type) noexcept {
  return (type >= static_cast<std::uint16_t>(MessageType::Hello) &&
          type <= static_cast<std::uint16_t>(MessageType::ArtifactData)) ||
         (type >= static_cast<std::uint16_t>(MessageType::HelloReply) &&
          type <= static_cast<std::uint16_t>(MessageType::ArtifactClose));
}

const char* message_type_name(MessageType type) noexcept {
  switch (type) {
    case MessageType::Hello:
      return "Hello";
    case MessageType::Request:
      return "Request";
    case MessageType::EmitAck:
      return "EmitAck";
    case MessageType::Cancel:
      return "Cancel";
    case MessageType::Ping:
      return "Ping";
    case MessageType::Shutdown:
      return "Shutdown";
    case MessageType::ShmAttach:
      return "ShmAttach";
    case MessageType::ShmDetach:
      return "ShmDetach";
    case MessageType::ArtifactOpened:
      return "ArtifactOpened";
    case MessageType::ArtifactData:
      return "ArtifactData";
    case MessageType::HelloReply:
      return "HelloReply";
    case MessageType::Reply:
      return "Reply";
    case MessageType::Emit:
      return "Emit";
    case MessageType::Log:
      return "Log";
    case MessageType::SourceDone:
      return "SourceDone";
    case MessageType::Position:
      return "Position";
    case MessageType::Pong:
      return "Pong";
    case MessageType::ShmRelease:
      return "ShmRelease";
    case MessageType::ArtifactOpen:
      return "ArtifactOpen";
    case MessageType::ArtifactRead:
      return "ArtifactRead";
    case MessageType::ArtifactClose:
      return "ArtifactClose";
    case MessageType::ShmAttached:
      return "ShmAttached";
  }
  return "unknown";
}

const char* call_kind_name(CallKind kind) noexcept {
  switch (kind) {
    case CallKind::Create:
      return "create";
    case CallKind::Destroy:
      return "destroy";
    case CallKind::Configure:
      return "configure";
    case CallKind::Prepare:
      return "prepare";
    case CallKind::InitializeState:
      return "initialize_state";
    case CallKind::Warmup:
      return "warmup";
    case CallKind::Start:
      return "start";
    case CallKind::Process:
      return "process";
    case CallKind::Flush:
      return "flush";
    case CallKind::Snapshot:
      return "snapshot";
    case CallKind::PrepareFreeze:
      return "prepare_freeze";
    case CallKind::AbortFreeze:
      return "abort_freeze";
    case CallKind::PrepareUpdate:
      return "prepare_update";
    case CallKind::AbortUpdate:
      return "abort_update";
    case CallKind::ApplyUpdate:
      return "apply_update";
    case CallKind::Invoke:
      return "invoke";
    case CallKind::Stop:
      return "stop";
    case CallKind::ValidateParams:
      return "validate_params";
  }
  return "unknown";
}

Status check_limits(const Outgoing& message, const FrameLimits& limits) {
  std::uint64_t payload = 0;
  for (const BufferView& view : message.payloads) {
    payload += view.length();
  }
  const std::size_t head =
      (message.payloads.size() * sizeof(std::uint64_t)) + message.head.bytes().size();
  if (head > limits.max_head || payload > limits.max_payload ||
      message.payloads.size() > kMaxPayloadsPerFrame) {
    return {StatusCode::ResourceExhausted,
            std::string(message_type_name(message.type)) + " of " + std::to_string(head) +
                " head and " + std::to_string(payload) + " payload bytes (" +
                std::to_string(message.payloads.size()) +
                " payloads) exceeds the process plugin message limit of " +
                std::to_string(limits.max_head) + " bytes"};
  }
  return {};
}

namespace {

// The frame header, payload length table and (with `places`) location table of `message`.
ByteWriter frame_header(const Outgoing& message, const std::vector<PayloadLocation>& places) {
  ByteWriter frame;
  std::uint64_t payload_size = 0;
  for (const BufferView& view : message.payloads) {
    payload_size += view.length();
  }
  const bool located = !places.empty();
  frame.put(kFrameMagic);
  frame.put(static_cast<std::uint16_t>(message.type));
  frame.put(located ? kFrameShared : std::uint16_t{0});
  frame.put(message.call);
  const std::size_t head_size = (message.payloads.size() * sizeof(std::uint64_t)) +
                                (located ? message.payloads.size() * kLocationSize : 0) +
                                message.head.bytes().size();
  frame.put(static_cast<std::uint32_t>(head_size));
  frame.put(static_cast<std::uint32_t>(message.payloads.size()));
  frame.put(payload_size);
  for (const BufferView& view : message.payloads) {
    frame.put(static_cast<std::uint64_t>(view.length()));
  }
  for (const PayloadLocation& location : places) {
    put_location(frame, location);
  }
  return frame;
}

// The payload length and location tables at the start of a frame's head, read from `table`:
// DataLoss unless the lengths add up to `payload_bytes`.
Status read_tables(ByteReader& table, std::uint64_t payload_bytes,
                   std::vector<std::uint64_t>& lengths, std::vector<PayloadLocation>& places) {
  std::uint64_t total = 0;
  for (std::uint64_t& length : lengths) {
    table.get(length);
    if (length > payload_bytes - total) {
      return corrupt("payload lengths exceed the frame's payload size");
    }
    total += length;
  }
  if (total != payload_bytes) {
    return corrupt("payload lengths do not add up to the frame's payload size");
  }
  for (PayloadLocation& place : places) {
    if (!get_location(table, place)) {
      return corrupt("malformed payload location");
    }
  }
  return {};
}

}  // namespace

// ---- Channel ----

Channel::Channel(std::unique_ptr<platform::Transport> transport, std::size_t chunk_bytes,
                 CopyStats* stats, TransportCounters* counters) noexcept
    : transport_(std::move(transport)),
      chunk_bytes_(std::max<std::size_t>(chunk_bytes, 4096)),
      stats_(stats),
      counters_(counters) {}

Channel::~Channel() {
  if (shared_ != nullptr) {
    shared_->close();
  }
}

void Channel::share(std::shared_ptr<SharedPayloads> link) {
  shared_ = std::move(link);
  if (shared_ != nullptr) {
    shared_->start(*this);
  }
}

void Channel::peer_lost(std::int64_t timeout_ns) noexcept {
  if (shared_ != nullptr) {
    shared_->peer_lost(timeout_ns);
  }
}

void Channel::set_chunk_bytes(std::size_t bytes) noexcept {
  const std::scoped_lock lock(send_mutex_);
  chunk_bytes_ = std::max<std::size_t>(bytes, 4096);
}

Status Channel::send(const Outgoing& message) {
  const std::scoped_lock lock(send_mutex_);
  return write_locked(message);
}

bool Channel::try_send(const Outgoing& message, Status& status) {
  const std::unique_lock lock(send_mutex_, std::try_to_lock);
  if (!lock.owns_lock()) {
    return false;
  }
  status = write_locked(message);
  return true;
}

Status Channel::put(const void* data, std::size_t size) {
  FE_RETURN_IF_ERROR(transport_->write_all(data, size));
  if (counters_ != nullptr) {
    counters_->add_sent(size);
  }
  return {};
}

Status Channel::get(void* data, std::size_t size) {
  FE_RETURN_IF_ERROR(transport_->read_exact(data, size));
  if (counters_ != nullptr) {
    counters_->add_received(size);
  }
  return {};
}

Status Channel::write_locked(const Outgoing& message) {
  writing_since_.store(detail::monotonic_ns());
  std::vector<PayloadLocation> places;
  Status written;
  if (shared_ != nullptr) {
    std::vector<Outgoing> before;
    shared_->plan(message, places, before);
    for (const Outgoing& first : before) {
      written = write_frame(first, {});
      if (!written.ok()) {
        break;
      }
    }
  }
  if (written.ok()) {
    written = write_frame(message, places);
  }
  writing_since_.store(0);
  return written;
}

Status Channel::write_frame(const Outgoing& message, const std::vector<PayloadLocation>& places) {
  const ByteWriter frame = [&] {
    const ScopedTransportTimer timer(counters_, ScopedTransportTimer::Kind::Serialize);
    return frame_header(message, places);
  }();
  FE_RETURN_IF_ERROR(put(frame.bytes().data(), frame.bytes().size()));
  FE_RETURN_IF_ERROR(put(message.head.bytes().data(), message.head.bytes().size()));
  for (std::size_t index = 0; index < message.payloads.size(); ++index) {
    if (places.empty() || places[index].place == PayloadPlace::Inline) {
      FE_RETURN_IF_ERROR(write_payload(message.payloads[index]));
    }
  }
  if (counters_ != nullptr) {
    counters_->frame_sent();
  }
  return {};
}

Status Channel::write_payload(const BufferView& view) {
  if (!host_accessible(view.memory_domain())) {
    return failed_precondition_error(
        "a " + std::string(memory_domain_name(view.memory_domain())) +
        " payload cannot cross a process or remote boundary; transfer it to HostHeap first");
  }
  const bool checked = checksums_.load();
  const std::uint64_t sequence = checked ? write_sequence_++ : 0;
  std::uint32_t index = 0;
  const std::byte* data = view.data();
  std::size_t left = view.length();
  while (left > 0) {
    // A chunk length is a u32 on the wire.
    const auto n = std::min<std::size_t>({left, chunk_bytes_, 0xFFFFFFFFU});
    if (checked) {
      ChunkHeader header{};
      {
        // The CRC32C is the cost of a chunk header.
        const ScopedTransportTimer timer(counters_, ScopedTransportTimer::Kind::Serialize);
        header = chunk_header(sequence, index++, data, n);
      }
      FE_RETURN_IF_ERROR(put(header.data(), header.size()));
    }
    FE_RETURN_IF_ERROR(put(data, n));
    data += n;
    left -= n;
  }
  if (stats_ != nullptr && view.length() > 0) {
    stats_->record(CopyReason::Ipc, view.length());
  }
  return {};
}

Result<Incoming> Channel::receive(const FrameLimits& limits, const BufferPool& pool) {
  for (;;) {
    FE_ASSIGN_OR_RETURN(Incoming message, receive_frame(limits, pool));
    if (!shared_memory_message(message.type)) {
      return message;
    }
    if (shared_ == nullptr) {
      return corrupt(std::string(message_type_name(message.type)) +
                     " without negotiated shared memory");
    }
    FE_RETURN_IF_ERROR(shared_->control(*this, message));
  }
}

Result<Incoming> Channel::receive_frame(const FrameLimits& limits, const BufferPool& pool) {
  std::array<std::uint8_t, kFrameHeaderSize> raw{};
  FE_RETURN_IF_ERROR(get(raw.data(), raw.size()));
  // From here to the end of the header checks: deserialization.
  ScopedTransportTimer timer(counters_, ScopedTransportTimer::Kind::Deserialize);
  ByteReader header(raw.data(), raw.size());
  std::uint32_t magic = 0;
  std::uint16_t type = 0;
  std::uint16_t reserved = 0;
  std::uint32_t head_size = 0;
  std::uint32_t payload_count = 0;
  Incoming message;
  header.get(magic);
  header.get(type);
  header.get(reserved);
  header.get(message.call);
  header.get(head_size);
  header.get(payload_count);
  header.get(message.payload_bytes);
  // Checked before anything is allocated for the frame.
  if (magic != kFrameMagic) {
    return corrupt("bad frame magic");
  }
  if (!known_message_type(type)) {
    return corrupt("unknown message type " + std::to_string(type));
  }
  message.type = static_cast<MessageType>(type);
  const std::string name = message_type_name(message.type);
  const bool located = (reserved & kFrameShared) != 0;
  if (located && shared_ == nullptr) {
    return corrupt(name + " with shared payloads without negotiated shared memory");
  }
  // The location table comes on top of the head the limit is about.
  const std::size_t locations = located ? std::size_t{payload_count} * kLocationSize : 0;
  if (head_size > limits.max_head + locations) {
    return corrupt(name + " head of " + std::to_string(head_size) + " bytes exceeds the limit of " +
                   std::to_string(limits.max_head));
  }
  if (payload_count > kMaxPayloadsPerFrame ||
      (static_cast<std::uint64_t>(payload_count) * sizeof(std::uint64_t)) + locations > head_size) {
    return corrupt("bad payload count " + std::to_string(payload_count));
  }
  if (message.payload_bytes > limits.max_payload) {
    return corrupt(name + " payload of " + std::to_string(message.payload_bytes) +
                   " bytes exceeds the limit of " + std::to_string(limits.max_payload));
  }
  timer.stop();
  message.head.resize(head_size);
  FE_RETURN_IF_ERROR(get(message.head.data(), message.head.size()));
  ByteReader table(message.head.data(), message.head.size());
  std::vector<std::uint64_t> lengths(payload_count);
  std::vector<PayloadLocation> places(located ? payload_count : 0);
  {
    const ScopedTransportTimer tables_timer(counters_, ScopedTransportTimer::Kind::Deserialize);
    FE_RETURN_IF_ERROR(read_tables(table, message.payload_bytes, lengths, places));
  }
  message.fields = table.offset();
  message.locations = locations;
  if (shared_memory_message(message.type) && payload_count != 0) {
    return corrupt(name + " with payloads");
  }
  FE_RETURN_IF_ERROR(read_payloads(message, lengths, places, pool));
  if (counters_ != nullptr) {
    counters_->frame_received();
  }
  return message;
}

Status Channel::read_payloads(Incoming& message, const std::vector<std::uint64_t>& lengths,
                              const std::vector<PayloadLocation>& places, const BufferPool& pool) {
  message.payloads.reserve(lengths.size());
  for (std::size_t index = 0; index < lengths.size(); ++index) {
    const std::uint64_t length = lengths[index];
    if (!places.empty() && places[index].place != PayloadPlace::Inline) {
      BufferHandle buffer;
      BufferView window;
      FE_RETURN_IF_ERROR(shared_->resolve(places[index], length, pool, buffer, window));
      message.payloads.push_back(std::move(buffer));
      message.windows.push_back(std::move(window));
      continue;
    }
    const auto size = static_cast<std::size_t>(length);
    FE_ASSIGN_OR_RETURN(BufferHandle buffer, checksums_.load() ? read_checked_payload(size, pool)
                                                               : read_payload(size, pool));
    message.payloads.push_back(std::move(buffer));
    if (!places.empty()) {
      message.windows.emplace_back(message.payloads.back());
    }
  }
  return {};
}

Result<BufferHandle> Channel::read_payload(std::size_t size, const BufferPool& pool) {
  FE_ASSIGN_OR_RETURN(WritableLease lease, pool.acquire(size));
  std::size_t done = 0;
  while (done < size) {
    const std::size_t n = std::min(size - done, chunk_bytes_);
    FE_RETURN_IF_ERROR(get(lease.data() + done, n));
    done += n;
  }
  if (size > 0) {
    // Copies into a pool are counted in that pool's CopyStats (flowengine/copy_stats.h).
    pool.copy_stats().record(CopyReason::Ipc, size);
  }
  return std::move(lease).publish();
}

// A chunk header is checked field by field before the chunk's bytes are used: the payload is
// the one the receiver expects next, the chunk the one after the previous, and the bytes fit
// the payload; the checksum covers the header and the bytes.
Result<BufferHandle> Channel::read_checked_payload(std::size_t size, const BufferPool& pool) {
  const std::uint64_t sequence = read_sequence_++;
  FE_ASSIGN_OR_RETURN(WritableLease lease, pool.acquire(size));
  std::size_t done = 0;
  std::uint32_t index = 0;
  while (done < size) {
    ChunkHeader raw{};
    FE_RETURN_IF_ERROR(get(raw.data(), raw.size()));
    ScopedTransportTimer timer(counters_, ScopedTransportTimer::Kind::Deserialize);
    ByteReader header(raw.data(), raw.size());
    std::uint64_t got_sequence = 0;
    std::uint32_t got_index = 0;
    std::uint32_t length = 0;
    std::uint32_t crc = 0;
    header.get(got_sequence);
    header.get(got_index);
    header.get(length);
    header.get(crc);
    if (got_sequence != sequence) {
      return corrupt("payload chunk of sequence " + std::to_string(got_sequence) +
                     " where payload " + std::to_string(sequence) + " was expected");
    }
    if (got_index != index) {
      return corrupt("chunk " + std::to_string(got_index) + " of payload " +
                     std::to_string(sequence) + " where chunk " + std::to_string(index) +
                     " was expected");
    }
    if (length == 0 || length > size - done) {
      return corrupt("chunk " + std::to_string(index) + " of payload " + std::to_string(sequence) +
                     " of " + std::to_string(length) + " bytes with " +
                     std::to_string(size - done) + " bytes to go");
    }
    timer.stop();
    FE_RETURN_IF_ERROR(get(lease.data() + done, length));
    timer.restart();
    const std::uint32_t expected =
        detail::crc32c(lease.data() + done, length, detail::crc32c(raw.data(), kChunkCrcOffset));
    if (crc != expected) {
      return corrupt("chunk " + std::to_string(index) + " of payload " + std::to_string(sequence) +
                     " fails its checksum");
    }
    done += length;
    ++index;
  }
  if (size > 0) {
    pool.copy_stats().record(CopyReason::Ipc, size);
  }
  return std::move(lease).publish();
}

void Channel::shutdown() noexcept {
  transport_->shutdown();
  if (shared_ != nullptr) {
    shared_->close();
  }
}

// ---- Fields ----

void put_bool(ByteWriter& out, bool value) {
  out.put(static_cast<std::uint8_t>(value ? 1 : 0));
}

bool get_bool(ByteReader& in, bool& value) {
  std::uint8_t raw = 0;
  if (!in.get(raw) || raw > 1) {
    return false;
  }
  value = raw != 0;
  return true;
}

void put_status(ByteWriter& out, const Status& status) {
  out.put(static_cast<std::uint32_t>(status.code()));
  out.put_text(std::string(status.message()));
}

bool get_status(ByteReader& in, Status& status) {
  std::uint32_t code = 0;
  std::string message;
  if (!in.get(code) || !in.get_text(message)) {
    return false;
  }
  if (code > static_cast<std::uint32_t>(StatusCode::RequiresNewGraphRevision)) {
    code = static_cast<std::uint32_t>(StatusCode::Internal);
  }
  status = code == 0 ? Status() : Status(static_cast<StatusCode>(code), std::move(message));
  return true;
}

void put_strings(ByteWriter& out, const std::vector<std::string>& items) {
  out.put(static_cast<std::uint32_t>(items.size()));
  for (const std::string& item : items) {
    out.put_text(item);
  }
}

bool get_strings(ByteReader& in, std::vector<std::string>& items) {
  std::uint32_t count = 0;
  if (!in.get(count)) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    std::string item;
    if (!in.get_text(item)) {
      return false;
    }
    items.push_back(std::move(item));
  }
  return true;
}

void put_u32s(ByteWriter& out, const std::vector<std::uint32_t>& items) {
  out.put(static_cast<std::uint32_t>(items.size()));
  for (const std::uint32_t item : items) {
    out.put(item);
  }
}

bool get_u32s(ByteReader& in, std::vector<std::uint32_t>& items) {
  std::uint32_t count = 0;
  if (!in.get(count) || count > in.remaining() / sizeof(std::uint32_t)) {
    return false;
  }
  items.resize(count);
  for (std::uint32_t& item : items) {
    in.get(item);
  }
  return true;
}

void put_value(ByteWriter& out, const ParamValue& value) {
  if (const auto* b = std::get_if<bool>(&value)) {
    out.put(ValueTag::Bool);
    put_bool(out, *b);
  } else if (const auto* i = std::get_if<std::int64_t>(&value)) {
    out.put(ValueTag::Int);
    out.put(*i);
  } else if (const auto* d = std::get_if<double>(&value)) {
    out.put(ValueTag::Double);
    out.put(*d);
  } else if (const auto* s = std::get_if<std::string>(&value)) {
    out.put(ValueTag::String);
    out.put_text(*s);
  } else if (const auto* is = std::get_if<std::vector<std::int64_t>>(&value)) {
    out.put(ValueTag::Ints);
    out.put(static_cast<std::uint32_t>(is->size()));
    for (const std::int64_t item : *is) {
      out.put(item);
    }
  } else if (const auto* ds = std::get_if<std::vector<double>>(&value)) {
    out.put(ValueTag::Doubles);
    out.put(static_cast<std::uint32_t>(ds->size()));
    for (const double item : *ds) {
      out.put(item);
    }
  } else if (const auto* ss = std::get_if<std::vector<std::string>>(&value)) {
    out.put(ValueTag::Strings);
    put_strings(out, *ss);
  } else {
    out.put(ValueTag::Secret);
    out.put_text(std::get<SecretRef>(value).name);
  }
}

bool get_value(ByteReader& in, ParamValue& value) {
  ValueTag tag = ValueTag::Bool;
  if (!in.get(tag)) {
    return false;
  }
  switch (tag) {
    case ValueTag::Bool: {
      bool b = false;
      if (!get_bool(in, b)) {
        return false;
      }
      value = b;
      return true;
    }
    case ValueTag::Int: {
      std::int64_t i = 0;
      if (!in.get(i)) {
        return false;
      }
      value = i;
      return true;
    }
    case ValueTag::Double: {
      double d = 0.0;
      if (!in.get(d)) {
        return false;
      }
      value = d;
      return true;
    }
    case ValueTag::String: {
      std::string s;
      if (!in.get_text(s)) {
        return false;
      }
      value = std::move(s);
      return true;
    }
    case ValueTag::Ints: {
      std::uint32_t count = 0;
      if (!in.get(count) || count > in.remaining() / sizeof(std::int64_t)) {
        return false;
      }
      std::vector<std::int64_t> items(count);
      for (std::int64_t& item : items) {
        in.get(item);
      }
      value = std::move(items);
      return true;
    }
    case ValueTag::Doubles: {
      std::uint32_t count = 0;
      if (!in.get(count) || count > in.remaining() / sizeof(double)) {
        return false;
      }
      std::vector<double> items(count);
      for (double& item : items) {
        in.get(item);
      }
      value = std::move(items);
      return true;
    }
    case ValueTag::Strings: {
      std::vector<std::string> items;
      if (!get_strings(in, items)) {
        return false;
      }
      value = std::move(items);
      return true;
    }
    case ValueTag::Secret: {
      SecretRef ref;
      if (!in.get_text(ref.name)) {
        return false;
      }
      value = std::move(ref);
      return true;
    }
  }
  return false;
}

void put_params(ByteWriter& out, const ParamSet& params) {
  out.put(static_cast<std::uint32_t>(params.entries().size()));
  for (const auto& [id, value] : params.entries()) {
    out.put_text(id);
    put_value(out, value);
  }
}

bool get_params(ByteReader& in, ParamSet& params) {
  std::uint32_t count = 0;
  if (!in.get(count)) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    std::string id;
    ParamValue value;
    if (!in.get_text(id) || !get_value(in, value)) {
      return false;
    }
    params.set(std::move(id), std::move(value));
  }
  return true;
}

void put_metadata(ByteWriter& out, const Metadata& metadata) {
  detail::write_metadata(out, metadata);
}

bool get_metadata(ByteReader& in, Metadata& metadata) {
  return detail::read_metadata(in, metadata);
}

void put_descriptor(ByteWriter& out, const NodeDescriptor& d, bool has_validator) {
  out.put_text(d.type_id);
  out.put_text(d.display_name);
  out.put(d.version.major);
  out.put(d.version.minor);
  out.put(d.version.patch);
  out.put_text(d.implementation_version);
  out.put(static_cast<std::uint32_t>(d.inputs.size()));
  for (const PortDescriptor& port : d.inputs) {
    put_port(out, port);
  }
  out.put(static_cast<std::uint32_t>(d.outputs.size()));
  for (const PortDescriptor& port : d.outputs) {
    put_port(out, port);
  }
  put_enum(out, d.concurrency.model);
  out.put(d.concurrency.limit);
  put_enum(out, d.thread_model);
  put_enum(out, d.state);
  put_bool(out, d.may_block);
  out.put(static_cast<std::uint32_t>(d.input_groups.size()));
  for (const InputGroupDescriptor& group : d.input_groups) {
    put_group(out, group);
  }
  put_enum(out, d.source_recovery);
  put_bool(out, d.repeatable);
  put_specs(out, d.params);
  put_bool(out, has_validator);
  out.put(static_cast<std::uint32_t>(d.operations.size()));
  for (const OperationDescriptor& op : d.operations) {
    out.put_text(op.id);
    out.put_text(op.display_name);
    out.put_text(op.help);
    put_specs(out, op.params);
    out.put_text(op.permission);
    put_bool(out, op.idempotent);
    put_enum(out, op.mode);
    out.put_text(op.result_type);
  }
  out.put(d.state_schema_version);
  put_enum(out, d.recovery);
  put_enum(out, d.side_effect);
}

void put_determinism(ByteWriter& out, const NodeDescriptor& d) {
  put_enum(out, d.determinism);
  out.put(d.tolerance.abs);
  out.put(d.tolerance.rel);
}

bool get_determinism(ByteReader& in, NodeDescriptor& d) {
  return get_enum(in, d.determinism, kMaxDeterminism) && in.get(d.tolerance.abs) &&
         in.get(d.tolerance.rel);
}

bool get_descriptor(ByteReader& in, NodeDescriptor& d, bool& has_validator) {
  std::uint32_t count = 0;
  if (!in.get_text(d.type_id) || !in.get_text(d.display_name) || !in.get(d.version.major) ||
      !in.get(d.version.minor) || !in.get(d.version.patch) ||
      !in.get_text(d.implementation_version) || !in.get(count)) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    PortDescriptor port;
    if (!get_port(in, port)) {
      return false;
    }
    d.inputs.push_back(std::move(port));
  }
  if (!in.get(count)) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    PortDescriptor port;
    if (!get_port(in, port)) {
      return false;
    }
    d.outputs.push_back(std::move(port));
  }
  if (!get_enum(in, d.concurrency.model, kMaxConcurrencyModel) || !in.get(d.concurrency.limit) ||
      !get_enum(in, d.thread_model, kMaxThreadModel) || !get_enum(in, d.state, kMaxStateKind) ||
      !get_bool(in, d.may_block) || !in.get(count)) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    InputGroupDescriptor group;
    if (!get_group(in, group)) {
      return false;
    }
    d.input_groups.push_back(std::move(group));
  }
  if (!get_enum(in, d.source_recovery, kMaxSourceRecovery) || !get_bool(in, d.repeatable) ||
      !get_specs(in, d.params) || !get_bool(in, has_validator) || !in.get(count)) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    OperationDescriptor op;
    if (!in.get_text(op.id) || !in.get_text(op.display_name) || !in.get_text(op.help) ||
        !get_specs(in, op.params) || !in.get_text(op.permission) || !get_bool(in, op.idempotent) ||
        !get_enum(in, op.mode, kMaxOperationMode) || !in.get_text(op.result_type)) {
      return false;
    }
    d.operations.push_back(std::move(op));
  }
  return in.get(d.state_schema_version) && get_enum(in, d.recovery, kMaxRecovery) &&
         get_enum(in, d.side_effect, kMaxSideEffect);
}

void put_match(ByteWriter& out, const MatchInfo& match) {
  put_size(out, match.group);
  out.put_text(std::string(match.group_id));
  put_enum(out, match.matcher);
  put_enum(out, match.reason);
  put_size(out, match.trigger_port);
  put_bool(out, match.partial);
  put_bool(out, match.defaulted);
  out.put(match.key);
  out.put(match.time_ns);
  out.put(match.window_start_ns);
  out.put(match.window_end_ns);
  out.put(match.barrier_id);
}

bool get_match(ByteReader& in, MatchInfo& match, std::string& group_id) {
  if (!get_size(in, match.group) || !in.get_text(group_id) ||
      !get_enum(in, match.matcher, kMaxMatcher + 1) ||
      !get_enum(in, match.reason, kMaxMatchReason) || !get_size(in, match.trigger_port) ||
      !get_bool(in, match.partial) || !get_bool(in, match.defaulted) || !in.get(match.key) ||
      !in.get(match.time_ns) || !in.get(match.window_start_ns) || !in.get(match.window_end_ns) ||
      !in.get(match.barrier_id)) {
    return false;
  }
  match.group_id = group_id;
  return true;
}

void put_update(ByteWriter& out, const ConfigUpdate& update) {
  out.put(update.epoch);
  put_enum(out, update.mode);
  put_enum(out, update.boundary);
  put_params(out, update.values);
  put_strings(out, update.changed);
}

bool get_update(ByteReader& in, ConfigUpdate& update) {
  return in.get(update.epoch) && get_enum(in, update.mode, kMaxUpdateMode) &&
         get_enum(in, update.boundary, kMaxBoundary) && get_params(in, update.values) &&
         get_strings(in, update.changed);
}

void put_records(ByteWriter& out, const StateRecords& records) {
  out.put(static_cast<std::uint32_t>(records.size()));
  for (const StateRecord& record : records) {
    out.put(record.stream_key);
    out.put_text(record.name);
    out.put_blob(record.data);
  }
}

bool get_records(ByteReader& in, StateRecords& records) {
  std::uint32_t count = 0;
  if (!in.get(count)) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    StateRecord record;
    if (!in.get(record.stream_key) || !in.get_text(record.name) || !in.get_blob(record.data)) {
      return false;
    }
    records.push_back(std::move(record));
  }
  return true;
}

void put_cpu_metrics(ByteWriter& out, const CpuMetrics& cpu) {
  put_bool(out, cpu.supported);
  out.put(cpu.degradations);
  out.put(cpu.affinity_failures);
  put_enum(out, cpu.effective_placement);
  put_u32s(out, cpu.requested);
  put_u32s(out, cpu.resolved);
  put_u32s(out, cpu.effective);
  put_enum(out, cpu.effective_qos);
  put_strings(out, cpu.reasons);
}

bool get_cpu_metrics(ByteReader& in, CpuMetrics& cpu) {
  return get_bool(in, cpu.supported) && in.get(cpu.degradations) && in.get(cpu.affinity_failures) &&
         get_enum(in, cpu.effective_placement, kMaxPlacement) && get_u32s(in, cpu.requested) &&
         get_u32s(in, cpu.resolved) && get_u32s(in, cpu.effective) &&
         get_enum(in, cpu.effective_qos, kMaxQos) && get_strings(in, cpu.reasons);
}

void put_domain(ByteWriter& out, const ExecutionDomainOptions& domain) {
  out.put_text(domain.name);
  out.put(domain.workers);
  put_enum(out, domain.placement);
  put_selector(out, domain.cpus);
  put_enum(out, domain.on_placement_failure);
  put_enum(out, domain.qos);
}

bool get_domain(ByteReader& in, ExecutionDomainOptions& domain) {
  return in.get_text(domain.name) && in.get(domain.workers) &&
         get_enum(in, domain.placement, kMaxPlacement) && get_selector(in, domain.cpus) &&
         get_enum(in, domain.on_placement_failure, kMaxCpuPolicy) &&
         get_enum(in, domain.qos, kMaxQos);
}

std::vector<std::string> PacketCoding::names() const {
  std::vector<std::string> out;
  out.reserve(codecs.size());
  for (const std::shared_ptr<const Codec>& codec : codecs) {
    out.push_back(std::string(codec->name()) + "/" + std::to_string(codec->version()));
  }
  return out;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the version, then the codecs.
Result<PacketCoding> negotiate_coding(std::uint32_t version,
                                      const std::vector<std::shared_ptr<const Codec>>& offered,
                                      const std::vector<CodecOffer>& shared,
                                      const std::vector<CodecBinding>& bindings, bool encode,
                                      std::uint64_t max_message_bytes,
                                      const std::string& pool_name) {
  PacketCoding coding;
  coding.fields = version >= kCodecFieldsVersion;
  coding.max_payload = max_message_bytes;
  coding.max_decoded = max_message_bytes;
  if (!coding.fields) {
    return coding;  // An older peer shares no codec.
  }
  if (shared.size() > kMaxCodecs) {
    return invalid_argument_error(std::to_string(shared.size()) + " codecs, more than " +
                                  std::to_string(kMaxCodecs));
  }
  for (const CodecOffer& offer : shared) {
    const auto found = std::find_if(offered.begin(), offered.end(), [&](const auto& codec) {
      return codec->name() == offer.name && codec->version() == offer.version;
    });
    const bool repeated =
        std::any_of(coding.codecs.begin(), coding.codecs.end(),
                    [&](const auto& codec) { return codec->name() == offer.name; });
    if (found == offered.end() || repeated) {
      return invalid_argument_error("codec '" + offer.name + "' version " +
                                    std::to_string(offer.version) +
                                    (repeated ? " named twice" : " was not offered"));
    }
    coding.codecs.push_back(*found);
  }
  for (const CodecBinding& binding : bindings) {
    for (std::size_t i = 0; i < coding.codecs.size(); ++i) {
      if (binding.schema_id != 0 && coding.codecs[i]->name() == binding.codec) {
        coding.bindings[binding.schema_id] = static_cast<std::uint8_t>(i + 1);
      }
    }
  }
  coding.encode = encode && !coding.bindings.empty();
  if (coding.encode) {
    // Lazily allocated: no memory until a payload is encoded.
    RuntimeHooks hooks;
    Result<BufferPool> pool = detail::restore_pool(pool_name, hooks);
    if (pool.ok()) {
      coding.encode_pool = std::move(pool).value();
    } else {
      coding.encode = false;  // Payloads then travel as they are.
    }
  }
  return coding;
}

namespace {

// The bytes of a host-memory view, as codecs take them.
const std::uint8_t* bytes_of(const BufferView& view) noexcept {
  return reinterpret_cast<const std::uint8_t*>(view.data());  // NOLINT(*-reinterpret-cast)
}

// The codec byte of `view` in a packet with `schema_id`, and the payload that travels: the
// encoding when it is smaller, else `view` itself (byte 0).
// `coded`: the decoded bytes of the payloads the message encoded so far.
std::uint8_t encode_payload(const PacketCoding& coding, std::uint32_t schema_id,
                            const BufferView& view, std::uint64_t& coded, BufferView& sent) {
  sent = view;
  if (!coding.encode || view.length() == 0 || view.data() == nullptr ||
      view.length() > coding.max_payload - std::min(coded, coding.max_payload)) {
    return 0;
  }
  const auto bound = coding.bindings.find(schema_id);
  if (bound == coding.bindings.end()) {
    return 0;
  }
  const Codec& codec = *coding.codecs[bound->second - 1U];
  std::vector<std::uint8_t> encoded;
  if (!codec.encode(bytes_of(view), view.length(), encoded).ok() ||
      encoded.size() >= view.length()) {
    return 0;
  }
  Result<WritableLease> lease = coding.encode_pool.acquire(encoded.size());
  if (!lease.ok()) {
    return 0;  // No room to encode: the payload travels as it is.
  }
  std::memcpy(lease->data(), encoded.data(), encoded.size());
  sent = BufferView(std::move(*lease).publish());
  coded += view.length();
  return bound->second;
}

// Decodes a coded payload (`codec` >= 1) of `length` bytes into a buffer of `pool`. `decoded`:
// the decoded bytes of the frame so far, within the message limit. The buffer is taken first,
// so the pool bounds what a peer can make the receiver allocate, as for an uncoded payload.
bool decode_payload(const PacketCoding& coding, std::uint8_t codec, const BufferView& encoded,
                    std::uint64_t length, const BufferPool* pool, std::uint64_t& decoded,
                    BufferView& out) {
  if (codec > coding.codecs.size() || pool == nullptr || !pool->valid() ||
      encoded.data() == nullptr || length > coding.max_decoded ||
      decoded > coding.max_decoded - length) {
    return false;
  }
  decoded += length;
  const auto size = static_cast<std::size_t>(length);
  Result<WritableLease> lease = pool->acquire(size);
  if (!lease.ok()) {
    return false;
  }
  std::vector<std::uint8_t> bytes;
  if (!coding.codecs[codec - 1U]->decode(bytes_of(encoded), encoded.length(), size, bytes).ok() ||
      bytes.size() != size) {
    return false;
  }
  if (size > 0) {
    std::memcpy(lease->data(), bytes.data(), size);
  }
  pool->copy_stats().record(CopyReason::Ipc, size);
  out = BufferView(std::move(*lease).publish());
  return true;
}

}  // namespace

void put_packet(Outgoing& message, const Packet& packet, const PacketCoding* coding) {
  ByteWriter& out = message.head;
  detail::write_packet_header(out, packet.header());
  detail::write_metadata(out, packet.metadata());
  out.put(static_cast<std::uint32_t>(packet.payload_count()));
  const bool fields = coding != nullptr && coding->fields;
  for (std::size_t i = 0; i < packet.payload_count(); ++i) {
    const BufferView& view = packet.payload(i);
    detail::write_payload_info(out, view);
    out.put(static_cast<std::uint32_t>(message.payloads.size()));
    if (!fields) {
      message.payloads.push_back(view);
      continue;
    }
    BufferView sent;
    out.put(encode_payload(*coding, packet.header().schema_id, view, message.coded_bytes, sent));
    message.payloads.push_back(std::move(sent));
  }
}

bool get_packet(ByteReader& in, const Incoming& message, PacketRef& packet,
                const PacketCoding* coding, const BufferPool* pool) {
  auto out = std::make_shared<Packet>();
  std::uint32_t payloads = 0;
  if (!detail::read_packet_header(in, out->header()) ||
      !detail::read_metadata(in, out->metadata()) || !in.get(payloads)) {
    return false;
  }
  const bool fields = coding != nullptr && coding->fields;
  for (std::uint32_t i = 0; i < payloads; ++i) {
    detail::PayloadInfo info;
    std::uint32_t index = 0;
    std::uint8_t codec = 0;
    if (!detail::read_payload_info(in, info) || !in.get(index) ||
        index >= message.payloads.size() || (fields && !in.get(codec))) {
      return false;
    }
    BufferView view =
        message.windows.empty() ? BufferView(message.payloads[index]) : message.windows[index];
    if (codec != 0) {
      BufferView restored;
      if (!decode_payload(*coding, codec, view, info.length, pool, message.decoded_bytes,
                          restored)) {
        return false;
      }
      view = std::move(restored);
    }
    if (view.length() != info.length) {
      return false;
    }
    if (info.layout.rank > 0) {
      Result<BufferView> shaped = view.with_layout(info.layout);
      if (!shaped.ok()) {
        return false;
      }
      view = std::move(shaped).value();
    }
    if (!out->add_payload(view.with_plane(info.plane)).ok()) {
      return false;
    }
  }
  packet = std::move(out);
  return true;
}

// ---- Handshake ----

void put_codec_offers(ByteWriter& out, const std::vector<CodecOffer>& offers) {
  out.put(static_cast<std::uint32_t>(offers.size()));
  for (const CodecOffer& offer : offers) {
    out.put_text(offer.name);
    out.put(offer.version);
  }
}

bool get_codec_offers(ByteReader& in, std::vector<CodecOffer>& offers) {
  std::uint32_t count = 0;
  if (!in.get(count) || count > kMaxCodecs) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    CodecOffer offer;
    if (!in.get_text(offer.name) || !in.get(offer.version)) {
      return false;
    }
    offers.push_back(std::move(offer));
  }
  return true;
}

void put_hello(ByteWriter& out, const Hello& hello) {
  out.put(hello.min_version);
  out.put(hello.max_version);
  out.put_text(hello.library);
  put_bool(out, hello.allow_dynamic_loading);
  put_bool(out, hello.has_allowlist);
  put_strings(out, hello.allowlist);
  put_bool(out, hello.require_matching_build_mode);
  out.put(hello.max_message_bytes);
  out.put(hello.chunk_bytes);
  out.put(hello.emit_window);
  out.put(hello.heartbeat_interval_ns);
  out.put(hello.heartbeat_timeout_ns);
  out.put(hello.max_memory_bytes);
  out.put(hello.max_cpu_time_ns);
  put_domain(out, hello.domain);
  if (hello.max_version >= kTransportFieldsVersion) {
    put_enum(out, hello.transport);
    out.put(hello.transport_capabilities);
  }
  if (hello.max_version >= kSessionFieldsVersion) {
    put_enum(out, hello.channel);
    out.put(hello.session);
  }
  if (hello.max_version >= kLimitFieldsVersion) {
    out.put(hello.max_open_files);
    out.put(hello.max_file_bytes);
    out.put(hello.max_processes);
    out.put(hello.max_cpu_millicores);
  }
  if (hello.max_version >= kSandboxFieldsVersion) {
    out.put(hello.sandbox_level);
    out.put(hello.sandbox_network);
    out.put_text(hello.sandbox_scratch_dir);
    put_strings(out, hello.sandbox_read_paths);
    put_bool(out, hello.sandbox_degrade);
  }
  if (hello.max_version >= kCodecFieldsVersion) {
    put_codec_offers(out, hello.codecs);
    out.put(static_cast<std::uint32_t>(hello.codec_bindings.size()));
    for (const CodecBinding& binding : hello.codec_bindings) {
      out.put(binding.schema_id);
      out.put_text(binding.codec);
    }
  }
}

namespace {

bool get_codec_bindings(ByteReader& in, std::vector<CodecBinding>& bindings) {
  std::uint32_t count = 0;
  if (!in.get(count) || count > kMaxCodecBindings) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    CodecBinding binding;
    if (!in.get(binding.schema_id) || !in.get_text(binding.codec)) {
      return false;
    }
    bindings.push_back(std::move(binding));
  }
  return true;
}

}  // namespace

bool get_hello(ByteReader& in, Hello& hello) {
  return in.get(hello.min_version) && in.get(hello.max_version) && in.get_text(hello.library) &&
         get_bool(in, hello.allow_dynamic_loading) && get_bool(in, hello.has_allowlist) &&
         get_strings(in, hello.allowlist) && get_bool(in, hello.require_matching_build_mode) &&
         in.get(hello.max_message_bytes) && in.get(hello.chunk_bytes) &&
         in.get(hello.emit_window) && in.get(hello.heartbeat_interval_ns) &&
         in.get(hello.heartbeat_timeout_ns) && in.get(hello.max_memory_bytes) &&
         in.get(hello.max_cpu_time_ns) && get_domain(in, hello.domain) &&
         (hello.max_version < kTransportFieldsVersion ||
          (get_transport_kind(in, hello.transport) && in.get(hello.transport_capabilities))) &&
         (hello.max_version < kSessionFieldsVersion || get_channel_role(in, hello.channel)) &&
         (hello.max_version < kSessionFieldsVersion || in.get(hello.session)) &&
         (hello.max_version < kLimitFieldsVersion ||
          (in.get(hello.max_open_files) && in.get(hello.max_file_bytes) &&
           in.get(hello.max_processes) && in.get(hello.max_cpu_millicores))) &&
         (hello.max_version < kSandboxFieldsVersion ||
          (in.get(hello.sandbox_level) && in.get(hello.sandbox_network) &&
           in.get_text(hello.sandbox_scratch_dir) && get_strings(in, hello.sandbox_read_paths) &&
           get_bool(in, hello.sandbox_degrade))) &&
         (hello.max_version < kCodecFieldsVersion ||
          (get_codec_offers(in, hello.codecs) && get_codec_bindings(in, hello.codec_bindings)));
}

void put_hello_reply(ByteWriter& out, const HelloReply& reply) {
  put_status(out, reply.status);
  if (!reply.status.ok()) {
    return;
  }
  out.put(reply.version);
  out.put(reply.pid);
  put_strings(out, reply.capabilities);
  out.put_text(reply.name);
  out.put_text(reply.version_text);
  out.put_text(reply.vendor);
  out.put_text(reply.path);
  out.put_text(reply.sha256);
  out.put(reply.abi_version);
  out.put(static_cast<std::uint32_t>(reply.types.size()));
  for (const RemoteType& type : reply.types) {
    put_descriptor(out, type.descriptor, type.has_validator);
  }
  put_strings(out, reply.limits_applied);
  put_strings(out, reply.limits_unsupported);
  put_cpu_metrics(out, reply.cpu);
  if (reply.version >= kTransportFieldsVersion) {
    put_enum(out, reply.transport);
    out.put(reply.transport_capabilities);
    out.put(reply.max_message_bytes);
  }
  if (reply.version >= kSessionFieldsVersion) {
    out.put(reply.session);
  }
  if (reply.version >= kSandboxFieldsVersion) {
    out.put(reply.sandbox_level);
    put_strings(out, reply.sandbox_applied);
    put_strings(out, reply.sandbox_unsupported);
  }
  if (reply.version >= kDeterminismFieldsVersion) {
    for (const RemoteType& type : reply.types) {
      put_determinism(out, type.descriptor);
    }
  }
  if (reply.version >= kCodecFieldsVersion) {
    put_codec_offers(out, reply.codecs);
  }
}

namespace {

// The determinism declarations of `types`, in order (HelloReply from kDeterminismFieldsVersion).
bool get_determinisms(ByteReader& in, std::vector<RemoteType>& types) {
  for (RemoteType& type : types) {
    if (!get_determinism(in, type.descriptor)) {
      return false;
    }
  }
  return true;
}

}  // namespace

bool get_hello_reply(ByteReader& in, HelloReply& reply) {
  if (!get_status(in, reply.status)) {
    return false;
  }
  if (!reply.status.ok()) {
    return true;
  }
  std::uint32_t types = 0;
  if (!in.get(reply.version) || !in.get(reply.pid) || !get_strings(in, reply.capabilities) ||
      !in.get_text(reply.name) || !in.get_text(reply.version_text) || !in.get_text(reply.vendor) ||
      !in.get_text(reply.path) || !in.get_text(reply.sha256) || !in.get(reply.abi_version) ||
      !in.get(types)) {
    return false;
  }
  for (std::uint32_t i = 0; i < types; ++i) {
    RemoteType type;
    if (!get_descriptor(in, type.descriptor, type.has_validator)) {
      return false;
    }
    reply.types.push_back(std::move(type));
  }
  return get_strings(in, reply.limits_applied) && get_strings(in, reply.limits_unsupported) &&
         get_cpu_metrics(in, reply.cpu) &&
         // A version this build does not speak is refused after decoding (check_reply()),
         // with that version in the message: its fields are not read.
         (reply.version < kTransportFieldsVersion || reply.version > kProtocolVersion ||
          (get_transport_kind(in, reply.transport) && in.get(reply.transport_capabilities) &&
           in.get(reply.max_message_bytes) &&
           (reply.version < kSessionFieldsVersion || in.get(reply.session)) &&
           (reply.version < kSandboxFieldsVersion ||
            (in.get(reply.sandbox_level) && get_strings(in, reply.sandbox_applied) &&
             get_strings(in, reply.sandbox_unsupported))) &&
           (reply.version < kDeterminismFieldsVersion || get_determinisms(in, reply.types)) &&
           (reply.version < kCodecFieldsVersion || get_codec_offers(in, reply.codecs))));
}

}  // namespace fe::process_plugin
