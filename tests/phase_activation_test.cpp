// Phase activation of execution domains (FR-EXEC-004): a domain declares the Run phases it is
// active in; it is parked (no activations, enqueueing refused) while no Run is in one of them,
// and a Restrict domain with use_released_cpus is bound to the CPUs parked domains release.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <numeric>
#include <optional>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "run_support.h"

namespace {

using fe::PhaseKind;

fe::DomainMetrics domain_metrics(const fe::Engine& engine, const std::string& name) {
  for (const fe::DomainMetrics& m : engine.domain_metrics()) {
    if (m.name == name) {
      return m;
    }
  }
  FAIL("no domain " << name);
  return {};
}

fe::ExecutionDomainOptions phased(std::string name, std::vector<PhaseKind> phases,
                                  std::uint32_t workers = 1) {
  fe::ExecutionDomainOptions options = fe_test::domain(std::move(name), workers);
  options.active_phases = std::move(phases);
  return options;
}

// What each phase's step node saw of the domains when it ran.
struct Sighting {
  bool prep_active = false;
  bool main_active = false;
  bool post_active = false;
  std::uint64_t prep_activations = 0;
  std::uint64_t main_activations = 0;
  std::uint64_t post_activations = 0;
};

const fe::DomainPhasePlacement& phase_entry(const fe::DomainMetrics& m, PhaseKind phase) {
  REQUIRE(m.phases.size() == fe::kPhaseCount);
  const fe::DomainPhasePlacement& entry = m.phases[static_cast<std::size_t>(phase)];
  REQUIRE(entry.phase == phase);
  return entry;
}

}  // namespace

TEST_CASE("phase activation: a domain without active phases behaves as before") {
  fe::EngineOptions options;
  options.domains = {fe_test::domain("io", 2)};
  const auto engine = fe_test::make_engine(std::move(options));
  for (const std::string name : {"io", "default"}) {
    CAPTURE(name);
    const fe::DomainMetrics m = domain_metrics(*engine, name);
    CHECK(m.active);
    CHECK(m.active_phases.empty());
    CHECK(m.deactivations == 0);
    CHECK_FALSE(m.use_released_cpus);
    CHECK(m.borrowed_cpus.empty());
    for (std::size_t p = 0; p < fe::kPhaseCount; ++p) {
      CHECK(phase_entry(m, static_cast<PhaseKind>(p)).active);
    }
  }
  // Outside a Run and in every phase of one.
  fe::NodeRegistry registry;
  std::atomic<int> ran{0};
  fe_test::add_step_type(registry, "t.step", [&ran](fe::ProcessContext&) {
    ++ran;
    return fe::Status();
  });
  auto instance =
      engine->instantiate(fe_test::step_graph(registry, "g", "t.step", fe_test::on_domain("io")));
  REQUIRE(instance.ok());
  REQUIRE((*instance)->run_single_shot({}).ok());
  fe::RunPlanBuilder builder("all");
  for (const PhaseKind phase : {PhaseKind::Prepare, PhaseKind::Main, PhaseKind::Finalize}) {
    builder.set_phase(phase,
                      fe_test::step_graph(registry, "g", "t.step", fe_test::on_domain("io")));
  }
  const fe::PlanRunResult result = fe_test::run_to_end(*engine, fe_test::build_plan(builder));
  CHECK(result.outcome == fe::RunOutcome::Succeeded);
  CHECK(ran.load() == 4);
  CHECK(domain_metrics(*engine, "io").active);
  CHECK(domain_metrics(*engine, "io").deactivations == 0);
}

TEST_CASE("phase activation: options are validated") {
  SUBCASE("a phase listed twice") {
    const fe::Status status = fe::validate_execution_domain(
        phased("post", {PhaseKind::Finalize, PhaseKind::Main, PhaseKind::Finalize}));
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
    CHECK(status.message().find("twice") != std::string::npos);
  }
  SUBCASE("the default domain cannot have phases") {
    const fe::Status status = fe::validate_execution_domain(phased("default", {PhaseKind::Main}));
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
    fe::EngineOptions options;
    options.domains = {phased("default", {PhaseKind::Main})};
    CHECK(fe::Engine::create(std::move(options)).status().code() ==
          fe::StatusCode::InvalidArgument);
  }
  SUBCASE("use_released_cpus needs Restrict") {
    fe::ExecutionDomainOptions options = fe_test::domain("work", 1);
    options.use_released_cpus = true;
    CHECK(fe::validate_execution_domain(options).code() == fe::StatusCode::InvalidArgument);
    options.placement = fe::PlacementMode::Prefer;
    CHECK(fe::validate_execution_domain(options).code() == fe::StatusCode::InvalidArgument);
    options.placement = fe::PlacementMode::Restrict;
    CHECK(fe::validate_execution_domain(options).ok());
  }
  SUBCASE("check_domain_phase") {
    const fe::ExecutionDomainOptions post =
        phased("post", {PhaseKind::Finalize, PhaseKind::Cleanup});
    CHECK(fe::check_domain_phase(post, PhaseKind::Finalize).ok());
    CHECK(fe::check_domain_phase(post, PhaseKind::Cleanup).ok());
    const fe::Status main = fe::check_domain_phase(post, PhaseKind::Main);
    CHECK(main.code() == fe::StatusCode::FailedPrecondition);
    CHECK(main.message() ==
          "execution domain 'post' is active only in Run phase(s) Finalize, Cleanup, not in "
          "phase Main");
    const fe::Status outside = fe::check_domain_phase(post, std::nullopt);
    CHECK(outside.code() == fe::StatusCode::FailedPrecondition);
    CHECK(outside.message().find("outside a Run") != std::string::npos);
    CHECK(fe::check_domain_phase(fe_test::domain("io", 1), std::nullopt).ok());
  }
  SUBCASE("update_domain cannot change them") {
    fe::EngineOptions options;
    options.domains = {phased("post", {PhaseKind::Finalize})};
    const auto engine = fe_test::make_engine(std::move(options));
    fe::ExecutionDomainOptions update = fe_test::domain("post", 2);
    CHECK(engine->update_domain(update).status().code() == fe::StatusCode::InvalidArgument);
    update.active_phases = {PhaseKind::Finalize};
    update.use_released_cpus = false;
    const auto report = engine->update_domain(update);
    INFO(report.status().to_string());
    REQUIRE(report.ok());
    CHECK(report->after.workers == 2);
    CHECK_FALSE(report->after.active);  // still parked: no Run is in Finalize
  }
}

TEST_CASE("phase activation: a domain with phases is parked outside its phases") {
  fe::EngineOptions options;
  options.domains = {phased("prep", {PhaseKind::Prepare}), phased("main", {PhaseKind::Main}, 2),
                     phased("post", {PhaseKind::Finalize})};
  const auto engine = fe_test::make_engine(std::move(options));
  for (const std::string name : {"prep", "main", "post"}) {
    CAPTURE(name);
    const fe::DomainMetrics m = domain_metrics(*engine, name);
    CHECK_FALSE(m.active);  // starts parked: no Run
    CHECK(m.deactivations == 0);
  }
  CHECK(domain_metrics(*engine, "default").active);
  const fe::DomainMetrics main = domain_metrics(*engine, "main");
  CHECK(main.active_phases == std::vector<PhaseKind>{PhaseKind::Main});
  CHECK_FALSE(phase_entry(main, PhaseKind::Prepare).active);
  CHECK(phase_entry(main, PhaseKind::Main).active);
  CHECK_FALSE(phase_entry(main, PhaseKind::Finalize).active);
  CHECK_FALSE(phase_entry(main, PhaseKind::Cleanup).active);

  fe::NodeRegistry registry;
  std::mutex mutex;
  std::vector<std::pair<std::string, Sighting>> sightings;
  const auto look = [&](const std::string& who) {
    return [&, who](fe::ProcessContext&) {
      Sighting s;
      const fe::DomainMetrics prep = domain_metrics(*engine, "prep");
      const fe::DomainMetrics main_now = domain_metrics(*engine, "main");
      const fe::DomainMetrics post = domain_metrics(*engine, "post");
      s.prep_active = prep.active;
      s.main_active = main_now.active;
      s.post_active = post.active;
      s.prep_activations = prep.activations;
      s.main_activations = main_now.activations;
      s.post_activations = post.activations;
      const std::scoped_lock lock(mutex);
      sightings.emplace_back(who, s);
      return fe::Status();
    };
  };
  fe_test::add_step_type(registry, "t.prep", look("prep"));
  fe_test::add_step_type(registry, "t.main", look("main"));
  fe_test::add_step_type(registry, "t.post", look("post"));

  SUBCASE("each phase runs with its own domains active, the others parked") {
    fe::RunPlanBuilder builder("phases");
    builder
        .set_phase(PhaseKind::Prepare,
                   fe_test::step_graph(registry, "p", "t.prep", fe_test::on_domain("prep")))
        .set_phase(PhaseKind::Main,
                   fe_test::step_graph(registry, "m", "t.main", fe_test::on_domain("main")))
        .set_phase(PhaseKind::Finalize,
                   fe_test::step_graph(registry, "f", "t.post", fe_test::on_domain("post")));
    const fe::PlanRunResult result = fe_test::run_to_end(*engine, fe_test::build_plan(builder));
    INFO(result.status.to_string());
    REQUIRE(result.outcome == fe::RunOutcome::Succeeded);
    REQUIRE(sightings.size() == 3);
    const Sighting& in_prepare = sightings[0].second;
    const Sighting& in_main = sightings[1].second;
    const Sighting& in_finalize = sightings[2].second;
    CHECK(sightings[0].first == "prep");
    CHECK(in_prepare.prep_active);
    CHECK_FALSE(in_prepare.main_active);
    CHECK_FALSE(in_prepare.post_active);
    // Main: only "main" is active; "prep" and "post" get no activation.
    CHECK(sightings[1].first == "main");
    CHECK_FALSE(in_main.prep_active);
    CHECK(in_main.main_active);
    CHECK_FALSE(in_main.post_active);
    CHECK(in_prepare.main_activations == 0);
    CHECK(in_prepare.post_activations == 0);
    CHECK(in_main.prep_activations == domain_metrics(*engine, "prep").activations);
    CHECK(in_main.post_activations == 0);
    CHECK(sightings[2].first == "post");
    CHECK_FALSE(in_finalize.prep_active);
    CHECK_FALSE(in_finalize.main_active);
    CHECK(in_finalize.post_active);
    // No activation reached a domain after its phase (a step node's process and flush).
    CHECK(in_finalize.prep_activations == domain_metrics(*engine, "prep").activations);
    CHECK(in_finalize.main_activations == domain_metrics(*engine, "main").activations);
    // After the Run: every domain with phases is parked again, each once per phase left.
    for (const std::string name : {"prep", "main", "post"}) {
      CAPTURE(name);
      const fe::DomainMetrics m = domain_metrics(*engine, name);
      CHECK_FALSE(m.active);
      CHECK(m.deactivations == 1);
      CHECK(m.activations >= 1);
    }
  }

  SUBCASE("a node on a domain inactive in its phase fails the phase") {
    fe::RunPlanBuilder builder("misplaced");
    builder.set_phase(PhaseKind::Main,
                      fe_test::step_graph(registry, "m", "t.main", fe_test::on_domain("post")));
    const fe::PlanRunResult result = fe_test::run_to_end(*engine, fe_test::build_plan(builder));
    CHECK(result.outcome == fe::RunOutcome::MainFailed);
    CHECK(result.status.code() == fe::StatusCode::FailedPrecondition);
    CHECK(result.status.message().find("active only in Run phase(s) Finalize, not in phase Main") !=
          std::string::npos);
    CHECK(sightings.empty());
    CHECK(domain_metrics(*engine, "post").activations == 0);
  }

  SUBCASE("a graph instance outside a Run cannot use it") {
    auto instance = engine->instantiate(
        fe_test::step_graph(registry, "m", "t.main", fe_test::on_domain("main")));
    CHECK(instance.status().code() == fe::StatusCode::FailedPrecondition);
    CHECK(instance.status().message().find("outside a Run") != std::string::npos);
  }
}

TEST_CASE("phase activation: concurrent Runs activate the union of their phases under load") {
  constexpr std::uint64_t kPackets = 64;
  const int runs = fe_test::kSanitized ? 6 : 16;
  fe::EngineOptions options;
  options.default_domain_workers = 2;
  options.domains = {phased("main", {PhaseKind::Main}, 2), phased("post", {PhaseKind::Finalize}, 2),
                     phased("both", {PhaseKind::Main, PhaseKind::Finalize}, 2)};
  const auto engine = fe_test::make_engine(std::move(options));

  fe::NodeRegistry registry;
  fe_test::NodeHooks forward;
  forward.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
  fe_test::add_type(registry, fe_test::describe("t.fwd", {"in"}, {"out"}), forward);
  // in -> a (domain_a) -> b (both) -> out.
  const auto chain = [&registry](const std::string& name, const std::string& domain_a) {
    fe::GraphBuilder builder(name, registry);
    builder.add_node("a", "t.fwd", fe_test::on_domain(domain_a))
        .add_node("b", "t.fwd", fe_test::on_domain("both"))
        .connect({"a", "out"}, {"b", "in"})
        .add_input("in", {"a", "in"})
        .add_output("out", {"b", "out"});
    return fe_test::build(builder);
  };
  fe::PhaseOptions batch;
  batch.mode = fe::RunMode::FiniteBatch;
  fe::RunPlanBuilder builder("load");
  builder.set_phase(PhaseKind::Main, chain("m", "main"), batch)
      .set_phase(PhaseKind::Finalize, chain("f", "post"), batch)
      .add_binding(fe::PhaseBinding::packets(PhaseKind::Main, "out", PhaseKind::Finalize, "in"));
  const fe::RunPlan plan = fe_test::build_plan(builder);

  std::vector<std::unique_ptr<fe::Run>> started;
  for (int i = 0; i < runs; ++i) {
    fe::RunRequest request;
    request.inputs[PhaseKind::Main]["in"] = fe_test::seq_packets(kPackets);
    auto run = engine->start_run(plan, std::move(request));
    REQUIRE(run.ok());
    started.push_back(std::move(run).value());
    if (i % 3 == 2) {
      // Let some Runs finish while others start: phases change while activations flow.
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
  }
  for (const auto& run : started) {
    const auto result = run->wait();
    REQUIRE(result.ok());
    INFO(result->status.to_string());
    REQUIRE(result->outcome == fe::RunOutcome::Succeeded);
    for (const PhaseKind phase : {PhaseKind::Main, PhaseKind::Finalize}) {
      const fe::PhaseResult* p = result->phase(phase);
      REQUIRE(p != nullptr);
      const auto out = p->outputs.find("out");
      REQUIRE(out != p->outputs.end());
      std::vector<std::uint64_t> seen = fe_test::sequences(out->second);
      std::sort(seen.begin(), seen.end());
      std::vector<std::uint64_t> expected(kPackets);
      std::iota(expected.begin(), expected.end(), 0);
      CHECK(seen == expected);  // every packet exactly once
    }
  }
  started.clear();
  // Every packet went through each domain exactly once per Run.
  const auto total = static_cast<std::uint64_t>(runs) * kPackets;
  CHECK(domain_metrics(*engine, "main").activations >= total);
  CHECK(domain_metrics(*engine, "post").activations >= total);
  CHECK(domain_metrics(*engine, "both").activations >= 2 * total);
  for (const std::string name : {"main", "post", "both"}) {
    CAPTURE(name);
    const fe::DomainMetrics m = domain_metrics(*engine, name);
    CHECK_FALSE(m.active);
    CHECK(m.deactivations >= 1);
    CHECK(m.queued == 0);
    CHECK(m.running == 0);
  }
}

TEST_CASE("phase activation: released CPUs are reassigned to a Restrict domain that uses them") {
  std::vector<std::uint32_t> allowed;
  for (const fe::LogicalCpu& cpu : fe::cpu_topology().cpus) {
    if (cpu.allowed()) {
      allowed.push_back(cpu.id);
    }
  }
  if (allowed.size() < 2) {
    MESSAGE("needs two allowed CPUs; skipped");
    return;
  }
  const std::uint32_t acq_cpu = allowed[0];
  const std::uint32_t work_cpu = allowed[1];
  fe::ExecutionDomainOptions acq = phased("acq", {PhaseKind::Main});
  acq.placement = fe::PlacementMode::Restrict;
  acq.cpus.logical_cpus = {acq_cpu};
  acq.on_placement_failure = fe::CpuFailurePolicy::DegradeToPrefer;  // macOS/iOS cannot bind
  fe::ExecutionDomainOptions work = fe_test::domain("work", 2);
  work.placement = fe::PlacementMode::Restrict;
  work.cpus.logical_cpus = {work_cpu};
  work.on_placement_failure = fe::CpuFailurePolicy::DegradeToPrefer;
  work.use_released_cpus = true;
  fe::EngineOptions options;
  options.domains = {acq, work};
  const auto engine = fe_test::make_engine(std::move(options));
  const bool binds = engine->capabilities().placement_restrict;

  const std::vector<std::uint32_t> both = {std::min(acq_cpu, work_cpu),
                                           std::max(acq_cpu, work_cpu)};
  const std::vector<std::uint32_t> own = {work_cpu};
  const fe::DomainMetrics idle = domain_metrics(*engine, "work");
  CHECK(idle.use_released_cpus);
  if (binds) {
    // No Run: "acq" is parked, its CPU is released to "work".
    CHECK(idle.borrowed_cpus == std::vector<std::uint32_t>{acq_cpu});
    CHECK(phase_entry(idle, PhaseKind::Prepare).cpus == both);
    CHECK(phase_entry(idle, PhaseKind::Main).cpus == own);
    CHECK(phase_entry(idle, PhaseKind::Finalize).cpus == both);
    CHECK(
        fe_test::eventually([&] { return domain_metrics(*engine, "work").cpu.effective == both; }));
  } else {
    // macOS/iOS: the workers are not bound, nothing is reassigned, and the metrics say so.
    CHECK(idle.borrowed_cpus.empty());
    CHECK(idle.cpu.effective_placement != fe::PlacementMode::Restrict);
    CHECK(idle.cpu.effective.empty());
    CHECK(std::any_of(idle.cpu.reasons.begin(), idle.cpu.reasons.end(), [](const std::string& r) {
      return r.find("use_released_cpus is not applied") != std::string::npos &&
             r.find("best effort") != std::string::npos;
    }));
  }

  // Main holds "acq": its CPU is claimed back while Main runs.
  fe::NodeRegistry registry;
  fe_test::Gate entered;
  fe_test::Gate release;
  fe_test::add_step_type(registry, "t.hold", [&](fe::ProcessContext&) {
    entered.open();
    release.wait();
    return fe::Status();
  });
  fe::RunPlanBuilder builder("hold");
  builder.set_phase(PhaseKind::Main,
                    fe_test::step_graph(registry, "m", "t.hold", fe_test::on_domain("acq")));
  auto run = engine->start_run(fe_test::build_plan(builder), {});
  REQUIRE(run.ok());
  entered.wait();
  const fe::DomainMetrics in_main = domain_metrics(*engine, "work");
  CHECK(domain_metrics(*engine, "acq").active);
  CHECK(in_main.borrowed_cpus.empty());
  if (binds) {
    CHECK(
        fe_test::eventually([&] { return domain_metrics(*engine, "work").cpu.effective == own; }));
    CHECK(domain_metrics(*engine, "acq").cpu.effective == std::vector<std::uint32_t>{acq_cpu});
  }
  release.open();
  const auto result = (*run)->wait();
  REQUIRE(result.ok());
  CHECK(result->outcome == fe::RunOutcome::Succeeded);
  CHECK_FALSE(domain_metrics(*engine, "acq").active);
  if (binds) {
    CHECK(domain_metrics(*engine, "work").borrowed_cpus == std::vector<std::uint32_t>{acq_cpu});
    CHECK(
        fe_test::eventually([&] { return domain_metrics(*engine, "work").cpu.effective == both; }));
    CHECK(domain_metrics(*engine, "work").cpu.affinity_failures == 0);
  }
}

TEST_CASE("phase activation: a rerun of Finalize holds Finalize's domains and only those") {
  fe::EngineOptions options;
  options.domains = {phased("main", {PhaseKind::Main}), phased("post", {PhaseKind::Finalize})};
  const auto engine = fe_test::make_engine(std::move(options));
  fe::NodeRegistry registry;
  std::mutex mutex;
  std::vector<Sighting> finalize_sightings;
  fe_test::add_step_type(registry, "t.main", [](fe::ProcessContext&) { return fe::Status(); });
  fe_test::add_step_type(registry, "t.post", [&](fe::ProcessContext&) {
    Sighting s;
    const fe::DomainMetrics main = domain_metrics(*engine, "main");
    const fe::DomainMetrics post = domain_metrics(*engine, "post");
    s.main_active = main.active;
    s.post_active = post.active;
    s.main_activations = main.activations;
    s.post_activations = post.activations;
    const std::scoped_lock lock(mutex);
    finalize_sightings.push_back(s);
    return fe::Status();
  });
  fe::RunPlanBuilder builder("rerun");
  builder
      .set_phase(PhaseKind::Main,
                 fe_test::step_graph(registry, "m", "t.main", fe_test::on_domain("main")))
      .set_phase(PhaseKind::Finalize,
                 fe_test::step_graph(registry, "f", "t.post", fe_test::on_domain("post")));
  auto source = engine->start_run(fe_test::build_plan(builder), {});
  REQUIRE(source.ok());
  const auto ended = (*source)->wait();
  REQUIRE(ended.ok());
  REQUIRE(ended->outcome == fe::RunOutcome::Succeeded);
  const fe::DomainMetrics main_after = domain_metrics(*engine, "main");
  const fe::DomainMetrics post_after = domain_metrics(*engine, "post");
  CHECK_FALSE(post_after.active);
  CHECK(post_after.deactivations == 1);

  auto rerun = engine->rerun_phase(**source, PhaseKind::Finalize, {});
  INFO(rerun.status().to_string());
  REQUIRE(rerun.ok());
  const auto result = (*rerun)->wait();
  REQUIRE(result.ok());
  INFO(result->status.to_string());
  REQUIRE(result->outcome == fe::RunOutcome::Succeeded);
  CHECK(result->rerun_of == ended->run_id);
  REQUIRE(finalize_sightings.size() == 2);
  // The rerun's Finalize ran on "post", activated for it; Main was reused, not executed, so
  // "main" stayed parked and got no activation.
  const Sighting& again = finalize_sightings[1];
  CHECK(again.post_active);
  CHECK(again.post_activations > post_after.activations);
  CHECK_FALSE(again.main_active);
  CHECK(again.main_activations == main_after.activations);
  // Parked again once the rerun ended.
  const fe::DomainMetrics post_end = domain_metrics(*engine, "post");
  CHECK_FALSE(post_end.active);
  CHECK(post_end.deactivations == 2);
  CHECK(domain_metrics(*engine, "main").deactivations == main_after.deactivations);
}
