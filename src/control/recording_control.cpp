// ControlPlane recording control (FR-REC-001..007, FR-WEB-060/061): the recording policy in
// its JSON form, start and stop, the recordings under the recording root, and timeline
// pages read through flowengine/recording/reader.h. Without fe_recording every call that
// needs a recorder or a reader is Unimplemented.
#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/control/commands.h"
#include "flowengine/control/control.h"
#include "flowengine/event.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "control/control_core.h"
#include "control/json_forms.h"

#ifdef FE_CONTROL_RECORDING
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#endif

namespace fe::control {

namespace {

using text::JsonValue;

#ifndef FE_CONTROL_RECORDING
Status not_built() {
  return {StatusCode::Unimplemented, "this build has no recording support (FE_WITH_RECORDING=OFF)"};
}
#endif

#ifdef FE_CONTROL_RECORDING

using recording::DiskFullPolicy;
using recording::OverflowPolicy;
using recording::PointKind;
using recording::RecordLevel;
using recording::RecordMode;

// ---- Policy JSON (docs/control-api.md "Recording policy") ----

// The enumerator whose name() is `name`, over the first `count` values of E.
template <typename E, typename NameFn>
bool parse_enum(std::string_view name, std::size_t count, NameFn name_of, E& out) {
  for (std::size_t i = 0; i < count; ++i) {
    const auto value = static_cast<E>(i);
    if (name_of(value) == name) {
      out = value;
      return true;
    }
  }
  return false;
}

std::string_view mode_name(RecordMode mode) noexcept {
  return mode == RecordMode::Triggered ? "Triggered" : "Continuous";
}

// Reads the members of one policy object; the first problem is kept and finish() rejects
// members nobody read (as command arguments do).
class Reader {
 public:
  Reader(const JsonValue* value, std::string path, Status& status)
      : value_(value), path_(std::move(path)), status_(&status) {
    if (value_ != nullptr && !value_->is_null() && !value_->is_object()) {
      fail("must be an object");
    }
  }

  const JsonValue* member(std::string_view key) {
    read_.emplace_back(key);
    if (value_ == nullptr || !value_->is_object()) {
      return nullptr;
    }
    const JsonValue* found = value_->find(key);
    return found != nullptr && !found->is_null() ? found : nullptr;
  }

  void fail(const std::string& message) {
    if (status_->ok()) {
      *status_ = invalid_argument_error("recording policy: " + path_ + " " + message);
    }
  }
  void fail_member(std::string_view key, const std::string& message) {
    if (status_->ok()) {
      *status_ = invalid_argument_error("recording policy: " + path_ + std::string(key) + " " +
                                        message);
    }
  }

  void string(std::string_view key, std::string& out) {
    const JsonValue* found = member(key);
    if (found == nullptr) {
      return;
    }
    if (!found->is_string()) {
      fail_member(key, "must be a string");
      return;
    }
    out = found->as_string();
  }

  template <typename U>
  void unsigned_value(std::string_view key, U& out) {
    const JsonValue* found = member(key);
    if (found == nullptr) {
      return;
    }
    const bool non_negative = found->type() == text::JsonType::UInt ||
                              (found->type() == text::JsonType::Int && found->as_int() >= 0);
    if (!non_negative || found->as_uint() > std::numeric_limits<U>::max()) {
      fail_member(key, "must be a non-negative integer");
      return;
    }
    out = static_cast<U>(found->as_uint());
  }

  void integer(std::string_view key, std::int64_t& out) {
    const JsonValue* found = member(key);
    if (found == nullptr) {
      return;
    }
    if (found->type() != text::JsonType::Int) {
      fail_member(key, "must be an integer");
      return;
    }
    out = found->as_int();
  }

  void boolean(std::string_view key, bool& out) {
    const JsonValue* found = member(key);
    if (found == nullptr) {
      return;
    }
    if (!found->is_bool()) {
      fail_member(key, "must be true or false");
      return;
    }
    out = found->as_bool();
  }

  // An array (absent = empty).
  const JsonValue::Array* array(std::string_view key) {
    const JsonValue* found = member(key);
    if (found == nullptr) {
      return nullptr;
    }
    if (!found->is_array()) {
      fail_member(key, "must be an array");
      return nullptr;
    }
    return &found->items();
  }

  void strings(std::string_view key, std::vector<std::string>& out) {
    const JsonValue::Array* items = array(key);
    if (items == nullptr) {
      return;
    }
    out.clear();
    for (const JsonValue& item : *items) {
      if (!item.is_string()) {
        fail_member(key, "must hold strings");
        return;
      }
      out.push_back(item.as_string());
    }
  }

  template <typename E, typename NameFn>
  void enumeration(std::string_view key, std::size_t count, NameFn name_of, E& out) {
    std::string name;
    string(key, name);
    if (!name.empty() && !parse_enum(name, count, name_of, out)) {
      std::string names;
      for (std::size_t i = 0; i < count; ++i) {
        names += (i == 0 ? "" : ", ") + std::string(name_of(static_cast<E>(i)));
      }
      fail_member(key, "'" + name + "' is not one of " + names);
    }
  }

  void finish() {
    if (value_ == nullptr || !value_->is_object()) {
      return;
    }
    for (const JsonValue::Member& entry : value_->members()) {
      if (std::find(read_.begin(), read_.end(), entry.first) == read_.end()) {
        fail("has unknown member \"" + entry.first + "\"");
        return;
      }
    }
  }

 private:
  const JsonValue* value_;
  std::string path_;
  Status* status_;
  std::vector<std::string> read_;
};

constexpr std::size_t kLevelCount = 5;
constexpr std::size_t kPointKindCount = 5;
constexpr std::size_t kModeCount = 2;
constexpr std::size_t kOverflowCount = 3;
constexpr std::size_t kDiskFullCount = 3;
constexpr std::size_t kStatusCodeCount = 18;

Result<RecordLevel> packet_level(const std::string& level) {
  if (level == "header") {
    return RecordLevel::HeaderOnly;
  }
  if (level == "metadata") {
    return RecordLevel::HeaderMetadata;
  }
  if (level == "payload") {
    return RecordLevel::FullPayload;
  }
  return invalid_argument_error("recording level must be header, metadata or payload");
}

// The policy of a RecordingRequest (directory left empty). `policy` null: every packet of
// every graph at `level`, the timeline and artifact manifests.
Result<recording::RecordingPolicy> parse_policy(const JsonValue& policy, const std::string& level) {
  FE_ASSIGN_OR_RETURN(const RecordLevel default_level, packet_level(level));
  recording::RecordingPolicy out;
  if (policy.is_null()) {
    for (const RecordLevel point_level :
         {default_level, RecordLevel::Timeline, RecordLevel::ArtifactManifest}) {
      recording::RecordingPoint point;
      point.kind = PointKind::Run;
      point.level = point_level;
      out.points.push_back(point);
    }
    return out;
  }
  Status status;
  Reader root(&policy, "", status);
  if (const JsonValue::Array* points = root.array("points")) {
    for (std::size_t i = 0; i < points->size(); ++i) {
      Reader in(&(*points)[i], "points[" + std::to_string(i) + "].", status);
      recording::RecordingPoint point;
      point.level = default_level;
      in.enumeration("kind", kPointKindCount, recording::point_kind_name, point.kind);
      in.string("graph", point.graph);
      in.string("node", point.node);
      in.string("port", point.port);
      in.string("edge", point.edge);
      in.enumeration("phase", kPhaseCount, phase_kind_name, point.phase);
      in.enumeration("level", kLevelCount, recording::record_level_name, point.level);
      in.finish();
      out.points.push_back(std::move(point));
    }
  }
  {
    Reader in(root.member("filter"), "filter.", status);
    recording::RecordFilter& filter = out.filter;
    if (const JsonValue::Array* keys = in.array("streamKeys")) {
      for (const JsonValue& key : *keys) {
        if (!key.is_integer() || (key.type() == text::JsonType::Int && key.as_int() < 0)) {
          in.fail_member("streamKeys", "must hold non-negative integers");
          break;
        }
        filter.stream_keys.push_back(key.as_uint());
      }
    }
    in.string("deviceKey", filter.device_key);
    in.strings("devices", filter.devices);
    in.unsigned_value("minFrame", filter.min_frame);
    in.unsigned_value("maxFrame", filter.max_frame);
    in.integer("minEventTimeNs", filter.min_event_time_ns);
    in.integer("maxEventTimeNs", filter.max_event_time_ns);
    in.unsigned_value("sampleEvery", filter.sample_every);
    std::string expression;
    in.string("expression", expression);
    in.finish();
    if (status.ok() && !expression.empty()) {
      return Status(StatusCode::Unimplemented,
                    "recording policy: expression filters are not implemented (FR-REC-003)");
    }
  }
  root.boolean("recordControl", out.record_control);
  root.enumeration("mode", kModeCount, mode_name, out.mode);
  {
    Reader in(root.member("trigger"), "trigger.", status);
    recording::TriggerOptions& trigger = out.trigger;
    in.integer("preWindowNs", trigger.pre_window_ns);
    in.integer("postWindowNs", trigger.post_window_ns);
    in.unsigned_value("ringPackets", trigger.ring_packets);
    in.unsigned_value("ringBytes", trigger.ring_bytes);
    in.boolean("onErrorEvents", trigger.on_error_events);
    std::vector<std::string> codes;
    in.strings("errorCodes", codes);
    for (const std::string& name : codes) {
      StatusCode code = StatusCode::Ok;
      if (!parse_enum(name, kStatusCodeCount, status_code_name, code) || code == StatusCode::Ok) {
        in.fail_member("errorCodes", "'" + name + "' is not an error code");
        break;
      }
      trigger.error_codes.push_back(code);
    }
    in.finish();
  }
  {
    Reader in(root.member("limits"), "limits.", status);
    recording::RecordingLimits& limits = out.limits;
    in.unsigned_value("queueRecords", limits.queue_records);
    in.unsigned_value("queueBytes", limits.queue_bytes);
    in.enumeration("overflow", kOverflowCount, recording::overflow_policy_name, limits.overflow);
    in.unsigned_value("chunkBytes", limits.chunk_bytes);
    in.integer("chunkIntervalNs", limits.chunk_interval_ns);
    in.unsigned_value("segmentBytes", limits.segment_bytes);
    in.unsigned_value("maxTotalBytes", limits.max_total_bytes);
    in.enumeration("diskFull", kDiskFullCount, recording::disk_full_policy_name,
                   limits.disk_full);
    in.unsigned_value("maxSegments", limits.max_segments);
    in.integer("retentionNs", limits.retention_ns);
    in.unsigned_value("writeBytesPerSecond", limits.write_bytes_per_second);
    in.finish();
  }
  root.strings("redactMetadataKeys", out.redact_metadata_keys);
  for (const std::string_view codec : {"compression", "encryption"}) {
    std::string name;
    root.string(codec, name);
    if (status.ok() && !name.empty() && name != "none") {
      return Status(StatusCode::Unimplemented,
                    "recording policy: no " + std::string(codec) + " codec ships with this " +
                        "release (FR-REC-005); \"" + name + "\" is not available");
    }
  }
  root.finish();
  FE_RETURN_IF_ERROR(status);
  return out;
}

// Unbounded limits are null so clients that read numbers as doubles never see 2^64 - 1.
JsonValue bound_json(std::uint64_t value, std::uint64_t unbounded) {
  return value == unbounded ? JsonValue::null() : JsonValue::unsigned_integer(value);
}
JsonValue bound_json(std::int64_t value, std::int64_t unbounded) {
  return value == unbounded ? JsonValue::null() : JsonValue::integer(value);
}

JsonValue strings_json(const std::vector<std::string>& values) {
  JsonValue out = JsonValue::array();
  for (const std::string& value : values) {
    out.push_back(JsonValue::string(value));
  }
  return out;
}

// The canonical form: every member present, so parse_policy(policy_json(p)) == p.
JsonValue policy_json(const recording::RecordingPolicy& policy) {
  JsonValue out = JsonValue::object();
  JsonValue points = JsonValue::array();
  for (const recording::RecordingPoint& point : policy.points) {
    JsonValue item = JsonValue::object();
    item.set("kind", detail::string_json(recording::point_kind_name(point.kind)));
    item.set("graph", JsonValue::string(point.graph));
    item.set("node", JsonValue::string(point.node));
    item.set("port", JsonValue::string(point.port));
    item.set("edge", JsonValue::string(point.edge));
    item.set("phase", detail::string_json(phase_kind_name(point.phase)));
    item.set("level", detail::string_json(recording::record_level_name(point.level)));
    points.push_back(std::move(item));
  }
  out.set("points", std::move(points));
  const recording::RecordFilter& filter = policy.filter;
  JsonValue filter_json = JsonValue::object();
  JsonValue keys = JsonValue::array();
  for (const std::uint64_t key : filter.stream_keys) {
    keys.push_back(JsonValue::unsigned_integer(key));
  }
  filter_json.set("streamKeys", std::move(keys));
  filter_json.set("deviceKey", JsonValue::string(filter.device_key));
  filter_json.set("devices", strings_json(filter.devices));
  filter_json.set("minFrame", JsonValue::unsigned_integer(filter.min_frame));
  filter_json.set("maxFrame",
                  bound_json(filter.max_frame, std::numeric_limits<std::uint64_t>::max()));
  filter_json.set("minEventTimeNs",
                  bound_json(filter.min_event_time_ns, std::numeric_limits<std::int64_t>::min()));
  filter_json.set("maxEventTimeNs",
                  bound_json(filter.max_event_time_ns, std::numeric_limits<std::int64_t>::max()));
  filter_json.set("sampleEvery", JsonValue::unsigned_integer(filter.sample_every));
  filter_json.set("expression", JsonValue::string(""));
  out.set("filter", std::move(filter_json));
  out.set("recordControl", JsonValue::boolean(policy.record_control));
  out.set("mode", detail::string_json(mode_name(policy.mode)));
  const recording::TriggerOptions& trigger = policy.trigger;
  JsonValue trigger_json = JsonValue::object();
  trigger_json.set("preWindowNs", JsonValue::integer(trigger.pre_window_ns));
  trigger_json.set("postWindowNs", JsonValue::integer(trigger.post_window_ns));
  trigger_json.set("ringPackets", JsonValue::unsigned_integer(trigger.ring_packets));
  trigger_json.set("ringBytes", JsonValue::unsigned_integer(trigger.ring_bytes));
  trigger_json.set("onErrorEvents", JsonValue::boolean(trigger.on_error_events));
  JsonValue codes = JsonValue::array();
  for (const StatusCode code : trigger.error_codes) {
    codes.push_back(detail::string_json(status_code_name(code)));
  }
  trigger_json.set("errorCodes", std::move(codes));
  out.set("trigger", std::move(trigger_json));
  const recording::RecordingLimits& limits = policy.limits;
  JsonValue limits_json = JsonValue::object();
  limits_json.set("queueRecords", JsonValue::unsigned_integer(limits.queue_records));
  limits_json.set("queueBytes", JsonValue::unsigned_integer(limits.queue_bytes));
  limits_json.set("overflow", detail::string_json(recording::overflow_policy_name(limits.overflow)));
  limits_json.set("chunkBytes", JsonValue::unsigned_integer(limits.chunk_bytes));
  limits_json.set("chunkIntervalNs", JsonValue::integer(limits.chunk_interval_ns));
  limits_json.set("segmentBytes", JsonValue::unsigned_integer(limits.segment_bytes));
  limits_json.set("maxTotalBytes", JsonValue::unsigned_integer(limits.max_total_bytes));
  limits_json.set("diskFull",
                  detail::string_json(recording::disk_full_policy_name(limits.disk_full)));
  limits_json.set("maxSegments", JsonValue::unsigned_integer(limits.max_segments));
  limits_json.set("retentionNs", JsonValue::integer(limits.retention_ns));
  limits_json.set("writeBytesPerSecond", JsonValue::unsigned_integer(limits.write_bytes_per_second));
  out.set("limits", std::move(limits_json));
  out.set("redactMetadataKeys", strings_json(policy.redact_metadata_keys));
  out.set("compression", JsonValue::string("none"));
  out.set("encryption", JsonValue::string("none"));
  return out;
}

// Audit detail: "points Run:HeaderMetadata, Edge a.out->b.in:FullPayload; Continuous;
// capacity 0; disk full StopRecording".
std::string policy_summary(const recording::RecordingPolicy& policy) {
  std::string out = "points ";
  for (std::size_t i = 0; i < policy.points.size(); ++i) {
    const recording::RecordingPoint& point = policy.points[i];
    out += i == 0 ? "" : ", ";
    out += std::string(recording::point_kind_name(point.kind));
    const std::string where = point.kind == PointKind::Edge ? point.edge
                              : point.kind == PointKind::Phase
                                  ? std::string(phase_kind_name(point.phase))
                              : point.kind == PointKind::Run ? std::string()
                                                             : point.node + "." + point.port;
    if (!where.empty()) {
      out += " " + where;
    }
    if (!point.graph.empty()) {
      out += " of " + point.graph;
    }
    out += ":" + std::string(recording::record_level_name(point.level));
  }
  out += "; " + std::string(mode_name(policy.mode));
  if (policy.mode == RecordMode::Triggered) {
    out += " pre " + std::to_string(policy.trigger.pre_window_ns) + " ns post " +
           std::to_string(policy.trigger.post_window_ns) + " ns";
  }
  out += "; capacity " + std::to_string(policy.limits.max_total_bytes) + "; disk full " +
         std::string(recording::disk_full_policy_name(policy.limits.disk_full));
  return out;
}

RecordingInfo active_info(const detail::ControlCore& core) {
  const recording::RecorderStats stats = core.recorder_->stats();
  RecordingInfo info;
  info.active = true;
  info.name = core.recording_name_;
  info.directory = core.recorder_->directory();
  info.policy = core.recording_policy_;
  info.packets_recorded = stats.packets_recorded;
  info.packets_dropped = stats.packets_dropped;
  info.timeline_recorded = stats.timeline_recorded;
  info.bytes_written = stats.bytes_written;
  info.stop_reason = stats.stop_reason;
  return info;
}

// ---- Timeline ----

enum TimelineKind : std::uint8_t {
  kPacket = 0,
  kBarrier = 1,
  kError = 2,
  kConfig = 3,
  kPhase = 4,
  kOperation = 5,
  kEvent = 6,
  kMarker = 7,
  kTimelineKindCount = 8,
};

constexpr std::string_view kTimelineKindNames[kTimelineKindCount] = {
    "packet", "barrier", "error", "config", "phase", "operation", "event", "marker"};

constexpr std::uint32_t kind_bit(TimelineKind kind) {
  return 1U << static_cast<unsigned>(kind);
}

// The kind of a recorded entry and whether it carries an error.
struct Classified {
  TimelineKind kind = kEvent;
  bool error = false;
};

Classified classify(const recording::RecordingEntry& entry) {
  switch (entry.kind) {
    case recording::EntryKind::Packet:
      return {entry.packet.packet != nullptr &&
                      control_kind(*entry.packet.packet) == ControlKind::Barrier
                  ? kBarrier
                  : kPacket,
              false};
    case recording::EntryKind::Timeline: {
      const Event& event = entry.timeline.event;
      const bool error = !event.error.ok() || event.severity >= LogLevel::Error;
      if (entry.timeline.log) {
        return {error ? kError : kEvent, error};
      }
      switch (event.kind) {
        case EventKind::ConfigCommitted:
          return {kConfig, error};
        case EventKind::Operation:
          return {kOperation, error};
        case EventKind::RunPlan:
        case EventKind::RunStateChanged:
          return {kPhase, error};
        case EventKind::Checkpoint:
          return {kBarrier, error};
        default:
          return {error ? kError : kEvent, error};
      }
    }
    default:
      return {kMarker, false};
  }
}

JsonValue metadata_value_json(const MetadataValue& value) {
  if (const bool* flag = std::get_if<bool>(&value)) {
    return JsonValue::boolean(*flag);
  }
  if (const std::int64_t* number = std::get_if<std::int64_t>(&value)) {
    return JsonValue::integer(*number);
  }
  if (const double* real = std::get_if<double>(&value)) {
    return std::isfinite(*real) ? JsonValue::number(*real) : JsonValue::string(std::to_string(*real));
  }
  return JsonValue::string(std::get<std::string>(value));
}

JsonValue packet_entry_json(const recording::RecordedPacket& recorded) {
  JsonValue out = JsonValue::object();
  out.set("channel", JsonValue::unsigned_integer(recorded.channel));
  out.set("level", detail::string_json(recording::record_level_name(recorded.level)));
  out.set("degraded", JsonValue::boolean(recorded.degraded));
  out.set("payloadCount", JsonValue::unsigned_integer(recorded.payload_count));
  out.set("payloadBytes", JsonValue::unsigned_integer(recorded.payload_bytes));
  if (recorded.packet == nullptr) {
    return out;
  }
  const Packet& packet = *recorded.packet;
  const PacketHeader& header = packet.header();
  out.set("control", detail::string_json(control_kind_name(control_kind(packet))));
  out.set("packetId", JsonValue::unsigned_integer(header.packet_id));
  out.set("runId", JsonValue::unsigned_integer(header.run_id));
  out.set("graphRevision", JsonValue::unsigned_integer(header.graph_revision));
  out.set("configEpoch", JsonValue::unsigned_integer(header.config_epoch));
  out.set("membershipEpoch", JsonValue::unsigned_integer(header.membership_epoch));
  out.set("streamKey", JsonValue::unsigned_integer(header.stream_key));
  out.set("frame", JsonValue::unsigned_integer(header.sequence));
  out.set("eventTimeNs", JsonValue::integer(header.event_time_ns));
  out.set("ingestTimeNs", JsonValue::integer(header.ingest_time_ns));
  out.set("schemaId", JsonValue::unsigned_integer(header.schema_id));
  out.set("schemaVersion", JsonValue::unsigned_integer(header.schema_version));
  JsonValue metadata = JsonValue::object();
  for (const auto& [key, value] : packet.metadata().entries()) {
    metadata.set(key, metadata_value_json(value));
  }
  out.set("metadata", std::move(metadata));
  return out;
}

JsonValue entry_json(const ControlPlane& plane, const recording::RecordingEntry& entry,
                     const Classified& classified) {
  JsonValue out = JsonValue::object();
  out.set("sequence", JsonValue::unsigned_integer(entry.sequence));
  out.set("timeNs", JsonValue::integer(entry.time_ns));
  out.set("kind", detail::string_json(kTimelineKindNames[classified.kind]));
  out.set("error", JsonValue::boolean(classified.error));
  switch (entry.kind) {
    case recording::EntryKind::Packet:
      out.set("packet", packet_entry_json(entry.packet));
      break;
    case recording::EntryKind::Timeline: {
      out.set("log", JsonValue::boolean(entry.timeline.log));
      out.set("event", event_to_json(plane, entry.timeline.event));
      JsonValue details = JsonValue::object();
      for (const auto& [key, value] : entry.timeline.details) {
        details.set(key, JsonValue::string(value));
      }
      out.set("details", std::move(details));
      break;
    }
    case recording::EntryKind::Loss: {
      JsonValue loss = JsonValue::object();
      loss.set("channel", JsonValue::unsigned_integer(entry.loss.channel));
      loss.set("count", JsonValue::unsigned_integer(entry.loss.count));
      loss.set("reason", detail::string_json(recording::loss_reason_name(entry.loss.reason)));
      out.set("loss", std::move(loss));
      break;
    }
    case recording::EntryKind::Trigger: {
      JsonValue trigger = JsonValue::object();
      trigger.set("reason", JsonValue::string(entry.trigger.reason));
      trigger.set("windowFromNs", JsonValue::integer(entry.trigger.window_from_ns));
      trigger.set("windowToNs", JsonValue::integer(entry.trigger.window_to_ns));
      out.set("trigger", std::move(trigger));
      break;
    }
    case recording::EntryKind::Artifact: {
      const ArtifactInfo& info = entry.artifact;
      JsonValue artifact = JsonValue::object();
      artifact.set("id", JsonValue::unsigned_integer(info.id));
      artifact.set("name", JsonValue::string(info.name));
      artifact.set("type", JsonValue::string(info.type));
      artifact.set("runId", JsonValue::unsigned_integer(info.run_id));
      artifact.set("phase", detail::string_json(phase_kind_name(info.phase)));
      artifact.set("producer", JsonValue::string(info.producer_node));
      artifact.set("size", JsonValue::unsigned_integer(info.size));
      artifact.set("configEpoch", JsonValue::unsigned_integer(info.config_epoch));
      out.set("artifact", std::move(artifact));
      break;
    }
    case recording::EntryKind::LevelChange: {
      JsonValue change = JsonValue::object();
      change.set("level",
                 detail::string_json(recording::record_level_name(entry.level_change.level)));
      change.set("reason", JsonValue::string(entry.level_change.reason));
      out.set("levelChange", std::move(change));
      break;
    }
  }
  out.set("entry", detail::string_json(recording::entry_kind_name(entry.kind)));
  return detail::redact_json(plane, out);
}

JsonValue channel_json(const recording::RecordedChannel& channel) {
  JsonValue out = JsonValue::object();
  out.set("id", JsonValue::unsigned_integer(channel.id));
  out.set("point", JsonValue::unsigned_integer(channel.point));
  out.set("pointKind", detail::string_json(recording::point_kind_name(channel.point_kind)));
  out.set("level", detail::string_json(recording::record_level_name(channel.level)));
  out.set("graph", JsonValue::string(channel.graph));
  out.set("graphRevision", JsonValue::unsigned_integer(channel.graph_revision));
  out.set("phase", channel.phase.has_value() ? detail::string_json(phase_kind_name(*channel.phase))
                                             : JsonValue::null());
  out.set("planRunId", JsonValue::unsigned_integer(channel.plan_run_id));
  out.set("edge", JsonValue::string(channel.edge));
  out.set("fromNode", JsonValue::string(channel.from_node));
  out.set("fromPort", JsonValue::string(channel.from_port));
  out.set("toNode", JsonValue::string(channel.to_node));
  out.set("toPort", JsonValue::string(channel.to_port));
  return out;
}

JsonValue header_json(const ControlPlane& plane, const std::string& name,
                      const recording::RecordingReader& reader, bool active) {
  const recording::RecordingInfo& info = reader.info();
  JsonValue out = JsonValue::object();
  out.set("name", JsonValue::string(name));
  out.set("active", JsonValue::boolean(active));
  out.set("format", JsonValue::string(std::to_string(info.format_major) + "." +
                                      std::to_string(info.format_minor)));
  out.set("truncated", JsonValue::boolean(info.truncated));
  out.set("segments", JsonValue::unsigned_integer(info.segments.size()));
  out.set("chunks", JsonValue::unsigned_integer(info.chunks.size()));
  out.set("entries", JsonValue::unsigned_integer(info.entries));
  out.set("packets", JsonValue::unsigned_integer(info.packets));
  out.set("firstSequence", JsonValue::unsigned_integer(info.first_sequence));
  out.set("lastSequence", JsonValue::unsigned_integer(info.last_sequence));
  out.set("minTimeNs", JsonValue::integer(info.min_time_ns));
  out.set("maxTimeNs", JsonValue::integer(info.max_time_ns));
  JsonValue clock = JsonValue::null();
  if (!info.clock_syncs.empty()) {
    clock = JsonValue::object();
    clock.set("steadyNs", JsonValue::integer(info.clock_syncs.front().steady_ns));
    clock.set("systemNs", JsonValue::integer(info.clock_syncs.front().system_ns));
  }
  out.set("clockSync", std::move(clock));
  JsonValue metadata = JsonValue::object();
  for (const auto& [key, value] : info.metadata) {
    metadata.set(key, JsonValue::string(value));
  }
  out.set("metadata", detail::redact_json(plane, metadata));
  JsonValue statistics = JsonValue::object();
  for (const auto& [key, value] : info.statistics) {
    statistics.set(key, JsonValue::unsigned_integer(value));
  }
  out.set("statistics", std::move(statistics));
  JsonValue graphs = JsonValue::array();
  for (const recording::RecordedGraph& graph : info.graphs) {
    JsonValue item = JsonValue::object();
    item.set("name", JsonValue::string(graph.name));
    item.set("revision", JsonValue::unsigned_integer(graph.revision));
    item.set("nodes", JsonValue::unsigned_integer(graph.nodes.size()));
    item.set("edges", JsonValue::unsigned_integer(graph.edges.size()));
    graphs.push_back(std::move(item));
  }
  out.set("graphs", std::move(graphs));
  JsonValue plans = JsonValue::array();
  for (const recording::RecordedPlan& plan : info.plans) {
    JsonValue item = JsonValue::object();
    item.set("name", JsonValue::string(plan.name));
    item.set("revision", JsonValue::unsigned_integer(plan.revision));
    plans.push_back(std::move(item));
  }
  out.set("plans", std::move(plans));
  JsonValue channels = JsonValue::array();
  for (const recording::RecordedChannel& channel : info.channels) {
    channels.push_back(channel_json(channel));
  }
  out.set("channels", std::move(channels));
  return out;
}

// Overview of [from, to] in `bins` bins: packets and other entries per bin, spread over
// each chunk's time range in proportion (an estimate from the index; no chunk is read).
JsonValue overview_json(const recording::RecordingInfo& info, std::int64_t from, std::int64_t to,
                        std::size_t bins) {
  const std::int64_t lo = std::max(from, info.min_time_ns);
  const std::int64_t hi = std::min(to, info.max_time_ns);
  JsonValue out = JsonValue::object();
  out.set("fromNs", JsonValue::integer(lo));
  out.set("toNs", JsonValue::integer(hi));
  std::vector<double> packets(bins, 0.0);
  std::vector<double> others(bins, 0.0);
  if (bins > 0 && info.entries > 0 && lo <= hi) {
    const double span = static_cast<double>(hi - lo) + 1.0;
    const double width = span / static_cast<double>(bins);
    const auto bin_of = [&](double t) {
      const double index = std::floor((t - static_cast<double>(lo)) / width);
      return static_cast<std::size_t>(std::clamp(index, 0.0, static_cast<double>(bins - 1)));
    };
    for (const recording::ChunkInfo& chunk : info.chunks) {
      if (chunk.max_time_ns < lo || chunk.min_time_ns > hi) {
        continue;
      }
      const double c0 = static_cast<double>(chunk.min_time_ns);
      const double c1 = static_cast<double>(chunk.max_time_ns) + 1.0;
      const double chunk_span = c1 - c0;
      const double chunk_packets = chunk.packets;
      const double chunk_others = static_cast<double>(chunk.entries - chunk.packets);
      const std::size_t first = bin_of(std::max(c0, static_cast<double>(lo)));
      const std::size_t last = bin_of(std::min(c1 - 1.0, static_cast<double>(hi)));
      for (std::size_t b = first; b <= last; ++b) {
        const double b0 = static_cast<double>(lo) + (static_cast<double>(b) * width);
        const double overlap = std::min(c1, b0 + width) - std::max(c0, b0);
        const double share = chunk_span > 0.0 ? std::max(0.0, overlap) / chunk_span : 1.0;
        packets[b] += chunk_packets * share;
        others[b] += chunk_others * share;
      }
    }
  }
  JsonValue packet_bins = JsonValue::array();
  JsonValue other_bins = JsonValue::array();
  for (std::size_t b = 0; b < bins; ++b) {
    packet_bins.push_back(JsonValue::unsigned_integer(static_cast<std::uint64_t>(std::llround(packets[b]))));
    other_bins.push_back(JsonValue::unsigned_integer(static_cast<std::uint64_t>(std::llround(others[b]))));
  }
  out.set("packets", std::move(packet_bins));
  out.set("other", std::move(other_bins));
  return out;
}

#endif  // FE_CONTROL_RECORDING

}  // namespace

namespace detail {

RecordingInfo ControlCore::recording_info() const {
  const std::scoped_lock lock(recording_mutex_);
#ifdef FE_CONTROL_RECORDING
  if (recording_active_ && recorder_ != nullptr) {
    return active_info(*this);
  }
#endif
  return last_recording_;
}

}  // namespace detail

Status ControlPlane::start_recording(const Principal& caller, const RecordingRequest& request) {
  constexpr std::string_view kAction = "recording.start";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, kAction));
  const std::string target = "recording " + request.directory;
#ifdef FE_CONTROL_RECORDING
  Result<recording::RecordingPolicy> policy = parse_policy(request.policy, request.level);
  const std::string detail =
      policy.ok() ? policy_summary(*policy) : "level " + request.level + "; invalid policy";
  const std::scoped_lock lock(core_->recording_mutex_);
  if (core_->recording_active_) {
    return core_->audit(
        caller, AuditClass::Debug, kAction, target,
        failed_precondition_error("a recording is active (" + core_->recorder_->directory() + ")"),
        detail);
  }
  const std::string& root = core_->options_.recording_root;
  if (!root.empty() && !detail::valid_name(request.directory)) {
    return core_->audit(caller, AuditClass::Debug, kAction, target,
                        invalid_argument_error("recording directory must be a name under the "
                                               "recording root, not a path"),
                        detail);
  }
  if (!policy.ok()) {
    return core_->audit(caller, AuditClass::Debug, kAction, target, policy.status(), detail);
  }
  policy->directory = root.empty() ? request.directory : root + "/" + request.directory;
  JsonValue canonical = policy_json(*policy);
  recording::RecorderOptions recorder_options;
  // LogRing already forwards every record to the configured sink.
  recorder_options.forward_log_sink = &core_->null_sink_;
  Result<std::unique_ptr<recording::Recorder>> recorder =
      recording::Recorder::create(std::move(policy).value(), recorder_options);
  Status status = recorder.ok() ? (*recorder)->attach(*core_->engine_) : recorder.status();
  if (status.ok()) {
    core_->recorder_ = std::move(recorder).value();
    core_->recording_active_ = true;
    core_->recording_name_ = request.directory;
    core_->recording_policy_ = std::move(canonical);
    core_->tap_.set(core_->recorder_->tap());
    core_->logs_.set_recording_sink(core_->recorder_->log_sink());
  } else if (recorder.ok()) {
    (void)(*recorder)->stop();
  }
  return core_->audit(caller, AuditClass::Debug, kAction, target, status, detail);
#else
  return core_->audit(caller, AuditClass::Debug, kAction, target, not_built(),
                      "level " + request.level);
#endif
}

Result<RecordingInfo> ControlPlane::stop_recording(const Principal& caller) {
  constexpr std::string_view kAction = "recording.stop";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, kAction));
#ifdef FE_CONTROL_RECORDING
  RecordingInfo info;
  {
    const std::scoped_lock lock(core_->recording_mutex_);
    if (!core_->recording_active_) {
      return core_->audit(caller, AuditClass::Debug, kAction, "recording",
                          failed_precondition_error("no recording is active"));
    }
    core_->tap_.set(nullptr);
    core_->logs_.set_recording_sink(nullptr);
    const Status stopped = core_->recorder_->stop();
    info = active_info(*core_);
    info.active = false;
    info.stop_reason = stopped;
    core_->recording_active_ = false;
    core_->last_recording_ = info;
  }
  (void)core_->audit(caller, AuditClass::Debug, kAction, "recording " + info.name, {},
                     std::to_string(info.packets_recorded) + " packets");
  return info;
#else
  return core_->audit(caller, AuditClass::Debug, kAction, "recording",
                      failed_precondition_error("no recording is active"));
#endif
}

Result<RecordingInfo> ControlPlane::recording(const Principal& caller) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "recording.status"));
  return core_->recording_info();
}

Result<JsonValue> ControlPlane::validate_recording_policy(const Principal& caller,
                                                          const JsonValue& policy,
                                                          const std::string& level) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "recording.validate"));
#ifdef FE_CONTROL_RECORDING
  FE_ASSIGN_OR_RETURN(recording::RecordingPolicy parsed, parse_policy(policy, level));
  parsed.directory = "validate";
  FE_RETURN_IF_ERROR(recording::validate_policy(parsed));
  return policy_json(parsed);
#else
  (void)policy;
  (void)level;
  return not_built();
#endif
}

Result<std::vector<RecordingListing>> ControlPlane::recordings(const Principal& caller) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "recordings.list"));
  std::vector<RecordingListing> out;
  const std::string& root = core_->options_.recording_root;
  if (root.empty()) {
    return out;
  }
  std::string active;
  {
    const std::scoped_lock lock(core_->recording_mutex_);
    if (core_->recording_active_) {
      active = core_->recording_name_;
    }
  }
  namespace fs = std::filesystem;
  std::error_code error;
  for (fs::directory_iterator it(root, error), end; !error && it != end; it.increment(error)) {
    const std::string name = it->path().filename().string();
    if (!it->is_directory(error) || !detail::valid_name(name)) {
      continue;
    }
    RecordingListing listing;
    listing.name = name;
    listing.active = name == active;
    for (fs::directory_iterator file(it->path(), error), last; !error && file != last;
         file.increment(error)) {
      if (file->path().extension() == ".ferec") {
        ++listing.segments;
        const std::uintmax_t size = file->file_size(error);
        listing.bytes += error ? 0 : static_cast<std::uint64_t>(size);
        error.clear();
      }
    }
    error.clear();
    out.push_back(std::move(listing));
  }
  std::sort(out.begin(), out.end(), [](const RecordingListing& a, const RecordingListing& b) {
    return a.name < b.name;
  });
  return out;
}

Result<JsonValue> ControlPlane::recording_timeline(const Principal& caller,
                                                   const TimelineQuery& query) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "recording.timeline"));
#ifdef FE_CONTROL_RECORDING
  if (query.limit == 0 || query.limit > kMaxTimelinePage) {
    return invalid_argument_error("limit must be 1.." + std::to_string(kMaxTimelinePage));
  }
  if (query.buckets > kMaxTimelineBuckets) {
    return invalid_argument_error("buckets must be at most " +
                                  std::to_string(kMaxTimelineBuckets));
  }
  if (query.from_time_ns > query.to_time_ns) {
    return invalid_argument_error("fromTimeNs is after toTimeNs");
  }
  std::uint32_t mask = 0;
  for (const std::string& kind : query.kinds) {
    const auto* found = std::find(std::begin(kTimelineKindNames), std::end(kTimelineKindNames), kind);
    if (found == std::end(kTimelineKindNames)) {
      return invalid_argument_error("unknown timeline kind '" + kind +
                                    "' (packet, barrier, error, config, phase, operation, "
                                    "event, marker)");
    }
    mask |= 1U << static_cast<unsigned>(found - std::begin(kTimelineKindNames));
  }
  if (mask == 0) {
    mask = (1U << kTimelineKindCount) - 1U;
  }
  // Resolve the recording: a name under the root (never a path from a remote caller).
  std::string name = query.recording;
  std::string path;
  std::string active_directory;
  {
    const std::scoped_lock lock(core_->recording_mutex_);
    if (core_->recording_active_) {
      active_directory = core_->recorder_->directory();
    }
    if (name.empty()) {
      const RecordingInfo last =
          core_->recording_active_ ? active_info(*core_) : core_->last_recording_;
      if (last.directory.empty()) {
        return not_found_error("no recording has been made");
      }
      name = last.name;
      path = last.directory;
    }
  }
  const std::string& root = core_->options_.recording_root;
  if (path.empty()) {
    if (!root.empty() && !detail::valid_name(name)) {
      return invalid_argument_error("recording must be a name under the recording root");
    }
    path = root.empty() ? name : root + "/" + name;
  }
  FE_ASSIGN_OR_RETURN(const std::unique_ptr<recording::RecordingReader> reader,
                      recording::RecordingReader::open(path));
  const recording::RecordingInfo& info = reader->info();

  recording::ReadQuery read;
  read.from_time_ns = query.from_time_ns;
  read.to_time_ns = query.to_time_ns;
  read.from_sequence = query.after == std::numeric_limits<std::uint64_t>::max()
                           ? query.after
                           : query.after + 1;
  read.packets = (mask & (kind_bit(kPacket) | kind_bit(kBarrier))) != 0;
  read.timeline = (mask & ~(kind_bit(kPacket) | kind_bit(kMarker))) != 0;
  read.markers = (mask & kind_bit(kMarker)) != 0;
  recording::RecordingCursor cursor = reader->cursor(read);
  JsonValue entries = JsonValue::array();
  std::size_t matched = 0;
  std::size_t scanned = 0;
  std::uint64_t last_sequence = query.after;
  bool complete = query.after == std::numeric_limits<std::uint64_t>::max();
  recording::RecordingEntry entry;
  while (!complete && matched < query.limit && scanned < kTimelineScanLimit) {
    FE_ASSIGN_OR_RETURN(const bool more, cursor.next(entry));
    if (!more) {
      complete = true;
      break;
    }
    ++scanned;
    last_sequence = entry.sequence;
    const Classified classified = classify(entry);
    const bool wanted = (mask & kind_bit(classified.kind)) != 0 ||
                        (classified.error && (mask & kind_bit(kError)) != 0);
    if (wanted) {
      entries.push_back(entry_json(*this, entry, classified));
      ++matched;
    }
  }
  if (!complete && last_sequence >= info.last_sequence && info.entries > 0 && !info.truncated &&
      active_directory != path) {
    complete = true;  // The last entry of a closed recording was the last one read.
  }
  JsonValue out = JsonValue::object();
  out.set("recording", header_json(*this, name, *reader, path == active_directory));
  out.set("entries", std::move(entries));
  out.set("next", complete ? JsonValue::null() : JsonValue::unsigned_integer(last_sequence));
  out.set("complete", JsonValue::boolean(complete));
  out.set("scanned", JsonValue::unsigned_integer(scanned));
  out.set("overview", query.buckets > 0 ? overview_json(info, query.from_time_ns,
                                                        query.to_time_ns, query.buckets)
                                        : JsonValue::null());
  return out;
#else
  (void)query;
  return not_built();
#endif
}

}  // namespace fe::control
