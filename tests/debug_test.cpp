// Debug sessions (flowengine/debug.h): every breakpoint kind and step kind, stop / cancel
// while held, bounded memory and upstream backpressure behind a held node, inspection with
// payload previews and redaction, safe mode, taint marks and the condition language.
#include "flowengine/debug.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "internal/debug.h"
#include "run_support.h"
#include "stream_support.h"
#include "test_support.h"

namespace {

using fe::BreakpointKind;
using fe::StatusCode;
using fe::StepKind;
using fe::StopPoint;

constexpr std::int64_t kWait = 30'000'000'000;
constexpr std::size_t kPayloadBytes = 4096;

struct Counters {
  std::atomic<std::uint64_t> emitted{0};
  std::atomic<std::uint64_t> forwarded{0};
  std::atomic<std::uint64_t> sunk{0};
};

// "d.source": packet n has sequence n, packet ID 100 + n, metadata label "frame-<n>" and
// "api_token" (a secret), and a kPayloadBytes payload; `count` packets (0 = unbounded).
void add_debug_source(fe::NodeRegistry& registry, std::uint64_t count, Counters& counters,
                      const fe::BufferPool& pool) {
  fe_test::NodeHooks hooks;
  auto next = std::make_shared<std::atomic<std::uint64_t>>(0);
  hooks.start = [next](fe::LifecycleContext&) {
    next->store(0);
    return fe::Status();
  };
  hooks.process = [next, count, &counters, pool](fe::ProcessContext& ctx) {
    const std::uint64_t n = next->fetch_add(1);
    if (count != 0 && n >= count) {
      ctx.source_done();
      return fe::Status();
    }
    fe::Packet packet = fe_test::seq_packet(n, 7);
    packet.header().packet_id = 100 + n;
    REQUIRE(packet.metadata().set_string("label", "frame-" + std::to_string(n)).ok());
    REQUIRE(packet.metadata().set_string("api_token", "hunter22").ok());
    REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, kPayloadBytes))).ok());
    const fe::Status status = ctx.emit(0, std::move(packet));
    if (!status.ok()) {
      return status.code() == StatusCode::Cancelled ? fe::Status() : status;
    }
    counters.emitted.fetch_add(1);
    if (count != 0 && n + 1 >= count) {
      ctx.source_done();
    }
    return fe::Status();
  };
  add_type(registry, fe_test::describe("d.source", {}, {"out"}), hooks);
}

void add_debug_forward(fe::NodeRegistry& registry, Counters& counters) {
  fe_test::NodeHooks hooks;
  hooks.process = [&counters](fe::ProcessContext& ctx) {
    counters.forwarded.fetch_add(1);
    const fe::Status status = ctx.emit(0, ctx.input_ref(0));
    return status.code() == StatusCode::Cancelled ? fe::Status() : status;
  };
  add_type(registry, fe_test::describe("d.forward", {"in"}, {"out"}), hooks);
}

void add_debug_sink(fe::NodeRegistry& registry, Counters& counters) {
  fe_test::NodeHooks hooks;
  hooks.process = [&counters](fe::ProcessContext&) {
    counters.sunk.fetch_add(1);
    return fe::Status();
  };
  add_type(registry, fe_test::describe("d.sink", {"in"}, {}), hooks);
}

// src -> fwd -> sink, the source edge bounded by `source_edge`.
struct Pipeline {
  explicit Pipeline(
      std::uint64_t count, fe::EngineOptions options = {},
      fe::EdgeOptions source_edge = fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 16))
      : pool(fe_test::make_pool(kPayloadBytes, 256)),
        graph(make_graph(count, source_edge)),
        engine(fe_test::make_engine(std::move(options))),
        instance(fe_test::instantiate(*engine, graph)) {}

  fe::GraphRevision make_graph(std::uint64_t count, const fe::EdgeOptions& source_edge) {
    add_debug_source(registry, count, counters, pool);
    add_debug_forward(registry, counters);
    add_debug_sink(registry, counters);
    fe::GraphBuilder builder("pipeline", registry);
    builder.add_node("src", "d.source")
        .add_node("fwd", "d.forward")
        .add_node("sink", "d.sink")
        .connect({"src", "out"}, {"fwd", "in"}, source_edge)
        .connect({"fwd", "out"}, {"sink", "in"});
    return fe_test::build(builder);
  }

  fe::RunOptions batch() const {
    fe::RunOptions options;
    options.mode = fe::RunMode::FiniteBatch;
    return options;
  }

  std::unique_ptr<fe::DebugSession> session() {
    fe::Result<std::unique_ptr<fe::DebugSession>> opened = instance->open_debug_session();
    INFO(opened.status().to_string());
    REQUIRE(opened.ok());
    return std::move(opened).value();
  }

  Counters counters;
  fe::NodeRegistry registry;
  fe::BufferPool pool;
  fe::GraphRevision graph;
  std::unique_ptr<fe::Engine> engine;
  std::unique_ptr<fe::GraphInstance> instance;
};

fe::BreakpointSpec node_breakpoint(BreakpointKind kind, std::string node,
                                   std::string condition = {}) {
  fe::BreakpointSpec spec;
  spec.kind = kind;
  spec.node = std::move(node);
  spec.condition = std::move(condition);
  return spec;
}

fe::BreakpointSpec edge_breakpoint(std::string edge, std::string condition = {}) {
  fe::BreakpointSpec spec;
  spec.kind = BreakpointKind::Edge;
  spec.edge = std::move(edge);
  spec.condition = std::move(condition);
  return spec;
}

std::uint64_t add(fe::DebugSession& session, const fe::BreakpointSpec& spec) {
  const fe::Result<std::uint64_t> id = session.add_breakpoint(spec);
  INFO(id.status().to_string());
  REQUIRE(id.ok());
  return *id;
}

fe::DebugStop wait_stop(fe::DebugSession& session) {
  fe::Result<fe::DebugStop> stop = session.wait_stop(kWait);
  INFO(stop.status().to_string());
  REQUIRE(stop.ok());
  return std::move(stop).value();
}

// Waits until the stop's id differs from `previous` (a new stop opened).
fe::DebugStop wait_new_stop(fe::DebugSession& session, std::uint64_t previous) {
  fe::DebugStop stop;
  REQUIRE(fe_test::eventually([&] {
    const std::vector<fe::DebugStop> stops = session.stops();
    if (!stops.empty() && stops.front().id != previous) {
      stop = stops.front();
      return true;
    }
    return false;
  }));
  return stop;
}

std::vector<std::uint64_t> view_sequences(const std::vector<fe::PacketView>& views) {
  std::vector<std::uint64_t> out;
  for (const fe::PacketView& view : views) {
    out.push_back(view.header.sequence);
  }
  return out;
}

void require_ok(const fe::Status& status) {
  INFO(status.to_string());
  REQUIRE(status.ok());
}

}  // namespace

// ---- Conditions ----

TEST_CASE("debug conditions parse a small predicate language and report errors clearly") {
  CHECK(fe::check_debug_condition("").ok());
  CHECK(fe::check_debug_condition("sequence == 2").ok());
  CHECK(fe::check_debug_condition("frame >= 2 && stream_key != 0 or not (packet_id < 5)").ok());
  CHECK(fe::check_debug_condition("meta.label == \"frame-2\" || meta.ok == true").ok());
  CHECK(fe::check_debug_condition("event_time_ns > -5 and meta.gain <= 1.5e3").ok());

  struct Bad {
    const char* text;
    const char* message;
  };
  for (const Bad bad :
       {Bad{"sequence ==", "expected a value"}, Bad{"seq == 1", "unknown field 'seq'"},
        Bad{"sequence = 1", "expected =="},
        Bad{"sequence == \"x\"", "header field compares with a number"},
        Bad{"meta.ok < true", "== and != only"}, Bad{"(sequence == 1", "expected ')'"},
        Bad{"sequence == 1 1", "unexpected '1'"}, Bad{"meta. == 1", "metadata key"},
        Bad{"sequence == 99999999999999999999", "out of range"},
        Bad{"meta.s == \"unterminated", "unterminated string"}}) {
    const fe::Status status = fe::check_debug_condition(bad.text);
    INFO(bad.text << ": " << status.to_string());
    CHECK(status.code() == StatusCode::InvalidArgument);
    CHECK(status.message().find(bad.message) != std::string::npos);
    CHECK(status.message().find("offset") != std::string::npos);
  }
  CHECK(fe::check_debug_condition(std::string(fe::kMaxConditionLength + 1, ' ')).code() ==
        StatusCode::InvalidArgument);
  std::string deep;
  for (int i = 0; i < 40; ++i) {
    deep += "(";
  }
  CHECK(fe::check_debug_condition(deep + "sequence == 1").code() == StatusCode::InvalidArgument);
}

TEST_CASE("debug conditions evaluate header fields and typed metadata") {
  fe::Packet packet = fe_test::seq_packet(5, 9);
  packet.header().event_time_ns = -20;
  REQUIRE(packet.metadata().set_int("count", -3).ok());
  REQUIRE(packet.metadata().set_double("gain", 2.5).ok());
  REQUIRE(packet.metadata().set_string("label", "abc").ok());
  REQUIRE(packet.metadata().set_bool("ok", true).ok());
  const auto eval = [&packet](const char* text) {
    fe::Result<fe::detail::DebugCondition> condition = fe::detail::DebugCondition::parse(text);
    INFO(text << ": " << condition.status().to_string());
    REQUIRE(condition.ok());
    return condition->matches(packet);
  };
  CHECK(eval("sequence == 5"));
  CHECK(eval("frame == 5 && stream_key == 9"));
  CHECK_FALSE(eval("sequence > 5"));
  CHECK(eval("sequence > -1"));
  CHECK(eval("event_time_ns < -10 && event_time_ns >= -20"));
  CHECK_FALSE(eval("event_time_ns > 0"));
  CHECK(eval("meta.count == -3 && meta.count < 0 && meta.count > -4"));
  CHECK(eval("meta.gain > 2 && meta.gain < 2.6"));
  CHECK(eval("meta.label == \"abc\" && meta.label < \"abd\""));
  CHECK(eval("meta.ok == true && meta.ok != false"));
  CHECK_FALSE(eval("meta.missing == 1"));
  CHECK_FALSE(eval("meta.missing != 1"));  // a missing key never compares
  CHECK_FALSE(eval("meta.label == 1"));    // nor a value of another type
  CHECK(eval("not meta.missing == 1"));
  CHECK(eval("sequence == 1 || sequence == 5"));
  CHECK(eval("payload_count == 0 && payload_bytes == 0"));
}

// ---- Breakpoints ----

TEST_CASE("a BeforeActivation breakpoint holds the node before its bundle until resumed") {
  Pipeline p(6);
  auto session = p.session();
  const std::uint64_t id =
      add(*session, node_breakpoint(BreakpointKind::BeforeActivation, "fwd", "sequence == 2"));
  require_ok(p.instance->start(p.batch()));

  const fe::DebugStop stop = wait_stop(*session);
  CHECK(stop.point == StopPoint::BeforeActivation);
  CHECK(stop.breakpoint == id);
  CHECK(stop.node == "fwd");
  CHECK(stop.graph == "pipeline");
  CHECK(stop.run_id != 0);
  REQUIRE(stop.packet.has_value());
  CHECK(stop.packet->sequence == 2);
  CHECK(p.counters.forwarded.load() == 2);  // 0 and 1 ran; 2 waits
  const fe::RunProgress progress = p.instance->progress();
  CHECK(progress.debug_tainted);
  CHECK(progress.debug_stops == 1);

  const fe::Result<fe::Inspection> inspection = session->inspect(stop.id);
  REQUIRE(inspection.ok());
  REQUIRE(inspection->bundle.size() == 1);
  CHECK(view_sequences(inspection->bundle[0]) == std::vector<std::uint64_t>{2});
  CHECK(inspection->bundle_reason == "Complete");

  require_ok(session->resume(stop.id));
  const fe::RunResult result = fe_test::wait_result(*p.instance);
  CHECK(result.status.ok());
  CHECK(p.counters.forwarded.load() == 6);
  CHECK(p.counters.sunk.load() == 6);
  CHECK(result.stats.debug_tainted);
  CHECK(result.progress.debug_stops == 0);
  CHECK(session->breakpoints().front().hits == 1);
  CHECK(session->tainted());
}

TEST_CASE("an AfterActivation breakpoint keeps the activation's inputs and outputs") {
  Pipeline p(4);
  auto session = p.session();
  add(*session, node_breakpoint(BreakpointKind::AfterActivation, "fwd", "sequence == 1"));
  require_ok(p.instance->start(p.batch()));
  const fe::DebugStop stop = wait_stop(*session);
  CHECK(stop.point == StopPoint::AfterActivation);
  CHECK(stop.node == "fwd");
  CHECK(p.counters.forwarded.load() == 2);
  const fe::Result<fe::Inspection> inspection = session->inspect(0);
  REQUIRE(inspection.ok());
  REQUIRE(inspection->bundle.size() == 1);
  CHECK(view_sequences(inspection->bundle[0]) == std::vector<std::uint64_t>{1});
  CHECK(view_sequences(inspection->outputs) == std::vector<std::uint64_t>{1});
  require_ok(session->resume());
  CHECK(fe_test::wait_result(*p.instance).status.ok());
  CHECK(p.counters.sunk.load() == 4);
}

TEST_CASE("an Edge breakpoint holds the consumer with the packet in its edge") {
  Pipeline p(5);
  auto session = p.session();
  add(*session, edge_breakpoint("fwd.out->sink.in", "sequence >= 3"));
  require_ok(p.instance->start(p.batch()));
  const fe::DebugStop stop = wait_stop(*session);
  CHECK(stop.point == StopPoint::EdgePush);
  CHECK(stop.node == "sink");
  CHECK(stop.edge == "fwd.out->sink.in");
  REQUIRE(stop.packet.has_value());
  CHECK(stop.packet->sequence == 3);
  const fe::Result<fe::Inspection> inspection = session->inspect(stop.id);
  REQUIRE(inspection.ok());
  REQUIRE(inspection->packet.has_value());
  CHECK(inspection->packet->header.sequence == 3);
  REQUIRE(inspection->inputs.size() == 1);
  CHECK(inspection->inputs[0].edge == "fwd.out->sink.in");
  bool queued = false;
  for (const fe::PacketView& view : inspection->inputs[0].head) {
    queued = queued || view.header.sequence == 3;
  }
  CHECK(queued);  // still in the edge: the held sink took no further input
  // Later hits on the held sink (packet 4, if pushed meanwhile) only count.
  const std::uint64_t id = session->breakpoints().front().id;
  CHECK(session->breakpoints().front().hits >= 1);
  require_ok(session->remove_breakpoint(id));
  require_ok(session->resume(stop.id));
  CHECK(fe_test::wait_result(*p.instance).status.ok());
  CHECK(p.counters.sunk.load() == 5);
}

TEST_CASE("a PacketId breakpoint follows the packet from edge to edge") {
  Pipeline p(5);
  auto session = p.session();
  fe::BreakpointSpec spec;
  spec.kind = BreakpointKind::PacketId;
  spec.packet_id = 103;
  add(*session, spec);
  require_ok(p.instance->start(p.batch()));
  const fe::DebugStop first = wait_stop(*session);
  CHECK(first.point == StopPoint::EdgePush);
  CHECK(first.edge == "src.out->fwd.in");
  CHECK(first.node == "fwd");
  CHECK(first.packet->packet_id == 103);
  require_ok(session->resume(first.id));
  const fe::DebugStop second = wait_new_stop(*session, first.id);
  CHECK(second.edge == "fwd.out->sink.in");
  CHECK(second.node == "sink");
  CHECK(second.packet->packet_id == 103);
  require_ok(session->resume(second.id));
  CHECK(fe_test::wait_result(*p.instance).status.ok());
  CHECK(session->breakpoints().front().hits == 2);
}

TEST_CASE("breakpoints are validated against the graph") {
  Pipeline p(1);
  auto session = p.session();
  CHECK(session->add_breakpoint(node_breakpoint(BreakpointKind::BeforeActivation, "nope"))
            .status()
            .code() == StatusCode::NotFound);
  CHECK(session->add_breakpoint(edge_breakpoint("src.out->sink.in")).status().code() ==
        StatusCode::NotFound);
  CHECK(session->add_breakpoint(edge_breakpoint("")).status().code() ==
        StatusCode::InvalidArgument);
  fe::BreakpointSpec packet;
  packet.kind = BreakpointKind::PacketId;
  CHECK(session->add_breakpoint(packet).status().code() == StatusCode::InvalidArgument);
  fe::BreakpointSpec phase;
  phase.kind = BreakpointKind::Phase;
  CHECK(session->add_breakpoint(phase).status().code() == StatusCode::InvalidArgument);
  const fe::Status bad_condition =
      session->add_breakpoint(node_breakpoint(BreakpointKind::BeforeActivation, "fwd", "x == 1"))
          .status();
  CHECK(bad_condition.code() == StatusCode::InvalidArgument);
  CHECK(bad_condition.message().find("unknown field 'x'") != std::string::npos);
  const std::uint64_t id = add(*session, node_breakpoint(BreakpointKind::AfterActivation, "fwd"));
  require_ok(session->remove_breakpoint(id));
  CHECK(session->remove_breakpoint(id).code() == StatusCode::NotFound);
  CHECK(session->breakpoints().empty());
  CHECK(p.instance->open_debug_session().status().code() == StatusCode::FailedPrecondition);
  CHECK(session->step(StepKind::Activation).code() == StatusCode::FailedPrecondition);
  CHECK(session->wait_stop(0).status().code() == StatusCode::DeadlineExceeded);
}

// ---- Steps ----

TEST_CASE("an Activation step runs exactly one activation and holds after it") {
  Pipeline p(5);
  auto session = p.session();
  add(*session, node_breakpoint(BreakpointKind::BeforeActivation, "fwd", "sequence == 1"));
  require_ok(p.instance->start(p.batch()));
  const fe::DebugStop before = wait_stop(*session);
  CHECK(p.counters.forwarded.load() == 1);
  require_ok(session->step(StepKind::Activation, before.id));
  const fe::DebugStop after = wait_new_stop(*session, before.id);
  CHECK(after.point == StopPoint::AfterActivation);
  CHECK(after.step == StepKind::Activation);
  CHECK(after.breakpoint == 0);
  CHECK(after.packet->sequence == 1);
  CHECK(p.counters.forwarded.load() == 2);
  require_ok(session->step(StepKind::Activation));
  const fe::DebugStop again = wait_new_stop(*session, after.id);
  CHECK(again.point == StopPoint::AfterActivation);
  CHECK(again.packet->sequence == 2);
  CHECK(p.counters.forwarded.load() == 3);
  const fe::Result<fe::Inspection> inspection = session->inspect(again.id);
  REQUIRE(inspection.ok());
  CHECK(view_sequences(inspection->outputs) == std::vector<std::uint64_t>{2});
  require_ok(session->resume());
  CHECK(fe_test::wait_result(*p.instance).status.ok());
  CHECK(p.counters.forwarded.load() == 5);
}

TEST_CASE("a Bundle step lets the pending bundle go and holds before the next one") {
  Pipeline p(5);
  auto session = p.session();
  add(*session, node_breakpoint(BreakpointKind::BeforeActivation, "fwd", "sequence == 1"));
  require_ok(p.instance->start(p.batch()));
  const fe::DebugStop before = wait_stop(*session);
  require_ok(session->step(StepKind::Bundle, before.id));
  const fe::DebugStop next = wait_new_stop(*session, before.id);
  CHECK(next.point == StopPoint::BeforeActivation);
  CHECK(next.step == StepKind::Bundle);
  CHECK(next.packet->sequence == 2);
  CHECK(p.counters.forwarded.load() == 2);
  require_ok(session->resume());
  CHECK(fe_test::wait_result(*p.instance).status.ok());
}

TEST_CASE("a Packet step holds the node at the next packet it pushes") {
  Pipeline p(5);
  auto session = p.session();
  add(*session, node_breakpoint(BreakpointKind::BeforeActivation, "fwd", "sequence == 1"));
  require_ok(p.instance->start(p.batch()));
  const fe::DebugStop before = wait_stop(*session);
  require_ok(session->step(StepKind::Packet, before.id));
  const fe::DebugStop emitted = wait_new_stop(*session, before.id);
  CHECK(emitted.point == StopPoint::PacketEmitted);
  CHECK(emitted.step == StepKind::Packet);
  CHECK(emitted.node == "fwd");
  CHECK(emitted.edge == "fwd.out->sink.in");
  CHECK(emitted.packet->sequence == 1);
  const fe::Result<fe::Inspection> inspection = session->inspect(emitted.id);
  REQUIRE(inspection.ok());
  REQUIRE(inspection->packet.has_value());
  CHECK(inspection->packet->header.sequence == 1);
  // The emitting activation completes; no other one starts while held.
  REQUIRE(fe_test::eventually([&] { return p.counters.forwarded.load() == 2; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  CHECK(p.counters.forwarded.load() == 2);
  require_ok(session->resume());
  CHECK(fe_test::wait_result(*p.instance).status.ok());
}

TEST_CASE("Phase breakpoints and Phase steps hold a Run before its phases start") {
  fe::NodeRegistry registry;
  auto release = std::make_shared<fe_test::Gate>();
  fe_test::add_step_type(registry, "t.prep", [release](fe::ProcessContext&) {
    release->wait();
    return fe::Status();
  });
  std::atomic<int> mains{0};
  std::atomic<int> finals{0};
  fe_test::add_step_type(registry, "t.main", [&mains](fe::ProcessContext&) {
    mains.fetch_add(1);
    return fe::Status();
  });
  fe_test::add_step_type(registry, "t.final", [&finals](fe::ProcessContext&) {
    finals.fetch_add(1);
    return fe::Status();
  });
  fe::RunPlanBuilder builder("debugged");
  builder.set_phase(fe::PhaseKind::Prepare, fe_test::step_graph(registry, "prep", "t.prep"))
      .set_phase(fe::PhaseKind::Main, fe_test::step_graph(registry, "main", "t.main"))
      .set_phase(fe::PhaseKind::Finalize, fe_test::step_graph(registry, "final", "t.final"));
  const fe::RunPlan plan = fe_test::build_plan(builder);
  const auto engine = fe_test::make_engine();
  fe::Result<std::unique_ptr<fe::Run>> run = engine->start_run(plan, {});
  REQUIRE(run.ok());
  fe::Result<std::unique_ptr<fe::DebugSession>> opened = (*run)->open_debug_session();
  REQUIRE(opened.ok());
  fe::DebugSession& session = **opened;
  CHECK((*run)->open_debug_session().status().code() == StatusCode::FailedPrecondition);
  fe::BreakpointSpec phase;
  phase.kind = BreakpointKind::Phase;
  phase.phase = fe::PhaseKind::Main;
  add(session, phase);
  release->open();

  const fe::DebugStop main_stop = wait_stop(session);
  CHECK(main_stop.point == StopPoint::PhaseStart);
  CHECK(main_stop.phase == fe::PhaseKind::Main);
  CHECK(main_stop.plan_run_id == (*run)->id());
  CHECK(mains.load() == 0);
  CHECK((*run)->current_phase() == fe::PhaseKind::Main);
  CHECK(session.step(StepKind::Activation, main_stop.id).code() == StatusCode::FailedPrecondition);
  require_ok(session.step(StepKind::Phase));
  const fe::DebugStop final_stop = wait_new_stop(session, main_stop.id);
  CHECK(final_stop.point == StopPoint::PhaseStart);
  CHECK(final_stop.phase == fe::PhaseKind::Finalize);
  CHECK(final_stop.step == StepKind::Phase);
  CHECK(mains.load() == 1);
  CHECK(finals.load() == 0);
  require_ok(session.resume());
  fe::Result<fe::PlanRunResult> result = (*run)->wait(kWait);
  REQUIRE(result.ok());
  CHECK(result->status.ok());
  CHECK(result->debug_tainted);
  CHECK(finals.load() == 1);
}

// ---- Stop, cancel, backpressure ----

TEST_CASE("stop and cancel end a run promptly while a node is held") {
  SUBCASE("graceful stop") {
    Pipeline p(0);
    auto session = p.session();
    add(*session, node_breakpoint(BreakpointKind::BeforeActivation, "fwd", "sequence == 3"));
    require_ok(p.instance->start(fe_test::stream_options()));
    wait_stop(*session);
    require_ok(p.instance->stop(fe::StopRequest::graceful()));
    const fe::RunResult result = fe_test::wait_result(*p.instance);
    CHECK(result.state == fe::RunState::Completed);
    CHECK(session->stops().empty());
    CHECK(result.stats.debug_tainted);
  }
  SUBCASE("immediate stop") {
    Pipeline p(0);
    auto session = p.session();
    add(*session, edge_breakpoint("fwd.out->sink.in"));
    require_ok(p.instance->start(fe_test::stream_options()));
    wait_stop(*session);
    require_ok(p.instance->stop(fe::StopRequest::immediate()));
    CHECK(fe_test::wait_result(*p.instance).state == fe::RunState::Cancelled);
    CHECK(session->stops().empty());
  }
  SUBCASE("cancel of a SingleShot run") {
    Pipeline p(3);
    auto session = p.session();
    add(*session, node_breakpoint(BreakpointKind::AfterActivation, "sink"));
    std::thread canceller([&] {
      wait_stop(*session);
      p.instance->cancel();
    });
    const fe::Result<fe::SingleShotResult> result = p.instance->run_single_shot({});
    canceller.join();
    CHECK(result.status().code() == StatusCode::Cancelled);
    CHECK(session->stops().empty());
  }
  SUBCASE("closing the session resumes its stops") {
    Pipeline p(4);
    auto session = p.session();
    add(*session, node_breakpoint(BreakpointKind::BeforeActivation, "sink"));
    require_ok(p.instance->start(p.batch()));
    wait_stop(*session);
    session.reset();
    CHECK(fe_test::wait_result(*p.instance).status.ok());
    CHECK(p.counters.sunk.load() == 4);
  }
  SUBCASE("cancel of a Run held before a phase") {
    fe::NodeRegistry registry;
    auto release = std::make_shared<fe_test::Gate>();
    fe_test::add_step_type(registry, "t.prep", [release](fe::ProcessContext&) {
      release->wait();
      return fe::Status();
    });
    fe_test::add_step_type(registry, "t.main", {});
    fe::RunPlanBuilder builder("held");
    builder.set_phase(fe::PhaseKind::Prepare, fe_test::step_graph(registry, "prep", "t.prep"))
        .set_phase(fe::PhaseKind::Main, fe_test::step_graph(registry, "main", "t.main"));
    const fe::RunPlan plan = fe_test::build_plan(builder);
    const auto engine = fe_test::make_engine();
    fe::Result<std::unique_ptr<fe::Run>> run = engine->start_run(plan, {});
    REQUIRE(run.ok());
    auto session = std::move((*run)->open_debug_session()).value();
    fe::BreakpointSpec phase;
    phase.kind = BreakpointKind::Phase;
    phase.phase = fe::PhaseKind::Main;
    add(*session, phase);
    release->open();
    CHECK(wait_stop(*session).phase == fe::PhaseKind::Main);
    (*run)->cancel();
    fe::Result<fe::PlanRunResult> result = (*run)->wait(kWait);
    REQUIRE(result.ok());
    CHECK(result->outcome == fe::RunOutcome::Canceled);
    CHECK(session->stops().empty());
  }
}

TEST_CASE("a held node bounds memory and backpressures its producer") {
  Pipeline p(0, {}, fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 4));
  auto session = p.session();
  const std::uint64_t id = add(*session, node_breakpoint(BreakpointKind::BeforeActivation, "fwd"));
  require_ok(p.instance->start(fe_test::stream_options()));
  wait_stop(*session);
  REQUIRE(fe_test::eventually([&] {
    const fe::EdgeMetrics edge = fe_test::edge_metrics(*p.instance, "src.out->fwd.in");
    return edge.depth == 4 && edge.backpressure_events > 0;
  }));
  const std::uint64_t emitted = p.counters.emitted.load();
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  const fe::EdgeMetrics edge = fe_test::edge_metrics(*p.instance, "src.out->fwd.in");
  CHECK(p.counters.emitted.load() == emitted);  // the source is no longer activated
  CHECK(emitted <= 6);                          // the parked bundle + 4 queued + 1 in flight
  CHECK(edge.peak_depth <= 4);
  CHECK(edge.staged == 0);
  CHECK(p.counters.forwarded.load() == 0);
  require_ok(session->remove_breakpoint(id));
  require_ok(session->resume());
  REQUIRE(fe_test::eventually([&] { return p.counters.sunk.load() > emitted; }));
  require_ok(p.instance->stop(fe::StopRequest::immediate()));
  fe_test::wait_result(*p.instance);
}

// ---- Inspection, safe mode, taint ----

TEST_CASE("inspection shows bounded payload previews, redacts secrets and lists candidates") {
  Pipeline p(3);
  auto session = p.session();
  add(*session, node_breakpoint(BreakpointKind::BeforeActivation, "fwd", "sequence == 1"));
  require_ok(p.instance->start(p.batch()));
  const fe::DebugStop stop = wait_stop(*session);

  fe::PreviewOptions head;
  head.max_bytes = 16;
  const fe::Result<fe::Inspection> first = session->inspect(stop.id, head);
  REQUIRE(first.ok());
  REQUIRE(first->bundle.size() == 1);
  REQUIRE(first->bundle[0].size() == 1);
  const fe::PacketView& view = first->bundle[0][0];
  CHECK(view.header.packet_id == 101);
  CHECK(view.payload_bytes == kPayloadBytes);
  REQUIRE(view.payloads.size() == 1);
  const fe::PayloadPreview& payload = view.payloads[0];
  CHECK(payload.length == kPayloadBytes);
  CHECK(payload.readable);
#ifdef __APPLE__
  CHECK(payload.numa_node == -1);  // No NUMA query on Apple platforms.
#else
  CHECK(payload.numa_node >= -1);
#endif
  CHECK(payload.stride == 1);
  REQUIRE(payload.bytes.size() == 16);
  for (std::size_t i = 0; i < 16; ++i) {
    CHECK(static_cast<unsigned char>(payload.bytes[i]) == i % 251);
  }
  bool label = false;
  bool token = false;
  for (const auto& [key, value] : view.metadata) {
    if (key == "label") {
      label = std::get<std::string>(value) == "frame-1";
    }
    if (key == "api_token") {
      token = std::get<std::string>(value) == "[REDACTED]";
    }
  }
  CHECK(label);
  CHECK(token);

  fe::PreviewOptions sampled;
  sampled.max_bytes = 8;
  sampled.sample = true;
  const fe::Result<fe::Inspection> second = session->inspect(stop.id, sampled);
  REQUIRE(second.ok());
  const fe::PayloadPreview& spread = second->bundle[0][0].payloads[0];
  CHECK(spread.stride == kPayloadBytes / 8);
  REQUIRE(spread.bytes.size() == 8);
  CHECK(static_cast<unsigned char>(spread.bytes[1]) == (kPayloadBytes / 8) % 251);

  fe::PreviewOptions too_much;
  too_much.max_bytes = fe::kMaxPreviewBytes + 1;
  CHECK(session->inspect(stop.id, too_much).status().code() == StatusCode::InvalidArgument);
  require_ok(session->resume());
  CHECK(fe_test::wait_result(*p.instance).status.ok());
}

TEST_CASE("matcher candidates are listed for a held join") {
  fe::NodeRegistry registry;
  fe_test::add_type(registry, fe_test::describe("d.join", {"a", "b"}, {}), {});
  fe::GraphBuilder builder("join", registry);
  builder.add_node("join", "d.join").add_input("a", {"join", "a"}).add_input("b", {"join", "b"});
  const fe::GraphRevision graph = fe_test::build(builder);
  const auto engine = fe_test::make_engine();
  auto instance = fe_test::instantiate(*engine, graph);
  auto session = std::move(instance->open_debug_session()).value();
  add(*session, node_breakpoint(BreakpointKind::BeforeActivation, "join"));
  fe::RunOptions options;
  options.mode = fe::RunMode::FiniteBatch;
  options.inputs["a"] = fe_test::seq_packets(3);
  options.inputs["b"] = fe_test::seq_packets(1);
  require_ok(instance->start(std::move(options)));
  const fe::DebugStop stop = wait_stop(*session);
  // a1 and a2 wait for partners: in the group buffer or still in their edge.
  std::vector<std::uint64_t> waiting;
  REQUIRE(fe_test::eventually([&] {
    const fe::Result<fe::Inspection> inspection = session->inspect(stop.id);
    REQUIRE(inspection.ok());
    waiting.clear();
    for (const fe::MatcherCandidate& candidate : inspection->candidates) {
      if (candidate.port == "a") {
        waiting.push_back(candidate.packet.header.sequence);
      }
    }
    for (const fe::EdgeInspection& edge : inspection->inputs) {
      if (edge.edge == "input:a->join.a") {
        for (const fe::PacketView& view : edge.head) {
          if (view.control == fe::ControlKind::None) {
            waiting.push_back(view.header.sequence);
          }
        }
      }
    }
    return waiting.size() == 2;
  }));
  CHECK(waiting == std::vector<std::uint64_t>{1, 2});
  const fe::Result<fe::Inspection> live = session->inspect_node("join");
  REQUIRE(live.ok());
  CHECK_FALSE(live->stop.has_value());
  REQUIRE(live->bundle.size() == 2);
  CHECK(view_sequences(live->bundle[0]) == std::vector<std::uint64_t>{0});
  CHECK(session->inspect_node("nope").status().code() == StatusCode::NotFound);
  require_ok(session->resume());
  fe_test::wait_result(*instance);
}

TEST_CASE("safe mode refuses intrusive debugging but may allow inspection") {
  fe::EngineOptions options;
  options.debug.safe_mode = true;
  Pipeline p(2, options);
  auto session = p.session();
  CHECK_FALSE(session->intrusive_allowed());
  const fe::Status refused =
      session->add_breakpoint(node_breakpoint(BreakpointKind::BeforeActivation, "fwd")).status();
  CHECK(refused.code() == StatusCode::FailedPrecondition);
  CHECK(refused.message().find("safe mode") != std::string::npos);
  CHECK(session->resume().code() == StatusCode::FailedPrecondition);
  CHECK(session->step(StepKind::Packet).code() == StatusCode::FailedPrecondition);
  CHECK(session->inspect_node("fwd").ok());

  fe::EngineOptions closed;
  closed.debug.safe_mode = true;
  closed.debug.inspect_in_safe_mode = false;
  Pipeline q(1, closed);
  auto read_only = q.session();
  CHECK(read_only->inspect_node("fwd").status().code() == StatusCode::FailedPrecondition);

  fe::EngineOptions disabled;
  disabled.debug.enabled = false;
  Pipeline r(1, disabled);
  CHECK(r.instance->open_debug_session().status().code() == StatusCode::FailedPrecondition);
}

TEST_CASE("the taint mark is published and resets with the next run") {
  Pipeline p(3);
  fe::SubscribeOptions subscribe;
  subscribe.kinds = fe::event_kind_bit(fe::EventKind::Debug);
  auto events = std::move(p.engine->subscribe(subscribe)).value();
  auto session = p.session();
  const std::uint64_t id =
      add(*session, node_breakpoint(BreakpointKind::BeforeActivation, "fwd", "sequence == 0"));
  require_ok(p.instance->start(p.batch()));
  const fe::DebugStop stop = wait_stop(*session);
  require_ok(session->resume(stop.id));
  CHECK(fe_test::wait_result(*p.instance).stats.debug_tainted);

  std::vector<fe::DebugAction> actions;
  std::uint64_t tainted_run = 0;
  while (true) {
    fe::Result<fe::Event> event = events->poll(0);
    if (!event.ok()) {
      break;
    }
    REQUIRE(event->debug.has_value());
    actions.push_back(event->debug->action);
    if (event->debug->action == fe::DebugAction::Tainted) {
      tainted_run = event->run_id;
      CHECK(event->severity == fe::LogLevel::Warn);
    }
    if (event->debug->action == fe::DebugAction::Stopped) {
      CHECK(event->node == "fwd");
      CHECK(event->has_packet);
      CHECK(event->debug->breakpoint == id);
    }
  }
  CHECK(tainted_run == stop.run_id);
  CHECK(actions == std::vector<fe::DebugAction>{fe::DebugAction::SessionOpened,
                                                fe::DebugAction::BreakpointAdded,
                                                fe::DebugAction::Stopped, fe::DebugAction::Tainted,
                                                fe::DebugAction::Resumed});

  require_ok(session->remove_breakpoint(id));
  require_ok(p.instance->start(p.batch()));
  const fe::RunResult clean = fe_test::wait_result(*p.instance);
  CHECK_FALSE(clean.stats.debug_tainted);
  CHECK_FALSE(clean.progress.debug_tainted);
}

// ---- Review regressions ----

TEST_CASE("an Activation step runs one activation even when the node is concurrent") {
  fe::NodeRegistry registry;
  std::atomic<int> started{0};
  fe_test::NodeHooks hooks;
  hooks.process = [&started](fe::ProcessContext& ctx) {
    started.fetch_add(1);
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    const fe::Status status = ctx.emit(0, ctx.input_ref(0));
    return status.code() == StatusCode::Cancelled ? fe::Status() : status;
  };
  fe_test::add_type(
      registry, fe_test::describe("d.wide", {"in"}, {"out"}, fe::Concurrency::max_concurrency(4)),
      hooks);
  fe_test::add_type(registry, fe_test::describe("d.end", {"in"}, {}), {});
  fe::GraphBuilder builder("wide", registry);
  builder.add_node("wide", "d.wide")
      .add_node("end", "d.end")
      .connect({"wide", "out"}, {"end", "in"})
      .add_input("in", {"wide", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);
  fe::EngineOptions options;
  options.default_domain_workers = 4;
  const auto engine = fe_test::make_engine(std::move(options));
  auto instance = fe_test::instantiate(*engine, graph);
  auto session = std::move(instance->open_debug_session()).value();
  add(*session, node_breakpoint(BreakpointKind::BeforeActivation, "wide", "sequence == 0"));
  fe::RunOptions run;
  run.mode = fe::RunMode::FiniteBatch;
  run.inputs["in"] = fe_test::seq_packets(8);
  require_ok(instance->start(std::move(run)));
  const fe::DebugStop before = wait_stop(*session);
  CHECK(started.load() == 0);
  require_ok(session->step(StepKind::Activation, before.id));
  const fe::DebugStop after = wait_new_stop(*session, before.id);
  CHECK(after.point == StopPoint::AfterActivation);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(started.load() == 1);
  require_ok(session->resume());
  CHECK(fe_test::wait_result(*instance).status.ok());
  CHECK(started.load() == 8);
}

TEST_CASE("Edge breakpoints ignore packets the edge's policy dropped") {
  Pipeline p(0, {}, fe::EdgeOptions::with_policy(fe::QueueFullPolicy::DropNewest, 1));
  auto session = p.session();
  const std::uint64_t hold =
      add(*session, node_breakpoint(BreakpointKind::BeforeActivation, "fwd"));
  require_ok(p.instance->start(fe_test::stream_options()));
  wait_stop(*session);
  REQUIRE(fe_test::eventually(
      [&] { return fe_test::edge_metrics(*p.instance, "src.out->fwd.in").depth == 1; }));
  const std::uint64_t edge = add(*session, edge_breakpoint("src.out->fwd.in"));
  const std::uint64_t dropped = fe_test::edge_metrics(*p.instance, "src.out->fwd.in").dropped;
  REQUIRE(fe_test::eventually([&] {
    return fe_test::edge_metrics(*p.instance, "src.out->fwd.in").dropped >= dropped + 3;
  }));
  for (const fe::BreakpointInfo& info : session->breakpoints()) {
    if (info.id == edge) {
      CHECK(info.hits == 0);
    }
  }
  require_ok(session->remove_breakpoint(hold));
  require_ok(session->remove_breakpoint(edge));
  require_ok(p.instance->stop(fe::StopRequest::immediate()));
  fe_test::wait_result(*p.instance);
}

TEST_CASE("a session opened after Run::cancel() never holds a phase") {
  fe::NodeRegistry registry;
  auto entered = std::make_shared<fe_test::Gate>();
  auto release = std::make_shared<fe_test::Gate>();
  fe_test::add_step_type(registry, "t.prep", [entered, release](fe::ProcessContext&) {
    entered->open();
    release->wait();
    return fe::Status();
  });
  fe_test::add_step_type(registry, "t.clean", {});
  fe::RunPlanBuilder builder("late");
  builder.set_phase(fe::PhaseKind::Prepare, fe_test::step_graph(registry, "prep", "t.prep"))
      .set_phase(fe::PhaseKind::Cleanup, fe_test::step_graph(registry, "clean", "t.clean"));
  const fe::RunPlan plan = fe_test::build_plan(builder);
  const auto engine = fe_test::make_engine();
  fe::Result<std::unique_ptr<fe::Run>> run = engine->start_run(plan, {});
  REQUIRE(run.ok());
  // Inside the Prepare node: Prepare is current from Preparing on, and a cancel before the
  // node runs ends Prepare and the (unblocked) Cleanup before the session can open.
  entered->wait();
  (*run)->cancel();
  fe::Result<std::unique_ptr<fe::DebugSession>> opened = (*run)->open_debug_session();
  INFO(opened.status().to_string());
  REQUIRE(opened.ok());
  fe::BreakpointSpec phase;
  phase.kind = BreakpointKind::Phase;
  add(**opened, phase);
  release->open();
  fe::Result<fe::PlanRunResult> result = (*run)->wait(kWait);
  REQUIRE(result.ok());
  CHECK(result->outcome == fe::RunOutcome::Canceled);
  CHECK((**opened).breakpoints().front().hits == 0);
}

TEST_CASE("a node stop is tainted as soon as wait_stop() can see it") {
  // The instance opens the stop (waking wait_stop()) and then publishes the Stopped event;
  // a client must never see the stop without the taint mark.
  fe::detail::DebugCore core({}, nullptr, false, 0, "g", {"n"}, {});
  fe::DebugStop stop;
  stop.point = StopPoint::BeforeActivation;
  stop.node = "n";
  const std::uint64_t id = core.open_stop(stop, {}, 0, {});
  REQUIRE(id != 0);
  const fe::Result<fe::DebugStop> seen = core.wait_stop(0);
  REQUIRE(seen.ok());
  CHECK(seen->id == id);
  CHECK(core.tainted());
  core.close();
}
