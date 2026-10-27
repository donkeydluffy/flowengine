// Memory domain transfers (FR-DATA-011, FR-DATA-023): the converter registry, fe.transfer
// nodes inserted by GraphBuilder or named by the graph, and their copy accounting.
#include "flowengine/memory_transfer.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/copy_stats.h"
#include "flowengine/debug.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "test_support.h"

namespace {

constexpr std::size_t kPayload = 4096;
constexpr std::uint64_t kPackets = 5;

// ExternalDevice -> HostHeap by copy: this build's pools allocate HostHeap only, so the
// device buffers of these tests are host buffers behind a device port.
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

// Registers DeviceDownload for the lifetime of a test.
class ScopedConverter {
 public:
  ScopedConverter() {
    REQUIRE(fe::MemoryDomainConverterRegistry::global()
                .register_converter(std::make_shared<DeviceDownload>())
                .ok());
  }
  ScopedConverter(const ScopedConverter&) = delete;
  ScopedConverter& operator=(const ScopedConverter&) = delete;
  ScopedConverter(ScopedConverter&&) = delete;
  ScopedConverter& operator=(ScopedConverter&&) = delete;
  ~ScopedConverter() {
    (void)fe::MemoryDomainConverterRegistry::global().unregister_converter(
        fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap);
  }
};

struct Seen {
  std::atomic<int> packets{0};
  std::atomic<int> wrong{0};
  std::atomic<const std::byte*> data{nullptr};
  std::atomic<fe::MemoryDomain> domain{fe::MemoryDomain::RemoteBlob};
};

// A source of `packets` packets with one kPayload payload each (byte i == (seq + i) % 251) on
// a port in `source_domain`, and a sink in `sink_domain` checking the bytes.
void add_types(fe::NodeRegistry& registry, const fe::BufferPool& pool,
               fe::MemoryDomain source_domain, fe::MemoryDomain sink_domain, Seen& seen,
               std::uint64_t packets = kPackets) {
  auto next = std::make_shared<std::atomic<std::uint64_t>>(0);
  fe_test::NodeHooks source;
  source.process = [&pool, next, packets](fe::ProcessContext& ctx) {
    const std::uint64_t seq = next->fetch_add(1);
    FE_ASSIGN_OR_RETURN(fe::WritableLease lease, pool.acquire(kPayload));
    for (std::size_t i = 0; i < kPayload; ++i) {
      lease.data()[i] = static_cast<std::byte>((seq + i) % 251);
    }
    fe::Packet packet;
    packet.header().sequence = seq;
    FE_RETURN_IF_ERROR(packet.metadata().set_int("seq", static_cast<std::int64_t>(seq)));
    FE_ASSIGN_OR_RETURN(fe::BufferView view,
                        fe::BufferView::create(std::move(lease).publish(), 0, kPayload));
    FE_RETURN_IF_ERROR(packet.add_payload(view.with_plane(1)));
    if (seq + 1 == packets) {
      ctx.source_done();
    }
    return ctx.emit(0, std::move(packet));
  };
  fe::NodeDescriptor source_type = fe_test::describe("t.source", {}, {"out"});
  source_type.outputs[0].memory_domain = source_domain;
  fe_test::add_type(registry, source_type, source);

  fe_test::NodeHooks sink;
  sink.process = [&seen](fe::ProcessContext& ctx) {
    const fe::Packet* packet = ctx.input(0);
    const fe::BufferView& view = packet->payload(0);
    const std::uint64_t seq = packet->header().sequence;
    bool same =
        view.length() == kPayload && view.plane() == 1 && packet->metadata().find("seq") != nullptr;
    for (std::size_t i = 0; same && i < kPayload; ++i) {
      same = view.data()[i] == static_cast<std::byte>((seq + i) % 251);
    }
    if (!same) {
      seen.wrong.fetch_add(1);
    }
    seen.data.store(view.data());
    seen.domain.store(view.memory_domain());
    seen.packets.fetch_add(1);
    return fe::Status();
  };
  fe::NodeDescriptor sink_type = fe_test::describe("t.sink", {"in"}, {});
  sink_type.inputs[0].memory_domain = sink_domain;
  fe_test::add_type(registry, sink_type, sink);
}

// A HostHeap sink that holds its first packet for 50 ms while the rest arrive.
void add_slow_sink(fe::NodeRegistry& registry, Seen& seen) {
  fe_test::NodeHooks sink;
  sink.process = [&seen](fe::ProcessContext&) {
    if (seen.packets.fetch_add(1) == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    return fe::Status();
  };
  fe_test::add_type(registry, fe_test::describe("t.slow_sink", {"in"}, {}), sink);
}

const fe::EdgeMetrics* find_edge(const std::vector<fe::EdgeMetrics>& metrics,
                                 const std::string& id) {
  for (const fe::EdgeMetrics& m : metrics) {
    if (m.id == id) {
      return &m;
    }
  }
  return nullptr;
}

const fe::NodeMetrics* find_metrics(const std::vector<fe::NodeMetrics>& metrics,
                                    const std::string& id) {
  for (const fe::NodeMetrics& m : metrics) {
    if (m.id == id) {
      return &m;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE("The converter registry keeps one converter per domain pair") {
  fe::MemoryDomainConverterRegistry registry;
  CHECK(registry.find(fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap) == nullptr);
  CHECK(registry.register_converter(nullptr).code() == fe::StatusCode::InvalidArgument);
  REQUIRE(registry.register_converter(std::make_shared<DeviceDownload>()).ok());
  CHECK(registry.register_converter(std::make_shared<DeviceDownload>()).code() ==
        fe::StatusCode::AlreadyExists);
  CHECK(registry.find(fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap) != nullptr);
  CHECK(registry.find(fe::MemoryDomain::HostHeap, fe::MemoryDomain::ExternalDevice) == nullptr);
  REQUIRE(registry.pairs().size() == 1);
  CHECK(registry.pairs()[0].first == fe::MemoryDomain::ExternalDevice);
  REQUIRE(
      registry.unregister_converter(fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap)
          .ok());
  CHECK(registry.unregister_converter(fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap)
            .code() == fe::StatusCode::NotFound);
}

// HostHeap -> ExternalDevice: no pool allocates the target domain.
class DeviceUpload final : public fe::MemoryDomainConverter {
 public:
  fe::MemoryDomain from() const noexcept override { return fe::MemoryDomain::HostHeap; }
  fe::MemoryDomain to() const noexcept override { return fe::MemoryDomain::ExternalDevice; }
  fe::Result<fe::BufferHandle> convert(const fe::BufferHandle& /*source*/,
                                       const fe::BufferPool& /*target*/) const override {
    return fe::internal_error("unreachable");
  }
};

TEST_CASE("A converter into a domain no pool allocates is refused") {
  fe::MemoryDomainConverterRegistry registry;
  const fe::Status status = registry.register_converter(std::make_shared<DeviceUpload>());
  CHECK(status.code() == fe::StatusCode::InvalidArgument);
  CHECK(status.message() ==
        "memory domain converter HostHeap -> ExternalDevice: no buffer pool allocates "
        "ExternalDevice in this build");
}

TEST_CASE("The built-in converters are those of the build") {
  const auto pairs = fe::MemoryDomainConverterRegistry::global().pairs();
#ifdef FE_WITH_SHM_IPC
  REQUIRE(pairs.size() == 2);
  CHECK(pairs[0] == std::make_pair(fe::MemoryDomain::HostHeap, fe::MemoryDomain::SharedMemory));
  CHECK(pairs[1] == std::make_pair(fe::MemoryDomain::SharedMemory, fe::MemoryDomain::HostHeap));
#else
  CHECK(pairs.empty());
#endif
}

TEST_CASE("An edge between memory domains without a converter is refused as before") {
  fe::NodeRegistry registry;
  fe::NodeDescriptor source = fe_test::describe("t.source", {}, {"out"});
  source.outputs[0].memory_domain = fe::MemoryDomain::ExternalDevice;
  fe_test::add_type(registry, source, {});
  fe::NodeDescriptor sink = fe_test::describe("t.sink", {"in"}, {});
#ifndef FE_WITH_SHM_IPC
  sink.inputs[0].memory_domain = fe::MemoryDomain::SharedMemory;
#endif
  fe_test::add_type(registry, sink, {});
  fe::GraphBuilder builder("g", registry);
  builder.add_node("a", "t.source").add_node("b", "t.sink").connect({"a", "out"}, {"b", "in"});
  const fe::Result<fe::GraphRevision> graph = builder.build();
  REQUIRE_FALSE(graph.ok());
  CHECK(graph.status().code() == fe::StatusCode::InvalidArgument);
#ifdef FE_WITH_SHM_IPC
  CHECK(graph.status().message() ==
        "graph 'g': edge 'a.out->b.in': memory domains differ (ExternalDevice -> HostHeap); "
        "insert an explicit transfer node");
#else
  CHECK(graph.status().message() ==
        "graph 'g': edge 'a.out->b.in': memory domains differ (ExternalDevice -> SharedMemory); "
        "insert an explicit transfer node");
#endif
}

TEST_CASE("GraphBuilder inserts a transfer node on an edge between memory domains") {
  const ScopedConverter converter;
  fe::NodeRegistry registry;
  fe::NodeDescriptor source = fe_test::describe("t.source", {}, {"out"});
  source.outputs[0].memory_domain = fe::MemoryDomain::ExternalDevice;
  fe_test::add_type(registry, source, {});
  fe_test::add_type(registry, fe_test::describe("t.sink", {"in"}, {}), {});
  fe::GraphBuilder builder("g", registry);
  builder.add_node("a", "t.source")
      .add_node("b", "t.sink")
      .add_node("fe-transfer-a-out-b-in", "t.source")
      .connect({"a", "out"}, {"b", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::DropOldest, 3));
  const fe::GraphRevision graph = fe_test::build(builder);

  // The ID would collide with a node of the graph.
  const std::string id = "fe-transfer-a-out-b-in-2";
  REQUIRE(graph.transfers().size() == 1);
  const fe::GraphTransfer& transfer = graph.transfers()[0];
  CHECK(transfer.node == id);
  CHECK(transfer.edge == "a.out->b.in");
  CHECK(transfer.from_domain == fe::MemoryDomain::ExternalDevice);
  CHECK(transfer.to_domain == fe::MemoryDomain::HostHeap);
  const fe::GraphNode* node = graph.find_node(id);
  REQUIRE(node != nullptr);
  CHECK(node->type_id == fe::kTransferNodeType);
  CHECK(node->descriptor.inputs[0].memory_domain == fe::MemoryDomain::ExternalDevice);
  CHECK(node->descriptor.outputs[0].memory_domain == fe::MemoryDomain::HostHeap);
  CHECK(node->descriptor.inputs[0].data_type == "test.frame");
  REQUIRE(graph.edges().size() == 2);
  CHECK(graph.edges()[0].id == "a.out->b.in");  // the edge into the node keeps the ID
  CHECK(graph.edges()[0].to.node == id);
  CHECK(graph.edges()[0].options.policy == fe::QueueFullPolicy::DropOldest);
  CHECK(graph.edges()[0].options.max_packets == 3);
  CHECK(graph.edges()[1].id == id + ".out->b.in");
  CHECK(graph.edges()[1].options.policy == fe::QueueFullPolicy::Block);
  CHECK(graph.edges()[1].options.max_packets == 1);

  // A builder started from the revision has the edge as connected and inserts the same node.
  const fe::GraphBuilder again(graph, registry);
  const fe::GraphRevision rebuilt = fe_test::build(again);
  REQUIRE(rebuilt.transfers().size() == 1);
  CHECK(rebuilt.transfers()[0].node == id);
  CHECK(rebuilt.nodes().size() == graph.nodes().size());
  REQUIRE(rebuilt.edges().size() == 2);
  CHECK(rebuilt.edges()[0].id == graph.edges()[0].id);
  CHECK(rebuilt.edges()[0].options.max_packets == 3);
  CHECK(rebuilt.edges()[1].id == graph.edges()[1].id);

  // Edges cannot name an inserted node: it is not part of the graph as connected.
  fe::GraphBuilder tapped("g", registry);
  tapped.add_node("a", "t.source")
      .add_node("b", "t.sink")
      .add_node("c", "t.sink")
      .connect({"a", "out"}, {"b", "in"})
      .connect({"fe-transfer-a-out-b-in", "out"}, {"c", "in"});
  const fe::Status unknown = tapped.build().status();
  CHECK(unknown.code() == fe::StatusCode::NotFound);
  CHECK(unknown.message() ==
        "graph 'g': edge 'fe-transfer-a-out-b-in.out->c.in': unknown node "
        "'fe-transfer-a-out-b-in'");
  CHECK(tapped.check().size() == 1);

  // The same edge twice is still a duplicate.
  fe::GraphBuilder twice("g", registry);
  twice.add_node("a", "t.source")
      .add_node("b", "t.sink")
      .connect({"a", "out"}, {"b", "in"})
      .connect({"a", "out"}, {"b", "in"});
  CHECK(twice.build().status().code() == fe::StatusCode::AlreadyExists);
}

TEST_CASE("An inserted transfer node converts every payload and counts it") {
  const ScopedConverter converter;
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 8);
  Seen seen;
  fe::NodeRegistry registry;
  add_types(registry, pool, fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap, seen);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.source")
      .add_node("sink", "t.sink")
      .connect({"src", "out"}, {"sink", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);
  fe::EngineOptions options;
  options.hooks.copy_stats = &stats;
  const auto engine = fe_test::make_engine(std::move(options));
  auto instance = engine->instantiate(graph);
  REQUIRE(instance.ok());
  REQUIRE((*instance)->run_single_shot({}).ok());

  CHECK(seen.packets.load() == static_cast<int>(kPackets));
  CHECK(seen.wrong.load() == 0);
  CHECK(seen.domain.load() == fe::MemoryDomain::HostHeap);
  const fe::CopyStatsSnapshot copies = stats.snapshot();
  CHECK(copies.transfer_copies == kPackets);
  CHECK(copies.transfer_bytes == kPackets * kPayload);
  CHECK(copies.copies == kPackets);
  CHECK(copies.bytes_copied == kPackets * kPayload);
  const std::vector<fe::NodeMetrics> metrics = (*instance)->node_metrics();
  const fe::NodeMetrics* transfer = find_metrics(metrics, "fe-transfer-src-out-sink-in");
  REQUIRE(transfer != nullptr);
  CHECK(transfer->type_id == fe::kTransferNodeType);
  CHECK(transfer->conversions == kPackets);
  CHECK(transfer->conversion_bytes == kPackets * kPayload);
  CHECK(transfer->outputs == kPackets);
  const fe::NodeMetrics* sink = find_metrics(metrics, "sink");
  REQUIRE(sink != nullptr);
  CHECK(sink->conversions == 0);
  CHECK(pool.stats().in_use_blocks == 0);
}

TEST_CASE("An explicit fe.transfer node works like an inserted one") {
  const ScopedConverter converter;
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 8);
  Seen seen;
  fe::NodeRegistry registry;
  add_types(registry, pool, fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap, seen);
  fe::NodeOptions transfer;
  transfer.config.set("from", fe::ParamValue{std::string("ExternalDevice")})
      .set("to", fe::ParamValue{std::string("HostHeap")})
      .set("max_blocks", fe::ParamValue{static_cast<std::int64_t>(kPackets)});
  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.source")
      .add_node("move", std::string(fe::kTransferNodeType), transfer)
      .add_node("sink", "t.sink")
      .connect({"src", "out"}, {"move", "in"})
      .connect({"move", "out"}, {"sink", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);
  CHECK(graph.transfers().empty());
  fe::EngineOptions options;
  options.hooks.copy_stats = &stats;
  const auto engine = fe_test::make_engine(std::move(options));
  auto instance = engine->instantiate(graph);
  REQUIRE(instance.ok());
  REQUIRE((*instance)->run_single_shot({}).ok());
  CHECK(seen.packets.load() == static_cast<int>(kPackets));
  CHECK(seen.wrong.load() == 0);
  CHECK(stats.snapshot().transfer_copies == kPackets);
  const std::vector<fe::NodeMetrics> metrics = (*instance)->node_metrics();
  const fe::NodeMetrics* move = find_metrics(metrics, "move");
  REQUIRE(move != nullptr);
  CHECK(move->conversions == kPackets);

  // A builder started from the revision keeps the explicit node.
  const fe::GraphRevision rebuilt = fe_test::build(fe::GraphBuilder(graph, registry));
  CHECK(rebuilt.find_node("move") != nullptr);
  CHECK(rebuilt.transfers().empty());
}

TEST_CASE("An explicit fe.transfer node's output edge holds one packet unless configured") {
  const ScopedConverter converter;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 8);
  Seen seen;
  Seen unused;
  fe::NodeRegistry registry;
  add_types(registry, pool, fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap, unused);
  add_slow_sink(registry, seen);
  // Fewer converted buffers than packets: while the sink holds the first packet, a 16-packet
  // output edge would let the node convert every other one, and the fifth acquire would fail.
  fe::NodeOptions transfer;
  transfer.config.set("from", fe::ParamValue{std::string("ExternalDevice")})
      .set("to", fe::ParamValue{std::string("HostHeap")})
      .set("max_blocks", fe::ParamValue{std::int64_t{4}});
  const auto graph = [&](std::optional<fe::EdgeOptions> out) {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("src", "t.source")
        .add_node("move", std::string(fe::kTransferNodeType), transfer)
        .add_node("sink", "t.slow_sink")
        .connect({"src", "out"}, {"move", "in"})
        .connect({"move", "out"}, {"sink", "in"}, std::move(out));
    return fe_test::build(builder);
  };
  const auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(graph(std::nullopt));
  REQUIRE(instance.ok());
  const fe::Result<fe::SingleShotResult> result = (*instance)->run_single_shot({});
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  CHECK(seen.packets.load() == static_cast<int>(kPackets));
  const std::vector<fe::EdgeMetrics> edges = (*instance)->edge_metrics();
  const fe::EdgeMetrics* out = find_edge(edges, "move.out->sink.in");
  REQUIRE(out != nullptr);
  CHECK(out->policy == fe::QueueFullPolicy::Block);
  CHECK(out->max_packets == 1);
  const fe::EdgeMetrics* in = find_edge(edges, "src.out->move.in");
  REQUIRE(in != nullptr);
  CHECK(in->max_packets == 16);

  // An explicitly configured capacity is kept.
  auto configured =
      engine->instantiate(graph(fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 16)));
  REQUIRE(configured.ok());
  const std::vector<fe::EdgeMetrics> configured_edges = (*configured)->edge_metrics();
  out = find_edge(configured_edges, "move.out->sink.in");
  REQUIRE(out != nullptr);
  CHECK(out->max_packets == 16);
}

TEST_CASE("A graph output bound to an fe.transfer node holds one packet unless configured") {
  const ScopedConverter converter;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 8);
  Seen seen;
  fe::NodeRegistry registry;
  add_types(registry, pool, fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap, seen);
  fe::NodeOptions transfer;
  transfer.config.set("from", fe::ParamValue{std::string("ExternalDevice")})
      .set("to", fe::ParamValue{std::string("HostHeap")});
  const auto graph = [&](std::optional<fe::EdgeOptions> out) {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("src", "t.source")
        .add_node("move", std::string(fe::kTransferNodeType), transfer)
        .connect({"src", "out"}, {"move", "in"})
        .add_output("frames", {"move", "out"}, std::move(out));
    return fe_test::build(builder);
  };
  const fe::GraphRevision bound = graph(std::nullopt);
  REQUIRE(bound.outputs().size() == 1);
  CHECK(bound.outputs()[0].options.policy == fe::QueueFullPolicy::Block);
  CHECK(bound.outputs()[0].options.max_packets == 1);
  const auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(bound);
  REQUIRE(instance.ok());
  const fe::Result<fe::SingleShotResult> result = (*instance)->run_single_shot({});
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  CHECK(result->outputs.at("frames").size() == kPackets);
  const std::vector<fe::EdgeMetrics> edges = (*instance)->edge_metrics();
  const fe::EdgeMetrics* out = find_edge(edges, "move.out->output:frames");
  REQUIRE(out != nullptr);
  CHECK(out->max_packets == 1);

  // An explicitly configured capacity is kept.
  const fe::GraphRevision configured =
      graph(fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 16));
  CHECK(configured.outputs()[0].options.max_packets == 16);
}

TEST_CASE("An edge's latency budget reaches the consumer behind an inserted transfer node") {
  const ScopedConverter converter;
  fe::NodeRegistry registry;
  fe::NodeDescriptor source = fe_test::describe("t.source", {}, {"out"});
  source.outputs[0].memory_domain = fe::MemoryDomain::ExternalDevice;
  fe_test::add_type(registry, source, {});
  fe_test::add_type(registry, fe_test::describe("t.sink", {"in"}, {}), {});
  // The consumer sets no budget of its own: its Drop policy needs the edge's (FR-QOS-003).
  fe::NodeOptions sink;
  sink.deadline = fe::DeadlineHint{0, fe::DeadlineMissPolicy::Drop};
  fe::EdgeOptions edge;
  edge.latency_budget_ns = 2'000'000;
  fe::GraphBuilder builder("g", registry);
  builder.add_node("a", "t.source")
      .add_node("b", "t.sink", sink)
      .connect({"a", "out"}, {"b", "in"}, edge);
  const fe::GraphRevision graph = fe_test::build(builder);
  REQUIRE(graph.edges().size() == 2);
  CHECK(graph.edges()[0].options.latency_budget_ns == 2'000'000);  // into the transfer node
  CHECK(graph.edges()[1].options.latency_budget_ns == 2'000'000);  // into the consumer
  CHECK(graph.edges()[1].options.max_packets == 1);
}

#ifdef FE_HAVE_DEBUG  // needs a debug session to stop at the edge
TEST_CASE("The ID of an edge with an inserted transfer names the transfer's input edge") {
  const ScopedConverter converter;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 8);
  Seen seen;
  fe::NodeRegistry registry;
  add_types(registry, pool, fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap, seen);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.source")
      .add_node("sink", "t.sink")
      .connect({"src", "out"}, {"sink", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 8));
  const fe::GraphRevision graph = fe_test::build(builder);
  const std::string edge = "src.out->sink.in";
  const std::string node = "fe-transfer-src-out-sink-in";
  REQUIRE(graph.transfers().size() == 1);
  CHECK(graph.transfers()[0].edge == edge);
  const auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(graph);
  REQUIRE(instance.ok());
  fe::Result<std::unique_ptr<fe::DebugSession>> opened = (*instance)->open_debug_session();
  REQUIRE(opened.ok());
  std::unique_ptr<fe::DebugSession> session = std::move(opened).value();
  fe::BreakpointSpec spec;
  spec.kind = fe::BreakpointKind::Edge;
  spec.edge = edge;
  spec.condition = "sequence == 1";
  const fe::Result<std::uint64_t> breakpoint = session->add_breakpoint(spec);
  INFO(breakpoint.status().to_string());
  REQUIRE(breakpoint.ok());
  fe::RunOptions options;
  options.mode = fe::RunMode::FiniteBatch;
  REQUIRE((*instance)->start(std::move(options)).ok());
  const fe::Result<fe::DebugStop> stop = session->wait_stop(30'000'000'000);
  REQUIRE(stop.ok());
  CHECK(stop->breakpoint == *breakpoint);
  CHECK(stop->edge == edge);
  CHECK(stop->node == node);  // the consumer of the source domain's packets
  REQUIRE(stop->packet.has_value());
  CHECK(stop->packet->sequence == 1);
  session.reset();  // resumes the stop
  const fe::Result<fe::RunResult> result = (*instance)->wait(30'000'000'000);
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  CHECK(seen.packets.load() == static_cast<int>(kPackets));

  // Its metrics carry the edge's own options; the edge out of the node keeps its ID.
  const std::vector<fe::EdgeMetrics> edges = (*instance)->edge_metrics();
  const fe::EdgeMetrics* in = find_edge(edges, edge);
  REQUIRE(in != nullptr);
  CHECK(in->max_packets == 8);
  const fe::EdgeMetrics* out = find_edge(edges, node + ".out->sink.in");
  REQUIRE(out != nullptr);
  CHECK(out->max_packets == 1);
}
#endif

TEST_CASE("An explicit fe.transfer node needs valid domains and a converter") {
  fe::NodeRegistry registry;
  const auto build = [&registry](fe::ParamSet config) {
    fe::NodeOptions options;
    options.config = std::move(config);
    fe::GraphBuilder builder("g", registry);
    builder.add_node("move", std::string(fe::kTransferNodeType), options);
    return builder.build().status();
  };
  CHECK(build({}).code() == fe::StatusCode::InvalidArgument);
  fe::ParamSet same;
  same.set("from", fe::ParamValue{std::string("HostHeap")})
      .set("to", fe::ParamValue{std::string("HostHeap")});
  CHECK(build(same).code() == fe::StatusCode::InvalidArgument);
  fe::ParamSet unknown;
  unknown.set("from", fe::ParamValue{std::string("Heap")})
      .set("to", fe::ParamValue{std::string("HostHeap")});
  CHECK(build(unknown).code() == fe::StatusCode::InvalidArgument);
  fe::ParamSet missing;
  missing.set("from", fe::ParamValue{std::string("RemoteBlob")})
      .set("to", fe::ParamValue{std::string("HostHeap")});
  const fe::Status status = build(missing);
  CHECK(status.code() == fe::StatusCode::NotFound);
  CHECK(status.message() ==
        "graph 'g': node 'move': no memory domain converter RemoteBlob -> HostHeap is "
        "registered");
}

TEST_CASE("A deployment value cannot change a transfer node's domains") {
  const ScopedConverter converter;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 8);
  Seen seen;
  fe::NodeRegistry registry;
  add_types(registry, pool, fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap, seen);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.source")
      .add_node("sink", "t.sink")
      .connect({"src", "out"}, {"sink", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);
  fe::InstanceOptions options;
  options.deployment.params["fe-transfer-src-out-sink-in"].set(
      "to", fe::ParamValue{std::string("SharedMemory")});
  const auto engine = fe_test::make_engine();
  const auto instance = engine->instantiate(graph, options);
  REQUIRE_FALSE(instance.ok());
  CHECK(instance.status().message().find("from and to must stay ExternalDevice -> HostHeap") !=
        std::string::npos);
}

TEST_CASE("An exhausted transfer pool holds the transfer node back until a buffer returns") {
  // The node converts into 4 buffers; downstream, a pass-through node forwards them zero-copy
  // into a 16-packet edge while the sink holds its first packet, so more converted buffers
  // would be alive at once than the pool has.
  constexpr std::uint64_t kMany = 40;
  const ScopedConverter converter;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 64);
  Seen seen;
  Seen unused;
  fe::NodeRegistry registry;
  add_types(registry, pool, fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap, seen,
            kMany);
  add_slow_sink(registry, unused);
  fe_test::NodeHooks forward;
  forward.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
  fe_test::add_type(registry, fe_test::describe("t.forward", {"in"}, {"out"}), forward);
  fe::NodeOptions transfer;
  transfer.config.set("from", fe::ParamValue{std::string("ExternalDevice")})
      .set("to", fe::ParamValue{std::string("HostHeap")})
      .set("max_blocks", fe::ParamValue{std::int64_t{4}});
  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.source")
      .add_node("move", std::string(fe::kTransferNodeType), transfer)
      .add_node("fwd", "t.forward")
      .add_node("slow", "t.slow_sink")
      .add_node("sink", "t.sink")
      .connect({"src", "out"}, {"move", "in"})
      .connect({"move", "out"}, {"fwd", "in"})
      .connect({"fwd", "out"}, {"slow", "in"})
      .connect({"fwd", "out"}, {"sink", "in"});
  const auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  const fe::Result<fe::SingleShotResult> result = (*instance)->run_single_shot({});
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  CHECK(seen.packets.load() == static_cast<int>(kMany));
  CHECK(seen.wrong.load() == 0);
  CHECK(unused.packets.load() == static_cast<int>(kMany));
  const std::vector<fe::NodeMetrics> metrics = (*instance)->node_metrics();
  const fe::NodeMetrics* move = find_metrics(metrics, "move");
  REQUIRE(move != nullptr);
  CHECK(move->conversions == kMany);
  CHECK(move->errors == 0);
}

TEST_CASE("A transfer node whose buffers nothing releases fails the run as a stall") {
  // A single-shot run keeps every output until it ends: the third conversion can never get a
  // buffer, and the run must fail rather than wait forever or drop the packets.
  const ScopedConverter converter;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 8);
  Seen seen;
  fe::NodeRegistry registry;
  add_types(registry, pool, fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap, seen);
  fe::NodeOptions transfer;
  transfer.config.set("from", fe::ParamValue{std::string("ExternalDevice")})
      .set("to", fe::ParamValue{std::string("HostHeap")})
      .set("max_blocks", fe::ParamValue{std::int64_t{2}});
  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.source")
      .add_node("move", std::string(fe::kTransferNodeType), transfer)
      .connect({"src", "out"}, {"move", "in"})
      .add_output("frames", {"move", "out"});
  const auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  const fe::Result<fe::SingleShotResult> result = (*instance)->run_single_shot({});
  REQUIRE_FALSE(result.ok());
  CHECK(result.status().code() == fe::StatusCode::Aborted);
  CHECK(result.status().message() ==
        "run stalled: transfer node 'move' waits for a converted buffer, but every buffer of "
        "its pool 'move.transfer' (max_blocks 2) stayed in use for 1000 ms while nothing else "
        "in the graph could run; raise max_blocks or bound what the consumers keep");
}

TEST_CASE("A transfer node waits for buffers a holder outside the graph releases later") {
  // The output callback keeps every packet, and another thread lets them go every 20 ms: the
  // graph goes idle with the pool full each time, and must wait instead of failing.
  const ScopedConverter converter;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 8);
  Seen seen;
  fe::NodeRegistry registry;
  add_types(registry, pool, fe::MemoryDomain::ExternalDevice, fe::MemoryDomain::HostHeap, seen);
  fe::NodeOptions transfer;
  transfer.config.set("from", fe::ParamValue{std::string("ExternalDevice")})
      .set("to", fe::ParamValue{std::string("HostHeap")})
      .set("max_blocks", fe::ParamValue{std::int64_t{2}});
  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.source")
      .add_node("move", std::string(fe::kTransferNodeType), transfer)
      .connect({"src", "out"}, {"move", "in"})
      .add_output("frames", {"move", "out"});
  const auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  std::mutex mutex;
  std::vector<fe::PacketRef> kept;
  std::atomic<int> outputs{0};
  std::atomic<bool> done{false};
  fe::RunOptions options;
  options.on_output = [&](std::string_view /*name*/, const fe::PacketRef& packet) {
    const std::scoped_lock lock(mutex);
    kept.push_back(packet);
    outputs.fetch_add(1);
  };
  REQUIRE((*instance)->start(std::move(options)).ok());
  std::thread releaser([&] {
    while (!done.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      const std::scoped_lock lock(mutex);
      kept.clear();
    }
  });
  const fe::Result<fe::RunResult> result = (*instance)->wait();
  done.store(true);
  releaser.join();
  REQUIRE(result.ok());
  INFO(result->status.to_string());
  CHECK(result->status.ok());
  CHECK(outputs.load() == static_cast<int>(kPackets));
}

TEST_CASE("A packet needing more converted buffers than max_blocks fails the run") {
  const ScopedConverter converter;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 8);
  fe::NodeRegistry registry;
  fe_test::NodeHooks source;
  source.process = [&pool](fe::ProcessContext& ctx) {
    fe::Packet packet;
    for (int i = 0; i < 2; ++i) {
      FE_ASSIGN_OR_RETURN(fe::WritableLease lease, pool.acquire(kPayload));
      FE_ASSIGN_OR_RETURN(fe::BufferView view,
                          fe::BufferView::create(std::move(lease).publish(), 0, kPayload));
      FE_RETURN_IF_ERROR(packet.add_payload(view));
    }
    ctx.source_done();
    return ctx.emit(0, std::move(packet));
  };
  fe::NodeDescriptor source_type = fe_test::describe("t.pair_source", {}, {"out"});
  source_type.outputs[0].memory_domain = fe::MemoryDomain::ExternalDevice;
  fe_test::add_type(registry, source_type, source);
  fe::NodeOptions transfer;
  transfer.config.set("from", fe::ParamValue{std::string("ExternalDevice")})
      .set("to", fe::ParamValue{std::string("HostHeap")})
      .set("max_blocks", fe::ParamValue{std::int64_t{1}});
  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.pair_source")
      .add_node("move", std::string(fe::kTransferNodeType), transfer)
      .connect({"src", "out"}, {"move", "in"})
      .add_output("frames", {"move", "out"});
  const auto engine = fe_test::make_engine();
  const fe::Result<fe::SingleShotResult> result =
      engine->run_single_shot(fe_test::build(builder), {});
  REQUIRE_FALSE(result.ok());
  CHECK(result.status().code() == fe::StatusCode::ResourceExhausted);
  CHECK(result.status().message() ==
        "graph 'g': node 'move' (type fe.transfer) cannot convert its input: pool "
        "'move.transfer' cannot hold the 2 converted buffers of one packet (max_blocks 1)");
}

#ifdef FE_WITH_SHM_IPC
TEST_CASE("Built-in converters move payloads between HostHeap and SharedMemory") {
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 8);
  Seen seen;
  fe::NodeRegistry registry;
  add_types(registry, pool, fe::MemoryDomain::HostHeap, fe::MemoryDomain::SharedMemory, seen);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.source")
      .add_node("sink", "t.sink")
      .connect({"src", "out"}, {"sink", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);
  REQUIRE(graph.transfers().size() == 1);
  fe::EngineOptions options;
  options.hooks.copy_stats = &stats;
  const auto engine = fe_test::make_engine(std::move(options));
  REQUIRE(engine->run_single_shot(graph, {}).ok());
  CHECK(seen.packets.load() == static_cast<int>(kPackets));
  CHECK(seen.wrong.load() == 0);
  CHECK(seen.domain.load() == fe::MemoryDomain::SharedMemory);
  CHECK(stats.snapshot().transfer_copies == kPackets);

  // And back: SharedMemory payloads (from a transfer node) into a HostHeap port.
  Seen back;
  fe::NodeRegistry round;
  add_types(round, pool, fe::MemoryDomain::HostHeap, fe::MemoryDomain::HostHeap, back);
  fe::NodeOptions to_shared;
  to_shared.config.set("from", fe::ParamValue{std::string("HostHeap")})
      .set("to", fe::ParamValue{std::string("SharedMemory")});
  fe::NodeOptions to_heap;
  to_heap.config.set("from", fe::ParamValue{std::string("SharedMemory")})
      .set("to", fe::ParamValue{std::string("HostHeap")});
  fe::GraphBuilder there_and_back("g", round);
  there_and_back.add_node("src", "t.source")
      .add_node("up", std::string(fe::kTransferNodeType), to_shared)
      .add_node("down", std::string(fe::kTransferNodeType), to_heap)
      .add_node("sink", "t.sink")
      .connect({"src", "out"}, {"up", "in"})
      .connect({"up", "out"}, {"down", "in"})
      .connect({"down", "out"}, {"sink", "in"});
  REQUIRE(engine->run_single_shot(fe_test::build(there_and_back), {}).ok());
  CHECK(back.packets.load() == static_cast<int>(kPackets));
  CHECK(back.wrong.load() == 0);
  CHECK(back.domain.load() == fe::MemoryDomain::HostHeap);
  CHECK(stats.snapshot().transfer_copies == 3 * kPackets);
}
#endif
