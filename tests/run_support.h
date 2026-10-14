// Helpers for Run Plan tests: one-step phase graphs, a passthrough graph, scratch
// directories and plan building.
#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"

namespace fe_test {

constexpr std::int64_t kMs = 1'000'000;

// A unique directory under the system temporary directory, removed on destruction.
class ScratchDir {
 public:
  ScratchDir() {
    static std::atomic<int> counter{0};
    const auto stamp = std::chrono::steady_clock::now().time_since_epoch().count();
    // Test processes run in parallel and the counter starts at 0 in each, so two of them can
    // pick the same name at the same clock tick. create_directory() makes the directory only
    // if it does not exist yet: a name that is taken is skipped, never shared (sharing let one
    // test's destructor delete another's files).
    std::error_code error;
    do {
      path_ = std::filesystem::temp_directory_path() /
              ("fe-run-test-" + std::to_string(stamp) + "-" + std::to_string(counter.fetch_add(1)));
    } while (!std::filesystem::create_directory(path_, error) && !error);
    REQUIRE_MESSAGE(!error, "cannot create " << path_.string() << ": " << error.message());
  }
  ScratchDir(const ScratchDir&) = delete;
  ScratchDir& operator=(const ScratchDir&) = delete;
  ScratchDir(ScratchDir&&) = delete;
  ScratchDir& operator=(ScratchDir&&) = delete;
  ~ScratchDir() {
    std::error_code error;
    std::filesystem::remove_all(path_, error);
  }

  std::string path() const { return path_.string(); }
  // Regular files below the directory (recursively).
  std::vector<std::string> files() const {
    std::vector<std::string> result;
    std::error_code error;
    for (auto it = std::filesystem::recursive_directory_iterator(path_, error);
         !error && it != std::filesystem::recursive_directory_iterator(); it.increment(error)) {
      if (it->is_regular_file()) {
        result.push_back(it->path().string());
      }
    }
    return result;
  }

 private:
  std::filesystem::path path_;
};

inline bool file_exists(const std::string& path) {
  std::error_code error;
  return std::filesystem::exists(path, error);
}

inline void write_file(const std::string& path, const std::string& content) {
  std::FILE* file = std::fopen(path.c_str(), "wb");
  REQUIRE(file != nullptr);
  REQUIRE(std::fwrite(content.data(), 1, content.size(), file) == content.size());
  REQUIRE(std::fclose(file) == 0);
}

inline std::string read_file(const std::string& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");
  if (file == nullptr) {
    return {};
  }
  std::string content;
  char buffer[256];
  std::size_t read = 0;
  while ((read = std::fread(buffer, 1, sizeof(buffer), file)) > 0) {
    content.append(buffer, read);
  }
  (void)std::fclose(file);
  return content;
}

// What a step node does in a phase; it gets the activation context.
using StepFn = std::function<fe::Status(fe::ProcessContext&)>;

// Registers a source type without ports: its first activation runs `step`, then it ends.
inline void add_step_type(fe::NodeRegistry& registry, const std::string& type_id, StepFn step,
                          NodeHooks hooks = {}, bool repeatable = true) {
  fe::NodeDescriptor descriptor = describe(type_id, {}, {});
  descriptor.repeatable = repeatable;
  hooks.process = [step = std::move(step)](fe::ProcessContext& ctx) {
    const fe::Status status = step ? step(ctx) : fe::Status();
    ctx.source_done();
    return status;
  };
  add_type(registry, descriptor, hooks);
}

// Registers a source type with output "out": its first activation runs `step` (which may
// emit on port 0), then it ends.
inline void add_emitter_type(fe::NodeRegistry& registry, const std::string& type_id, StepFn step) {
  NodeHooks hooks;
  hooks.process = [step = std::move(step)](fe::ProcessContext& ctx) {
    const fe::Status status = step(ctx);
    ctx.source_done();
    return status;
  };
  add_type(registry, describe(type_id, {}, {"out"}), hooks);
}

// One node "step" of `type_id`.
inline fe::GraphRevision step_graph(const fe::NodeRegistry& registry, const std::string& name,
                                    const std::string& type_id, fe::NodeOptions options = {}) {
  fe::GraphBuilder builder(name, registry);
  builder.add_node("step", type_id, std::move(options));
  return build(builder);
}

// Node "emit" of an emitter type, its output collected as graph output "out".
inline fe::GraphRevision emitter_graph(const fe::NodeRegistry& registry, const std::string& name,
                                       const std::string& type_id) {
  fe::GraphBuilder builder(name, registry);
  builder.add_node("emit", type_id).add_output("out", {"emit", "out"});
  return build(builder);
}

// Graph input "in" -> node "sink" of `type_id` (one input "in", no output).
inline fe::GraphRevision sink_graph(const fe::NodeRegistry& registry, const std::string& name,
                                    const std::string& type_id) {
  fe::GraphBuilder builder(name, registry);
  builder.add_node("sink", type_id).add_input("in", {"sink", "in"});
  return build(builder);
}

inline fe::RunPlan build_plan(const fe::RunPlanBuilder& builder) {
  fe::Result<fe::RunPlan> plan = builder.build();
  INFO(plan.status().to_string());
  REQUIRE(plan.ok());
  return std::move(plan).value();
}

inline fe::EngineOptions artifact_engine(const ScratchDir& dir) {
  fe::EngineOptions options;
  options.artifact_directory = dir.path();
  options.default_domain_workers = 2;
  return options;
}

inline fe::PlanRunResult run_to_end(fe::Engine& engine, const fe::RunPlan& plan,
                                    fe::RunRequest request = {}) {
  fe::Result<fe::PlanRunResult> result = engine.run_plan(plan, std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  return std::move(result).value();
}

inline fe::PhaseState state_of(const fe::PlanRunResult& result, fe::PhaseKind kind) {
  const fe::PhaseResult* phase = result.phase(kind);
  REQUIRE(phase != nullptr);
  return phase->state;
}

// Kinds of the recorded events of phase `kind` (all phases when kind is not given).
inline std::vector<fe::RunEventKind> event_kinds(const std::vector<fe::RunEvent>& events) {
  std::vector<fe::RunEventKind> kinds;
  kinds.reserve(events.size());
  for (const fe::RunEvent& event : events) {
    kinds.push_back(event.kind);
  }
  return kinds;
}

inline std::size_t count_events(const std::vector<fe::RunEvent>& events, fe::RunEventKind kind,
                                fe::PhaseKind phase) {
  std::size_t count = 0;
  for (const fe::RunEvent& event : events) {
    if (event.kind == kind && event.phase == phase) {
      ++count;
    }
  }
  return count;
}

// Blocks the calling activation until its phase is canceled (or `gate` opens).
inline fe::Status block_until_cancelled(fe::ProcessContext& ctx) {
  while (!ctx.cancelled() && !ctx.phase().cancelled()) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  return {fe::StatusCode::Cancelled, "observed cancel"};
}

}  // namespace fe_test
