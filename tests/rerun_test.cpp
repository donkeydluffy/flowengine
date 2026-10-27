// Rerunning Finalize or Cleanup of a finished Run without re-executing Main (PRD §7.1,
// FR-RUN-008): the rerun binds the artifacts and the State Snapshot of the source Run, is
// refused when they were released or expired, and holds them while it runs.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/engine.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/run_plan.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "finalize_support.h"
#include "run_support.h"
#include "test_support.h"

namespace {

using fe::PhaseKind;
using fe_test::FreezeScript;
using fe_test::participant_ids;

struct Fixture {
  Fixture()
      : script(std::make_shared<FreezeScript>(fe_test::make_pool(256, 64))),
        store(fe::make_memory_state_store()) {
    fe_test::register_freeze_types(registry, script, false);
    // Cleanup: counts its runs and notes the failure and the snapshot it was given.
    fe_test::add_step_type(registry, "t.cleanup", [this](fe::ProcessContext& ctx) {
      const std::scoped_lock lock(mutex);
      ++cleanup_runs;
      cleanup_failure = ctx.phase().failure().code();
      const fe::FreezePoint* point = ctx.phase().input_snapshot();
      cleanup_snapshot = point != nullptr ? point->snapshot_location : std::string();
      return fe::Status();
    });
    // Finalize that holds its phase open until released or canceled, and notes its snapshot.
    fe_test::add_step_type(registry, "t.hold", [this](fe::ProcessContext& ctx) {
      {
        const std::scoped_lock lock(mutex);
        const fe::FreezePoint* point = ctx.phase().input_snapshot();
        hold_snapshot = point != nullptr ? point->snapshot_location : std::string();
      }
      hold_entered.open();
      while (!hold_release.is_open() && !ctx.phase().cancelled()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
      return ctx.phase().cancelled() ? fe::Status(fe::StatusCode::Cancelled, "canceled")
                                     : fe::Status();
    });
    fe::EngineOptions options = fe_test::artifact_engine(dir);
    options.state_store = store;
    engine = fe_test::make_engine(std::move(options));
  }

  // Main (freeze, FiniteBatch) -> Finalize `finalize_type`, bound by artifact bindings;
  // Cleanup (t.cleanup) when asked for. "poses" is kept for `poses_keep_ns` (0 = for ever).
  fe::RunPlanBuilder plan_builder(const std::string& finalize_type = "t.fuse",
                                  bool with_cleanup = false, std::int64_t poses_keep_ns = 0,
                                  const std::string& artifact_type = "test.scan-part") {
    fe::PhaseOptions main;
    main.mode = fe::RunMode::FiniteBatch;
    main.freeze = true;
    std::vector<fe::ArtifactDecl> decls;
    for (const std::string& id : participant_ids()) {
      fe::ArtifactDecl decl = fe_test::memory_decl(id);
      decl.type = artifact_type;
      decls.push_back(decl);
      main.artifacts.push_back(decl);
    }
    if (poses_keep_ns > 0) {
      fe::ArtifactPolicy policy;
      policy.keep_for_ns = poses_keep_ns;
      main.artifact_policies["poses"] = policy;
    }
    fe::PhaseOptions finalize;
    if (finalize_type == "t.fuse") {
      fe::ArtifactDecl model;
      model.name = "model";
      model.type = "test.model";
      model.storage = fe::StorageDomain::File;
      finalize.artifacts.push_back(model);
    }
    fe::RunPlanBuilder builder("scan-plan");
    builder.set_phase(PhaseKind::Main, fe_test::main_graph(registry), main)
        .set_phase(PhaseKind::Finalize,
                   fe_test::step_graph(registry, "finalize-" + finalize_type, finalize_type),
                   finalize);
    for (std::size_t i = 0; i < decls.size(); ++i) {
      builder.add_binding(fe::PhaseBinding::artifact(PhaseKind::Main, decls[i].name,
                                                     PhaseKind::Finalize, decls[i].name, decls[i]));
    }
    if (with_cleanup) {
      builder.set_phase(PhaseKind::Cleanup, fe_test::step_graph(registry, "cleanup", "t.cleanup"));
    }
    return builder;
  }

  // `base` with another Finalize graph; Main keeps its GraphRevision.
  fe::RunPlan with_finalize(const fe::RunPlan& base, const std::string& finalize_type) {
    fe::PhaseOptions finalize;
    fe::RunPlanBuilder builder(base.name());
    builder
        .set_phase(PhaseKind::Main, base.phase(PhaseKind::Main)->graph,
                   base.phase(PhaseKind::Main)->options)
        .set_phase(PhaseKind::Finalize,
                   fe_test::step_graph(registry, "finalize-" + finalize_type, finalize_type),
                   finalize);
    for (const fe::PhaseBinding& binding : base.bindings()) {
      builder.add_binding(binding);
    }
    return fe_test::build_plan(builder);
  }

  std::unique_ptr<fe::Run> run(const fe::RunPlan& plan) {
    fe::Result<std::unique_ptr<fe::Run>> started = engine->start_run(plan, {});
    INFO(started.status().to_string());
    REQUIRE(started.ok());
    return std::move(started).value();
  }
  // Runs `plan` to its end; the Run stays alive as the source of reruns.
  std::unique_ptr<fe::Run> finished(const fe::RunPlan& plan, fe::RunOutcome expected) {
    std::unique_ptr<fe::Run> source = run(plan);
    fe::Result<fe::PlanRunResult> result = source->wait();
    REQUIRE(result.ok());
    CAPTURE(result->status.to_string());
    REQUIRE(result->outcome == expected);
    return source;
  }
  fe::Result<std::unique_ptr<fe::Run>> rerun(const fe::Run& source, PhaseKind phase,
                                             fe::RerunOptions options = {}) {
    return engine->rerun_phase(source, phase, std::move(options));
  }
  fe::PlanRunResult rerun_to_end(const fe::Run& source, PhaseKind phase,
                                 fe::RerunOptions options = {}) {
    fe::Result<std::unique_ptr<fe::Run>> started = rerun(source, phase, std::move(options));
    INFO(started.status().to_string());
    REQUIRE(started.ok());
    fe::Result<fe::PlanRunResult> result = (*started)->wait();
    REQUIRE(result.ok());
    return std::move(result).value();
  }

  std::size_t called(const std::string& call) {
    const std::vector<std::string> log = script->log();
    return static_cast<std::size_t>(std::count(log.begin(), log.end(), call));
  }
  std::vector<std::string> store_keys() {
    fe::Result<std::vector<std::string>> keys = store->list("default");
    REQUIRE(keys.ok());
    return *keys;
  }
  std::uint64_t artifact_id(std::uint64_t run_id, const std::string& name) {
    for (const fe::ArtifactInfo& info : fe_test::run_artifacts(*engine, run_id)) {
      if (info.name == name) {
        return info.id;
      }
    }
    FAIL("run " << run_id << " has no artifact " << name);
    return 0;
  }
  std::uint32_t references(std::uint64_t id) {
    fe::Result<std::uint32_t> count = engine->artifacts().references(id);
    REQUIRE(count.ok());
    return *count;
  }
  int cleanups() {
    const std::scoped_lock lock(mutex);
    return cleanup_runs;
  }

  fe_test::ScratchDir dir;
  fe::NodeRegistry registry;
  std::shared_ptr<FreezeScript> script;
  std::shared_ptr<fe::StateStore> store;
  std::unique_ptr<fe::Engine> engine;

  std::mutex mutex;
  int cleanup_runs = 0;
  fe::StatusCode cleanup_failure = fe::StatusCode::Ok;
  std::string cleanup_snapshot;
  std::string hold_snapshot;
  fe_test::Gate hold_entered;
  fe_test::Gate hold_release;
};

std::string snapshot_of(const fe::PlanRunResult& result) {
  const fe::PhaseResult* main = result.phase(PhaseKind::Main);
  REQUIRE(main != nullptr);
  REQUIRE(main->freeze.has_value());
  return main->freeze->snapshot_location;
}

}  // namespace

TEST_CASE("rerun: Finalize runs again and Main does not") {
  Fixture f;
  const fe::RunPlan plan = fe_test::build_plan(f.plan_builder());
  const std::unique_ptr<fe::Run> source = f.finished(plan, fe::RunOutcome::Succeeded);
  const fe::PlanRunResult ended = source->wait().value();
  const std::uint64_t emitted = f.script->emitted.load();
  const int exports = f.script->exports.load();
  REQUIRE(emitted == 8);
  REQUIRE(f.called("keyframes:prepare_freeze") == 1);
  const std::string first_model = fe_test::read_file(
      f.engine->artifacts().find(f.artifact_id(ended.run_id, "model")).value().info().uri);

  const fe::PlanRunResult result = f.rerun_to_end(*source, PhaseKind::Finalize);
  REQUIRE(result.outcome == fe::RunOutcome::Succeeded);
  CHECK(result.run_id != ended.run_id);
  CHECK(result.rerun_of == ended.run_id);
  CHECK(result.rerun_phase == PhaseKind::Finalize);
  CHECK_FALSE(ended.rerun_of.has_value());

  // Main was not executed again: no activation, no freeze, no export, no new attempt.
  CHECK(f.script->emitted.load() == emitted);
  CHECK(f.script->exports.load() == exports);
  CHECK(f.called("keyframes:prepare_freeze") == 1);
  CHECK(fe_test::count_events(result.events, fe::RunEventKind::PhaseEntered, PhaseKind::Main) == 0);
  CHECK(fe_test::count_events(result.events, fe::RunEventKind::PhaseReused, PhaseKind::Main) == 1);
  CHECK(fe_test::count_events(result.events, fe::RunEventKind::PhaseEntered, PhaseKind::Finalize) ==
        1);
  const fe::PhaseResult* main = result.phase(PhaseKind::Main);
  REQUIRE(main != nullptr);
  CHECK(main->state == fe::PhaseState::Succeeded);
  CHECK(main->attempts == ended.phase(PhaseKind::Main)->attempts);
  CHECK(main->detail.rfind("reused from run " + std::to_string(ended.run_id), 0) == 0);
  CHECK(fe_test::state_of(result, PhaseKind::Finalize) == fe::PhaseState::Succeeded);
  CHECK(result.phase(PhaseKind::Main)->freeze->snapshot_location == snapshot_of(ended));

  // The rerun's artifact is its own; the source's stays.
  const std::vector<fe::ArtifactInfo> own = fe_test::run_artifacts(*f.engine, result.run_id);
  REQUIRE(own.size() == 1);
  CHECK(own[0].name == "model");
  CHECK(fe_test::read_file(own[0].uri) == first_model);
  CHECK(own[0].uri != f.engine->artifacts().find(f.artifact_id(ended.run_id, "model"))->info().uri);
  CHECK(fe_test::run_artifacts(*f.engine, ended.run_id).size() == 4);
  // The Run's references on the inputs end with it.
  for (const std::string& id : participant_ids()) {
    CHECK(f.references(f.artifact_id(ended.run_id, id)) == 0);
  }
  // The fixed Finalize reads the same inputs.
  CHECK(f.script->fused.size() == 3);
}

TEST_CASE("rerun: Finalize after a failed Finalize, with the failure fixed") {
  Fixture f;
  f.script->fail_finalize = true;
  const fe::RunPlan plan = fe_test::build_plan(f.plan_builder());
  const std::unique_ptr<fe::Run> source =
      f.finished(plan, fe::RunOutcome::MainSucceededFinalizeFailed);
  const std::uint64_t emitted = f.script->emitted.load();
  CHECK(fe_test::run_artifacts(*f.engine, source->id()).size() == 3);  // no model

  f.script->fail_finalize = false;
  const fe::PlanRunResult result = f.rerun_to_end(*source, PhaseKind::Finalize);
  CHECK(result.outcome == fe::RunOutcome::Succeeded);
  CHECK(result.status.ok());
  CHECK(f.script->emitted.load() == emitted);
  CHECK(fe_test::run_artifacts(*f.engine, result.run_id).size() == 1);

  // A rerun that fails again ends as the source did, with its own error.
  f.script->fail_finalize = true;
  const fe::PlanRunResult failed = f.rerun_to_end(*source, PhaseKind::Finalize);
  CHECK(failed.outcome == fe::RunOutcome::MainSucceededFinalizeFailed);
  CHECK(failed.failed_phase == PhaseKind::Finalize);
  CHECK(failed.status.code() == fe::StatusCode::Internal);
  CHECK(f.script->emitted.load() == emitted);
}

TEST_CASE("rerun: Cleanup runs again with the failure it compensates, and without Main") {
  Fixture f;
  f.script->fail_finalize = true;
  const fe::RunPlan plan = fe_test::build_plan(f.plan_builder("t.fuse", true));
  const std::unique_ptr<fe::Run> source =
      f.finished(plan, fe::RunOutcome::MainSucceededFinalizeFailed);
  const std::uint64_t emitted = f.script->emitted.load();
  REQUIRE(f.cleanups() == 1);
  const std::string snapshot = snapshot_of(source->wait().value());

  fe::Result<std::unique_ptr<fe::Run>> started = f.rerun(*source, PhaseKind::Cleanup);
  INFO(started.status().to_string());
  REQUIRE(started.ok());
  const fe::PlanRunResult result = (*started)->wait().value();
  CHECK(f.cleanups() == 2);
  CHECK(f.cleanup_failure == fe::StatusCode::Internal);
  CHECK(f.cleanup_snapshot == snapshot);
  CHECK(result.rerun_of == source->id());
  CHECK(result.rerun_phase == PhaseKind::Cleanup);
  // The rerun ends as the source did; only Cleanup is new.
  CHECK(result.outcome == fe::RunOutcome::MainSucceededFinalizeFailed);
  CHECK(result.status.code() == fe::StatusCode::Internal);
  CHECK(result.cleanup_status.ok());
  CHECK(fe_test::state_of(result, PhaseKind::Cleanup) == fe::PhaseState::Succeeded);
  CHECK(fe_test::state_of(result, PhaseKind::Finalize) == fe::PhaseState::Failed);
  CHECK(fe_test::count_events(result.events, fe::RunEventKind::PhaseEntered, PhaseKind::Main) == 0);
  CHECK(fe_test::count_events(result.events, fe::RunEventKind::PhaseEntered, PhaseKind::Finalize) ==
        0);
  CHECK(f.script->emitted.load() == emitted);
  CHECK(f.called("keyframes:prepare_freeze") == 1);

  // A rerun can be rerun: Cleanup of the rerun, then Finalize of that one (which does not
  // start Cleanup).
  const fe::PlanRunResult again = f.rerun_to_end(**started, PhaseKind::Cleanup);
  CHECK(again.rerun_of == result.run_id);
  CHECK(f.cleanups() == 3);
  f.script->fail_finalize = false;
  const fe::PlanRunResult fixed = f.rerun_to_end(**started, PhaseKind::Finalize);
  CHECK(fixed.outcome == fe::RunOutcome::Succeeded);
  CHECK(f.cleanups() == 3);
  CHECK(fe_test::state_of(fixed, PhaseKind::Cleanup) == fe::PhaseState::Skipped);
  CHECK(f.script->emitted.load() == emitted);
}

TEST_CASE("rerun: a Finalize rerun does not start Cleanup when it fails") {
  Fixture f;
  const fe::RunPlan plan = fe_test::build_plan(f.plan_builder("t.fuse", true));
  const std::unique_ptr<fe::Run> source = f.finished(plan, fe::RunOutcome::Succeeded);
  REQUIRE(f.cleanups() == 0);  // OnFailure
  f.script->fail_finalize = true;
  const fe::PlanRunResult result = f.rerun_to_end(*source, PhaseKind::Finalize);
  CHECK(result.outcome == fe::RunOutcome::MainSucceededFinalizeFailed);
  CHECK(f.cleanups() == 0);
  CHECK(fe_test::state_of(result, PhaseKind::Cleanup) == fe::PhaseState::Skipped);
}

TEST_CASE("rerun: Cleanup after a failed Main compensates, Finalize is refused") {
  Fixture f;
  f.script->fail_prepare = "keyframes";
  const fe::RunPlan plan = fe_test::build_plan(f.plan_builder("t.fuse", true));
  const std::unique_ptr<fe::Run> source = f.finished(plan, fe::RunOutcome::MainFailed);
  REQUIRE(f.cleanups() == 1);

  const fe::Result<std::unique_ptr<fe::Run>> refused = f.rerun(*source, PhaseKind::Finalize);
  CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(refused.status().message().find("Main") != std::string::npos);

  const fe::PlanRunResult result = f.rerun_to_end(*source, PhaseKind::Cleanup);
  CHECK(f.cleanups() == 2);
  CHECK(result.outcome == fe::RunOutcome::MainFailed);
  CHECK(result.failed_phase == PhaseKind::Main);
  CHECK(result.status.code() == fe::StatusCode::Unavailable);
  CHECK(f.cleanup_failure == fe::StatusCode::Unavailable);
  CHECK(f.cleanup_snapshot.empty());  // the freeze aborted
}

TEST_CASE("rerun: refusals that do not depend on the Run's inputs") {
  Fixture f;
  const fe::RunPlan plan = fe_test::build_plan(f.plan_builder());
  const std::unique_ptr<fe::Run> source = f.finished(plan, fe::RunOutcome::Succeeded);

  // Only Finalize and Cleanup can run alone.
  for (const PhaseKind phase : {PhaseKind::Prepare, PhaseKind::Main}) {
    CAPTURE(fe::phase_kind_name(phase));
    CHECK(f.rerun(*source, phase).status().code() == fe::StatusCode::InvalidArgument);
  }
  // The plan has no Cleanup.
  const fe::Result<std::unique_ptr<fe::Run>> no_cleanup = f.rerun(*source, PhaseKind::Cleanup);
  CHECK(no_cleanup.status().code() == fe::StatusCode::NotFound);
  // A Run of another engine.
  Fixture other;
  const fe::Result<std::unique_ptr<fe::Run>> foreign = other.rerun(*source, PhaseKind::Finalize);
  CHECK(foreign.status().code() == fe::StatusCode::InvalidArgument);
  // Nothing was started: the source's inputs are not held.
  for (const std::string& id : participant_ids()) {
    CHECK(f.references(f.artifact_id(source->id(), id)) == 0);
  }
}

TEST_CASE("rerun: a Run that has not finished is refused") {
  Fixture f;
  const fe::RunPlan plan = fe_test::build_plan(f.plan_builder("t.hold"));
  const std::unique_ptr<fe::Run> source = f.run(plan);
  f.hold_entered.wait();  // Finalize is executing
  const fe::Result<std::unique_ptr<fe::Run>> refused = f.rerun(*source, PhaseKind::Finalize);
  CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(refused.status().message().find("has not finished") != std::string::npos);
  f.hold_release.open();
  REQUIRE(source->wait().value().outcome == fe::RunOutcome::Succeeded);
  // The same call works once it finished: Finalize (which does not hold now) runs again.
  CHECK(f.rerun_to_end(*source, PhaseKind::Finalize).outcome == fe::RunOutcome::Succeeded);
}

TEST_CASE("rerun: an input artifact that was removed or expired refuses the rerun") {
  SUBCASE("removed") {
    Fixture f;
    const fe::RunPlan plan = fe_test::build_plan(f.plan_builder());
    const std::unique_ptr<fe::Run> source = f.finished(plan, fe::RunOutcome::Succeeded);
    const std::string snapshot = snapshot_of(source->wait().value());
    const std::uint64_t poses = f.artifact_id(source->id(), "poses");
    REQUIRE(f.engine->artifacts().remove(poses).ok());
    const fe::Result<std::unique_ptr<fe::Run>> refused = f.rerun(*source, PhaseKind::Finalize);
    CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
    CHECK(refused.status().message().find("poses#" + std::to_string(poses)) != std::string::npos);
    // The refusal took nothing: no reference stays, and the snapshot goes at once.
    for (const std::string& id : {"keyframes", "map"}) {
      CHECK(f.references(f.artifact_id(source->id(), id)) == 0);
    }
    CHECK(f.engine->release_snapshot(snapshot).ok());
    CHECK(f.store_keys().empty());
  }
  SUBCASE("expired") {
    Fixture f;
    const fe::RunPlan plan = fe_test::build_plan(f.plan_builder("t.fuse", false, 1));
    const std::unique_ptr<fe::Run> source = f.finished(plan, fe::RunOutcome::Succeeded);
    const std::uint64_t poses = f.artifact_id(source->id(), "poses");
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    (void)f.engine->artifacts().sweep();
    REQUIRE_FALSE(f.engine->artifacts().find(poses).ok());
    const fe::Result<std::unique_ptr<fe::Run>> refused = f.rerun(*source, PhaseKind::Finalize);
    CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
    CHECK(refused.status().message().find("released or expired") != std::string::npos);
  }
}

TEST_CASE("rerun: a released State Snapshot refuses the rerun and takes nothing") {
  Fixture f;
  const fe::RunPlan plan = fe_test::build_plan(f.plan_builder());
  const std::unique_ptr<fe::Run> source = f.finished(plan, fe::RunOutcome::Succeeded);
  const std::string snapshot = snapshot_of(source->wait().value());
  REQUIRE_FALSE(f.store_keys().empty());
  // No Run holds it any more: the release removes the records at once.
  REQUIRE(f.engine->release_snapshot(snapshot).ok());
  CHECK(f.store_keys().empty());
  CHECK(f.engine->release_snapshot(snapshot).code() == fe::StatusCode::NotFound);
  CHECK(f.engine->release_snapshot("default/no-such").code() == fe::StatusCode::NotFound);

  const fe::Result<std::unique_ptr<fe::Run>> refused = f.rerun(*source, PhaseKind::Finalize);
  CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(refused.status().message().find("State Snapshot") != std::string::npos);
  // The artifacts the rerun looked at were let go again.
  for (const std::string& id : participant_ids()) {
    CHECK(f.references(f.artifact_id(source->id(), id)) == 0);
  }
  CHECK(f.engine->artifacts().remove(f.artifact_id(source->id(), "keyframes")).ok());
}

TEST_CASE("rerun: the graphs of the reused phases and the artifact contracts must match") {
  Fixture f;
  const fe::RunPlan plan = fe_test::build_plan(f.plan_builder());
  const std::unique_ptr<fe::Run> source = f.finished(plan, fe::RunOutcome::Succeeded);

  // A plan built again has another Main graph revision.
  fe::RerunOptions rebuilt;
  rebuilt.plan = fe_test::build_plan(f.plan_builder());
  const fe::Result<std::unique_ptr<fe::Run>> mismatch =
      f.rerun(*source, PhaseKind::Finalize, rebuilt);
  CHECK(mismatch.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(mismatch.status().message().find("phase Main no longer matches") != std::string::npos);

  // Main's artifacts declared under another type: its graph is the same, the contract is not.
  const fe::RunPlan other_type =
      fe_test::build_plan(f.plan_builder("t.fuse", false, 0, "test.other-part"));
  fe::RunPlanBuilder builder("scan-plan");
  builder
      .set_phase(PhaseKind::Main, plan.phase(PhaseKind::Main)->graph,
                 other_type.phase(PhaseKind::Main)->options)
      .set_phase(PhaseKind::Finalize, other_type.phase(PhaseKind::Finalize)->graph,
                 other_type.phase(PhaseKind::Finalize)->options);
  for (const fe::PhaseBinding& binding : other_type.bindings()) {
    builder.add_binding(binding);
  }
  fe::RerunOptions retyped;
  retyped.plan = fe_test::build_plan(builder);
  const fe::Result<std::unique_ptr<fe::Run>> contract =
      f.rerun(*source, PhaseKind::Finalize, retyped);
  CHECK(contract.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(contract.status().message().find("contract") != std::string::npos);
  for (const std::string& id : participant_ids()) {
    CHECK(f.references(f.artifact_id(source->id(), id)) == 0);
  }

  // A new Finalize graph over the same Main works, and is the one that runs.
  fe::RerunOptions fixed;
  fixed.plan = f.with_finalize(plan, "t.hold");
  f.hold_release.open();
  const fe::PlanRunResult result = f.rerun_to_end(*source, PhaseKind::Finalize, fixed);
  CHECK(result.outcome == fe::RunOutcome::Succeeded);
  bool ran_new_graph = false;
  for (const fe::RunEvent& event : result.events) {
    for (const std::string& input : event.inputs) {
      ran_new_graph = ran_new_graph || input.rfind("graph finalize-t.hold@", 0) == 0;
    }
  }
  CHECK(ran_new_graph);
}

TEST_CASE("rerun: the rerun holds the snapshot and the artifacts while it runs") {
  Fixture f;
  const fe::RunPlan plan = fe_test::build_plan(f.plan_builder());
  const std::unique_ptr<fe::Run> source = f.finished(plan, fe::RunOutcome::Succeeded);
  const fe::PlanRunResult ended = source->wait().value();
  const std::string snapshot = snapshot_of(ended);
  const std::vector<std::string> keys = f.store_keys();
  REQUIRE_FALSE(keys.empty());

  fe::RerunOptions held;
  held.plan = f.with_finalize(plan, "t.hold");
  fe::Result<std::unique_ptr<fe::Run>> started = f.rerun(*source, PhaseKind::Finalize, held);
  REQUIRE(started.ok());
  f.hold_entered.wait();
  {
    const std::scoped_lock lock(f.mutex);
    CHECK(f.hold_snapshot == snapshot);  // PhaseContext::input_snapshot()
  }

  // The inputs are referenced like a cross-Run binding's.
  for (const std::string& id : participant_ids()) {
    const std::uint64_t artifact = f.artifact_id(ended.run_id, id);
    CHECK(f.references(artifact) == 1);
    CHECK(f.engine->artifacts().remove(artifact).code() == fe::StatusCode::FailedPrecondition);
  }
  // A release now waits for the rerun: the snapshot stays readable, and no new rerun can bind it.
  CHECK(f.engine->release_snapshot(snapshot).ok());
  CHECK(f.store_keys() == keys);
  CHECK(fe::read_checkpoint(*f.store, snapshot).ok());
  const fe::Result<std::unique_ptr<fe::Run>> late = f.rerun(*source, PhaseKind::Finalize, held);
  CHECK(late.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(late.status().message().find("released") != std::string::npos);

  // The rerun ends: the release takes effect, nothing is left behind.
  f.hold_release.open();
  REQUIRE((*started)->wait().value().outcome == fe::RunOutcome::Succeeded);
  CHECK(f.store_keys().empty());
  for (const std::string& id : participant_ids()) {
    const std::uint64_t artifact = f.artifact_id(ended.run_id, id);
    CHECK(f.references(artifact) == 0);
    CHECK(f.engine->artifacts().remove(artifact).ok());
  }
}

TEST_CASE("rerun: a canceled rerun lets go of what it held") {
  Fixture f;
  const fe::RunPlan plan = fe_test::build_plan(f.plan_builder());
  const std::unique_ptr<fe::Run> source = f.finished(plan, fe::RunOutcome::Succeeded);
  const fe::PlanRunResult ended = source->wait().value();
  const std::string snapshot = snapshot_of(ended);

  fe::RerunOptions held;
  held.plan = f.with_finalize(plan, "t.hold");
  fe::Result<std::unique_ptr<fe::Run>> started = f.rerun(*source, PhaseKind::Finalize, held);
  REQUIRE(started.ok());
  f.hold_entered.wait();
  (*started)->cancel();
  const fe::PlanRunResult result = (*started)->wait().value();
  CHECK(result.outcome == fe::RunOutcome::Canceled);
  CHECK(result.rerun_of == ended.run_id);
  for (const std::string& id : participant_ids()) {
    CHECK(f.references(f.artifact_id(ended.run_id, id)) == 0);
  }
  // Nothing holds the snapshot: a release removes it on the spot.
  CHECK(f.engine->release_snapshot(snapshot).ok());
  CHECK(f.store_keys().empty());
}

TEST_CASE("rerun: the Run that froze the snapshot holds it until it ends") {
  Fixture f;
  const fe::RunPlan plan = fe_test::build_plan(f.plan_builder("t.hold"));
  const std::unique_ptr<fe::Run> source = f.run(plan);
  f.hold_entered.wait();  // Main committed its freeze; Finalize executes
  std::string snapshot;
  {
    const std::scoped_lock lock(f.mutex);
    snapshot = f.hold_snapshot;
  }
  REQUIRE_FALSE(snapshot.empty());
  CHECK(f.engine->release_snapshot(snapshot).ok());
  CHECK(fe::read_checkpoint(*f.store, snapshot).ok());  // Finalize can still use it
  f.hold_release.open();
  REQUIRE(source->wait().value().outcome == fe::RunOutcome::Succeeded);
  CHECK(f.store_keys().empty());
}
