// Parameter schema checks and override-chain resolution (PRD §13).
#include "flowengine/config.h"

#include <algorithm>
#include <cmath>
#include <cstdint>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/status.h"

#include "internal/config_resolve.h"
#include "internal/identifiers.h"

namespace fe {
namespace {

bool is_param_identifier(std::string_view id) noexcept {
  return !id.empty() && std::all_of(id.begin(), id.end(), [](char c) {
    return detail::is_identifier_char(c) || c == '.';
  });
}

std::string format_double(double value) {
  std::ostringstream out;
  out.precision(17);
  out << value;
  return out.str();
}

template <typename T>
std::string join(const std::vector<T>& values) {
  std::string out = "[";
  for (std::size_t i = 0; i < values.size(); ++i) {
    if (i > 0) {
      out += ", ";
    }
    if constexpr (std::is_same_v<T, std::string>) {
      out += "\"" + values[i] + "\"";
    } else if constexpr (std::is_same_v<T, double>) {
      out += format_double(values[i]);
    } else {
      out += std::to_string(values[i]);
    }
  }
  return out + "]";
}

std::string_view value_kind(const ParamValue& value) noexcept {
  switch (value.index()) {
    case 0:
      return "Bool";
    case 1:
      return "Int";
    case 2:
      return "Double";
    case 3:
      return "String";
    case 4:
      return "IntArray";
    case 5:
      return "DoubleArray";
    case 6:
      return "StringArray";
    default:
      return "SecretRef";
  }
}

Status type_error(const ParamSpec& spec, const ParamValue& value) {
  return invalid_argument_error("parameter '" + spec.id + "' is " +
                                std::string(param_type_name(spec.type)) + ", got a " +
                                std::string(value_kind(value)) + " value");
}

Status check_range(const ParamSpec& spec, double value) {
  if ((spec.min.has_value() && value < *spec.min) || (spec.max.has_value() && value > *spec.max)) {
    std::string range = "[" + (spec.min.has_value() ? format_double(*spec.min) : "-inf") + ", " +
                        (spec.max.has_value() ? format_double(*spec.max) : "inf") + "]";
    return out_of_range_error("parameter '" + spec.id + "': " + format_double(value) +
                              " is outside " + range);
  }
  return {};
}

template <typename T>
Status check_items(const ParamSpec& spec, const std::vector<T>& items) {
  if (spec.max_items != 0 && items.size() > spec.max_items) {
    return out_of_range_error("parameter '" + spec.id + "': " + std::to_string(items.size()) +
                              " elements exceed max_items " + std::to_string(spec.max_items));
  }
  if constexpr (!std::is_same_v<T, std::string>) {
    for (const T item : items) {
      FE_RETURN_IF_ERROR(check_range(spec, static_cast<double>(item)));
    }
  }
  return {};
}

Status check_int(const ParamSpec& spec, const ParamValue& value) {
  const auto* v = std::get_if<std::int64_t>(&value);
  return v != nullptr ? check_range(spec, static_cast<double>(*v)) : type_error(spec, value);
}

Status check_double(const ParamSpec& spec, const ParamValue& value) {
  if (const auto* v = std::get_if<std::int64_t>(&value)) {
    return check_range(spec, static_cast<double>(*v));
  }
  const auto* v = std::get_if<double>(&value);
  if (v == nullptr) {
    return type_error(spec, value);
  }
  if (!std::isfinite(*v)) {
    return out_of_range_error("parameter '" + spec.id + "' is not a finite number");
  }
  return check_range(spec, *v);
}

Status check_enum(const ParamSpec& spec, const ParamValue& value) {
  const auto* v = std::get_if<std::string>(&value);
  if (v == nullptr) {
    return type_error(spec, value);
  }
  if (std::find(spec.enum_values.begin(), spec.enum_values.end(), *v) == spec.enum_values.end()) {
    return out_of_range_error("parameter '" + spec.id + "': \"" + *v + "\" is not one of " +
                              join(spec.enum_values));
  }
  return {};
}

template <typename T>
Status check_array(const ParamSpec& spec, const ParamValue& value) {
  const auto* v = std::get_if<std::vector<T>>(&value);
  if (v == nullptr) {
    return type_error(spec, value);
  }
  if constexpr (std::is_same_v<T, double>) {
    if (!std::all_of(v->begin(), v->end(), [](double item) { return std::isfinite(item); })) {
      return out_of_range_error("parameter '" + spec.id + "' has a non-finite element");
    }
  }
  return check_items(spec, *v);
}

}  // namespace

std::string_view param_type_name(ParamType type) noexcept {
  switch (type) {
    case ParamType::Bool:
      return "Bool";
    case ParamType::Int:
      return "Int";
    case ParamType::Double:
      return "Double";
    case ParamType::String:
      return "String";
    case ParamType::Enum:
      return "Enum";
    case ParamType::IntArray:
      return "IntArray";
    case ParamType::DoubleArray:
      return "DoubleArray";
    case ParamType::StringArray:
      return "StringArray";
  }
  return "Unknown";
}

std::string_view update_mode_name(UpdateMode mode) noexcept {
  switch (mode) {
    case UpdateMode::Hot:
      return "Hot";
    case UpdateMode::Warm:
      return "Warm";
    case UpdateMode::Cold:
      return "Cold";
  }
  return "Unknown";
}

std::string_view param_category_name(ParamCategory category) noexcept {
  switch (category) {
    case ParamCategory::Engine:
      return "Engine";
    case ParamCategory::NodeConstruction:
      return "NodeConstruction";
    case ParamCategory::Initialization:
      return "Initialization";
    case ParamCategory::Deployment:
      return "Deployment";
    case ParamCategory::Run:
      return "Run";
    case ParamCategory::Runtime:
      return "Runtime";
  }
  return "Unknown";
}

std::string_view param_layer_name(ParamLayer layer) noexcept {
  switch (layer) {
    case ParamLayer::TypeDefault:
      return "TypeDefault";
    case ParamLayer::Graph:
      return "Graph";
    case ParamLayer::Deployment:
      return "Deployment";
    case ParamLayer::Run:
      return "Run";
    case ParamLayer::Runtime:
      return "Runtime";
  }
  return "Unknown";
}

std::string_view effect_boundary_name(EffectBoundary boundary) noexcept {
  switch (boundary) {
    case EffectBoundary::Immediate:
      return "Immediate";
    case EffectBoundary::NextPacket:
      return "NextPacket";
    case EffectBoundary::NextFrameBarrier:
      return "NextFrameBarrier";
    case EffectBoundary::NextWatermark:
      return "NextWatermark";
    case EffectBoundary::NamedBarrier:
      return "NamedBarrier";
    case EffectBoundary::Timestamp:
      return "Timestamp";
  }
  return "Unknown";
}

std::string param_value_to_string(const ParamValue& value) {
  return std::visit(
      [](const auto& v) -> std::string {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, bool>) {
          return v ? "true" : "false";
        } else if constexpr (std::is_same_v<T, std::int64_t>) {
          return std::to_string(v);
        } else if constexpr (std::is_same_v<T, double>) {
          return format_double(v);
        } else if constexpr (std::is_same_v<T, std::string>) {
          return "\"" + v + "\"";
        } else if constexpr (std::is_same_v<T, SecretRef>) {
          return "secret:" + v.name;
        } else {
          return join(v);
        }
      },
      value);
}

ParamSet& ParamSet::set(std::string id, ParamValue value) {
  values_.insert_or_assign(std::move(id), std::move(value));
  return *this;
}

const ParamValue* ParamSet::find(std::string_view id) const noexcept {
  const auto it = values_.find(id);
  return it != values_.end() ? &it->second : nullptr;
}

bool ParamSet::erase(std::string_view id) noexcept {
  const auto it = values_.find(id);
  if (it == values_.end()) {
    return false;
  }
  values_.erase(it);
  return true;
}

Status check_param(const ParamSpec& spec, const ParamValue& value) {
  if (const auto* secret = std::get_if<SecretRef>(&value)) {
    if (!spec.sensitive) {
      return invalid_argument_error("parameter '" + spec.id +
                                    "' is not sensitive and does not take a SecretRef");
    }
    if (secret->name.empty()) {
      return invalid_argument_error("parameter '" + spec.id + "': empty SecretRef name");
    }
    return {};
  }
  if (spec.sensitive) {
    return invalid_argument_error("parameter '" + spec.id +
                                  "' is sensitive: set it with a SecretRef, never a plain value");
  }
  switch (spec.type) {
    case ParamType::Bool:
      return std::holds_alternative<bool>(value) ? Status() : type_error(spec, value);
    case ParamType::Int:
      return check_int(spec, value);
    case ParamType::Double:
      return check_double(spec, value);
    case ParamType::String:
      return std::holds_alternative<std::string>(value) ? Status() : type_error(spec, value);
    case ParamType::Enum:
      return check_enum(spec, value);
    case ParamType::IntArray:
      return check_array<std::int64_t>(spec, value);
    case ParamType::DoubleArray:
      return check_array<double>(spec, value);
    case ParamType::StringArray:
      return check_array<std::string>(spec, value);
  }
  return type_error(spec, value);
}

Status validate_param_specs(const std::vector<ParamSpec>& specs) {
  std::set<std::string_view> ids;
  for (const ParamSpec& spec : specs) {
    if (!is_param_identifier(spec.id)) {
      return invalid_argument_error("invalid parameter id '" + spec.id + "'");
    }
    if (!ids.insert(spec.id).second) {
      return invalid_argument_error("duplicate parameter id '" + spec.id + "'");
    }
    if (spec.min.has_value() && spec.max.has_value() && *spec.min > *spec.max) {
      return invalid_argument_error("parameter '" + spec.id + "': min > max");
    }
    if ((spec.type == ParamType::Enum) == spec.enum_values.empty()) {
      return invalid_argument_error("parameter '" + spec.id +
                                    "': enum_values are required for Enum parameters and "
                                    "allowed for them only");
    }
    const std::set<std::string> unique(spec.enum_values.begin(), spec.enum_values.end());
    if (unique.size() != spec.enum_values.size()) {
      return invalid_argument_error("parameter '" + spec.id + "': duplicate enum values");
    }
    if ((spec.category == ParamCategory::Engine ||
         spec.category == ParamCategory::NodeConstruction) &&
        spec.update_mode != UpdateMode::Cold) {
      return invalid_argument_error("parameter '" + spec.id +
                                    "': " + std::string(param_category_name(spec.category)) +
                                    " parameters are Cold");
    }
    if (spec.immediate_safe && spec.update_mode != UpdateMode::Hot) {
      return invalid_argument_error("parameter '" + spec.id +
                                    "': only Hot parameters can be immediate_safe");
    }
    if (spec.default_value.has_value()) {
      const Status status = check_param(spec, *spec.default_value);
      if (!status.ok()) {
        return {status.code(), "default value: " + status.message()};
      }
    }
  }
  return {};
}

namespace detail {

std::uint64_t fnv1a(std::string_view text, std::uint64_t seed) noexcept {
  std::uint64_t hash = seed;
  for (const char c : text) {
    hash ^= static_cast<std::uint8_t>(c);
    hash *= 1099511628211ULL;
  }
  return hash;
}

const ParamSpec* find_spec(const std::vector<ParamSpec>& specs, std::string_view id) noexcept {
  for (const ParamSpec& spec : specs) {
    if (spec.id == id) {
      return &spec;
    }
  }
  return nullptr;
}

Status check_layer(const std::vector<ParamSpec>& specs, const ParamSet& layer,
                   const std::string& where) {
  for (const auto& entry : layer.entries()) {
    const ParamSpec* spec = find_spec(specs, entry.first);
    if (spec == nullptr) {
      return not_found_error(where + ": no parameter '" + entry.first + "' is declared");
    }
    const Status status = check_param(*spec, entry.second);
    if (!status.ok()) {
      return {status.code(), where + ": " + status.message()};
    }
  }
  return {};
}

namespace {

// Integers of Double parameters become doubles.
ParamValue as_declared(const ParamSpec* spec, const ParamValue& value) {
  if (spec != nullptr && spec->type == ParamType::Double &&
      std::holds_alternative<std::int64_t>(value)) {
    return ParamValue{static_cast<double>(std::get<std::int64_t>(value))};
  }
  return value;
}

}  // namespace

Result<ParamSet> effective_values(const std::vector<ParamSpec>& specs, const ParamLayers& layers,
                                  const std::string& where) {
  ParamSet out;
  for (const ParamSpec& spec : specs) {
    const ParamValue* value = layers.runtime.find(spec.id);
    for (const ParamSet* layer : {&layers.run, &layers.deployment, &layers.graph}) {
      if (value == nullptr) {
        value = layer->find(spec.id);
      }
    }
    if (value != nullptr) {
      out.set(spec.id, *value);
      continue;
    }
    if (spec.default_value.has_value()) {
      // The analyzer loses the has_value() check across the loop above.
      out.set(spec.id, *spec.default_value);  // NOLINT(bugprone-unchecked-optional-access)
      continue;
    }
    return invalid_argument_error((where.empty() ? "" : where + ": ") + "parameter '" + spec.id +
                                  "' has no default and no layer sets it");
  }
  return out;
}

Result<ParamSet> resolve_values(const std::vector<ParamSpec>& specs, const ParamSet& effective,
                                const SecretResolver& resolver, const std::string& where) {
  ParamSet out;
  for (const auto& entry : effective.entries()) {
    const ParamSpec* spec = find_spec(specs, entry.first);
    if (const auto* secret = std::get_if<SecretRef>(&entry.second)) {
      if (!resolver) {
        return failed_precondition_error(where + ": parameter '" + entry.first +
                                         "' references secret '" + secret->name +
                                         "' but the engine has no secret resolver");
      }
      Result<std::string> resolved = resolver(secret->name);
      if (!resolved.ok()) {
        // The resolver's message is not repeated: it might quote the secret.
        return failed_precondition_error(where + ": parameter '" + entry.first + "': secret '" +
                                         secret->name + "' cannot be resolved (" +
                                         std::string(status_code_name(resolved.status().code())) +
                                         ")");
      }
      out.set(entry.first, std::move(resolved).value());
    } else {
      out.set(entry.first, as_declared(spec, entry.second));
    }
  }
  return out;
}

Result<ParamSet> resolve_arguments(const std::vector<ParamSpec>& specs, const ParamSet& args,
                                   const SecretResolver& resolver, const std::string& where) {
  FE_RETURN_IF_ERROR(check_layer(specs, args, where));
  ParamLayers layers;
  layers.runtime = args;
  FE_ASSIGN_OR_RETURN(ParamSet effective, effective_values(specs, layers, where));
  return resolve_values(specs, effective, resolver, where);
}

std::string param_summary(const std::vector<ParamSpec>& specs, const ParamSet& values) {
  std::string out;
  for (const auto& entry : values.entries()) {
    if (!out.empty()) {
      out += ", ";
    }
    const ParamSpec* spec = find_spec(specs, entry.first);
    const bool redact =
        spec != nullptr && spec->sensitive && !std::holds_alternative<SecretRef>(entry.second);
    out += entry.first + "=" + (redact ? "<redacted>" : param_value_to_string(entry.second));
  }
  return out;
}

std::string param_digest(const std::vector<ParamSpec>& specs, const ParamSet& values) {
  std::uint64_t hash = fnv1a(param_summary(specs, values));
  std::string text(16, '0');
  for (std::size_t i = text.size(); i-- > 0; hash >>= 4U) {
    text[i] = "0123456789abcdef"[hash & 0xFU];
  }
  return text;
}

}  // namespace detail

Result<ParamSet> effective_params(const std::vector<ParamSpec>& specs, const ParamSet& graph,
                                  const ParamSet& deployment, const ParamSet& run) {
  detail::ParamLayers layers;
  layers.graph = graph;
  layers.deployment = deployment;
  layers.run = run;
  FE_ASSIGN_OR_RETURN(const ParamSet effective, detail::effective_values(specs, layers, {}));
  ParamSet out;
  for (const auto& entry : effective.entries()) {
    out.set(entry.first, detail::as_declared(detail::find_spec(specs, entry.first), entry.second));
  }
  return out;
}

}  // namespace fe
