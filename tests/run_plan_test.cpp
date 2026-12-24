// Run Plans (PRD §7.1, §7.6, §14.3): plan validation (FR-BIND-002), optional-phase
// combinations (FR-RUN-002), conditional skips (FR-RUN-003), the three binding kinds
// (FR-BIND-001) and artifact reference counting (FR-ART-004).
#include "flowengine/run_plan.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/phase_context.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "run_support.h"
#include "test_support.h"

namespace {

using fe::PhaseKind;
using fe::PhaseState;
using fe::RunOutcome;
using fe::StatusCode;
using fe_test::Recorder;

fe::ValueDecl value_decl(std::string key, fe::ValueType type, bool required = true) {
  return {std::move(key), type, required};
}

fe::ArtifactDecl artifact_decl(std::string name, fe::StorageDomain storage, bool required = true) {
  return {std::move(name), "test.blob", 1, storage, required};
}

// Registry with a no-op step type, an emitter and a sink.
struct Fixture {
  fe::NodeRegistry registry;
  Recorder<std::uint64_t> sunk;

  Fixture() {
    fe_test::add_step_type(registry, "t.noop", nullptr);
    fe_test::add_emitter_type(registry, "t.emit", [](fe::ProcessContext& ctx) {
      for (std::uint64_t i = 0; i < 3; ++i) {
        REQUIRE(ctx.emit(0, fe_test::seq_packet(i)).ok());
      }
      return fe::Status();
    });
    fe_test::NodeHooks hooks;
    hooks.process = [this](fe::ProcessContext& ctx) {
      sunk.add(ctx.input(0)->header().sequence);
      return fe::Status();
    };
    fe_test::add_type(registry, fe_test::describe("t.sink", {"in"}, {}), hooks);
  }

  fe::GraphRevision noop(const std::string& name) const {
    return fe_test::step_graph(registry, name, "t.noop");
  }
};

fe::Status build_status(const fe::RunPlanBuilder& builder) {
  return builder.build().status();
}

}  // namespace

TEST_CASE("plan validation rejects malformed plans with precise statuses") {
  Fixture f;
  fe::PhaseOptions produces;
  produces.values = {value_decl("count", fe::ValueType::Int),
                     value_decl("note", fe::ValueType::String, false)};
  produces.artifacts = {artifact_decl("blob", fe::StorageDomain::Memory),
                        artifact_decl("opt", fe::StorageDomain::File, false)};
  const auto base = [&] {
    fe::RunPlanBuilder builder("plan");
    builder.set_phase(PhaseKind::Prepare, f.noop("prep"), produces)
        .set_phase(PhaseKind::Main, f.noop("main"))
        .set_phase(PhaseKind::Cleanup, f.noop("clean"));
    return builder;
  };
  REQUIRE(build_status(base()).ok());

  SUBCASE("plan shape") {
    CHECK(build_status(fe::RunPlanBuilder("")).code() == StatusCode::InvalidArgument);
    CHECK(build_status(fe::RunPlanBuilder("empty")).code() == StatusCode::InvalidArgument);
    fe::RunPlanBuilder cleanup_only("c");
    cleanup_only.set_phase(PhaseKind::Cleanup, f.noop("clean"));
    CHECK(build_status(cleanup_only).code() == StatusCode::InvalidArgument);
    fe::RunPlanBuilder twice = base();
    twice.set_phase(PhaseKind::Main, f.noop("again"));
    CHECK(build_status(twice).code() == StatusCode::AlreadyExists);
  }

  SUBCASE("options and declarations") {
    fe::PhaseOptions options;
    options.max_output_packets = 0;
    CHECK(build_status(fe::RunPlanBuilder("p").set_phase(PhaseKind::Main, f.noop("m"), options))
              .code() == StatusCode::InvalidArgument);
    options = {};
    options.cleanup_trigger = fe::CleanupTrigger::Always;
    CHECK(build_status(fe::RunPlanBuilder("p").set_phase(PhaseKind::Main, f.noop("m"), options))
              .code() == StatusCode::InvalidArgument);
    options = {};
    options.timeout_ns = -1;
    CHECK(build_status(fe::RunPlanBuilder("p").set_phase(PhaseKind::Main, f.noop("m"), options))
              .code() == StatusCode::InvalidArgument);
    options = {};
    options.values = {value_decl("k", fe::ValueType::Int), value_decl("k", fe::ValueType::Int)};
    CHECK(build_status(fe::RunPlanBuilder("p").set_phase(PhaseKind::Main, f.noop("m"), options))
              .code() == StatusCode::AlreadyExists);
    options = {};
    options.values = {value_decl("bad key", fe::ValueType::Int)};
    CHECK(build_status(fe::RunPlanBuilder("p").set_phase(PhaseKind::Main, f.noop("m"), options))
              .code() == StatusCode::InvalidArgument);
    options = {};
    options.artifacts = {artifact_decl("Report", fe::StorageDomain::File),
                         artifact_decl("report", fe::StorageDomain::File)};
    CHECK(build_status(fe::RunPlanBuilder("p").set_phase(PhaseKind::Main, f.noop("m"), options))
              .code() == StatusCode::AlreadyExists);
    options = {};
    options.artifacts = {artifact_decl("a/b", fe::StorageDomain::File)};
    CHECK(build_status(fe::RunPlanBuilder("p").set_phase(PhaseKind::Main, f.noop("m"), options))
              .code() == StatusCode::InvalidArgument);
    options = {};
    options.artifacts = {{"a", "", 1, fe::StorageDomain::Memory, true}};
    CHECK(build_status(fe::RunPlanBuilder("p").set_phase(PhaseKind::Main, f.noop("m"), options))
              .code() == StatusCode::InvalidArgument);
  }

  SUBCASE("skip conditions") {
    const auto with_condition = [&](fe::PhaseCondition condition) {
      fe::PhaseOptions options;
      options.skip_if = {std::move(condition)};
      fe::RunPlanBuilder builder("plan");
      builder.set_phase(PhaseKind::Prepare, f.noop("prep"), produces)
          .set_phase(PhaseKind::Main, f.noop("main"), options);
      return build_status(builder);
    };
    CHECK(with_condition(
              fe::PhaseCondition::value_equals(PhaseKind::Prepare, "count", std::int64_t{1}))
              .ok());
    CHECK(with_condition(
              fe::PhaseCondition::phase_state_is(PhaseKind::Finalize, PhaseState::Succeeded))
              .code() == StatusCode::NotFound);
    CHECK(with_condition(fe::PhaseCondition::phase_state_is(PhaseKind::Main, PhaseState::Skipped))
              .code() == StatusCode::InvalidArgument);
    CHECK(
        with_condition(fe::PhaseCondition::phase_state_is(PhaseKind::Prepare, PhaseState::Running))
            .code() == StatusCode::InvalidArgument);
    CHECK(with_condition(fe::PhaseCondition::value_missing(PhaseKind::Prepare, "nope")).code() ==
          StatusCode::NotFound);
    CHECK(with_condition(
              fe::PhaseCondition::value_equals(PhaseKind::Prepare, "count", std::string("1")))
              .code() == StatusCode::InvalidArgument);
  }

  SUBCASE("value and artifact bindings") {
    const auto with_binding = [&](fe::PhaseBinding binding) {
      fe::RunPlanBuilder builder = base();
      builder.add_binding(std::move(binding));
      return build_status(builder);
    };
    using B = fe::PhaseBinding;
    CHECK(with_binding(
              B::value(PhaseKind::Prepare, "count", PhaseKind::Main, "n", fe::ValueType::Int))
              .ok());
    // Producer omitted / not earlier.
    CHECK(with_binding(
              B::value(PhaseKind::Finalize, "count", PhaseKind::Main, "n", fe::ValueType::Int))
              .code() == StatusCode::NotFound);
    CHECK(with_binding(
              B::value(PhaseKind::Main, "count", PhaseKind::Prepare, "n", fe::ValueType::Int))
              .code() == StatusCode::InvalidArgument);
    // Undeclared, wrong type, required to optional.
    CHECK(with_binding(
              B::value(PhaseKind::Prepare, "missing", PhaseKind::Main, "n", fe::ValueType::Int))
              .code() == StatusCode::NotFound);
    CHECK(with_binding(
              B::value(PhaseKind::Prepare, "count", PhaseKind::Main, "n", fe::ValueType::Double))
              .code() == StatusCode::InvalidArgument);
    CHECK(with_binding(
              B::value(PhaseKind::Prepare, "note", PhaseKind::Main, "n", fe::ValueType::String))
              .code() == StatusCode::InvalidArgument);
    CHECK(with_binding(B::value(PhaseKind::Prepare, "note", PhaseKind::Main, "n",
                                fe::ValueType::String, false))
              .ok());
    // Bindings into Cleanup must be optional.
    CHECK(with_binding(
              B::value(PhaseKind::Prepare, "count", PhaseKind::Cleanup, "n", fe::ValueType::Int))
              .code() == StatusCode::InvalidArgument);
    CHECK(with_binding(B::value(PhaseKind::Prepare, "count", PhaseKind::Cleanup, "n",
                                fe::ValueType::Int, false))
              .ok());
    // Artifact contract: type, schema version and storage domain must match.
    const fe::ArtifactDecl expected = artifact_decl("blob", fe::StorageDomain::Memory);
    CHECK(
        with_binding(B::artifact(PhaseKind::Prepare, "blob", PhaseKind::Main, "b", expected)).ok());
    fe::ArtifactDecl wrong = expected;
    wrong.schema_version = 2;
    CHECK(
        with_binding(B::artifact(PhaseKind::Prepare, "blob", PhaseKind::Main, "b", wrong)).code() ==
        StatusCode::InvalidArgument);
    wrong = expected;
    wrong.type = "other";
    CHECK(
        with_binding(B::artifact(PhaseKind::Prepare, "blob", PhaseKind::Main, "b", wrong)).code() ==
        StatusCode::InvalidArgument);
    wrong = expected;
    wrong.storage = fe::StorageDomain::File;
    CHECK(
        with_binding(B::artifact(PhaseKind::Prepare, "blob", PhaseKind::Main, "b", wrong)).code() ==
        StatusCode::InvalidArgument);
    CHECK(with_binding(B::artifact(PhaseKind::Prepare, "opt", PhaseKind::Main, "b",
                                   artifact_decl("opt", fe::StorageDomain::File)))
              .code() == StatusCode::InvalidArgument);
    CHECK(with_binding(B::artifact(PhaseKind::Prepare, "nope", PhaseKind::Main, "b", expected))
              .code() == StatusCode::NotFound);
    // The same target bound twice.
    fe::RunPlanBuilder twice = base();
    twice.add_binding(
        B::value(PhaseKind::Prepare, "count", PhaseKind::Main, "n", fe::ValueType::Int));
    twice.add_binding(
        B::value(PhaseKind::Prepare, "note", PhaseKind::Main, "n", fe::ValueType::String, false));
    CHECK(build_status(twice).code() == StatusCode::AlreadyExists);
  }

  SUBCASE("packet bindings") {
    using B = fe::PhaseBinding;
    const auto plan_with = [&](fe::PhaseOptions producer, fe::GraphRevision consumer,
                               fe::PhaseBinding binding) {
      fe::RunPlanBuilder builder("plan");
      builder
          .set_phase(PhaseKind::Prepare, fe_test::emitter_graph(f.registry, "e", "t.emit"),
                     std::move(producer))
          .set_phase(PhaseKind::Main, std::move(consumer))
          .add_binding(std::move(binding));
      return build_status(builder);
    };
    const fe::GraphRevision sink = fe_test::sink_graph(f.registry, "s", "t.sink");
    CHECK(plan_with({}, sink, B::packets(PhaseKind::Prepare, "out", PhaseKind::Main, "in")).ok());
    CHECK(
        plan_with({}, sink, B::packets(PhaseKind::Prepare, "nope", PhaseKind::Main, "in")).code() ==
        StatusCode::NotFound);
    CHECK(plan_with({}, sink, B::packets(PhaseKind::Prepare, "out", PhaseKind::Main, "nope"))
              .code() == StatusCode::NotFound);
    fe::PhaseOptions stream;
    stream.mode = fe::RunMode::ContinuousStream;
    CHECK(plan_with(stream, sink, B::packets(PhaseKind::Prepare, "out", PhaseKind::Main, "in"))
              .code() == StatusCode::InvalidArgument);
    // Incompatible port types.
    fe::NodeDescriptor typed = fe_test::describe("t.typed_sink", {}, {});
    typed.inputs.push_back(fe::PortDescriptor::of("in", "other.type"));
    fe_test::add_type(f.registry, typed, {});
    CHECK(plan_with({}, fe_test::sink_graph(f.registry, "ts", "t.typed_sink"),
                    B::packets(PhaseKind::Prepare, "out", PhaseKind::Main, "in"))
              .code() == StatusCode::InvalidArgument);
  }
}

TEST_CASE("plans are immutable revisions; run requests are validated") {
  Fixture f;
  fe::RunPlanBuilder builder("plan");
  builder.set_phase(PhaseKind::Main, fe_test::sink_graph(f.registry, "s", "t.sink"));
  const fe::RunPlan first = fe_test::build_plan(builder);
  const fe::RunPlan second = fe_test::build_plan(builder);
  CHECK(second.revision() > first.revision());
  CHECK(first.name() == "plan");
  CHECK(first.phases() == std::vector<PhaseKind>{PhaseKind::Main});
  CHECK(first.phase(PhaseKind::Prepare) == nullptr);
  REQUIRE(first.phase(PhaseKind::Main) != nullptr);
  CHECK(first.phase(PhaseKind::Main)->repeatable);

  const auto engine = fe_test::make_engine();
  fe::RunRequest bad_phase;
  bad_phase.inputs[PhaseKind::Prepare]["in"] = fe_test::seq_packets(1);
  CHECK(engine->start_run(first, std::move(bad_phase)).status().code() ==
        StatusCode::InvalidArgument);
  fe::RunRequest bad_input;
  bad_input.inputs[PhaseKind::Main]["nope"] = fe_test::seq_packets(1);
  CHECK(engine->start_run(first, std::move(bad_input)).status().code() ==
        StatusCode::InvalidArgument);

  fe::RunRequest request;
  request.inputs[PhaseKind::Main]["in"] = fe_test::seq_packets(4);
  const fe::PlanRunResult result = fe_test::run_to_end(*engine, first, std::move(request));
  CHECK(result.outcome == RunOutcome::Succeeded);
  CHECK(f.sunk.values() == std::vector<std::uint64_t>{0, 1, 2, 3});
}

TEST_CASE("optional phases: every combination runs (FR-RUN-002)") {
  Fixture f;
  Recorder<std::string> order;
  for (const char* phase : {"prep", "main", "final", "clean"}) {
    fe_test::add_step_type(f.registry, std::string("t.") + phase,
                           [&order, phase](fe::ProcessContext&) {
                             order.add(phase);
                             return fe::Status();
                           });
  }
  const auto graph = [&](const char* phase) {
    return fe_test::step_graph(f.registry, phase, std::string("t.") + phase);
  };
  const auto engine = fe_test::make_engine();
  struct Combination {
    std::vector<PhaseKind> phases;
    std::vector<std::string> ran;
  };
  const std::vector<Combination> combinations = {
      {{PhaseKind::Main}, {"main"}},
      {{PhaseKind::Prepare, PhaseKind::Main}, {"prep", "main"}},
      {{PhaseKind::Main, PhaseKind::Finalize}, {"main", "final"}},
      {{PhaseKind::Prepare, PhaseKind::Finalize}, {"prep", "final"}},
      {{PhaseKind::Prepare, PhaseKind::Main, PhaseKind::Finalize, PhaseKind::Cleanup},
       {"prep", "main", "final"}},
  };
  const char* names[] = {"prep", "main", "final", "clean"};
  for (const Combination& combination : combinations) {
    order.clear();
    fe::RunPlanBuilder builder("combo");
    for (const PhaseKind kind : combination.phases) {
      builder.set_phase(kind, graph(names[static_cast<int>(kind)]));
    }
    const fe::PlanRunResult result = fe_test::run_to_end(*engine, fe_test::build_plan(builder));
    CHECK(result.outcome == RunOutcome::Succeeded);
    CHECK(result.status.ok());
    CHECK(order.values() == combination.ran);
    CHECK(result.phases.size() == combination.phases.size());
    for (const fe::PhaseResult& phase : result.phases) {
      // Cleanup runs only after a failure or cancel by default.
      CHECK(phase.state ==
            (phase.phase == PhaseKind::Cleanup ? PhaseState::Skipped : PhaseState::Succeeded));
    }
    if (std::find(combination.phases.begin(), combination.phases.end(), PhaseKind::Prepare) !=
        combination.phases.end()) {
      CHECK(result.prepared != nullptr);
    } else {
      CHECK(result.prepared == nullptr);
    }
  }
}

TEST_CASE("conditional skip on an earlier phase's value and state (FR-RUN-003)") {
  Fixture f;
  std::atomic<bool> main_ran{false};
  std::atomic<bool> final_ran{false};
  fe_test::add_step_type(f.registry, "t.decide", [](fe::ProcessContext& ctx) {
    return ctx.phase().set_value("mode", std::string("dry"));
  });
  fe_test::add_step_type(f.registry, "t.main", [&main_ran](fe::ProcessContext&) {
    main_ran = true;
    return fe::Status();
  });
  fe_test::add_step_type(f.registry, "t.final", [&final_ran](fe::ProcessContext&) {
    final_ran = true;
    return fe::Status();
  });
  fe::PhaseOptions prepare;
  prepare.values = {value_decl("mode", fe::ValueType::String)};
  fe::PhaseOptions main;
  main.skip_if = {fe::PhaseCondition::value_equals(PhaseKind::Prepare, "mode", std::string("dry"))};
  fe::PhaseOptions finalize;
  SUBCASE("Finalize skipped because Main was skipped") {
    finalize.skip_if = {fe::PhaseCondition::phase_state_is(PhaseKind::Main, PhaseState::Skipped)};
  }
  SUBCASE("Finalize runs when its condition does not hold") {
    finalize.skip_if = {fe::PhaseCondition::value_missing(PhaseKind::Prepare, "mode")};
  }
  fe::RunPlanBuilder builder("skip");
  builder.set_phase(PhaseKind::Prepare, fe_test::step_graph(f.registry, "p", "t.decide"), prepare)
      .set_phase(PhaseKind::Main, fe_test::step_graph(f.registry, "m", "t.main"), main)
      .set_phase(PhaseKind::Finalize, fe_test::step_graph(f.registry, "f", "t.final"), finalize);
  const auto engine = fe_test::make_engine();
  const fe::PlanRunResult result = fe_test::run_to_end(*engine, fe_test::build_plan(builder));
  CHECK(result.outcome == RunOutcome::Succeeded);
  CHECK(fe_test::state_of(result, PhaseKind::Main) == PhaseState::Skipped);
  CHECK(result.phase(PhaseKind::Main)->detail.find("mode") != std::string::npos);
  CHECK_FALSE(main_ran.load());
  const bool skipped_final = finalize.skip_if.front().kind == fe::ConditionKind::PhaseStateIs;
  CHECK(fe_test::state_of(result, PhaseKind::Finalize) ==
        (skipped_final ? PhaseState::Skipped : PhaseState::Succeeded));
  CHECK(final_ran.load() == !skipped_final);
  CHECK(fe_test::count_events(result.events, fe::RunEventKind::PhaseSkipped, PhaseKind::Main) == 1);
}

TEST_CASE("initial-packet binding feeds Prepare's collected packets to Main's input, zero-copy") {
  fe::NodeRegistry registry;
  fe::CopyStats copies;
  const fe::BufferPool pool = fe_test::make_pool(1024, 8, &copies);
  const fe::BufferHandle payload = fe_test::make_filled(pool, 512);
  Recorder<std::uint64_t> buffer_ids;
  Recorder<std::uint64_t> sequences;
  fe_test::add_emitter_type(registry, "t.emit", [&payload](fe::ProcessContext& ctx) {
    for (std::uint64_t i = 0; i < 5; ++i) {
      fe::Packet packet = fe_test::seq_packet(i);
      REQUIRE(packet.add_payload(fe::BufferView(payload)).ok());
      REQUIRE(ctx.emit(0, std::move(packet)).ok());
    }
    return fe::Status();
  });
  fe_test::NodeHooks hooks;
  hooks.process = [&](fe::ProcessContext& ctx) {
    sequences.add(ctx.input(0)->header().sequence);
    buffer_ids.add(ctx.input(0)->payload(0).buffer().buffer_id());
    return fe::Status();
  };
  fe_test::add_type(registry, fe_test::describe("t.sink", {"in"}, {}), hooks);
  fe::RunPlanBuilder builder("packets");
  builder.set_phase(PhaseKind::Prepare, fe_test::emitter_graph(registry, "e", "t.emit"))
      .set_phase(PhaseKind::Main, fe_test::sink_graph(registry, "s", "t.sink"))
      .add_binding(fe::PhaseBinding::packets(PhaseKind::Prepare, "out", PhaseKind::Main, "in"));
  const fe::RunPlan plan = fe_test::build_plan(builder);
  const auto engine = fe_test::make_engine();

  // A request input for a bound graph input is refused.
  fe::RunRequest conflicting;
  conflicting.inputs[PhaseKind::Main]["in"] = fe_test::seq_packets(1);
  CHECK(engine->start_run(plan, std::move(conflicting)).status().code() ==
        StatusCode::InvalidArgument);

  const fe::PlanRunResult result = fe_test::run_to_end(*engine, plan);
  CHECK(result.outcome == RunOutcome::Succeeded);
  CHECK(sequences.values() == std::vector<std::uint64_t>{0, 1, 2, 3, 4});
  for (const std::uint64_t id : buffer_ids.values()) {
    CHECK(id == payload.buffer_id());
  }
  CHECK(copies.snapshot().copies == 0);
  CHECK(result.phase(PhaseKind::Prepare)->outputs.at("out").size() == 5);
}

TEST_CASE("a required binding whose producer was skipped fails the consumer") {
  Fixture f;
  fe_test::add_step_type(f.registry, "t.produce", [](fe::ProcessContext& ctx) {
    return ctx.phase().set_value("count", std::int64_t{3});
  });
  fe::PhaseOptions main;
  main.values = {value_decl("count", fe::ValueType::Int)};
  main.skip_if = {fe::PhaseCondition::phase_state_is(PhaseKind::Prepare, PhaseState::Succeeded)};
  fe::RunPlanBuilder builder("skipped-producer");
  builder.set_phase(PhaseKind::Prepare, f.noop("p"))
      .set_phase(PhaseKind::Main, fe_test::step_graph(f.registry, "m", "t.produce"), main)
      .set_phase(PhaseKind::Finalize, f.noop("f"))
      .add_binding(fe::PhaseBinding::value(PhaseKind::Main, "count", PhaseKind::Finalize, "n",
                                           fe::ValueType::Int));
  const auto engine = fe_test::make_engine();
  const fe::PlanRunResult result = fe_test::run_to_end(*engine, fe_test::build_plan(builder));
  CHECK(fe_test::state_of(result, PhaseKind::Main) == PhaseState::Skipped);
  CHECK(fe_test::state_of(result, PhaseKind::Finalize) == PhaseState::Failed);
  CHECK(result.outcome == RunOutcome::FinalizeFailed);
  CHECK(result.status.code() == StatusCode::FailedPrecondition);
  CHECK(result.status.message().find("Main.count") != std::string::npos);
}

TEST_CASE("artifact reference counting prevents deletion (FR-ART-004)") {
  fe::NodeRegistry registry;
  fe_test::ScratchDir dir;
  const fe::BufferPool pool = fe_test::make_pool(256, 4);
  fe_test::Gate main_started;
  fe_test::Gate release_main;
  std::atomic<std::uint64_t> bound_id{0};
  fe_test::add_step_type(registry, "t.publish", [&pool](fe::ProcessContext& ctx) {
    FE_RETURN_IF_ERROR(
        ctx.phase().publish_artifact("blob", fe::BufferView(fe_test::make_filled(pool, 64))));
    FE_ASSIGN_OR_RETURN(const std::string path, ctx.phase().create_file_artifact("file"));
    fe_test::write_file(path, "file artifact content");
    return ctx.phase().publish_file_artifact("file");
  });
  fe_test::add_step_type(registry, "t.use", [&](fe::ProcessContext& ctx) {
    const fe::Artifact blob = ctx.phase().input_artifact("blob");
    REQUIRE(blob.valid());
    bound_id = blob.info().id;
    main_started.open();
    release_main.wait();
    return fe::Status();
  });
  fe::PhaseOptions main;
  main.artifacts = {artifact_decl("blob", fe::StorageDomain::Memory),
                    artifact_decl("file", fe::StorageDomain::File)};
  fe::RunPlanBuilder builder("refs");
  builder.set_phase(PhaseKind::Main, fe_test::step_graph(registry, "m", "t.publish"), main)
      .set_phase(PhaseKind::Finalize, fe_test::step_graph(registry, "f", "t.use"))
      .add_binding(fe::PhaseBinding::artifact(PhaseKind::Main, "blob", PhaseKind::Finalize, "blob",
                                              main.artifacts[0]));
  const auto engine = fe_test::make_engine(fe_test::artifact_engine(dir));
  fe::ArtifactCatalog catalog = engine->artifacts();
  auto run = engine->start_run(fe_test::build_plan(builder), {});
  REQUIRE(run.ok());
  main_started.wait();
  // The binding holds a reference while the Run is active.
  CHECK(catalog.size() == 2);
  CHECK(catalog.references(bound_id).value() == 1);
  CHECK(catalog.remove(bound_id).code() == StatusCode::FailedPrecondition);
  release_main.open();
  const fe::PlanRunResult result = (*run)->wait().value();
  CHECK(result.outcome == RunOutcome::Succeeded);
  CHECK(catalog.references(bound_id).value() == 0);

  const fe::Artifact file = result.phase(PhaseKind::Main)->artifacts.at("file");
  REQUIRE(file.valid());
  CHECK(file.info().storage == fe::StorageDomain::File);
  CHECK(file.info().size == std::string("file artifact content").size());
  CHECK(file.info().run_id == (*run)->id());
  CHECK(file.info().phase == PhaseKind::Main);
  CHECK(file.info().producer_node == "step");
  CHECK(fe_test::read_file(file.info().uri) == "file artifact content");
  // A pin is a reference too.
  REQUIRE(catalog.pin(file.info().id).ok());
  CHECK(catalog.remove(file.info().id).code() == StatusCode::FailedPrecondition);
  CHECK(fe_test::file_exists(file.info().uri));
  REQUIRE(catalog.unpin(file.info().id).ok());
  CHECK(catalog.unpin(file.info().id).code() == StatusCode::FailedPrecondition);
  REQUIRE(catalog.remove(file.info().id).ok());
  CHECK_FALSE(fe_test::file_exists(file.info().uri));
  CHECK(catalog.find(file.info().id).status().code() == StatusCode::NotFound);
  REQUIRE(catalog.remove(bound_id).ok());
  CHECK(catalog.size() == 0);
}

TEST_CASE("a file artifact never replaces an existing file at its final path") {
  fe::NodeRegistry registry;
  fe_test::ScratchDir dir;
  fe_test::Gate started;
  fe_test::Gate release;
  fe_test::add_step_type(registry, "t.publish", [&](fe::ProcessContext& ctx) -> fe::Status {
    started.open();
    release.wait();
    FE_ASSIGN_OR_RETURN(const std::string path, ctx.phase().create_file_artifact("file"));
    fe_test::write_file(path, "new");
    return ctx.phase().publish_file_artifact("file");
  });
  fe::PhaseOptions main;
  main.artifacts = {artifact_decl("file", fe::StorageDomain::File)};
  fe::RunPlanBuilder builder("no-replace");
  builder.set_phase(PhaseKind::Main, fe_test::step_graph(registry, "m", "t.publish"), main);
  const auto engine = fe_test::make_engine(fe_test::artifact_engine(dir));
  auto run = engine->start_run(fe_test::build_plan(builder), {});
  REQUIRE(run.ok());
  started.wait();
  // Someone else already owns the final path (e.g. another process sharing the directory).
  const std::string taken = dir.path() + "/run-" + std::to_string((*run)->id()) + "/main";
  std::filesystem::create_directories(taken);
  fe_test::write_file(taken + "/file", "old");
  release.open();
  const fe::PlanRunResult result = (*run)->wait().value();
  CHECK(result.outcome == RunOutcome::MainFailed);
  CHECK(result.status.code() == StatusCode::AlreadyExists);
  CHECK(fe_test::read_file(taken + "/file") == "old");
  CHECK(engine->artifacts().size() == 0);
  // files() lists native paths (backslash separators on Windows).
  CHECK(dir.files() ==
        std::vector<std::string>{std::filesystem::path(taken + "/file").make_preferred().string()});
}

TEST_CASE("Prepare's commit check does not deploy a phase that a predicted skip skips too") {
  Fixture f;
  std::atomic<int> finalize_configured{0};
  fe_test::add_step_type(f.registry, "t.decide", [](fe::ProcessContext& ctx) {
    return ctx.phase().set_value("mode", std::string("dry"));
  });
  fe_test::NodeHooks hooks;
  hooks.configure = [&finalize_configured](const fe::NodeConfig&) {
    finalize_configured.fetch_add(1);
    return fe::Status();
  };
  fe_test::add_step_type(f.registry, "t.final", nullptr, hooks);
  fe::PhaseOptions prepare;
  prepare.values = {value_decl("mode", fe::ValueType::String)};
  fe::PhaseOptions main;
  main.skip_if = {fe::PhaseCondition::value_equals(PhaseKind::Prepare, "mode", std::string("dry"))};
  fe::PhaseOptions finalize;
  finalize.skip_if = {fe::PhaseCondition::phase_state_is(PhaseKind::Main, PhaseState::Skipped)};
  fe::RunPlanBuilder builder("predicted-skip");
  builder.set_phase(PhaseKind::Prepare, fe_test::step_graph(f.registry, "p", "t.decide"), prepare)
      .set_phase(PhaseKind::Main, f.noop("m"), main)
      .set_phase(PhaseKind::Finalize, fe_test::step_graph(f.registry, "f", "t.final"), finalize);
  const auto engine = fe_test::make_engine();
  const fe::PlanRunResult result = fe_test::run_to_end(*engine, fe_test::build_plan(builder));
  CHECK(result.outcome == RunOutcome::Succeeded);
  CHECK(fe_test::state_of(result, PhaseKind::Main) == PhaseState::Skipped);
  CHECK(fe_test::state_of(result, PhaseKind::Finalize) == PhaseState::Skipped);
  CHECK(finalize_configured.load() == 0);
}
