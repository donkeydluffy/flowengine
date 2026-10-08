// Parameter schema, override chain, provenance, secrets and runtime config transactions
// (PRD §13, §24.1 #10).
#include "flowengine/config.h"

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "config_support.h"
#include "doctest/doctest.h"
#include "engine_support.h"
#include "stream_support.h"

namespace {

using fe_test::ConfigProbe;
using fe_test::meta_double;
using fe_test::meta_int;
using fe_test::Seen;

constexpr std::int64_t kSecond = 1'000'000'000;

fe::ParamSpec spec(std::string id, fe::ParamType type) {
  fe::ParamSpec s;
  s.id = std::move(id);
  s.type = type;
  return s;
}

// A running chain with a recording sink.
struct Chain {
  ConfigProbe probe;
  fe::NodeRegistry registry;
  std::unique_ptr<fe::Engine> engine;
  std::unique_ptr<fe::GraphInstance> instance;

  explicit Chain(std::uint64_t watermark_every = 0) {
    fe_test::register_config_types(registry, probe, 0, watermark_every);
    engine = fe_test::make_engine();
    instance = fe_test::instantiate(*engine, fe_test::chain_graph(registry));
  }
  void start() {
    REQUIRE(instance->start(fe_test::stream_options()).ok());
    REQUIRE(fe_test::wait_count(probe, 20));
  }
  std::vector<Seen> stop() {
    REQUIRE(instance->stop(fe::StopRequest::graceful()).ok());
    (void)fe_test::wait_result(*instance);
    return probe.snapshot();
  }
};

// Every packet was processed by a and b with one consistent configuration: the old one
// (epoch 1, gains 1/1) or the new one (epoch 2, gains 2/3), switching once.
void check_consistent_switch(const std::vector<Seen>& seen) {
  bool switched = false;
  std::size_t old_count = 0;
  std::size_t new_count = 0;
  for (const Seen& s : seen) {
    const bool is_new = s.epoch == 2;
    if (is_new) {
      CHECK(meta_double(s.metadata, "a.gain") == 2.0);
      CHECK(meta_double(s.metadata, "b.gain") == 3.0);
      CHECK(meta_int(s.metadata, "a.epoch") == 2);
      CHECK(meta_int(s.metadata, "a.in") == 2);  // the source stamped the new epoch
      switched = true;
      ++new_count;
    } else {
      CHECK(s.epoch == 1);
      CHECK_FALSE(switched);  // never back to the old configuration
      CHECK(meta_double(s.metadata, "a.gain") == 1.0);
      CHECK(meta_double(s.metadata, "b.gain") == 1.0);
      CHECK(meta_int(s.metadata, "a.in") == 1);
      ++old_count;
    }
  }
  CHECK(old_count > 0);
  CHECK(new_count > 0);
}

}  // namespace

TEST_CASE("Parameter schemas are validated") {
  std::vector<fe::ParamSpec> specs = fe_test::GainNode::params();
  CHECK(fe::validate_param_specs(specs).ok());

  SUBCASE("duplicate and bad ids") {
    specs.push_back(specs[0]);
    CHECK(fe::validate_param_specs(specs).code() == fe::StatusCode::InvalidArgument);
    specs.pop_back();
    specs[0].id = "bad id";
    CHECK(fe::validate_param_specs(specs).code() == fe::StatusCode::InvalidArgument);
  }
  SUBCASE("construction parameters are Cold") {
    specs[3].update_mode = fe::UpdateMode::Hot;
    CHECK(fe::validate_param_specs(specs).code() == fe::StatusCode::InvalidArgument);
  }
  SUBCASE("enum values only for enums, defaults inside the range") {
    specs[1].enum_values = {"a"};
    CHECK(fe::validate_param_specs(specs).code() == fe::StatusCode::InvalidArgument);
    specs[1].enum_values.clear();
    specs[0].default_value = 2000.0;
    CHECK(fe::validate_param_specs(specs).code() == fe::StatusCode::OutOfRange);
  }
  SUBCASE("sensitive parameters have no plain default; immediate_safe needs Hot") {
    fe::ParamSpec secret = spec("password", fe::ParamType::String);
    secret.sensitive = true;
    secret.default_value = std::string("plain");
    CHECK(fe::validate_param_specs({secret}).code() == fe::StatusCode::InvalidArgument);
    secret.default_value = fe::SecretRef{"vault/db"};
    CHECK(fe::validate_param_specs({secret}).ok());
    specs[2].immediate_safe = true;
    CHECK(fe::validate_param_specs(specs).code() == fe::StatusCode::InvalidArgument);
  }

  // Value checks.
  const fe::ParamSpec gain = fe_test::GainNode::params()[0];
  CHECK(fe::check_param(gain, 3.5).ok());
  CHECK(fe::check_param(gain, std::int64_t{7}).ok());  // integers are accepted for Double
  CHECK(fe::check_param(gain, -1.0).code() == fe::StatusCode::OutOfRange);
  CHECK(fe::check_param(gain, std::string("3")).code() == fe::StatusCode::InvalidArgument);
  CHECK(fe::check_param(gain, fe::SecretRef{"x"}).code() == fe::StatusCode::InvalidArgument);
  const fe::ParamSpec mode = fe_test::GainNode::params()[2];
  CHECK(fe::check_param(mode, std::string("precise")).ok());
  CHECK(fe::check_param(mode, std::string("slow")).code() == fe::StatusCode::OutOfRange);
  fe::ParamSpec roi = spec("roi", fe::ParamType::IntArray);
  roi.max_items = 4;
  roi.min = 0;
  CHECK(fe::check_param(roi, std::vector<std::int64_t>{0, 0, 640, 480}).ok());
  CHECK(fe::check_param(roi, std::vector<std::int64_t>{0, 0, 640, 480, 1}).code() ==
        fe::StatusCode::OutOfRange);
  CHECK(fe::check_param(roi, std::vector<std::int64_t>{-1}).code() == fe::StatusCode::OutOfRange);
  CHECK(fe::param_value_to_string(std::vector<double>{0.5, 2}) == "[0.5, 2]");
  CHECK(fe::param_value_to_string(fe::SecretRef{"db"}) == "secret:db");

  // A registered type is checked as a whole.
  fe::NodeRegistry registry;
  fe::NodeDescriptor d = fe_test::GainNode::descriptor();
  d.params.push_back(d.params[0]);
  CHECK(registry.register_node(d, [] { return std::unique_ptr<fe::Node>(); }).code() ==
        fe::StatusCode::InvalidArgument);
}

TEST_CASE("Graph values are checked when the graph is built") {
  ConfigProbe probe;
  fe::NodeRegistry registry;
  fe_test::register_config_types(registry, probe);
  fe::NodeOptions a;
  a.config.set("gian", 2.0);  // typo
  fe::GraphBuilder unknown("g", registry);
  unknown.add_node("a", "c.gain", a);
  CHECK(unknown.build().status().code() == fe::StatusCode::NotFound);

  fe::NodeOptions b;
  b.config.set("gain", 5000.0);
  fe::GraphBuilder range("g", registry);
  range.add_node("a", "c.gain", b);
  CHECK(range.build().status().code() == fe::StatusCode::OutOfRange);
}

TEST_CASE("The override chain resolves layers in order and reports provenance") {
  ConfigProbe probe;
  fe::NodeRegistry registry;
  fe_test::register_config_types(registry, probe);
  auto engine = fe_test::make_engine();
  fe::NodeOptions a;
  a.config.set("label", std::string("graph"));
  a.config.set("gain", 1.5);
  const fe::GraphRevision graph = fe_test::chain_graph(registry, a);

  fe::InstanceOptions options;
  options.deployment.name = "lab";
  options.deployment.params["a"].set("gain", 2.5).set("label", std::string("deployment"));
  options.run_config["a"].set("label", std::string("run"));
  options.run_config["b"].set("mode", std::string("precise"));
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance = engine->instantiate(graph, options);
  INFO(instance.status().to_string());
  REQUIRE(instance.ok());

  // configure() received the resolved values.
  {
    const std::scoped_lock lock(probe.mutex);
    REQUIRE(probe.configs.size() == 2);
    const fe::NodeConfig& config =
        probe.configs[0].instance_id == "a" ? probe.configs[0] : probe.configs[1];
    CHECK(*config.values.get<double>("gain") == 2.5);
    CHECK(*config.values.get<std::string>("label") == "run");
    CHECK(*config.values.get<std::string>("mode") == "fast");
    CHECK(config.config_epoch == 1);
  }
  CHECK((*instance)->config_epoch() == 1);

  fe::ConfigTransaction txn;
  txn.expected_epoch = 1;
  txn.set["a"].set("gain", 4.0);
  fe::Result<fe::ConfigCommit> commit = (*instance)->commit_config(txn);
  REQUIRE(commit.ok());
  CHECK(commit->applied);  // no run is active: effective at once
  CHECK(commit->epoch == 2);

  fe::Result<std::vector<fe::ParamProvenance>> provenance = (*instance)->config_provenance("a");
  REQUIRE(provenance.ok());
  REQUIRE(provenance->size() == 4);
  const fe::ParamProvenance& gain = (*provenance)[0];
  CHECK(gain.param == "gain");
  CHECK(gain.unit == "x");
  CHECK(gain.source == fe::ParamLayer::Runtime);
  CHECK(std::get<double>(*gain.current) == 4.0);
  CHECK(std::get<double>(*gain.default_value) == 1.0);
  CHECK(std::get<double>(*gain.graph_value) == 1.5);
  CHECK(std::get<double>(*gain.deployment_value) == 2.5);
  CHECK_FALSE(gain.run_value.has_value());
  CHECK(std::get<double>(*gain.runtime_value) == 4.0);
  CHECK(gain.applied_epoch == 2);
  CHECK(gain.runtime_epoch == 2);
  const fe::ParamProvenance& label = (*provenance)[1];
  CHECK(label.source == fe::ParamLayer::Run);
  CHECK(std::get<std::string>(*label.current) == "run");
  CHECK(label.runtime_epoch == 0);
  const fe::ParamProvenance& mode = (*provenance)[2];
  CHECK(mode.source == fe::ParamLayer::TypeDefault);
  CHECK(mode.update_mode == fe::UpdateMode::Warm);

  // Resetting the runtime value restores the lower layer.
  fe::ConfigTransaction reset;
  reset.expected_epoch = 2;
  reset.reset["a"] = {"gain"};
  REQUIRE((*instance)->commit_config(reset).ok());
  provenance = (*instance)->config_provenance("a");
  REQUIRE(provenance.ok());
  CHECK((*provenance)[0].source == fe::ParamLayer::Deployment);
  CHECK(std::get<double>(*(*provenance)[0].current) == 2.5);
  CHECK((*instance)->config_provenance("nope").status().code() == fe::StatusCode::NotFound);

  SUBCASE("bad overrides fail instantiation") {
    fe::InstanceOptions bad;
    bad.run_config["ghost"].set("gain", 1.0);
    CHECK(engine->instantiate(graph, bad).status().code() == fe::StatusCode::NotFound);
    fe::InstanceOptions wrong_type;
    wrong_type.deployment.params["a"].set("gain", std::string("high"));
    CHECK(engine->instantiate(graph, wrong_type).status().code() ==
          fe::StatusCode::InvalidArgument);
    // The semantic validator sees the whole resolved set.
    fe::InstanceOptions semantic;
    semantic.run_config["a"].set("mode", std::string("precise")).set("gain", 500.0);
    const fe::Status status = engine->instantiate(graph, semantic).status();
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
    CHECK(status.message().find("precise mode") != std::string::npos);
  }
}

TEST_CASE("Secrets are resolved for the node only and never appear in provenance or logs") {
  fe_test::CaptureSink sink;
  fe::NodeRegistry registry;
  std::string seen_password;
  std::mutex mutex;
  fe::NodeDescriptor d = fe_test::describe("c.secret", {}, {});
  fe::ParamSpec password = spec("password", fe::ParamType::String);
  password.sensitive = true;
  password.update_mode = fe::UpdateMode::Hot;
  password.category = fe::ParamCategory::Deployment;
  d.params = {password};
  fe_test::NodeHooks hooks;
  hooks.configure = [&](const fe::NodeConfig& config) {
    const std::scoped_lock lock(mutex);
    seen_password = *config.values.get<std::string>("password");
    return fe::Status();
  };
  hooks.process = [](fe::ProcessContext& ctx) {
    ctx.source_done();
    return fe::Status();
  };
  fe_test::add_type(registry, d, hooks);

  fe::NodeOptions plain;
  plain.config.set("password", std::string("hunter2"));
  fe::GraphBuilder rejected("secret", registry);
  rejected.add_node("db", "c.secret", plain);
  CHECK(rejected.build().status().code() == fe::StatusCode::InvalidArgument);

  fe::NodeOptions options;
  options.config.set("password", fe::SecretRef{"vault/db"});
  fe::GraphBuilder builder("secret", registry);
  builder.add_node("db", "c.secret", options);
  const fe::GraphRevision graph = fe_test::build(builder);

  {
    // Without a resolver the reference cannot be used.
    fe::EngineOptions no_resolver;
    no_resolver.hooks.log_sink = &sink;
    auto engine = fe_test::make_engine(std::move(no_resolver));
    CHECK(engine->instantiate(graph).status().code() == fe::StatusCode::FailedPrecondition);
  }

  fe::EngineOptions engine_options;
  engine_options.hooks.log_sink = &sink;
  engine_options.secret_resolver = [](std::string_view name) -> fe::Result<std::string> {
    if (name == "vault/db") {
      return std::string("hunter2");
    }
    if (name == "vault/db2") {
      return std::string("s3cr3t");
    }
    return fe::not_found_error("no secret");
  };
  auto engine = fe_test::make_engine(std::move(engine_options));
  auto instance = fe_test::instantiate(*engine, graph);
  {
    const std::scoped_lock lock(mutex);
    CHECK(seen_password == "hunter2");
  }
  fe::ConfigTransaction txn;
  txn.expected_epoch = 1;
  txn.caller = "ops";
  txn.set["db"].set("password", fe::SecretRef{"vault/db2"});
  REQUIRE(instance->commit_config(txn).ok());
  fe::ConfigTransaction bad = txn;
  bad.expected_epoch = 2;
  bad.set["db"].set("password", fe::SecretRef{"vault/missing"});
  const fe::Status unresolved = instance->commit_config(bad).status();
  CHECK(unresolved.code() == fe::StatusCode::FailedPrecondition);
  CHECK(unresolved.message().find("vault/missing") != std::string::npos);

  const auto provenance = instance->config_provenance("db");
  REQUIRE(provenance.ok());
  const fe::ParamProvenance& p = (*provenance)[0];
  CHECK(p.sensitive);
  CHECK(std::get<fe::SecretRef>(*p.current).name == "vault/db2");
  CHECK(std::get<fe::SecretRef>(*p.graph_value).name == "vault/db");
  CHECK(sink.contains("secret:vault/db2"));  // the commit is logged by reference
  for (const std::string& message : sink.messages()) {
    CHECK(message.find("hunter2") == std::string::npos);
    CHECK(message.find("s3cr3t") == std::string::npos);
  }
}

TEST_CASE("Transactions: epoch conflict, Cold changes and atomic refusal") {
  fe_test::CaptureSink sink;
  ConfigProbe probe;
  fe::NodeRegistry registry;
  fe_test::register_config_types(registry, probe);
  fe::EngineOptions options;
  options.hooks.log_sink = &sink;
  auto engine = fe_test::make_engine(std::move(options));
  auto instance = fe_test::instantiate(*engine, fe_test::chain_graph(registry));
  REQUIRE(instance->start(fe_test::stream_options()).ok());
  REQUIRE(fe_test::wait_count(probe, 10));

  SUBCASE("a stale expected epoch is an Epoch Conflict") {
    REQUIRE(instance->commit_config(fe_test::gains(1, 2, 3, fe::EffectBoundary::NextPacket)).ok());
    const fe::Status conflict =
        instance->commit_config(fe_test::gains(1, 4, 5, fe::EffectBoundary::NextPacket)).status();
    CHECK(conflict.code() == fe::StatusCode::EpochConflict);
    CHECK(instance->config_epoch() == 2);
  }
  SUBCASE("a Cold parameter needs a new Graph Revision") {
    fe::ConfigTransaction txn = fe_test::gains(1, 2, 3, fe::EffectBoundary::NextPacket);
    txn.set["b"].set("arch", std::string("gpu"));
    CHECK(instance->commit_config(txn).status().code() == fe::StatusCode::RequiresNewGraphRevision);
    CHECK(instance->config_epoch() == 1);
    CHECK(probe.prepares.load() == 0);
  }
  SUBCASE("one node refusing aborts the whole transaction") {
    {
      const std::scoped_lock lock(probe.mutex);
      probe.reject = "b";
    }
    const fe::Status refused =
        instance->commit_config(fe_test::gains(1, 2, 3, fe::EffectBoundary::NextFrameBarrier))
            .status();
    CHECK(refused.code() == fe::StatusCode::FailedPrecondition);
    CHECK(refused.message().find("'b'") != std::string::npos);
    CHECK(probe.prepares.load() == 2);
    CHECK(probe.aborts.load() == 1);  // a was prepared, then aborted
    CHECK(instance->config_epoch() == 1);
    const std::size_t before = probe.count();
    REQUIRE(fe_test::wait_count(probe, before + 20));
    for (const Seen& s : probe.snapshot()) {
      CHECK(s.epoch == 1);
      CHECK(meta_double(s.metadata, "a.gain") == 1.0);
    }
    const auto provenance = instance->config_provenance("a");
    REQUIRE(provenance.ok());
    CHECK_FALSE((*provenance)[0].runtime_value.has_value());
  }
  SUBCASE("invalid values and immediate-unsafe parameters are rejected before Prepare") {
    fe::ConfigTransaction range = fe_test::gains(1, 2000, 3, fe::EffectBoundary::NextPacket);
    CHECK(instance->commit_config(range).status().code() == fe::StatusCode::OutOfRange);
    fe::ConfigTransaction unsafe;
    unsafe.expected_epoch = 1;
    unsafe.set["a"].set("label", std::string("y"));
    unsafe.boundary = fe::EffectBoundary::Immediate;
    CHECK(instance->commit_config(unsafe).status().code() == fe::StatusCode::InvalidArgument);
    fe::ConfigTransaction ghost;
    ghost.expected_epoch = 1;
    ghost.set["ghost"].set("gain", 1.0);
    CHECK(instance->commit_config(ghost).status().code() == fe::StatusCode::NotFound);
    fe::ConfigTransaction named;
    named.expected_epoch = 1;
    named.boundary = fe::EffectBoundary::NamedBarrier;
    CHECK(instance->commit_config(named).status().code() == fe::StatusCode::InvalidArgument);
    CHECK(probe.prepares.load() == 0);
    CHECK(instance->config_epoch() == 1);
  }
  REQUIRE(instance->stop(fe::StopRequest::graceful()).ok());
  (void)fe_test::wait_result(*instance);
}

TEST_CASE("Hot updates apply atomically across nodes at each effect boundary") {
  SUBCASE("NextFrameBarrier: one consistent cut, packets after it carry the new epoch") {
    Chain chain;
    chain.start();
    const auto commit = chain.instance->commit_config(
        fe_test::gains(1, 2, 3, fe::EffectBoundary::NextFrameBarrier));
    REQUIRE(commit.ok());
    CHECK(commit->epoch == 2);
    CHECK(commit->mode == fe::UpdateMode::Hot);
    CHECK(commit->barrier_id != 0);
    CHECK(commit->nodes == std::vector<std::string>{"a", "b"});
    CHECK(chain.instance->config_epoch() == 2);
    REQUIRE(chain.instance->wait_barrier(commit->barrier_id, 30 * kSecond).ok());
    REQUIRE(chain.instance->wait_config(2, 30 * kSecond).ok());
    CHECK(chain.instance->progress().config_epoch == 2);
    const std::size_t after = chain.probe.count();
    REQUIRE(fe_test::wait_count(chain.probe, after + 20));
    const std::vector<Seen> seen = chain.stop();
    check_consistent_switch(seen);
    // Everything produced after the switch completed is stamped with the new epoch.
    for (std::size_t i = after; i < seen.size(); ++i) {
      CHECK(seen[i].epoch == 2);
    }
  }
  SUBCASE("NamedBarrier: the switch waits for the named barrier") {
    Chain chain;
    chain.start();
    fe::ConfigTransaction txn = fe_test::gains(1, 2, 3, fe::EffectBoundary::NamedBarrier);
    txn.barrier_name = "frame-sync";
    const auto commit = chain.instance->commit_config(txn);
    REQUIRE(commit.ok());
    CHECK_FALSE(commit->applied);
    CHECK(chain.instance->wait_config(2, 50'000'000).code() == fe::StatusCode::DeadlineExceeded);
    const std::size_t before = chain.probe.count();
    REQUIRE(fe_test::wait_count(chain.probe, before + 10));
    for (const Seen& s : chain.probe.snapshot()) {
      CHECK(s.epoch == 1);  // nothing switched without the barrier
    }
    REQUIRE(chain.instance->inject_barrier("other").ok());
    const auto barrier = chain.instance->inject_barrier("frame-sync");
    REQUIRE(barrier.ok());
    REQUIRE(chain.instance->wait_config(2, 30 * kSecond).ok());
    REQUIRE(fe_test::wait_count(chain.probe, chain.probe.count() + 10));
    check_consistent_switch(chain.stop());
  }
  SUBCASE("a boundary not reached before the run ends takes effect when it ends") {
    Chain chain;
    chain.start();
    fe::ConfigTransaction txn = fe_test::gains(1, 2, 3, fe::EffectBoundary::NamedBarrier);
    txn.barrier_name = "never";
    REQUIRE(chain.instance->commit_config(txn).ok());
    const std::vector<Seen> seen = chain.stop();
    for (const Seen& s : seen) {
      CHECK(s.epoch == 1);
    }
    CHECK(chain.instance->wait_config(2, 0).ok());
    const auto provenance = chain.instance->config_provenance("a");
    REQUIRE(provenance.ok());
    CHECK((*provenance)[0].applied_epoch == 2);
    CHECK(std::get<double>(*(*provenance)[0].current) == 2.0);
  }
  SUBCASE("NextPacket: packets in flight keep the old values, new packets get the new ones") {
    Chain chain;
    chain.start();
    const auto commit =
        chain.instance->commit_config(fe_test::gains(1, 2, 3, fe::EffectBoundary::NextPacket));
    REQUIRE(commit.ok());
    REQUIRE(chain.instance->wait_config(2, 30 * kSecond).ok());
    REQUIRE(fe_test::wait_count(chain.probe, chain.probe.count() + 10));
    check_consistent_switch(chain.stop());
  }
  SUBCASE("NextWatermark: sources switch after their next watermark") {
    Chain chain(/*watermark_every=*/10);
    chain.start();
    const auto commit =
        chain.instance->commit_config(fe_test::gains(1, 2, 3, fe::EffectBoundary::NextWatermark));
    REQUIRE(commit.ok());
    REQUIRE(chain.instance->wait_config(2, 30 * kSecond).ok());
    REQUIRE(fe_test::wait_count(chain.probe, chain.probe.count() + 10));
    const std::vector<Seen> seen = chain.stop();
    check_consistent_switch(seen);
    for (const Seen& s : seen) {
      if (s.epoch == 2) {
        CHECK(s.sequence % 10 == 0);  // the first new packet follows a watermark
        break;
      }
    }
  }
  SUBCASE("Timestamp: the new values apply from an event time on") {
    Chain chain;
    chain.start();
    // The source emits sequence = event time = number of packets emitted so far.
    const std::uint64_t first = chain.instance->progress().source_packets + 500;
    fe::ConfigTransaction txn = fe_test::gains(1, 2, 3, fe::EffectBoundary::Timestamp);
    txn.timestamp_ns = static_cast<std::int64_t>(first);
    REQUIRE(chain.instance->commit_config(txn).ok());
    REQUIRE(chain.instance->wait_config(2, 30 * kSecond).ok());
    REQUIRE(fe_test::wait_count(chain.probe, chain.probe.count() + 10));
    const std::vector<Seen> seen = chain.stop();
    check_consistent_switch(seen);
    for (const Seen& s : seen) {
      CHECK((s.epoch == 2) == (s.sequence >= first));
    }
  }
  SUBCASE("Immediate: every node switches at commit (safe parameters only)") {
    Chain chain;
    chain.start();
    const auto commit =
        chain.instance->commit_config(fe_test::gains(1, 2, 3, fe::EffectBoundary::Immediate));
    REQUIRE(commit.ok());
    CHECK(commit->applied);
    CHECK(chain.instance->wait_config(2, 0).ok());
    const std::size_t after = chain.probe.count();
    REQUIRE(fe_test::wait_count(chain.probe, after + 60));
    const std::vector<Seen> seen = chain.stop();
    // Per node the switch happens once; packets created after it carry epoch 2 (packets b
    // processed before the commit may still be queued towards the sink: skip them).
    bool a_new = false;
    for (const Seen& s : seen) {
      const bool is_new = meta_double(s.metadata, "a.gain") == 2.0;
      CHECK((is_new || !a_new));
      a_new = a_new || is_new;
      CHECK(meta_int(s.metadata, "a.epoch") == (is_new ? 2 : 1));
    }
    for (std::size_t i = after + 40; i < seen.size(); ++i) {
      CHECK(seen[i].epoch == 2);
      CHECK(meta_double(seen[i].metadata, "b.gain") == 3.0);
    }
  }
}

TEST_CASE("Warm updates pause, drain, apply, warm up and resume the whole graph") {
  Chain chain;
  chain.start();
  const int warmups = chain.probe.warmups.load();
  fe::ConfigTransaction txn;
  txn.expected_epoch = 1;
  txn.set["a"].set("mode", std::string("precise"));
  txn.warm_timeout_ns = 30 * kSecond;
  const auto commit = chain.instance->commit_config(txn);
  INFO(commit.status().to_string());
  REQUIRE(commit.ok());
  CHECK(commit->mode == fe::UpdateMode::Warm);
  CHECK(commit->applied);
  CHECK(chain.probe.applies.load() == 1);
  CHECK(chain.probe.warmups.load() == warmups + 1);
  CHECK_FALSE(chain.probe.overlap.load());     // applied with no activation in flight
  CHECK(chain.probe.drained_at_apply.load());  // every emitted packet reached the sink
  CHECK(chain.instance->state() == fe::RunState::Running);
  const std::size_t after = chain.probe.count();
  REQUIRE(fe_test::wait_count(chain.probe, after + 10));
  const std::vector<Seen> seen = chain.stop();
  // Drained: every old packet was processed before the switch, none is left behind.
  bool switched = false;
  for (const Seen& s : seen) {
    switched = switched || s.epoch == 2;
    CHECK(s.epoch == (switched ? 2U : 1U));
  }
  CHECK(switched);
  {
    const std::scoped_lock lock(chain.probe.mutex);
    CHECK(chain.probe.applied_modes == std::vector<std::string>{"precise"});
  }

  SUBCASE("a semantic check on the merged values refuses the update") {
    fe::ConfigTransaction bad;
    bad.expected_epoch = 2;
    bad.set["a"].set("gain", 500.0);
    CHECK(chain.instance->commit_config(bad).status().code() == fe::StatusCode::InvalidArgument);
  }
}

TEST_CASE("A Warm update keeps a run the user paused paused") {
  Chain chain;
  chain.start();
  REQUIRE(chain.instance->pause().ok());
  fe_test::require_state(*chain.instance, fe::RunState::Paused);
  fe::ConfigTransaction txn;
  txn.expected_epoch = 1;
  txn.set["a"].set("mode", std::string("precise"));
  txn.warm_timeout_ns = 30 * kSecond;
  REQUIRE(chain.instance->commit_config(txn).ok());
  CHECK(chain.instance->state() == fe::RunState::Paused);
  CHECK(chain.probe.applies.load() == 1);
  REQUIRE(chain.instance->resume().ok());
  const std::size_t after = chain.probe.count();
  REQUIRE(fe_test::wait_count(chain.probe, after + 10));
  const std::vector<Seen> seen = chain.stop();
  CHECK(seen.back().epoch == 2);
}

TEST_CASE("A graceful stop racing a Warm update ends both") {
  for (int round = 0; round < 5; ++round) {
    CAPTURE(round);
    Chain chain;
    chain.start();
    fe::ConfigTransaction txn;
    txn.expected_epoch = 1;
    txn.set["a"].set("mode", std::string("precise"));
    txn.warm_timeout_ns = 30 * kSecond;
    fe::Status committed;
    std::thread warm([&] { committed = chain.instance->commit_config(txn).status(); });
    std::this_thread::sleep_for(std::chrono::microseconds(200 * round));
    (void)chain.instance->stop(fe::StopRequest::graceful(30 * kSecond));
    warm.join();
    // Either the update applied, or it found the run stopping.
    CHECK((committed.ok() || committed.code() == fe::StatusCode::FailedPrecondition));
    CHECK_FALSE(chain.probe.overlap.load());
    const fe::RunResult result = fe_test::wait_result(*chain.instance);
    CHECK(result.state == fe::RunState::Completed);
  }
}

TEST_CASE("Side inputs may cross epochs, normal inputs never mix them") {
  // main: unbounded source; calib: one value at epoch 1. The node's group pairs the main
  // packet with the latest calibration (Side role).
  ConfigProbe probe;
  fe::NodeRegistry registry;
  fe_test::register_config_types(registry, probe);
  fe_test::Recorder<std::pair<std::uint64_t, std::uint64_t>> bundles;  // main epoch, calib epoch
  fe::NodeDescriptor single = fe_test::describe("c.once", {}, {"out"});
  fe_test::NodeHooks once;
  once.process = [](fe::ProcessContext& ctx) {
    (void)ctx.emit(0, fe_test::seq_packet(0));
    ctx.source_done();
    return fe::Status();
  };
  fe_test::add_type(registry, single, once);
  fe::NodeDescriptor join = fe_test::describe("c.join", {"main", "calib"}, {});
  fe::InputGroupDescriptor group;
  group.id = "g";
  group.ports = {"main", "calib"};
  group.defaults = fe::InputGroupConfig::zip_by_order();
  group.defaults.roles = {{"calib", fe::PortRole::Side}};
  join.input_groups = {group};
  fe_test::NodeHooks hooks;
  hooks.process = [&bundles](fe::ProcessContext& ctx) {
    const fe::Packet* calib = ctx.input(1);
    bundles.add(
        {ctx.input(0)->header().config_epoch, calib != nullptr ? calib->header().config_epoch : 0});
    return fe::Status();
  };
  fe_test::add_type(registry, join, hooks);

  for (const bool cross : {true, false}) {
    CAPTURE(cross);
    bundles.clear();
    fe::NodeOptions options;
    fe::InputGroupConfig config = group.defaults;
    config.side_inputs_cross_epoch = cross;
    options.input_groups["g"] = config;
    fe::GraphBuilder builder("side", registry);
    builder.add_node("src", "c.source")
        .add_node("calib", "c.once")
        .add_node("join", "c.join", options)
        .connect({"src", "out"}, {"join", "main"})
        .connect({"calib", "out"}, {"join", "calib"});
    auto engine = fe_test::make_engine();
    auto instance = fe_test::instantiate(*engine, fe_test::build(builder));
    REQUIRE(instance->start(fe_test::stream_options()).ok());
    REQUIRE(fe_test::eventually([&] { return bundles.size() >= 10; }));
    fe::ConfigTransaction txn;
    txn.expected_epoch = 1;
    txn.boundary = fe::EffectBoundary::NextPacket;
    REQUIRE(instance->commit_config(txn).ok());
    REQUIRE(fe_test::eventually([&] {
      const auto values = bundles.values();
      std::size_t newer = 0;
      for (const auto& value : values) {
        newer += value.first == 2 ? 1 : 0;
      }
      return newer >= 10;
    }));
    REQUIRE(instance->stop(fe::StopRequest::graceful()).ok());
    (void)fe_test::wait_result(*instance);
    for (const auto& value : bundles.values()) {
      if (value.first == 1) {
        CHECK((value.second == 1 || value.second == 0));
      } else {
        // Epoch-2 bundles get the epoch-1 calibration only across epochs.
        CHECK(value.second == (cross ? 1U : 0U));
      }
    }
  }
}

TEST_CASE("A Run applies deployment and run config layers to its phase graphs") {
  ConfigProbe probe;
  fe::NodeRegistry registry;
  fe_test::register_config_types(registry, probe);
  fe::GraphBuilder builder("main", registry);
  builder.add_node("a", "c.gain")
      .add_node("sink", "c.sink")
      .add_input("in", {"a", "in"})
      .connect({"a", "out"}, {"sink", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);
  fe::RunPlanBuilder plan_builder("plan");
  plan_builder.set_phase(fe::PhaseKind::Main, graph);
  fe::Result<fe::RunPlan> plan = plan_builder.build();
  REQUIRE(plan.ok());
  auto engine = fe_test::make_engine();

  fe::RunRequest request;
  request.inputs[fe::PhaseKind::Main]["in"] = fe_test::seq_packets(3);
  // Packets carried over from another instance get this instance's epoch at the input.
  request.inputs[fe::PhaseKind::Main]["in"][1].header().config_epoch = 9;
  request.deployment.name = "line-1";
  request.deployment.params["a"].set("gain", 4.0);
  request.run_config["a"].set("label", std::string("scan-17"));
  const auto result = engine->run_plan(*plan, request);
  REQUIRE(result.ok());
  CHECK(result->outcome == fe::RunOutcome::Succeeded);
  const std::vector<Seen> seen = probe.snapshot();
  REQUIRE(seen.size() == 3);
  for (const Seen& s : seen) {
    CHECK(meta_double(s.metadata, "a.gain") == 4.0);
    CHECK(meta_int(s.metadata, "a.in") == 1);
    CHECK(s.epoch == 1);
  }

  fe::RunRequest unknown;
  unknown.run_config["ghost"].set("gain", 1.0);
  CHECK(engine->start_run(*plan, unknown).status().code() == fe::StatusCode::NotFound);
  // Schema checks happen before any phase runs; the semantic check when the phase starts.
  fe::RunRequest invalid;
  invalid.deployment.params["a"].set("gain", -5.0);
  CHECK(engine->start_run(*plan, invalid).status().code() == fe::StatusCode::OutOfRange);
  fe::RunRequest typo;
  typo.run_config["a"].set("gian", 1.0);
  CHECK(engine->start_run(*plan, typo).status().code() == fe::StatusCode::NotFound);
  fe::RunRequest semantic;
  semantic.run_config["a"].set("mode", std::string("precise")).set("gain", 500.0);
  const auto failed = engine->run_plan(*plan, semantic);
  REQUIRE(failed.ok());
  CHECK(failed->outcome == fe::RunOutcome::MainFailed);
  CHECK(failed->status.code() == fe::StatusCode::InvalidArgument);
}

TEST_CASE("effective_params resolves the layers the way instantiation does") {
  fe::ParamSpec gain;
  gain.id = "gain";
  gain.type = fe::ParamType::Double;
  gain.default_value = 1.0;
  fe::ParamSpec mode;
  mode.id = "mode";
  mode.type = fe::ParamType::String;
  fe::ParamSpec token;
  token.id = "token";
  token.type = fe::ParamType::String;
  token.sensitive = true;
  const std::vector<fe::ParamSpec> specs = {gain, mode, token};

  fe::ParamSet graph;
  graph.set("mode", fe::ParamValue{std::string("graph")})
      .set("gain", fe::ParamValue{std::int64_t{2}});
  fe::ParamSet deployment;
  deployment.set("mode", fe::ParamValue{std::string("deployment")})
      .set("token", fe::ParamValue{fe::SecretRef{"t"}});
  fe::ParamSet run;
  run.set("mode", fe::ParamValue{std::string("run")});
  fe::Result<fe::ParamSet> values = fe::effective_params(specs, graph, deployment, run);
  REQUIRE(values.ok());
  CHECK(*values->get<std::string>("mode") == "run");
  CHECK(*values->get<double>("gain") == 2.0);  // integer of a Double parameter converted
  CHECK(values->get<fe::SecretRef>("token")->name == "t");  // kept unresolved

  values = fe::effective_params(specs, {}, {}, {});
  CHECK(values.status().code() == fe::StatusCode::InvalidArgument);
  CHECK(values.status().message() == "parameter 'mode' has no default and no layer sets it");
}
