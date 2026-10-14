// Run lifecycle (PRD §7, §24.1 #3 and #4): Prepare -> Main -> Finalize -> Cleanup success,
// failure and cancel paths; Prepare commit of the PreparedRunContext and rollback of its
// side effects; retry, timeout and the non-repeatable policy; Cleanup never masking the
// root cause; streaming Main ended by stop_phase(); audit trail; engine shutdown.
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/phase_context.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "run_support.h"
#include "test_support.h"

namespace {

using fe::PhaseKind;
using fe::PhaseState;
using fe::RunEventKind;
using fe::RunOutcome;
using fe::StatusCode;
using fe_test::kMs;

constexpr std::array<PhaseKind, 4> kAll = {PhaseKind::Prepare, PhaseKind::Main, PhaseKind::Finalize,
                                           PhaseKind::Cleanup};

int index_of(PhaseKind kind) {
  return static_cast<int>(kind);
}

// Four one-step phases whose behaviour a test scripts.
struct Script {
  std::atomic<int> fail{-1};
  std::atomic<int> block{-1};
  std::atomic<bool> cleanup_fails{false};
  std::array<std::atomic<int>, 4> runs{};
  fe_test::Recorder<fe::Status> cleanup_saw;
  fe_test::Gate blocked;
};

struct Lifecycle {
  fe::NodeRegistry registry;
  Script script;

  Lifecycle() {
    for (const PhaseKind kind : kAll) {
      const int i = index_of(kind);
      fe_test::add_step_type(registry, "t.phase" + std::to_string(i),
                             [this, i](fe::ProcessContext& ctx) -> fe::Status {
                               script.runs[i].fetch_add(1);
                               if (i == index_of(PhaseKind::Cleanup)) {
                                 script.cleanup_saw.add(ctx.phase().failure());
                               }
                               if (script.block.load() == i) {
                                 script.blocked.open();
                                 return fe_test::block_until_cancelled(ctx);
                               }
                               if (script.fail.load() == i || (i == index_of(PhaseKind::Cleanup) &&
                                                               script.cleanup_fails.load())) {
                                 return fe::internal_error("phase " + std::to_string(i) + " broke");
                               }
                               return fe::Status();
                             });
    }
  }

  fe::RunPlan plan(fe::CleanupTrigger trigger = fe::CleanupTrigger::OnFailure) const {
    fe::RunPlanBuilder builder("lifecycle");
    for (const PhaseKind kind : kAll) {
      fe::PhaseOptions options;
      if (kind == PhaseKind::Cleanup) {
        options.cleanup_trigger = trigger;
      }
      const std::string type = "t.phase" + std::to_string(index_of(kind));
      builder.set_phase(kind, fe_test::step_graph(registry, type, type), options);
    }
    return fe_test::build_plan(builder);
  }
};

std::size_t index_of_event(const std::vector<fe::RunEvent>& events, RunEventKind kind,
                           PhaseKind phase) {
  for (std::size_t i = 0; i < events.size(); ++i) {
    if (events[i].kind == kind && events[i].phase == phase) {
      return i;
    }
  }
  return events.size();
}

}  // namespace

TEST_CASE("acceptance #3: Prepare -> Main -> Finalize -> Cleanup success path with audit") {
  Lifecycle l;
  fe_test::CapturingLogSink sink;
  fe::EngineOptions options;
  options.hooks.log_sink = &sink;
  const auto engine = fe_test::make_engine(std::move(options));
  fe_test::Recorder<RunEventKind> delivered;
  std::atomic<bool> on_driver{true};
  const std::thread::id caller = std::this_thread::get_id();
  fe::RunRequest request;
  request.on_event = [&](const fe::RunEvent& event) {
    delivered.add(event.kind);
    if (std::this_thread::get_id() == caller) {
      on_driver = false;
    }
  };
  const fe::RunPlan plan = l.plan(fe::CleanupTrigger::Always);
  auto run = engine->start_run(plan, std::move(request));
  REQUIRE(run.ok());
  const fe::PlanRunResult result = (*run)->wait().value();
  CHECK((*run)->done());
  CHECK((*run)->outcome() == RunOutcome::Succeeded);
  CHECK(result.outcome == RunOutcome::Succeeded);
  CHECK(result.status.ok());
  CHECK(result.cleanup_status.ok());
  CHECK_FALSE(result.failed_phase.has_value());
  CHECK(result.run_id == (*run)->id());
  CHECK(result.plan_revision == plan.revision());
  for (const PhaseKind kind : kAll) {
    CHECK(fe_test::state_of(result, kind) == PhaseState::Succeeded);
    CHECK(result.phase(kind)->attempts == 1);
    CHECK(l.script.runs[index_of(kind)].load() == 1);
    CHECK(result.phase(kind)->graph_state == fe::RunState::Completed);
  }
  // Cleanup ran without a failure to compensate.
  REQUIRE(l.script.cleanup_saw.size() == 1);
  CHECK(l.script.cleanup_saw.values()[0].ok());

  // The phase state machine, as recorded by the audit trail.
  const std::vector<fe::RunEvent>& events = result.events;
  CHECK(events.front().kind == RunEventKind::RunStarted);
  CHECK(events.back().kind == RunEventKind::RunFinished);
  std::vector<PhaseState> main_states;
  for (const fe::RunEvent& event : events) {
    CHECK(event.run_id == (*run)->id());
    CHECK(event.time_ns > 0);
    CHECK(event.wall_time_ns > 0);
    if (event.phase == PhaseKind::Main) {
      main_states.push_back(event.state);
    }
  }
  CHECK(main_states == std::vector<PhaseState>{PhaseState::Preparing, PhaseState::Ready,
                                               PhaseState::Running, PhaseState::Draining,
                                               PhaseState::Succeeded});
  const std::size_t entered = index_of_event(events, RunEventKind::PhaseEntered, PhaseKind::Main);
  REQUIRE(entered < events.size());
  const std::vector<std::string>& inputs = events[entered].inputs;
  CHECK(inputs.at(0) == "plan lifecycle@" + std::to_string(plan.revision()));
  CHECK(inputs.at(1).find("graph t.phase1@") == 0);
  CHECK(index_of_event(events, RunEventKind::PrepareCommitted, PhaseKind::Prepare) < entered);
  for (std::size_t i = 1; i < events.size(); ++i) {
    CHECK(events[i].time_ns >= events[i - 1].time_ns);
  }
  // Delivered to the callback (on the driver thread) and the log sink, in order.
  CHECK(on_driver.load());
  CHECK(delivered.values() == fe_test::event_kinds(events));
  CHECK((*run)->events().size() == events.size());
  std::size_t logged = 0;
  for (const std::string& message : sink.messages()) {
    logged += message.rfind("run " + std::to_string((*run)->id()) + ":", 0) == 0 ? 1 : 0;
  }
  CHECK(logged == events.size());
}

TEST_CASE("acceptance #3: failure of each phase; Cleanup runs and never masks the root cause") {
  Lifecycle l;
  const auto engine = fe_test::make_engine();

  SUBCASE("Prepare fails") {
    l.script.fail = index_of(PhaseKind::Prepare);
    const fe::PlanRunResult result = fe_test::run_to_end(*engine, l.plan());
    CHECK(result.outcome == RunOutcome::PrepareFailed);
    CHECK(result.failed_phase == PhaseKind::Prepare);
    CHECK(result.status.message().find("phase 0 broke") != std::string::npos);
    CHECK(fe_test::state_of(result, PhaseKind::Prepare) == PhaseState::Failed);
    CHECK(fe_test::state_of(result, PhaseKind::Main) == PhaseState::Skipped);
    CHECK(fe_test::state_of(result, PhaseKind::Finalize) == PhaseState::Skipped);
    CHECK(fe_test::state_of(result, PhaseKind::Cleanup) == PhaseState::Succeeded);
    CHECK(result.prepared == nullptr);
    REQUIRE(l.script.cleanup_saw.size() == 1);
    CHECK(l.script.cleanup_saw.values()[0] == result.status);
  }
  SUBCASE("Main fails") {
    l.script.fail = index_of(PhaseKind::Main);
    const fe::PlanRunResult result = fe_test::run_to_end(*engine, l.plan());
    CHECK(result.outcome == RunOutcome::MainFailed);
    CHECK(result.failed_phase == PhaseKind::Main);
    CHECK(fe_test::state_of(result, PhaseKind::Prepare) == PhaseState::Succeeded);
    CHECK(fe_test::state_of(result, PhaseKind::Main) == PhaseState::Failed);
    CHECK(fe_test::state_of(result, PhaseKind::Finalize) == PhaseState::Skipped);
    CHECK(fe_test::state_of(result, PhaseKind::Cleanup) == PhaseState::Succeeded);
    CHECK(result.phase(PhaseKind::Main)->graph_state == fe::RunState::Failed);
  }
  SUBCASE("Finalize fails: MainSucceededFinalizeFailed (FR-FINAL-006)") {
    l.script.fail = index_of(PhaseKind::Finalize);
    const fe::PlanRunResult result = fe_test::run_to_end(*engine, l.plan());
    CHECK(result.outcome == RunOutcome::MainSucceededFinalizeFailed);
    CHECK(fe::run_outcome_name(result.outcome) == "MainSucceededFinalizeFailed");
    CHECK(result.failed_phase == PhaseKind::Finalize);
    CHECK(fe_test::state_of(result, PhaseKind::Main) == PhaseState::Succeeded);
    CHECK(fe_test::state_of(result, PhaseKind::Finalize) == PhaseState::Failed);
    CHECK(fe_test::state_of(result, PhaseKind::Cleanup) == PhaseState::Succeeded);
  }
  SUBCASE("Cleanup fails after Main failed: recorded separately (FR-CLEAN-002)") {
    l.script.fail = index_of(PhaseKind::Main);
    l.script.cleanup_fails = true;
    const fe::PlanRunResult result = fe_test::run_to_end(*engine, l.plan());
    CHECK(result.outcome == RunOutcome::MainFailed);
    CHECK(result.status.message().find("phase 1 broke") != std::string::npos);
    CHECK(fe_test::state_of(result, PhaseKind::Cleanup) == PhaseState::Failed);
    CHECK(result.cleanup_status.message().find("phase 3 broke") != std::string::npos);
    CHECK(fe_test::count_events(result.events, RunEventKind::PhaseFailed, PhaseKind::Cleanup) == 1);
  }
  SUBCASE("Cleanup fails after a successful run (Always): the run still succeeded") {
    l.script.cleanup_fails = true;
    const fe::PlanRunResult result =
        fe_test::run_to_end(*engine, l.plan(fe::CleanupTrigger::Always));
    CHECK(result.outcome == RunOutcome::Succeeded);
    CHECK(result.status.ok());
    CHECK(result.cleanup_status.code() == StatusCode::Internal);
  }
}

TEST_CASE("acceptance #3: cancel during each phase") {
  const auto engine = fe_test::make_engine();
  for (const PhaseKind kind : {PhaseKind::Prepare, PhaseKind::Main, PhaseKind::Finalize}) {
    CAPTURE(fe::phase_kind_name(kind));
    Lifecycle fresh;
    fresh.script.block = index_of(kind);
    auto run = engine->start_run(fresh.plan(), {});
    REQUIRE(run.ok());
    fresh.script.blocked.wait();
    CHECK((*run)->current_phase() == kind);
    CHECK((*run)->phase_state(kind) == PhaseState::Running);
    (*run)->cancel();
    const fe::PlanRunResult result = (*run)->wait().value();
    CHECK(result.outcome == RunOutcome::Canceled);
    CHECK(result.status.code() == StatusCode::Cancelled);
    CHECK(result.failed_phase == kind);
    CHECK(fe_test::state_of(result, kind) == PhaseState::Canceled);
    for (const PhaseKind later : {PhaseKind::Main, PhaseKind::Finalize}) {
      if (index_of(later) > index_of(kind)) {
        CHECK(fe_test::state_of(result, later) == PhaseState::Skipped);
      }
    }
    // The cancel that triggered Cleanup does not cancel Cleanup.
    CHECK(fe_test::state_of(result, PhaseKind::Cleanup) == PhaseState::Succeeded);
    REQUIRE(fresh.script.cleanup_saw.size() == 1);
    CHECK(fresh.script.cleanup_saw.values()[0].code() == StatusCode::Cancelled);
    CHECK(fe_test::count_events(result.events, RunEventKind::PhaseCanceled, kind) == 1);
    CHECK(fe_test::count_events(result.events, RunEventKind::RolledBack, kind) == 1);
    (*run)->cancel();  // no effect once finished
  }
}

TEST_CASE("cancel during Cleanup cancels Cleanup but keeps the root cause") {
  Lifecycle l;
  const auto engine = fe_test::make_engine();
  {
    l.script.fail = index_of(PhaseKind::Main);
    l.script.block = index_of(PhaseKind::Cleanup);
    auto run = engine->start_run(l.plan(), {});
    REQUIRE(run.ok());
    l.script.blocked.wait();
    (*run)->cancel();
    const fe::PlanRunResult result = (*run)->wait().value();
    CHECK(result.outcome == RunOutcome::MainFailed);
    CHECK(result.status.message().find("phase 1 broke") != std::string::npos);
    CHECK(fe_test::state_of(result, PhaseKind::Cleanup) == PhaseState::Canceled);
    CHECK(result.cleanup_status.code() == StatusCode::Cancelled);
  }
}

TEST_CASE("acceptance #4: Prepare commits a PreparedRunContext that Main consumes") {
  fe::NodeRegistry registry;
  fe_test::ScratchDir dir;
  const fe::BufferPool pool = fe_test::make_pool(256, 4);
  std::atomic<int> compensations{0};
  std::atomic<std::size_t> devices_at_configure{0};
  fe_test::Recorder<std::string> main_saw;
  fe_test::add_step_type(registry, "t.prepare", [&](fe::ProcessContext& ctx) -> fe::Status {
    fe::PhaseContext phase = ctx.phase();
    FE_RETURN_IF_ERROR(phase.add_device("cam0"));
    FE_RETURN_IF_ERROR(phase.add_device("cam1"));
    FE_RETURN_IF_ERROR(
        phase.set_prepared(fe::PreparedSection::ResolvedParams, "exposure_us", std::int64_t{1200}));
    FE_RETURN_IF_ERROR(
        phase.set_prepared(fe::PreparedSection::ResourceBindings, "gpu", std::string("gpu0")));
    FE_RETURN_IF_ERROR(phase.set_prepared(fe::PreparedSection::ClockMapping, "cam1.offset_ns",
                                          std::int64_t{-250}));
    FE_RETURN_IF_ERROR(
        phase.set_prepared(fe::PreparedSection::Report, "checks", std::string("all passed")));
    FE_RETURN_IF_ERROR(phase.set_output_location("/data/scan-42"));
    FE_RETURN_IF_ERROR(phase.set_value("calib.version", std::int64_t{7}));
    FE_RETURN_IF_ERROR(phase.register_rollback("release devices", [&compensations] {
      compensations.fetch_add(1);
      return fe::Status();
    }));
    FE_ASSIGN_OR_RETURN(const std::string path, phase.create_file_artifact("calib"));
    fe_test::write_file(path, "K=[1 0 0; 0 1 0; 0 0 1]");
    FE_RETURN_IF_ERROR(phase.publish_file_artifact("calib"));
    return phase.publish_artifact("lut", fe::BufferView(fe_test::make_filled(pool, 32)));
  });
  fe_test::NodeHooks main_hooks;
  main_hooks.prepare = [&](fe::LifecycleContext& ctx) {
    // Main is instantiated by Prepare's commit check, with the PreparedRunContext.
    const fe::PreparedRunContext* prepared = ctx.phase().prepared();
    devices_at_configure = prepared != nullptr ? prepared->devices.size() : 0;
    return fe::Status();
  };
  fe_test::add_step_type(
      registry, "t.main",
      [&](fe::ProcessContext& ctx) {
        const fe::MetadataValue* version = ctx.phase().input_value("calib_version");
        REQUIRE(version != nullptr);
        main_saw.add("version " + std::to_string(std::get<std::int64_t>(*version)));
        const fe::Artifact calib = ctx.phase().input_artifact("calib");
        REQUIRE(calib.valid());
        main_saw.add(fe_test::read_file(calib.info().uri));
        const fe::PreparedRunContext* prepared = ctx.phase().prepared();
        REQUIRE(prepared != nullptr);
        main_saw.add(prepared->output_location);
        return fe::Status();
      },
      main_hooks);

  fe::PhaseOptions prepare;
  prepare.values = {{"calib.version", fe::ValueType::Int, true}};
  prepare.artifacts = {{"calib", "acme.calibration", 2, fe::StorageDomain::File, true},
                       {"lut", "acme.lut", 1, fe::StorageDomain::Memory, true}};
  fe::RunPlanBuilder builder("prepared");
  builder.set_phase(PhaseKind::Prepare, fe_test::step_graph(registry, "prep", "t.prepare"), prepare)
      .set_phase(PhaseKind::Main, fe_test::step_graph(registry, "main", "t.main"))
      .add_binding(fe::PhaseBinding::value(PhaseKind::Prepare, "calib.version", PhaseKind::Main,
                                           "calib_version", fe::ValueType::Int))
      .add_binding(fe::PhaseBinding::artifact(PhaseKind::Prepare, "calib", PhaseKind::Main, "calib",
                                              prepare.artifacts[0]));
  const auto engine = fe_test::make_engine(fe_test::artifact_engine(dir));
  auto run = engine->start_run(fe_test::build_plan(builder), {});
  REQUIRE(run.ok());
  const fe::PlanRunResult result = (*run)->wait().value();
  REQUIRE(result.outcome == RunOutcome::Succeeded);

  REQUIRE(result.prepared != nullptr);
  const fe::PreparedRunContext& prepared = *result.prepared;
  CHECK(prepared.run_id == (*run)->id());
  CHECK(prepared.devices == std::vector<std::string>{"cam0", "cam1"});
  CHECK(std::get<std::int64_t>(prepared.resolved_params.at("exposure_us")) == 1200);
  CHECK(std::get<std::string>(prepared.resource_bindings.at("gpu")) == "gpu0");
  CHECK(std::get<std::int64_t>(prepared.clock_mapping.at("cam1.offset_ns")) == -250);
  CHECK(std::get<std::string>(prepared.report.at("checks")) == "all passed");
  CHECK(prepared.output_location == "/data/scan-42");
  CHECK(std::get<std::int64_t>(prepared.values.at("calib.version")) == 7);
  REQUIRE(prepared.artifacts.size() == 2);
  const fe::Artifact calib = prepared.artifacts.at("calib");
  CHECK(calib.info().type == "acme.calibration");
  CHECK(calib.info().schema_version == 2);
  CHECK(calib.info().phase == PhaseKind::Prepare);
  CHECK(calib.info().checksum != 0);
  CHECK(calib.info().uri.find("run-" + std::to_string((*run)->id())) != std::string::npos);
  CHECK(prepared.artifacts.at("lut").data().length() == 32);
  CHECK((*run)->prepared() == result.prepared);
  CHECK(engine->artifacts().size() == 2);
  CHECK(engine->artifacts().find(calib.info().id).ok());

  CHECK(devices_at_configure.load() == 2);
  CHECK(main_saw.values() ==
        std::vector<std::string>{"version 7", "K=[1 0 0; 0 1 0; 0 0 1]", "/data/scan-42"});
  CHECK(compensations.load() == 0);  // committed: no rollback
  CHECK(fe_test::count_events(result.events, RunEventKind::PrepareCommitted, PhaseKind::Prepare) ==
        1);
  // Only the committed file is left (no staging leftovers).
  CHECK(dir.files() == std::vector<std::string>{calib.info().uri});
}

TEST_CASE("acceptance #4: Prepare failure or cancel rolls its side effects back") {
  fe::NodeRegistry registry;
  fe_test::ScratchDir dir;
  const fe::BufferPool pool = fe_test::make_pool(256, 4);
  std::atomic<int> compensations{0};
  std::atomic<int> how{0};  // 0 fail, 1 block until canceled, 2 omit a required value
  fe_test::Recorder<std::string> temp_paths;
  fe_test::Gate blocked;
  std::atomic<bool> main_configure_fails{false};
  fe_test::add_step_type(registry, "t.prepare", [&](fe::ProcessContext& ctx) -> fe::Status {
    fe::PhaseContext phase = ctx.phase();
    FE_RETURN_IF_ERROR(phase.register_rollback("release lease", [&compensations] {
      compensations.fetch_add(1);
      return fe::Status();
    }));
    FE_ASSIGN_OR_RETURN(const std::string path, phase.create_file_artifact("calib"));
    temp_paths.add(path);
    fe_test::write_file(path, "candidate");
    FE_RETURN_IF_ERROR(phase.publish_file_artifact("calib"));
    FE_RETURN_IF_ERROR(
        phase.publish_artifact("lut", fe::BufferView(fe_test::make_filled(pool, 16))));
    switch (how.load()) {
      case 0:
        return fe::internal_error("device check failed");
      case 1:
        blocked.open();
        return fe_test::block_until_cancelled(ctx);
      default:
        return fe::Status();  // without the required value "ok"
    }
  });
  fe_test::NodeHooks main_hooks;
  main_hooks.configure = [&main_configure_fails](const fe::NodeConfig&) {
    return main_configure_fails.load() ? fe::internal_error("no such device") : fe::Status();
  };
  fe_test::add_step_type(registry, "t.main", nullptr, main_hooks);
  fe::PhaseOptions prepare;
  prepare.values = {{"ok", fe::ValueType::Bool, true}};
  prepare.artifacts = {{"calib", "acme.calibration", 1, fe::StorageDomain::File, true},
                       {"lut", "acme.lut", 1, fe::StorageDomain::Memory, true}};
  // The required value is set unless `how` asks to omit it.
  fe_test::add_step_type(registry, "t.ok", [&how](fe::ProcessContext& ctx) {
    return how.load() == 2 ? fe::Status() : ctx.phase().set_value("ok", true);
  });
  fe::GraphBuilder prep_graph("prep", registry);
  prep_graph.add_node("step", "t.prepare").add_node("ok", "t.ok");
  fe::RunPlanBuilder builder("rollback");
  builder.set_phase(PhaseKind::Prepare, fe_test::build(prep_graph), prepare)
      .set_phase(PhaseKind::Main, fe_test::step_graph(registry, "main", "t.main"));
  const fe::RunPlan plan = fe_test::build_plan(builder);
  const auto engine = fe_test::make_engine(fe_test::artifact_engine(dir));

  RunOutcome expected = RunOutcome::PrepareFailed;
  std::string message;
  SUBCASE("a Prepare node fails") {
    how = 0;
    message = "device check failed";
  }
  SUBCASE("Prepare is canceled") {
    how = 1;
    expected = RunOutcome::Canceled;
  }
  SUBCASE("a required output is missing at Validate") {
    how = 2;
    message = "required value 'ok'";
  }
  SUBCASE("Main is not deployable at the commit check") {
    how = 3;
    main_configure_fails = true;
    message = "not deployable";
  }
  auto run = engine->start_run(plan, {});
  REQUIRE(run.ok());
  if (how.load() == 1) {
    blocked.wait();
    (*run)->cancel();
  }
  const fe::PlanRunResult result = (*run)->wait().value();
  CHECK(result.outcome == expected);
  if (!message.empty()) {
    CHECK(result.status.message().find(message) != std::string::npos);
  }
  CHECK(fe_test::state_of(result, PhaseKind::Main) == PhaseState::Skipped);
  CHECK(result.prepared == nullptr);
  CHECK((*run)->prepared() == nullptr);
  // Side effects released: compensation ran, no candidate artifact registered, temporary
  // and staged files deleted.
  CHECK(compensations.load() == 1);
  CHECK(engine->artifacts().size() == 0);
  REQUIRE(temp_paths.size() == 1);
  CHECK_FALSE(fe_test::file_exists(temp_paths.values()[0]));
  CHECK(dir.files().empty());
  const std::size_t rolled =
      index_of_event(result.events, RunEventKind::RolledBack, PhaseKind::Prepare);
  REQUIRE(rolled < result.events.size());
  CHECK(result.events[rolled].artifacts == std::vector<std::string>{"lut", "calib"});
  CHECK(result.events[rolled].detail == "1 rollback action(s)");
}

TEST_CASE("retry: a failed attempt is rolled back and retried with a fresh instance") {
  fe::NodeRegistry registry;
  std::atomic<int> attempts{0};
  std::atomic<int> instances{0};
  std::atomic<int> rollbacks{0};
  fe_test::NodeHooks hooks;
  hooks.configure = [&instances](const fe::NodeConfig&) {
    instances.fetch_add(1);
    return fe::Status();
  };
  fe_test::add_step_type(
      registry, "t.flaky",
      [&](fe::ProcessContext& ctx) -> fe::Status {
        FE_RETURN_IF_ERROR(ctx.phase().register_rollback("undo", [&rollbacks] {
          rollbacks.fetch_add(1);
          return fe::Status();
        }));
        FE_RETURN_IF_ERROR(ctx.phase().set_value("attempt", std::int64_t{ctx.phase().attempt()}));
        return attempts.fetch_add(1) < 2 ? fe::internal_error("transient") : fe::Status();
      },
      hooks);
  fe::PhaseOptions main;
  main.max_retries = 2;
  main.retry_delay_ns = kMs;
  main.values = {{"attempt", fe::ValueType::Int, true}};
  fe::RunPlanBuilder builder("retry");
  builder.set_phase(PhaseKind::Main, fe_test::step_graph(registry, "m", "t.flaky"), main);
  const auto engine = fe_test::make_engine();
  const fe::PlanRunResult result = fe_test::run_to_end(*engine, fe_test::build_plan(builder));
  CHECK(result.outcome == RunOutcome::Succeeded);
  CHECK(result.phase(PhaseKind::Main)->attempts == 3);
  CHECK(std::get<std::int64_t>(result.phase(PhaseKind::Main)->values.at("attempt")) == 3);
  CHECK(instances.load() == 3);
  CHECK(rollbacks.load() == 2);
  CHECK(fe_test::count_events(result.events, RunEventKind::PhaseRetry, PhaseKind::Main) == 2);
  CHECK(fe_test::count_events(result.events, RunEventKind::RolledBack, PhaseKind::Main) == 2);
  CHECK(fe_test::count_events(result.events, RunEventKind::PhaseEntered, PhaseKind::Main) == 3);

  SUBCASE("retries exhausted") {
    attempts = -10;
    const fe::PlanRunResult failed = fe_test::run_to_end(*engine, fe_test::build_plan(builder));
    CHECK(failed.outcome == RunOutcome::MainFailed);
    CHECK(failed.phase(PhaseKind::Main)->attempts == 3);
    CHECK(failed.status.message().find("transient") != std::string::npos);
  }
}

TEST_CASE("a non-repeatable phase is never retried (FR-CLEAN-003)") {
  fe::NodeRegistry registry;
  std::atomic<int> cleanup_runs{0};
  std::atomic<int> main_runs{0};
  fe_test::add_step_type(registry, "t.fail", [&main_runs](fe::ProcessContext&) {
    main_runs.fetch_add(1);
    return fe::internal_error("main broke");
  });
  // A node type that declares itself non-repeatable.
  fe_test::add_step_type(
      registry, "t.once",
      [&main_runs](fe::ProcessContext&) {
        main_runs.fetch_add(1);
        return fe::internal_error("main broke");
      },
      {}, false);
  fe_test::add_step_type(registry, "t.cleanup", [&cleanup_runs](fe::ProcessContext&) {
    cleanup_runs.fetch_add(1);
    return fe::internal_error("cleanup broke");
  });
  fe::PhaseOptions main;
  main.max_retries = 3;
  fe::PhaseOptions cleanup;
  cleanup.max_retries = 3;
  cleanup.repeatable = false;
  const auto engine = fe_test::make_engine();

  SUBCASE("node type declares non-repeatable") {
    fe::RunPlanBuilder builder("once");
    builder.set_phase(PhaseKind::Main, fe_test::step_graph(registry, "m", "t.once"), main);
    const fe::RunPlan plan = fe_test::build_plan(builder);
    CHECK_FALSE(plan.phase(PhaseKind::Main)->repeatable);
    const fe::PlanRunResult result = fe_test::run_to_end(*engine, plan);
    CHECK(result.phase(PhaseKind::Main)->attempts == 1);
    CHECK(main_runs.load() == 1);
    CHECK(result.phase(PhaseKind::Main)->detail == "not retried: the phase is not repeatable");
    const std::size_t failed =
        index_of_event(result.events, RunEventKind::PhaseFailed, PhaseKind::Main);
    REQUIRE(failed < result.events.size());
    CHECK(result.events[failed].trigger == "retry-policy");
  }
  SUBCASE("non-repeatable Cleanup is not retried; the root cause stays Main's") {
    fe::RunPlanBuilder builder("cleanup-once");
    builder.set_phase(PhaseKind::Main, fe_test::step_graph(registry, "m", "t.fail"))
        .set_phase(PhaseKind::Cleanup, fe_test::step_graph(registry, "c", "t.cleanup"), cleanup);
    const fe::PlanRunResult result = fe_test::run_to_end(*engine, fe_test::build_plan(builder));
    CHECK(result.outcome == RunOutcome::MainFailed);
    CHECK(result.status.message().find("main broke") != std::string::npos);
    CHECK(cleanup_runs.load() == 1);
    CHECK(result.phase(PhaseKind::Cleanup)->attempts == 1);
    CHECK(result.cleanup_status.message().find("cleanup broke") != std::string::npos);
  }
}

TEST_CASE("phase timeout fails the attempt with DeadlineExceeded and is retried") {
  fe::NodeRegistry registry;
  std::atomic<int> runs{0};
  fe_test::add_step_type(registry, "t.hang", [&runs](fe::ProcessContext& ctx) {
    runs.fetch_add(1);
    return fe_test::block_until_cancelled(ctx);
  });
  fe::PhaseOptions main;
  // The timeout runs from the graph start: each attempt must activate its node within it
  // (runs == 2), which took over 40 ms in loaded parallel runs.
  main.timeout_ns = 250 * kMs;
  main.max_retries = 1;
  SUBCASE("SingleShot") {
    main.mode = fe::RunMode::SingleShot;
  }
  SUBCASE("FiniteBatch") {
    main.mode = fe::RunMode::FiniteBatch;
  }
  fe::RunPlanBuilder builder("timeout");
  builder.set_phase(PhaseKind::Main, fe_test::step_graph(registry, "m", "t.hang"), main);
  const auto engine = fe_test::make_engine();
  const fe::PlanRunResult result = fe_test::run_to_end(*engine, fe_test::build_plan(builder));
  CHECK(result.outcome == RunOutcome::MainFailed);
  CHECK(result.status.code() == StatusCode::DeadlineExceeded);
  CHECK(result.phase(PhaseKind::Main)->attempts == 2);
  CHECK(runs.load() == 2);
  const std::size_t retry =
      index_of_event(result.events, RunEventKind::PhaseRetry, PhaseKind::Main);
  REQUIRE(retry < result.events.size());
  CHECK(result.events[retry].trigger == "timeout");
}

TEST_CASE("a ContinuousStream Main ends with stop_phase() and Finalize follows") {
  fe::NodeRegistry registry;
  std::atomic<int> emitted{0};
  std::atomic<bool> finalized{false};
  fe_test::NodeHooks stream;
  stream.process = [&emitted](fe::ProcessContext& /*ctx*/) {
    emitted.fetch_add(1);
    std::this_thread::sleep_for(std::chrono::microseconds(200));
    return fe::Status();
  };
  fe_test::add_type(registry, fe_test::describe("t.stream", {}, {}), stream);
  fe_test::add_step_type(registry, "t.final", [&finalized](fe::ProcessContext&) {
    finalized = true;
    return fe::Status();
  });
  fe::PhaseOptions main;
  main.mode = fe::RunMode::ContinuousStream;
  fe::RunPlanBuilder builder("stream");
  builder.set_phase(PhaseKind::Main, fe_test::step_graph(registry, "m", "t.stream"), main)
      .set_phase(PhaseKind::Finalize, fe_test::step_graph(registry, "f", "t.final"));
  const auto engine = fe_test::make_engine();
  auto run = engine->start_run(fe_test::build_plan(builder), {});
  REQUIRE(run.ok());
  REQUIRE((*run)->wait_for_phase_state(PhaseKind::Main, PhaseState::Running).ok());
  REQUIRE(fe_test::eventually([&] { return emitted.load() > 5; }));
  REQUIRE((*run)->stop_phase().ok());
  const fe::PlanRunResult result = (*run)->wait().value();
  CHECK(result.outcome == RunOutcome::Succeeded);
  CHECK(fe_test::state_of(result, PhaseKind::Main) == PhaseState::Succeeded);
  CHECK(result.phase(PhaseKind::Main)->graph_state == fe::RunState::Completed);
  CHECK(finalized.load());
  std::vector<PhaseState> main_states;
  for (const fe::RunEvent& event : result.events) {
    if (event.phase == PhaseKind::Main && event.kind == RunEventKind::PhaseStateChanged) {
      main_states.push_back(event.state);
    }
  }
  CHECK(main_states ==
        std::vector<PhaseState>{PhaseState::Ready, PhaseState::Running, PhaseState::Draining});
  CHECK((*run)->stop_phase().code() == StatusCode::FailedPrecondition);
  CHECK((*run)->wait_for_phase_state(PhaseKind::Prepare, PhaseState::Running).status().code() ==
        StatusCode::NotFound);
  CHECK((*run)->wait_for_phase_state(PhaseKind::Main, PhaseState::Failed).status().code() ==
        StatusCode::FailedPrecondition);
}

TEST_CASE("stop_phase() does not apply to SingleShot phases") {
  Lifecycle l;
  l.script.block = index_of(PhaseKind::Main);
  const auto engine = fe_test::make_engine();
  auto run = engine->start_run(l.plan(), {});
  REQUIRE(run.ok());
  l.script.blocked.wait();
  CHECK((*run)->stop_phase().code() == StatusCode::FailedPrecondition);
  CHECK((*run)->wait(0).status().code() == StatusCode::DeadlineExceeded);
  CHECK((*run)->outcome() == RunOutcome::Running);
  (*run)->cancel();
  CHECK((*run)->wait().value().outcome == RunOutcome::Canceled);
}

TEST_CASE("phases use the same scheduling on different execution domains (FR-SCHED-002)") {
  fe::NodeRegistry registry;
  fe_test::add_step_type(registry, "t.step", nullptr);
  fe::EngineOptions options;
  options.domains = {fe_test::domain("prep", 1), fe_test::domain("main", 2)};
  const auto engine = fe_test::make_engine(std::move(options));
  fe::RunPlanBuilder builder("domains");
  builder
      .set_phase(PhaseKind::Prepare,
                 fe_test::step_graph(registry, "p", "t.step", fe_test::on_domain("prep")))
      .set_phase(PhaseKind::Main,
                 fe_test::step_graph(registry, "m", "t.step", fe_test::on_domain("main")));
  const fe::PlanRunResult result = fe_test::run_to_end(*engine, fe_test::build_plan(builder));
  CHECK(result.outcome == RunOutcome::Succeeded);
  for (const fe::DomainMetrics& metrics : engine->domain_metrics()) {
    if (metrics.name == "prep" || metrics.name == "main") {
      CHECK(metrics.activations >= 1);
    }
  }
}

TEST_CASE("destroying the engine cancels an active Run; Cleanup is skipped") {
  Lifecycle l;
  l.script.block = index_of(PhaseKind::Main);
  auto engine = fe_test::make_engine();
  auto run = engine->start_run(l.plan(), {});
  REQUIRE(run.ok());
  l.script.blocked.wait();
  engine.reset();
  const fe::PlanRunResult result = (*run)->wait().value();
  CHECK(result.outcome == RunOutcome::Canceled);
  CHECK(fe_test::state_of(result, PhaseKind::Main) == PhaseState::Canceled);
  CHECK(fe_test::state_of(result, PhaseKind::Cleanup) == PhaseState::Skipped);
  CHECK(result.phase(PhaseKind::Cleanup)->detail == "the engine is shutting down");
  CHECK(l.script.runs[index_of(PhaseKind::Cleanup)].load() == 0);
}

TEST_CASE("a cancel or stop that arrives as a retry is announced ends the phase at once") {
  fe::NodeRegistry registry;
  std::atomic<int> runs{0};
  fe_test::add_step_type(registry, "t.hang", [&runs](fe::ProcessContext& ctx) {
    runs.fetch_add(1);
    return fe_test::block_until_cancelled(ctx);
  });
  fe_test::NodeHooks failing;
  failing.process = [&runs](fe::ProcessContext& ctx) {
    runs.fetch_add(1);
    ctx.source_done();
    return fe::internal_error("transient");
  };
  fe_test::add_type(registry, fe_test::describe("t.fail", {}, {}), failing);
  const auto engine = fe_test::make_engine();
  std::atomic<fe::Run*> current{nullptr};
  std::atomic<bool> stop_instead{false};
  fe::RunRequest request;
  // Runs synchronously on the driver, between the failed attempt and the retry delay.
  request.on_event = [&](const fe::RunEvent& event) {
    if (event.kind != RunEventKind::PhaseRetry) {
      return;
    }
    REQUIRE(fe_test::eventually([&] { return current.load() != nullptr; }));
    if (stop_instead.load()) {
      CHECK(current.load()->stop_phase().ok());
    } else {
      current.load()->cancel();
    }
  };
  fe::PhaseOptions main;
  main.max_retries = 3;
  main.retry_delay_ns = std::int64_t{60} * 1000 * kMs;  // never waited for in full
  std::string type = "t.hang";
  SUBCASE("cancel after a timeout already marked the attempt") {
    main.timeout_ns = 250 * kMs;  // long enough for the node to start (runs == 1)
  }
  SUBCASE("stop_phase() of a failed FiniteBatch attempt") {
    stop_instead = true;
    main.mode = fe::RunMode::FiniteBatch;
    type = "t.fail";
  }
  fe::RunPlanBuilder builder("retry-interrupt");
  builder.set_phase(PhaseKind::Main, fe_test::step_graph(registry, "m", type), main);
  const auto started = std::chrono::steady_clock::now();
  auto run = engine->start_run(fe_test::build_plan(builder), std::move(request));
  REQUIRE(run.ok());
  current = run->get();
  const fe::PlanRunResult result = (*run)->wait().value();
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(20));
  CHECK(runs.load() == 1);
  CHECK(result.phase(PhaseKind::Main)->attempts == 1);
  if (stop_instead.load()) {
    CHECK(result.outcome == RunOutcome::MainFailed);
    CHECK(result.phase(PhaseKind::Main)->detail == "not retried: stop_phase() was requested");
  } else {
    CHECK(result.outcome == RunOutcome::Canceled);
    CHECK(fe_test::state_of(result, PhaseKind::Main) == PhaseState::Canceled);
  }
}
