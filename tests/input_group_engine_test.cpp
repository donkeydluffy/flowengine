// Input Groups through the public API (PRD §10, §24.1 #6): declaration and validation,
// budgets, multi-group nodes under concurrent producers, timers, policies and metrics.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "test_support.h"

namespace {

using fe::InputGroupConfig;
using fe::MatchReason;
using fe::MissingPolicy;
using fe::PacketField;
using fe_test::describe;

constexpr std::int64_t kMs = 1'000'000;

fe::InputGroupDescriptor group(std::string id, std::vector<std::string> ports,
                               InputGroupConfig defaults,
                               std::vector<fe::MatcherKind> matchers = {}) {
  fe::InputGroupDescriptor result;
  result.id = std::move(id);
  result.ports = std::move(ports);
  result.defaults = std::move(defaults);
  result.matchers = std::move(matchers);
  return result;
}

fe::Packet packet(std::uint64_t id, std::int64_t time = 0) {
  fe::Packet result;
  result.header().packet_id = id;
  result.header().event_time_ns = time;
  return result;
}

fe::Packet keyed(std::uint64_t id, std::int64_t key, std::int64_t time = 0) {
  fe::Packet result = packet(id, time);
  REQUIRE(result.metadata().set_int("frame_id", key).ok());
  return result;
}

// What one activation saw.
struct Seen {
  std::size_t group = fe::kNoInputGroup;
  std::string group_id;
  std::size_t trigger = fe::NodeDescriptor::kNoPort;
  MatchReason reason = MatchReason::Complete;
  bool partial = false;
  bool defaulted = false;
  // Packet IDs per input port.
  std::vector<std::vector<std::uint64_t>> ids;
};

Seen observe(const fe::ProcessContext& ctx, std::size_t ports) {
  Seen seen;
  const fe::MatchInfo& match = ctx.match();
  seen.group = match.group;
  seen.group_id = std::string(match.group_id);
  seen.trigger = match.trigger_port;
  seen.reason = match.reason;
  seen.partial = match.partial;
  seen.defaulted = match.defaulted;
  seen.ids.resize(ports);
  for (std::size_t port = 0; port < ports; ++port) {
    for (std::size_t i = 0; i < ctx.input_count(port); ++i) {
      seen.ids[port].push_back(ctx.input(port, i)->header().packet_id);
    }
  }
  return seen;
}

// Registers `descriptor` whose process() records every activation.
void add_recording_type(fe::NodeRegistry& registry, const fe::NodeDescriptor& descriptor,
                        fe_test::Recorder<Seen>& seen) {
  fe_test::NodeHooks hooks;
  const std::size_t ports = descriptor.inputs.size();
  hooks.process = [&seen, ports](fe::ProcessContext& ctx) {
    seen.add(observe(ctx, ports));
    return fe::Status();
  };
  fe_test::add_type(registry, descriptor, hooks);
}

// A two-port ExactKey join on metadata "frame_id" with the given defaults.
fe::NodeDescriptor join_type(const InputGroupConfig& config,
                             std::vector<std::string> outputs = {}) {
  fe::NodeDescriptor descriptor = describe("t.join", {"left", "right"}, outputs);
  descriptor.input_groups.push_back(group(
      "pair", {"left", "right"}, config, {fe::MatcherKind::ExactKey, fe::MatcherKind::ZipByOrder}));
  return descriptor;
}

InputGroupConfig exact_key() {
  return InputGroupConfig::exact_key({PacketField::metadata("frame_id")});
}

fe::GraphRevision join_graph(const fe::NodeRegistry& registry, fe::NodeOptions options = {}) {
  fe::GraphBuilder builder("g", registry);
  builder.add_node("j", "t.join", std::move(options))
      .add_input("left", {"j", "left"})
      .add_input("right", {"j", "right"});
  return fe_test::build(builder);
}

// Like join_graph, but port "right" is fed by a source that emits nothing and ends after
// `hold`: the port stays open (no End-of-Stream) until then, so incomplete matches wait for
// their timeout instead of resolving at once by EndOfInput.
fe::GraphRevision join_graph_open_right(fe::NodeRegistry& registry, std::chrono::milliseconds hold,
                                        fe::NodeOptions options = {}) {
  fe_test::NodeHooks hooks;
  hooks.process = [hold](fe::ProcessContext& ctx) {
    std::this_thread::sleep_for(hold);
    ctx.source_done();
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.hold", {}, {"out"}), hooks);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("j", "t.join", std::move(options))
      .add_node("h", "t.hold")
      .add_input("left", {"j", "left"})
      .connect({"h", "out"}, {"j", "right"});
  return fe_test::build(builder);
}

fe::InputGroupMetrics group_metrics(const fe::GraphInstance& instance, const std::string& node,
                                    const std::string& id) {
  for (fe::InputGroupMetrics& metrics : instance.input_group_metrics()) {
    if (metrics.node == node && metrics.group == id) {
      return metrics;
    }
  }
  FAIL("no metrics for " << node << "/" << id);
  return {};
}

}  // namespace

// ---- §24.1 #6 ----

TEST_CASE(
    "one node with ExactKey, NearestTimestamp, LatestBefore and AnyInput groups under "
    "concurrent producers") {
  constexpr std::int64_t kFrames = 120;
  constexpr std::int64_t kFramePeriod = 10 * kMs;
  constexpr std::int64_t kImuPeriod = 4 * kMs;
  constexpr std::int64_t kCalibPeriod = 35 * kMs;
  constexpr std::int64_t kTolerance = 3 * kMs;
  constexpr std::uint64_t kCommands = 40;

  fe::NodeDescriptor descriptor =
      describe("t.fusion", {"left", "right", "frame_ts", "imu", "calib_req", "calib", "command"},
               {}, fe::Concurrency::max_concurrency(2));
  descriptor.input_groups = {
      group("stereo", {"left", "right"}, exact_key()),
      group("pose", {"frame_ts", "imu"},
            InputGroupConfig::nearest_timestamp("frame_ts", kTolerance)),
      group("calibration", {"calib_req", "calib"}, InputGroupConfig::latest_before("calib_req")),
      group("control", {"command"}, InputGroupConfig::any_input()),
  };
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  add_recording_type(registry, descriptor, seen);

  fe::GraphBuilder builder("fusion", registry);
  builder.add_node("f", "t.fusion");
  for (const fe::PortDescriptor& port : descriptor.inputs) {
    builder.add_input(port.id, {"f", port.id});
  }
  const fe::GraphRevision graph = fe_test::build(builder);
  fe::EngineOptions options;
  options.default_domain_workers = 6;
  const auto engine = fe_test::make_engine(std::move(options));

  // Inputs. Right frames arrive shuffled within blocks of 8 (out of order).
  std::mt19937 random(7);
  fe::SingleShotRequest request;
  std::vector<std::int64_t> right_keys;
  for (std::int64_t k = 0; k < kFrames; ++k) {
    request.inputs["left"].push_back(keyed(static_cast<std::uint64_t>(1000 + k), k));
    right_keys.push_back(k);
    request.inputs["frame_ts"].push_back(packet(static_cast<std::uint64_t>(k), k * kFramePeriod));
    request.inputs["calib_req"].push_back(packet(static_cast<std::uint64_t>(k), k * kFramePeriod));
  }
  for (std::size_t block = 0; block < right_keys.size(); block += 8) {
    std::shuffle(
        right_keys.begin() + static_cast<std::ptrdiff_t>(block),
        right_keys.begin() + static_cast<std::ptrdiff_t>(std::min(block + 8, right_keys.size())),
        random);
  }
  for (const std::int64_t k : right_keys) {
    request.inputs["right"].push_back(keyed(static_cast<std::uint64_t>(2000 + k), k));
  }
  std::vector<std::int64_t> imu_times;
  for (std::int64_t t = kMs; t <= kFrames * kFramePeriod + 20 * kMs; t += kImuPeriod) {
    imu_times.push_back(t);
    request.inputs["imu"].push_back(packet(static_cast<std::uint64_t>(t), t));
  }
  std::vector<std::int64_t> calib_times;
  for (std::int64_t t = 0; t <= kFrames * kFramePeriod + kCalibPeriod; t += kCalibPeriod) {
    calib_times.push_back(t);
    request.inputs["calib"].push_back(packet(static_cast<std::uint64_t>(t), t));
  }
  for (std::uint64_t i = 0; i < kCommands; ++i) {
    request.inputs["command"].push_back(packet(9000 + i));
  }

  fe::Result<std::unique_ptr<fe::GraphInstance>> instance = engine->instantiate(graph);
  REQUIRE(instance.ok());
  const fe::Result<fe::SingleShotResult> result = (*instance)->run_single_shot(std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());

  std::map<std::string, std::vector<Seen>> by_group;
  for (const Seen& entry : seen.values()) {
    by_group[entry.group_id].push_back(entry);
  }
  // Every bundle carries only its own group's ports, and reports its group index.
  struct Layout {
    const char* id;
    std::size_t index;
    std::size_t first_port;
    std::size_t port_count;
  };
  const std::array<Layout, 4> layout = {
      {{"stereo", 0, 0, 2}, {"pose", 1, 2, 2}, {"calibration", 2, 4, 2}, {"control", 3, 6, 1}}};
  for (const auto& group_entries : by_group) {
    const std::string& id = group_entries.first;
    const auto it = std::find_if(layout.begin(), layout.end(),
                                 [&](const Layout& entry) { return id == entry.id; });
    REQUIRE(it != layout.end());
    for (const Seen& entry : group_entries.second) {
      CHECK(entry.group == it->index);
      for (std::size_t port = 0; port < entry.ids.size(); ++port) {
        if (port < it->first_port || port >= it->first_port + it->port_count) {
          CHECK(entry.ids[port].empty());
        }
      }
    }
  }

  // ExactKey: every frame pair has equal keys.
  REQUIRE(by_group["stereo"].size() == static_cast<std::size_t>(kFrames));
  std::vector<std::int64_t> stereo_keys;
  for (const Seen& entry : by_group["stereo"]) {
    REQUIRE(entry.ids[0].size() == 1);
    REQUIRE(entry.ids[1].size() == 1);
    CHECK(entry.ids[0][0] - 1000 == entry.ids[1][0] - 2000);
    CHECK(entry.reason == MatchReason::Complete);
    stereo_keys.push_back(static_cast<std::int64_t>(entry.ids[0][0]) - 1000);
  }
  std::sort(stereo_keys.begin(), stereo_keys.end());
  for (std::int64_t k = 0; k < kFrames; ++k) {
    CHECK(stereo_keys[static_cast<std::size_t>(k)] == k);
  }

  // NearestTimestamp: the nearest IMU sample within tolerance (ties to the earlier one).
  REQUIRE(by_group["pose"].size() == static_cast<std::size_t>(kFrames));
  for (const Seen& entry : by_group["pose"]) {
    REQUIRE(entry.ids[2].size() == 1);
    const auto frame_time = static_cast<std::int64_t>(entry.ids[2][0]) * kFramePeriod;
    std::int64_t expected = -1;
    for (const std::int64_t t : imu_times) {
      const std::int64_t d = t > frame_time ? t - frame_time : frame_time - t;
      const std::int64_t best =
          expected < 0 ? -1
                       : (expected > frame_time ? expected - frame_time : frame_time - expected);
      if (d <= kTolerance && (expected < 0 || d < best)) {
        expected = t;
      }
    }
    CAPTURE(frame_time);
    REQUIRE(entry.ids[3].size() == 1);
    CHECK(static_cast<std::int64_t>(entry.ids[3][0]) == expected);
    CHECK(entry.trigger == 2);
  }

  // LatestBefore: the latest calibration at or before the frame time.
  REQUIRE(by_group["calibration"].size() == static_cast<std::size_t>(kFrames));
  for (const Seen& entry : by_group["calibration"]) {
    const auto frame_time = static_cast<std::int64_t>(entry.ids[4][0]) * kFramePeriod;
    REQUIRE(entry.ids[5].size() == 1);
    CHECK(static_cast<std::int64_t>(entry.ids[5][0]) == (frame_time / kCalibPeriod) * kCalibPeriod);
    CHECK(entry.trigger == 4);
  }

  // AnyInput: every command, each reporting the command port.
  REQUIRE(by_group["control"].size() == kCommands);
  for (const Seen& entry : by_group["control"]) {
    CHECK(entry.trigger == 6);
    CHECK(entry.ids[6].size() == 1);
  }

  for (const fe::InputGroupMetrics& metrics : (*instance)->input_group_metrics()) {
    CHECK(metrics.buffered_packets == 0);
    CHECK(metrics.peak_packets <= metrics.max_packets);
    CHECK(metrics.timeouts == 0);
  }
  CHECK(group_metrics(**instance, "f", "stereo").match_success_rate == 1.0);
  CHECK(group_metrics(**instance, "f", "stereo").complete == static_cast<std::uint64_t>(kFrames));
}

// ---- Declaration and validation ----

TEST_CASE("node types must declare consistent Input Groups") {
  fe::NodeRegistry registry;
  const auto check = [&](const fe::NodeDescriptor& descriptor, const std::string& expected) {
    const fe::Status status = registry.register_node(
        descriptor, [] { return std::unique_ptr<fe::Node>(new fe_test::LambdaNode({})); });
    INFO(status.to_string());
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
    CHECK(status.message().find(expected) != std::string::npos);
  };
  fe::NodeDescriptor ungrouped = describe("t.bad", {"a", "b"}, {});
  ungrouped.input_groups.push_back(group("g", {"a"}, InputGroupConfig::any_input()));
  check(ungrouped, "input port 'b' belongs to no input group");

  fe::NodeDescriptor twice = describe("t.bad", {"a"}, {});
  twice.input_groups.push_back(group("g", {"a"}, InputGroupConfig::any_input()));
  twice.input_groups.push_back(group("h", {"a"}, InputGroupConfig::any_input()));
  check(twice, "input port 'a' already belongs to group 'g'");

  fe::NodeDescriptor duplicate = describe("t.bad", {"a", "b"}, {});
  duplicate.input_groups.push_back(group("g", {"a"}, InputGroupConfig::any_input()));
  duplicate.input_groups.push_back(group("g", {"b"}, InputGroupConfig::any_input()));
  check(duplicate, "input group id 'g' is not unique");

  fe::NodeDescriptor bad_default = describe("t.bad", {"a", "b"}, {});
  bad_default.input_groups.push_back(
      group("g", {"a", "b"}, InputGroupConfig::nearest_timestamp("c", 1)));
  check(bad_default, "input group 'g': default configuration: primary_port 'c'");

  fe::NodeDescriptor unsupported_default = describe("t.bad", {"a"}, {});
  unsupported_default.input_groups.push_back(
      group("g", {"a"}, InputGroupConfig::any_input(), {fe::MatcherKind::ZipByOrder}));
  check(unsupported_default, "the default matcher AnyInput is not among the supported matchers");
}

TEST_CASE("GraphBuilder validates per-instance group configuration") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  add_recording_type(registry, join_type(exact_key()), seen);

  SUBCASE("unknown group") {
    fe::NodeOptions options;
    options.input_groups["nope"] = exact_key();
    fe::GraphBuilder builder("g", registry);
    builder.add_node("j", "t.join", options);
    const fe::Status status = builder.build().status();
    CHECK(status.code() == fe::StatusCode::NotFound);
    CHECK(status.message() == "graph 'g': node 'j': unknown input group 'nope'");
  }
  SUBCASE("matcher not supported by the type") {
    fe::NodeOptions options;
    options.input_groups["pair"] = InputGroupConfig::any_input();
    fe::GraphBuilder builder("g", registry);
    builder.add_node("j", "t.join", options);
    const fe::Status status = builder.build().status();
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
    CHECK(status.message() ==
          "graph 'g': node 'j': input group 'pair': matcher AnyInput is not "
          "supported by the node type for this group");
  }
  SUBCASE("a Required port must be connected") {
    fe::NodeDescriptor descriptor = describe("t.opt", {"a", "b"}, {});
    descriptor.inputs[1].required = false;
    descriptor.input_groups.push_back(group("g", {"a", "b"}, InputGroupConfig::any_input()));
    add_recording_type(registry, descriptor, seen);
    fe::GraphBuilder builder("g", registry);
    builder.add_node("o", "t.opt").add_input("a", {"o", "a"});
    const fe::Status status = builder.build().status();
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
    CHECK(status.message() ==
          "graph 'g': input port 'o.b' is Required in input group 'g' but is "
          "not connected");
    fe::NodeOptions optional;
    InputGroupConfig config = InputGroupConfig::any_input();
    config.roles.push_back(fe::PortRoleBinding{"b", fe::PortRole::Optional});
    optional.input_groups["g"] = config;
    fe::GraphBuilder fixed("g", registry);
    fixed.add_node("o", "t.opt", optional).add_input("a", {"o", "a"});
    CHECK(fixed.build().ok());
  }
  SUBCASE("the selected configuration is recorded in the revision") {
    fe::NodeOptions options;
    options.input_groups["pair"] = InputGroupConfig::zip_by_order();
    const fe::GraphRevision graph = join_graph(registry, options);
    const fe::GraphNode* node = graph.find_node("j");
    REQUIRE(node != nullptr);
    REQUIRE(node->input_groups.size() == 1);
    CHECK(node->input_groups[0].config.matcher == fe::MatcherKind::ZipByOrder);
  }
}

TEST_CASE("matcher budgets at node, graph and engine level") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  InputGroupConfig config = exact_key();
  config.max_packets = 10;
  config.max_bytes = 1000;
  add_recording_type(registry, join_type(config), seen);

  SUBCASE("node") {
    fe::NodeOptions options;
    options.matcher_budget.max_bytes = 999;
    fe::GraphBuilder builder("g", registry);
    builder.add_node("j", "t.join", options)
        .add_input("left", {"j", "left"})
        .add_input("right", {"j", "right"});
    const fe::Status status = builder.build().status();
    CHECK(status.code() == fe::StatusCode::ResourceExhausted);
    CHECK(status.message() ==
          "graph 'g': node 'j': node matcher budget exceeded: group buffers "
          "need 1000 bytes, more than the budget of 999");
  }
  SUBCASE("graph") {
    fe::GraphBuilder builder("g", registry);
    builder.add_node("a", "t.join")
        .add_node("b", "t.join")
        .add_input("al", {"a", "left"})
        .add_input("ar", {"a", "right"})
        .add_input("bl", {"b", "left"})
        .add_input("br", {"b", "right"})
        .set_matcher_budget(fe::MatcherBudget{19, 0});
    const fe::Status status = builder.build().status();
    CHECK(status.code() == fe::StatusCode::ResourceExhausted);
    CHECK(status.message() ==
          "graph 'g': graph matcher budget exceeded: group buffers need 20 "
          "packets, more than the budget of 19");
    builder.set_matcher_budget(fe::MatcherBudget{20, 2000});
    const fe::GraphRevision graph = fe_test::build(builder);
    CHECK(graph.matcher_demand().max_packets == 20);
    CHECK(graph.matcher_demand().max_bytes == 2000);
  }
  SUBCASE("engine: instances reserve their demand until destroyed") {
    fe::EngineOptions options;
    options.matcher_budget.max_bytes = 1500;
    const auto engine = fe_test::make_engine(std::move(options));
    const fe::GraphRevision graph = join_graph(registry);
    fe::Result<std::unique_ptr<fe::GraphInstance>> first = engine->instantiate(graph);
    REQUIRE(first.ok());
    const fe::Status second = engine->instantiate(graph).status();
    CHECK(second.code() == fe::StatusCode::ResourceExhausted);
    CHECK(second.message().find("the engine's matcher budget is exhausted") != std::string::npos);
    first.value().reset();
    CHECK(engine->instantiate(graph).ok());
  }
}

TEST_CASE("the implicit group can be overridden per instance") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  add_recording_type(registry, describe("t.plain", {"a", "b"}, {}), seen);
  fe::NodeOptions options;
  options.input_groups[std::string(fe::kDefaultInputGroup)] = InputGroupConfig::any_input();
  fe::GraphBuilder builder("g", registry);
  builder.add_node("p", "t.plain", options).add_input("a", {"p", "a"}).add_input("b", {"p", "b"});
  const auto engine = fe_test::make_engine();
  fe::SingleShotRequest request;
  request.inputs["a"] = {packet(1), packet(2)};
  REQUIRE(engine->run_single_shot(fe_test::build(builder), std::move(request)).ok());
  CHECK(seen.size() == 2);  // the default ZipByOrder would have waited for b
  for (const Seen& entry : seen.values()) {
    CHECK(entry.group_id == "default");
    CHECK(entry.trigger == 0);
  }
}

// ---- Timers ----

TEST_CASE("a timeout fires without new input arriving") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  InputGroupConfig config = exact_key();
  config.timeout_ns = 50 * kMs;
  config.missing = MissingPolicy::EmitPartial;
  add_recording_type(registry, join_type(config), seen);
  const auto engine = fe_test::make_engine();
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
      engine->instantiate(join_graph_open_right(registry, std::chrono::milliseconds(300)));
  REQUIRE(instance.ok());
  fe::SingleShotRequest request;
  request.inputs["left"] = {keyed(1, 7)};
  const auto started = std::chrono::steady_clock::now();
  const fe::Result<fe::SingleShotResult> result = (*instance)->run_single_shot(std::move(request));
  const auto elapsed = std::chrono::steady_clock::now() - started;
  REQUIRE(result.ok());
  CHECK(elapsed >= std::chrono::milliseconds(50));
  const std::vector<Seen> values = seen.values();
  REQUIRE(values.size() == 1);
  CHECK(values[0].reason == MatchReason::Timeout);
  CHECK(values[0].partial);
  CHECK(values[0].ids[0] == std::vector<std::uint64_t>{1});
  const fe::InputGroupMetrics metrics = group_metrics(**instance, "j", "pair");
  CHECK(metrics.timeouts == 1);
  CHECK(metrics.incomplete == 1);
  CHECK(metrics.partial == 1);
  CHECK(metrics.total_wait_ns >= static_cast<std::uint64_t>(50 * kMs));
}

TEST_CASE("timeouts that fall due while the node is busy or backpressured still fire") {
  fe::NodeRegistry registry;
  InputGroupConfig config = exact_key();
  config.timeout_ns = 20 * kMs;
  config.missing = MissingPolicy::EmitPartial;
  std::atomic<int> processed{0};
  fe_test::Gate sink_gate;
  std::atomic<int> sunk{0};
  fe_test::NodeHooks join_hooks;
  join_hooks.process = [&](fe::ProcessContext& ctx) {
    if (processed.fetch_add(1) == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(60));  // busy past the deadline
    }
    const fe::PacketRef first = ctx.input_count(0) > 0 ? ctx.input_ref(0) : ctx.input_ref(1);
    return ctx.emit(0, first);
  };
  fe_test::add_type(registry, join_type(config, {"out"}), join_hooks);
  fe_test::NodeHooks sink_hooks;
  sink_hooks.process = [&](fe::ProcessContext&) {
    if (sunk.fetch_add(1) == 1) {
      sink_gate.wait();  // hold the second packet so the join's output edge stays full
    }
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.sink", {"in"}, {}), sink_hooks);
  fe_test::NodeHooks hold_hooks;  // keeps "right" open until every timeout fired
  hold_hooks.process = [](fe::ProcessContext& ctx) {
    std::this_thread::sleep_for(std::chrono::milliseconds(600));
    ctx.source_done();
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.hold", {}, {"out"}), hold_hooks);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("j", "t.join")
      .add_node("s", "t.sink")
      .add_node("h", "t.hold")
      .add_input("left", {"j", "left"})
      .connect({"h", "out"}, {"j", "right"})
      .connect({"j", "out"}, {"s", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 1));
  const auto engine = fe_test::make_engine();
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
      engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());

  std::atomic<bool> finished{false};
  std::atomic<bool> watchdog_fired{false};
  std::thread watchdog([&] {
    const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
    while (!finished.load() && std::chrono::steady_clock::now() < deadline) {
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
    if (!finished.load()) {
      watchdog_fired.store(true);
      sink_gate.open();
      (*instance)->cancel();
    }
  });
  std::thread opener([&] {
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    sink_gate.open();
  });
  fe::SingleShotRequest request;
  request.inputs["left"] = {keyed(1, 1), keyed(2, 2), keyed(3, 3), keyed(4, 4)};
  const fe::Status status = (*instance)->run_single_shot(std::move(request)).status();
  finished.store(true);
  watchdog.join();
  opener.join();
  INFO(status.to_string());
  CHECK(status.ok());
  CHECK_FALSE(watchdog_fired.load());
  CHECK(processed.load() == 4);
  CHECK(sunk.load() == 4);
  CHECK(group_metrics(**instance, "j", "pair").timeouts == 4);
}

// ---- Policies through the engine ----

TEST_CASE("FailRun fails the run with a clear status") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  SUBCASE("after a timeout: DeadlineExceeded") {
    InputGroupConfig config = exact_key();
    config.timeout_ns = 10 * kMs;
    config.missing = MissingPolicy::FailRun;
    add_recording_type(registry, join_type(config), seen);
    fe::SingleShotRequest request;
    request.inputs["left"] = {keyed(1, 1)};
    const fe::Status status =
        fe_test::make_engine()
            ->run_single_shot(join_graph_open_right(registry, std::chrono::milliseconds(300)),
                              std::move(request))
            .status();
    CHECK(status.code() == fe::StatusCode::DeadlineExceeded);
    CHECK(status.message() ==
          "graph 'g': node 'j' (type t.join) input matching failed: input group 'pair' "
          "(ExactKey): incomplete match (missing Required port(s) 'right') resolved by Timeout; "
          "missing policy FailRun");
  }
  SUBCASE("at the end of input: FailedPrecondition") {
    InputGroupConfig config = exact_key();
    config.missing = MissingPolicy::FailRun;
    add_recording_type(registry, join_type(config), seen);
    fe::SingleShotRequest request;
    request.inputs["right"] = {keyed(1, 1)};
    const fe::Status status =
        fe_test::make_engine()->run_single_shot(join_graph(registry), std::move(request)).status();
    CHECK(status.code() == fe::StatusCode::FailedPrecondition);
    CHECK(status.message().find("missing Required port(s) 'left') resolved by EndOfInput") !=
          std::string::npos);
  }
  CHECK(seen.size() == 0);
}

TEST_CASE("missing policies at the end of input") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  fe::SingleShotRequest request;
  request.inputs["left"] = {keyed(1, 1), keyed(2, 2)};
  request.inputs["right"] = {keyed(3, 2)};
  SUBCASE("Wait leaves the packets unconsumed") {
    add_recording_type(registry, join_type(exact_key()), seen);
    const fe::Result<fe::SingleShotResult> result =
        fe_test::make_engine()->run_single_shot(join_graph(registry), std::move(request));
    REQUIRE(result.ok());
    CHECK(seen.size() == 1);
    CHECK(result->stats.unconsumed_packets == 1);
  }
  SUBCASE("DropIncomplete drops them") {
    InputGroupConfig config = exact_key();
    config.missing = MissingPolicy::DropIncomplete;
    add_recording_type(registry, join_type(config), seen);
    const fe::Result<fe::SingleShotResult> result =
        fe_test::make_engine()->run_single_shot(join_graph(registry), std::move(request));
    REQUIRE(result.ok());
    CHECK(seen.size() == 1);
    CHECK(result->stats.unconsumed_packets == 0);
  }
  SUBCASE("UseDefault fills the missing port") {
    InputGroupConfig config = exact_key();
    config.missing = MissingPolicy::UseDefault;
    config.defaults = {fe::DefaultInput{"left", packet(50)}, fe::DefaultInput{"right", packet(60)}};
    add_recording_type(registry, join_type(config), seen);
    REQUIRE(fe_test::make_engine()->run_single_shot(join_graph(registry), std::move(request)).ok());
    const std::vector<Seen> values = seen.values();
    REQUIRE(values.size() == 2);
    // "right" ends after its packet, so packet 1 may resolve before or after the 2+3 match.
    const auto defaulted = std::find_if(values.begin(), values.end(),
                                        [](const Seen& entry) { return entry.defaulted; });
    REQUIRE(defaulted != values.end());
    CHECK(defaulted->reason == MatchReason::EndOfInput);
    CHECK(defaulted->ids[0] == std::vector<std::uint64_t>{1});
    CHECK(defaulted->ids[1] == std::vector<std::uint64_t>{60});
  }
}

TEST_CASE("late packets go to the declared late output port, sharing their payload") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  InputGroupConfig config = exact_key();
  config.watermark = fe::WatermarkSource::EventTime;
  config.late = fe::LatePolicy::SideOutput;
  config.late_output_port = "late";
  add_recording_type(registry, join_type(config, {"out", "late"}), seen);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("j", "t.join")
      .add_input("left", {"j", "left"})
      .add_input("right", {"j", "right"})
      .add_output("late", {"j", "late"});
  const fe::BufferPool pool = fe_test::make_pool(256, 4);
  const fe::BufferHandle payload = fe_test::make_filled(pool, 64);
  fe::Packet late = keyed(2, 2, 10);
  REQUIRE(late.add_payload(fe::BufferView(payload)).ok());
  fe::SingleShotRequest request;
  request.inputs["left"] = {keyed(1, 1, 100), std::move(late)};
  request.inputs["right"] = {keyed(3, 1, 100)};
  fe::CopyStats& copies = fe::global_copy_stats();
  const fe::CopyStatsSnapshot before = copies.snapshot();
  const fe::Result<fe::SingleShotResult> result =
      fe_test::make_engine()->run_single_shot(fe_test::build(builder), std::move(request));
  REQUIRE(result.ok());
  const std::vector<fe::PacketRef>& forwarded = result->outputs.at("late");
  REQUIRE(forwarded.size() == 1);
  CHECK(forwarded[0]->header().packet_id == 2);
  CHECK(forwarded[0]->payload(0).data() == payload.data());  // zero copy
  CHECK(copies.snapshot().bytes_copied == before.bytes_copied);
  CHECK(seen.size() == 1);
}

TEST_CASE("matched bundles share payload buffers") {
  fe::NodeRegistry registry;
  const fe::BufferPool pool = fe_test::make_pool(1024, 4);
  const fe::BufferHandle left = fe_test::make_filled(pool, 512);
  const fe::BufferHandle right = fe_test::make_filled(pool, 512);
  std::atomic<bool> shared{false};
  fe_test::NodeHooks hooks;
  hooks.process = [&](fe::ProcessContext& ctx) {
    shared.store(ctx.input(0)->payload(0).data() == left.data() &&
                 ctx.input(1)->payload(0).data() == right.data());
    return fe::Status();
  };
  fe_test::add_type(registry, join_type(exact_key()), hooks);
  fe::SingleShotRequest request;
  fe::Packet a = keyed(1, 1);
  REQUIRE(a.add_payload(fe::BufferView(left)).ok());
  fe::Packet b = keyed(2, 1);
  REQUIRE(b.add_payload(fe::BufferView(right)).ok());
  request.inputs["left"].push_back(std::move(a));
  request.inputs["right"].push_back(std::move(b));
  REQUIRE(fe_test::make_engine()->run_single_shot(join_graph(registry), std::move(request)).ok());
  CHECK(shared.load());
}

// ---- Bounded buffers under a flood ----

TEST_CASE("group buffers stay bounded under a flood of unmatched packets") {
  constexpr std::size_t kPackets = 300;
  const fe::BufferPool pool = fe_test::make_pool(512, 1024);
  const auto flood = [&] {
    fe::SingleShotRequest request;
    for (std::size_t i = 0; i < kPackets; ++i) {
      // Left keys are even, right keys odd: nothing ever matches.
      fe::Packet a = keyed(i, static_cast<std::int64_t>(2 * i));
      REQUIRE(a.add_payload(fe::BufferView(fe_test::make_filled(pool, 512))).ok());
      fe::Packet b = keyed(10000 + i, static_cast<std::int64_t>((2 * i) + 1));
      REQUIRE(b.add_payload(fe::BufferView(fe_test::make_filled(pool, 512))).ok());
      request.inputs["left"].push_back(std::move(a));
      request.inputs["right"].push_back(std::move(b));
    }
    return request;
  };
  for (const fe::OverflowPolicy policy :
       {fe::OverflowPolicy::DropOldest, fe::OverflowPolicy::DropNewest}) {
    CAPTURE(fe::overflow_policy_name(policy));
    fe::NodeRegistry registry;
    fe_test::Recorder<Seen> seen;
    InputGroupConfig config = exact_key();
    config.overflow = policy;
    config.max_packets = 16;
    config.max_bytes = 6 * 512;
    add_recording_type(registry, join_type(config), seen);
    const auto engine = fe_test::make_engine();
    fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
        engine->instantiate(join_graph(registry));
    REQUIRE(instance.ok());
    const fe::Result<fe::SingleShotResult> result = (*instance)->run_single_shot(flood());
    REQUIRE(result.ok());
    const fe::InputGroupMetrics metrics = group_metrics(**instance, "j", "pair");
    CHECK(metrics.candidates == 2 * kPackets);
    CHECK(metrics.peak_bytes <= 6 * 512);
    CHECK(metrics.peak_packets <= 6);
    CHECK(metrics.overflows > 0);
    CHECK(metrics.dropped + result->stats.unconsumed_packets == 2 * kPackets);
    CHECK(metrics.match_success_rate == 0.0);
    CHECK(seen.size() == 0);
    instance.value().reset();
    CHECK(pool.stats().in_use_blocks == 0);
  }
  SUBCASE("Block backpressures the producers and the stall is reported") {
    fe::NodeRegistry registry;
    fe_test::Recorder<Seen> seen;
    InputGroupConfig config = exact_key();
    config.max_packets = 16;
    add_recording_type(registry, join_type(config), seen);
    const fe::Status status =
        fe_test::make_engine()->run_single_shot(join_graph(registry), flood()).status();
    CHECK(status.code() == fe::StatusCode::Aborted);
    CHECK(status.message().find("cannot form an activation") != std::string::npos);
    CHECK(pool.stats().in_use_blocks == 0);
  }
  SUBCASE("Block with a timeout keeps flowing") {
    fe::NodeRegistry registry;
    fe_test::Recorder<Seen> seen;
    InputGroupConfig config = exact_key();
    config.max_packets = 16;
    config.timeout_ns = kMs;
    config.missing = MissingPolicy::DropIncomplete;
    add_recording_type(registry, join_type(config), seen);
    const auto engine = fe_test::make_engine();
    fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
        engine->instantiate(join_graph(registry));
    REQUIRE(instance.ok());
    REQUIRE((*instance)->run_single_shot(flood()).ok());
    const fe::InputGroupMetrics metrics = group_metrics(**instance, "j", "pair");
    CHECK(metrics.peak_packets <= 16);
    CHECK(metrics.dropped == 2 * kPackets);
    CHECK(metrics.timeouts > 0);
  }
}

TEST_CASE("source and flush activations report no input group") {
  fe::NodeRegistry registry;
  std::atomic<int> checked{0};
  fe_test::NodeHooks source_hooks;
  source_hooks.process = [&](fe::ProcessContext& ctx) {
    CHECK(ctx.match().group == fe::kNoInputGroup);
    checked.fetch_add(1);
    ctx.source_done();
    return fe::Status();
  };
  source_hooks.flush = source_hooks.process;
  fe_test::add_type(registry, describe("t.src", {}, {}), source_hooks);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("s", "t.src");
  REQUIRE(fe_test::make_engine()->run_single_shot(fe_test::build(builder), {}).ok());
  CHECK(checked.load() == 2);
}

// ---- Regressions found in review ----

TEST_CASE("backpressure into a group that resolves at the end of input is not a stall") {
  fe::NodeRegistry registry;
  fe_test::NodeHooks splitter;
  splitter.process = [](fe::ProcessContext& ctx) {
    for (std::uint64_t i = 0; i < 20; ++i) {
      FE_RETURN_IF_ERROR(ctx.emit(0, packet(i)));
    }
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.split", {"in"}, {"out"}), splitter);
  fe_test::Recorder<Seen> seen;
  InputGroupConfig zip = InputGroupConfig::zip_by_order();
  zip.missing = MissingPolicy::EmitPartial;
  fe::NodeDescriptor descriptor = describe("t.zip", {"a", "b"}, {});
  descriptor.input_groups.push_back(group("pair", {"a", "b"}, zip));
  add_recording_type(registry, descriptor, seen);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("s", "t.split")
      .add_node("z", "t.zip")
      .add_input("in", {"s", "in"})
      .add_input("b", {"z", "b"})
      .connect({"s", "out"}, {"z", "a"});
  fe::SingleShotRequest request;
  request.inputs["in"] = {packet(100)};
  const fe::Status status =
      fe_test::make_engine()->run_single_shot(fe_test::build(builder), std::move(request)).status();
  INFO(status.to_string());
  CHECK(status.ok());
  CHECK(seen.size() == 20);
}

TEST_CASE("delivered values kept for reuse are not unconsumed") {
  fe::NodeRegistry registry;
  fe_test::Recorder<Seen> seen;
  fe::NodeDescriptor descriptor = describe("t.latest", {"main", "cfg"}, {});
  descriptor.input_groups.push_back(
      group("g", {"main", "cfg"}, InputGroupConfig::latest_value("main")));
  add_recording_type(registry, descriptor, seen);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("l", "t.latest").add_input("main", {"l", "main"}).add_input("cfg", {"l", "cfg"});
  const auto engine = fe_test::make_engine();
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
      engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  // Under Wait the main packets wait for the value, so all three use it.
  fe::SingleShotRequest request;
  request.inputs["main"] = {packet(1), packet(2), packet(3)};
  request.inputs["cfg"] = {packet(9)};
  const fe::Result<fe::SingleShotResult> result = (*instance)->run_single_shot(std::move(request));
  REQUIRE(result.ok());
  CHECK(seen.size() == 3);
  CHECK(result->stats.unconsumed_packets == 0);  // cfg 9 was delivered and kept for reuse
}

TEST_CASE("a burst of late packets is forwarded under backpressure") {
  fe::NodeRegistry registry;
  InputGroupConfig config = exact_key();
  config.watermark = fe::WatermarkSource::EventTime;
  config.late = fe::LatePolicy::SideOutput;
  config.late_output_port = "late";
  std::atomic<int> calls{0};
  fe_test::NodeHooks hooks;
  hooks.process = [&](fe::ProcessContext&) {
    if (calls.fetch_add(1) == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));  // late packets queue up
    }
    return fe::Status();
  };
  fe_test::add_type(registry, join_type(config, {"out", "late"}), hooks);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("j", "t.join")
      .add_input("left", {"j", "left"},
                 fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 64))
      .add_input("right", {"j", "right"})
      .add_output("late", {"j", "late"});
  fe::SingleShotRequest request;
  request.inputs["left"].push_back(keyed(1, 1, 100));
  for (std::uint64_t i = 0; i < 40; ++i) {
    request.inputs["left"].push_back(keyed(10 + i, 50, 10));
  }
  request.inputs["right"] = {keyed(2, 1, 100)};
  const fe::Result<fe::SingleShotResult> result =
      fe_test::make_engine()->run_single_shot(fe_test::build(builder), std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  CHECK(result->outputs.at("late").size() == 40);
}

TEST_CASE("a stalled Wait group is reported even when another group of the node resolves") {
  fe::NodeRegistry registry;
  fe_test::NodeHooks splitter;
  splitter.process = [](fe::ProcessContext& ctx) {
    for (std::uint64_t i = 0; i < 20; ++i) {
      FE_RETURN_IF_ERROR(ctx.emit(0, packet(i)));
    }
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.split", {"in"}, {"out"}), splitter);
  fe_test::Recorder<Seen> seen;
  InputGroupConfig partial = InputGroupConfig::zip_by_order();
  partial.missing = MissingPolicy::EmitPartial;
  fe::NodeDescriptor descriptor = describe("t.mixed", {"a", "b", "c", "d"}, {});
  descriptor.input_groups.push_back(group("resolving", {"a", "b"}, partial));
  descriptor.input_groups.push_back(group("waiting", {"c", "d"}, InputGroupConfig::zip_by_order()));
  add_recording_type(registry, descriptor, seen);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("s", "t.split")
      .add_node("m", "t.mixed")
      .add_input("in", {"s", "in"})
      .add_input("a", {"m", "a"})
      .add_input("b", {"m", "b"})
      .add_input("d", {"m", "d"})
      .connect({"s", "out"}, {"m", "c"});
  fe::SingleShotRequest request;
  request.inputs["in"] = {packet(100)};
  const fe::Status status =
      fe_test::make_engine()->run_single_shot(fe_test::build(builder), std::move(request)).status();
  CHECK(status.code() == fe::StatusCode::Aborted);
  CHECK(status.message().find("held by backpressure on edge 's.out->m.c'") != std::string::npos);
}

TEST_CASE("an edge still staged after its group was closed is reported as a stall") {
  fe::NodeRegistry registry;
  fe_test::NodeHooks splitter;
  splitter.process = [](fe::ProcessContext& ctx) {
    for (std::uint64_t i = 0; i < 20; ++i) {
      FE_RETURN_IF_ERROR(ctx.emit(0, packet(i)));
    }
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.split", {"in"}, {"out"}), splitter);
  InputGroupConfig partial = InputGroupConfig::zip_by_order();
  partial.missing = MissingPolicy::EmitPartial;
  fe::NodeDescriptor middle = describe("t.mid", {"a", "b"}, {"out"});
  middle.input_groups.push_back(group("pair", {"a", "b"}, partial));
  fe_test::NodeHooks forward;
  forward.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
  fe_test::add_type(registry, middle, forward);
  fe_test::Recorder<Seen> seen;
  add_recording_type(registry, describe("t.stuck", {"x", "y"}, {}), seen);  // waits for y
  fe::GraphBuilder builder("g", registry);
  builder.add_node("s", "t.split")
      .add_node("m", "t.mid")
      .add_node("c", "t.stuck")
      .add_input("in", {"s", "in"})
      .add_input("b", {"m", "b"})
      .add_input("y", {"c", "y"})
      .connect({"s", "out"}, {"m", "a"})
      .connect({"m", "out"}, {"c", "x"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 1));
  fe::SingleShotRequest request;
  request.inputs["in"] = {packet(100)};
  const fe::Status status =
      fe_test::make_engine()->run_single_shot(fe_test::build(builder), std::move(request)).status();
  CHECK(status.code() == fe::StatusCode::Aborted);
  CHECK(status.message().find("held by backpressure on edge 's.out->m.a'") != std::string::npos);
}

TEST_CASE("a node whose input is ended at quiescence is flushed even with a bundle held back") {
  // m buffers six "left" packets (ExactKey) until "right" ends, then resolves them all at
  // once (EmitPartial); its output edge (Block 1) fills because c holds a packet it can
  // never match. The graph quiesces with m holding a formed bundle; m's input is then ended
  // and m must still be flushed.
  fe::NodeRegistry registry;
  InputGroupConfig config = exact_key();
  config.missing = MissingPolicy::EmitPartial;
  std::atomic<int> flushes{0};
  fe_test::NodeHooks forward;
  forward.process = [](fe::ProcessContext& ctx) {
    return ctx.emit(0, ctx.input_count(0) > 0 ? ctx.input_ref(0) : ctx.input_ref(1));
  };
  forward.flush = [&flushes](fe::ProcessContext&) {
    flushes.fetch_add(1);
    return fe::Status();
  };
  fe_test::add_type(registry, join_type(config, {"out"}), forward);
  fe_test::NodeHooks hold;  // keeps "right" open while "left" is buffered
  hold.process = [](fe::ProcessContext& ctx) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    ctx.source_done();
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.hold", {}, {"out"}), hold);
  fe_test::Recorder<Seen> seen;
  add_recording_type(registry, describe("t.stuck", {"x", "y"}, {}), seen);  // waits for y
  fe::GraphBuilder builder("g", registry);
  builder.add_node("j", "t.join")
      .add_node("h", "t.hold")
      .add_node("c", "t.stuck")
      .add_input("left", {"j", "left"})
      .connect({"h", "out"}, {"j", "right"})
      .add_input("y", {"c", "y"})
      .connect({"j", "out"}, {"c", "x"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 1));
  fe::SingleShotRequest request;
  for (std::uint64_t i = 0; i < 6; ++i) {
    request.inputs["left"].push_back(keyed(i, static_cast<std::int64_t>(i)));
  }
  const fe::Result<fe::SingleShotResult> result =
      fe_test::make_engine()->run_single_shot(fe_test::build(builder), std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  CHECK(flushes.load() == 1);
  CHECK(seen.size() == 0);
  CHECK(result->stats.unconsumed_packets > 0);
}
