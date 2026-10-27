// Phase activation of execution domains (FR-EXEC-004, ExecutionDomainOptions::active_phases):
// which domains are active while the engine's Runs are in which phases, and the released CPUs
// that Restrict domains with use_released_cpus are asked to use meanwhile.
//
// Every Run driver holds the phase it executes (move() when it enters a phase, and when it
// finishes); a domain with phases is active while some Run holds one of them. The driver
// moves its hold only between phase attempts: the previous phase's graph instance is
// destroyed (no activation queued or running) and the next one is not instantiated yet.
// Lock order: Engine::update_domain()'s mutex -> DomainPhases::mutex_ -> Domain::mutex_; a
// Domain never calls out under its lock, and no caller holds a Run's or an instance's lock.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/engine.h"

namespace fe::detail {

class Domain;

// "Main, Finalize".
std::string phase_list(const std::vector<PhaseKind>& phases);

// What the planner needs of a domain.
struct PhaseDomainInput {
  // ExecutionDomainOptions::active_phases (empty = always active).
  std::vector<PhaseKind> active_phases;
  bool use_released_cpus = false;
  // The workers are bound (the placement plan's mode is Restrict).
  bool bound = false;
  // The plan's resolved CPUs (empty for Automatic).
  std::vector<std::uint32_t> resolved;
};

struct PhaseDomainState {
  bool active = true;
  // Released CPUs the domain's workers are asked to use on top of `resolved`: only for an
  // active, bound domain with use_released_cpus.
  std::vector<std::uint32_t> borrowed;
};

// Pure: the state of every domain while the phases with `occupied` set are held by some Run.
// Released CPUs are the resolved CPUs of parked domains that no active domain resolved to.
std::vector<PhaseDomainState> plan_phase_activation(const std::vector<PhaseDomainInput>& domains,
                                                    const std::array<bool, kPhaseCount>& occupied);

// The per-phase table of DomainMetrics::phases: domain `index` while one Run is in each
// phase (and no other Run in another one).
std::vector<DomainPhasePlacement> phase_table(const std::vector<PhaseDomainInput>& domains,
                                              std::size_t index);

class DomainPhases {
 public:
  explicit DomainPhases(std::vector<std::shared_ptr<Domain>> domains);

  // A Run's hold moves from phase `from` to phase `to` (nullopt: none); one recomputation.
  void move(std::optional<PhaseKind> from, std::optional<PhaseKind> to);
  // Recomputes from the domains' current plans (engine start, Engine::update_domain()).
  void refresh();

 private:
  void apply_locked();

  std::mutex mutex_;
  // Runs holding each phase.
  std::array<std::size_t, kPhaseCount> holds_{};
  const std::vector<std::shared_ptr<Domain>> domains_;
};

}  // namespace fe::detail
