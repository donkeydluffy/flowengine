// Finalize two-phase freeze and Artifact collaboration (PRD §7.4, FR-FINAL-001..003/006/007,
// §24.1 #5): three stateful nodes freeze on one barrier, export artifacts, and the
// Finalize graph fuses them; failures and cancels abort the freeze and export nothing.
#include <algorithm>
#include <cstdint>
#include <cstring>
#include <memory>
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

using fe_test::FreezeScript;
using fe_test::participant_ids;

struct Fixture {
  explicit Fixture(bool async = false)
      : script(std::make_shared<FreezeScript>(fe_test::make_pool(256, 64))),
        store(fe::make_memory_state_store()) {
    fe_test::register_freeze_types(registry, script, async);
    fe::EngineOptions options = fe_test::artifact_engine(dir);
    options.state_store = store;
    engine = fe_test::make_engine(std::move(options));
  }

  std::size_t index_of(const std::string& call) {
    const std::vector<std::string> log = script->log();
    const auto it = std::find(log.begin(), log.end(), call);
    REQUIRE(it != log.end());
    return static_cast<std::size_t>(it - log.begin());
  }
  bool called(const std::string& call) {
    const std::vector<std::string> log = script->log();
    return std::find(log.begin(), log.end(), call) != log.end();
  }
  std::vector<std::string> store_keys() {
    fe::Result<std::vector<std::string>> keys = store->list("default");
    REQUIRE(keys.ok());
    return *keys;
  }

  fe_test::ScratchDir dir;
  fe::NodeRegistry registry;
  std::shared_ptr<FreezeScript> script;
  std::shared_ptr<fe::StateStore> store;
  std::unique_ptr<fe::Engine> engine;
};

void check_no_finalize_files(const fe_test::ScratchDir& dir) {
  for (const std::string& file : dir.files()) {
    CAPTURE(file);
    CHECK(file.find("model") == std::string::npos);
  }
}

}  // namespace

TEST_CASE("finalize: three stateful nodes freeze on one barrier and Finalize fuses the exports") {
  for (const fe::RunMode mode : {fe::RunMode::FiniteBatch, fe::RunMode::SingleShot}) {
    CAPTURE(fe::run_mode_name(mode));
    Fixture f;
    const fe::RunPlan plan = fe_test::build_plan(fe_test::freeze_plan(f.registry, mode));
    const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, plan);
    INFO(result.status.to_string());
    REQUIRE(result.outcome == fe::RunOutcome::Succeeded);

    // One freeze point: same barrier, graph revision, Config Epoch, Membership Epoch and
    // Source Range.
    const fe::PhaseResult* main = result.phase(fe::PhaseKind::Main);
    REQUIRE(main->freeze.has_value());
    const fe::FreezePoint& point = *main->freeze;
    CHECK(point.run_id == result.run_id);
    CHECK(point.barrier_id > 0);
    CHECK(point.graph == "scan");
    CHECK(point.graph_revision == plan.phase(fe::PhaseKind::Main)->graph.revision());
    CHECK(point.membership_epoch == 1);
    CHECK(point.participants == participant_ids());  // "tap" is stateless
    REQUIRE(point.sources.size() == 1);
    CHECK(point.sources[0].node == "frames");
    CHECK(point.sources[0].has_position);
    CHECK(point.sources[0].position.range_end == f.script->frames);
    CHECK_FALSE(point.snapshot_location.empty());
    const std::vector<fe::FreezePoint> seen = f.script->seen();
    REQUIRE(seen.size() == 3);
    for (const fe::FreezePoint& prepared : seen) {
      CHECK(fe_test::same_point(prepared, point));
      CHECK(prepared.snapshot_location.empty());  // not frozen yet during PrepareFreeze
    }

    // Two phases: every PrepareFreeze before any freeze, the exports before Stop.
    std::size_t last_prepare = 0;
    for (const std::string& id : participant_ids()) {
      last_prepare = std::max(last_prepare, f.index_of(id + ":prepare_freeze"));
    }
    for (const std::string& id : participant_ids()) {
      CHECK(f.index_of(id + ":snapshot") > last_prepare);
      CHECK(f.index_of(id + ":export_artifact") > f.index_of("map:snapshot"));
      CHECK(f.index_of(id + ":stop") > f.index_of("map:export_artifact"));
    }
    CHECK(f.script->aborts.load() == 0);

    // The State Snapshot records the same point.
    fe::Result<fe::CheckpointInfo> snapshot =
        fe::read_checkpoint(*f.store, point.snapshot_location);
    REQUIRE(snapshot.ok());
    CHECK(snapshot->barrier_id == point.barrier_id);
    CHECK(snapshot->graph_revision == point.graph_revision);
    CHECK(snapshot->config_epoch == point.config_epoch);
    CHECK(snapshot->membership_epoch == point.membership_epoch);
    REQUIRE(snapshot->sources.size() == 1);
    CHECK(snapshot->sources[0].position.range_end == f.script->frames);
    for (const fe::NodeCheckpoint& node : snapshot->nodes) {
      const bool participant = node.node != "frames" && node.node != "tap";
      CAPTURE(node.node);
      CHECK(node.records == (participant ? 1U : 0U));
    }

    // Every export is a committed artifact recording the point; Finalize consumed them.
    const std::uint64_t sum = f.script->frames * (f.script->frames - 1) / 2;
    std::string model;
    for (const std::string& id : participant_ids()) {
      const auto it = main->artifacts.find(id);
      REQUIRE(it != main->artifacts.end());
      const fe::ArtifactInfo& info = it->second.info();
      CHECK(info.producer_node == id);
      CHECK(info.config_epoch == point.config_epoch);
      REQUIRE(info.freeze.has_value());
      CHECK(fe_test::same_point(*info.freeze, point));
      CHECK(info.freeze->snapshot_location == point.snapshot_location);
      CHECK(f.engine->artifacts().find(info.id).ok());
      model += id + "=" + std::to_string(f.script->frames) + "/" + std::to_string(sum) + ";";
    }
    const fe::PhaseResult* finalize = result.phase(fe::PhaseKind::Finalize);
    REQUIRE(finalize->state == fe::PhaseState::Succeeded);
    const auto fused = finalize->artifacts.find("model");
    REQUIRE(fused != finalize->artifacts.end());
    CHECK_FALSE(fused->second.info().freeze.has_value());
    CHECK(fe_test::read_file(fused->second.info().uri) == model);

    CHECK(fe_test::count_events(result.events, fe::RunEventKind::FreezePrepared,
                                fe::PhaseKind::Main) == 1);
    CHECK(fe_test::count_events(result.events, fe::RunEventKind::FreezeCommitted,
                                fe::PhaseKind::Main) == 1);
    CHECK(fe_test::count_events(result.events, fe::RunEventKind::FreezeAborted,
                                fe::PhaseKind::Main) == 0);
  }
}

TEST_CASE("finalize: a stream phase stopped with stop_phase() freezes at its drained position") {
  Fixture f;
  f.script->frames = 0;  // until stopped
  const fe::RunPlan plan =
      fe_test::build_plan(fe_test::freeze_plan(f.registry, fe::RunMode::ContinuousStream));
  fe::Result<std::unique_ptr<fe::Run>> run = f.engine->start_run(plan, {});
  REQUIRE(run.ok());
  REQUIRE((*run)->wait_for_phase_state(fe::PhaseKind::Main, fe::PhaseState::Running).ok());
  while (f.script->emitted.load() < 3) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  REQUIRE((*run)->stop_phase().ok());
  fe::Result<fe::PlanRunResult> result = (*run)->wait();
  REQUIRE(result.ok());
  INFO(result->status.to_string());
  REQUIRE(result->outcome == fe::RunOutcome::Succeeded);
  const fe::FreezePoint& point = *result->phase(fe::PhaseKind::Main)->freeze;
  REQUIRE(point.sources.size() == 1);
  const std::uint64_t frames = point.sources[0].position.range_end;
  CHECK(frames > 0);
  // Every participant consumed exactly the frames before the barrier.
  for (const std::string& part : f.script->fused) {
    CHECK(part.find("=" + std::to_string(frames) + "/") != std::string::npos);
  }
}

TEST_CASE("finalize: a failed PrepareFreeze aborts the freeze and exports nothing") {
  Fixture f;
  f.script->fail_prepare = "poses";
  const fe::RunPlan plan =
      fe_test::build_plan(fe_test::freeze_plan(f.registry, fe::RunMode::FiniteBatch));
  const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, plan);
  CHECK(result.outcome == fe::RunOutcome::MainFailed);
  CHECK(result.failed_phase == fe::PhaseKind::Main);
  CHECK(result.status.code() == fe::StatusCode::Unavailable);
  CHECK(result.status.message().find("Finalize freeze aborted") != std::string::npos);
  CHECK(result.status.message().find("'poses'") != std::string::npos);
  CHECK(result.status.message().find("prepare_freeze failed: device lost") != std::string::npos);
  CHECK(fe_test::state_of(result, fe::PhaseKind::Finalize) == fe::PhaseState::Skipped);

  // Abort Preparation: the participant Ready before the failure rolls back; no participant
  // was frozen or exported, nothing is registered and no State Snapshot remains.
  CHECK(f.called("keyframes:abort_freeze"));
  CHECK_FALSE(f.called("poses:abort_freeze"));
  CHECK_FALSE(f.called("map:prepare_freeze"));
  CHECK_FALSE(f.called("keyframes:snapshot"));
  CHECK(f.script->exports.load() == 0);
  CHECK(f.engine->artifacts().size() == 0);
  CHECK(f.store_keys().empty());
  CHECK_FALSE(result.phase(fe::PhaseKind::Main)->freeze.has_value());
  CHECK(fe_test::count_events(result.events, fe::RunEventKind::FreezePrepared,
                              fe::PhaseKind::Main) == 0);
  CHECK(fe_test::count_events(result.events, fe::RunEventKind::FreezeAborted,
                              fe::PhaseKind::Main) == 1);
  // The nodes are still stopped after the abort.
  CHECK(f.index_of("keyframes:stop") > f.index_of("keyframes:abort_freeze"));
}

TEST_CASE("finalize: a failed export after every participant was Ready aborts them all") {
  Fixture f;
  f.script->fail_export = "map";
  const fe::RunPlan plan =
      fe_test::build_plan(fe_test::freeze_plan(f.registry, fe::RunMode::FiniteBatch));
  const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, plan);
  CHECK(result.outcome == fe::RunOutcome::MainFailed);
  CHECK(result.status.code() == fe::StatusCode::DataLoss);
  CHECK(f.script->aborts.load() == 3);
  // keyframes and poses published before map failed: their exports are discarded.
  CHECK(f.script->exports.load() == 2);
  CHECK(f.engine->artifacts().size() == 0);
  CHECK(f.store_keys().empty());
  CHECK(fe_test::count_events(result.events, fe::RunEventKind::FreezePrepared,
                              fe::PhaseKind::Main) == 1);
  CHECK(fe_test::count_events(result.events, fe::RunEventKind::FreezeAborted,
                              fe::PhaseKind::Main) == 1);
}

TEST_CASE("finalize: a failed Finalize graph leaves no partial result visible") {
  Fixture f;
  f.script->fail_finalize = true;
  const fe::RunPlan plan =
      fe_test::build_plan(fe_test::freeze_plan(f.registry, fe::RunMode::FiniteBatch));
  const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, plan);
  CHECK(result.outcome == fe::RunOutcome::MainSucceededFinalizeFailed);
  CHECK(result.failed_phase == fe::PhaseKind::Finalize);
  CHECK(result.status.message().find("fusion diverged") != std::string::npos);
  // Finalize read the three exports, published its model and failed: the model never
  // reached the catalog, the Run's results or its final location.
  CHECK(f.script->fused.size() == 3);
  const std::vector<fe::ArtifactInfo> committed = fe_test::run_artifacts(*f.engine, result.run_id);
  CHECK(committed.size() == 3);
  for (const fe::ArtifactInfo& info : committed) {
    CHECK(info.phase == fe::PhaseKind::Main);
  }
  CHECK(result.phase(fe::PhaseKind::Finalize)->artifacts.empty());
  check_no_finalize_files(f.dir);
}

TEST_CASE("finalize: Finalize's commit validates before anything becomes visible") {
  // Finalize also declares a required "report" it never publishes: validation fails at
  // commit, so the published model is discarded with it.
  Fixture f;
  fe::PhaseOptions main;
  main.mode = fe::RunMode::FiniteBatch;
  main.freeze = true;
  fe::PhaseOptions finalize;
  fe::ArtifactDecl model;
  model.name = "model";
  model.type = "test.model";
  model.storage = fe::StorageDomain::File;
  model.required = false;
  finalize.artifacts = {model, fe_test::memory_decl("report")};
  fe::RunPlanBuilder builder("scan-plan");
  for (const std::string& id : participant_ids()) {
    main.artifacts.push_back(fe_test::memory_decl(id));
    builder.add_binding(fe::PhaseBinding::artifact(fe::PhaseKind::Main, id, fe::PhaseKind::Finalize,
                                                   id, fe_test::memory_decl(id)));
  }
  builder.set_phase(fe::PhaseKind::Main, fe_test::main_graph(f.registry), main)
      .set_phase(fe::PhaseKind::Finalize, fe_test::step_graph(f.registry, "fuse", "t.fuse"),
                 finalize);
  const fe::RunPlan plan = fe_test::build_plan(builder);
  const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, plan);
  CHECK(result.outcome == fe::RunOutcome::MainSucceededFinalizeFailed);
  CHECK(result.status.message().find("required artifact 'report'") != std::string::npos);
  CHECK(fe_test::run_artifacts(*f.engine, result.run_id).size() == 3);
  check_no_finalize_files(f.dir);
}

TEST_CASE("finalize: a cancel during the freeze aborts it") {
  Fixture f;
  f.script->block_prepare = "poses";
  SUBCASE("the participant polls PhaseContext::cancelled()") {}
  SUBCASE("the participant waits for on_cancel()") {
    f.script->wait_on_cancel = true;
  }
  const fe::RunPlan plan =
      fe_test::build_plan(fe_test::freeze_plan(f.registry, fe::RunMode::FiniteBatch));
  fe::Result<std::unique_ptr<fe::Run>> run = f.engine->start_run(plan, {});
  REQUIRE(run.ok());
  f.script->blocked.wait();
  (*run)->cancel();
  fe::Result<fe::PlanRunResult> result = (*run)->wait();
  REQUIRE(result.ok());
  CHECK(result->outcome == fe::RunOutcome::Canceled);
  CHECK(fe_test::state_of(*result, fe::PhaseKind::Main) == fe::PhaseState::Canceled);
  CHECK(result->status.code() == fe::StatusCode::Cancelled);
  CHECK(fe_test::state_of(*result, fe::PhaseKind::Finalize) == fe::PhaseState::Skipped);
  // keyframes and poses were Ready; map never prepared.
  CHECK(f.script->aborts.load() == 2);
  CHECK_FALSE(f.called("map:prepare_freeze"));
  CHECK(f.script->exports.load() == 0);
  CHECK(f.engine->artifacts().size() == 0);
  CHECK(f.store_keys().empty());
  bool aborted_by_cancel = false;
  for (const fe::RunEvent& event : result->events) {
    if (event.kind == fe::RunEventKind::FreezeAborted) {
      aborted_by_cancel = event.trigger == "cancel";
    }
  }
  CHECK(aborted_by_cancel);
}

TEST_CASE("finalize: the phase timeout reaches a participant blocked in the freeze") {
  for (const fe::RunMode mode : {fe::RunMode::FiniteBatch, fe::RunMode::SingleShot}) {
    CAPTURE(fe::run_mode_name(mode));
    Fixture f;
    f.script->block_prepare = "poses";
    f.script->wait_on_cancel = true;  // only on_cancel() releases it
    const fe::RunPlan plan =
        fe_test::build_plan(fe_test::freeze_plan(f.registry, mode, {}, 500 * fe_test::kMs));
    const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, plan);
    CHECK(result.outcome == fe::RunOutcome::MainFailed);
    CHECK(result.status.code() == fe::StatusCode::DeadlineExceeded);
    CHECK(f.script->aborts.load() == 2);
    CHECK(f.script->exports.load() == 0);
    CHECK(f.engine->artifacts().size() == 0);
    CHECK(f.store_keys().empty());
  }
}

TEST_CASE("finalize: the State Snapshot restores the participants' state") {
  Fixture f;
  const fe::RunPlan plan =
      fe_test::build_plan(fe_test::freeze_plan(f.registry, fe::RunMode::FiniteBatch));
  const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, plan);
  REQUIRE(result.outcome == fe::RunOutcome::Succeeded);
  fe::InstanceOptions options;
  options.state_store = f.store;
  options.restore_from = result.phase(fe::PhaseKind::Main)->freeze->snapshot_location;
  fe::Result<std::unique_ptr<fe::GraphInstance>> restored =
      f.engine->instantiate(fe_test::main_graph(f.registry), options);
  INFO(restored.status().to_string());
  REQUIRE(restored.ok());
  const std::string sum = std::to_string(f.script->frames * (f.script->frames - 1) / 2);
  for (const std::string& id : participant_ids()) {
    CHECK(f.called(id + ":restored=" + sum));
  }
}

TEST_CASE("finalize: Cleanup's failure does not mask a freeze abort") {
  Fixture f;
  f.script->fail_prepare = "keyframes";
  fe_test::add_step_type(f.registry, "t.cleanup", [](fe::ProcessContext& /*ctx*/) {
    return fe::Status(fe::StatusCode::Internal, "cleanup broke");
  });
  const fe::RunPlan plan =
      fe_test::build_plan(fe_test::freeze_plan(f.registry, fe::RunMode::FiniteBatch, "t.cleanup"));
  const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, plan);
  CHECK(result.outcome == fe::RunOutcome::MainFailed);
  CHECK(result.status.code() == fe::StatusCode::Unavailable);
  CHECK(result.status.message().find("Finalize freeze aborted") != std::string::npos);
  CHECK(fe_test::state_of(result, fe::PhaseKind::Cleanup) == fe::PhaseState::Failed);
  CHECK(result.cleanup_status.code() == fe::StatusCode::Internal);
  CHECK(f.engine->artifacts().size() == 0);
}

TEST_CASE("finalize: a freeze committed by a failing Main commit is removed again") {
  // Main declares a required value nobody sets: its commit fails after the freeze, so the
  // attempt rolls back and the State Snapshot and the exports disappear.
  Fixture f;
  fe::NodeRegistry& registry = f.registry;
  fe::PhaseOptions main;
  main.mode = fe::RunMode::FiniteBatch;
  main.freeze = true;
  fe::ValueDecl missing;
  missing.key = "quality";
  main.values.push_back(missing);
  for (const std::string& id : participant_ids()) {
    main.artifacts.push_back(fe_test::memory_decl(id));
  }
  fe::RunPlanBuilder builder("scan-plan");
  builder.set_phase(fe::PhaseKind::Main, fe_test::main_graph(registry), main);
  const fe::RunPlan plan = fe_test::build_plan(builder);
  const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, plan);
  CHECK(result.outcome == fe::RunOutcome::MainFailed);
  CHECK(result.status.message().find("required value 'quality'") != std::string::npos);
  CHECK(f.script->exports.load() == 3);
  CHECK(f.engine->artifacts().size() == 0);
  CHECK(f.store_keys().empty());
  CHECK(fe_test::count_events(result.events, fe::RunEventKind::FreezeCommitted,
                              fe::PhaseKind::Main) == 0);
  CHECK(fe_test::count_events(result.events, fe::RunEventKind::FreezeAborted,
                              fe::PhaseKind::Main) == 1);
}

TEST_CASE("finalize: a participant's own Cancelled status is a failure, not a cancel") {
  // Main may retry it: the Run was neither canceled nor stopped past its timeout.
  Fixture f;
  f.script->fail_prepare = "poses";
  f.script->fail_code = fe::StatusCode::Cancelled;
  const fe::RunPlan plan =
      fe_test::build_plan(fe_test::freeze_plan(f.registry, fe::RunMode::FiniteBatch));
  const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, plan);
  CHECK(result.outcome == fe::RunOutcome::MainFailed);
  CHECK(fe_test::state_of(result, fe::PhaseKind::Main) == fe::PhaseState::Failed);
  CHECK(result.phase(fe::PhaseKind::Main)->graph_state == fe::RunState::Failed);
}

TEST_CASE("finalize: freeze applies to the Main phase only") {
  fe::NodeRegistry registry;
  fe_test::add_step_type(registry, "t.step", nullptr);
  fe::PhaseOptions options;
  options.freeze = true;
  fe::RunPlanBuilder builder("bad");
  builder.set_phase(fe::PhaseKind::Finalize, fe_test::step_graph(registry, "g", "t.step"), options);
  const fe::Result<fe::RunPlan> plan = builder.build();
  CHECK(plan.status().code() == fe::StatusCode::InvalidArgument);
  CHECK(plan.status().message().find("freeze applies to the Main phase only") != std::string::npos);
}

TEST_CASE("finalize: a graph instance outside a Run never freezes") {
  Fixture f;
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
      f.engine->instantiate(fe_test::main_graph(f.registry));
  REQUIRE(instance.ok());
  fe::RunOptions options;
  options.mode = fe::RunMode::FiniteBatch;
  REQUIRE((*instance)->run_finite_batch(options).ok());
  CHECK_FALSE(f.called("keyframes:prepare_freeze"));
}
