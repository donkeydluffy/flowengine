// Minimal per-platform example (PRD §21.1, §24.1 #1): builds a multi-input / multi-output
// graph from the reference nodes, runs it as SingleShot and FiniteBatch, prints the
// platform's capability query, and exits non-zero if anything is off. Needs only fe_core
// and fe_reference_nodes (no optional module).
//
//   source (counter) --> fanout --a--> passthrough --> add.a
//                              \--b------------------> add.b --> sink, graph output "sum"
//
// The same graph is described in basic_graph.json for the flowengine CLI.
#include <cstdint>
#include <iostream>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/flowengine.h"
#include "flowengine/reference_nodes.h"

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

namespace {

constexpr std::int64_t kCount = 5;
constexpr std::int64_t kStart = 1;
constexpr std::int64_t kPayloadBytes = 4096;

const char* platform_name() {
#ifdef _WIN32
  return "Windows";
#elif defined(__ANDROID__)
  return "Android";
#elif defined(__APPLE__) && TARGET_OS_SIMULATOR
  return "iOS Simulator";
#elif defined(__APPLE__) && TARGET_OS_IPHONE
  return "iOS";
#elif defined(__APPLE__)
  return "macOS";
#elif defined(__linux__)
  return "Linux";
#else
  return "unknown";
#endif
}

const char* arch_name() {
#if defined(__aarch64__) || defined(_M_ARM64)
  return "arm64";
#elif defined(__x86_64__) || defined(_M_X64)
  return "x86_64";
#elif defined(__arm__) || defined(_M_ARM)
  return "arm";
#elif defined(__i386__) || defined(_M_IX86)
  return "x86";
#else
  return "unknown";
#endif
}

const char* support(bool supported) {
  return supported ? "supported" : "unsupported";
}

fe::Result<fe::GraphRevision> build_graph(const fe::NodeRegistry& registry) {
  fe::NodeOptions source;
  source.config.set("count", fe::ParamValue{kCount})
      .set("start", fe::ParamValue{kStart})
      .set("payload_bytes", fe::ParamValue{kPayloadBytes});
  fe::GraphBuilder builder("basic_graph", registry);
  builder.add_node("source", std::string(fe::reference_nodes::kCounterSource), source)
      .add_node("fanout", std::string(fe::reference_nodes::kFanout))
      .add_node("pass", std::string(fe::reference_nodes::kPassthrough))
      .add_node("add", std::string(fe::reference_nodes::kAdd))
      .add_node("sink", std::string(fe::reference_nodes::kNullSink))
      .connect({"source", "out"}, {"fanout", "in"})
      .connect({"fanout", "a"}, {"pass", "in"})
      .connect({"pass", "out"}, {"add", "a"})
      .connect({"fanout", "b"}, {"add", "b"})
      .connect({"add", "out"}, {"sink", "in"})
      .add_output("sum", {"add", "out"});
  return builder.build();
}

// Every output packet i must carry 2 * (start + i).
bool check_sums(const char* mode, const std::vector<fe::PacketRef>& packets) {
  std::cout << mode << ": " << packets.size() << " outputs [";
  bool ok = packets.size() == static_cast<std::size_t>(kCount);
  for (std::size_t i = 0; i < packets.size(); ++i) {
    const auto* value = packets[i]->metadata().get<std::int64_t>(fe::reference_nodes::kValueKey);
    const std::int64_t expected = 2 * (kStart + static_cast<std::int64_t>(i));
    ok = ok && value != nullptr && *value == expected;
    std::cout << (i == 0 ? "" : ", ") << (value != nullptr ? *value : -1);
  }
  std::cout << "] " << (ok ? "ok" : "MISMATCH") << "\n";
  return ok;
}

int run() {
  std::cout << "FlowEngine basic_graph example (API " << fe::kApiVersionMajor << "."
            << fe::kApiVersionMinor << "." << fe::kApiVersionPatch << ")\n"
            << "platform: " << platform_name() << " " << arch_name() << "\n";

  fe::NodeRegistry registry;
  const fe::Status registered = fe::reference_nodes::register_all(registry);
  if (!registered.ok()) {
    std::cout << "register: " << registered.to_string() << "\n";
    return 1;
  }

  fe::CopyStats copies;
  fe::EngineOptions options;
  options.hooks.copy_stats = &copies;
  auto engine = fe::Engine::create(options);
  if (!engine.ok()) {
    std::cout << "engine: " << engine.status().to_string() << "\n";
    return 1;
  }
  const fe::EngineCapabilities caps = (*engine)->capabilities();
  std::cout << "capabilities: placement automatic=" << support(caps.placement_automatic)
            << " prefer=" << support(caps.placement_prefer)
            << " restrict=" << support(caps.placement_restrict)
            << " cpu_metrics=" << support(caps.cpu_metrics) << "\n";

  // A Restrict placement request must be reported, never silently ignored (PRD §21.1).
  fe::EngineOptions restricted;
  fe::ExecutionDomainOptions pinned;
  pinned.name = "pinned";
  pinned.placement = fe::PlacementMode::Restrict;  // every allowed CPU, Fail policy
  restricted.domains.push_back(std::move(pinned));
  auto refused = fe::Engine::create(std::move(restricted));
  std::cout << "restrict placement request: "
            << (refused.ok() ? std::string("accepted") : refused.status().to_string()) << "\n";
  if (refused.ok() != caps.placement_restrict) {
    return 1;
  }

  auto graph = build_graph(registry);
  if (!graph.ok()) {
    std::cout << "graph: " << graph.status().to_string() << "\n";
    return 1;
  }

  auto single = (*engine)->run_single_shot(*graph, {});
  if (!single.ok()) {
    std::cout << "single-shot: " << single.status().to_string() << "\n";
    return 1;
  }
  bool ok = check_sums("single-shot", single->outputs["sum"]);

  auto instance = (*engine)->instantiate(*graph);
  if (!instance.ok()) {
    std::cout << "instantiate: " << instance.status().to_string() << "\n";
    return 1;
  }
  fe::RunOptions batch;
  batch.mode = fe::RunMode::FiniteBatch;
  auto finite = (*instance)->run_finite_batch(std::move(batch));
  if (!finite.ok() || !finite->status.ok()) {
    std::cout << "finite-batch: "
              << (finite.ok() ? finite->status.to_string() : finite.status().to_string()) << "\n";
    return 1;
  }
  ok = check_sums("finite-batch", finite->outputs["sum"]) && ok;

  // The fan-out shares one packet (and its payload) between both branches.
  const fe::CopyStatsSnapshot snapshot = copies.snapshot();
  std::cout << "payload copies: " << snapshot.copies << "\n";
  ok = ok && snapshot.copies == 0;

  std::cout << (ok ? "OK" : "FAILED") << "\n" << std::flush;
  return ok ? 0 : 1;
}

}  // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): an allocation failure may terminate the example.
int main() {
  return run();
}
