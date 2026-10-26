// Packet intervention of debug sessions (flowengine/debug.h DebugSession::inject, replace,
// drop, duplicate; FR-DEBUG-005): what the held node receives afterwards, the taint mark,
// the Debug events, edge metrics, payload/schema validation and every refusal.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/debug.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/metrics.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "stream_support.h"
#include "test_support.h"

namespace {

using fe::StatusCode;

constexpr std::int64_t kWait = 30'000'000'000;
constexpr std::uint32_t kSchema = 7;
constexpr const char* kInEdge = "input:in->fwd.in";
constexpr const char* kSinkEdge = "fwd.out->sink.in";

struct Received {
  std::uint64_t sequence = 0;
  std::string label;
  std::size_t bytes = 0;
};

// Graph input "in" -> "fwd" -> "sink" (input port schema kSchema), the sink recording what it
// receives.
struct Chain {
  explicit Chain(fe::EngineOptions options = {})
      : pool(fe_test::make_pool(64, 64)), engine(fe_test::make_engine(std::move(options))) {
    fe_test::NodeHooks forward;
    forward.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
    fe_test::add_type(registry, fe_test::describe("i.forward", {"in"}, {"out"}), forward);
    fe_test::NodeHooks sink;
    sink.process = [this](fe::ProcessContext& ctx) {
      const fe::Packet& packet = *ctx.input_ref(0);
      Received item;
      item.sequence = packet.header().sequence;
      if (const std::string* label = packet.metadata().get<std::string>("label")) {
        item.label = *label;
      }
      for (std::size_t i = 0; i < packet.payload_count(); ++i) {
        item.bytes += packet.payload(i).length();
      }
      const std::scoped_lock lock(mutex);
      received.push_back(std::move(item));
      return fe::Status();
    };
    fe::NodeDescriptor sink_type = fe_test::describe("i.sink", {"in"}, {});
    sink_type.inputs[0].schema_id = kSchema;
    sink_type.inputs[0].schema_version = 3;
    // Registered: the sink reads versions 2 and 3 (FR-DATA-030).
    REQUIRE(registry.schemas().register_schema({kSchema, "chain-frame", 3, 2}).ok());
    fe_test::add_type(registry, sink_type, sink);
    fe::GraphBuilder builder("chain", registry);
    builder.add_node("fwd", "i.forward")
        .add_node("sink", "i.sink")
        .connect({"fwd", "out"}, {"sink", "in"})
        .add_input("in", {"fwd", "in"});
    instance = fe_test::instantiate(*engine, fe_test::build(builder));
  }

  fe::Packet packet(std::uint64_t sequence, const std::string& label, std::size_t bytes = 0) {
    fe::Packet out = fe_test::seq_packet(sequence);
    out.header().packet_id = 100 + sequence;
    REQUIRE(out.metadata().set_string("label", label).ok());
    if (bytes > 0) {
      REQUIRE(out.add_payload(fe::BufferView(fe_test::make_filled(pool, bytes))).ok());
    }
    return out;
  }

  // Starts a FiniteBatch run of packets 0..count-1 (labels "p<n>").
  void start(std::uint64_t count) {
    fe::RunOptions options;
    options.mode = fe::RunMode::FiniteBatch;
    for (std::uint64_t i = 0; i < count; ++i) {
      options.inputs["in"].push_back(packet(i, "p" + std::to_string(i)));
    }
    const fe::Status started = instance->start(std::move(options));
    INFO(started.to_string());
    REQUIRE(started.ok());
  }

  std::unique_ptr<fe::DebugSession> session() {
    fe::Result<std::unique_ptr<fe::DebugSession>> opened = instance->open_debug_session();
    INFO(opened.status().to_string());
    REQUIRE(opened.ok());
    return std::move(opened).value();
  }

  // Starts a run of packets 0..count-1 (see start()) held at the push of packet `sequence`
  // into the sink's edge. The breakpoint is armed before the run starts: armed after, the
  // packet can pass the edge first (a loaded machine) and no stop ever comes.
  fe::DebugStop start_held(fe::DebugSession& session, std::uint64_t count, std::uint64_t sequence) {
    fe::BreakpointSpec spec;
    spec.kind = fe::BreakpointKind::Edge;
    spec.edge = kSinkEdge;
    spec.condition = "sequence == " + std::to_string(sequence);
    const fe::Result<std::uint64_t> id = session.add_breakpoint(spec);
    REQUIRE(id.ok());
    start(count);
    fe::Result<fe::DebugStop> stop = session.wait_stop(kWait);
    INFO(stop.status().to_string());
    REQUIRE(stop.ok());
    REQUIRE(session.remove_breakpoint(*id).ok());
    return std::move(stop).value();
  }

  std::vector<Received> sorted() {
    const std::scoped_lock lock(mutex);
    std::vector<Received> out = received;
    std::stable_sort(out.begin(), out.end(),
                     [](const Received& a, const Received& b) { return a.sequence < b.sequence; });
    return out;
  }

  fe::EdgeMetrics sink_edge() {
    for (const fe::EdgeMetrics& edge : instance->edge_metrics()) {
      if (edge.id == kSinkEdge) {
        return edge;
      }
    }
    FAIL("no sink edge");
    return {};
  }

  fe::NodeRegistry registry;
  fe::BufferPool pool;
  std::unique_ptr<fe::Engine> engine;
  std::unique_ptr<fe::GraphInstance> instance;
  std::mutex mutex;
  std::vector<Received> received;
};

void require_ok(const fe::Status& status) {
  INFO(status.to_string());
  REQUIRE(status.ok());
}

std::vector<std::uint64_t> sequences(const std::vector<Received>& received) {
  std::vector<std::uint64_t> out;
  for (const Received& item : received) {
    out.push_back(item.sequence);
  }
  return out;
}

}  // namespace

TEST_CASE("replace, duplicate and inject change what the held node receives") {
  Chain c;
  fe::SubscribeOptions subscribe;
  subscribe.kinds = fe::event_kind_bit(fe::EventKind::Debug);
  auto events = std::move(c.engine->subscribe(subscribe)).value();
  auto session = c.session();
  const fe::DebugStop stop = c.start_held(*session, 4, 1);
  // The stop tainted the run (marked just after wait_stop() can see the stop).
  CHECK(fe_test::eventually([&] { return session->tainted(); }));

  fe::Packet replacement = c.packet(999, "replaced", 16);
  replacement.header().packet_id = 5;  // the header stays the held packet's
  require_ok(session->replace(stop.id, std::move(replacement)));
  require_ok(session->duplicate(stop.id));
  require_ok(session->inject(stop.id, kSinkEdge, c.packet(100, "injected", 8)));
  const fe::Result<fe::Inspection> inspection = session->inspect(stop.id);
  REQUIRE(inspection.ok());
  REQUIRE(inspection->packet.has_value());
  CHECK(inspection->packet->header.packet_id == 101);
  CHECK(inspection->packet->payload_bytes == 16);
  const std::uint64_t pushed = c.sink_edge().pushed;
  require_ok(session->resume(stop.id));
  const fe::RunResult result = fe_test::wait_result(*c.instance);
  REQUIRE(result.status.ok());
  CHECK(result.stats.debug_tainted);

  const std::vector<Received> received = c.sorted();
  CHECK(sequences(received) == std::vector<std::uint64_t>{0, 1, 1, 2, 3, 100});
  for (const Received& item : received) {
    INFO(item.sequence);
    if (item.sequence == 1) {
      CHECK(item.label == "replaced");
      CHECK(item.bytes == 16);
    } else if (item.sequence == 100) {
      CHECK(item.label == "injected");
      CHECK(item.bytes == 8);
    } else {
      CHECK(item.label == "p" + std::to_string(item.sequence));
    }
  }
  CHECK(pushed >= 4);  // packets 0 and 1 pushed by fwd, the duplicate and the injection

  std::vector<fe::DebugAction> interventions;
  while (true) {
    fe::Result<fe::Event> event = events->poll(0);
    if (!event.ok()) {
      break;
    }
    const fe::DebugAction action = event->debug->action;
    if (action >= fe::DebugAction::Injected) {
      interventions.push_back(action);
      CHECK(event->debug->stop == stop.id);
      CHECK(event->debug->edge == kSinkEdge);
      CHECK(event->node == "sink");
      CHECK(event->has_packet);
      CHECK(event->severity == fe::LogLevel::Warn);
      CHECK(event->packet_id == (action == fe::DebugAction::Injected ? 200U : 101U));
    }
  }
  CHECK(interventions == std::vector<fe::DebugAction>{fe::DebugAction::Replaced,
                                                      fe::DebugAction::Duplicated,
                                                      fe::DebugAction::Injected});
}

TEST_CASE("drop removes the held packet; a dropped packet cannot be changed again") {
  Chain c;
  auto session = c.session();
  const fe::DebugStop stop = c.start_held(*session, 4, 2);
  require_ok(session->drop(stop.id));
  for (const fe::Status& again : {session->drop(stop.id), session->duplicate(stop.id),
                                  session->replace(stop.id, c.packet(2, "late"))}) {
    CHECK(again.code() == StatusCode::FailedPrecondition);
    CHECK(again.message().find("dropped") != std::string::npos);
  }
  const fe::Result<fe::Inspection> inspection = session->inspect(stop.id);
  REQUIRE(inspection.ok());
  CHECK_FALSE(inspection->packet.has_value());
  CHECK(c.sink_edge().dropped == 1);
  // The stop still holds the node: an injection is still possible.
  require_ok(session->inject(stop.id, kSinkEdge, c.packet(7, "late")));
  require_ok(session->resume(stop.id));
  REQUIRE(fe_test::wait_result(*c.instance).status.ok());
  CHECK(sequences(c.sorted()) == std::vector<std::uint64_t>{0, 1, 3, 7});
}

TEST_CASE("interventions validate the packet against the consuming port") {
  Chain c;
  auto session = c.session();
  const fe::DebugStop stop = c.start_held(*session, 2, 0);

  fe::Packet wrong_schema = c.packet(50, "x");
  wrong_schema.header().schema_id = kSchema + 1;
  const fe::Status schema = session->inject(stop.id, kSinkEdge, wrong_schema);
  CHECK(schema.code() == StatusCode::InvalidArgument);
  CHECK(schema.message().find("schema") != std::string::npos);
  fe::Packet right_schema = c.packet(51, "x");
  right_schema.header().schema_id = kSchema;
  require_ok(session->inject(stop.id, kSinkEdge, right_schema));
  // The version follows the compile rule: unspecified is not checked, the registered range
  // 2..3 is accepted, anything else is not.
  for (const std::uint32_t version : {2U, 3U}) {
    fe::Packet in_range = c.packet(60 + version, "x");
    in_range.header().schema_id = kSchema;
    in_range.header().schema_version = version;
    require_ok(session->inject(stop.id, kSinkEdge, in_range));
  }
  for (const std::uint32_t version : {1U, 4U}) {
    fe::Packet out_of_range = c.packet(70 + version, "x");
    out_of_range.header().schema_id = kSchema;
    out_of_range.header().schema_version = version;
    const fe::Status rejected = session->inject(stop.id, kSinkEdge, out_of_range);
    CHECK(rejected.code() == StatusCode::InvalidArgument);
    CHECK(rejected.message().find("does not match the port's schema 7 v3") != std::string::npos);
  }

  const fe::Status control = session->inject(stop.id, kSinkEdge, fe::make_watermark(5));
  CHECK(control.code() == StatusCode::InvalidArgument);
  CHECK(control.message().find("Watermark") != std::string::npos);
  CHECK(session->inject(stop.id, "no->such.edge", c.packet(52, "x")).code() ==
        StatusCode::NotFound);
  const fe::Status other = session->inject(stop.id, kInEdge, c.packet(53, "x"));
  CHECK(other.code() == StatusCode::InvalidArgument);
  CHECK(other.message().find("does not feed the held node") != std::string::npos);
  CHECK(session->replace(99, c.packet(54, "x")).code() == StatusCode::NotFound);

  require_ok(session->resume(stop.id));
  REQUIRE(fe_test::wait_result(*c.instance).status.ok());
  CHECK(sequences(c.sorted()) == std::vector<std::uint64_t>{0, 1, 51, 62, 63});
}

TEST_CASE("replace, drop and duplicate need a stop that holds a packet in an edge") {
  Chain c;
  auto session = c.session();
  fe::BreakpointSpec spec;
  spec.kind = fe::BreakpointKind::BeforeActivation;
  spec.node = "sink";
  const std::uint64_t id = std::move(session->add_breakpoint(spec)).value();
  c.start(1);
  fe::Result<fe::DebugStop> stop = session->wait_stop(kWait);
  REQUIRE(stop.ok());
  require_ok(session->remove_breakpoint(id));
  for (const fe::Status& refused : {session->drop(stop->id), session->duplicate(stop->id),
                                    session->replace(stop->id, c.packet(0, "x"))}) {
    CHECK(refused.code() == StatusCode::FailedPrecondition);
    CHECK(refused.message().find("BeforeActivation") != std::string::npos);
  }
  // Injection works at any stop that holds a node.
  require_ok(session->inject(stop->id, kSinkEdge, c.packet(9, "x")));
  require_ok(session->resume(stop->id));
  REQUIRE(fe_test::wait_result(*c.instance).status.ok());
  CHECK(sequences(c.sorted()) == std::vector<std::uint64_t>{0, 9});
  // No stop at all.
  CHECK(session->drop(0).code() == StatusCode::FailedPrecondition);
}

TEST_CASE("inject and duplicate respect the edge's bounds instead of its policy") {
  Chain c;
  auto session = c.session();
  const fe::DebugStop stop = c.start_held(*session, 1, 0);
  const std::size_t room = c.sink_edge().max_packets - c.sink_edge().depth;
  for (std::size_t i = 0; i < room; ++i) {
    require_ok(session->inject(stop.id, kSinkEdge, c.packet(10 + i, "fill")));
  }
  const fe::Status full = session->inject(stop.id, kSinkEdge, c.packet(99, "x"));
  CHECK(full.code() == StatusCode::ResourceExhausted);
  CHECK(full.message().find("no room") != std::string::npos);
  CHECK(session->duplicate(stop.id).code() == StatusCode::ResourceExhausted);
  CHECK(c.sink_edge().dropped == 0);
  require_ok(session->resume(stop.id));
  REQUIRE(fe_test::wait_result(*c.instance).status.ok());
  CHECK(c.sorted().size() == 1 + room);
}

TEST_CASE("safe mode and closed sessions refuse every intervention") {
  fe::EngineOptions options;
  options.debug.safe_mode = true;
  Chain c(options);
  auto session = c.session();
  for (const fe::Status& refused :
       {session->inject(0, kSinkEdge, c.packet(1, "x")), session->replace(0, c.packet(1, "x")),
        session->drop(0), session->duplicate(0)}) {
    CHECK(refused.code() == StatusCode::FailedPrecondition);
    CHECK(refused.message().find("safe mode") != std::string::npos);
  }

  Chain d;
  auto closed = d.session();
  closed->close();
  CHECK(closed->drop(0).code() == StatusCode::FailedPrecondition);
  CHECK(closed->inject(0, kSinkEdge, d.packet(1, "x")).code() == StatusCode::FailedPrecondition);
}
