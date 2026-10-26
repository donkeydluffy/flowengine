#include "flowengine/cpu.h"

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <map>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/engine.h"
#include "flowengine/status.h"

#include "internal/cpu_placement.h"
#include "internal/pool_core.h"
#include "platform/cpu.h"

namespace fe {

std::string_view placement_mode_name(PlacementMode mode) noexcept {
  switch (mode) {
    case PlacementMode::Automatic:
      return "Automatic";
    case PlacementMode::Prefer:
      return "Prefer";
    case PlacementMode::Restrict:
      return "Restrict";
  }
  return "Unknown";
}

std::string_view core_class_name(CoreClass core_class) noexcept {
  switch (core_class) {
    case CoreClass::Any:
      return "Any";
    case CoreClass::Performance:
      return "Performance";
    case CoreClass::Efficiency:
      return "Efficiency";
  }
  return "Unknown";
}

std::string_view cpu_failure_policy_name(CpuFailurePolicy policy) noexcept {
  switch (policy) {
    case CpuFailurePolicy::Fail:
      return "Fail";
    case CpuFailurePolicy::DegradeToPrefer:
      return "DegradeToPrefer";
    case CpuFailurePolicy::IgnoreWithWarning:
      return "IgnoreWithWarning";
  }
  return "Unknown";
}

std::string_view thread_qos_name(ThreadQos qos) noexcept {
  switch (qos) {
    case ThreadQos::Default:
      return "Default";
    case ThreadQos::Background:
      return "Background";
    case ThreadQos::Low:
      return "Low";
    case ThreadQos::High:
      return "High";
  }
  return "Unknown";
}

// ---- Topology ----

const LogicalCpu* CpuTopology::find(std::uint32_t id) const noexcept {
  const auto it =
      std::lower_bound(cpus.begin(), cpus.end(), id,
                       [](const LogicalCpu& cpu, std::uint32_t v) { return cpu.id < v; });
  return it != cpus.end() && it->id == id ? &*it : nullptr;
}

std::vector<std::uint32_t> CpuTopology::allowed() const {
  std::vector<std::uint32_t> ids;
  for (const LogicalCpu& cpu : cpus) {
    if (cpu.allowed()) {
      ids.push_back(cpu.id);
    }
  }
  return ids;
}

std::size_t CpuTopology::physical_cores() const {
  std::set<std::uint32_t> cores;
  for (const LogicalCpu& cpu : cpus) {
    cores.insert(cpu.core);
  }
  return cores.size();
}

bool CpuTopology::has_smt() const {
  return physical_cores() < cpus.size();
}

bool CpuTopology::has_numa() const {
  return std::any_of(cpus.begin(), cpus.end(),
                     [](const LogicalCpu& c) { return c.numa_node >= 0; });
}

bool CpuTopology::has_core_classes() const {
  return std::any_of(cpus.begin(), cpus.end(),
                     [](const LogicalCpu& c) { return c.core_class != CoreClass::Any; });
}

CpuTopology cpu_topology() {
  return platform::discover_cpu_topology();
}

// ---- CPU lists ----

std::string format_cpu_list(const std::vector<std::uint32_t>& cpus) {
  std::vector<std::uint32_t> sorted = cpus;
  std::sort(sorted.begin(), sorted.end());
  sorted.erase(std::unique(sorted.begin(), sorted.end()), sorted.end());
  std::string out;
  for (std::size_t i = 0; i < sorted.size();) {
    std::size_t j = i;
    while (j + 1 < sorted.size() && sorted[j + 1] == sorted[j] + 1) {
      ++j;
    }
    if (!out.empty()) {
      out += ',';
    }
    out += std::to_string(sorted[i]);
    if (j > i) {
      out += '-';
      out += std::to_string(sorted[j]);
    }
    i = j + 1;
  }
  return out;
}

namespace {

std::string_view trim(std::string_view text) {
  const auto space = [](char c) { return c == ' ' || c == '\t' || c == '\n' || c == '\r'; };
  while (!text.empty() && space(text.front())) {
    text.remove_prefix(1);
  }
  while (!text.empty() && space(text.back())) {
    text.remove_suffix(1);
  }
  return text;
}

bool parse_id(std::string_view text, std::uint32_t& out) {
  text = trim(text);
  if (text.empty()) {
    return false;
  }
  const char* first = text.data();
  const char* end = first + text.size();
  const auto [ptr, ec] = std::from_chars(first, end, out);
  return ec == std::errc() && ptr == end && out < kMaxCpuId;
}

}  // namespace

Result<std::vector<std::uint32_t>> parse_cpu_list(std::string_view text) {
  std::vector<std::uint32_t> ids;
  text = trim(text);
  while (!text.empty()) {
    const std::size_t comma = text.find(',');
    const std::string_view item = text.substr(0, comma);
    const std::size_t dash = item.find('-');
    std::uint32_t first = 0;
    std::uint32_t last = 0;
    const bool valid = dash == std::string_view::npos
                           ? parse_id(item, first) && parse_id(item, last)
                           : parse_id(item.substr(0, dash), first) &&
                                 parse_id(item.substr(dash + 1), last) && first <= last;
    if (!valid) {
      return invalid_argument_error("malformed CPU list item '" + std::string(trim(item)) + "'");
    }
    for (std::uint32_t id = first; id <= last; ++id) {
      ids.push_back(id);
    }
    if (comma == std::string_view::npos) {
      break;
    }
    text.remove_prefix(comma + 1);
  }
  std::sort(ids.begin(), ids.end());
  ids.erase(std::unique(ids.begin(), ids.end()), ids.end());
  return ids;
}

// ---- Selectors ----

bool CpuSelector::empty() const noexcept {
  return logical_cpus.empty() && physical_cores == 0 && core_class == CoreClass::Any &&
         numa_node == -1 && !avoid_smt_siblings && !prefer_same_llc && include.empty() &&
         exclude.empty();
}

Status validate_cpu_selector(const CpuSelector& selector) {
  const auto check_list = [](const std::vector<std::uint32_t>& ids, const char* what) -> Status {
    std::set<std::uint32_t> seen;
    for (const std::uint32_t id : ids) {
      if (id >= kMaxCpuId) {
        return invalid_argument_error(std::string(what) + ": CPU " + std::to_string(id) +
                                      " is out of range");
      }
      if (!seen.insert(id).second) {
        return invalid_argument_error(std::string(what) + ": CPU " + std::to_string(id) +
                                      " is listed twice");
      }
    }
    return {};
  };
  FE_RETURN_IF_ERROR(check_list(selector.logical_cpus, "logical_cpus"));
  FE_RETURN_IF_ERROR(check_list(selector.include, "include"));
  FE_RETURN_IF_ERROR(check_list(selector.exclude, "exclude"));
  for (const std::uint32_t id : selector.exclude) {
    const bool named =
        std::find(selector.logical_cpus.begin(), selector.logical_cpus.end(), id) !=
            selector.logical_cpus.end() ||
        std::find(selector.include.begin(), selector.include.end(), id) != selector.include.end();
    if (named) {
      return invalid_argument_error("CPU " + std::to_string(id) +
                                    " is both requested and excluded");
    }
  }
  if (selector.numa_node < -1) {
    return invalid_argument_error("numa_node must be -1 (any) or a node number");
  }
  if (selector.physical_cores > kMaxCpuId) {
    return invalid_argument_error("physical_cores is out of range");
  }
  return {};
}

namespace {

using CpuList = std::vector<std::uint32_t>;

// "CPUs 2-3 are outside the cgroup cpuset", grouped by the first cause of each CPU.
std::vector<std::string> exclusion_reasons(const CpuList& ids, const CpuTopology& topology) {
  CpuList offline;
  CpuList masked;
  CpuList cpuset;
  for (const std::uint32_t id : ids) {
    const LogicalCpu* cpu = topology.find(id);
    if (cpu == nullptr || cpu->allowed()) {
      continue;
    }
    if (!cpu->online) {
      offline.push_back(id);
    } else if (!cpu->in_cpuset) {
      cpuset.push_back(id);
    } else {
      masked.push_back(id);
    }
  }
  std::vector<std::string> reasons;
  const auto add = [&reasons](const CpuList& list, const char* why) {
    if (!list.empty()) {
      reasons.push_back((list.size() == 1 ? "CPU " : "CPUs ") + format_cpu_list(list) +
                        (list.size() == 1 ? " is " : " are ") + why);
    }
  };
  add(offline, "offline");
  add(cpuset, "outside the cgroup cpuset");
  add(masked, "outside the process affinity mask");
  return reasons;
}

CpuList ids_of(const std::vector<const LogicalCpu*>& cpus) {
  CpuList ids;
  ids.reserve(cpus.size());
  for (const LogicalCpu* cpu : cpus) {
    ids.push_back(cpu->id);
  }
  return ids;
}

std::size_t count_cores(const std::vector<const LogicalCpu*>& cpus) {
  std::set<std::uint32_t> cores;
  for (const LogicalCpu* cpu : cpus) {
    cores.insert(cpu->core);
  }
  return cores.size();
}

// Steps 2-3 of the resolution (flowengine/cpu.h) over candidates sorted by ID.
std::vector<const LogicalCpu*> pick(std::vector<const LogicalCpu*> candidates,
                                    const CpuSelector& selector) {
  if (selector.avoid_smt_siblings) {
    std::set<std::uint32_t> seen;
    candidates.erase(
        std::remove_if(candidates.begin(), candidates.end(),
                       [&seen](const LogicalCpu* cpu) { return !seen.insert(cpu->core).second; }),
        candidates.end());
  }
  if (selector.physical_cores == 0 && !selector.prefer_same_llc) {
    return candidates;
  }
  // Cores in order of their lowest candidate ID, grouped by cache group when preferred.
  std::vector<std::uint32_t> cores;
  std::map<std::uint32_t, std::int32_t> llc_of;
  for (const LogicalCpu* cpu : candidates) {
    if (llc_of.emplace(cpu->core, cpu->llc).second) {
      cores.push_back(cpu->core);
    }
  }
  if (selector.prefer_same_llc) {
    std::map<std::int32_t, std::size_t> size;
    std::map<std::int32_t, std::size_t> first;
    for (std::size_t i = 0; i < cores.size(); ++i) {
      const std::int32_t llc = llc_of[cores[i]];
      ++size[llc];
      first.emplace(llc, i);
    }
    std::stable_sort(cores.begin(), cores.end(), [&](std::uint32_t a, std::uint32_t b) {
      const std::int32_t la = llc_of[a];
      const std::int32_t lb = llc_of[b];
      if (la == lb) {
        return false;
      }
      return size[la] != size[lb] ? size[la] > size[lb] : first[la] < first[lb];
    });
    if (selector.physical_cores == 0 && !cores.empty()) {
      const std::int32_t best = llc_of[cores.front()];
      cores.erase(std::remove_if(cores.begin(), cores.end(),
                                 [&](std::uint32_t core) { return llc_of[core] != best; }),
                  cores.end());
    }
  }
  if (selector.physical_cores != 0 && cores.size() > selector.physical_cores) {
    cores.resize(selector.physical_cores);
  }
  const std::set<std::uint32_t> keep(cores.begin(), cores.end());
  candidates.erase(
      std::remove_if(candidates.begin(), candidates.end(),
                     [&keep](const LogicalCpu* cpu) { return keep.count(cpu->core) == 0; }),
      candidates.end());
  return candidates;
}

CpuList merge(CpuList a, const CpuList& b) {
  a.insert(a.end(), b.begin(), b.end());
  std::sort(a.begin(), a.end());
  a.erase(std::unique(a.begin(), a.end()), a.end());
  return a;
}

bool contains(const CpuList& list, std::uint32_t id) {
  return std::find(list.begin(), list.end(), id) != list.end();
}

using CpuRefs = std::vector<const LogicalCpu*>;

void unsatisfied(CpuResolution& out, std::string reason) {
  out.reasons.push_back(std::move(reason));
  out.satisfied = false;
}

// Step 1 without the filters: the listed (or every) CPU; `include` keeps the included CPUs
// that exist. Unknown IDs are reported.
CpuRefs candidates(const CpuSelector& selector, const CpuTopology& topology, CpuList& include,
                   CpuResolution& out) {
  CpuRefs base;
  CpuList missing;
  if (selector.logical_cpus.empty()) {
    for (const LogicalCpu& cpu : topology.cpus) {
      base.push_back(&cpu);
    }
  } else {
    CpuList listed = selector.logical_cpus;
    std::sort(listed.begin(), listed.end());
    for (const std::uint32_t id : listed) {
      if (const LogicalCpu* cpu = topology.find(id)) {
        base.push_back(cpu);
      } else {
        missing.push_back(id);
      }
    }
  }
  for (const std::uint32_t id : selector.include) {
    (topology.find(id) != nullptr ? include : missing).push_back(id);
  }
  if (!missing.empty()) {
    unsatisfied(out, "CPU(s) " + format_cpu_list(missing) + " do not exist (this machine has " +
                         std::to_string(topology.cpus.size()) + " logical CPUs)");
  }
  return base;
}

// Keeps the candidates matching `keep`; `known` false (the topology lacks the feature) or
// nothing left makes the selector unsatisfied with `unknown` / `none`.
template <typename Keep>
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): message when unknown, then when empty.
void filter(CpuRefs& base, bool known, Keep keep, const std::string& unknown,
            const std::string& none, CpuResolution& out) {
  if (!known) {
    unsatisfied(out, unknown);
    base.clear();
    return;
  }
  base.erase(std::remove_if(base.begin(), base.end(),
                            [&keep](const LogicalCpu* cpu) { return !keep(*cpu); }),
             base.end());
  if (base.empty()) {
    unsatisfied(out, none);
  }
}

// Step 1: candidates, filtered by NUMA node, core class and exclusions.
CpuRefs filtered_candidates(const CpuSelector& selector, const CpuTopology& topology,
                            CpuList& include, CpuResolution& out) {
  CpuRefs base = candidates(selector, topology, include, out);
  if (selector.numa_node >= 0) {
    const std::string node = std::to_string(selector.numa_node);
    filter(
        base, topology.has_numa(),
        [&](const LogicalCpu& cpu) { return cpu.numa_node == selector.numa_node; },
        "NUMA node " + node + " requested, but the platform reports no NUMA topology",
        "no requested CPU is on NUMA node " + node, out);
  }
  if (selector.core_class != CoreClass::Any) {
    const std::string name(core_class_name(selector.core_class));
    filter(
        base, topology.has_core_classes(),
        [&](const LogicalCpu& cpu) { return cpu.core_class == selector.core_class; },
        name + " cores requested, but the platform does not distinguish core classes",
        "no requested CPU is a " + name + " core", out);
  }
  base.erase(
      std::remove_if(base.begin(), base.end(),
                     [&](const LogicalCpu* cpu) { return contains(selector.exclude, cpu->id); }),
      base.end());
  if (selector.prefer_same_llc &&
      std::all_of(base.begin(), base.end(), [](const LogicalCpu* c) { return c->llc < 0; })) {
    out.reasons.emplace_back("no cache topology is known: prefer_same_llc has no effect");
  }
  return base;
}

// The core count is met on the machine and among the allowed CPUs.
void check_core_count(const CpuSelector& selector, const CpuRefs& requested,
                      const CpuRefs& resolved, CpuResolution& out) {
  if (selector.physical_cores == 0) {
    return;
  }
  const std::size_t machine = count_cores(requested);
  const std::size_t available = count_cores(resolved);
  const std::string wanted = std::to_string(selector.physical_cores);
  if (machine < selector.physical_cores) {
    unsatisfied(out, "only " + std::to_string(machine) + " of " + wanted +
                         " requested physical cores match on this machine");
  } else if (available < selector.physical_cores) {
    unsatisfied(out, "only " + std::to_string(available) + " of " + wanted +
                         " requested physical cores are allowed to the process");
  }
}

}  // namespace

CpuResolution resolve_cpu_selector(const CpuSelector& selector, const CpuTopology& topology) {
  CpuResolution out;
  CpuList include;
  const CpuRefs base = filtered_candidates(selector, topology, include, out);

  // Steps 2-4, over every CPU (Requested) and over the allowed ones (Resolved).
  CpuRefs allowed_base;
  std::copy_if(base.begin(), base.end(), std::back_inserter(allowed_base),
               [](const LogicalCpu* cpu) { return cpu->allowed(); });
  CpuList allowed_include;
  std::copy_if(include.begin(), include.end(), std::back_inserter(allowed_include),
               [&topology](std::uint32_t id) { return topology.find(id)->allowed(); });
  const CpuRefs requested = pick(base, selector);
  const CpuRefs resolved = pick(allowed_base, selector);
  out.requested = merge(ids_of(requested), include);
  out.resolved = merge(ids_of(resolved), allowed_include);

  // Explicitly named CPUs must all be allowed.
  CpuList named = merge(selector.logical_cpus, include);
  named.erase(std::remove_if(named.begin(), named.end(),
                             [&](std::uint32_t id) { return contains(selector.exclude, id); }),
              named.end());
  for (std::string& reason : exclusion_reasons(named, topology)) {
    unsatisfied(out, std::move(reason));
  }
  check_core_count(selector, requested, resolved, out);
  if (out.resolved.empty() && out.satisfied) {
    unsatisfied(out, "no allowed CPU matches the selector");
  }
  if (out.satisfied && out.requested != out.resolved) {
    // A count or "every CPU" request met with other CPUs than the machine-wide answer.
    CpuList outside;
    std::set_difference(out.requested.begin(), out.requested.end(), out.resolved.begin(),
                        out.resolved.end(), std::back_inserter(outside));
    for (std::string& reason : exclusion_reasons(outside, topology)) {
      out.reasons.push_back(std::move(reason));
    }
  }
  return out;
}

namespace detail {

namespace {

// A Restrict binding of worker `index` failed with `reason`: applies the plan's policy.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): plan, then the domain's options.
void apply_failure_policy(const PlacementPlan& plan, const ExecutionDomainOptions& options,
                          std::uint32_t index, std::string reason, WorkerPlacement& setup) {
  ++setup.affinity_failures;
  Status unbound;
  switch (plan.policy) {
    case CpuFailurePolicy::Fail:
      setup.fatal = Status(StatusCode::FailedPrecondition,
                           placement_subject(options) + " cannot be honoured: " + reason);
      break;
    case CpuFailurePolicy::DegradeToPrefer: {
      unbound = platform::unbind_current_thread(plan.allowed);
      const std::string hint = platform::hint_current_thread(plan.resolved, index);
      setup.mode = PlacementMode::Prefer;
      reason += "; degraded to Prefer (DegradeToPrefer)";
      if (!hint.empty()) {
        reason += "; " + hint;
      }
      ++setup.degradations;
      break;
    }
    case CpuFailurePolicy::IgnoreWithWarning:
      unbound = platform::unbind_current_thread(plan.allowed);
      setup.mode = PlacementMode::Automatic;
      reason += "; ignored, running Automatic (IgnoreWithWarning)";
      ++setup.degradations;
      break;
  }
  if (!unbound.ok()) {
    reason += "; restoring the allowed CPUs failed: " + unbound.message();
  }
  setup.reasons.push_back(std::move(reason));
}

}  // namespace

WorkerPlacement apply_worker_placement(const PlacementPlan& plan,
                                       const ExecutionDomainOptions& options, std::uint32_t index,
                                       std::string_view thread) {
  WorkerPlacement setup;
  setup.mode = plan.mode;
  const std::string worker =
      (thread.empty() ? "worker " + std::to_string(index) : std::string(thread)) + ": ";
  if (plan.mode == PlacementMode::Restrict) {
    const Status bound = platform::bind_current_thread(plan.resolved, index);
    const std::vector<std::uint32_t> effective =
        bound.ok() ? platform::current_thread_affinity() : std::vector<std::uint32_t>{};
    if (!bound.ok() || effective.empty() ||
        !std::includes(plan.resolved.begin(), plan.resolved.end(), effective.begin(),
                       effective.end())) {
      apply_failure_policy(
          plan, options, index,
          worker + "binding to CPUs " + format_cpu_list(plan.resolved) + " failed: " +
              (!bound.ok() ? bound.message() : "the OS reports CPUs " + format_cpu_list(effective)),
          setup);
    }
  } else if (plan.mode == PlacementMode::Prefer) {
    const std::string hint = platform::hint_current_thread(plan.resolved, index);
    if (!hint.empty()) {
      setup.reasons.push_back(worker + "Prefer hint not applied: " + hint);
      ++setup.degradations;
    }
  }
  if (plan.qos != ThreadQos::Default) {
    std::string note;
    setup.qos = platform::apply_current_thread_qos(plan.qos, note);
    if (!note.empty()) {
      setup.reasons.push_back(worker + note);
      ++setup.degradations;
    }
  }
  if (setup.mode != PlacementMode::Automatic) {
    setup.effective = platform::current_thread_affinity();
  }
  return setup;
}

std::string placement_subject(const ExecutionDomainOptions& options) {
  return std::string(placement_mode_name(options.placement)) + " placement of execution domain '" +
         options.name + "'";
}

namespace {

std::string join(const std::vector<std::string>& items) {
  std::string out;
  for (const std::string& item : items) {
    if (!out.empty()) {
      out += "; ";
    }
    out += item;
  }
  return out;
}

bool names_cpus(const CpuSelector& selector) {
  CpuSelector rest = selector;
  rest.core_class = CoreClass::Any;
  return !rest.empty();
}

// What keeps `options` from being honoured on a platform with `support`; `platform_gap` is set
// when the platform cannot express the request at all.
std::vector<std::string> placement_problems(const ExecutionDomainOptions& options,
                                            const CpuResolution& resolution,
                                            const platform::CpuSupport& support,
                                            bool& platform_gap) {
  std::vector<std::string> problems;
  const std::string platform = "this platform (" + std::string(support.name) + ")";
  if (options.placement == PlacementMode::Restrict && !support.exact_binding) {
    problems.push_back(platform + " cannot bind threads to CPUs");
  } else if (options.placement == PlacementMode::Prefer && !support.cpu_hints &&
             !support.class_hints) {
    problems.push_back(platform + " has no CPU placement hints");
  } else if (options.placement == PlacementMode::Prefer && !support.cpu_hints &&
             names_cpus(options.cpus)) {
    problems.push_back(platform +
                       " can only hint a core class (as a QoS class), not CPU numbers, core "
                       "counts, NUMA nodes, SMT or cache selectors");
  }
  platform_gap = !problems.empty();
  if (!resolution.satisfied) {
    problems.emplace_back("the CPU selector is not satisfied");
  }
  return problems;
}

// macOS/iOS: the core class is the only expressible Prefer hint, as a QoS class.
void hint_class_as_qos(const ExecutionDomainOptions& options, PlacementPlan& plan) {
  const ThreadQos hinted =
      options.cpus.core_class == CoreClass::Performance ? ThreadQos::High : ThreadQos::Background;
  const std::string core_class(core_class_name(options.cpus.core_class));
  if (plan.qos == ThreadQos::Default) {
    plan.qos = hinted;
    plan.reasons.push_back(core_class + " cores are requested through QoS " +
                           std::string(thread_qos_name(hinted)) + " on this platform");
  } else if (plan.qos != hinted) {
    plan.reasons.push_back("QoS " + std::string(thread_qos_name(plan.qos)) +
                           " is set explicitly and overrides the " + core_class +
                           " core hint on this platform");
  }
}

}  // namespace

Result<PlacementPlan> plan_placement(const ExecutionDomainOptions& options,
                                     const CpuTopology& topology,
                                     const platform::CpuSupport& support) {
  PlacementPlan plan;
  plan.policy = options.on_placement_failure;
  plan.qos = options.qos;
  if (options.qos != ThreadQos::Default && !support.qos) {
    plan.reasons.push_back("thread QoS " + std::string(thread_qos_name(options.qos)) +
                           " is not supported on this platform; workers keep the default");
    plan.qos = ThreadQos::Default;
    ++plan.degradations;
  }
  if (options.placement == PlacementMode::Automatic) {
    return plan;
  }
  const CpuResolution resolution = resolve_cpu_selector(options.cpus, topology);
  plan.requested = resolution.requested;
  plan.resolved = resolution.resolved;
  plan.allowed = topology.allowed();
  plan.reasons.insert(plan.reasons.end(), resolution.reasons.begin(), resolution.reasons.end());
  bool platform_gap = false;
  const std::vector<std::string> problems =
      placement_problems(options, resolution, support, platform_gap);

  plan.mode = options.placement;
  if (!problems.empty()) {
    // The resolution's reasons are already in plan.reasons; a failure status carries them.
    const std::string what = placement_subject(options) + " cannot be honoured: " + join(problems);
    switch (options.on_placement_failure) {
      case CpuFailurePolicy::Fail:
        return Status(platform_gap ? StatusCode::Unimplemented : StatusCode::FailedPrecondition,
                      what + (resolution.reasons.empty() ? std::string()
                                                         : " (" + join(resolution.reasons) + ")"));
      case CpuFailurePolicy::DegradeToPrefer: {
        const bool cpu_prefer = support.cpu_hints && !plan.resolved.empty();
        const bool class_prefer = !support.cpu_hints && support.class_hints &&
                                  options.cpus.core_class != CoreClass::Any &&
                                  topology.has_core_classes();
        plan.mode = cpu_prefer || class_prefer ? PlacementMode::Prefer : PlacementMode::Automatic;
        plan.reasons.push_back(what + "; degraded to " +
                               std::string(placement_mode_name(plan.mode)) + " (DegradeToPrefer)");
        break;
      }
      case CpuFailurePolicy::IgnoreWithWarning:
        plan.mode = PlacementMode::Automatic;
        plan.reasons.push_back(what + "; ignored, running Automatic (IgnoreWithWarning)");
        break;
    }
    ++plan.degradations;
  }
  if (plan.mode == PlacementMode::Prefer && !support.cpu_hints && support.class_hints &&
      options.cpus.core_class != CoreClass::Any) {
    hint_class_as_qos(options, plan);
  }
  return plan;
}

Status plan_memory(const ExecutionDomainOptions& options, const CpuTopology& topology,
                   bool custom_allocator, PlacementPlan& plan) {
  MemoryPlan& memory = plan.memory;
  memory = MemoryPlan{};
  const NumaPlacement& hint = options.memory;
  memory.metrics.policy = hint.policy;
  memory.metrics.on_failure = hint.on_failure;
  if (hint.policy == NumaPolicy::Any) {
    return {};
  }
  std::vector<std::int32_t> nodes = hint.nodes;
  if (hint.policy == NumaPolicy::FollowDomain) {
    for (const std::uint32_t id : plan.resolved) {
      const LogicalCpu* cpu = topology.find(id);
      if (cpu != nullptr && cpu->numa_node >= 0) {
        nodes.push_back(cpu->numa_node);
      }
    }
    std::sort(nodes.begin(), nodes.end());
    nodes.erase(std::unique(nodes.begin(), nodes.end()), nodes.end());
  }
  memory.metrics.requested = nodes;
  bool platform_gap = false;
  std::string problem = numa_problem(nodes, platform_gap);
  if (problem.empty() && custom_allocator) {
    problem = "the engine has a custom Allocator, which cannot place memory on NUMA nodes";
  }
  if (problem.empty()) {
    memory.pools = {hint.policy, std::move(nodes), hint.on_failure};
    memory.metrics.effective_binding = numa_binding(hint.on_failure);
    return {};
  }
  const std::string what = "memory hint of execution domain '" + options.name + "' (" +
                           std::string(numa_policy_name(hint.policy)) + ", node(s) " +
                           numa_nodes_text(memory.metrics.requested) +
                           ") cannot be honoured: " + problem;
  switch (hint.on_failure) {
    case NumaFailurePolicy::Fail:
      return {platform_gap ? StatusCode::Unimplemented : StatusCode::FailedPrecondition, what};
    case NumaFailurePolicy::DegradeToPrefer:
      memory.metrics.reasons.push_back(what + "; degraded to Any (DegradeToPrefer)");
      break;
    case NumaFailurePolicy::IgnoreWithWarning:
      memory.metrics.reasons.push_back(what + "; ignored, running Any (IgnoreWithWarning)");
      break;
  }
  memory.metrics.degradations = 1;
  return {};
}

}  // namespace detail
}  // namespace fe
