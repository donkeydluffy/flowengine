// ControlPlane recording control (FR-REC-001..007, FR-WEB-060/061): the recording policy in
// its JSON form, start and stop, the recordings under the recording root, and timeline
// pages read through flowengine/recording/reader.h, and version comparison of published graph
// revisions on a recording (flowengine/recording/compare.h). Without fe_recording every call
// that needs a recorder or a reader is Unimplemented.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <iterator>
#include <limits>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/control/commands.h"
#include "flowengine/control/control.h"
#include "flowengine/control/repro.h"
#include "flowengine/debug.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#include "control/control_core.h"
#include "control/json_forms.h"

#ifdef FE_CONTROL_RECORDING
#include "flowengine/recording/compare.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/recording/replay.h"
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
      *status_ =
          invalid_argument_error("recording policy: " + path_ + std::string(key) + " " + message);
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
static_assert(static_cast<std::size_t>(StatusCode::RequiresNewGraphRevision) + 1 ==
                  kStatusCodeCount,
              "kStatusCodeCount must cover every StatusCode");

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

void parse_points(Reader& root, Status& status, RecordLevel default_level,
                  std::vector<recording::RecordingPoint>& out) {
  const JsonValue::Array* points = root.array("points");
  if (points == nullptr) {
    return;
  }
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
    out.push_back(std::move(point));
  }
}

// Unimplemented for an expression (FR-REC-003: not implemented by the engine).
Status parse_filter(Reader& root, Status& status, recording::RecordFilter& filter) {
  Reader in(root.member("filter"), "filter.", status);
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
    return {StatusCode::Unimplemented,
            "recording policy: expression filters are not implemented (FR-REC-003)"};
  }
  return {};
}

void parse_trigger(Reader& root, Status& status, recording::TriggerOptions& trigger) {
  Reader in(root.member("trigger"), "trigger.", status);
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

// limits.maxTotalBytes: a number of bytes (>= 1) or "unbounded" (FR-REC-005: required).
void parse_capacity(Reader& in, std::uint64_t& capacity) {
  const JsonValue* found = in.member("maxTotalBytes");
  if (found != nullptr && found->is_string()) {
    if (found->as_string() != "unbounded") {
      in.fail_member("maxTotalBytes", "must be a number of bytes or \"unbounded\"");
      return;
    }
    capacity = recording::kUnboundedCapacity;
    return;
  }
  in.unsigned_value("maxTotalBytes", capacity);
  if (found != nullptr && capacity == 0) {
    in.fail_member("maxTotalBytes", "must be at least 1 (or \"unbounded\")");
  }
}

void parse_limits(Reader& root, Status& status, recording::RecordingLimits& limits) {
  Reader in(root.member("limits"), "limits.", status);
  in.unsigned_value("queueRecords", limits.queue_records);
  in.unsigned_value("queueBytes", limits.queue_bytes);
  in.enumeration("overflow", kOverflowCount, recording::overflow_policy_name, limits.overflow);
  in.unsigned_value("chunkBytes", limits.chunk_bytes);
  in.integer("chunkIntervalNs", limits.chunk_interval_ns);
  in.unsigned_value("segmentBytes", limits.segment_bytes);
  parse_capacity(in, limits.max_total_bytes);
  in.enumeration("diskFull", kDiskFullCount, recording::disk_full_policy_name, limits.disk_full);
  in.unsigned_value("maxSegments", limits.max_segments);
  in.integer("retentionNs", limits.retention_ns);
  in.unsigned_value("writeBytesPerSecond", limits.write_bytes_per_second);
  in.finish();
}

// compression: "none" or a codec shipped with the SDK ("fe.lz"); encryption: Unimplemented for
// anything but "none" (FR-REC-005: no encryption codec ships with this release).
Status parse_codecs(Reader& root, Status& status, recording::RecordingPolicy& policy) {
  std::string compression;
  root.string("compression", compression);
  if (compression == kLzCodecName) {
    policy.compression = recording::lz_chunk_codec();
  } else if (!compression.empty() && compression != "none") {
    root.fail_member("compression", "'" + compression + "' is not a codec of this SDK (none, " +
                                        std::string(kLzCodecName) + ")");
  }
  std::string encryption;
  root.string("encryption", encryption);
  if (status.ok() && !encryption.empty() && encryption != "none") {
    return {StatusCode::Unimplemented,
            "recording policy: no encryption codec ships with this release (FR-REC-005); \"" +
                encryption + "\" is not available"};
  }
  return {};
}

// The default points: every packet of every graph at `level`, the timeline and artifact
// manifests.
std::vector<recording::RecordingPoint> default_points(RecordLevel level) {
  std::vector<recording::RecordingPoint> points;
  for (const RecordLevel point_level :
       {level, RecordLevel::Timeline, RecordLevel::ArtifactManifest}) {
    recording::RecordingPoint point;
    point.kind = PointKind::Run;
    point.level = point_level;
    points.push_back(point);
  }
  return points;
}

// The policy of a RecordingRequest (directory left empty). Without `points`: every packet of
// every graph at `level`, the timeline and artifact manifests. The capacity is required
// (FR-REC-005), so a request needs a policy.
Result<recording::RecordingPolicy> parse_policy(const JsonValue& policy, const std::string& level) {
  FE_ASSIGN_OR_RETURN(const RecordLevel default_level, packet_level(level));
  recording::RecordingPolicy out;
  if (policy.is_null()) {
    return invalid_argument_error(
        "recording policy: required for its capacity: give at least {\"limits\": "
        "{\"maxTotalBytes\": <bytes> or \"unbounded\"}} (FR-REC-005)");
  }
  Status status;
  Reader root(&policy, "", status);
  const bool has_points =
      policy.is_object() && policy.find("points") != nullptr && !policy.find("points")->is_null();
  parse_points(root, status, default_level, out.points);
  if (!has_points) {
    out.points = default_points(default_level);
  }
  FE_RETURN_IF_ERROR(parse_filter(root, status, out.filter));
  root.boolean("recordControl", out.record_control);
  root.enumeration("mode", kModeCount, mode_name, out.mode);
  parse_trigger(root, status, out.trigger);
  parse_limits(root, status, out.limits);
  root.strings("redactMetadataKeys", out.redact_metadata_keys);
  FE_RETURN_IF_ERROR(parse_codecs(root, status, out));
  root.finish();
  FE_RETURN_IF_ERROR(status);
  if (out.limits.max_total_bytes == 0) {
    return invalid_argument_error(
        "recording policy: limits.maxTotalBytes is required: a capacity in bytes, or "
        "\"unbounded\" (FR-REC-005)");
  }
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
  limits_json.set("overflow",
                  detail::string_json(recording::overflow_policy_name(limits.overflow)));
  limits_json.set("chunkBytes", JsonValue::unsigned_integer(limits.chunk_bytes));
  limits_json.set("chunkIntervalNs", JsonValue::integer(limits.chunk_interval_ns));
  limits_json.set("segmentBytes", JsonValue::unsigned_integer(limits.segment_bytes));
  limits_json.set("maxTotalBytes", limits.max_total_bytes == recording::kUnboundedCapacity
                                       ? JsonValue::string("unbounded")
                                       : JsonValue::unsigned_integer(limits.max_total_bytes));
  limits_json.set("diskFull",
                  detail::string_json(recording::disk_full_policy_name(limits.disk_full)));
  limits_json.set("maxSegments", JsonValue::unsigned_integer(limits.max_segments));
  limits_json.set("retentionNs", JsonValue::integer(limits.retention_ns));
  limits_json.set("writeBytesPerSecond",
                  JsonValue::unsigned_integer(limits.write_bytes_per_second));
  out.set("limits", std::move(limits_json));
  out.set("redactMetadataKeys", strings_json(policy.redact_metadata_keys));
  out.set("compression",
          JsonValue::string(policy.compression != nullptr ? std::string(policy.compression->name())
                                                          : "none"));
  out.set("encryption", JsonValue::string("none"));
  return out;
}

// Where a point observes: the edge, the phase, "node.port", or nothing for a whole run.
std::string point_where(const recording::RecordingPoint& point) {
  switch (point.kind) {
    case PointKind::Edge:
      return point.edge;
    case PointKind::Phase:
      return std::string(phase_kind_name(point.phase));
    case PointKind::Run:
      return {};
    default:
      return point.node + "." + point.port;
  }
}

// Audit detail: "points Run:HeaderMetadata, Edge a.out->b.in:FullPayload; Continuous;
// capacity 1048576; disk full StopRecording; compression fe.lz".
std::string policy_summary(const recording::RecordingPolicy& policy) {
  std::string out = "points ";
  for (std::size_t i = 0; i < policy.points.size(); ++i) {
    const recording::RecordingPoint& point = policy.points[i];
    out += i == 0 ? "" : ", ";
    out += std::string(recording::point_kind_name(point.kind));
    const std::string where = point_where(point);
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
  const std::uint64_t capacity = policy.limits.max_total_bytes;
  out += "; capacity " +
         (capacity == recording::kUnboundedCapacity ? std::string("unbounded")
                                                    : std::to_string(capacity)) +
         "; disk full " + std::string(recording::disk_full_policy_name(policy.limits.disk_full));
  if (policy.compression != nullptr) {
    out += "; compression " + std::string(policy.compression->name());
  }
  return out;
}

// The recording held by the control plane. `active` is false once the recorder stopped by
// itself (overflow, disk full, write error); stop_reason then says why.
RecordingInfo active_info(const detail::ControlCore& core) {
  const recording::RecorderStats stats = core.recorder_->stats();
  RecordingInfo info;
  info.active = stats.state == recording::RecorderState::Recording;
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

// Stops the held recorder and keeps its final state as the last recording (recording_mutex_
// held, a recording held).
RecordingInfo finish_recording(detail::ControlCore& core) {
  core.tap_.set(nullptr);
  core.logs_.set_recording_sink(nullptr);
  const Status stopped = core.recorder_->stop();
  RecordingInfo info = active_info(core);
  info.active = false;
  info.stop_reason = stopped;
  core.recording_active_ = false;
  core.last_recording_ = info;
  return info;
}

// ---- Timeline ----

enum class TimelineKind : std::uint8_t {
  Packet = 0,
  Barrier = 1,
  Error = 2,
  Config = 3,
  Phase = 4,
  Operation = 5,
  Event = 6,
  Marker = 7,
  Debug = 8,
};

constexpr std::size_t kTimelineKindCount = 9;

constexpr std::array<std::string_view, kTimelineKindCount> kTimelineKindNames = {
    "packet", "barrier", "error", "config", "phase", "operation", "event", "marker", "debug"};

constexpr std::uint32_t kind_bit(TimelineKind kind) {
  return 1U << static_cast<unsigned>(kind);
}

// The kind of a recorded entry and whether it carries an error.
struct Classified {
  TimelineKind kind = TimelineKind::Event;
  bool error = false;
};

Classified classify(const recording::RecordingEntry& entry) {
  switch (entry.kind) {
    case recording::EntryKind::Packet:
      return {entry.packet.packet != nullptr &&
                      control_kind(*entry.packet.packet) == ControlKind::Barrier
                  ? TimelineKind::Barrier
                  : TimelineKind::Packet,
              false};
    case recording::EntryKind::Timeline: {
      const Event& event = entry.timeline.event;
      const bool error = !event.error.ok() || event.severity >= LogLevel::Error;
      if (entry.timeline.log) {
        return {error ? TimelineKind::Error : TimelineKind::Event, error};
      }
      switch (event.kind) {
        case EventKind::ConfigCommitted:
          return {TimelineKind::Config, error};
        case EventKind::Operation:
          return {TimelineKind::Operation, error};
        case EventKind::RunPlan:
        case EventKind::RunStateChanged:
          return {TimelineKind::Phase, error};
        case EventKind::Checkpoint:
          return {TimelineKind::Barrier, error};
        default:
          return {error ? TimelineKind::Error : TimelineKind::Event, error};
      }
    }
    case recording::EntryKind::Debug:
      return {TimelineKind::Debug, false};
    default:
      return {TimelineKind::Marker, false};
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
    return std::isfinite(*real) ? JsonValue::number(*real)
                                : JsonValue::string(std::to_string(*real));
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
  out.set("kind",
          detail::string_json(kTimelineKindNames[static_cast<std::size_t>(classified.kind)]));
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
      if (info.freeze.has_value()) {
        artifact.set("membershipEpoch", JsonValue::unsigned_integer(info.freeze->membership_epoch));
      }
      out.set("artifact", std::move(artifact));
      break;
    }
    case recording::EntryKind::Debug: {
      const recording::DebugRecord& record = entry.debug;
      JsonValue debug = JsonValue::object();
      debug.set("action", detail::string_json(debug_action_name(record.action)));
      debug.set("engineSequence", JsonValue::unsigned_integer(record.engine_sequence));
      debug.set("wallTimeNs", JsonValue::integer(record.wall_time_ns));
      debug.set("runId", JsonValue::unsigned_integer(record.run_id));
      debug.set("planRunId", JsonValue::unsigned_integer(record.plan_run_id));
      debug.set("phase", record.phase.has_value()
                             ? detail::string_json(phase_kind_name(*record.phase))
                             : JsonValue::null());
      debug.set("graph", JsonValue::string(record.graph));
      debug.set("node", JsonValue::string(record.node));
      debug.set("edge", JsonValue::string(record.edge));
      debug.set("stop", JsonValue::unsigned_integer(record.stop));
      debug.set("breakpoint", JsonValue::unsigned_integer(record.breakpoint));
      debug.set("point", detail::string_json(stop_point_name(record.point)));
      debug.set("step", record.step.has_value() ? detail::string_json(step_kind_name(*record.step))
                                                : JsonValue::null());
      debug.set("packetId", record.has_packet ? JsonValue::unsigned_integer(record.packet_id)
                                              : JsonValue::null());
      debug.set("message", JsonValue::string(record.message));
      out.set("debug", std::move(debug));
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
  JsonValue memberships = JsonValue::array();
  for (const recording::RecordedMembership& membership : info.memberships) {
    JsonValue item = JsonValue::object();
    item.set("graph", JsonValue::string(membership.graph));
    item.set("revision", JsonValue::unsigned_integer(membership.graph_revision));
    item.set("planRunId", JsonValue::unsigned_integer(membership.plan_run_id));
    item.set("phase", membership.phase.has_value()
                          ? detail::string_json(phase_kind_name(*membership.phase))
                          : JsonValue::null());
    item.set("membershipEpoch", JsonValue::unsigned_integer(membership.membership_epoch));
    item.set("timeNs", JsonValue::integer(membership.time_ns));
    memberships.push_back(std::move(item));
  }
  out.set("memberships", std::move(memberships));
  JsonValue sources = JsonValue::array();
  for (const recording::RecordedGraphSource& source : info.sources) {
    JsonValue item = JsonValue::object();
    item.set("graph", JsonValue::string(source.graph));
    item.set("revision", JsonValue::unsigned_integer(source.graph_revision));
    item.set("sourceRevision", JsonValue::unsigned_integer(source.source_revision));
    item.set("membershipEpoch", JsonValue::unsigned_integer(source.membership_epoch));
    sources.push_back(std::move(item));
  }
  out.set("sources", std::move(sources));
  JsonValue codecs = JsonValue::array();
  for (const recording::RecordedCodec& codec : info.codecs) {
    JsonValue item = JsonValue::object();
    item.set("id", JsonValue::unsigned_integer(codec.id));
    item.set("role", JsonValue::string(codec.encryption ? "encryption" : "compression"));
    item.set("name", JsonValue::string(codec.name));
    item.set("version", JsonValue::unsigned_integer(codec.version));
    codecs.push_back(std::move(item));
  }
  out.set("codecs", std::move(codecs));
  JsonValue channels = JsonValue::array();
  for (const recording::RecordedChannel& channel : info.channels) {
    channels.push_back(channel_json(channel));
  }
  out.set("channels", std::move(channels));
  return out;
}

// Overview of [from, to] in `bins` bins: packets and other entries per bin, spread over
// each chunk's time range in proportion (an estimate from the index; no chunk is read).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the window, then the bins.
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
      const auto c0 = static_cast<double>(chunk.min_time_ns);
      const double c1 = static_cast<double>(chunk.max_time_ns) + 1.0;
      const double chunk_span = c1 - c0;
      const double chunk_packets = chunk.packets;
      const auto chunk_others = static_cast<double>(chunk.entries - chunk.packets);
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
    packet_bins.push_back(
        JsonValue::unsigned_integer(static_cast<std::uint64_t>(std::llround(packets[b]))));
    other_bins.push_back(
        JsonValue::unsigned_integer(static_cast<std::uint64_t>(std::llround(others[b]))));
  }
  out.set("packets", std::move(packet_bins));
  out.set("other", std::move(other_bins));
  return out;
}

struct Target {
  std::string name;
  std::string path;
  // The active recording's directory (empty = none).
  std::string active_directory;
};

// What a recording the caller may not read answers: the same as one that does not exist, so
// nothing tells it does (`requested` empty = the last recording).
Status no_recording(const std::string& requested, const std::string& name) {
  return requested.empty() ? not_found_error("no recording has been made")
                           : not_found_error("no recording '" + name + "'");
}

Result<Target> resolve_recording(detail::ControlCore& core, const std::string& requested);

// A revision replay.compare replays: published, of a graph the caller may read.
Status published_and_readable(detail::ControlCore& core, const Principal& caller,
                              const RevisionRef& ref) {
  if (ref.revision == kDraft) {
    return invalid_argument_error("graph '" + ref.graph + "': compare published revisions");
  }
  return core.check_document(caller, Permission::Read, "replay.compare", text::DocumentKind::Graph,
                             ref.graph);
}

// A revision replay.compare replays, loaded as deployments load it, when the caller may read it
// and every subgraph it uses; `revision` gets its number.
Result<GraphRevision> load_compared(detail::ControlCore& core, const Principal& caller,
                                    const RevisionRef& ref, std::uint64_t& revision) {
  FE_RETURN_IF_ERROR(published_and_readable(core, caller, ref));
  FE_ASSIGN_OR_RETURN(
      const std::string json,
      core.repository_.get(text::DocumentKind::Graph, ref.graph, ref.revision, &revision));
  FE_ASSIGN_OR_RETURN(GraphRevision graph, text::load_graph(json, core.load_options()));
  FE_RETURN_IF_ERROR(core.check_subgraphs(caller, "replay.compare", graph));
  return graph;
}

// The text of revision `revision` of the graph of a repro bundle, when the caller may read it
// and the profile and run config it names.
Result<std::string> repro_graph(detail::ControlCore& core, const Principal& caller,
                                const ReproBundleRequest& request, const std::string& graph,
                                std::uint64_t revision) {
  FE_RETURN_IF_ERROR(core.check_readable(caller, "debug.repro",
                                         {{text::DocumentKind::Graph, &graph},
                                          {text::DocumentKind::Deployment, &request.profile},
                                          {text::DocumentKind::RunConfig, &request.run_config}}));
  return core.repository_.get(text::DocumentKind::Graph, graph, revision);
}

// resolve_recording() when `caller` holds `permission` on the recording (ControlCore::
// check_resource(); one it may not read answers as if it did not exist).
// NOLINTBEGIN(bugprone-easily-swappable-parameters): action, audit target, requested name.
Result<Target> resolve_for(detail::ControlCore& core, const Principal& caller,
                           Permission permission, std::string_view action,
                           const std::string& target, const std::string& requested) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  FE_ASSIGN_OR_RETURN(Target where, resolve_recording(core, requested));
  const Status missing = no_recording(requested, where.name);
  FE_RETURN_IF_ERROR(core.check_resource(caller, permission, action, target,
                                         ResourceKind::Recording, where.name, missing));
  if (!principal_allows(caller, Permission::Read)) {
    // A recording holds the timeline, events and logs of every deployment and Run that was
    // running while it was active, not only of those it lists: reading its contents needs read
    // on every resource.
    (void)core.audit(caller, AuditClass::Access, action, target, missing,
                     "reading a recording's contents needs read on every resource");
    return missing;
  }
  return where;
}

// The recording a timeline query reads: a name under the root (never a path from a remote
// caller), or the active or last recording.
Result<Target> resolve_recording(detail::ControlCore& core, const std::string& requested) {
  Target target;
  target.name = requested;
  {
    const std::scoped_lock lock(core.recording_mutex_);
    if (core.recording_active_) {
      target.active_directory = core.recorder_->directory();
    }
    if (requested.empty()) {
      const RecordingInfo last = core.recording_active_ ? active_info(core) : core.last_recording_;
      if (last.directory.empty()) {
        return not_found_error("no recording has been made");
      }
      target.name = last.name;
      target.path = last.directory;
      return target;
    }
  }
  const std::string& root = core.options_.recording_root;
  if (!root.empty() && !detail::valid_name(requested)) {
    return invalid_argument_error("recording must be a name under the recording root");
  }
  target.path = root.empty() ? requested : root + "/" + requested;
  return target;
}

// The kinds of a timeline query as a mask of kind_bit()s (empty = every kind).
Result<std::uint32_t> kind_mask(const std::vector<std::string>& kinds) {
  std::uint32_t mask = 0;
  for (const std::string& kind : kinds) {
    const auto index = static_cast<std::size_t>(
        std::distance(kTimelineKindNames.begin(),
                      std::find(kTimelineKindNames.begin(), kTimelineKindNames.end(), kind)));
    if (index == kTimelineKindNames.size()) {
      return invalid_argument_error("unknown timeline kind '" + kind +
                                    "' (packet, barrier, error, config, phase, operation, "
                                    "event, marker, debug)");
    }
    mask |= 1U << static_cast<unsigned>(index);
  }
  return mask == 0 ? (1U << kTimelineKindCount) - 1U : mask;
}

struct Page {
  JsonValue entries = JsonValue::array();
  std::uint64_t last = 0;
  std::size_t scanned = 0;
  bool complete = false;
};

// One page of matching entries after query.after. The work is bounded by whole chunks: no
// more than kTimelineScanLimit entries and kTimelineScanBytes raw bytes are decoded per call
// (at least one chunk), whatever the filters drop, so a selective filter returns a short page
// with `complete` false rather than reading the whole recording.
Result<Page> read_page(const ControlPlane& plane, const recording::RecordingReader& reader,
                       const TimelineQuery& query, std::uint32_t mask) {
  const recording::RecordingInfo& info = reader.info();
  recording::ReadQuery read;
  read.from_time_ns = query.from_time_ns;
  read.to_time_ns = query.to_time_ns;
  constexpr std::uint64_t kLast = std::numeric_limits<std::uint64_t>::max();
  read.from_sequence = query.after == kLast ? kLast : query.after + 1;
  read.packets = (mask & (kind_bit(TimelineKind::Packet) | kind_bit(TimelineKind::Barrier))) != 0;
  read.timeline = (mask & ~(kind_bit(TimelineKind::Packet) | kind_bit(TimelineKind::Marker))) != 0;
  read.markers = (mask & kind_bit(TimelineKind::Marker)) != 0;
  Page page;
  page.last = query.after;
  std::uint64_t bytes = 0;
  std::size_t matched = 0;
  std::size_t chunk = 0;
  while (chunk < info.chunks.size() && info.chunks[chunk].last_sequence < read.from_sequence) {
    ++chunk;  // Chunks are in sequence order.
  }
  for (; chunk < info.chunks.size(); ++chunk) {
    const recording::ChunkInfo& at = info.chunks[chunk];
    if (at.max_time_ns < read.from_time_ns || at.min_time_ns > read.to_time_ns) {
      continue;
    }
    if (page.scanned > 0 && (page.scanned + at.entries > kTimelineScanLimit ||
                             bytes + at.raw_bytes > kTimelineScanBytes)) {
      return page;  // Budget spent; continue from page.last.
    }
    page.scanned += at.entries;
    bytes += at.raw_bytes;
    FE_ASSIGN_OR_RETURN(const std::vector<recording::RecordingEntry> entries,
                        reader.read_chunk(chunk, read));
    for (const recording::RecordingEntry& entry : entries) {
      const Classified classified = classify(entry);
      const bool wanted = (mask & kind_bit(classified.kind)) != 0 ||
                          (classified.error && (mask & kind_bit(TimelineKind::Error)) != 0);
      if (!wanted) {
        continue;
      }
      page.entries.push_back(entry_json(plane, entry, classified));
      page.last = entry.sequence;
      if (++matched == query.limit) {
        page.complete = entry.sequence >= info.last_sequence;
        return page;
      }
    }
    page.last = std::max(page.last, at.last_sequence);
  }
  page.complete = true;
  return page;
}

// ---- Version comparison (docs/control-api.md "Version comparison") ----

Result<recording::CompareOptions> compare_options(const CompareRequest& request) {
  if (request.candidates.empty() || request.candidates.size() > kMaxCompareCandidates) {
    return invalid_argument_error("candidates must name 1.." +
                                  std::to_string(kMaxCompareCandidates) + " graph revisions");
  }
  if (request.comparators.size() > kMaxCompareComparators) {
    return invalid_argument_error("at most " + std::to_string(kMaxCompareComparators) +
                                  " comparators");
  }
  if (request.timeout_ns <= 0 || request.timeout_ns > kMaxCompareTimeoutNs) {
    return invalid_argument_error("timeoutNs must be 1.." + std::to_string(kMaxCompareTimeoutNs));
  }
  if (request.max_compared_packets == 0 || request.max_compared_packets > kMaxComparePackets) {
    return invalid_argument_error("maxComparedPackets must be 1.." +
                                  std::to_string(kMaxComparePackets));
  }
  if (request.max_compared_bytes == 0 || request.max_compared_bytes > kMaxCompareBytes) {
    return invalid_argument_error("maxComparedBytes must be 1.." +
                                  std::to_string(kMaxCompareBytes));
  }
  recording::CompareOptions options;
  if (request.pairing == "frame") {
    options.pairing = recording::PacketPairing::StreamFrame;
  } else if (request.pairing != "order") {
    return invalid_argument_error("pairing must be order or frame");
  }
  if (request.time_mode == "original") {
    options.replay.time_mode = recording::ReplayTimeMode::OriginalEventTime;
  } else if (request.time_mode == "virtual") {
    options.replay.time_mode = recording::ReplayTimeMode::VirtualClock;
  } else if (request.time_mode == "deterministic") {
    options.replay.time_mode = recording::ReplayTimeMode::DeterministicStep;
  } else {
    return invalid_argument_error("timeMode must be deterministic, original or virtual");
  }
  options.replay.speed = 0.0;
  options.replay.allow_partial_packets = request.allow_partial_packets;
  options.timeout_ns = request.timeout_ns;
  options.max_compared_packets = request.max_compared_packets;
  options.max_compared_bytes = request.max_compared_bytes;
  for (const ComparatorSpec& spec : request.comparators) {
    FE_ASSIGN_OR_RETURN(recording::ComparatorRule rule, detail::comparator_rule(spec));
    options.comparators.push_back(std::move(rule));
  }
  return options;
}

std::string bounded(const ControlPlane& plane, const std::string& text) {
  std::string out = plane.redact(text);
  if (out.size() > kMaxCompareDetail) {
    out.resize(kMaxCompareDetail);
    out += "...";
  }
  return out;
}

JsonValue cost_json(const recording::ReplayCost& cost) {
  JsonValue out = JsonValue::object();
  out.set("latencyP50SumNs", JsonValue::unsigned_integer(cost.latency_p50_sum_ns));
  out.set("latencyP99SumNs", JsonValue::unsigned_integer(cost.latency_p99_sum_ns));
  out.set("payloadCopies", JsonValue::unsigned_integer(cost.copies));
  out.set("copiedBytes", JsonValue::unsigned_integer(cost.copied_bytes));
  out.set("allocatorPeakBytes", JsonValue::unsigned_integer(cost.allocator_peak_bytes));
  out.set("queuePeakBytes", JsonValue::unsigned_integer(cost.queue_peak_bytes));
  return out;
}

JsonValue delta_json(const recording::ReplayCostDelta& delta) {
  JsonValue out = JsonValue::object();
  out.set("latencyP50SumNs", JsonValue::integer(delta.latency_p50_sum_ns));
  out.set("latencyP99SumNs", JsonValue::integer(delta.latency_p99_sum_ns));
  out.set("payloadCopies", JsonValue::integer(delta.copies));
  out.set("copiedBytes", JsonValue::integer(delta.copied_bytes));
  out.set("allocatorPeakBytes", JsonValue::integer(delta.allocator_peak_bytes));
  out.set("queuePeakBytes", JsonValue::integer(delta.queue_peak_bytes));
  return out;
}

JsonValue digest_json(const recording::PacketDigest& digest) {
  static constexpr std::string_view kHex = "0123456789abcdef";
  std::string hex(16, '0');
  for (std::size_t i = 0; i < 16; ++i) {
    hex[15 - i] = kHex[(digest.hash >> (4U * i)) & 0xFU];
  }
  JsonValue out = JsonValue::object();
  out.set("packets", JsonValue::unsigned_integer(digest.packets));
  out.set("digest", JsonValue::string(hex));
  return out;
}

// `revision`: the repository revision the replay ran.
JsonValue revision_json(const ControlPlane& plane, const recording::RevisionReplay& replay,
                        std::uint64_t revision) {
  JsonValue out = JsonValue::object();
  out.set("graph", JsonValue::string(replay.graph));
  out.set("revision", JsonValue::unsigned_integer(revision));
  out.set("packets", JsonValue::unsigned_integer(replay.result.progress.packets));
  out.set("runState", JsonValue::string(std::string(run_state_name(replay.result.run.state))));
  out.set("status", JsonValue::string(bounded(plane, replay.result.status.to_string())));
  out.set("cost", cost_json(replay.cost));
  return out;
}

JsonValue output_json(const ControlPlane& plane, const recording::OutputDiff& diff) {
  JsonValue out = JsonValue::object();
  out.set("name", JsonValue::string(diff.name));
  out.set("comparator", JsonValue::string(diff.comparator));
  out.set("comparatorSource",
          JsonValue::string(std::string(recording::comparator_source_name(diff.source))));
  if (diff.source == recording::ComparatorSource::Declared) {
    JsonValue declared = JsonValue::object();
    declared.set("nodeType", JsonValue::string(bounded(plane, diff.declared_by)));
    declared.set("determinism", detail::string_json(determinism_name(diff.determinism)));
    declared.set("absTolerance", JsonValue::number(diff.tolerance.abs));
    declared.set("relTolerance", JsonValue::number(diff.tolerance.rel));
    out.set("declared", std::move(declared));
  }
  out.set("pass", JsonValue::boolean(diff.pass));
  out.set("base", diff.in_base ? digest_json(diff.pairing.base) : JsonValue::null());
  out.set("candidate", diff.in_candidate ? digest_json(diff.pairing.candidate) : JsonValue::null());
  out.set("pairs", JsonValue::unsigned_integer(diff.pairing.pairs));
  out.set("unpairedBase", JsonValue::unsigned_integer(diff.pairing.unpaired_base));
  out.set("unpairedCandidate", JsonValue::unsigned_integer(diff.pairing.unpaired_candidate));
  JsonValue metrics = JsonValue::object();
  for (const recording::ComparisonMetric& metric : diff.metrics) {
    metrics.set(metric.name, JsonValue::number(metric.value));
  }
  out.set("metrics", std::move(metrics));
  out.set("detail", JsonValue::string(bounded(plane, diff.detail)));
  return out;
}

// `revisions`: the repository revisions of the base and the candidates.
JsonValue comparison_json(const ControlPlane& plane, const std::string& name,
                          const recording::CompareOptions& options,
                          const recording::RevisionComparison& comparison,
                          const std::vector<std::uint64_t>& revisions) {
  JsonValue out = JsonValue::object();
  out.set("recording", JsonValue::string(name));
  out.set("timeMode", JsonValue::string(
                          std::string(recording::replay_time_mode_name(options.replay.time_mode))));
  out.set("pairing",
          JsonValue::string(std::string(recording::packet_pairing_name(options.pairing))));
  out.set("pass", JsonValue::boolean(comparison.pass));
  out.set("base", revision_json(plane, comparison.base, revisions[0]));
  JsonValue candidates = JsonValue::array();
  for (std::size_t c = 0; c < comparison.candidates.size(); ++c) {
    const recording::CandidateComparison& candidate = comparison.candidates[c];
    JsonValue item = revision_json(plane, candidate.replay, revisions[c + 1]);
    item.set("pass", JsonValue::boolean(candidate.pass));
    JsonValue outputs = JsonValue::array();
    for (std::size_t i = 0; i < candidate.outputs.size() && i < kMaxCompareOutputs; ++i) {
      outputs.push_back(output_json(plane, candidate.outputs[i]));
    }
    item.set("outputs", std::move(outputs));
    item.set("truncatedOutputs",
             JsonValue::unsigned_integer(candidate.outputs.size() -
                                         std::min(candidate.outputs.size(), kMaxCompareOutputs)));
    item.set("delta", delta_json(candidate.delta));
    candidates.push_back(std::move(item));
  }
  out.set("candidates", std::move(candidates));
  return out;
}

#endif  // FE_CONTROL_RECORDING

std::string compare_summary(const CompareRequest& request) {
  const auto name = [](const RevisionRef& ref) {
    return ref.graph + "@" + (ref.revision == 0 ? "current" : std::to_string(ref.revision));
  };
  std::string out = "base " + name(request.base) + "; candidates";
  for (const RevisionRef& candidate : request.candidates) {
    out += " " + name(candidate);
  }
  out += "; " + std::to_string(request.comparators.size()) + " comparators";
  return out;
}

}  // namespace

namespace detail {

#ifdef FE_CONTROL_RECORDING
Result<recording::ComparatorRule> comparator_rule(const ComparatorSpec& spec) {
  if (spec.output.empty()) {
    return invalid_argument_error("a comparator names no output");
  }
  if (spec.kind == "exact") {
    return recording::ComparatorRule::for_output(spec.output, recording::exact_comparator());
  }
  if (spec.kind == "float") {
    recording::FloatToleranceOptions options;
    options.abs_tolerance = spec.abs_tolerance;
    options.rel_tolerance = spec.rel_tolerance;
    if (spec.element == "f32") {
      options.element = recording::FloatElement::Float32;
    } else if (spec.element == "f64") {
      options.element = recording::FloatElement::Float64;
    } else if (!spec.element.empty()) {
      return invalid_argument_error("comparator of '" + spec.output +
                                    "': element must be f32 or f64");
    }
    return recording::ComparatorRule::for_output(spec.output,
                                                 recording::float_tolerance_comparator(options));
  }
  if (spec.kind == "pointcloud") {
    recording::PointCloudOptions options;
    options.max_chamfer = spec.max_chamfer;
    options.max_hausdorff = spec.max_hausdorff;
    options.declared_layout = spec.declared_layout;
    return recording::ComparatorRule::for_output(spec.output,
                                                 recording::point_cloud_comparator(options));
  }
  return invalid_argument_error("comparator of '" + spec.output + "': unknown kind '" + spec.kind +
                                "' (exact, float, pointcloud)");
}

void ControlCore::start_reaper_locked() {
  if (!reaper_.joinable()) {
    reaper_ = std::thread([this] { reap_recordings(); });
  }
}

void ControlCore::stop_reaper() {
  {
    const std::scoped_lock lock(reaper_mutex_);
    reaper_exit_ = true;
  }
  reaper_cv_.notify_all();
  if (reaper_.joinable()) {
    reaper_.join();
  }
}

void ControlCore::reap_recordings() {
  std::unique_lock lock(reaper_mutex_);
  while (true) {
    reaper_cv_.wait(lock, [this] { return reaper_exit_ || reaper_pending_ != 0; });
    if (reaper_exit_) {
      return;
    }
    const std::uint64_t generation = std::exchange(reaper_pending_, 0);
    lock.unlock();
    {
      const std::scoped_lock recording(recording_mutex_);
      // Still the held recorder (not stopped or replaced meanwhile), and stopped.
      if (recording_active_ && recording_generation_ == generation &&
          recorder_->stats().state != recording::RecorderState::Recording) {
        (void)finish_recording(*this);
        recording_released_ = true;
      }
    }
    lock.lock();
  }
}
#endif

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
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Record, kAction));
  FE_RETURN_IF_ERROR(core_->check_new_resource(caller, Permission::Record, kAction,
                                               ResourceKind::Recording, request.directory));
  // A recording captures every deployment and Run created while it is active: starting one
  // needs read on every resource.
  FE_RETURN_IF_ERROR(core_->authorize_engine(caller, Permission::Read, kAction));
  const std::string target = "recording " + request.directory;
#ifdef FE_CONTROL_RECORDING
  Result<recording::RecordingPolicy> policy = parse_policy(request.policy, request.level);
  const std::string detail =
      policy.ok() ? policy_summary(*policy) : "level " + request.level + "; invalid policy";
  const std::scoped_lock lock(core_->recording_mutex_);
  if (core_->recording_active_) {
    // A held recording that stopped by itself is finished only by a caller that may record it.
    const bool own =
        core_->allows(caller, Permission::Record, ResourceKind::Recording, core_->recording_name_);
    if (!own || core_->recorder_->stats().state == recording::RecorderState::Recording) {
      return core_->audit(
          caller, AuditClass::Debug, kAction, target,
          failed_precondition_error("a recording is active (" + core_->recording_name_ + ")"),
          detail);
    }
    // The held recording stopped by itself: it becomes the last recording.
    (void)finish_recording(*core_);
  }
  core_->recording_released_ = false;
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
  const std::string directory = root.empty() ? request.directory : root + "/" + request.directory;
  policy->directory = directory;
  JsonValue canonical = policy_json(*policy);
  // Names this plane as the recording's maker (debug.repro maps its graph revisions), and the
  // repository whose revisions its Source records name (format 1.5).
  policy->user_metadata.emplace_back(std::string(detail::kSessionMetadataKey), core_->session_);
  policy->user_metadata.emplace_back(std::string(detail::kRepositoryMetadataKey),
                                     core_->repository_.id());
  recording::RecorderOptions recorder_options;
  // LogRing already forwards every record to the configured sink.
  recorder_options.forward_log_sink = &core_->null_sink_;
  // Events name the recording, not its directory under the data directory.
  recorder_options.name = request.directory;
  // A recording that stops by itself is released at once (ControlCore::reap_recordings()).
  const std::uint64_t generation = ++core_->recording_generation_;
  detail::ControlCore* core = core_.get();
  recorder_options.on_stopped = [core, generation] {
    {
      const std::scoped_lock reaper(core->reaper_mutex_);
      core->reaper_pending_ = generation;
    }
    core->reaper_cv_.notify_all();
  };
  core_->start_reaper_locked();
  Result<std::unique_ptr<recording::Recorder>> recorder =
      recording::Recorder::create(std::move(policy).value(), recorder_options);
  // The storage's errors name its files: by the recording's name, as its events do.
  Status status =
      detail::name_path(recorder.ok() ? (*recorder)->attach(*core_->engine_) : recorder.status(),
                        directory, request.directory);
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
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Record, kAction));
#ifdef FE_CONTROL_RECORDING
  RecordingInfo info;
  std::string refused;  // the recording `caller` may not stop
  {
    const std::scoped_lock lock(core_->recording_mutex_);
    std::string held;
    if (core_->recording_active_) {
      held = core_->recording_name_;
    } else if (core_->recording_released_) {
      held = core_->last_recording_.name;
    }
    if (!held.empty() &&
        !core_->allows(caller, Permission::Record, ResourceKind::Recording, held)) {
      refused = held;
    } else if (core_->recording_active_) {
      info = finish_recording(*core_);
    } else if (core_->recording_released_) {
      // It stopped by itself and was released: its final state, as if it were held.
      core_->recording_released_ = false;
      info = core_->last_recording_;
    } else {
      return core_->audit(caller, AuditClass::Debug, kAction, "recording",
                          failed_precondition_error("no recording is active"));
    }
  }
  if (!refused.empty()) {
    // Audited (Access) outside the recording lock; one it may not read is "none active".
    return core_->check_resource(caller, Permission::Record, kAction, "recording " + refused,
                                 ResourceKind::Recording, refused,
                                 failed_precondition_error("no recording is active"));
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
  RecordingInfo info = core_->recording_info();
  if (!info.name.empty() &&
      !core_->allows(caller, Permission::Read, ResourceKind::Recording, info.name)) {
    return RecordingInfo();  // as if there were none
  }
  return info;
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
  const RecordingInfo current = core_->recording_info();
  const std::string active = current.active ? current.name : std::string();
  namespace fs = std::filesystem;
  std::error_code error;
  for (fs::directory_iterator it(root, error), end; !error && it != end; it.increment(error)) {
    const std::string name = it->path().filename().string();
    if (!it->is_directory(error) || !detail::valid_name(name)) {
      continue;
    }
    if (!core_->allows(caller, Permission::Read, ResourceKind::Recording, name)) {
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
  std::sort(out.begin(), out.end(),
            [](const RecordingListing& a, const RecordingListing& b) { return a.name < b.name; });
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
    return invalid_argument_error("buckets must be at most " + std::to_string(kMaxTimelineBuckets));
  }
  if (query.from_time_ns > query.to_time_ns) {
    return invalid_argument_error("fromTimeNs is after toTimeNs");
  }
  FE_ASSIGN_OR_RETURN(const std::uint32_t mask, kind_mask(query.kinds));
  FE_ASSIGN_OR_RETURN(const Target target,
                      resolve_for(*core_, caller, Permission::Read, "recording.timeline",
                                  "recording " + (query.recording.empty() ? std::string("(last)")
                                                                          : query.recording),
                                  query.recording));
  // The reader's errors name the recording, never its path under the data directory.
  const auto named = [&target](const Status& status) {
    return detail::name_path(status, target.path, target.name);
  };
  Result<std::unique_ptr<recording::RecordingReader>> reader =
      recording::RecordingReader::open(target.path);
  if (!reader.ok()) {
    return named(reader.status());
  }
  const recording::RecordingInfo& info = (*reader)->info();

  const bool active = target.path == target.active_directory;
  Result<Page> page = read_page(*this, **reader, query, mask);
  if (!page.ok()) {
    return named(page.status());
  }
  JsonValue out = JsonValue::object();
  out.set("recording", header_json(*this, target.name, **reader, active));
  out.set("entries", std::move(page->entries));
  out.set("next", page->complete ? JsonValue::null() : JsonValue::unsigned_integer(page->last));
  out.set("complete", JsonValue::boolean(page->complete));
  out.set("scanned", JsonValue::unsigned_integer(page->scanned));
  out.set("overview", query.buckets > 0
                          ? overview_json(info, query.from_time_ns, query.to_time_ns, query.buckets)
                          : JsonValue::null());
  return out;
#else
  (void)query;
  return not_built();
#endif
}

Result<JsonValue> ControlPlane::compare_revisions(const Principal& caller,
                                                  const CompareRequest& request) {
  constexpr std::string_view kAction = "replay.compare";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Record, kAction));
  const std::string target =
      "recording " + (request.recording.empty() ? std::string("(last)") : request.recording);
  std::string detail = compare_summary(request);
#ifdef FE_CONTROL_RECORDING
  const auto fail = [&](const Status& status) {
    return core_->audit(caller, AuditClass::Debug, kAction, target, status, detail);
  };
  Result<recording::CompareOptions> options = compare_options(request);
  if (!options.ok()) {
    return fail(options.status());
  }
  // The live engine's services, as ControlCore::init() sets them up: logs into the log
  // history, resolved secrets into the redaction set; a state store and an artifact
  // directory of each replay's own (never the live engine's checkpoints or catalog).
  options->engine = core_->options_.engine;
  options->engine.hooks.packet_tap = nullptr;
  options->engine.hooks.log_sink = &core_->logs_;
  options->engine.state_store = nullptr;
  options->engine.artifact_directory.clear();
  options->engine.persist_artifact_catalog = false;
  if (options->engine.secret_resolver) {
    options->engine.secret_resolver = [resolver = options->engine.secret_resolver,
                                       secrets = &core_->secrets_](std::string_view name) {
      Result<std::string> value = resolver(name);
      if (value.ok()) {
        secrets->add(*value);
      }
      return value;
    };
  }
  // Published revisions, loaded as deployments load them.
  std::vector<std::uint64_t> revisions;
  const auto load = [this, &caller, &revisions](const RevisionRef& ref) {
    std::uint64_t resolved = 0;
    Result<GraphRevision> graph = load_compared(*core_, caller, ref, resolved);
    revisions.push_back(resolved);
    return graph;
  };
  Result<GraphRevision> base = load(request.base);
  if (!base.ok()) {
    return fail(base.status());
  }
  std::vector<GraphRevision> candidates;
  for (const RevisionRef& ref : request.candidates) {
    Result<GraphRevision> candidate = load(ref);
    if (!candidate.ok()) {
      return fail(candidate.status());
    }
    candidates.push_back(std::move(candidate).value());
  }
  Result<Target> where =
      resolve_for(*core_, caller, Permission::Record, kAction, target, request.recording);
  if (!where.ok()) {
    return fail(where.status());
  }
  // The reader's errors name the recording, never its path under the data directory.
  const auto named = [&where](const Status& status) {
    return detail::name_path(status, where->path, where->name);
  };
  Result<std::unique_ptr<recording::RecordingReader>> reader =
      recording::RecordingReader::open(where->path);
  if (!reader.ok()) {
    return fail(named(reader.status()));
  }
  Result<recording::RevisionComparison> comparison =
      recording::compare_revisions(**reader, *base, candidates, *options);
  if (!comparison.ok()) {
    return fail(named(comparison.status()));
  }
  detail += comparison->pass ? "; pass" : "; differs";
  (void)core_->audit(caller, AuditClass::Debug, kAction, target, {}, detail);
  return comparison_json(*this, where->name, *options, *comparison, revisions);
#else
  return core_->audit(caller, AuditClass::Debug, kAction, target, not_built(), detail);
#endif
}

#ifdef FE_CONTROL_RECORDING
namespace {

// The repository graph a repro bundle uses: the one named, else the only graph name the
// recording knows.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the recording, then the request.
Result<std::string> repro_graph_name(const std::string& path, const std::string& requested) {
  if (!requested.empty()) {
    return requested;
  }
  FE_ASSIGN_OR_RETURN(const std::unique_ptr<recording::RecordingReader> reader,
                      recording::RecordingReader::open(path));
  std::set<std::string> names;
  for (const recording::RecordedGraph& graph : reader->info().graphs) {
    names.insert(graph.name);
  }
  if (names.size() != 1) {
    return invalid_argument_error("the recording holds " + std::to_string(names.size()) +
                                  " graphs: name the graph of the repro bundle");
  }
  return *names.begin();
}

}  // namespace
#endif

namespace detail {
namespace {

// debug.repro needs Record, and Record on its bundle directory: written under the recording
// root, it is a recording name of its own.
Status authorize_repro(ControlCore& core, const Principal& caller, const std::string& directory) {
  constexpr std::string_view kAction = "debug.repro";
  FE_RETURN_IF_ERROR(core.authorize(caller, Permission::Record, kAction));
  return core.check_new_resource(caller, Permission::Record, kAction, ResourceKind::Recording,
                                 directory);
}

}  // namespace
}  // namespace detail

Result<ReproBundleInfo> ControlPlane::debug_repro(const Principal& caller,
                                                  const ReproBundleRequest& request) {
  constexpr std::string_view kAction = "debug.repro";
  FE_RETURN_IF_ERROR(detail::authorize_repro(*core_, caller, request.directory));
  const std::string target =
      "recording " + (request.recording.empty() ? std::string("(last)") : request.recording);
  std::string summary = "packet " + std::to_string(request.repro.packet_id) +
                        (request.repro.node.empty() ? "" : " node " + request.repro.node) +
                        " into " + request.directory;
#ifdef FE_CONTROL_RECORDING
  const auto fail = [&](const Status& status) {
    return core_->audit(caller, AuditClass::Export, kAction, target, status, summary);
  };
  const std::string& root = core_->options_.recording_root;
  if (!root.empty() && !detail::valid_name(request.directory)) {
    return fail(invalid_argument_error(
        "repro bundle directory must be a name under the recording root, not a path"));
  }
  Result<Target> where =
      resolve_for(*core_, caller, Permission::Record, kAction, target, request.recording);
  if (!where.ok()) {
    return fail(where.status());
  }
  if (where->path == where->active_directory) {
    return fail(failed_precondition_error("recording '" + where->name +
                                          "' is active: stop it before making a repro bundle"));
  }
  if (request.repro.history > kMaxReproHistory || request.repro.lookahead > kMaxReproLookahead) {
    return fail(invalid_argument_error(
        "repro bundle: history is at most " + std::to_string(kMaxReproHistory) +
        " and lookahead at most " + std::to_string(kMaxReproLookahead) + " packets per port"));
  }
  const std::string directory = root.empty() ? request.directory : root + "/" + request.directory;
  // Errors name the recording and the bundle, never their paths under the data directory.
  const auto named = [&where, &directory, &request](const Status& status) {
    return detail::name_path(detail::name_path(status, where->path, where->name), directory,
                             request.directory);
  };
  Result<std::string> graph_name = repro_graph_name(where->path, request.graph);
  if (!graph_name.ok()) {
    return fail(named(graph_name.status()));
  }
  // By default the revision the recording was made with, not the current one.
  Result<std::uint64_t> revision = request.revision != 0
                                       ? Result<std::uint64_t>(request.revision)
                                       : core_->recorded_revision(where->path, *graph_name);
  if (!revision.ok()) {
    return fail(revision.status());
  }
  summary += "; graph " + *graph_name + "@" + std::to_string(*revision);
  // The documents it reads: the graph, and the profile and run config when named.
  Result<std::string> json = repro_graph(*core_, caller, request, *graph_name, *revision);
  Result<GraphRevision> graph = json.ok() ? text::load_graph(*json, core_->load_options())
                                          : Result<GraphRevision>(json.status());
  if (!graph.ok()) {
    return fail(graph.status());
  }
  // The bundle holds the revision's document, with the subgraphs it inlines.
  const Status subgraphs = core_->check_subgraphs(caller, kAction, *graph);
  if (!subgraphs.ok()) {
    return fail(subgraphs);
  }
  // The Deployment and Run Config layers, as the CLI takes them from its documents.
  ReproRequest repro = request.repro;
  Result<text::DeploymentDocument> profile = core_->load_profile(request.profile);
  Result<text::RunConfigDocument> run_config = core_->load_run_config(request.run_config);
  for (const Status* status : {&profile.status(), &run_config.status()}) {
    if (!status->ok()) {
      return fail(*status);
    }
  }
  if (!request.profile.empty()) {
    repro.deployment = profile->profile.params;
    summary += "; profile " + request.profile;
  }
  if (!request.run_config.empty()) {
    repro.run_config = run_config->params;
    summary += "; run config " + request.run_config;
  }
  Result<ReproBundleInfo> info =
      create_repro_bundle(where->path, *graph, repro, directory,
                          [this](std::string_view text) { return redact(text); });
  if (!info.ok()) {
    return fail(named(info.status()));
  }
  info->directory = request.directory;
  summary += "; node " + info->node + ", " + "entry " + std::to_string(info->entry_sequence);
  (void)core_->audit(caller, AuditClass::Export, kAction, target, {}, summary);
  return info;
#else
  return core_->audit(caller, AuditClass::Export, kAction, target, not_built(), summary);
#endif
}

}  // namespace fe::control
