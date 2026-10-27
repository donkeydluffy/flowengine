#include "internal/domain_phases.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"

#include "internal/cpu_placement.h"
#include "internal/domain.h"

namespace fe::detail {
namespace {

bool active_in(const PhaseDomainInput& domain, const std::array<bool, kPhaseCount>& occupied) {
  if (domain.active_phases.empty()) {
    return true;
  }
  return std::any_of(
      domain.active_phases.begin(), domain.active_phases.end(),
      [&occupied](PhaseKind phase) { return occupied[static_cast<std::size_t>(phase)]; });
}

void add_all(std::vector<std::uint32_t>& out, const std::vector<std::uint32_t>& cpus) {
  out.insert(out.end(), cpus.begin(), cpus.end());
}

void normalize(std::vector<std::uint32_t>& cpus) {
  std::sort(cpus.begin(), cpus.end());
  cpus.erase(std::unique(cpus.begin(), cpus.end()), cpus.end());
}

std::vector<std::uint32_t> merged(std::vector<std::uint32_t> a,
                                  const std::vector<std::uint32_t>& b) {
  add_all(a, b);
  normalize(a);
  return a;
}

}  // namespace

std::string phase_list(const std::vector<PhaseKind>& phases) {
  std::vector<PhaseKind> sorted = phases;
  std::sort(sorted.begin(), sorted.end());
  std::string out;
  for (const PhaseKind phase : sorted) {
    out += (out.empty() ? "" : ", ") + std::string(phase_kind_name(phase));
  }
  return out;
}

std::vector<PhaseDomainState> plan_phase_activation(const std::vector<PhaseDomainInput>& domains,
                                                    const std::array<bool, kPhaseCount>& occupied) {
  std::vector<PhaseDomainState> out(domains.size());
  std::vector<std::uint32_t> parked;
  std::vector<std::uint32_t> claimed;
  for (std::size_t i = 0; i < domains.size(); ++i) {
    out[i].active = active_in(domains[i], occupied);
    add_all(out[i].active ? claimed : parked, domains[i].resolved);
  }
  normalize(parked);
  normalize(claimed);
  std::vector<std::uint32_t> released;
  std::set_difference(parked.begin(), parked.end(), claimed.begin(), claimed.end(),
                      std::back_inserter(released));
  for (std::size_t i = 0; i < domains.size(); ++i) {
    if (out[i].active && domains[i].use_released_cpus && domains[i].bound) {
      out[i].borrowed = released;  // disjoint from its own resolved set (claimed)
    }
  }
  return out;
}

std::vector<DomainPhasePlacement> phase_table(const std::vector<PhaseDomainInput>& domains,
                                              std::size_t index) {
  std::vector<DomainPhasePlacement> table;
  for (std::size_t p = 0; p < kPhaseCount; ++p) {
    std::array<bool, kPhaseCount> occupied{};
    occupied[p] = true;
    const PhaseDomainState state = plan_phase_activation(domains, occupied)[index];
    DomainPhasePlacement entry;
    entry.phase = static_cast<PhaseKind>(p);
    entry.active = state.active;
    entry.cpus = merged(domains[index].resolved, state.borrowed);
    table.push_back(std::move(entry));
  }
  return table;
}

DomainPhases::DomainPhases(std::vector<std::shared_ptr<Domain>> domains)
    : domains_(std::move(domains)) {}

void DomainPhases::move(std::optional<PhaseKind> from, std::optional<PhaseKind> to) {
  if (from == to) {
    return;
  }
  const std::scoped_lock lock(mutex_);
  if (from.has_value()) {
    --holds_[static_cast<std::size_t>(*from)];
  }
  if (to.has_value()) {
    ++holds_[static_cast<std::size_t>(*to)];
  }
  apply_locked();
}

void DomainPhases::refresh() {
  const std::scoped_lock lock(mutex_);
  apply_locked();
}

void DomainPhases::apply_locked() {
  std::vector<PhaseDomainInput> inputs;
  inputs.reserve(domains_.size());
  for (const std::shared_ptr<Domain>& domain : domains_) {
    const ExecutionDomainOptions options = domain->options();
    const PlacementPlan plan = domain->plan();
    inputs.push_back({options.active_phases, options.use_released_cpus,
                      plan.mode == PlacementMode::Restrict, plan.resolved});
  }
  std::array<bool, kPhaseCount> occupied{};
  for (std::size_t p = 0; p < kPhaseCount; ++p) {
    occupied[p] = holds_[p] > 0;
  }
  std::vector<PhaseDomainState> states = plan_phase_activation(inputs, occupied);
  for (std::size_t i = 0; i < domains_.size(); ++i) {
    domains_[i]->set_phase_state(states[i].active, std::move(states[i].borrowed),
                                 phase_table(inputs, i));
  }
}

}  // namespace fe::detail
