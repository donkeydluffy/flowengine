#include "flowengine/schema_registry.h"

#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/node.h"
#include "flowengine/status.h"

namespace fe {

std::string_view schema_match_kind_name(SchemaMatchKind kind) noexcept {
  switch (kind) {
    case SchemaMatchKind::None:
      return "none";
    case SchemaMatchKind::Exact:
      return "exact";
    case SchemaMatchKind::Range:
      return "range";
  }
  return "unknown";
}

namespace {

Status validate_schema(const SchemaInfo& info) {
  if (info.id == 0) {
    return invalid_argument_error("schema id must not be 0");
  }
  const std::string where = "schema " + std::to_string(info.id) + ": ";
  if (info.name.empty()) {
    return invalid_argument_error(where + "name must not be empty");
  }
  if (info.version == 0) {
    return invalid_argument_error(where + "version must be >= 1");
  }
  if (info.min_readable_version > info.version) {
    return invalid_argument_error(where + "min_readable_version " +
                                  std::to_string(info.min_readable_version) +
                                  " is above the version " + std::to_string(info.version));
  }
  return {};
}

bool same(const SchemaInfo& a, const SchemaInfo& b) {
  return a.name == b.name && a.version == b.version &&
         a.min_readable_version == b.min_readable_version;
}

std::string schema_text(const SchemaInfo& info) {
  return "schema " + std::to_string(info.id) + " '" + info.name + "'";
}

}  // namespace

Status SchemaRegistry::register_schema(SchemaInfo info) {
  FE_RETURN_IF_ERROR(validate_schema(info));
  if (info.min_readable_version == 0) {
    info.min_readable_version = info.version;
  }
  const std::scoped_lock lock(mutex_);
  const auto found = entries_.find(info.id);
  if (found != entries_.end()) {
    if (same(found->second, info)) {
      return {};
    }
    return {StatusCode::AlreadyExists, "schema " + std::to_string(info.id) +
                                           " is already registered as '" + found->second.name +
                                           "' v" + std::to_string(found->second.version)};
  }
  const std::uint32_t id = info.id;
  entries_.emplace(id, std::move(info));
  return {};
}

Status SchemaRegistry::unregister_schema(std::uint32_t id) {
  const std::scoped_lock lock(mutex_);
  if (entries_.erase(id) == 0) {
    return not_found_error("schema " + std::to_string(id) + " is not registered");
  }
  return {};
}

std::optional<SchemaInfo> SchemaRegistry::find(std::uint32_t id) const {
  const std::scoped_lock lock(mutex_);
  const auto found = entries_.find(id);
  if (found == entries_.end()) {
    return std::nullopt;
  }
  return found->second;
}

std::vector<SchemaInfo> SchemaRegistry::schemas() const {
  const std::scoped_lock lock(mutex_);
  std::vector<SchemaInfo> out;
  out.reserve(entries_.size());
  for (const auto& [id, info] : entries_) {
    out.push_back(info);
  }
  return out;
}

Result<SchemaMatch> match_schema(const PortDescriptor& out, const PortDescriptor& in,
                                 const SchemaInfo* registered) {
  SchemaMatch match;
  if (out.schema_id == 0 || in.schema_id == 0) {
    return match;
  }
  if (out.schema_id != in.schema_id) {
    return invalid_argument_error("schema IDs differ");
  }
  const std::uint32_t producer = out.schema_version;
  const std::uint32_t consumer = in.schema_version;
  match.kind = SchemaMatchKind::Exact;
  match.schema_id = in.schema_id;
  match.producer_version = producer;
  match.consumer_version = consumer;
  const SchemaInfo* info = registered;
  const bool versions_set = producer != 0 && consumer != 0;
  if (info == nullptr) {
    if (versions_set && producer != consumer) {
      return invalid_argument_error("versions differ and schema " + std::to_string(in.schema_id) +
                                    " is not registered, so they must be equal");
    }
    return match;
  }
  match.name = info->name;
  match.min_readable_version = info->min_readable_version;
  const std::string text = schema_text(*info);
  for (const std::uint32_t version : {producer, consumer}) {
    if (version > info->version) {
      return invalid_argument_error("version " + std::to_string(version) + " is newer than the " +
                                    text + " registered version " + std::to_string(info->version));
    }
  }
  if (!versions_set || producer == consumer) {
    return match;
  }
  if (producer > consumer) {
    return invalid_argument_error("producer writes version " + std::to_string(producer) + " of " +
                                  text + ", newer than the version " + std::to_string(consumer) +
                                  " the consumer reads");
  }
  if (producer < info->min_readable_version) {
    return invalid_argument_error("producer writes version " + std::to_string(producer) + " of " +
                                  text + ", older than the oldest readable version " +
                                  std::to_string(info->min_readable_version));
  }
  match.kind = SchemaMatchKind::Range;
  return match;
}

Result<SchemaMatch> SchemaRegistry::match(const PortDescriptor& out,
                                          const PortDescriptor& in) const {
  const std::optional<SchemaInfo> info = find(in.schema_id);
  return match_schema(out, in, info.has_value() ? &*info : nullptr);
}

}  // namespace fe
