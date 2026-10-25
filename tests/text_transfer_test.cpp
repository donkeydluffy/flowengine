// Memory domain transfers in documents (FR-DATA-011, FR-GRAPH-012): the compile report and
// validation list inserted fe.transfer nodes, saved documents leave them out, and a document
// may name the node explicitly.
#include <algorithm>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/device_backend.h"
#include "flowengine/graph.h"
#include "flowengine/memory_transfer.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"
#include "flowengine/text/validation.h"

#include "doctest/doctest.h"
#include "engine_support.h"

namespace {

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

struct Fixture {
  fe::NodeRegistry registry;
  fe::text::ValidationOptions options;
  Fixture() {
    fe::NodeDescriptor device = fe_test::describe("t.device", {}, {"out"});
    device.outputs[0].memory_domain = fe::MemoryDomain::ExternalDevice;
    fe_test::add_type(registry, device, {});
    fe::NodeDescriptor pinned = fe_test::describe("t.pinned", {}, {"out"});
    pinned.outputs[0].memory_domain = fe::MemoryDomain::HostPinned;
    fe_test::add_type(registry, pinned, {});
    fe_test::add_type(registry, fe_test::describe("t.sink", {"in"}, {}), {});
    options.registry = &registry;
  }
};

std::string graph_doc(const std::string& nodes, const std::string& edges) {
  return R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "g", "nodes": [)" + nodes +
         R"(], "edges": [)" + edges + "]}";
}

const std::string kDevice = graph_doc(
    R"({"id": "cam", "type": "t.device"}, {"id": "sink", "type": "t.sink"})",
    R"({"from": "cam.out", "to": "sink.in", "options": {"policy": "DropOldest", "maxPackets": 2}})");

}  // namespace

TEST_CASE("The compile report lists the transfer node inserted on an edge between domains") {
  REQUIRE(fe::MemoryDomainConverterRegistry::global()
              .register_converter(std::make_shared<DeviceDownload>())
              .ok());
  Fixture f;
  const fe::text::CompileReport report = fe::text::compile_report(kDevice, f.options);
  INFO(fe::text::format_diagnostics(report.validation));
  REQUIRE(report.validation.ok());
  REQUIRE(report.validation.diagnostics.size() == 1);
  const fe::text::Diagnostic& info = report.validation.diagnostics[0];
  CHECK(info.severity == fe::text::Severity::Info);
  CHECK(info.code == "graph.memory-transfer");
  CHECK(info.path == "$.edges[0]");
  CHECK(info.message.find("transfer node 'fe-transfer-cam-out-sink-in' is inserted") !=
        std::string::npos);

  REQUIRE(report.graphs.size() == 1);
  const fe::text::GraphReport& g = report.graphs[0];
  REQUIRE(g.transfers.size() == 1);
  CHECK(g.transfers[0].node == "fe-transfer-cam-out-sink-in");
  CHECK(g.transfers[0].edge == "cam.out->sink.in");
  CHECK(g.transfers[0].from == fe::MemoryDomain::ExternalDevice);
  CHECK(g.transfers[0].to == fe::MemoryDomain::HostHeap);
  CHECK(g.transfers[0].inserted);
  CHECK(std::any_of(g.copies.begin(), g.copies.end(), [](const fe::text::ReportCopy& c) {
    return c.kind == "memory-domain" && c.where == "cam.out->sink.in";
  }));
  const std::string text = fe::text::format_report(report);
  CHECK(text.find("    fe-transfer-cam-out-sink-in: ExternalDevice -> HostHeap, inserted on edge "
                  "cam.out->sink.in\n") != std::string::npos);
  const fe::text::JsonValue json = fe::text::report_to_json(report);
  const fe::text::JsonValue* transitions =
      json.find("graphs")->items().at(0).find("memoryDomainTransitions");
  REQUIRE(transitions != nullptr);
  REQUIRE(transitions->size() == 1);
  const fe::text::JsonValue& item = transitions->items().at(0);
  CHECK(item.find("node")->as_string() == "fe-transfer-cam-out-sink-in");
  CHECK(item.find("from")->as_string() == "ExternalDevice");
  CHECK(item.find("inserted")->as_bool());

  // Saving leaves the inserted node out: the document keeps the edge as connected.
  fe::text::LoadOptions load;
  load.registry = &f.registry;
  const fe::Result<fe::GraphRevision> graph = fe::text::load_graph(kDevice, load);
  REQUIRE(graph.ok());
  CHECK(graph->nodes().size() == 3);
  const fe::Result<std::string> saved = fe::text::save_graph(*graph);
  REQUIRE(saved.ok());
  CHECK(saved->find("fe-transfer") == std::string::npos);
  const fe::Result<fe::GraphRevision> reloaded = fe::text::load_graph(*saved, load);
  REQUIRE(reloaded.ok());
  REQUIRE(reloaded->transfers().size() == 1);
  CHECK(reloaded->transfers()[0].node == "fe-transfer-cam-out-sink-in");
  CHECK(reloaded->edges()[0].options.policy == fe::QueueFullPolicy::DropOldest);
  CHECK(reloaded->edges()[0].options.max_packets == 2);
  REQUIRE(fe::MemoryDomainConverterRegistry::global()
              .unregister_converter(fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap)
              .ok());
}

TEST_CASE("Without a converter the edge is a port-type error and the report is empty") {
  Fixture f;
  const std::string text =
      graph_doc(R"({"id": "cam", "type": "t.pinned"}, {"id": "sink", "type": "t.sink"})",
                R"({"from": "cam.out", "to": "sink.in"})");
  const fe::text::CompileReport report = fe::text::compile_report(text, f.options);
  REQUIRE(report.validation.diagnostics.size() == 1);
  CHECK(report.validation.diagnostics[0].code == "graph.port-type");
  CHECK(report.validation.diagnostics[0].path == "$.edges[0]");
  CHECK(report.validation.diagnostics[0].message.find(
            "memory domains differ (HostPinned -> HostHeap); insert an explicit transfer "
            "node") != std::string::npos);
  CHECK(report.graphs.empty());
}

TEST_CASE("A document may name an fe.transfer node") {
  REQUIRE(fe::MemoryDomainConverterRegistry::global()
              .register_converter(std::make_shared<DeviceDownload>())
              .ok());
  Fixture f;
  const std::string text = graph_doc(
      R"({"id": "cam", "type": "t.device"},
         {"id": "move", "type": "fe.transfer", "config": {"from": "ExternalDevice", "to": "HostHeap", "blockSize": 1}},
         {"id": "sink", "type": "t.sink"})",
      R"({"from": "cam.out", "to": "move.in"}, {"from": "move.out", "to": "sink.in"})");
  // "blockSize" is not a parameter of the type.
  fe::text::CompileReport report = fe::text::compile_report(text, f.options);
  CHECK_FALSE(report.validation.ok());
  std::string fixed = text;
  fixed.replace(fixed.find("\"blockSize\": 1"), std::strlen("\"blockSize\": 1"),
                "\"block_size\": 65536");
  report = fe::text::compile_report(fixed, f.options);
  INFO(fe::text::format_diagnostics(report.validation));
  REQUIRE(report.validation.ok());
  CHECK(report.validation.diagnostics.empty());
  REQUIRE(report.graphs.size() == 1);
  REQUIRE(report.graphs[0].transfers.size() == 1);
  CHECK(report.graphs[0].transfers[0].node == "move");
  CHECK_FALSE(report.graphs[0].transfers[0].inserted);
  CHECK(report.graphs[0].transfers[0].edge.empty());

  fe::text::LoadOptions load;
  load.registry = &f.registry;
  const fe::Result<fe::GraphRevision> graph = fe::text::load_graph(fixed, load);
  REQUIRE(graph.ok());
  const fe::Result<std::string> saved = fe::text::save_graph(*graph);
  REQUIRE(saved.ok());
  CHECK(saved->find("\"fe.transfer\"") != std::string::npos);
  // The edge out of the node holds one packet by default; saving writes no options for it,
  // and a capacity the document sets survives a save and a load.
  CHECK(graph->edges()[1].options.max_packets == 1);
  CHECK(saved->find("\"options\"") == std::string::npos);
  std::string sized = fixed;
  sized.replace(sized.find(R"({"from": "move.out", "to": "sink.in"})"),
                std::strlen(R"({"from": "move.out", "to": "sink.in"})"),
                R"({"from": "move.out", "to": "sink.in", "options": {"maxPackets": 16}})");
  const fe::Result<fe::GraphRevision> configured = fe::text::load_graph(sized, load);
  REQUIRE(configured.ok());
  CHECK(configured->edges()[1].options.max_packets == 16);
  const fe::Result<std::string> resaved = fe::text::save_graph(*configured);
  REQUIRE(resaved.ok());
  const fe::Result<fe::GraphRevision> reloaded = fe::text::load_graph(*resaved, load);
  REQUIRE(reloaded.ok());
  CHECK(reloaded->edges()[1].options.max_packets == 16);
  // So does a graph output bound to the node.
  std::string output = fixed;
  output.replace(output.rfind('}'), 1, R"(, "outputs": [{"name": "frames", "from": "move.out"}]})");
  const fe::Result<fe::GraphRevision> bound = fe::text::load_graph(output, load);
  INFO(bound.status().to_string());
  REQUIRE(bound.ok());
  CHECK(bound->outputs()[0].options.max_packets == 1);
  const fe::Result<std::string> bound_saved = fe::text::save_graph(*bound);
  REQUIRE(bound_saved.ok());
  CHECK(bound_saved->find("\"options\"") == std::string::npos);
  REQUIRE(fe::MemoryDomainConverterRegistry::global()
              .unregister_converter(fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap)
              .ok());

  // Without the converter the type is not available.
  report = fe::text::compile_report(fixed, f.options);
  REQUIRE_FALSE(report.validation.ok());
  CHECK(report.validation.diagnostics[0].code == "graph.node-type");
  CHECK(report.validation.diagnostics[0].path == "$.nodes[1].type");
}

TEST_CASE("A GPU node between host nodes: the report lists upload and download, or a clear error") {
  fe::NodeRegistry registry;
  fe_test::add_type(registry, fe_test::describe("t.source", {}, {"out"}), {});
  fe::NodeDescriptor gpu =
      fe_test::describe("t.gpu", {"in"}, {"out"}, fe::Concurrency::gpu_queue_bound());
  gpu.inputs[0].memory_domain = fe::MemoryDomain::GpuDevice;
  gpu.outputs[0].memory_domain = fe::MemoryDomain::GpuDevice;
  fe_test::add_type(registry, gpu, {});
  fe_test::add_type(registry, fe_test::describe("t.sink", {"in"}, {}), {});
  fe::text::ValidationOptions options;
  options.registry = &registry;
  const std::string text = graph_doc(
      R"({"id": "src", "type": "t.source"}, {"id": "gpu", "type": "t.gpu"},
         {"id": "sink", "type": "t.sink"})",
      R"({"from": "src.out", "to": "gpu.in"}, {"from": "gpu.out", "to": "sink.in"})");

  // No backend: the GPU node's ports are a port-type error.
  {
    const fe::text::CompileReport report = fe::text::compile_report(text, options);
    CHECK_FALSE(report.validation.ok());
    CHECK(std::any_of(report.validation.diagnostics.begin(), report.validation.diagnostics.end(),
                      [](const fe::text::Diagnostic& d) {
                        return d.code == "graph.port-type" && d.path == "$.nodes[1]" &&
                               d.message.find(
                                   "input port 'in' is in memory domain GpuDevice, "
                                   "which needs a registered DeviceBackend") != std::string::npos;
                      }));
    CHECK(report.graphs.empty());
  }

  REQUIRE(fe::register_device_backend(fe::emulated_device_backend()).ok());
  const fe::text::CompileReport report = fe::text::compile_report(text, options);
  REQUIRE(fe::unregister_device_backend().ok());
  INFO(fe::text::format_diagnostics(report.validation));
  REQUIRE(report.validation.ok());
  CHECK(std::any_of(report.validation.diagnostics.begin(), report.validation.diagnostics.end(),
                    [](const fe::text::Diagnostic& d) {
                      return d.code == "platform.gpu-queue" &&
                             d.message.find("on a device queue of its own (emulated") !=
                                 std::string::npos;
                    }));
  REQUIRE(report.graphs.size() == 1);
  const fe::text::GraphReport& g = report.graphs[0];
  REQUIRE(g.transfers.size() == 2);
  CHECK(g.transfers[0].node == "fe-transfer-src-out-gpu-in");
  CHECK(g.transfers[0].from == fe::MemoryDomain::HostHeap);
  CHECK(g.transfers[0].to == fe::MemoryDomain::GpuDevice);
  CHECK(g.transfers[1].node == "fe-transfer-gpu-out-sink-in");
  CHECK(g.transfers[1].from == fe::MemoryDomain::GpuDevice);
  CHECK(g.transfers[1].to == fe::MemoryDomain::HostHeap);
  const std::string formatted = fe::text::format_report(report);
  CHECK(formatted.find("    fe-transfer-src-out-gpu-in: HostHeap -> GpuDevice, inserted on edge "
                       "src.out->gpu.in\n") != std::string::npos);
  CHECK(formatted.find("    fe-transfer-gpu-out-sink-in: GpuDevice -> HostHeap, inserted on edge "
                       "gpu.out->sink.in\n") != std::string::npos);
}
