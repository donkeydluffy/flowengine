// Phase activation internals (FR-EXEC-004, internal/domain_phases.h): the pure planner of
// active domains and released CPUs, and a Domain parked and woken by set_phase_state().
#include "internal/domain_phases.h"

#include <array>
#include <cstddef>
#include <cstdint>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"

#include "doctest/doctest.h"
#include "internal/cpu_placement.h"
#include "internal/domain.h"

namespace {

using fe::PhaseKind;
using fe::detail::PhaseDomainInput;
using fe::detail::PhaseDomainState;

std::array<bool, fe::kPhaseCount> holding(std::vector<PhaseKind> phases) {
  std::array<bool, fe::kPhaseCount> occupied{};
  for (const PhaseKind phase : phases) {
    occupied[static_cast<std::size_t>(phase)] = true;
  }
  return occupied;
}

PhaseDomainInput input(std::vector<PhaseKind> phases, std::vector<std::uint32_t> resolved,
                       bool borrower = false) {
  PhaseDomainInput in;
  in.active_phases = std::move(phases);
  in.resolved = std::move(resolved);
  in.bound = !in.resolved.empty();
  in.use_released_cpus = borrower;
  return in;
}

using Cpus = std::vector<std::uint32_t>;

}  // namespace

TEST_CASE("domain phases: domains without phases are always active, others while held") {
  const std::vector<PhaseDomainInput> domains = {
      input({}, {}), input({PhaseKind::Main}, {}),
      input({PhaseKind::Finalize, PhaseKind::Cleanup}, {})};
  const auto idle = fe::detail::plan_phase_activation(domains, holding({}));
  CHECK(idle[0].active);
  CHECK_FALSE(idle[1].active);
  CHECK_FALSE(idle[2].active);
  const auto main = fe::detail::plan_phase_activation(domains, holding({PhaseKind::Main}));
  CHECK(main[0].active);
  CHECK(main[1].active);
  CHECK_FALSE(main[2].active);
  // Two Runs, one in Main and one in Cleanup: the union.
  const auto both =
      fe::detail::plan_phase_activation(domains, holding({PhaseKind::Main, PhaseKind::Cleanup}));
  CHECK(both[1].active);
  CHECK(both[2].active);
}

TEST_CASE("domain phases: released CPUs are parked domains' CPUs that no active domain claims") {
  // acq (Main) on 0-1, post (Finalize) on 1-2, rt (always) on 3, work (always, borrower) on 4.
  const std::vector<PhaseDomainInput> domains = {input({PhaseKind::Main}, {0, 1}),
                                                 input({PhaseKind::Finalize}, {1, 2}),
                                                 input({}, {3}), input({}, {4}, true)};
  const auto idle = fe::detail::plan_phase_activation(domains, holding({}));
  CHECK(idle[3].borrowed == Cpus{0, 1, 2});
  CHECK(idle[2].borrowed.empty());  // not a borrower
  const auto main = fe::detail::plan_phase_activation(domains, holding({PhaseKind::Main}));
  CHECK(main[3].borrowed == Cpus{2});  // 1 is claimed by the active acq
  const auto finalize = fe::detail::plan_phase_activation(domains, holding({PhaseKind::Finalize}));
  CHECK(finalize[3].borrowed == Cpus{0});
  const auto both =
      fe::detail::plan_phase_activation(domains, holding({PhaseKind::Main, PhaseKind::Finalize}));
  CHECK(both[3].borrowed.empty());

  // A parked borrower borrows nothing; neither does one whose workers are not bound.
  std::vector<PhaseDomainInput> parked = domains;
  parked[3].active_phases = {PhaseKind::Cleanup};
  CHECK(fe::detail::plan_phase_activation(parked, holding({}))[3].borrowed.empty());
  std::vector<PhaseDomainInput> unbound = domains;
  unbound[3].bound = false;
  CHECK(fe::detail::plan_phase_activation(unbound, holding({}))[3].borrowed.empty());

  // Two borrowers share the released CPUs but never take each other's own.
  std::vector<PhaseDomainInput> two = domains;
  two[2].use_released_cpus = true;
  const auto shared = fe::detail::plan_phase_activation(two, holding({PhaseKind::Main}));
  CHECK(shared[2].borrowed == Cpus{2});
  CHECK(shared[3].borrowed == Cpus{2});

  // The per-phase table: CPUs while one Run is in each phase.
  const std::vector<fe::DomainPhasePlacement> table = fe::detail::phase_table(domains, 3);
  REQUIRE(table.size() == fe::kPhaseCount);
  CHECK(table[0].phase == PhaseKind::Prepare);
  CHECK(table[0].cpus == Cpus{0, 1, 2, 4});
  CHECK(table[1].cpus == Cpus{2, 4});
  CHECK(table[2].cpus == Cpus{0, 4});
  CHECK(table[3].cpus == Cpus{0, 1, 2, 4});
  const std::vector<fe::DomainPhasePlacement> acq = fe::detail::phase_table(domains, 0);
  CHECK_FALSE(acq[0].active);
  CHECK(acq[1].active);
  CHECK(acq[1].cpus == Cpus{0, 1});
  CHECK(fe::detail::phase_list({PhaseKind::Cleanup, PhaseKind::Prepare}) == "Prepare, Cleanup");
}

TEST_CASE("domain phases: a parked domain refuses activations and keeps its workers") {
  fe::ExecutionDomainOptions options;
  options.name = "post";
  options.workers = 2;
  options.active_phases = {PhaseKind::Finalize};
  fe::detail::Domain domain(options, false);
  REQUIRE(domain.start().ok());
  CHECK_FALSE(domain.active());
  fe::detail::ReadyItem item;
  CHECK_FALSE(domain.enqueue(item));  // parked: the caller keeps the activation
  CHECK(domain.metrics().queued == 0);

  domain.set_phase_state(true, {}, {});
  CHECK(domain.active());
  domain.set_phase_state(false, {}, {});
  domain.set_phase_state(false, {}, {});  // no change: not counted again
  fe::DomainMetrics m = domain.metrics();
  CHECK_FALSE(m.active);
  CHECK(m.deactivations == 1);
  CHECK(m.workers == 2);
  CHECK(m.active_phases == std::vector<PhaseKind>{PhaseKind::Finalize});

  // An Automatic domain is not bound: released CPUs change neither its target nor its
  // placement generation.
  const std::uint64_t generation = domain.placement_generation();
  domain.set_phase_state(true, {5}, {});
  CHECK(domain.placement_generation() == generation);
  fe::detail::PlacementPlan plan;
  fe::ExecutionDomainOptions current;
  std::uint64_t seen = 0;
  domain.placement(plan, current, seen);
  CHECK(plan.resolved.empty());
  domain.stop();
  CHECK_FALSE(domain.enqueue(item));
}

TEST_CASE("domain phases: a bound domain's target follows the released CPUs") {
  fe::ExecutionDomainOptions options;
  options.name = "work";
  options.workers = 1;
  options.placement = fe::PlacementMode::Restrict;
  options.use_released_cpus = true;
  fe::detail::PlacementPlan plan;
  plan.mode = fe::PlacementMode::Restrict;
  plan.resolved = {3};
  // Not started: only the bookkeeping is checked (no thread binds to these CPUs).
  fe::detail::Domain domain(options, false, plan);
  const std::uint64_t generation = domain.placement_generation();
  domain.set_phase_state(true, {1, 2}, {});
  CHECK(domain.placement_generation() == generation + 1);
  fe::detail::PlacementPlan now;
  fe::ExecutionDomainOptions current;
  std::uint64_t seen = 0;
  domain.placement(now, current, seen);
  CHECK(now.resolved == Cpus{1, 2, 3});  // Thread Service threads started now use them too
  CHECK(domain.metrics().borrowed_cpus == Cpus{1, 2});
  CHECK(domain.metrics().cpu.resolved == Cpus{3});
  domain.set_phase_state(true, {1, 2}, {});  // unchanged
  CHECK(domain.placement_generation() == generation + 1);
  domain.set_phase_state(true, {}, {});
  domain.placement(now, current, seen);
  CHECK(now.resolved == Cpus{3});
  CHECK(domain.placement_generation() == generation + 2);
}
