// Schema Registry (FR-DATA-030): registration, the compile check by version range
// (FR-GRAPH-004) and the schema matches of the compile report (FR-GRAPH-012).
#include "flowengine/schema_registry.h"

#include <cstdint>
#include <cstring>
#include <memory>
#include <optional>
#include <string>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/graph.h"
#include "flowengine/memory_transfer.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"
#include "flowengine/text/validation.h"

#include "doctest/doctest.h"
#include "engine_support.h"

namespace {

constexpr std::uint32_t kFrame = 7;

class DeviceDownload final : public fe::MemoryDomainConverter {
 public:
  fe::MemoryDomain from() const noexcept override { return fe::MemoryDomain::ExternalDevice; }
  fe::MemoryDomain to() const noexcept override { return fe::MemoryDomain::HostHeap; }
  fe::Result<fe::BufferHandle> convert(const fe::BufferHandle& source,
                                       const fe::BufferPool& target) const override {
    FE_ASSIGN_OR_RETURN(fe::WritableLease lease, target.acquire(source.size()));
    std::memcpy(lease.data(), source.data(), source.size());
    return std::move(lease).publish();
  }
};

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): ID then version, as on a port.
fe::PortDescriptor port(std::uint32_t id, std::uint32_t version) {
  fe::PortDescriptor p;
  p.id = "p";
  p.schema_id = id;
  p.schema_version = version;
  return p;
}

// Node types "t.out<v>" produce schema 7 at version v, "t.in<v>" consume it at version v.
void populate(fe::NodeRegistry& registry) {
  for (const std::uint32_t version : {1U, 2U, 3U, 4U}) {
    fe::NodeDescriptor out = fe_test::describe("t.out" + std::to_string(version), {}, {"out"});
    out.outputs[0].schema_id = kFrame;
    out.outputs[0].schema_version = version;
    fe_test::add_type(registry, out, {});
    fe::NodeDescriptor in = fe_test::describe("t.in" + std::to_string(version), {"in"}, {});
    in.inputs[0].schema_id = kFrame;
    in.inputs[0].schema_version = version;
    fe_test::add_type(registry, in, {});
  }
  fe_test::add_type(registry, fe_test::describe("t.plain_out", {}, {"out"}), {});
}

fe::Status build(const fe::NodeRegistry& registry, const std::string& source,
                 const std::string& sink) {
  fe::GraphBuilder builder("g", registry);
  builder.add_node("a", source).add_node("b", sink).connect({"a", "out"}, {"b", "in"});
  return builder.build().status();
}

std::string document(const std::string& source, const std::string& sink) {
  return R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "g", "nodes": [)"
         R"({"id": "a", "type": ")" +
         source + R"("}, {"id": "b", "type": ")" + sink +
         R"("}], "edges": [{"from": "a.out", "to": "b.in"}]})";
}

}  // namespace

TEST_CASE("The registry validates, finds and lists schemas") {
  fe::SchemaRegistry schemas;
  CHECK(schemas.register_schema({0, "x", 1, 0}).code() == fe::StatusCode::InvalidArgument);
  CHECK(schemas.register_schema({5, "", 1, 0}).code() == fe::StatusCode::InvalidArgument);
  CHECK(schemas.register_schema({5, "x", 0, 0}).code() == fe::StatusCode::InvalidArgument);
  CHECK(schemas.register_schema({5, "x", 2, 3}).code() == fe::StatusCode::InvalidArgument);
  CHECK(schemas.schemas().empty());

  REQUIRE(schemas.register_schema({9, "late", 2, 0}).ok());
  REQUIRE(schemas.register_schema({5, "frame", 4, 2}).ok());
  // The same values again are accepted; others are a conflict.
  CHECK(schemas.register_schema({5, "frame", 4, 2}).ok());
  CHECK(schemas.register_schema({5, "frame", 5, 2}).code() == fe::StatusCode::AlreadyExists);

  // min_readable_version 0 means only the current version.
  const std::optional<fe::SchemaInfo> late = schemas.find(9);
  REQUIRE(late.has_value());
  CHECK(late.value().min_readable_version == 2);
  CHECK_FALSE(schemas.find(6).has_value());
  const std::vector<fe::SchemaInfo> all = schemas.schemas();
  REQUIRE(all.size() == 2);
  CHECK(all[0].id == 5);
  CHECK(all[1].id == 9);

  CHECK(schemas.unregister_schema(5).ok());
  CHECK(schemas.unregister_schema(5).code() == fe::StatusCode::NotFound);
}

TEST_CASE("A registered schema is read at older versions within its range") {
  fe::NodeRegistry registry;
  populate(registry);
  REQUIRE(registry.schemas().register_schema({kFrame, "frame", 4, 2}).ok());

  // Same version, and older versions down to the oldest readable one.
  CHECK(build(registry, "t.out3", "t.in3").ok());
  CHECK(build(registry, "t.out2", "t.in3").ok());
  CHECK(build(registry, "t.out2", "t.in4").ok());
  CHECK(build(registry, "t.out3", "t.in4").ok());
  CHECK(build(registry, "t.out4", "t.in4").ok());
}

TEST_CASE("A version outside the range is rejected with the reason") {
  fe::NodeRegistry registry;
  populate(registry);
  REQUIRE(registry.schemas().register_schema({kFrame, "frame", 4, 2}).ok());

  const fe::Status older = build(registry, "t.out1", "t.in4");
  CHECK(older.code() == fe::StatusCode::InvalidArgument);
  CHECK(older.message().find("producer writes version 1 of schema 7 'frame', older than the "
                             "oldest readable version 2") != std::string::npos);
  CHECK(older.message().find("edge 'a.out->b.in'") != std::string::npos);

  const fe::Status newer = build(registry, "t.out4", "t.in3");
  CHECK(newer.code() == fe::StatusCode::InvalidArgument);
  CHECK(newer.message().find("newer than the version 3 the consumer reads") != std::string::npos);

  // A port naming a version the registry does not know.
  fe::NodeRegistry ahead;
  populate(ahead);
  REQUIRE(ahead.schemas().register_schema({kFrame, "frame", 2, 1}).ok());
  CHECK(build(ahead, "t.out2", "t.in3")
            .message()
            .find("newer than the schema 7 'frame' "
                  "registered version 2") != std::string::npos);
}

TEST_CASE("An unregistered schema keeps the exact version rule") {
  fe::NodeRegistry registry;
  populate(registry);
  CHECK(build(registry, "t.out3", "t.in3").ok());
  const fe::Status status = build(registry, "t.out2", "t.in3");
  CHECK(status.code() == fe::StatusCode::InvalidArgument);
  CHECK(status.message().find("does not match input schema") != std::string::npos);
  CHECK(status.message().find("not registered") != std::string::npos);

  // Schemas belong to one registry: a range registered in another does not apply here.
  fe::NodeRegistry other;
  populate(other);
  REQUIRE(other.schemas().register_schema({kFrame, "frame", 4, 1}).ok());
  CHECK(build(other, "t.out2", "t.in3").ok());
  CHECK_FALSE(build(registry, "t.out2", "t.in3").ok());
}

TEST_CASE("Schema IDs must match and an unspecified side is not checked") {
  fe::SchemaRegistry schemas;
  REQUIRE(schemas.register_schema({kFrame, "frame", 4, 1}).ok());
  CHECK(schemas.match(port(kFrame, 2), port(8, 2)).status().code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(schemas.match(port(0, 0), port(8, 2)).value().kind == fe::SchemaMatchKind::None);
  CHECK(schemas.match(port(kFrame, 0), port(kFrame, 3)).value().kind == fe::SchemaMatchKind::Exact);
  CHECK(schemas.match(port(kFrame, 2), port(kFrame, 0)).value().kind == fe::SchemaMatchKind::Exact);
  const fe::SchemaMatch range = schemas.match(port(kFrame, 2), port(kFrame, 3)).value();
  CHECK(range.kind == fe::SchemaMatchKind::Range);
  CHECK(range.name == "frame");
  CHECK(range.producer_version == 2);
  CHECK(range.consumer_version == 3);
  CHECK(range.min_readable_version == 1);
}

TEST_CASE("The compile report lists the schema match used on each edge") {
  fe::NodeRegistry registry;
  populate(registry);
  REQUIRE(registry.schemas().register_schema({kFrame, "frame", 4, 2}).ok());
  fe::text::ValidationOptions options;
  options.registry = &registry;

  fe::text::CompileReport report = fe::text::compile_report(document("t.out2", "t.in4"), options);
  INFO(fe::text::format_diagnostics(report.validation));
  REQUIRE(report.validation.ok());
  REQUIRE(report.graphs.size() == 1);
  REQUIRE(report.graphs[0].schema_matches.size() == 1);
  const fe::text::ReportSchemaMatch& m = report.graphs[0].schema_matches[0];
  CHECK(m.edge == "a.out->b.in");
  CHECK(m.match.kind == fe::SchemaMatchKind::Range);
  CHECK(m.match.producer_version == 2);
  CHECK(m.match.consumer_version == 4);
  CHECK(fe::text::format_report(report).find("a.out->b.in: schema 7 'frame' producer v2 -> "
                                             "consumer v4, range (reads v2..v4)") !=
        std::string::npos);

  const fe::text::JsonValue json = fe::text::report_to_json(report);
  const fe::text::JsonValue& matches = *json.find("graphs")->items().at(0).find("schemaMatches");
  REQUIRE(matches.size() == 1);
  const fe::text::JsonValue& item = matches.items()[0];
  CHECK(item.find("edge")->as_string() == "a.out->b.in");
  CHECK(item.find("rule")->as_string() == "range");
  CHECK(item.find("name")->as_string() == "frame");
  CHECK(item.find("registered")->as_bool());
  CHECK(item.find("producerVersion")->as_uint() == 2);
  CHECK(item.find("consumerVersion")->as_uint() == 4);
  CHECK(item.find("minReadableVersion")->as_uint() == 2);

  // An exact match of an unregistered schema is listed too; an edge without schemas is not.
  fe::NodeRegistry plain;
  populate(plain);
  options.registry = &plain;
  report = fe::text::compile_report(document("t.out3", "t.in3"), options);
  REQUIRE(report.graphs.size() == 1);
  REQUIRE(report.graphs[0].schema_matches.size() == 1);
  CHECK(report.graphs[0].schema_matches[0].match.kind == fe::SchemaMatchKind::Exact);
  CHECK(fe::text::format_report(report).find(
            "producer v3 -> consumer v3, exact (not registered)") != std::string::npos);
  report = fe::text::compile_report(document("t.plain_out", "t.in3"), options);
  REQUIRE(report.graphs.size() == 1);
  CHECK(report.graphs[0].schema_matches.empty());
  CHECK(fe::text::format_report(report).find("schema matches: none") != std::string::npos);
}

TEST_CASE("Validation rejects an out-of-range edge with graph.port-type") {
  fe::NodeRegistry registry;
  populate(registry);
  REQUIRE(registry.schemas().register_schema({kFrame, "frame", 4, 3}).ok());
  fe::text::ValidationOptions options;
  options.registry = &registry;
  const fe::text::ValidationReport report =
      fe::text::validate_document(document("t.out2", "t.in4"), options);
  REQUIRE(report.diagnostics.size() == 1);
  CHECK(report.diagnostics[0].code == "graph.port-type");
  CHECK(report.diagnostics[0].path == "$.edges[0]");
  CHECK(report.diagnostics[0].message.find("older than the oldest readable version 3") !=
        std::string::npos);
}

TEST_CASE("An edge split by a transfer node keeps its schema match on the edge as connected") {
  REQUIRE(fe::MemoryDomainConverterRegistry::global()
              .register_converter(std::make_shared<DeviceDownload>())
              .ok());
  fe::NodeRegistry registry;
  populate(registry);
  REQUIRE(registry.schemas().register_schema({kFrame, "frame", 4, 2}).ok());
  fe::NodeDescriptor device = fe_test::describe("t.device_out", {}, {"out"});
  device.outputs[0].memory_domain = fe::MemoryDomain::ExternalDevice;
  device.outputs[0].schema_id = kFrame;
  device.outputs[0].schema_version = 3;
  fe_test::add_type(registry, device, {});
  fe::text::ValidationOptions options;
  options.registry = &registry;

  const fe::text::CompileReport report =
      fe::text::compile_report(document("t.device_out", "t.in4"), options);
  INFO(fe::text::format_diagnostics(report.validation));
  REQUIRE(report.validation.ok());
  REQUIRE(report.graphs.size() == 1);
  CHECK(report.graphs[0].transfers.size() == 1);
  REQUIRE(report.graphs[0].schema_matches.size() == 1);
  CHECK(report.graphs[0].schema_matches[0].edge == "a.out->b.in");
  CHECK(report.graphs[0].schema_matches[0].match.kind == fe::SchemaMatchKind::Range);
}

TEST_CASE("A built graph keeps the schemas its ports refer to") {
  fe::NodeRegistry registry;
  populate(registry);
  REQUIRE(registry.schemas().register_schema({kFrame, "frame", 4, 2}).ok());
  REQUIRE(registry.schemas().register_schema({99, "unused", 1, 0}).ok());
  fe::GraphBuilder builder("g", registry);
  builder.add_node("a", "t.out2").add_node("b", "t.in3").connect({"a", "out"}, {"b", "in"});
  const fe::Result<fe::GraphRevision> graph = builder.build();
  REQUIRE(graph.ok());
  // Only the schema a port names, as registered when the graph was built.
  REQUIRE(graph->schemas().size() == 1);
  CHECK(graph->schemas()[0].id == kFrame);
  CHECK(graph->schemas()[0].min_readable_version == 2);
  REQUIRE(registry.schemas().unregister_schema(kFrame).ok());
  REQUIRE(graph->find_schema(kFrame) != nullptr);
  CHECK(graph->find_schema(kFrame)->name == "frame");
  CHECK(graph->find_schema(99) == nullptr);
}
