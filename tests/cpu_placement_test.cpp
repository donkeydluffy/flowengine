// CPU placement (FR-CPU-002..005, FR-QOS-001/002, NFR-PERF-005, acceptance #15/#16):
// selector resolution and failure policies on synthetic topologies for every platform's
// capabilities, then real engines on this host: Restrict binds where the platform can and
// degrades explicitly where it cannot, workers are never shared across domains, and a
// binding revoked at run time is detected (Linux/Android).
#include "internal/cpu_placement.h"

#include <algorithm>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "platform/cpu.h"
#include "test_support.h"

namespace {

using CpuList = std::vector<std::uint32_t>;

// `packages` x `cores` x `threads` CPUs numbered core-major (siblings adjacent); one NUMA
// node and one last-level cache per package.
fe::CpuTopology make_topology(std::uint32_t packages, std::uint32_t cores, std::uint32_t threads) {
  fe::CpuTopology topology;
  topology.source = "test";
  std::uint32_t id = 0;
  for (std::uint32_t p = 0; p < packages; ++p) {
    for (std::uint32_t c = 0; c < cores; ++c) {
      for (std::uint32_t t = 0; t < threads; ++t) {
        fe::LogicalCpu cpu;
        cpu.id = id++;
        cpu.core = p * cores + c;
        cpu.package = p;
        cpu.numa_node = static_cast<std::int32_t>(p);
        cpu.llc = static_cast<std::int32_t>(p);
        topology.cpus.push_back(cpu);
      }
    }
  }
  return topology;
}

fe::platform::CpuSupport linux_like() {
  fe::platform::CpuSupport support;
  support.exact_binding = true;
  support.cpu_hints = true;
  support.current_cpu = true;
  support.qos = true;
  support.name = "linux";
  return support;
}

fe::platform::CpuSupport darwin_like() {
  fe::platform::CpuSupport support;
  support.class_hints = true;
  support.qos = true;
  support.name = "macos";
  return support;
}

fe::ExecutionDomainOptions placed(fe::PlacementMode mode, fe::CpuSelector selector = {},
                                  fe::CpuFailurePolicy policy = fe::CpuFailurePolicy::Fail) {
  fe::ExecutionDomainOptions options;
  options.name = "rt";
  options.workers = 1;
  options.placement = mode;
  options.cpus = std::move(selector);
  options.on_placement_failure = policy;
  return options;
}

bool mentions(const std::vector<std::string>& reasons, const std::string& text) {
  return std::any_of(reasons.begin(), reasons.end(), [&text](const std::string& reason) {
    return reason.find(text) != std::string::npos;
  });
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

// Graph input "in" -> a (domain `a_domain`) -> b (domain `b_domain`) -> output "out". Both
// nodes forward their input after calling `on_a` / `on_b`.
fe::GraphRevision chain(fe::NodeRegistry& registry, const std::string& a_domain,
                        const std::string& b_domain, const std::function<void()>& on_a,
                        const std::function<void()>& on_b) {
  const auto forward = [](const std::function<void()>& hook) {
    fe_test::NodeHooks hooks;
    hooks.process = [hook](fe::ProcessContext& ctx) {
      hook();
      return ctx.emit(0, ctx.input_ref(0));
    };
    return hooks;
  };
  fe_test::add_type(registry, fe_test::describe("t.a", {"in"}, {"out"}), forward(on_a));
  fe_test::add_type(registry, fe_test::describe("t.b", {"in"}, {"out"}), forward(on_b));
  fe::GraphBuilder builder("placement", registry);
  builder.add_node("a", "t.a", fe_test::on_domain(a_domain))
      .add_node("b", "t.b", fe_test::on_domain(b_domain))
      .connect({"a", "out"}, {"b", "in"})
      .add_input("in", {"a", "in"})
      .add_output("out", {"b", "out"});
  return fe_test::build(builder);
}

void run_packets(fe::Engine& engine, const fe::GraphRevision& graph, std::uint64_t count) {
  fe::SingleShotRequest request;
  request.inputs["in"] = fe_test::seq_packets(count);
  const fe::Result<fe::SingleShotResult> result = engine.run_single_shot(graph, std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  CHECK(result->outputs.at("out").size() == count);
}

}  // namespace

TEST_CASE("selectors: explicit CPUs, cores, SMT, NUMA, caches, include and exclude") {
  fe::CpuTopology topology = make_topology(2, 4, 2);  // CPUs 0-15, cores 0-7
  const auto resolve = [&topology](const fe::CpuSelector& selector) {
    REQUIRE(fe::validate_cpu_selector(selector).ok());
    return fe::resolve_cpu_selector(selector, topology);
  };

  SUBCASE("empty selector: every CPU, resolved to the allowed ones") {
    topology.cpus[15].in_affinity_mask = false;
    const fe::CpuResolution r = resolve({});
    CHECK(r.satisfied);
    CHECK(r.requested.size() == 16);
    CHECK(r.resolved.size() == 15);
    CHECK(mentions(r.reasons, "CPU 15 is outside the process affinity mask"));
  }
  SUBCASE("explicit logical CPUs") {
    fe::CpuSelector s;
    s.logical_cpus = {5, 3};
    const fe::CpuResolution r = resolve(s);
    CHECK(r.satisfied);
    CHECK(r.requested == CpuList{3, 5});
    CHECK(r.resolved == CpuList{3, 5});
    CHECK(r.reasons.empty());
  }
  SUBCASE("physical core count avoiding SMT siblings") {
    fe::CpuSelector s;
    s.physical_cores = 3;
    s.avoid_smt_siblings = true;
    CHECK(resolve(s).resolved == CpuList{0, 2, 4});
    s.avoid_smt_siblings = false;
    CHECK(resolve(s).resolved == CpuList{0, 1, 2, 3, 4, 5});
  }
  SUBCASE("core count substituted with other allowed cores is satisfied, with a reason") {
    topology.cpus[0].in_cpuset = false;
    topology.cpus[1].in_cpuset = false;
    fe::CpuSelector s;
    s.physical_cores = 2;
    const fe::CpuResolution r = resolve(s);
    CHECK(r.satisfied);
    CHECK(r.requested == CpuList{0, 1, 2, 3});
    CHECK(r.resolved == CpuList{2, 3, 4, 5});
    CHECK(mentions(r.reasons, "CPUs 0-1 are outside the cgroup cpuset"));
  }
  SUBCASE("too few allowed cores is not satisfied") {
    for (fe::LogicalCpu& cpu : topology.cpus) {
      cpu.in_affinity_mask = cpu.id < 4;
    }
    fe::CpuSelector s;
    s.physical_cores = 3;
    const fe::CpuResolution r = resolve(s);
    CHECK_FALSE(r.satisfied);
    CHECK(r.resolved == CpuList{0, 1, 2, 3});
    CHECK(mentions(r.reasons, "only 2 of 3 requested physical cores are allowed"));
    s.physical_cores = 9;
    CHECK(mentions(resolve(s).reasons, "only 8 of 9 requested physical cores match"));
  }
  SUBCASE("NUMA node and same last-level cache") {
    fe::CpuSelector s;
    s.numa_node = 1;
    CHECK(resolve(s).resolved == CpuList{8, 9, 10, 11, 12, 13, 14, 15});
    s.numa_node = 3;
    CHECK_FALSE(resolve(s).satisfied);

    // Package 0 has 2 allowed cores left, package 1 four: a cache-local pick of 3 cores
    // comes from package 1.
    for (std::uint32_t id = 0; id < 4; ++id) {
      topology.cpus[id].in_affinity_mask = false;
    }
    fe::CpuSelector llc;
    llc.physical_cores = 3;
    llc.avoid_smt_siblings = true;
    llc.prefer_same_llc = true;
    CHECK(resolve(llc).resolved == CpuList{8, 10, 12});
    llc.prefer_same_llc = false;
    CHECK(resolve(llc).resolved == CpuList{4, 6, 8});
    // Without a count: the largest cache group.
    fe::CpuSelector group;
    group.prefer_same_llc = true;
    CHECK(resolve(group).resolved == CpuList{8, 9, 10, 11, 12, 13, 14, 15});
  }
  SUBCASE("include and exclude") {
    fe::CpuSelector s;
    s.numa_node = 0;
    s.exclude = {0, 1};
    s.include = {15};
    CHECK(resolve(s).resolved == CpuList{2, 3, 4, 5, 6, 7, 15});
  }
  SUBCASE("unknown CPUs and unknown topology features are not satisfied") {
    fe::CpuSelector s;
    s.logical_cpus = {1, 99};
    fe::CpuResolution r = resolve(s);
    CHECK_FALSE(r.satisfied);
    CHECK(r.resolved == CpuList{1});
    CHECK(mentions(r.reasons, "CPU(s) 99 do not exist"));

    fe::CpuSelector p;
    p.core_class = fe::CoreClass::Performance;
    r = resolve(p);
    CHECK_FALSE(r.satisfied);
    CHECK(r.resolved.empty());
    CHECK(mentions(r.reasons, "does not distinguish core classes"));
    topology.cpus[2].core_class = fe::CoreClass::Performance;
    topology.cpus[3].core_class = fe::CoreClass::Performance;
    CHECK(resolve(p).resolved == CpuList{2, 3});
  }
}

TEST_CASE("selector and domain validation") {
  fe::CpuSelector twice;
  twice.logical_cpus = {1, 1};
  CHECK(fe::validate_cpu_selector(twice).code() == fe::StatusCode::InvalidArgument);
  fe::CpuSelector both;
  both.include = {2};
  both.exclude = {2};
  CHECK(fe::validate_cpu_selector(both).code() == fe::StatusCode::InvalidArgument);
  fe::CpuSelector numa;
  numa.numa_node = -2;
  CHECK(fe::validate_cpu_selector(numa).code() == fe::StatusCode::InvalidArgument);
  fe::CpuSelector huge;
  huge.exclude = {fe::kMaxCpuId};
  CHECK(fe::validate_cpu_selector(huge).code() == fe::StatusCode::InvalidArgument);

  fe::CpuSelector one;
  one.logical_cpus = {0};
  CHECK(fe::validate_execution_domain(placed(fe::PlacementMode::Automatic, one)).code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(fe::validate_execution_domain(placed(fe::PlacementMode::Restrict, one)).ok());
  CHECK(fe::validate_execution_domain(placed(fe::PlacementMode::Prefer, twice)).code() ==
        fe::StatusCode::InvalidArgument);
  fe::ExecutionDomainOptions shared = placed(fe::PlacementMode::Restrict);
  shared.name = "default";
  CHECK(fe::validate_execution_domain(shared).code() == fe::StatusCode::InvalidArgument);
  shared.placement = fe::PlacementMode::Prefer;
  CHECK(fe::validate_execution_domain(shared).ok());
}

TEST_CASE("failure policies on a platform that binds (Linux/Windows/Android)") {
  fe::CpuTopology topology = make_topology(1, 4, 1);
  topology.cpus[3].in_affinity_mask = false;
  fe::CpuSelector ok_selector;
  ok_selector.logical_cpus = {1, 2};
  fe::CpuSelector outside;
  outside.logical_cpus = {2, 3};

  const fe::Result<fe::detail::PlacementPlan> bound = fe::detail::plan_placement(
      placed(fe::PlacementMode::Restrict, ok_selector), topology, linux_like());
  REQUIRE(bound.ok());
  CHECK(bound->mode == fe::PlacementMode::Restrict);
  CHECK(bound->resolved == CpuList{1, 2});
  CHECK(bound->degradations == 0);

  const auto plan = [&](fe::PlacementMode mode, fe::CpuFailurePolicy policy) {
    return fe::detail::plan_placement(placed(mode, outside, policy), topology, linux_like());
  };
  const auto failed = plan(fe::PlacementMode::Restrict, fe::CpuFailurePolicy::Fail);
  CHECK(failed.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(failed.status().message().find("CPU 3 is outside the process affinity mask") !=
        std::string::npos);

  const auto degraded = plan(fe::PlacementMode::Restrict, fe::CpuFailurePolicy::DegradeToPrefer);
  REQUIRE(degraded.ok());
  CHECK(degraded->mode == fe::PlacementMode::Prefer);
  CHECK(degraded->requested == CpuList{2, 3});
  CHECK(degraded->resolved == CpuList{2});
  CHECK(degraded->degradations == 1);
  CHECK(mentions(degraded->reasons, "degraded to Prefer (DegradeToPrefer)"));

  const auto ignored = plan(fe::PlacementMode::Restrict, fe::CpuFailurePolicy::IgnoreWithWarning);
  REQUIRE(ignored.ok());
  CHECK(ignored->mode == fe::PlacementMode::Automatic);
  CHECK(mentions(ignored->reasons, "IgnoreWithWarning"));

  // Prefer is subject to the policy too; with nothing resolved DegradeToPrefer runs
  // Automatic.
  CHECK(plan(fe::PlacementMode::Prefer, fe::CpuFailurePolicy::Fail).status().code() ==
        fe::StatusCode::FailedPrecondition);
  fe::CpuSelector only_outside;
  only_outside.logical_cpus = {3};
  const auto nothing = fe::detail::plan_placement(
      placed(fe::PlacementMode::Restrict, only_outside, fe::CpuFailurePolicy::DegradeToPrefer),
      topology, linux_like());
  REQUIRE(nothing.ok());
  CHECK(nothing->mode == fe::PlacementMode::Automatic);
  CHECK(nothing->resolved.empty());
}

TEST_CASE("macOS/iOS: Restrict degrades explicitly and core classes become QoS classes") {
  fe::CpuTopology topology = make_topology(1, 6, 1);
  for (fe::LogicalCpu& cpu : topology.cpus) {
    cpu.core_class = cpu.id < 4 ? fe::CoreClass::Performance : fe::CoreClass::Efficiency;
  }
  const fe::platform::CpuSupport darwin = darwin_like();
  const auto plan = [&](fe::ExecutionDomainOptions options) {
    return fe::detail::plan_placement(options, topology, darwin);
  };

  const auto refused = plan(placed(fe::PlacementMode::Restrict));
  CHECK(refused.status().code() == fe::StatusCode::Unimplemented);
  CHECK(refused.status().message().find("cannot bind threads to CPUs") != std::string::npos);

  fe::CpuSelector performance;
  performance.core_class = fe::CoreClass::Performance;
  const auto as_qos =
      plan(placed(fe::PlacementMode::Restrict, performance, fe::CpuFailurePolicy::DegradeToPrefer));
  REQUIRE(as_qos.ok());
  CHECK(as_qos->mode == fe::PlacementMode::Prefer);
  CHECK(as_qos->qos == fe::ThreadQos::High);
  CHECK(as_qos->degradations == 1);
  CHECK(mentions(as_qos->reasons, "cannot bind threads to CPUs"));
  CHECK(mentions(as_qos->reasons, "requested through QoS High"));

  fe::CpuSelector efficiency;
  efficiency.core_class = fe::CoreClass::Efficiency;
  const auto background = plan(placed(fe::PlacementMode::Prefer, efficiency));
  REQUIRE(background.ok());
  CHECK(background->mode == fe::PlacementMode::Prefer);
  CHECK(background->qos == fe::ThreadQos::Background);
  CHECK(background->degradations == 0);

  // An explicit QoS wins over the class hint, and says so.
  fe::ExecutionDomainOptions explicit_qos = placed(fe::PlacementMode::Prefer, performance);
  explicit_qos.qos = fe::ThreadQos::Low;
  const auto kept = plan(explicit_qos);
  REQUIRE(kept.ok());
  CHECK(kept->qos == fe::ThreadQos::Low);
  CHECK(mentions(kept->reasons, "overrides the Performance core hint"));

  // CPU numbers cannot be hinted.
  fe::CpuSelector numbers;
  numbers.logical_cpus = {0};
  CHECK(plan(placed(fe::PlacementMode::Prefer, numbers)).status().code() ==
        fe::StatusCode::Unimplemented);
  const auto ignored =
      plan(placed(fe::PlacementMode::Prefer, numbers, fe::CpuFailurePolicy::IgnoreWithWarning));
  REQUIRE(ignored.ok());
  CHECK(ignored->mode == fe::PlacementMode::Automatic);
  CHECK(ignored->degradations == 1);
}

TEST_CASE("a platform without QoS reports the request instead of dropping it") {
  fe::ExecutionDomainOptions options;
  options.name = "bg";
  options.qos = fe::ThreadQos::Background;
  const auto plan = fe::detail::plan_placement(options, {}, fe::platform::CpuSupport{});
  REQUIRE(plan.ok());
  CHECK(plan->qos == fe::ThreadQos::Default);
  CHECK(plan->degradations == 1);
  CHECK(mentions(plan->reasons, "thread QoS Background is not supported"));
}

// ---- Real engines on this host ----

TEST_CASE("Restrict binds and reports Requested/Resolved/Effective, or degrades explicitly") {
  const fe::EngineCapabilities caps = fe::engine_capabilities();
  const fe::CpuTopology topology = fe::cpu_topology();
  const CpuList allowed = topology.allowed();
  REQUIRE_FALSE(allowed.empty());
  fe::CpuSelector selector;
  selector.logical_cpus = {allowed.back()};

  fe::EngineOptions options;
  options.domains.push_back(placed(fe::PlacementMode::Restrict, selector));
  options.domains.back().workers = 2;
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create(options);

  if (caps.placement_restrict) {
    INFO(engine.status().to_string());
    REQUIRE(engine.ok());
    fe::NodeRegistry registry;
    std::mutex mutex;
    std::set<std::int32_t> cpus_seen;
    const fe::GraphRevision graph = chain(
        registry, "rt", "default",
        [&] {
          const std::scoped_lock lock(mutex);
          cpus_seen.insert(fe::platform::current_cpu());
        },
        [] {});
    run_packets(**engine, graph, 64);
    const fe::DomainMetrics m = domain_metrics(**engine, "rt");
    CHECK(m.placement == fe::PlacementMode::Restrict);
    CHECK(m.cpu.effective_placement == fe::PlacementMode::Restrict);
    CHECK(m.cpu.requested == selector.logical_cpus);
    CHECK(m.cpu.resolved == selector.logical_cpus);
    CHECK(m.cpu.effective == selector.logical_cpus);
    CHECK(m.cpu.degradations == 0);
    CHECK(m.cpu.affinity_failures == 0);
    CHECK(m.cpu.supported);
    CHECK(m.cpu.current_cpu == static_cast<std::int32_t>(allowed.back()));
    CHECK(cpus_seen == std::set<std::int32_t>{static_cast<std::int32_t>(allowed.back())});
  } else {
    // macOS/iOS: the request is refused or degraded, never silently dropped (#16).
    CHECK(engine.status().code() == fe::StatusCode::Unimplemented);
    for (const fe::CpuFailurePolicy policy :
         {fe::CpuFailurePolicy::DegradeToPrefer, fe::CpuFailurePolicy::IgnoreWithWarning}) {
      fe_test::CapturingLogSink log;
      fe::EngineOptions degraded = options;
      degraded.hooks.log_sink = &log;
      degraded.domains.back().on_placement_failure = policy;
      const auto engine2 = fe_test::make_engine(degraded);
      const fe::DomainMetrics m = domain_metrics(*engine2, "rt");
      CHECK(m.placement == fe::PlacementMode::Restrict);
      CHECK(m.cpu.effective_placement == fe::PlacementMode::Automatic);
      CHECK(m.cpu.degradations == 1);
      CHECK(mentions(m.cpu.reasons, "cannot bind threads to CPUs"));
      CHECK(m.cpu.resolved == selector.logical_cpus);
      CHECK(m.cpu.effective.empty());
      CHECK(mentions(log.messages(), "cannot bind threads to CPUs"));
    }
  }
}

TEST_CASE("core-class placement where the platform can only hint it") {
  if (fe::engine_capabilities().placement_restrict) {
    return;  // covered with synthetic topologies above
  }
  fe::CpuSelector performance;
  performance.core_class = fe::CoreClass::Performance;
  fe::EngineOptions options;
  options.domains.push_back(
      placed(fe::PlacementMode::Restrict, performance, fe::CpuFailurePolicy::DegradeToPrefer));
  const auto engine = fe_test::make_engine(options);
  const fe::DomainMetrics m = domain_metrics(*engine, "rt");
  CHECK(m.cpu.degradations == 1);
  if (fe::cpu_topology().has_core_classes()) {
    CHECK(m.cpu.effective_placement == fe::PlacementMode::Prefer);
    CHECK(m.cpu.effective_qos == fe::ThreadQos::High);
  } else {
    CHECK(m.cpu.effective_placement == fe::PlacementMode::Automatic);
  }
}

TEST_CASE("a CPU outside the process's allowed set (taskset/cgroup) degrades per policy") {
  const fe::CpuTopology topology = fe::cpu_topology();
  std::vector<std::uint32_t> outside;
  for (const fe::LogicalCpu& cpu : topology.cpus) {
    if (cpu.online && !cpu.allowed()) {
      outside.push_back(cpu.id);
    }
  }
  const char* expected = std::getenv("FE_EXPECT_CPU_RESTRICTION");  // NOLINT(concurrency-mt-unsafe)
  if (outside.empty()) {
    // CI runs this test under `taskset`; there the restriction must be visible.
    CHECK_MESSAGE(expected == nullptr,
                  "FE_EXPECT_CPU_RESTRICTION is set, but every online "
                  "CPU is allowed: the restriction is not visible");
    return;
  }
  const fe::EngineCapabilities caps = fe::engine_capabilities();
  REQUIRE(caps.placement_restrict);
  const CpuList allowed = topology.allowed();
  MESSAGE("allowed CPUs " << fe::format_cpu_list(allowed) << ", requesting CPU " << outside[0]);
  fe::CpuSelector selector;
  selector.logical_cpus = {allowed[0], outside[0]};

  fe::EngineOptions fail;
  fail.domains.push_back(placed(fe::PlacementMode::Restrict, selector));
  const auto refused = fe::Engine::create(fail);
  CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(refused.status().message().find("outside the") != std::string::npos);

  fe::EngineOptions degrade = fail;
  degrade.domains.back().on_placement_failure = fe::CpuFailurePolicy::DegradeToPrefer;
  const auto engine = fe_test::make_engine(degrade);
  fe::DomainMetrics m = domain_metrics(*engine, "rt");
  CHECK(m.cpu.effective_placement == fe::PlacementMode::Prefer);
  CHECK(m.cpu.requested ==
        CpuList{std::min(allowed[0], outside[0]), std::max(allowed[0], outside[0])});
  CHECK(m.cpu.resolved == CpuList{allowed[0]});
  // Prefer never restricts: the workers may run on every allowed CPU.
  CHECK(m.cpu.effective == allowed);
  CHECK(m.cpu.degradations == 1);
  CHECK(mentions(m.cpu.reasons, "outside the"));

  fe::EngineOptions ignore = fail;
  ignore.domains.back().on_placement_failure = fe::CpuFailurePolicy::IgnoreWithWarning;
  const auto engine2 = fe_test::make_engine(ignore);
  m = domain_metrics(*engine2, "rt");
  CHECK(m.cpu.effective_placement == fe::PlacementMode::Automatic);
  CHECK(m.cpu.effective.empty());
  CHECK(mentions(m.cpu.reasons, "IgnoreWithWarning"));
}

TEST_CASE("a Restrict domain's workers serve only its own nodes (NFR-PERF-005)") {
  fe::EngineOptions options;
  options.default_domain_workers = 3;
  fe::ExecutionDomainOptions rt;
  rt.name = "rt";
  rt.workers = 2;
  if (fe::engine_capabilities().placement_restrict) {
    rt.placement = fe::PlacementMode::Restrict;
  }
  options.domains.push_back(rt);
  const auto engine = fe_test::make_engine(options);
  fe::NodeRegistry registry;
  std::mutex mutex;
  std::set<std::thread::id> a_threads;
  std::set<std::thread::id> b_threads;
  const fe::GraphRevision graph = chain(
      registry, "rt", "default",
      [&] {
        const std::scoped_lock lock(mutex);
        a_threads.insert(std::this_thread::get_id());
      },
      [&] {
        const std::scoped_lock lock(mutex);
        b_threads.insert(std::this_thread::get_id());
      });
  for (int round = 0; round < 4; ++round) {
    run_packets(*engine, graph, 100);
  }
  CHECK(a_threads.size() <= 2);
  CHECK(b_threads.size() <= 3);
  for (const std::thread::id id : a_threads) {
    CHECK(b_threads.count(id) == 0);
  }
  CHECK(domain_metrics(*engine, "rt").activations >= 400);
}

TEST_CASE("thread QoS is applied or the refusal is reported (FR-QOS-002)") {
  for (const fe::ThreadQos qos : {fe::ThreadQos::Low, fe::ThreadQos::High}) {
    fe::EngineOptions options;
    fe::ExecutionDomainOptions domain;
    domain.name = "q";
    domain.qos = qos;
    options.domains.push_back(domain);
    const auto engine = fe_test::make_engine(options);
    const fe::DomainMetrics m = domain_metrics(*engine, "q");
    CHECK(m.qos == qos);
    if (!fe::engine_capabilities().thread_qos) {
      CHECK(m.cpu.effective_qos == fe::ThreadQos::Default);
      CHECK(m.cpu.degradations == 1);
    } else if (m.cpu.effective_qos != qos) {
      // Raising priority may need a privilege the process lacks: degraded, never escalated.
      CHECK(qos == fe::ThreadQos::High);
      CHECK(m.cpu.effective_qos == fe::ThreadQos::Default);
      CHECK(m.cpu.degradations >= 1);
      CHECK_FALSE(m.cpu.reasons.empty());
    } else {
      CHECK(m.cpu.degradations == 0);
    }
  }
}

#if defined(__linux__)
TEST_CASE("a binding revoked at run time is detected, rebound and reported (Android)") {
  const CpuList allowed = fe::cpu_topology().allowed();
  if (allowed.size() < 2) {
    MESSAGE("needs two allowed CPUs");
    return;
  }
  fe::CpuSelector selector;
  selector.logical_cpus = {allowed[0]};
  fe::EngineOptions options;
  fe_test::CapturingLogSink log;
  options.hooks.log_sink = &log;
  options.domains.push_back(placed(fe::PlacementMode::Restrict, selector));
  const auto engine = fe_test::make_engine(options);
  fe::NodeRegistry registry;
  std::mutex mutex;
  std::vector<std::int32_t> cpus;
  bool revoked = false;
  const fe::GraphRevision graph = chain(
      registry, "rt", "default",
      [&] {
        const std::scoped_lock lock(mutex);
        cpus.push_back(fe::platform::current_cpu());
        if (!revoked) {
          // What the OS does on Android when the app leaves the foreground.
          revoked = true;
          REQUIRE(fe::platform::bind_current_thread({allowed[1]}, 0).ok());
        }
      },
      [] {});
  run_packets(*engine, graph, 8);
  const fe::DomainMetrics m = domain_metrics(*engine, "rt");
  CHECK(m.cpu.degradations == 1);
  CHECK(m.cpu.affinity_failures == 1);
  CHECK(mentions(m.cpu.reasons, "revoked at run time; rebound"));
  CHECK(m.cpu.effective == selector.logical_cpus);
  CHECK(m.cpu.effective_placement == fe::PlacementMode::Restrict);
  CHECK(cpus.back() == static_cast<std::int32_t>(allowed[0]));
  CHECK(mentions(log.messages(), "revoked at run time"));
}
#endif
