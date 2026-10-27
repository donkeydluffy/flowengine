// Recording subsets (flowengine/recording/reader.h write_recording_subset()): selected entries
// of a recording written as a recording of their own, for repro bundles.
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <set>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "recording/format.h"
#include "recording/writer.h"

namespace fe::recording {
namespace {

using detail::PacketFields;
using detail::SegmentWriter;

void encode_entry(SegmentWriter& writer, std::uint64_t sequence, const RecordingEntry& entry) {
  detail::ByteWriter& out = writer.chunk();
  const std::int64_t time = entry.time_ns;
  switch (entry.kind) {
    case EntryKind::Packet: {
      const RecordedPacket& recorded = entry.packet;
      PacketFields fields;
      fields.channel = recorded.channel;
      fields.level = recorded.level;
      fields.degraded = recorded.degraded;
      fields.control = recorded.control;
      fields.header = recorded.packet->header();
      fields.payload_count = recorded.payload_count;
      fields.payload_bytes = recorded.payload_bytes;
      fields.metadata = &recorded.packet->metadata();
      fields.payloads = recorded.packet.get();
      detail::encode_packet(out, sequence, time, fields);
      break;
    }
    case EntryKind::Timeline:
      detail::encode_timeline(out, sequence, time, entry.timeline);
      break;
    case EntryKind::Loss:
      detail::encode_loss(out, sequence, time, entry.loss);
      break;
    case EntryKind::Trigger:
      detail::encode_trigger(out, sequence, time, entry.trigger);
      break;
    case EntryKind::Artifact:
      detail::encode_artifact(out, sequence, time, entry.artifact);
      break;
    case EntryKind::LevelChange:
      detail::encode_level_change(out, sequence, time, entry.level_change);
      break;
    case EntryKind::Debug:
      detail::encode_debug(out, sequence, time, entry.debug);
      break;
  }
  const bool packet = entry.kind == EntryKind::Packet;
  writer.note_entry(sequence, time, packet ? entry.packet.channel : 0, packet);
}

detail::StringPairs subset_metadata(const RecordingInfo& info,
                                    const std::vector<std::pair<std::string, std::string>>& extra) {
  detail::StringPairs metadata;
  metadata.emplace_back("fe.format",
                        std::to_string(kFormatMajor) + "." + std::to_string(kFormatMinor));
  for (const auto& entry : info.metadata) {
    if (entry.first == "fe.policy.compression") {
      metadata.emplace_back(entry.first, "none");  // a subset is written uncompressed
    } else if (entry.first == "fe.policy.max_total_bytes") {
      metadata.emplace_back(entry.first, "unbounded");  // as much as its entries take
    } else if (entry.first != "fe.format" && entry.first != "fe.segment.index") {
      metadata.push_back(entry);
    }
  }
  metadata.insert(metadata.end(), extra.begin(), extra.end());
  return metadata;
}

// The source's graph, plan, membership and graph source records.
Status write_descriptions(SegmentWriter& writer, const RecordingInfo& info) {
  for (const RecordedGraph& graph : info.graphs) {
    FE_RETURN_IF_ERROR(writer.add_graph(graph));
  }
  for (const RecordedPlan& plan : info.plans) {
    FE_RETURN_IF_ERROR(writer.add_plan(plan));
  }
  for (const RecordedMembership& membership : info.memberships) {
    FE_RETURN_IF_ERROR(writer.add_membership(membership));
  }
  for (const RecordedGraphSource& source : info.sources) {
    FE_RETURN_IF_ERROR(writer.add_source(source));
  }
  return {};
}

Status write_headers(SegmentWriter& writer, const RecordingInfo& info,
                     const std::vector<RecordingEntry>& entries) {
  FE_RETURN_IF_ERROR(write_descriptions(writer, info));
  std::set<std::uint32_t> channels;
  for (const RecordingEntry& entry : entries) {
    if (entry.kind == EntryKind::Packet) {
      channels.insert(entry.packet.channel);
    }
  }
  for (const std::uint32_t id : channels) {
    const RecordedChannel* channel = info.channel(id);
    if (channel == nullptr) {
      return invalid_argument_error("recording subset: the source has no channel " +
                                    std::to_string(id));
    }
    FE_RETURN_IF_ERROR(writer.add_channel(*channel));
  }
  return {};
}

}  // namespace

Status write_recording_subset(const RecordingReader& source,
                              const std::vector<RecordingEntry>& entries,
                              const std::string& directory,
                              const std::vector<std::pair<std::string, std::string>>& metadata) {
  std::error_code error;
  if (std::filesystem::exists(directory, error)) {
    return {StatusCode::AlreadyExists, "recording subset: '" + directory + "' exists"};
  }
  for (const RecordingEntry& entry : entries) {
    if (entry.kind == EntryKind::Packet && entry.packet.packet == nullptr) {
      return invalid_argument_error("recording subset: a packet entry without its packet");
    }
  }
  const RecordingInfo& info = source.info();
  SegmentWriter::Config config;
  config.storage = local_storage();
  config.directory = directory;
  config.metadata = subset_metadata(info, metadata);
  // A subset holds what it is given: as much as its entries take.
  config.limits.max_total_bytes = kUnboundedCapacity;
  config.clock = [] { return fe::detail::monotonic_ns(); };
  SegmentWriter writer(std::move(config));
  FE_RETURN_IF_ERROR(writer.open());
  Status status = write_headers(writer, info, entries);
  const RecordingLimits limits;
  detail::WriteFailure failure = detail::WriteFailure::None;
  std::uint64_t sequence = 1;
  for (std::size_t i = 0; status.ok() && i < entries.size(); ++i) {
    encode_entry(writer, sequence++, entries[i]);
    if (writer.chunk_bytes() >= limits.chunk_bytes) {
      status = writer.flush_chunk(failure);
    }
  }
  const Status closed = writer.close();
  return status.ok() ? closed : status;
}

}  // namespace fe::recording
