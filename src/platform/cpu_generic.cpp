// Platforms without a topology or affinity API: a CPU count, no binding, no QoS, no thread
// names.
#include <algorithm>
#include <cstdint>
#include <string>
#include <thread>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/status.h"

#include "platform/cpu.h"

namespace fe::platform {

CpuSupport cpu_support() noexcept {
  return {};
}

CpuTopology discover_cpu_topology() {
  CpuTopology topology;
  topology.source = "generic";
  topology.notes.emplace_back("no topology API on this platform: each CPU counts as a core");
  const unsigned count = std::max(1U, std::thread::hardware_concurrency());
  for (std::uint32_t id = 0; id < count; ++id) {
    LogicalCpu cpu;
    cpu.id = id;
    cpu.core = id;
    topology.cpus.push_back(cpu);
  }
  return topology;
}

Status bind_current_thread(const std::vector<std::uint32_t>& /*cpus*/, std::uint32_t /*worker*/) {
  return {StatusCode::Unimplemented, "this platform cannot bind threads to CPUs"};
}

std::string hint_current_thread(const std::vector<std::uint32_t>& /*cpus*/,
                                std::uint32_t /*worker*/) {
  return "this platform has no CPU placement hints";
}

Status unbind_current_thread(const std::vector<std::uint32_t>& /*cpus*/) {
  return {};
}

std::vector<std::uint32_t> current_thread_affinity() {
  return {};
}

std::int32_t current_cpu() noexcept {
  return -1;
}

ThreadQos apply_current_thread_qos(ThreadQos /*qos*/, std::string& /*note*/) {
  return ThreadQos::Default;
}

bool set_current_thread_name(const std::string& /*name*/) noexcept {
  return false;
}

}  // namespace fe::platform
