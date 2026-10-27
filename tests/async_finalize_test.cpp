// Asynchronous Finalize (FR-RUN-007, flowengine/run_plan.h "Asynchronous Finalize"): once Main
// froze its snapshot and committed, its nodes are stopped and destroyed (devices, Thread
// Service threads) and its Main-only domains parked before Finalize is instantiated, so the
// acquisition resources are free while Finalize runs in the background on the frozen data.
#include <algorithm>
#include <atomic>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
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

// An exclusive acquisition device, its acquisition thread, and what Finalize saw.
struct Bench {
  std::atomic<int> open{0};
  std::atomic<int> opened{0};
  std::atomic<bool> thread_running{false};
  fe_test::Gate entered;  // the Finalize node runs
  fe_test::Gate release;  // lets it return
  std::mutex mutex;
  std::vector<std::string> fused;
  std::vector<std::string> snapshots;
};

// "t.device": a source on the capture domain that opens the exclusive device in prepare()
// (failing while another node holds it), runs an acquisition thread from the Thread Service,
// emits the script's frames and closes the device when destroyed.
class DeviceSource final : public fe::Node {
 public:
  DeviceSource(std::shared_ptr<FreezeScript> script, std::shared_ptr<Bench> bench)
      : script_(std::move(script)), bench_(std::move(bench)) {}
  DeviceSource(const DeviceSource&) = delete;
  DeviceSource& operator=(const DeviceSource&) = delete;
  DeviceSource(DeviceSource&&) = delete;
  DeviceSource& operator=(DeviceSource&&) = delete;
  ~DeviceSource() override {
    if (owns_) {
      script_->record("device:closed");
      bench_->open.fetch_sub(1);
    }
  }

  fe::Status prepare(fe::LifecycleContext& ctx) override {
    int expected = 0;
    if (!bench_->open.compare_exchange_strong(expected, 1)) {
      return {fe::StatusCode::Unavailable, "the device is held by another node"};
    }
    owns_ = true;
    bench_->opened.fetch_add(1);
    fe::NodeThreadOptions options;
    options.name = "acquire";
    const std::shared_ptr<Bench> bench = bench_;
    return ctx.start_thread(std::move(options), [bench](fe::ThreadContext& thread) {
      bench->thread_running = true;
      while (!thread.wait_for_stop(-1)) {
      }
      bench->thread_running = false;
    });
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    if (next_ >= script_->frames) {
      ctx.source_done();
      return {};
    }
    FE_RETURN_IF_ERROR(ctx.emit(0, fe_test::seq_packet(next_)));
    ++next_;
    return {};
  }

 private:
  std::shared_ptr<FreezeScript> script_;
  std::shared_ptr<Bench> bench_;
  std::uint64_t next_ = 0;
  bool owns_ = false;
};

// "t.post": Finalize node on the post domain; reads the frozen "keyframes" export and its
// State Snapshot, then waits for the test.
class PostNode final : public fe::Node {
 public:
  PostNode(std::shared_ptr<FreezeScript> script, std::shared_ptr<Bench> bench,
           std::shared_ptr<fe::StateStore> store)
      : script_(std::move(script)), bench_(std::move(bench)), store_(std::move(store)) {}

  fe::Status process(fe::ProcessContext& ctx) override {
    ctx.source_done();
    script_->record("post:entered");
    const fe::Artifact artifact = ctx.phase().input_artifact("keyframes");
    if (!artifact.valid() || !artifact.info().freeze.has_value()) {
      return fe::not_found_error("no frozen keyframes artifact bound");
    }
    const std::string location = artifact.info().freeze->snapshot_location;
    fe::Result<fe::CheckpointInfo> snapshot = fe::read_checkpoint(*store_, location);
    if (!snapshot.ok()) {
      return snapshot.status();
    }
    {
      const std::scoped_lock lock(bench_->mutex);
      bench_->fused.push_back(fe_test::view_text(artifact.data()));
      bench_->snapshots.push_back(location);
    }
    bench_->entered.open();
    bench_->release.wait();
    return {};
  }

 private:
  std::shared_ptr<FreezeScript> script_;
  std::shared_ptr<Bench> bench_;
  std::shared_ptr<fe::StateStore> store_;
};

fe::ExecutionDomainOptions phased(std::string name, std::vector<PhaseKind> phases) {
  // Two workers: two Runs' Finalize nodes block at once.
  fe::ExecutionDomainOptions options = fe_test::domain(std::move(name), 2);
  options.active_phases = std::move(phases);
  return options;
}

fe::DomainMetrics domain_metrics(const fe::Engine& engine, const std::string& name) {
  for (const fe::DomainMetrics& m : engine.domain_metrics()) {
    if (m.name == name) {
      return m;
    }
  }
  FAIL("no domain " << name);
  return {};
}

struct Fixture {
  Fixture()
      : script(std::make_shared<FreezeScript>(fe_test::make_pool(256, 64))),
        bench(std::make_shared<Bench>()),
        store(fe::make_memory_state_store()) {
    fe_test::register_freeze_types(registry, script, false);
    REQUIRE(registry
                .register_node(fe_test::describe("t.device", {}, {"out"}),
                               [this] { return std::make_unique<DeviceSource>(script, bench); })
                .ok());
    REQUIRE(registry
                .register_node(fe_test::describe("t.post", {}, {}),
                               [this] { return std::make_unique<PostNode>(script, bench, store); })
                .ok());
    fe::EngineOptions options = fe_test::artifact_engine(dir);
    options.state_store = store;
    options.domains = {phased("capture", {PhaseKind::Main}), phased("post", {PhaseKind::Finalize})};
    engine = fe_test::make_engine(std::move(options));
  }

  // Main: device -> keyframes (Checkpointable), both on "capture", frozen and exported;
  // Finalize: post on "post", bound to the export.
  fe::RunPlan plan() const {
    fe::GraphBuilder main("capture", registry);
    main.add_node("device", "t.device", fe_test::on_domain("capture"))
        .add_node("keyframes", "t.frozen.checkpointable", fe_test::on_domain("capture"))
        .connect({"device", "out"}, {"keyframes", "in"});
    fe::PhaseOptions main_options;
    main_options.mode = fe::RunMode::FiniteBatch;
    main_options.freeze = true;
    main_options.artifacts.push_back(fe_test::memory_decl("keyframes"));
    fe::RunPlanBuilder builder("async-finalize");
    builder.set_phase(PhaseKind::Main, fe_test::build(main), main_options)
        .set_phase(PhaseKind::Finalize,
                   fe_test::step_graph(registry, "post", "t.post", fe_test::on_domain("post")))
        .add_binding(fe::PhaseBinding::artifact(PhaseKind::Main, "keyframes", PhaseKind::Finalize,
                                                "keyframes", fe_test::memory_decl("keyframes")));
    return fe_test::build_plan(builder);
  }

  std::size_t index_of(const std::string& call) {
    const std::vector<std::string> log = script->log();
    const auto it = std::find(log.begin(), log.end(), call);
    REQUIRE_MESSAGE(it != log.end(), call);
    return static_cast<std::size_t>(it - log.begin());
  }

  fe_test::ScratchDir dir;
  fe::NodeRegistry registry;
  std::shared_ptr<FreezeScript> script;
  std::shared_ptr<Bench> bench;
  std::shared_ptr<fe::StateStore> store;
  std::unique_ptr<fe::Engine> engine;
};

}  // namespace

TEST_CASE("async finalize: Main's resources are released before Finalize ends") {
  Fixture f;
  const fe::RunPlan plan = f.plan();
  auto first = f.engine->start_run(plan, {});
  REQUIRE(first.ok());
  f.bench->entered.wait();  // Finalize runs and is held by the test

  // Main committed, and its device, acquisition thread and domain are released while
  // Finalize is still running.
  CHECK((*first)->phase_state(PhaseKind::Main) == fe::PhaseState::Succeeded);
  CHECK((*first)->phase_state(PhaseKind::Finalize) == fe::PhaseState::Running);
  CHECK(f.bench->open.load() == 0);
  CHECK_FALSE(f.bench->thread_running.load());
  CHECK_FALSE(domain_metrics(*f.engine, "capture").active);
  CHECK(domain_metrics(*f.engine, "post").active);
  // Order: the freeze wrote the snapshot, then Main's nodes stopped and the device closed,
  // then Finalize started.
  CHECK(f.index_of("keyframes:snapshot") < f.index_of("keyframes:stop"));
  CHECK(f.index_of("keyframes:export_artifact") < f.index_of("device:closed"));
  CHECK(f.index_of("device:closed") < f.index_of("post:entered"));

  // Finalize sees the frozen state: the export and the State Snapshot of the freeze.
  const std::uint64_t frames = f.script->frames;
  const std::string frozen =
      "keyframes=" + std::to_string(frames) + "/" + std::to_string(frames * (frames - 1) / 2);
  {
    const std::scoped_lock lock(f.bench->mutex);
    REQUIRE(f.bench->fused.size() == 1);
    CHECK(f.bench->fused[0] == frozen);
    REQUIRE(f.bench->snapshots.size() == 1);
  }

  // The device is free: another Run's Main acquires it while the first Finalize still runs.
  f.bench->entered.reset();
  auto second = f.engine->start_run(plan, {});
  REQUIRE(second.ok());
  f.bench->entered.wait();
  CHECK(f.bench->opened.load() == 2);
  CHECK((*second)->phase_state(PhaseKind::Main) == fe::PhaseState::Succeeded);
  CHECK((*first)->phase_state(PhaseKind::Finalize) == fe::PhaseState::Running);

  f.bench->release.open();
  for (const auto* run : {&*first, &*second}) {
    const auto result = (*run)->wait();
    REQUIRE(result.ok());
    INFO(result->status.to_string());
    CHECK(result->outcome == fe::RunOutcome::Succeeded);
    const fe::PhaseResult* main = result->phase(PhaseKind::Main);
    REQUIRE(main->freeze.has_value());
    CHECK(main->ended_ns <= result->phase(PhaseKind::Finalize)->started_ns);
    // The snapshot Finalize read is the one Main froze.
    const std::scoped_lock lock(f.bench->mutex);
    CHECK(std::find(f.bench->snapshots.begin(), f.bench->snapshots.end(),
                    main->freeze->snapshot_location) != f.bench->snapshots.end());
  }
  CHECK_FALSE(domain_metrics(*f.engine, "post").active);
}
