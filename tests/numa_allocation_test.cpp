// NUMA-aware allocation (D5; FR-DATA-012, PRD §12.3 Memory/NUMA Hints, FR-CPU-004/005
// vocabulary): BufferPoolOptions::numa and ExecutionDomainOptions::memory. Every host checks
// the outcome its platform must give: macOS/iOS/Android refuse (Fail) or degrade explicitly; a
// Linux container whose seccomp profile or kernel refuses NUMA calls does the same; a host
// where the OS accepts them places blocks and verifies the node, and with two or more nodes
// asserts Effective == Requested on each (skipped with a printed reason otherwise).
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <fstream>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "platform/numa.h"
#include "test_support.h"

#ifdef _WIN32
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>
#endif

namespace {

using Nodes = std::vector<std::int32_t>;

bool mentions(const std::vector<std::string>& lines, const std::string& text) {
  return std::any_of(lines.begin(), lines.end(), [&text](const std::string& line) {
    return line.find(text) != std::string::npos;
  });
}

// The platform has a placement API and the OS accepts NUMA calls in this process.
bool placement_works() {
  const fe::platform::NumaSupport support = fe::platform::numa_support();
  return support.api && support.error == 0;
}

// The NUMA nodes the OS reports online (Linux sysfs; empty elsewhere or when absent).
Nodes online_nodes() {
  Nodes nodes;
#if defined(__linux__) && !defined(__ANDROID__)
  std::ifstream file("/sys/devices/system/node/online");
  std::string list;
  if (!std::getline(file, list)) {
    return nodes;
  }
  const fe::Result<std::vector<std::uint32_t>> ids = fe::parse_cpu_list(list);
  if (ids.ok()) {
    for (const std::uint32_t id : *ids) {
      nodes.push_back(static_cast<std::int32_t>(id));
    }
  }
#endif
  return nodes;
}

fe::BufferPoolOptions numa_options(fe::NumaPolicy policy, Nodes nodes,
                                   fe::NumaFailurePolicy on_failure,
                                   std::uint32_t preallocate = 0) {
  fe::BufferPoolOptions options;
  options.name = "numa_pool";
  options.size_classes.push_back({64 * 1024, 4, preallocate});
  options.numa = {policy, std::move(nodes), on_failure};
  return options;
}

fe::DomainMetrics domain_metrics(const fe::Engine& engine, const std::string& name) {
  for (const fe::DomainMetrics& metrics : engine.domain_metrics()) {
    if (metrics.name == name) {
      return metrics;
    }
  }
  FAIL("no domain " << name);
  return {};
}

}  // namespace

TEST_CASE("the default policy is Any and reports no NUMA request") {
  const fe::BufferPool pool = fe_test::make_pool(4096, 2);
  const fe::BufferHandle buffer = fe_test::make_filled(pool, 4096);
  const fe::NumaMetrics numa = pool.stats().numa;
  CHECK(numa.policy == fe::NumaPolicy::Any);
  CHECK(numa.requested.empty());
  CHECK(numa.effective_binding == fe::NumaBinding::None);
  CHECK(numa.effective.empty());
  CHECK(numa.mismatched_blocks == 0);
  CHECK(numa.degradations == 0);
  CHECK(numa.reasons.empty());
  CHECK(fe::numa_policy_name(fe::NumaPolicy::FollowDomain) == "FollowDomain");
  CHECK(fe::numa_failure_policy_name(fe::NumaFailurePolicy::DegradeToPrefer) == "DegradeToPrefer");
  CHECK(fe::numa_binding_name(fe::NumaBinding::Bound) == "Bound");
}

TEST_CASE("NUMA requests are validated before anything is placed") {
  const auto code = [](fe::BufferPoolOptions options) {
    return fe::BufferPool::create(std::move(options)).status().code();
  };
  using fe::NumaFailurePolicy;
  using fe::NumaPolicy;
  CHECK(code(numa_options(NumaPolicy::Node, {}, NumaFailurePolicy::Fail)) ==
        fe::StatusCode::InvalidArgument);
  CHECK(code(numa_options(NumaPolicy::Node, {0, 1}, NumaFailurePolicy::Fail)) ==
        fe::StatusCode::InvalidArgument);
  CHECK(code(numa_options(NumaPolicy::Node, {fe::kMaxNumaNode + 1}, NumaFailurePolicy::Fail)) ==
        fe::StatusCode::InvalidArgument);
  CHECK(code(numa_options(NumaPolicy::FollowDomain, {-1}, NumaFailurePolicy::Fail)) ==
        fe::StatusCode::InvalidArgument);
  CHECK(code(numa_options(NumaPolicy::Any, {0}, NumaFailurePolicy::Fail)) ==
        fe::StatusCode::InvalidArgument);
  fe::BufferPoolOptions shared = numa_options(NumaPolicy::Node, {0}, NumaFailurePolicy::Fail);
  shared.memory_domain = fe::MemoryDomain::SharedMemory;
  CHECK(code(shared) == fe::StatusCode::InvalidArgument);
  fe::BufferPoolOptions aligned = numa_options(NumaPolicy::Node, {0}, NumaFailurePolicy::Fail);
  aligned.alignment = 8192;
  CHECK(code(aligned) == fe::StatusCode::InvalidArgument);
  // Duplicates are merged: one node.
  fe::BufferPoolOptions twice =
      numa_options(NumaPolicy::FollowDomain, {0, 0}, NumaFailurePolicy::IgnoreWithWarning);
  const fe::Result<fe::BufferPool> pool = fe::BufferPool::create(std::move(twice));
  REQUIRE(pool.ok());
  CHECK(pool->stats().numa.requested == Nodes{0});
}

TEST_CASE("a request this process cannot honour fails under Fail and degrades otherwise") {
  const fe::platform::NumaSupport support = fe::platform::numa_support();
  if (support.api && support.error == 0) {
    MESSAGE("NUMA placement works here; covered by the placement test case");
    return;
  }
  MESSAGE("NUMA placement unavailable: "
          << (support.api ? "the OS refuses it: " + fe::platform::numa_error_text(support.error)
                          : std::string(support.missing)));
  const fe::StatusCode refusal =
      support.api ? fe::StatusCode::FailedPrecondition : fe::StatusCode::Unimplemented;
  const fe::Result<fe::BufferPool> failed = fe::BufferPool::create(
      numa_options(fe::NumaPolicy::Node, {0}, fe::NumaFailurePolicy::Fail, 1));
  CHECK(failed.status().code() == refusal);
  CHECK(failed.status().message().find("cannot be honoured") != std::string::npos);

  for (const fe::NumaFailurePolicy policy :
       {fe::NumaFailurePolicy::DegradeToPrefer, fe::NumaFailurePolicy::IgnoreWithWarning}) {
    CAPTURE(fe::numa_failure_policy_name(policy));
    fe_test::CapturingLogSink log;
    fe_test::CountingAllocator allocator;
    fe::BufferPoolOptions options = numa_options(fe::NumaPolicy::Node, {0}, policy, 1);
    options.hooks.log_sink = &log;
    options.hooks.allocator = &allocator;
    const fe::Result<fe::BufferPool> pool = fe::BufferPool::create(std::move(options));
    INFO(pool.status().to_string());
    REQUIRE(pool.ok());
    // Runs as Any: the blocks come from the pool's allocator.
    CHECK(allocator.allocations() == 2);  // the pool core and the preallocated block
    const fe::BufferHandle buffer = fe_test::make_filled(*pool, 1024);
    const fe::NumaMetrics numa = pool->stats().numa;
    CHECK(numa.policy == fe::NumaPolicy::Node);
    CHECK(numa.on_failure == policy);
    CHECK(numa.requested == Nodes{0});
    CHECK(numa.effective_binding == fe::NumaBinding::None);
    CHECK(numa.effective.empty());
    CHECK(numa.degradations == 1);
    REQUIRE(numa.reasons.size() == 1);
    CHECK(numa.reasons[0].find(policy == fe::NumaFailurePolicy::DegradeToPrefer
                                   ? "degraded to Any (DegradeToPrefer)"
                                   : "ignored, running Any (IgnoreWithWarning)") !=
          std::string::npos);
    CHECK(mentions(log.messages(), "cannot be honoured"));
  }
}

TEST_CASE("FollowDomain without a domain's nodes goes through the failure policy") {
  const fe::Result<fe::BufferPool> failed = fe::BufferPool::create(
      numa_options(fe::NumaPolicy::FollowDomain, {}, fe::NumaFailurePolicy::Fail));
  REQUIRE_FALSE(failed.ok());
  CHECK(failed.status().code() == (fe::platform::numa_support().api
                                       ? fe::StatusCode::FailedPrecondition
                                       : fe::StatusCode::Unimplemented));
  const fe::Result<fe::BufferPool> pool = fe::BufferPool::create(
      numa_options(fe::NumaPolicy::FollowDomain, {}, fe::NumaFailurePolicy::DegradeToPrefer));
  REQUIRE(pool.ok());
  CHECK(pool->stats().numa.effective_binding == fe::NumaBinding::None);
  CHECK(pool->stats().numa.degradations == 1);
  if (fe::platform::numa_support().api) {
    CHECK(mentions(pool->stats().numa.reasons, "no NUMA node to follow"));
  }
}

TEST_CASE("NUMA placement where the OS accepts it: bound, verified, reported") {
  if (!placement_works()) {
    const fe::platform::NumaSupport support = fe::platform::numa_support();
    MESSAGE("skipped: NUMA placement unavailable here ("
            << (support.api ? fe::platform::numa_error_text(support.error)
                            : std::string(support.missing))
            << ")");
    return;
  }
  // A custom allocator cannot place memory.
  fe_test::CountingAllocator allocator;
  fe::BufferPoolOptions custom =
      numa_options(fe::NumaPolicy::Node, {0}, fe::NumaFailurePolicy::Fail);
  custom.hooks.allocator = &allocator;
  const fe::Result<fe::BufferPool> refused = fe::BufferPool::create(std::move(custom));
  CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(refused.status().message().find("custom Allocator") != std::string::npos);

  Nodes nodes = online_nodes();
#ifdef _WIN32
  ULONG highest = 0;
  if (GetNumaHighestNodeNumber(&highest) != FALSE) {
    for (ULONG n = 0; n <= highest; ++n) {
      nodes.push_back(static_cast<std::int32_t>(n));
    }
  }
#endif
  if (nodes.empty()) {
    MESSAGE("skipped: the OS reports no online NUMA node");
    return;
  }
  // Each node, bound (Fail) and preferred (DegradeToPrefer): Effective == Requested whenever
  // the node can be read.
  for (const std::int32_t node : nodes) {
    for (const fe::NumaFailurePolicy policy :
         {fe::NumaFailurePolicy::Fail, fe::NumaFailurePolicy::DegradeToPrefer}) {
      CAPTURE(node);
      CAPTURE(fe::numa_failure_policy_name(policy));
      const fe::Result<fe::BufferPool> pool =
          fe::BufferPool::create(numa_options(fe::NumaPolicy::Node, {node}, policy, 1));
      INFO(pool.status().to_string());
      REQUIRE(pool.ok());
      fe::Result<fe::WritableLease> lease = pool->acquire(4096);
      INFO(lease.status().to_string());
      REQUIRE(lease.ok());
      const fe::NumaMetrics numa = pool->stats().numa;
      CHECK(numa.requested == Nodes{node});
      CHECK(numa.effective_binding == (policy == fe::NumaFailurePolicy::Fail
                                           ? fe::NumaBinding::Bound
                                           : fe::NumaBinding::Preferred));
      CHECK(numa.degradations == 0);
      if (lease->numa_node() >= 0) {
        CHECK(lease->numa_node() == node);
        CHECK(numa.effective == Nodes{node});
        CHECK(numa.mismatched_blocks == 0);
      } else {
        MESSAGE("node " << node << ": the block's node cannot be read; Effective unverified");
      }
    }
  }
  if (nodes.size() < 2) {
    MESSAGE("multi-node positive path skipped: " << nodes.size()
                                                 << " NUMA node(s) online (needs 2 or more)");
  }
  // A node that is not online: the OS refuses the placement of every block.
  const std::int32_t missing = nodes.back() + 1;
  const fe::Result<fe::BufferPool> fail = fe::BufferPool::create(
      numa_options(fe::NumaPolicy::Node, {missing}, fe::NumaFailurePolicy::Fail));
  REQUIRE(fail.ok());  // nothing preallocated: the failure comes with the first block
  const fe::Result<fe::WritableLease> none = fail->acquire(1024);
  CHECK(none.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(none.status().message().find("NumaFailurePolicy Fail") != std::string::npos);
  CHECK(fail->stats().allocated_blocks == 0);
  CHECK(fail->stats().acquire_failures == 1);
  CHECK(fe::BufferPool::create(
            numa_options(fe::NumaPolicy::Node, {missing}, fe::NumaFailurePolicy::Fail, 1))
            .status()
            .code() == fe::StatusCode::FailedPrecondition);

  const fe::Result<fe::BufferPool> degraded = fe::BufferPool::create(
      numa_options(fe::NumaPolicy::Node, {missing}, fe::NumaFailurePolicy::DegradeToPrefer));
  REQUIRE(degraded.ok());
  REQUIRE(degraded->acquire(1024).ok());
  CHECK(degraded->stats().numa.effective_binding == fe::NumaBinding::Preferred);
  CHECK(degraded->stats().numa.mismatched_blocks >= 1);
  CHECK(mentions(degraded->stats().numa.reasons, "not placed on node(s)"));

  const fe::Result<fe::BufferPool> ignored = fe::BufferPool::create(
      numa_options(fe::NumaPolicy::Node, {missing}, fe::NumaFailurePolicy::IgnoreWithWarning, 1));
  REQUIRE(ignored.ok());
  CHECK(ignored->stats().numa.effective_binding == fe::NumaBinding::None);
  CHECK(ignored->stats().numa.degradations == 1);
  CHECK(mentions(ignored->stats().numa.reasons, "placement stopped (IgnoreWithWarning)"));
}

// ---- Execution domain memory hints ----

TEST_CASE("an execution domain's memory hint is validated with the domain") {
  fe::ExecutionDomainOptions options;
  options.name = "rt";
  options.memory.policy = fe::NumaPolicy::FollowDomain;
  CHECK(fe::validate_execution_domain(options).code() == fe::StatusCode::InvalidArgument);
  options.placement = fe::PlacementMode::Prefer;
  options.cpus.logical_cpus = {0};
  CHECK(fe::validate_execution_domain(options).ok());
  options.memory.nodes = {0};
  CHECK(fe::validate_execution_domain(options).code() == fe::StatusCode::InvalidArgument);
  options.memory = {fe::NumaPolicy::Node, {}, fe::NumaFailurePolicy::Fail};
  CHECK(fe::validate_execution_domain(options).code() == fe::StatusCode::InvalidArgument);
  options.memory.nodes = {1};
  CHECK(fe::validate_execution_domain(options).ok());
}

TEST_CASE("FollowDomain follows the domain's CPUs, or fails or degrades explicitly") {
  const fe::CpuTopology topology = fe::cpu_topology();
  const std::vector<std::uint32_t> allowed = topology.allowed();
  REQUIRE_FALSE(allowed.empty());
  const fe::LogicalCpu* cpu = topology.find(allowed.back());
  REQUIRE(cpu != nullptr);
  const bool honoured = placement_works() && cpu->numa_node >= 0;

  fe::ExecutionDomainOptions domain;
  domain.name = "rt";
  domain.placement = fe::PlacementMode::Prefer;
  domain.cpus.logical_cpus = {allowed.back()};
  // CPU numbers cannot be hinted on macOS/iOS: keep the memory hint the only failure.
  domain.on_placement_failure = fe::CpuFailurePolicy::IgnoreWithWarning;
  domain.memory.policy = fe::NumaPolicy::FollowDomain;

  fe::EngineOptions options;
  options.domains.push_back(domain);
  const fe::Result<std::unique_ptr<fe::Engine>> strict = fe::Engine::create(options);
  if (honoured) {
    CHECK(strict.ok());
  } else {
    CHECK(strict.status().code() == (fe::platform::numa_support().api
                                         ? fe::StatusCode::FailedPrecondition
                                         : fe::StatusCode::Unimplemented));
    CHECK(strict.status().message().find("memory hint of execution domain 'rt'") !=
          std::string::npos);
  }

  fe_test::CapturingLogSink log;
  options.hooks.log_sink = &log;
  options.domains.back().memory.on_failure = fe::NumaFailurePolicy::DegradeToPrefer;
  const auto engine = fe_test::make_engine(options);
  const fe::DomainMetrics m = domain_metrics(*engine, "rt");
  CHECK(m.memory.policy == fe::NumaPolicy::FollowDomain);
  CHECK(m.memory.on_failure == fe::NumaFailurePolicy::DegradeToPrefer);
  CHECK(m.memory.effective.empty());

  // A node of the domain sees the hint in prepare().
  fe::NodeRegistry registry;
  std::mutex mutex;
  fe::NumaPlacement seen;
  fe::NumaPlacement seen_default;
  fe_test::NodeHooks hooks;
  hooks.prepare = [&](fe::LifecycleContext& ctx) {
    const std::scoped_lock lock(mutex);
    (ctx.instance_id() == "a" ? seen : seen_default) = ctx.numa_placement();
    return fe::Status();
  };
  hooks.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
  fe_test::add_type(registry, fe_test::describe("t.fwd", {"in"}, {"out"}), hooks);
  fe::GraphBuilder builder("numa", registry);
  builder.add_node("a", "t.fwd", fe_test::on_domain("rt"))
      .add_node("b", "t.fwd")
      .connect({"a", "out"}, {"b", "in"})
      .add_input("in", {"a", "in"})
      .add_output("out", {"b", "out"});
  const fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
      engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  CHECK(seen_default.policy == fe::NumaPolicy::Any);

  if (honoured) {
    CHECK(m.memory.requested == Nodes{cpu->numa_node});
    CHECK(m.memory.effective_binding == fe::NumaBinding::Preferred);
    CHECK(m.memory.degradations == 0);
    CHECK(seen.policy == fe::NumaPolicy::FollowDomain);
    CHECK(seen.nodes == Nodes{cpu->numa_node});
    CHECK(seen.on_failure == fe::NumaFailurePolicy::DegradeToPrefer);
  } else {
    CHECK(m.memory.effective_binding == fe::NumaBinding::None);
    CHECK(m.memory.degradations == 1);
    CHECK(mentions(m.memory.reasons, "degraded to Any (DegradeToPrefer)"));
    CHECK(mentions(log.messages(), "memory hint of execution domain 'rt'"));
    CHECK(seen.policy == fe::NumaPolicy::Any);
  }
}

TEST_CASE("an explicit domain node and a live update that would change the hint") {
  fe::ExecutionDomainOptions domain;
  domain.name = "mem";
  domain.memory = {fe::NumaPolicy::Node, {0}, fe::NumaFailurePolicy::IgnoreWithWarning};
  fe::EngineOptions options;
  options.domains.push_back(domain);
  fe_test::CapturingLogSink log;
  options.hooks.log_sink = &log;
  const auto engine = fe_test::make_engine(options);
  const fe::DomainMetrics m = domain_metrics(*engine, "mem");
  CHECK(m.memory.requested == Nodes{0});
  if (placement_works()) {
    CHECK(m.memory.effective_binding == fe::NumaBinding::Preferred);
    CHECK(m.memory.reasons.empty());
  } else {
    CHECK(m.memory.effective_binding == fe::NumaBinding::None);
    CHECK(mentions(m.memory.reasons, "ignored, running Any (IgnoreWithWarning)"));
  }

  fe::ExecutionDomainOptions changed = domain;
  changed.memory = {};
  const fe::Result<fe::DomainUpdateReport> refused = engine->update_domain(changed, 1'000'000'000);
  CHECK(refused.status().code() == fe::StatusCode::InvalidArgument);
  CHECK(refused.status().message().find("memory hint cannot change") != std::string::npos);
  fe::ExecutionDomainOptions workers = domain;
  workers.workers = 2;
  const std::size_t logged = log.messages().size();
  CHECK(engine->update_domain(workers, 1'000'000'000).ok());
  CHECK(domain_metrics(*engine, "mem").memory.requested == Nodes{0});
  if (!placement_works()) {
    // The update re-plans the hint and reports the drop again, as Engine::create() did.
    const std::vector<std::string> messages = log.messages();
    CHECK(mentions({messages.begin() + static_cast<std::ptrdiff_t>(logged), messages.end()},
                   "memory hint of execution domain 'mem'"));
  }
}

TEST_CASE("a domain memory hint with a custom engine Allocator is refused under Fail") {
  fe_test::CountingAllocator allocator;
  fe::ExecutionDomainOptions domain;
  domain.name = "mem";
  domain.memory = {fe::NumaPolicy::Node, {0}, fe::NumaFailurePolicy::Fail};
  fe::EngineOptions options;
  options.domains.push_back(domain);
  options.hooks.allocator = &allocator;
  const fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create(options);
  REQUIRE_FALSE(engine.ok());
  if (placement_works()) {
    CHECK(engine.status().code() == fe::StatusCode::FailedPrecondition);
    CHECK(engine.status().message().find("custom Allocator") != std::string::npos);
  } else {
    MESSAGE("NUMA placement unavailable here: refused for that reason first");
  }
}
