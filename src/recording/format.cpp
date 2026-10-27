#include "recording/format.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/event.h"
#include "flowengine/log.h"
#include "flowengine/packet.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/status.h"

#include "internal/packet_codec.h"

namespace fe::recording::detail {
namespace {

constexpr std::uint8_t kNoPhase = 0xFF;
constexpr std::uint8_t kNoStep = 0xFF;
constexpr std::uint8_t kPacketDegraded = 1;
constexpr std::uint8_t kPacketControl = 2;

std::array<std::uint32_t, 256> make_crc_table() noexcept {
  std::array<std::uint32_t, 256> table{};
  for (std::uint32_t i = 0; i < 256; ++i) {
    std::uint32_t value = i;
    for (int bit = 0; bit < 8; ++bit) {
      value = (value & 1U) != 0 ? 0xEDB88320U ^ (value >> 1U) : value >> 1U;
    }
    table[i] = value;
  }
  return table;
}

void put_phase(ByteWriter& out, const std::optional<PhaseKind>& phase) {
  out.put(phase.has_value() ? static_cast<std::uint8_t>(*phase) : kNoPhase);
}

bool get_phase(ByteReader& in, std::optional<PhaseKind>& phase) {
  std::uint8_t raw = 0;
  if (!in.get(raw) || (raw != kNoPhase && raw >= kPhaseCount)) {
    return false;
  }
  phase = raw == kNoPhase ? std::nullopt : std::optional<PhaseKind>(static_cast<PhaseKind>(raw));
  return true;
}

void put_pairs(ByteWriter& out, const StringPairs& pairs) {
  out.put(static_cast<std::uint32_t>(pairs.size()));
  for (const auto& [key, value] : pairs) {
    out.put_text(key);
    out.put_text(value);
  }
}

bool get_pairs(ByteReader& in, StringPairs& pairs) {
  std::uint32_t count = 0;
  if (!in.get(count)) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    std::pair<std::string, std::string> pair;
    if (!in.get_text(pair.first) || !in.get_text(pair.second)) {
      return false;
    }
    pairs.push_back(std::move(pair));
  }
  return true;
}

void put_ports(ByteWriter& out, const std::vector<RecordedPort>& ports) {
  out.put(static_cast<std::uint32_t>(ports.size()));
  for (const RecordedPort& port : ports) {
    out.put_text(port.id);
    out.put_text(port.data_type);
    out.put(port.schema_id);
    out.put(port.schema_version);
  }
}

bool get_ports(ByteReader& in, std::vector<RecordedPort>& ports) {
  std::uint32_t count = 0;
  if (!in.get(count)) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    RecordedPort port;
    if (!in.get_text(port.id) || !in.get_text(port.data_type) || !in.get(port.schema_id) ||
        !in.get(port.schema_version)) {
      return false;
    }
    ports.push_back(std::move(port));
  }
  return true;
}

std::vector<std::uint8_t> finish(ByteWriter& out) {
  return out.take();
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): sequence, then time, everywhere.
void put_inner(ByteWriter& out, Inner type, std::uint64_t sequence, std::int64_t time_ns,
               const ByteWriter& body) {
  out.put(type);
  out.put(sequence);
  out.put(time_ns);
  out.put(static_cast<std::uint64_t>(body.bytes().size()));
  out.put_raw(body.bytes().data(), body.bytes().size());
}

Status corrupt(const char* what) {
  return {StatusCode::DataLoss, std::string("corrupt recording entry: ") + what};
}

Status decode_packet(ByteReader& in, const BufferPool& pool, RecordedPacket& packet) {
  std::uint8_t level = 0;
  std::uint8_t flags = 0;
  auto decoded = std::make_shared<Packet>();
  if (!in.get(packet.channel) || !in.get(level) || !in.get(flags) ||
      !fe::detail::read_packet_header(in, decoded->header()) || !in.get(packet.payload_count) ||
      !in.get(packet.payload_bytes) || !is_packet_level(static_cast<RecordLevel>(level))) {
    return corrupt("packet header");
  }
  packet.level = static_cast<RecordLevel>(level);
  packet.degraded = (flags & kPacketDegraded) != 0;
  packet.control = (flags & kPacketControl) != 0;
  if (packet.level >= RecordLevel::HeaderMetadata &&
      !fe::detail::read_metadata(in, decoded->metadata())) {
    return corrupt("packet metadata");
  }
  if (packet.level == RecordLevel::FullPayload) {
    for (std::uint32_t i = 0; i < packet.payload_count; ++i) {
      fe::detail::PayloadInfo info;
      const std::uint8_t* bytes = nullptr;
      if (!fe::detail::read_payload_info(in, info) ||
          !in.get_raw(static_cast<std::size_t>(info.length), bytes)) {
        return corrupt("packet payload");
      }
      FE_ASSIGN_OR_RETURN(BufferView view, fe::detail::restore_payload(pool, info, bytes));
      FE_RETURN_IF_ERROR(decoded->add_payload(std::move(view)));
    }
  }
  packet.packet = std::move(decoded);
  return {};
}

bool decode_timeline(ByteReader& in, TimelineEntry& entry) {
  Event& event = entry.event;
  std::uint8_t log = 0;
  std::uint8_t kind = 0;
  std::uint8_t severity = 0;
  std::uint8_t has_packet = 0;
  std::uint8_t code = 0;
  std::string error_message;
  std::uint8_t run_state = 0;
  std::uint8_t run_mode = 0;
  const bool ok = in.get(log) && in.get(event.sequence) && in.get(kind) && in.get(severity) &&
                  in.get(event.time_ns) && in.get(event.wall_time_ns) && in.get(event.run_id) &&
                  in.get(event.plan_run_id) && get_phase(in, event.phase) &&
                  in.get_text(event.graph) && in.get_text(event.node) &&
                  in.get_text(event.domain) && in.get(event.config_epoch) && in.get(has_packet) &&
                  in.get(event.packet_id) && in.get(event.packet_sequence) &&
                  in.get(event.trace_id_high) && in.get(event.trace_id_low) &&
                  in.get_text(event.component) && in.get_text(event.message) && in.get(code) &&
                  in.get_text(error_message) && in.get(run_state) && in.get(run_mode) &&
                  in.get(event.dropped) && get_pairs(in, entry.details);
  if (!ok || severity > static_cast<std::uint8_t>(LogLevel::Error)) {
    return false;
  }
  entry.log = log != 0;
  event.kind = static_cast<EventKind>(kind);
  event.severity = static_cast<LogLevel>(severity);
  event.has_packet = has_packet != 0;
  event.error = Status(static_cast<StatusCode>(code), std::move(error_message));
  event.run_state = static_cast<RunState>(run_state);
  event.run_mode = static_cast<RunMode>(run_mode);
  return true;
}

void put_artifact(ByteWriter& out, const ArtifactInfo& artifact) {
  out.put(artifact.id);
  out.put_text(artifact.name);
  out.put_text(artifact.type);
  out.put(artifact.schema_version);
  out.put(artifact.run_id);
  out.put(static_cast<std::uint8_t>(artifact.phase));
  out.put(artifact.attempt);
  out.put_text(artifact.producer_node);
  out.put(static_cast<std::uint8_t>(artifact.storage));
  out.put_text(artifact.uri);
  out.put(artifact.size);
  out.put(artifact.checksum);
  out.put(artifact.config_epoch);
  out.put(static_cast<std::uint8_t>(artifact.freeze.has_value() ? 1 : 0));
  if (artifact.freeze.has_value()) {
    const FreezePoint& freeze = *artifact.freeze;
    out.put(freeze.run_id);
    out.put(freeze.barrier_id);
    out.put_text(freeze.barrier_name);
    out.put_text(freeze.graph);
    out.put(freeze.graph_revision);
    out.put(freeze.config_epoch);
    out.put_text(freeze.snapshot_location);
    out.put(static_cast<std::uint32_t>(freeze.participants.size()));
    for (const std::string& participant : freeze.participants) {
      out.put_text(participant);
    }
    // Format 1.3: a trailing field, which older readers skip.
    out.put(freeze.membership_epoch);
  }
}

bool get_artifact(ByteReader& in, ArtifactInfo& artifact) {
  std::uint8_t phase = 0;
  std::uint8_t storage = 0;
  std::uint8_t has_freeze = 0;
  if (!in.get(artifact.id) || !in.get_text(artifact.name) || !in.get_text(artifact.type) ||
      !in.get(artifact.schema_version) || !in.get(artifact.run_id) || !in.get(phase) ||
      !in.get(artifact.attempt) || !in.get_text(artifact.producer_node) || !in.get(storage) ||
      !in.get_text(artifact.uri) || !in.get(artifact.size) || !in.get(artifact.checksum) ||
      !in.get(artifact.config_epoch) || !in.get(has_freeze) || phase >= kPhaseCount) {
    return false;
  }
  artifact.phase = static_cast<PhaseKind>(phase);
  artifact.storage = static_cast<StorageDomain>(storage);
  if (has_freeze != 0) {
    FreezePoint freeze;
    std::uint32_t participants = 0;
    if (!in.get(freeze.run_id) || !in.get(freeze.barrier_id) || !in.get_text(freeze.barrier_name) ||
        !in.get_text(freeze.graph) || !in.get(freeze.graph_revision) ||
        !in.get(freeze.config_epoch) || !in.get_text(freeze.snapshot_location) ||
        !in.get(participants)) {
      return false;
    }
    for (std::uint32_t i = 0; i < participants; ++i) {
      std::string participant;
      if (!in.get_text(participant)) {
        return false;
      }
      freeze.participants.push_back(std::move(participant));
    }
    // Absent before format 1.3.
    if (!in.at_end() && !in.get(freeze.membership_epoch)) {
      return false;
    }
    artifact.freeze = std::move(freeze);
  }
  return true;
}

}  // namespace

std::uint32_t crc32(const std::uint8_t* data, std::size_t size) noexcept {
  static const std::array<std::uint32_t, 256> kTable = make_crc_table();
  std::uint32_t crc = 0xFFFFFFFFU;
  for (std::size_t i = 0; i < size; ++i) {
    crc = kTable[(crc ^ data[i]) & 0xFFU] ^ (crc >> 8U);
  }
  return crc ^ 0xFFFFFFFFU;
}

std::vector<std::uint8_t> file_header() {
  ByteWriter out;
  out.put_raw(kMagic.data(), kMagic.size());
  out.put(kFormatMajor);
  out.put(kFormatMinor);
  out.put(kFlagLittleEndian);
  return finish(out);
}

void append_record(std::vector<std::uint8_t>& out, Op op, const std::vector<std::uint8_t>& body) {
  ByteWriter header;
  header.put(op);
  header.put(std::array<std::uint8_t, 3>{});
  header.put(crc32(body.data(), body.size()));
  header.put(static_cast<std::uint64_t>(body.size()));
  out.insert(out.end(), header.bytes().begin(), header.bytes().end());
  out.insert(out.end(), body.begin(), body.end());
}

std::vector<std::uint8_t> encode_metadata(const StringPairs& metadata) {
  ByteWriter out;
  put_pairs(out, metadata);
  return finish(out);
}

bool decode_metadata(ByteReader& in, StringPairs& metadata) {
  return get_pairs(in, metadata);
}

std::vector<std::uint8_t> encode_graph(const RecordedGraph& graph) {
  ByteWriter out;
  out.put_text(graph.name);
  out.put(graph.revision);
  out.put(static_cast<std::uint32_t>(graph.nodes.size()));
  for (const RecordedNode& node : graph.nodes) {
    out.put_text(node.id);
    out.put_text(node.type_id);
    out.put(node.version.major);
    out.put(node.version.minor);
    out.put(node.version.patch);
    out.put_text(node.implementation_version);
    put_ports(out, node.inputs);
    put_ports(out, node.outputs);
  }
  out.put(static_cast<std::uint32_t>(graph.edges.size()));
  for (const RecordedEdge& edge : graph.edges) {
    out.put_text(edge.id);
    out.put_text(edge.from_node);
    out.put_text(edge.from_port);
    out.put_text(edge.to_node);
    out.put_text(edge.to_port);
  }
  return finish(out);
}

bool decode_graph(ByteReader& in, RecordedGraph& graph) {
  std::uint32_t nodes = 0;
  if (!in.get_text(graph.name) || !in.get(graph.revision) || !in.get(nodes)) {
    return false;
  }
  for (std::uint32_t i = 0; i < nodes; ++i) {
    RecordedNode node;
    if (!in.get_text(node.id) || !in.get_text(node.type_id) || !in.get(node.version.major) ||
        !in.get(node.version.minor) || !in.get(node.version.patch) ||
        !in.get_text(node.implementation_version) || !get_ports(in, node.inputs) ||
        !get_ports(in, node.outputs)) {
      return false;
    }
    graph.nodes.push_back(std::move(node));
  }
  std::uint32_t edges = 0;
  if (!in.get(edges)) {
    return false;
  }
  for (std::uint32_t i = 0; i < edges; ++i) {
    RecordedEdge edge;
    if (!in.get_text(edge.id) || !in.get_text(edge.from_node) || !in.get_text(edge.from_port) ||
        !in.get_text(edge.to_node) || !in.get_text(edge.to_port)) {
      return false;
    }
    graph.edges.push_back(std::move(edge));
  }
  return true;
}

std::vector<std::uint8_t> encode_plan(const RecordedPlan& plan) {
  ByteWriter out;
  out.put_text(plan.name);
  out.put(plan.revision);
  out.put(static_cast<std::uint32_t>(plan.phases.size()));
  for (const RecordedPhase& phase : plan.phases) {
    out.put(static_cast<std::uint8_t>(phase.phase));
    out.put_text(phase.graph);
    out.put(phase.graph_revision);
  }
  return finish(out);
}

bool decode_plan(ByteReader& in, RecordedPlan& plan) {
  std::uint32_t phases = 0;
  if (!in.get_text(plan.name) || !in.get(plan.revision) || !in.get(phases)) {
    return false;
  }
  for (std::uint32_t i = 0; i < phases; ++i) {
    RecordedPhase phase;
    std::uint8_t kind = 0;
    if (!in.get(kind) || kind >= kPhaseCount || !in.get_text(phase.graph) ||
        !in.get(phase.graph_revision)) {
      return false;
    }
    phase.phase = static_cast<PhaseKind>(kind);
    plan.phases.push_back(std::move(phase));
  }
  return true;
}

std::vector<std::uint8_t> encode_channel(const RecordedChannel& channel) {
  ByteWriter out;
  out.put(channel.id);
  out.put(channel.point);
  out.put(static_cast<std::uint8_t>(channel.point_kind));
  out.put(static_cast<std::uint8_t>(channel.level));
  out.put_text(channel.graph);
  out.put(channel.graph_revision);
  put_phase(out, channel.phase);
  out.put(channel.plan_run_id);
  out.put_text(channel.edge);
  out.put_text(channel.from_node);
  out.put_text(channel.from_port);
  out.put_text(channel.to_node);
  out.put_text(channel.to_port);
  return finish(out);
}

bool decode_channel(ByteReader& in, RecordedChannel& channel) {
  std::uint8_t kind = 0;
  std::uint8_t level = 0;
  if (!in.get(channel.id) || !in.get(channel.point) || !in.get(kind) || !in.get(level) ||
      !in.get_text(channel.graph) || !in.get(channel.graph_revision) ||
      !get_phase(in, channel.phase) || !in.get(channel.plan_run_id) || !in.get_text(channel.edge) ||
      !in.get_text(channel.from_node) || !in.get_text(channel.from_port) ||
      !in.get_text(channel.to_node) || !in.get_text(channel.to_port) ||
      kind > static_cast<std::uint8_t>(PointKind::Run) ||
      level > static_cast<std::uint8_t>(RecordLevel::Timeline)) {
    return false;
  }
  channel.point_kind = static_cast<PointKind>(kind);
  channel.level = static_cast<RecordLevel>(level);
  return true;
}

std::vector<std::uint8_t> encode_membership(const RecordedMembership& membership) {
  ByteWriter out;
  out.put_text(membership.graph);
  out.put(membership.graph_revision);
  out.put(membership.plan_run_id);
  put_phase(out, membership.phase);
  out.put(membership.membership_epoch);
  out.put(membership.time_ns);
  return finish(out);
}

bool decode_membership(ByteReader& in, RecordedMembership& membership) {
  return in.get_text(membership.graph) && in.get(membership.graph_revision) &&
         in.get(membership.plan_run_id) && get_phase(in, membership.phase) &&
         in.get(membership.membership_epoch) && in.get(membership.time_ns);
}

std::vector<std::uint8_t> encode_source(const RecordedGraphSource& source) {
  ByteWriter out;
  out.put_text(source.graph);
  out.put(source.graph_revision);
  out.put(source.source_revision);
  out.put(source.membership_epoch);
  return finish(out);
}

bool decode_source(ByteReader& in, RecordedGraphSource& source) {
  return in.get_text(source.graph) && in.get(source.graph_revision) &&
         in.get(source.source_revision) && in.get(source.membership_epoch);
}

std::vector<std::uint8_t> encode_codec(const RecordedCodec& codec) {
  ByteWriter out;
  out.put(codec.id);
  out.put(static_cast<std::uint8_t>(codec.encryption ? 1 : 0));
  out.put_text(codec.name);
  out.put(codec.version);
  return finish(out);
}

bool decode_codec(ByteReader& in, RecordedCodec& codec, bool& known) {
  std::uint8_t role = 0;
  if (!in.get(codec.id) || !in.get(role) || !in.get_text(codec.name) || !in.get(codec.version)) {
    return false;
  }
  known = role <= 1;
  codec.encryption = role == 1;
  return true;
}

std::vector<std::uint8_t> encode_clock(const ClockSync& clock) {
  ByteWriter out;
  out.put(clock.steady_ns);
  out.put(clock.system_ns);
  return finish(out);
}

bool decode_clock(ByteReader& in, ClockSync& clock) {
  return in.get(clock.steady_ns) && in.get(clock.system_ns);
}

std::vector<std::uint8_t> encode_statistics(
    const std::vector<std::pair<std::string, std::uint64_t>>& statistics) {
  ByteWriter out;
  out.put(static_cast<std::uint32_t>(statistics.size()));
  for (const auto& [key, value] : statistics) {
    out.put_text(key);
    out.put(value);
  }
  return finish(out);
}

bool decode_statistics(ByteReader& in,
                       std::vector<std::pair<std::string, std::uint64_t>>& statistics) {
  std::uint32_t count = 0;
  if (!in.get(count)) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    std::pair<std::string, std::uint64_t> entry;
    if (!in.get_text(entry.first) || !in.get(entry.second)) {
      return false;
    }
    statistics.push_back(std::move(entry));
  }
  return true;
}

void encode_chunk_header(ByteWriter& out, const ChunkInfo& chunk) {
  out.put(chunk.first_sequence);
  out.put(chunk.last_sequence);
  out.put(chunk.min_time_ns);
  out.put(chunk.max_time_ns);
  out.put(chunk.entries);
  out.put(chunk.packets);
  out.put(chunk.compression);
  out.put(chunk.encryption);
  out.put(chunk.raw_bytes);
  out.put(static_cast<std::uint32_t>(chunk.channels.size()));
  for (const std::uint32_t channel : chunk.channels) {
    out.put(channel);
  }
}

bool decode_chunk_header(ByteReader& in, ChunkInfo& chunk) {
  std::uint32_t channels = 0;
  if (!in.get(chunk.first_sequence) || !in.get(chunk.last_sequence) || !in.get(chunk.min_time_ns) ||
      !in.get(chunk.max_time_ns) || !in.get(chunk.entries) || !in.get(chunk.packets) ||
      !in.get(chunk.compression) || !in.get(chunk.encryption) || !in.get(chunk.raw_bytes) ||
      !in.get(channels)) {
    return false;
  }
  chunk.channels.clear();
  for (std::uint32_t i = 0; i < channels; ++i) {
    std::uint32_t channel = 0;
    if (!in.get(channel)) {
      return false;
    }
    chunk.channels.push_back(channel);
  }
  return true;
}

std::vector<std::uint8_t> encode_index(const std::vector<ChunkInfo>& chunks) {
  ByteWriter out;
  out.put(static_cast<std::uint32_t>(chunks.size()));
  for (const ChunkInfo& chunk : chunks) {
    out.put(chunk.offset);
    out.put(chunk.stored_bytes);
    encode_chunk_header(out, chunk);
  }
  return finish(out);
}

bool decode_index(ByteReader& in, std::vector<ChunkInfo>& chunks) {
  std::uint32_t count = 0;
  if (!in.get(count)) {
    return false;
  }
  for (std::uint32_t i = 0; i < count; ++i) {
    ChunkInfo chunk;
    if (!in.get(chunk.offset) || !in.get(chunk.stored_bytes) || !decode_chunk_header(in, chunk)) {
      return false;
    }
    chunks.push_back(std::move(chunk));
  }
  return true;
}

std::vector<std::uint8_t> encode_footer(std::uint64_t summary_offset) {
  ByteWriter out;
  out.put(summary_offset);
  out.put_raw(kMagic.data(), kMagic.size());
  return finish(out);
}

bool decode_footer(ByteReader& in, std::uint64_t& summary_offset) {
  const std::uint8_t* magic = nullptr;
  return in.get(summary_offset) && in.get_raw(kMagic.size(), magic) &&
         std::equal(kMagic.begin(), kMagic.end(), magic);
}

void encode_packet(ByteWriter& out, std::uint64_t sequence, std::int64_t time_ns,
                   const PacketFields& packet) {
  ByteWriter body;
  body.put(packet.channel);
  body.put(static_cast<std::uint8_t>(packet.level));
  body.put(static_cast<std::uint8_t>((packet.degraded ? kPacketDegraded : 0U) |
                                     (packet.control ? kPacketControl : 0U)));
  fe::detail::write_packet_header(body, packet.header);
  body.put(packet.payload_count);
  body.put(packet.payload_bytes);
  if (packet.level >= RecordLevel::HeaderMetadata) {
    fe::detail::write_metadata(body, packet.metadata != nullptr ? *packet.metadata : Metadata());
  }
  if (packet.level == RecordLevel::FullPayload) {
    for (std::size_t i = 0; i < packet.payloads->payload_count(); ++i) {
      const BufferView& view = packet.payloads->payload(i);
      fe::detail::write_payload_info(body, view);
      body.put_raw(view.data(), view.length());
    }
  }
  put_inner(out, Inner::Packet, sequence, time_ns, body);
}

void encode_timeline(ByteWriter& out, std::uint64_t sequence, std::int64_t time_ns,
                     const TimelineEntry& entry) {
  const Event& event = entry.event;
  ByteWriter body;
  body.put(static_cast<std::uint8_t>(entry.log ? 1 : 0));
  body.put(event.sequence);
  body.put(static_cast<std::uint8_t>(event.kind));
  body.put(static_cast<std::uint8_t>(event.severity));
  body.put(event.time_ns);
  body.put(event.wall_time_ns);
  body.put(event.run_id);
  body.put(event.plan_run_id);
  put_phase(body, event.phase);
  body.put_text(event.graph);
  body.put_text(event.node);
  body.put_text(event.domain);
  body.put(event.config_epoch);
  body.put(static_cast<std::uint8_t>(event.has_packet ? 1 : 0));
  body.put(event.packet_id);
  body.put(event.packet_sequence);
  body.put(event.trace_id_high);
  body.put(event.trace_id_low);
  body.put_text(event.component);
  body.put_text(event.message);
  body.put(static_cast<std::uint8_t>(event.error.code()));
  body.put_text(event.error.message());
  body.put(static_cast<std::uint8_t>(event.run_state));
  body.put(static_cast<std::uint8_t>(event.run_mode));
  body.put(event.dropped);
  put_pairs(body, entry.details);
  put_inner(out, Inner::Timeline, sequence, time_ns, body);
}

void encode_loss(ByteWriter& out, std::uint64_t sequence, std::int64_t time_ns,
                 const LossRecord& loss) {
  ByteWriter body;
  body.put(loss.channel);
  body.put(loss.count);
  body.put(static_cast<std::uint8_t>(loss.reason));
  put_inner(out, Inner::Loss, sequence, time_ns, body);
}

void encode_trigger(ByteWriter& out, std::uint64_t sequence, std::int64_t time_ns,
                    const TriggerRecord& trigger) {
  ByteWriter body;
  body.put_text(trigger.reason);
  body.put(trigger.window_from_ns);
  body.put(trigger.window_to_ns);
  put_inner(out, Inner::Trigger, sequence, time_ns, body);
}

void encode_artifact(ByteWriter& out, std::uint64_t sequence, std::int64_t time_ns,
                     const ArtifactInfo& artifact) {
  ByteWriter body;
  put_artifact(body, artifact);
  put_inner(out, Inner::Artifact, sequence, time_ns, body);
}

void encode_level_change(ByteWriter& out, std::uint64_t sequence, std::int64_t time_ns,
                         const LevelChangeRecord& change) {
  ByteWriter body;
  body.put(static_cast<std::uint8_t>(change.level));
  body.put_text(change.reason);
  put_inner(out, Inner::LevelChange, sequence, time_ns, body);
}

void encode_debug(ByteWriter& out, std::uint64_t sequence, std::int64_t time_ns,
                  const DebugRecord& record) {
  ByteWriter body;
  body.put(record.engine_sequence);
  body.put(record.time_ns);
  body.put(record.wall_time_ns);
  body.put(static_cast<std::uint8_t>(record.action));
  body.put(record.run_id);
  body.put(record.plan_run_id);
  put_phase(body, record.phase);
  body.put_text(record.graph);
  body.put_text(record.node);
  body.put_text(record.edge);
  body.put(record.stop);
  body.put(record.breakpoint);
  body.put(static_cast<std::uint8_t>(record.point));
  body.put(static_cast<std::uint8_t>(record.step.has_value() ? static_cast<unsigned>(*record.step)
                                                             : kNoStep));
  body.put(static_cast<std::uint8_t>(record.has_packet ? 1 : 0));
  body.put(record.packet_id);
  body.put(record.packet_sequence);
  body.put_text(record.message);
  const bool intervention = record.action >= DebugAction::Injected;
  put_inner(out, intervention ? Inner::Intervention : Inner::Debug, sequence, time_ns, body);
}

namespace {

// `intervention`: an Intervention entry (actions Injected..Duplicated), else a Debug entry
// (actions up to Tainted).
bool decode_debug(ByteReader& in, DebugRecord& record, bool intervention) {
  std::uint8_t action = 0;
  std::uint8_t point = 0;
  std::uint8_t step = 0;
  std::uint8_t has_packet = 0;
  const bool ok = in.get(record.engine_sequence) && in.get(record.time_ns) &&
                  in.get(record.wall_time_ns) && in.get(action) && in.get(record.run_id) &&
                  in.get(record.plan_run_id) && get_phase(in, record.phase) &&
                  in.get_text(record.graph) && in.get_text(record.node) &&
                  in.get_text(record.edge) && in.get(record.stop) && in.get(record.breakpoint) &&
                  in.get(point) && in.get(step) && in.get(has_packet) && in.get(record.packet_id) &&
                  in.get(record.packet_sequence) && in.get_text(record.message);
  const auto first =
      static_cast<std::uint8_t>(intervention ? DebugAction::Injected : DebugAction::SessionOpened);
  const auto last =
      static_cast<std::uint8_t>(intervention ? DebugAction::Duplicated : DebugAction::Tainted);
  if (!ok || action < first || action > last ||
      point > static_cast<std::uint8_t>(StopPoint::PhaseStart) ||
      (step != kNoStep && step >= kStepKindCount)) {
    return false;
  }
  record.action = static_cast<DebugAction>(action);
  record.point = static_cast<StopPoint>(point);
  if (step != kNoStep) {
    record.step = static_cast<StepKind>(step);
  }
  record.has_packet = has_packet != 0;
  return true;
}

}  // namespace

Status decode_entry(ByteReader& in, const BufferPool& pool, RecordingEntry& entry, bool& known) {
  Inner type = Inner::Packet;
  std::uint64_t length = 0;
  const std::uint8_t* raw = nullptr;
  if (!in.get(type) || !in.get(entry.sequence) || !in.get(entry.time_ns) || !in.get(length) ||
      !in.get_raw(static_cast<std::size_t>(length), raw)) {
    return corrupt("entry header");
  }
  ByteReader body(raw, static_cast<std::size_t>(length));
  known = true;
  bool ok = true;
  switch (type) {
    case Inner::Packet:
      entry.kind = EntryKind::Packet;
      FE_RETURN_IF_ERROR(decode_packet(body, pool, entry.packet));
      break;
    case Inner::Timeline:
      entry.kind = EntryKind::Timeline;
      ok = decode_timeline(body, entry.timeline);
      break;
    case Inner::Loss: {
      entry.kind = EntryKind::Loss;
      std::uint8_t reason = 0;
      ok = body.get(entry.loss.channel) && body.get(entry.loss.count) && body.get(reason);
      entry.loss.reason = static_cast<LossReason>(reason);
      break;
    }
    case Inner::Trigger:
      entry.kind = EntryKind::Trigger;
      ok = body.get_text(entry.trigger.reason) && body.get(entry.trigger.window_from_ns) &&
           body.get(entry.trigger.window_to_ns);
      break;
    case Inner::Artifact:
      entry.kind = EntryKind::Artifact;
      ok = get_artifact(body, entry.artifact);
      break;
    case Inner::LevelChange: {
      entry.kind = EntryKind::LevelChange;
      std::uint8_t level = 0;
      ok = body.get(level) && body.get_text(entry.level_change.reason);
      entry.level_change.level = static_cast<RecordLevel>(level);
      break;
    }
    case Inner::Debug:
    case Inner::Intervention:
      entry.kind = EntryKind::Debug;
      ok = decode_debug(body, entry.debug, type == Inner::Intervention);
      break;
    default:
      known = false;  // a later minor version: skipped
      break;
  }
  return ok ? Status() : corrupt("entry body");
}

std::string segment_name(std::uint32_t index) {
  std::string number = std::to_string(index);
  if (number.size() < 6) {
    number.insert(0, 6 - number.size(), '0');
  }
  return "segment-" + number + ".ferec";
}

}  // namespace fe::recording::detail
