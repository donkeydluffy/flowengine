// Linux/Android topology from sysfs and procfs below a root directory. Plain file reading,
// compiled on every platform so fixtures can be parsed anywhere.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/cpu.h"

#include "platform/cpu.h"

namespace fe::platform {
namespace {

using CpuList = std::vector<std::uint32_t>;

class SysReader {
 public:
  explicit SysReader(std::string root) : root_(std::move(root)) {
    while (root_.size() > 1 && root_.back() == '/') {
      root_.pop_back();
    }
    if (root_ == "/") {
      root_.clear();
    }
  }

  // Contents of `<root>/<path>` without surrounding whitespace; nullopt when unreadable.
  std::optional<std::string> text(const std::string& path) const {
    std::ifstream in(root_ + "/" + path);
    if (!in) {
      return std::nullopt;
    }
    std::ostringstream buffer;
    buffer << in.rdbuf();
    std::string value = buffer.str();
    while (!value.empty() &&
           (value.back() == '\n' || value.back() == ' ' || value.back() == '\r')) {
      value.pop_back();
    }
    return value;
  }

  std::optional<CpuList> list(const std::string& path) const {
    const std::optional<std::string> value = text(path);
    if (!value.has_value()) {
      return std::nullopt;
    }
    Result<CpuList> parsed = parse_cpu_list(*value);
    if (!parsed.ok()) {
      return std::nullopt;
    }
    return std::move(parsed).value();
  }

  std::optional<std::int64_t> number(const std::string& path) const {
    const std::optional<std::string> value = text(path);
    if (!value.has_value()) {
      return std::nullopt;
    }
    std::int64_t out = 0;
    std::istringstream in(*value);
    if (!(in >> out)) {
      return std::nullopt;
    }
    return out;
  }

 private:
  std::string root_;
};

std::string cpu_dir(std::uint32_t id) {
  return "sys/devices/system/cpu/cpu" + std::to_string(id);
}

// Index of `key` in `keys`, appending it when new (assigns dense indices in first-seen order).
std::uint32_t intern(std::map<std::uint32_t, std::uint32_t>& keys, std::uint32_t key) {
  return keys.emplace(key, static_cast<std::uint32_t>(keys.size())).first->second;
}

struct CgroupPaths {
  std::optional<std::string> v1;  // the cpuset controller's hierarchy
  std::optional<std::string> v2;  // the unified hierarchy
};

// Parses proc/self/cgroup lines "hierarchy-ID:controller-list:cgroup-path".
CgroupPaths parse_cgroups(const std::string& text) {
  CgroupPaths paths;
  std::istringstream lines(text);
  std::string line;
  while (std::getline(lines, line)) {
    const std::size_t first = line.find(':');
    const std::size_t second = first == std::string::npos ? first : line.find(':', first + 1);
    if (second == std::string::npos) {
      continue;
    }
    const std::string controllers = line.substr(first + 1, second - first - 1);
    std::string path = line.substr(second + 1);
    if (line.compare(0, first, "0") == 0 && controllers.empty()) {
      paths.v2 = path;
    }
    std::istringstream names(controllers);
    std::string name;
    while (std::getline(names, name, ',')) {
      if (name == "cpuset") {
        paths.v1 = path;
      }
    }
  }
  return paths;
}

// The first non-empty CPU list among `files` in `base` + `path` or, as a container's own
// cgroup directory may not be visible (its cgroup is mounted as the root), in the nearest
// ancestor directory that has one.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): path below base, as written.
std::optional<CpuList> find_cpuset(const SysReader& sys, std::string path, const std::string& base,
                                   const std::vector<std::string>& files) {
  for (;;) {
    while (path.size() > 1 && path.back() == '/') {
      path.pop_back();
    }
    std::string dir = base;
    dir += path == "/" ? std::string() : path;
    dir += '/';
    for (const std::string& file : files) {
      std::optional<CpuList> cpus = sys.list(dir + file);
      if (cpus.has_value() && !cpus->empty()) {
        return cpus;
      }
    }
    if (path.empty() || path == "/") {
      return std::nullopt;
    }
    const std::size_t slash = path.rfind('/');
    path = slash == 0 || slash == std::string::npos ? "/" : path.substr(0, slash);
  }
}

// The cgroup cpuset of the process, or nullopt when there is none / it cannot be read.
std::optional<CpuList> read_cpuset(const SysReader& sys, std::vector<std::string>& notes) {
  const std::optional<std::string> cgroups = sys.text("proc/self/cgroup");
  if (!cgroups.has_value()) {
    notes.emplace_back("proc/self/cgroup is unreadable: cgroup cpuset limits are not known");
    return std::nullopt;
  }
  const CgroupPaths paths = parse_cgroups(*cgroups);
  std::optional<CpuList> cpus;
  if (paths.v1.has_value()) {
    cpus = find_cpuset(sys, *paths.v1, "sys/fs/cgroup/cpuset",
                       {"cpuset.effective_cpus", "cpuset.cpus"});
  }
  if (!cpus.has_value() && paths.v2.has_value()) {
    cpus = find_cpuset(sys, *paths.v2, "sys/fs/cgroup", {"cpuset.cpus.effective", "cpuset.cpus"});
  }
  if (!cpus.has_value()) {
    notes.emplace_back("no cgroup cpuset is visible: cgroup cpuset limits are not known");
  }
  return cpus;
}

// Dense indices of cores, packages and cache groups, and what could not be read.
struct Interning {
  std::map<std::uint32_t, std::uint32_t> cores;
  std::map<std::uint32_t, std::uint32_t> packages;
  std::map<std::uint32_t, std::uint32_t> llcs;
  bool missing_topology = false;
  bool missing_cache = false;
};

// CPUs sharing the last-level cache of `dir` (the highest-level data or unified cache).
std::optional<CpuList> last_level_cache(const SysReader& sys, const std::string& dir) {
  std::int64_t best_level = 0;
  std::optional<CpuList> shared;
  for (int index = 0; index < 16; ++index) {
    const std::string cache = dir + "/cache/index" + std::to_string(index);
    const std::optional<std::int64_t> level = sys.number(cache + "/level");
    if (!level.has_value()) {
      break;
    }
    if (sys.text(cache + "/type").value_or("Unified") == "Instruction" || *level <= best_level) {
      continue;
    }
    std::optional<CpuList> list = sys.list(cache + "/shared_cpu_list");
    if (list.has_value() && !list->empty()) {
      best_level = *level;
      shared = std::move(list);
    }
  }
  return shared;
}

// cpuN's core, package and cache group.
void read_cpu(const SysReader& sys, LogicalCpu& cpu, Interning& interning) {
  const std::string dir = cpu_dir(cpu.id);
  std::optional<CpuList> siblings = sys.list(dir + "/topology/thread_siblings_list");
  if (!siblings.has_value()) {
    siblings = sys.list(dir + "/topology/core_cpus_list");
  }
  if (!siblings.has_value() || siblings->empty()) {
    interning.missing_topology = interning.missing_topology || cpu.online;
    siblings = CpuList{cpu.id};
  }
  cpu.core = intern(interning.cores, siblings->front());
  const std::int64_t package = sys.number(dir + "/topology/physical_package_id").value_or(0);
  cpu.package = intern(interning.packages, package < 0 ? 0 : static_cast<std::uint32_t>(package));
  if (const std::optional<CpuList> shared = last_level_cache(sys, dir)) {
    cpu.llc = static_cast<std::int32_t>(intern(interning.llcs, shared->front()));
  } else {
    interning.missing_cache = interning.missing_cache || cpu.online;
  }
}

LogicalCpu* find_cpu(CpuTopology& topology, std::uint32_t id) {
  const auto it =
      std::lower_bound(topology.cpus.begin(), topology.cpus.end(), id,
                       [](const LogicalCpu& cpu, std::uint32_t value) { return cpu.id < value; });
  return it != topology.cpus.end() && it->id == id ? &*it : nullptr;
}

void read_numa(const SysReader& sys, CpuTopology& topology) {
  const std::optional<CpuList> nodes = sys.list("sys/devices/system/node/online");
  if (!nodes.has_value()) {
    topology.notes.emplace_back("no NUMA information");
    return;
  }
  for (const std::uint32_t node : *nodes) {
    const std::optional<CpuList> cpus =
        sys.list("sys/devices/system/node/node" + std::to_string(node) + "/cpulist");
    for (const std::uint32_t id : cpus.value_or(CpuList{})) {
      if (LogicalCpu* cpu = find_cpu(topology, id)) {
        cpu->numa_node = static_cast<std::int32_t>(node);
      }
    }
  }
}

// Core classes: Intel hybrid PMU devices, else ARM capacities (below half of the largest
// capacity counts as Efficiency).
void read_core_classes(const SysReader& sys, CpuTopology& topology) {
  const std::optional<CpuList> p_cores = sys.list("sys/devices/cpu_core/cpus");
  const std::optional<CpuList> e_cores = sys.list("sys/devices/cpu_atom/cpus");
  if (p_cores.has_value() && e_cores.has_value()) {
    for (LogicalCpu& cpu : topology.cpus) {
      if (std::binary_search(p_cores->begin(), p_cores->end(), cpu.id)) {
        cpu.core_class = CoreClass::Performance;
      } else if (std::binary_search(e_cores->begin(), e_cores->end(), cpu.id)) {
        cpu.core_class = CoreClass::Efficiency;
      }
    }
    return;
  }
  std::map<std::uint32_t, std::int64_t> capacity;
  for (const LogicalCpu& cpu : topology.cpus) {
    if (const std::optional<std::int64_t> value = sys.number(cpu_dir(cpu.id) + "/cpu_capacity")) {
      capacity[cpu.id] = *value;
    }
  }
  if (capacity.empty()) {
    return;
  }
  const auto [low, high] =
      std::minmax_element(capacity.begin(), capacity.end(),
                          [](const auto& a, const auto& b) { return a.second < b.second; });
  if (low->second == high->second) {
    return;
  }
  const std::int64_t max_capacity = high->second;
  for (const auto& [id, value] : capacity) {
    find_cpu(topology, id)->core_class =
        value * 2 < max_capacity ? CoreClass::Efficiency : CoreClass::Performance;
  }
}

void apply_limits(const SysReader& sys, const CpuList* affinity, CpuTopology& topology) {
  if (const std::optional<CpuList> cpuset = read_cpuset(sys, topology.notes)) {
    bool limited = false;
    for (LogicalCpu& cpu : topology.cpus) {
      cpu.in_cpuset = std::binary_search(cpuset->begin(), cpuset->end(), cpu.id);
      limited = limited || (cpu.online && !cpu.in_cpuset);
    }
    if (limited) {
      topology.notes.push_back("cgroup cpuset limits the process to CPUs " +
                               format_cpu_list(*cpuset));
    }
  }
  if (affinity != nullptr) {
    for (LogicalCpu& cpu : topology.cpus) {
      cpu.in_affinity_mask = std::binary_search(affinity->begin(), affinity->end(), cpu.id);
    }
    const bool limited = std::any_of(topology.cpus.begin(), topology.cpus.end(),
                                     [](const LogicalCpu& c) { return !c.in_affinity_mask; });
    if (limited) {
      topology.notes.push_back("the process affinity mask is " + format_cpu_list(*affinity));
    }
  }
}

// IDs of every CPU (possible, else present, else online).
std::optional<CpuList> read_ids(const SysReader& sys, const std::optional<CpuList>& online) {
  std::optional<CpuList> ids = sys.list("sys/devices/system/cpu/possible");
  if (!ids.has_value()) {
    ids = sys.list("sys/devices/system/cpu/present");
  }
  if (!ids.has_value()) {
    ids = online;
  }
  if (!ids.has_value() || ids->empty()) {
    return std::nullopt;
  }
  return ids;
}

}  // namespace

CpuTopology read_linux_topology(const std::string& root, const CpuList* affinity) {
  const SysReader sys(root);
  CpuTopology topology;
  topology.source = "linux-sysfs";
  const std::optional<CpuList> online = sys.list("sys/devices/system/cpu/online");
  std::optional<CpuList> ids = read_ids(sys, online);
  if (!ids.has_value()) {
    topology.notes.emplace_back("sys/devices/system/cpu lists no CPUs");
    if (affinity == nullptr) {
      return topology;
    }
    ids = *affinity;
  }
  if (!online.has_value()) {
    topology.notes.emplace_back("the online CPU list is unreadable: every CPU counts as online");
  }
  Interning interning;
  for (const std::uint32_t id : *ids) {
    LogicalCpu cpu;
    cpu.id = id;
    cpu.online = !online.has_value() || std::binary_search(online->begin(), online->end(), id);
    read_cpu(sys, cpu, interning);
    topology.cpus.push_back(cpu);
  }
  if (interning.missing_topology) {
    topology.notes.emplace_back("SMT siblings are unknown for some CPUs: each counts as a core");
  }
  if (interning.missing_cache) {
    topology.notes.emplace_back("last-level cache groups are unknown for some CPUs");
  }
  read_numa(sys, topology);
  read_core_classes(sys, topology);
  apply_limits(sys, affinity, topology);
  return topology;
}

}  // namespace fe::platform
