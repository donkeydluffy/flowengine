// CPU topology discovery (FR-CPU-001): the Linux sysfs/procfs parser on synthetic trees
// (runs on every host), CPU list syntax, and the live topology of this machine.
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <string>
#include <system_error>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/engine.h"

#include "doctest/doctest.h"
#include "platform/cpu.h"

namespace {

using CpuList = std::vector<std::uint32_t>;

// A fixture root below the system temporary directory, removed on destruction.
class SysTree {
 public:
  explicit SysTree(const std::string& name)
      : root_(std::filesystem::temp_directory_path() / ("fe-cpu-" + name)) {
    std::error_code error;
    std::filesystem::remove_all(root_, error);
    std::filesystem::create_directories(root_);
  }
  SysTree(const SysTree&) = delete;
  SysTree& operator=(const SysTree&) = delete;
  SysTree(SysTree&&) = delete;
  SysTree& operator=(SysTree&&) = delete;
  ~SysTree() {
    std::error_code error;
    std::filesystem::remove_all(root_, error);
  }

  void write(const std::string& path, const std::string& text) const {
    const std::filesystem::path file = root_ / path;
    std::filesystem::create_directories(file.parent_path());
    std::ofstream(file) << text << "\n";
  }

  // cpuN with its SMT siblings, package and last-level cache (index0 = L1d, index1 = L1i,
  // index2 = L2 private, index3 = L3 shared by `llc`).
  void cpu(std::uint32_t id, const std::string& siblings, int package,
           const std::string& llc) const {
    const std::string dir = "sys/devices/system/cpu/cpu" + std::to_string(id);
    write(dir + "/topology/thread_siblings_list", siblings);
    write(dir + "/topology/physical_package_id", std::to_string(package));
    write(dir + "/cache/index0/level", "1");
    write(dir + "/cache/index0/type", "Data");
    write(dir + "/cache/index0/shared_cpu_list", siblings);
    write(dir + "/cache/index1/level", "1");
    write(dir + "/cache/index1/type", "Instruction");
    write(dir + "/cache/index1/shared_cpu_list", siblings);
    write(dir + "/cache/index2/level", "2");
    write(dir + "/cache/index2/type", "Unified");
    write(dir + "/cache/index2/shared_cpu_list", siblings);
    write(dir + "/cache/index3/level", "3");
    write(dir + "/cache/index3/type", "Unified");
    write(dir + "/cache/index3/shared_cpu_list", llc);
  }

  std::string root() const { return root_.string(); }

 private:
  std::filesystem::path root_;
};

// Two packages x 2 cores x 2 SMT threads, one NUMA node and one L3 per package. Siblings
// are numbered the Intel way: cpu N and N+4 share a core.
void two_socket_smt(const SysTree& tree) {
  tree.write("sys/devices/system/cpu/possible", "0-7");
  tree.write("sys/devices/system/cpu/online", "0-7");
  tree.cpu(0, "0,4", 0, "0-1,4-5");
  tree.cpu(1, "1,5", 0, "0-1,4-5");
  tree.cpu(4, "0,4", 0, "0-1,4-5");
  tree.cpu(5, "1,5", 0, "0-1,4-5");
  tree.cpu(2, "2,6", 1, "2-3,6-7");
  tree.cpu(3, "3,7", 1, "2-3,6-7");
  tree.cpu(6, "2,6", 1, "2-3,6-7");
  tree.cpu(7, "3,7", 1, "2-3,6-7");
  tree.write("sys/devices/system/node/online", "0-1");
  tree.write("sys/devices/system/node/node0/cpulist", "0-1,4-5");
  tree.write("sys/devices/system/node/node1/cpulist", "2-3,6-7");
}

}  // namespace

TEST_CASE("CPU lists parse and format in the Linux cpulist syntax") {
  CHECK(fe::parse_cpu_list("0-3,6").value() == CpuList{0, 1, 2, 3, 6});
  CHECK(fe::parse_cpu_list(" 5, 1-2 \n").value() == CpuList{1, 2, 5});
  CHECK(fe::parse_cpu_list("").value().empty());
  CHECK(fe::parse_cpu_list("3,3,2-3").value() == CpuList{2, 3});
  CHECK(fe::parse_cpu_list("3-1").status().code() == fe::StatusCode::InvalidArgument);
  CHECK(fe::parse_cpu_list("a").status().code() == fe::StatusCode::InvalidArgument);
  CHECK(fe::parse_cpu_list("1,,2").status().code() == fe::StatusCode::InvalidArgument);
  CHECK(fe::parse_cpu_list("99999999").status().code() == fe::StatusCode::InvalidArgument);
  CHECK(fe::format_cpu_list({0, 1, 2, 3, 6}) == "0-3,6");
  CHECK(fe::format_cpu_list({7, 5, 6, 5}) == "5-7");
  CHECK(fe::format_cpu_list({}).empty());
}

TEST_CASE("sysfs: packages, SMT siblings, NUMA nodes and last-level caches") {
  const SysTree tree("smt");
  two_socket_smt(tree);
  const fe::CpuTopology topology = fe::platform::read_linux_topology(tree.root(), nullptr);
  CHECK(topology.source == "linux-sysfs");
  REQUIRE(topology.cpus.size() == 8);
  CHECK(topology.physical_cores() == 4);
  CHECK(topology.has_smt());
  CHECK(topology.has_numa());
  CHECK_FALSE(topology.has_core_classes());
  CHECK(topology.find(0)->core == topology.find(4)->core);
  CHECK(topology.find(0)->core != topology.find(1)->core);
  CHECK(topology.find(0)->package == 0);
  CHECK(topology.find(6)->package == 1);
  CHECK(topology.find(5)->numa_node == 0);
  CHECK(topology.find(7)->numa_node == 1);
  CHECK(topology.find(0)->llc == topology.find(5)->llc);
  CHECK(topology.find(0)->llc != topology.find(2)->llc);
  CHECK(topology.allowed() == CpuList{0, 1, 2, 3, 4, 5, 6, 7});
  // No proc/self/cgroup in the tree: noted, not fatal.
  CHECK(std::any_of(topology.notes.begin(), topology.notes.end(),
                    [](const std::string& n) { return n.find("cgroup") != std::string::npos; }));
}

TEST_CASE("sysfs: offline CPUs, the affinity mask and the cgroup v2 cpuset") {
  const SysTree tree("cgroup2");
  two_socket_smt(tree);
  tree.write("sys/devices/system/cpu/online", "0-6");
  tree.write("proc/self/cgroup", "0::/system.slice/app.service");
  tree.write("sys/fs/cgroup/system.slice/app.service/cpuset.cpus.effective", "0-5");
  const CpuList affinity = {0, 1, 2, 3, 6, 7};
  const fe::CpuTopology topology = fe::platform::read_linux_topology(tree.root(), &affinity);
  CHECK_FALSE(topology.find(7)->online);
  CHECK_FALSE(topology.find(4)->in_affinity_mask);
  CHECK_FALSE(topology.find(6)->in_cpuset);
  CHECK(topology.allowed() == CpuList{0, 1, 2, 3});
  CHECK(std::any_of(topology.notes.begin(), topology.notes.end(), [](const std::string& n) {
    return n == "cgroup cpuset limits the process to CPUs 0-5";
  }));

  // Requested vs Resolved name each cause.
  fe::CpuSelector selector;
  selector.logical_cpus = {3, 4, 6, 7};
  const fe::CpuResolution resolution = fe::resolve_cpu_selector(selector, topology);
  CHECK_FALSE(resolution.satisfied);
  CHECK(resolution.requested == CpuList{3, 4, 6, 7});
  CHECK(resolution.resolved == CpuList{3});
  const auto has = [&resolution](const std::string& text) {
    return std::find(resolution.reasons.begin(), resolution.reasons.end(), text) !=
           resolution.reasons.end();
  };
  CHECK(has("CPU 7 is offline"));
  CHECK(has("CPU 6 is outside the cgroup cpuset"));
  CHECK(has("CPU 4 is outside the process affinity mask"));
}

TEST_CASE("sysfs: a container's cgroup directory that is not visible walks up to the mount") {
  const SysTree tree("cgroup-container");
  two_socket_smt(tree);
  tree.write("proc/self/cgroup", "0::/kubepods/pod1/container");
  tree.write("sys/fs/cgroup/cpuset.cpus.effective", "2-3");
  const fe::CpuTopology topology = fe::platform::read_linux_topology(tree.root(), nullptr);
  CHECK(topology.allowed() == CpuList{2, 3});
}

TEST_CASE("sysfs: cgroup v1 cpuset hierarchy") {
  const SysTree tree("cgroup1");
  two_socket_smt(tree);
  tree.write("proc/self/cgroup",
             "12:memory:/docker/abc\n5:cpu,cpuacct:/docker/abc\n3:cpuset:/docker/abc\n");
  tree.write("sys/fs/cgroup/cpuset/docker/abc/cpuset.effective_cpus", "4-7");
  const fe::CpuTopology topology = fe::platform::read_linux_topology(tree.root(), nullptr);
  CHECK(topology.allowed() == CpuList{4, 5, 6, 7});
}

TEST_CASE("sysfs: core classes from Intel hybrid PMUs and from ARM capacities") {
  SUBCASE("Intel cpu_core / cpu_atom") {
    const SysTree tree("hybrid");
    tree.write("sys/devices/system/cpu/possible", "0-5");
    tree.write("sys/devices/system/cpu/online", "0-5");
    tree.cpu(0, "0-1", 0, "0-5");
    tree.cpu(1, "0-1", 0, "0-5");
    tree.cpu(2, "2-3", 0, "0-5");
    tree.cpu(3, "2-3", 0, "0-5");
    tree.cpu(4, "4", 0, "0-5");
    tree.cpu(5, "5", 0, "0-5");
    tree.write("sys/devices/cpu_core/cpus", "0-3");
    tree.write("sys/devices/cpu_atom/cpus", "4-5");
    const fe::CpuTopology topology = fe::platform::read_linux_topology(tree.root(), nullptr);
    CHECK(topology.has_core_classes());
    CHECK(topology.find(1)->core_class == fe::CoreClass::Performance);
    CHECK(topology.find(4)->core_class == fe::CoreClass::Efficiency);
    CHECK(topology.physical_cores() == 4);
  }
  SUBCASE("ARM big.LITTLE capacities, Android-style missing files") {
    const SysTree tree("biglittle");
    tree.write("sys/devices/system/cpu/possible", "0-7");
    tree.write("sys/devices/system/cpu/online", "0-7");
    for (std::uint32_t id = 0; id < 8; ++id) {
      const std::string dir = "sys/devices/system/cpu/cpu" + std::to_string(id);
      // No topology or cache directories (hidden by SELinux on many devices).
      tree.write(dir + "/cpu_capacity", id < 4 ? "325" : (id < 7 ? "870" : "1024"));
    }
    const fe::CpuTopology topology = fe::platform::read_linux_topology(tree.root(), nullptr);
    CHECK(topology.find(0)->core_class == fe::CoreClass::Efficiency);
    CHECK(topology.find(4)->core_class == fe::CoreClass::Performance);
    CHECK(topology.find(7)->core_class == fe::CoreClass::Performance);
    CHECK(topology.physical_cores() == 8);  // each CPU counts as a core
    CHECK(topology.find(0)->llc == -1);
    CHECK_FALSE(topology.has_numa());
    CHECK(topology.notes.size() >= 3);  // SMT, caches, NUMA (and cgroup)
  }
}

TEST_CASE("sysfs: an empty tree falls back to the affinity mask") {
  const SysTree tree("empty");
  const CpuList affinity = {0, 1};
  const fe::CpuTopology topology = fe::platform::read_linux_topology(tree.root(), &affinity);
  CHECK(topology.allowed() == CpuList{0, 1});
  CHECK_FALSE(topology.notes.empty());
  CHECK(fe::platform::read_linux_topology(tree.root(), nullptr).cpus.empty());
}

TEST_CASE("the live topology is consistent with the capability query") {
  const fe::CpuTopology topology = fe::cpu_topology();
  REQUIRE_FALSE(topology.cpus.empty());
  CHECK_FALSE(topology.allowed().empty());
  CHECK(topology.physical_cores() >= 1);
  CHECK(topology.physical_cores() <= topology.cpus.size());
  CHECK(fe::engine_capabilities().cpu_topology == (topology.source != "generic"));
  for (std::size_t i = 1; i < topology.cpus.size(); ++i) {
    CHECK(topology.cpus[i - 1].id < topology.cpus[i].id);
  }
  MESSAGE("topology source " << topology.source << ": " << topology.cpus.size() << " logical CPUs, "
                             << topology.physical_cores() << " cores, allowed "
                             << fe::format_cpu_list(topology.allowed()));
}
