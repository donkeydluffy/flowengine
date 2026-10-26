// Schema Registry: stable schema IDs with a current version and the older versions a
// reader of that schema can still read (FR-DATA-030, FR-GRAPH-002, FR-GRAPH-004).
#pragma once

#include <cstdint>
#include <map>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/node.h"
#include "flowengine/status.h"

namespace fe {

// A registered schema. Versions only grow: `version` is the newest one and a reader built
// against it reads the versions `min_readable_version`..`version`.
struct SchemaInfo {
  // PortDescriptor::schema_id; must not be 0.
  std::uint32_t id = 0;
  // Human-readable name, shown in compile reports and error messages.
  std::string name;
  // Current (newest) version, >= 1.
  std::uint32_t version = 1;
  // Oldest version still readable, 1..version; 0 = `version` (no older version is readable).
  std::uint32_t min_readable_version = 0;
};

// How the schemas of the two ports of an edge were matched.
enum class SchemaMatchKind : std::uint8_t {
  // A port declares no schema ID: nothing to match.
  None = 0,
  // The same ID and the same version, or a version a port leaves unspecified (0). This is
  // the only rule for a schema that is not registered.
  Exact = 1,
  // A registered schema whose consumer reads the older version the producer writes.
  Range = 2,
};

std::string_view schema_match_kind_name(SchemaMatchKind kind) noexcept;

// The outcome of matching the schemas of an edge, as the compile report lists it.
struct SchemaMatch {
  SchemaMatchKind kind = SchemaMatchKind::None;
  std::uint32_t schema_id = 0;
  // Name and oldest readable version of the registered schema; empty and 0 when the
  // schema is not registered.
  std::string name;
  std::uint32_t min_readable_version = 0;
  // Port versions, 0 = unspecified.
  std::uint32_t producer_version = 0;
  std::uint32_t consumer_version = 0;
};

// The rule of SchemaRegistry::match for a schema looked up elsewhere: `registered` is the
// entry of the ports' schema ID, nullptr when it is not registered. Code that checks packets
// against the ports of a built graph (GraphRevision::schemas()) uses it, taking the producer
// side from the packet.
Result<SchemaMatch> match_schema(const PortDescriptor& out, const PortDescriptor& in,
                                 const SchemaInfo* registered);

// Thread-safe registry of schemas, kept by a NodeRegistry (NodeRegistry::schemas()) so every
// graph build, document validation and compile report that takes a NodeRegistry uses it.
//
// An edge whose ports both declare a schema ID needs the same ID. A schema that is not
// registered then needs equal versions when both are set (the rule before the registry
// existed). For a registered schema the consumer reads the producer's version when the two
// are equal, or when the producer's is older than the consumer's and not older than
// `min_readable_version`; newer producer data is never read, and neither port may name a
// version above the registered one.
class SchemaRegistry {
 public:
  SchemaRegistry() = default;
  ~SchemaRegistry() = default;
  SchemaRegistry(const SchemaRegistry&) = delete;
  SchemaRegistry& operator=(const SchemaRegistry&) = delete;
  SchemaRegistry(SchemaRegistry&&) = delete;
  SchemaRegistry& operator=(SchemaRegistry&&) = delete;

  // InvalidArgument for ID 0, an empty name, version 0 or a readable range outside
  // 1..version. AlreadyExists when the ID is registered with other values; registering
  // identical values again succeeds. Graph revisions built before keep the match they got.
  Status register_schema(SchemaInfo info);
  // NotFound when not registered.
  Status unregister_schema(std::uint32_t id);

  std::optional<SchemaInfo> find(std::uint32_t id) const;
  // Registered schemas by ascending ID.
  std::vector<SchemaInfo> schemas() const;

  // Matches the schemas of an edge from `out` to `in` (data types are checked by the
  // caller). InvalidArgument names why they do not match.
  Result<SchemaMatch> match(const PortDescriptor& out, const PortDescriptor& in) const;

 private:
  mutable std::mutex mutex_;
  std::map<std::uint32_t, SchemaInfo> entries_;
};

}  // namespace fe
