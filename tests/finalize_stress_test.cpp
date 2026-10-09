// Stress test of the Finalize freeze (docs/plan-milestone-b.md B1): ExternalAsync stateful
// participants completing on another thread, stop_phase() and cancel racing the drain, the
// freeze and Finalize. Whatever wins, a Run exports all of its participants' artifacts at
// one consistent freeze point or none, and Finalize's result is visible only on success.
// Runs under TSan in CI (iterations are reduced there).
#include <chrono>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/engine.h"
#include "flowengine/node_registry.h"
#include "flowengine/run_plan.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "finalize_support.h"
#include "run_support.h"
#include "test_support.h"

TEST_CASE("stress: async participants, stop and cancel racing the Finalize freeze") {
  const int iterations = fe_test::kSanitized ? 30 : 150;
  fe_test::Completer completer;
  auto script = std::make_shared<fe_test::FreezeScript>(fe_test::make_pool(256, 256));
  script->frames = 0;  // until stopped
  script->completer = &completer;
  fe::NodeRegistry registry;
  fe_test::register_freeze_types(registry, script, /*async=*/true);
  fe_test::ScratchDir dir;
  fe::EngineOptions options = fe_test::artifact_engine(dir);
  const std::shared_ptr<fe::StateStore> store = fe::make_memory_state_store();
  options.state_store = store;
  const std::unique_ptr<fe::Engine> engine = fe_test::make_engine(std::move(options));
  const fe::RunPlan plan =
      fe_test::build_plan(fe_test::freeze_plan(registry, fe::RunMode::ContinuousStream));

  std::mt19937 random(20261009);
  int succeeded = 0;
  int canceled = 0;
  for (int i = 0; i < iterations; ++i) {
    CAPTURE(i);
    const int scenario = static_cast<int>(random() % 4);
    const auto delay = std::chrono::microseconds(random() % 3000);
    script->block_prepare = scenario == 3 ? "map" : "";
    script->blocked.reset();
    fe::Result<std::unique_ptr<fe::Run>> run = engine->start_run(plan, {});
    REQUIRE(run.ok());
    std::this_thread::sleep_for(delay);
    switch (scenario) {
      case 0:  // graceful end, then the freeze and Finalize run undisturbed
        // Refused until Main is entered; the stream never ends otherwise.
        while (!(*run)->stop_phase().ok()) {
          std::this_thread::yield();
        }
        break;
      case 1:  // cancel while the stream runs
        (*run)->cancel();
        break;
      case 2:  // cancel racing the drain, the freeze or Finalize
        (void)(*run)->stop_phase();
        std::this_thread::sleep_for(delay);
        (*run)->cancel();
        break;
      default:  // cancel inside the freeze
        if ((*run)->stop_phase().ok()) {
          script->blocked.wait();
        }
        (*run)->cancel();
        break;
    }
    fe::Result<fe::PlanRunResult> result = (*run)->wait();
    REQUIRE(result.ok());
    INFO(result->status.to_string());
    const std::vector<fe::ArtifactInfo> committed = fe_test::run_artifacts(*engine, result->run_id);
    std::vector<fe::ArtifactInfo> exports;
    bool model = false;
    for (const fe::ArtifactInfo& info : committed) {
      if (info.phase == fe::PhaseKind::Main) {
        exports.push_back(info);
      } else {
        model = info.name == "model";
      }
    }
    // All or nothing, at one point that every participant agrees on.
    CHECK((exports.empty() || exports.size() == 3));
    const fe::PhaseResult* main = result->phase(fe::PhaseKind::Main);
    CHECK(main->freeze.has_value() == !exports.empty());
    if (!exports.empty()) {
      const fe::FreezePoint& point = *main->freeze;
      REQUIRE(point.sources.size() == 1);
      for (const fe::ArtifactInfo& info : exports) {
        REQUIRE(info.freeze.has_value());
        CHECK(fe_test::same_point(*info.freeze, point));
        // Every participant consumed exactly the frames before the barrier.
        const fe::Result<fe::Artifact> artifact = engine->artifacts().find(info.id);
        REQUIRE(artifact.ok());
        const std::string text = fe_test::view_text(artifact->data());
        CHECK(text.find("=" + std::to_string(point.sources[0].position.range_end) + "/") !=
              std::string::npos);
      }
      CHECK(fe::read_checkpoint(*store, point.snapshot_location).ok());
    } else {
      // No State Snapshot of this Run survives either.
      fe::Result<std::vector<std::string>> keys = store->list("default");
      REQUIRE(keys.ok());
      const std::string run_key = "/run-" + std::to_string(result->run_id) + "/";
      for (const std::string& key : *keys) {
        CHECK(key.find(run_key) == std::string::npos);
      }
    }
    CHECK(model == (result->outcome == fe::RunOutcome::Succeeded));
    if (result->outcome == fe::RunOutcome::Succeeded) {
      ++succeeded;
    } else {
      CHECK(result->outcome == fe::RunOutcome::Canceled);
      ++canceled;
    }
    for (const fe::ArtifactInfo& info : committed) {
      (void)engine->artifacts().remove(info.id);  // keep the catalog small
    }
  }
  MESSAGE("succeeded " << succeeded << ", canceled " << canceled);
  CHECK(succeeded > 0);
  CHECK(canceled > 0);
}
