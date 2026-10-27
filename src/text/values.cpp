#include "text/values.h"

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "text/codec.h"
#include "text/tables.h"

namespace fe::text::detail {
namespace {

constexpr std::string_view kMetadataPrefix = "metadata:";

// ---- parameter values ----

JsonValue typed(ParamType type, JsonValue value) {
  ObjectWriter out;
  out.put("type", JsonValue::string(std::string(enum_name(kParamTypes, type))));
  out.put("value", std::move(value));
  return out.take();
}

template <typename T>
JsonValue encode_array(const std::vector<T>& items, ParamType type) {
  JsonValue array = JsonValue::array();
  for (const T& item : items) {
    if constexpr (std::is_same_v<T, std::int64_t>) {
      array.push_back(JsonValue::integer(item));
    } else if constexpr (std::is_same_v<T, double>) {
      array.push_back(JsonValue::number(item));
    } else {
      array.push_back(JsonValue::string(item));
    }
  }
  return items.empty() ? typed(type, std::move(array)) : array;
}

std::optional<ParamValue> decode_array_as(Decoder& decoder, const JsonValue& value,
                                          const std::string& path, ParamType type) {
  if (!value.is_array()) {
    decoder.fail(path, "expected an array, found " + describe(value));
    return std::nullopt;
  }
  std::vector<std::int64_t> ints;
  std::vector<double> doubles;
  std::vector<std::string> strings;
  for (std::size_t i = 0; i < value.size(); ++i) {
    const JsonValue& item = value.items()[i];
    bool ok = item.is_string();
    if (type == ParamType::IntArray) {
      ok = item.type() == JsonType::Int;
    } else if (type == ParamType::DoubleArray) {
      ok = item.is_number();
    }
    if (!ok) {
      decoder.fail(index_path(path, i), "expected " + std::string(enum_name(kParamTypes, type)) +
                                            " elements, found " + describe(item));
      return std::nullopt;
    }
    ints.push_back(item.as_int());
    doubles.push_back(item.as_double());
    strings.push_back(item.as_string());
  }
  if (type == ParamType::IntArray) {
    return ParamValue{std::move(ints)};
  }
  if (type == ParamType::DoubleArray) {
    return ParamValue{std::move(doubles)};
  }
  return ParamValue{std::move(strings)};
}

// `value` read as parameter type `type` (integers convert to Double).
std::optional<ParamValue> decode_as(Decoder& decoder, const JsonValue& value,
                                    const std::string& path, ParamType type) {
  switch (type) {
    case ParamType::Bool:
      if (value.is_bool()) {
        return ParamValue{value.as_bool()};
      }
      break;
    case ParamType::Int:
      if (value.type() == JsonType::Int) {
        return ParamValue{value.as_int()};
      }
      break;
    case ParamType::Double:
      if (value.is_number()) {
        return ParamValue{value.as_double()};
      }
      break;
    case ParamType::String:
    case ParamType::Enum:
      if (value.is_string()) {
        return ParamValue{value.as_string()};
      }
      break;
    case ParamType::IntArray:
    case ParamType::DoubleArray:
    case ParamType::StringArray:
      return decode_array_as(decoder, value, path, type);
  }
  decoder.fail(path, "expected a " + std::string(enum_name(kParamTypes, type)) + " value, found " +
                         describe(value));
  return std::nullopt;
}

// An array whose element types decide the parameter type.
std::optional<ParamValue> decode_literal_array(Decoder& decoder, const JsonValue& value,
                                               const std::string& path) {
  if (value.size() == 0) {
    decoder.fail(path,
                 "an empty array has no type; write {\"type\": \"IntArray\", \"value\": []} "
                 "(or DoubleArray / StringArray)");
    return std::nullopt;
  }
  bool all_ints = true;
  bool all_numbers = true;
  bool all_strings = true;
  for (const JsonValue& item : value.items()) {
    all_ints = all_ints && item.type() == JsonType::Int;
    all_numbers = all_numbers && (item.type() == JsonType::Int || item.type() == JsonType::Double);
    all_strings = all_strings && item.is_string();
  }
  if (all_ints) {
    return decode_array_as(decoder, value, path, ParamType::IntArray);
  }
  if (all_numbers) {
    return decode_array_as(decoder, value, path, ParamType::DoubleArray);
  }
  if (all_strings) {
    return decode_array_as(decoder, value, path, ParamType::StringArray);
  }
  decoder.fail(path, "array elements must be all integers, all numbers or all strings");
  return std::nullopt;
}

std::optional<ParamValue> decode_param_object(Decoder& decoder, const JsonValue& value,
                                              const std::string& path) {
  if (value.find("secretRef") != nullptr) {
    ObjectReader reader(decoder, &value, path);
    std::string name = reader.required_string("secretRef");
    reader.finish();
    return ParamValue{SecretRef{std::move(name)}};
  }
  ObjectReader reader(decoder, &value, path);
  const bool typed_form = reader.require("type") != nullptr;
  const ParamType type = reader.enumeration("type", ParamType::Bool, kParamTypes);
  const JsonValue* inner = reader.require("value");
  reader.finish();
  if (!decoder.ok() || !typed_form || inner == nullptr) {
    return std::nullopt;
  }
  return decode_as(decoder, *inner, reader.path_of("value"), type);
}

// ---- packet fields ----

constexpr EnumTable<PacketField::Source, 5> kHeaderFields{{
    {PacketField::Source::Sequence, "header.sequence"},
    {PacketField::Source::StreamKey, "header.stream_key"},
    {PacketField::Source::EventTime, "header.event_time_ns"},
    {PacketField::Source::IngestTime, "header.ingest_time_ns"},
    {PacketField::Source::PacketId, "header.packet_id"},
}};

bool same_field(const PacketField& a, const PacketField& b) noexcept {
  return a.source == b.source && a.key == b.key;
}

JsonValue encode_field(const PacketField& field) {
  return JsonValue::string(field.to_string());
}

PacketField decode_field(Decoder& decoder, const JsonValue& value, const std::string& path) {
  if (value.is_string()) {
    const std::string& text = value.as_string();
    if (text.rfind(kMetadataPrefix, 0) == 0 && text.size() > kMetadataPrefix.size()) {
      return PacketField::metadata(text.substr(kMetadataPrefix.size()));
    }
    PacketField::Source source = PacketField::Source::EventTime;
    if (enum_value(kHeaderFields, text, source)) {
      return PacketField{source, {}};
    }
  }
  decoder.fail(
      path, "expected a packet field: \"metadata:<key>\" or one of " + enum_choices(kHeaderFields));
  return {};
}

// ---- packet header ----

void put_u64(ObjectWriter& out, std::string key, std::uint64_t value) {
  out.put_if(std::move(key), JsonValue::unsigned_integer(value), value != 0);
}

void put_i64(ObjectWriter& out, std::string key, std::int64_t value) {
  out.put_if(std::move(key), JsonValue::integer(value), value != 0);
}

JsonValue encode_flags(PacketFlags flags) {
  JsonValue array = JsonValue::array();
  for (const auto& entry : kPacketFlags) {
    if (has_flag(flags, entry.value)) {
      array.push_back(JsonValue::string(std::string(entry.name)));
    }
  }
  return array;
}

PacketFlags decode_flags(Decoder& decoder, const JsonValue* value, const std::string& path) {
  PacketFlags flags = PacketFlags::None;
  if (value == nullptr) {
    return flags;
  }
  if (!value->is_array()) {
    decoder.fail(path, "expected an array of flag names");
    return flags;
  }
  for (std::size_t i = 0; i < value->size(); ++i) {
    const JsonValue& item = value->items()[i];
    PacketFlags flag = PacketFlags::None;
    if (!item.is_string() || !enum_value(kPacketFlags, item.as_string(), flag)) {
      decoder.fail(index_path(path, i), "expected one of " + enum_choices(kPacketFlags));
      return flags;
    }
    flags |= flag;
  }
  return flags;
}

JsonValue encode_header(const PacketHeader& header, bool all) {
  ObjectWriter out(all);
  put_u64(out, "packetId", header.packet_id);
  put_u64(out, "runId", header.run_id);
  put_u64(out, "graphRevision", header.graph_revision);
  put_u64(out, "phaseId", header.phase_id);
  put_u64(out, "configEpoch", header.config_epoch);
  put_u64(out, "membershipEpoch", header.membership_epoch);
  put_u64(out, "streamKey", header.stream_key);
  put_u64(out, "sequence", header.sequence);
  put_i64(out, "eventTimeNs", header.event_time_ns);
  put_i64(out, "ingestTimeNs", header.ingest_time_ns);
  put_u64(out, "schemaId", header.schema_id);
  put_u64(out, "schemaVersion", header.schema_version);
  const TraceContext& trace = header.trace;
  if (all || trace.valid() || trace.span_id != 0 || trace.trace_flags != 0) {
    ObjectWriter t(all);
    put_u64(t, "traceIdHigh", trace.trace_id_high);
    put_u64(t, "traceIdLow", trace.trace_id_low);
    put_u64(t, "spanId", trace.span_id);
    put_u64(t, "traceFlags", trace.trace_flags);
    out.put("trace", t.take());
  }
  out.put_if("flags", encode_flags(header.flags), header.flags != PacketFlags::None);
  return out.take();
}

PacketHeader decode_header_fields(Decoder& decoder, const JsonValue* value,
                                  const std::string& path) {
  PacketHeader header;
  ObjectReader in(decoder, value, path);
  header.packet_id = in.uint64("packetId", 0);
  header.run_id = in.uint64("runId", 0);
  header.graph_revision = in.uint64("graphRevision", 0);
  header.phase_id = in.unsigned_value<std::uint32_t>("phaseId", 0);
  header.config_epoch = in.uint64("configEpoch", 0);
  header.membership_epoch = in.uint64("membershipEpoch", 0);
  header.stream_key = in.uint64("streamKey", 0);
  header.sequence = in.uint64("sequence", 0);
  header.event_time_ns = in.int64("eventTimeNs", 0);
  header.ingest_time_ns = in.int64("ingestTimeNs", 0);
  header.schema_id = in.unsigned_value<std::uint32_t>("schemaId", 0);
  header.schema_version = in.unsigned_value<std::uint32_t>("schemaVersion", 0);
  if (const JsonValue* trace = in.get("trace")) {
    ObjectReader t(decoder, trace, in.path_of("trace"));
    header.trace.trace_id_high = t.uint64("traceIdHigh", 0);
    header.trace.trace_id_low = t.uint64("traceIdLow", 0);
    header.trace.span_id = t.uint64("spanId", 0);
    header.trace.trace_flags = t.unsigned_value<std::uint8_t>("traceFlags", 0);
    t.finish();
  }
  header.flags = decode_flags(decoder, in.get("flags"), in.path_of("flags"));
  in.finish();
  return header;
}

// ---- window ----

JsonValue encode_window(const WindowSpec& window, const WindowSpec& base, bool all) {
  ObjectWriter out(all);
  out.put_if("kind", JsonValue::string(std::string(enum_name(kWindowKinds, window.kind))),
             window.kind != base.kind);
  out.put_if("sizeNs", JsonValue::integer(window.size_ns), window.size_ns != base.size_ns);
  out.put_if("slideNs", JsonValue::integer(window.slide_ns), window.slide_ns != base.slide_ns);
  out.put_if("gapNs", JsonValue::integer(window.gap_ns), window.gap_ns != base.gap_ns);
  out.put_if("originNs", JsonValue::integer(window.origin_ns), window.origin_ns != base.origin_ns);
  out.put_if("trigger", JsonValue::string(std::string(enum_name(kWindowTriggers, window.trigger))),
             window.trigger != base.trigger);
  out.put_if("triggerCount", JsonValue::unsigned_integer(window.trigger_count),
             window.trigger_count != base.trigger_count);
  out.put_if("allowedLatenessNs", JsonValue::integer(window.allowed_lateness_ns),
             window.allowed_lateness_ns != base.allowed_lateness_ns);
  return out.take();
}

WindowSpec decode_window(Decoder& decoder, const JsonValue* value, const std::string& path,
                         const WindowSpec& base) {
  ObjectReader in(decoder, value, path);
  WindowSpec window;
  window.kind = in.enumeration("kind", base.kind, kWindowKinds);
  window.size_ns = in.int64("sizeNs", base.size_ns);
  window.slide_ns = in.int64("slideNs", base.slide_ns);
  window.gap_ns = in.int64("gapNs", base.gap_ns);
  window.origin_ns = in.int64("originNs", base.origin_ns);
  window.trigger = in.enumeration("trigger", base.trigger, kWindowTriggers);
  window.trigger_count = in.unsigned_value<std::size_t>("triggerCount", base.trigger_count);
  window.allowed_lateness_ns = in.int64("allowedLatenessNs", base.allowed_lateness_ns);
  in.finish();
  return window;
}

bool same_window(const WindowSpec& a, const WindowSpec& b) noexcept {
  return a.kind == b.kind && a.size_ns == b.size_ns && a.slide_ns == b.slide_ns &&
         a.gap_ns == b.gap_ns && a.origin_ns == b.origin_ns && a.trigger == b.trigger &&
         a.trigger_count == b.trigger_count && a.allowed_lateness_ns == b.allowed_lateness_ns;
}

JsonValue encode_roles(const std::vector<PortRoleBinding>& roles) {
  JsonValue object = JsonValue::object();
  for (const PortRoleBinding& binding : roles) {
    object.set(binding.port, JsonValue::string(std::string(enum_name(kPortRoles, binding.role))));
  }
  return object;
}

std::vector<PortRoleBinding> decode_roles(Decoder& decoder, const JsonValue* value,
                                          const std::string& path) {
  std::vector<PortRoleBinding> roles;
  if (value == nullptr) {
    return roles;
  }
  if (!value->is_object()) {
    decoder.fail(path, "expected an object of port roles");
    return roles;
  }
  ObjectReader in(decoder, value, path);
  for (const JsonValue::Member& member : value->members()) {
    roles.push_back(PortRoleBinding{member.first,
                                    in.enumeration(member.first, PortRole::Required, kPortRoles)});
  }
  return roles;
}

JsonValue encode_fields(const std::vector<PacketField>& fields) {
  JsonValue array = JsonValue::array();
  for (const PacketField& field : fields) {
    array.push_back(encode_field(field));
  }
  return array;
}

bool same_fields(const std::vector<PacketField>& a, const std::vector<PacketField>& b) noexcept {
  if (a.size() != b.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.size(); ++i) {
    if (!same_field(a[i], b[i])) {
      return false;
    }
  }
  return true;
}

std::vector<PacketField> decode_fields(Decoder& decoder, const JsonValue* value,
                                       const std::string& path,
                                       const std::vector<PacketField>& fallback) {
  if (value == nullptr) {
    return fallback;
  }
  if (!value->is_array()) {
    decoder.fail(path, "expected an array of packet fields");
    return fallback;
  }
  std::vector<PacketField> fields;
  fields.reserve(value->size());
  for (std::size_t i = 0; i < value->size(); ++i) {
    fields.push_back(decode_field(decoder, value->items()[i], index_path(path, i)));
  }
  return fields;
}

JsonValue encode_defaults(const std::vector<DefaultInput>& defaults, bool all, Decoder& errors,
                          const std::string& path) {
  JsonValue array = JsonValue::array();
  for (std::size_t i = 0; i < defaults.size(); ++i) {
    ObjectWriter entry;
    entry.put("port", JsonValue::string(defaults[i].port));
    entry.put("packet", encode_packet(defaults[i].packet, all, errors,
                                      member_path(index_path(path, i), "packet")));
    array.push_back(entry.take());
  }
  return array;
}

std::vector<DefaultInput> decode_defaults(Decoder& decoder, const JsonValue* value,
                                          const std::string& path) {
  std::vector<DefaultInput> defaults;
  if (value == nullptr) {
    return defaults;
  }
  if (!value->is_array()) {
    decoder.fail(path, "expected an array of default inputs");
    return defaults;
  }
  for (std::size_t i = 0; i < value->size(); ++i) {
    ObjectReader in(decoder, &value->items()[i], index_path(path, i));
    DefaultInput input;
    input.port = in.required_string("port");
    if (const JsonValue* packet = in.require("packet")) {
      input.packet = decode_packet(decoder, *packet, in.path_of("packet"));
    }
    in.finish();
    defaults.push_back(std::move(input));
  }
  return defaults;
}

template <typename E, std::size_t N>
JsonValue name_of(const EnumTable<E, N>& table, E value) {
  return JsonValue::string(std::string(enum_name(table, value)));
}

// Matching rules and policies of a group configuration.
void encode_group_rules(ObjectWriter& out, const InputGroupConfig& config,
                        const InputGroupConfig& base) {
  out.put_if("keyFields", encode_fields(config.key_fields),
             !same_fields(config.key_fields, base.key_fields));
  out.put_if("timestampField", encode_field(config.timestamp_field),
             !same_field(config.timestamp_field, base.timestamp_field));
  out.put_if("barrierField", encode_field(config.barrier_field),
             !same_field(config.barrier_field, base.barrier_field));
  out.put_if("primaryPort", JsonValue::string(config.primary_port),
             config.primary_port != base.primary_port);
  out.put_if("toleranceNs", JsonValue::integer(config.tolerance_ns),
             config.tolerance_ns != base.tolerance_ns);
  out.put_if("timeoutNs", JsonValue::integer(config.timeout_ns),
             config.timeout_ns != base.timeout_ns);
  out.put_if("maxOutOfOrderNs", JsonValue::integer(config.max_out_of_order_ns),
             config.max_out_of_order_ns != base.max_out_of_order_ns);
  out.put_if("missing", name_of(kMissingPolicies, config.missing), config.missing != base.missing);
  out.put_if("duplicate", name_of(kDuplicatePolicies, config.duplicate),
             config.duplicate != base.duplicate);
  out.put_if("late", name_of(kLatePolicies, config.late), config.late != base.late);
  out.put_if("overflow", name_of(kOverflowPolicies, config.overflow),
             config.overflow != base.overflow);
  out.put_if("allowReuse", JsonValue::boolean(config.allow_reuse),
             config.allow_reuse != base.allow_reuse);
}

// Buffer bounds, epochs, watermarks and windows of a group configuration.
void encode_group_bounds(ObjectWriter& out, const InputGroupConfig& config,
                         const InputGroupConfig& base) {
  out.put_if("maxPackets", JsonValue::unsigned_integer(config.max_packets),
             config.max_packets != base.max_packets);
  out.put_if("maxBytes", JsonValue::unsigned_integer(config.max_bytes),
             config.max_bytes != base.max_bytes);
  out.put_if("maxTimeSpanNs", JsonValue::integer(config.max_time_span_ns),
             config.max_time_span_ns != base.max_time_span_ns);
  out.put_if("epochRule", name_of(kEpochRules, config.epoch_rule),
             config.epoch_rule != base.epoch_rule);
  out.put_if("sideInputsCrossEpoch", JsonValue::boolean(config.side_inputs_cross_epoch),
             config.side_inputs_cross_epoch != base.side_inputs_cross_epoch);
  out.put_if("watermark", name_of(kWatermarkSources, config.watermark),
             config.watermark != base.watermark);
  out.put_if("window", encode_window(config.window, base.window, out.all()),
             !same_window(config.window, base.window));
  out.put_if("lateOutputPort", JsonValue::string(config.late_output_port),
             config.late_output_port != base.late_output_port);
}

void decode_group_rules(ObjectReader& in, InputGroupConfig& config) {
  Decoder& decoder = in.decoder();
  config.key_fields =
      decode_fields(decoder, in.get("keyFields"), in.path_of("keyFields"), config.key_fields);
  if (const JsonValue* field = in.get("timestampField")) {
    config.timestamp_field = decode_field(decoder, *field, in.path_of("timestampField"));
  }
  if (const JsonValue* field = in.get("barrierField")) {
    config.barrier_field = decode_field(decoder, *field, in.path_of("barrierField"));
  }
  config.primary_port = in.string("primaryPort", config.primary_port);
  config.tolerance_ns = in.int64("toleranceNs", config.tolerance_ns);
  config.timeout_ns = in.int64("timeoutNs", config.timeout_ns);
  config.max_out_of_order_ns = in.int64("maxOutOfOrderNs", config.max_out_of_order_ns);
  config.missing = in.enumeration("missing", config.missing, kMissingPolicies);
  config.duplicate = in.enumeration("duplicate", config.duplicate, kDuplicatePolicies);
  config.late = in.enumeration("late", config.late, kLatePolicies);
  config.overflow = in.enumeration("overflow", config.overflow, kOverflowPolicies);
  config.allow_reuse = in.boolean("allowReuse", config.allow_reuse);
}

void decode_group_bounds(ObjectReader& in, InputGroupConfig& config) {
  config.max_packets = in.unsigned_value<std::size_t>("maxPackets", config.max_packets);
  config.max_bytes = in.unsigned_value<std::size_t>("maxBytes", config.max_bytes);
  config.max_time_span_ns = in.int64("maxTimeSpanNs", config.max_time_span_ns);
  config.epoch_rule = in.enumeration("epochRule", config.epoch_rule, kEpochRules);
  config.side_inputs_cross_epoch =
      in.boolean("sideInputsCrossEpoch", config.side_inputs_cross_epoch);
  config.watermark = in.enumeration("watermark", config.watermark, kWatermarkSources);
  if (const JsonValue* window = in.get("window")) {
    config.window = decode_window(in.decoder(), window, in.path_of("window"), config.window);
  }
  config.late_output_port = in.string("lateOutputPort", config.late_output_port);
}

}  // namespace

JsonValue encode_param_value(const ParamValue& value) {
  return std::visit(
      [](const auto& v) -> JsonValue {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, bool>) {
          return JsonValue::boolean(v);
        } else if constexpr (std::is_same_v<T, std::int64_t>) {
          return JsonValue::integer(v);
        } else if constexpr (std::is_same_v<T, double>) {
          return JsonValue::number(v);
        } else if constexpr (std::is_same_v<T, std::string>) {
          return JsonValue::string(v);
        } else if constexpr (std::is_same_v<T, std::vector<std::int64_t>>) {
          return encode_array(v, ParamType::IntArray);
        } else if constexpr (std::is_same_v<T, std::vector<double>>) {
          return encode_array(v, ParamType::DoubleArray);
        } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
          return encode_array(v, ParamType::StringArray);
        } else {
          ObjectWriter out;
          out.put("secretRef", JsonValue::string(v.name));
          return out.take();
        }
      },
      value);
}

std::optional<ParamValue> decode_param_value(Decoder& decoder, const JsonValue& value,
                                             const std::string& path, const ParamType* expected) {
  if (value.is_object()) {
    return decode_param_object(decoder, value, path);
  }
  if (expected != nullptr) {
    const bool numeric_to_double = *expected == ParamType::Double && value.is_number();
    const bool array_type = *expected == ParamType::IntArray ||
                            *expected == ParamType::DoubleArray ||
                            *expected == ParamType::StringArray;
    if (numeric_to_double || (array_type && value.is_array())) {
      // Arrays of the wrong element type keep their literal type for check_param().
      Decoder probe;
      std::optional<ParamValue> converted = decode_as(probe, value, path, *expected);
      if (probe.ok()) {
        return converted;
      }
    }
  }
  switch (value.type()) {
    case JsonType::Bool:
      return ParamValue{value.as_bool()};
    case JsonType::Int:
      return ParamValue{value.as_int()};
    case JsonType::Double:
      return ParamValue{value.as_double()};
    case JsonType::String:
      return ParamValue{value.as_string()};
    case JsonType::Array:
      return decode_literal_array(decoder, value, path);
    case JsonType::UInt:
      decoder.fail(path, "integer out of range");
      return std::nullopt;
    default:
      decoder.fail(path, "expected a parameter value, found " + describe(value));
      return std::nullopt;
  }
}

JsonValue encode_params(const ParamSet& params) {
  JsonValue object = JsonValue::object();
  for (const auto& [id, value] : params.entries()) {
    object.set(id, encode_param_value(value));
  }
  return object;
}

ParamSet decode_params(Decoder& decoder, const JsonValue* value, const std::string& path,
                       const std::vector<ParamSpec>* specs) {
  ParamSet params;
  if (value == nullptr) {
    return params;
  }
  if (!value->is_object()) {
    decoder.fail(path, "expected an object of parameter values");
    return params;
  }
  for (const JsonValue::Member& member : value->members()) {
    const ParamType* expected = nullptr;
    if (specs != nullptr) {
      for (const ParamSpec& spec : *specs) {
        if (spec.id == member.first && !spec.sensitive) {
          expected = &spec.type;
        }
      }
    }
    std::optional<ParamValue> param =
        decode_param_value(decoder, member.second, member_path(path, member.first), expected);
    if (param.has_value()) {
      params.set(member.first, std::move(*param));
    }
  }
  return params;
}

JsonValue encode_overlay(const ConfigOverlay& overlay) {
  JsonValue object = JsonValue::object();
  for (const auto& [node, params] : overlay) {
    object.set(node, encode_params(params));
  }
  return object;
}

ConfigOverlay decode_overlay(Decoder& decoder, const JsonValue* value, const std::string& path) {
  ConfigOverlay overlay;
  if (value == nullptr) {
    return overlay;
  }
  if (!value->is_object()) {
    decoder.fail(path, "expected an object of node IDs to parameter values");
    return overlay;
  }
  for (const JsonValue::Member& member : value->members()) {
    overlay[member.first] =
        decode_params(decoder, &member.second, member_path(path, member.first), nullptr);
  }
  return overlay;
}

JsonValue encode_metadata_value(const MetadataValue& value) {
  return std::visit(
      [](const auto& v) -> JsonValue {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, bool>) {
          return JsonValue::boolean(v);
        } else if constexpr (std::is_same_v<T, std::int64_t>) {
          return JsonValue::integer(v);
        } else if constexpr (std::is_same_v<T, double>) {
          return JsonValue::number(v);
        } else {
          return JsonValue::string(v);
        }
      },
      value);
}

std::optional<MetadataValue> decode_metadata_value(Decoder& decoder, const JsonValue& value,
                                                   const std::string& path) {
  switch (value.type()) {
    case JsonType::Bool:
      return MetadataValue{value.as_bool()};
    case JsonType::Int:
      return MetadataValue{value.as_int()};
    case JsonType::Double:
      return MetadataValue{value.as_double()};
    case JsonType::String:
      return MetadataValue{value.as_string()};
    case JsonType::UInt:
      decoder.fail(path, "integer out of range");
      return std::nullopt;
    default:
      decoder.fail(path, "expected a boolean, integer, number or string, found " + describe(value));
      return std::nullopt;
  }
}

JsonValue encode_metadata(const Metadata& metadata) {
  JsonValue object = JsonValue::object();
  for (const auto& [key, value] : metadata.entries()) {
    object.set(key, encode_metadata_value(value));
  }
  return object;
}

void decode_metadata(Decoder& decoder, const JsonValue* value, const std::string& path,
                     Metadata& out) {
  if (value == nullptr) {
    return;
  }
  if (!value->is_object()) {
    decoder.fail(path, "expected an object of metadata values");
    return;
  }
  for (const JsonValue::Member& member : value->members()) {
    const std::string at = member_path(path, member.first);
    std::optional<MetadataValue> entry = decode_metadata_value(decoder, member.second, at);
    if (!entry.has_value()) {
      return;
    }
    Status status;
    if (const auto* b = std::get_if<bool>(&*entry)) {
      status = out.set_bool(member.first, *b);
    } else if (const auto* i = std::get_if<std::int64_t>(&*entry)) {
      status = out.set_int(member.first, *i);
    } else if (const auto* d = std::get_if<double>(&*entry)) {
      status = out.set_double(member.first, *d);
    } else {
      status = out.set_string(member.first, std::get<std::string>(*entry));
    }
    if (!status.ok()) {
      decoder.fail(at, status.message());
      return;
    }
  }
}

JsonValue encode_packet(const Packet& packet, bool all, Decoder& errors, const std::string& path) {
  if (packet.payload_count() > 0) {
    errors.fail(path, "packet payloads cannot be represented in text");
  }
  ObjectWriter out(all);
  JsonValue header = encode_header(packet.header(), all);
  const bool has_header = header.size() > 0;
  out.put_if("header", std::move(header), has_header);
  out.put_if("metadata", encode_metadata(packet.metadata()), !packet.metadata().empty());
  return out.take();
}

Packet decode_packet(Decoder& decoder, const JsonValue& value, const std::string& path) {
  Packet packet;
  ObjectReader in(decoder, &value, path);
  packet.header() = decode_header_fields(decoder, in.get("header"), in.path_of("header"));
  decode_metadata(decoder, in.get("metadata"), in.path_of("metadata"), packet.metadata());
  in.finish();
  return packet;
}

JsonValue encode_budget(const MatcherBudget& budget, bool all) {
  ObjectWriter out(all);
  out.put_if("maxPackets", JsonValue::unsigned_integer(budget.max_packets),
             budget.max_packets != 0);
  out.put_if("maxBytes", JsonValue::unsigned_integer(budget.max_bytes), budget.max_bytes != 0);
  return out.take();
}

MatcherBudget decode_budget(Decoder& decoder, const JsonValue* value, const std::string& path) {
  MatcherBudget budget;
  ObjectReader in(decoder, value, path);
  budget.max_packets = in.unsigned_value<std::size_t>("maxPackets", 0);
  budget.max_bytes = in.unsigned_value<std::size_t>("maxBytes", 0);
  in.finish();
  return budget;
}

InputGroupConfig base_group_config(MatcherKind matcher) {
  switch (matcher) {
    case MatcherKind::ZipByOrder:
      return InputGroupConfig::zip_by_order();
    case MatcherKind::ExactKey:
      return InputGroupConfig::exact_key({});
    case MatcherKind::NearestTimestamp:
      return InputGroupConfig::nearest_timestamp({}, 0);
    case MatcherKind::LatestValue:
      return InputGroupConfig::latest_value({});
    case MatcherKind::LatestBefore:
      return InputGroupConfig::latest_before({});
    case MatcherKind::WindowJoin:
      return InputGroupConfig::window_join({});
    case MatcherKind::AnyInput:
      return InputGroupConfig::any_input();
    case MatcherKind::BarrierAll:
      return InputGroupConfig::barrier_all();
    case MatcherKind::Custom:
      return InputGroupConfig::custom({});
  }
  return {};
}

JsonValue encode_group_config(const InputGroupConfig& config, bool all, Decoder& errors,
                              const std::string& path) {
  const InputGroupConfig base = base_group_config(config.matcher);
  ObjectWriter out(all);
  out.put("matcher", name_of(kMatcherKinds, config.matcher));
  out.put_if("customMatcher", JsonValue::string(config.custom_matcher),
             !config.custom_matcher.empty());
  out.put_if("customParams", encode_metadata(config.custom_params), !config.custom_params.empty());
  out.put_if("roles", encode_roles(config.roles), !config.roles.empty());
  encode_group_rules(out, config, base);
  encode_group_bounds(out, config, base);
  out.put_if("defaults",
             encode_defaults(config.defaults, all, errors, member_path(path, "defaults")),
             !config.defaults.empty());
  return out.take();
}

InputGroupConfig decode_group_config(Decoder& decoder, const JsonValue& value,
                                     const std::string& path) {
  ObjectReader in(decoder, &value, path);
  const MatcherKind matcher = in.enumeration("matcher", MatcherKind::ZipByOrder, kMatcherKinds);
  InputGroupConfig config = base_group_config(matcher);
  config.custom_matcher = in.string("customMatcher", config.custom_matcher);
  decode_metadata(decoder, in.get("customParams"), in.path_of("customParams"),
                  config.custom_params);
  config.roles = decode_roles(decoder, in.get("roles"), in.path_of("roles"));
  decode_group_rules(in, config);
  decode_group_bounds(in, config);
  config.defaults = decode_defaults(decoder, in.get("defaults"), in.path_of("defaults"));
  in.finish();
  return config;
}

bool same_edge_options(const EdgeOptions& a, const EdgeOptions& b) noexcept {
  return a.policy == b.policy && a.max_packets == b.max_packets && a.max_bytes == b.max_bytes &&
         a.max_staged_packets == b.max_staged_packets && a.sample_every == b.sample_every &&
         a.spill.max_packets == b.spill.max_packets && a.spill.max_bytes == b.spill.max_bytes &&
         a.latency_budget_ns == b.latency_budget_ns && !a.coalesce && !b.coalesce;
}

JsonValue encode_edge_options(const EdgeOptions& options, bool all, Decoder& errors,
                              const std::string& path) {
  if (options.coalesce) {
    errors.fail(path, "a coalesce function cannot be represented in text");
  }
  const EdgeOptions base;
  ObjectWriter out(all);
  out.put_if("policy", name_of(kQueueFullPolicies, options.policy), options.policy != base.policy);
  out.put_if("maxPackets", JsonValue::unsigned_integer(options.max_packets),
             options.max_packets != base.max_packets);
  out.put_if("maxBytes", JsonValue::unsigned_integer(options.max_bytes),
             options.max_bytes != base.max_bytes);
  out.put_if("maxStagedPackets", JsonValue::unsigned_integer(options.max_staged_packets),
             options.max_staged_packets != base.max_staged_packets);
  out.put_if("sampleEvery", JsonValue::unsigned_integer(options.sample_every),
             options.sample_every != base.sample_every);
  if (all || options.spill.max_packets != base.spill.max_packets ||
      options.spill.max_bytes != base.spill.max_bytes) {
    ObjectWriter spill(all);
    spill.put_if("maxPackets", JsonValue::unsigned_integer(options.spill.max_packets),
                 options.spill.max_packets != base.spill.max_packets);
    spill.put_if("maxBytes", JsonValue::unsigned_integer(options.spill.max_bytes),
                 options.spill.max_bytes != base.spill.max_bytes);
    out.put("spill", spill.take());
  }
  out.put_if("latencyBudgetNs", JsonValue::integer(options.latency_budget_ns),
             options.latency_budget_ns != base.latency_budget_ns);
  return out.take();
}

EdgeOptions decode_edge_options(Decoder& decoder, const JsonValue& value, const std::string& path) {
  EdgeOptions options;
  ObjectReader in(decoder, &value, path);
  options.policy = in.enumeration("policy", options.policy, kQueueFullPolicies);
  options.max_packets = in.unsigned_value<std::size_t>("maxPackets", options.max_packets);
  options.max_bytes = in.unsigned_value<std::size_t>("maxBytes", options.max_bytes);
  options.max_staged_packets =
      in.unsigned_value<std::size_t>("maxStagedPackets", options.max_staged_packets);
  options.sample_every = in.unsigned_value<std::uint32_t>("sampleEvery", options.sample_every);
  if (const JsonValue* spill = in.get("spill")) {
    ObjectReader s(decoder, spill, in.path_of("spill"));
    options.spill.max_packets =
        s.unsigned_value<std::size_t>("maxPackets", options.spill.max_packets);
    options.spill.max_bytes = s.unsigned_value<std::size_t>("maxBytes", options.spill.max_bytes);
    s.finish();
  }
  options.latency_budget_ns = in.int64("latencyBudgetNs", options.latency_budget_ns);
  in.finish();
  return options;
}

}  // namespace fe::text::detail
