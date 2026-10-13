// Membership changes (FR-GRAPH-009) on the engine: a Warm cutover with the nodes of the
// device template items that joined and left (InstanceOptions::membership_change) moves to
// the next Membership Epoch, carries the state of the items that stay, starts the joining
// items fresh and drops the leaving ones; the lists must name exactly the changed nodes, and
// a failed change leaves the old run producing in its epoch.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "cutover_support.h"
#include "doctest/doctest.h"
#include "engine_support.h"

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::int64_t kWait = 60 * kSecond;

// One graph output packet: the instance that delivered it, the output (one per device), the
// source sequence, the counter's value and the packet's Membership Epoch.
struct Output {
  char instance = '?';
  std::string output;
  std::uint64_t sequence = 0;
  std::int64_t count = 0;
  std::uint64_t membership_epoch = 0;
};

class Sink {
 public:
  fe::OutputCallback callback(char instance) {
    return [this, instance](std::string_view output, const fe::PacketRef& packet) {
      Output out;
      out.instance = instance;
      out.output = std::string(output);
      out.sequence = packet->header().sequence;
      const std::int64_t* count = packet->metadata().get<std::int64_t>("count");
      out.count = count != nullptr ? *count : -1;
      out.membership_epoch = packet->header().membership_epoch;
      {
        const std::scoped_lock lock(mutex_);
        outputs_.push_back(std::move(out));
      }
      cv_.notify_all();
    };
  }
  // Waits until `instance` delivered at least `count` outputs on `output`.
  bool wait_for(char instance, const std::string& output, std::size_t count) {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::nanoseconds(kWait),
                        [&] { return of_locked(instance, output).size() >= count; });
  }
  std::vector<Output> of(char instance, const std::string& output) const {
    const std::scoped_lock lock(mutex_);
    return of_locked(instance, output);
  }
  // Every output on `output`, in arrival order.
  std::vector<Output> of(const std::string& output) const {
    const std::scoped_lock lock(mutex_);
    std::vector<Output> out;
    std::copy_if(outputs_.begin(), outputs_.end(), std::back_inserter(out),
                 [&](const Output& o) { return o.output == output; });
    return out;
  }

 private:
  std::vector<Output> of_locked(char instance, const std::string& output) const {
    std::vector<Output> out;
    std::copy_if(outputs_.begin(), outputs_.end(), std::back_inserter(out),
                 [&](const Output& o) { return o.instance == instance && o.output == output; });
    return out;
  }
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<Output> outputs_;
};

// A device template "cams" expanded by hand (as text::expand_graph() names its nodes): per
// device `d`, cams__<d>__src -> cams__<d>__count -> output <d>.
fe::GraphRevision devices_graph(const fe::NodeRegistry& registry,
                                const std::vector<std::string>& devices) {
  fe::GraphBuilder builder("devices", registry);
  for (const std::string& device : devices) {
    const std::string src = "cams__" + device + "__src";
    const std::string count = "cams__" + device + "__count";
    builder.add_node(src, "c.src")
        .add_node(count, "c.count")
        .connect({src, "out"}, {count, "in"})
        .add_output(device, {count, "out"});
  }
  return fe_test::build(builder);
}

std::vector<std::string> item_nodes(const std::string& device) {
  return {"cams__" + device + "__src", "cams__" + device + "__count"};
}

fe::RunOptions stream(Sink& sink, char instance) {
  fe::RunOptions options;
  options.mode = fe::RunMode::ContinuousStream;
  options.on_output = sink.callback(instance);
  return options;
}

// Sequences 0, 1, 2, ... and counts 1, 2, 3, ... in order: the item's state never restarted
// and nothing repeated or went missing.
void check_contiguous(const std::vector<Output>& outputs) {
  REQUIRE_FALSE(outputs.empty());
  for (std::size_t i = 0; i < outputs.size(); ++i) {
    CAPTURE(i);
    CAPTURE(outputs[i].instance);
    CHECK(outputs[i].sequence == i);
    CHECK(outputs[i].count == static_cast<std::int64_t>(i + 1));
    if (outputs[i].sequence != i) {
      break;
    }
  }
}

void check_epoch(const std::vector<Output>& outputs, std::uint64_t epoch) {
  for (const Output& output : outputs) {
    CHECK(output.membership_epoch == epoch);
  }
}

void stop(fe::GraphInstance& instance) {
  REQUIRE(instance.stop(fe::StopRequest::immediate()).ok());
  (void)instance.wait(kWait);
}

bool has_issue(const fe::CutoverCompatibility& compatibility, const std::string& node) {
  return std::any_of(compatibility.issues.begin(), compatibility.issues.end(),
                     [&](const fe::CutoverIssue& issue) { return issue.node == node; });
}

}  // namespace

TEST_CASE("Membership change: a joining item starts fresh, the others carry their state") {
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  const fe::GraphRevision a = devices_graph(registry, {"d0"});
  const fe::GraphRevision b = devices_graph(registry, {"d0", "d1"});
  const auto engine = fe_test::make_engine();
  fe::SubscribeOptions subscribe;
  subscribe.kinds = fe::event_kind_bit(fe::EventKind::Cutover);
  auto events = engine->subscribe(subscribe);
  REQUIRE(events.ok());

  Sink sink;
  auto old_instance = engine->instantiate(a);
  REQUIRE(old_instance.ok());
  REQUIRE((*old_instance)->membership_epoch() == 1);
  REQUIRE((*old_instance)->start(stream(sink, 'A')).ok());
  REQUIRE(sink.wait_for('A', "d0", 20));

  // The joining item's stateful nodes are not in the checkpoint: only the membership change
  // exempts them.
  const fe::CutoverCompatibility strict = fe::check_cutover(a, b);
  CHECK_FALSE(strict.compatible);
  CHECK(has_issue(strict, "cams__d1__src"));
  fe::MembershipChange change;
  change.joined = item_nodes("d1");
  const fe::CutoverCompatibility relaxed = fe::check_cutover(a, b, change);
  CHECK(relaxed.compatible);
  CHECK(relaxed.fresh == item_nodes("d1"));
  CHECK(relaxed.dropped.empty());
  CHECK(relaxed.carried == item_nodes("d0"));

  fe::CutoverOptions options;
  options.instance.membership_change = change;
  options.run = stream(sink, 'B');
  fe::CutoverResult result = engine->cutover(**old_instance, b, std::move(options));
  INFO(result.status.to_string());
  REQUIRE(result.status.ok());
  CHECK(result.report.mode == fe::CutoverMode::Warm);
  CHECK(result.report.membership_epoch == 2);
  CHECK(result.instance->membership_epoch() == 2);
  CHECK(result.instance->progress().membership_epoch == 2);
  CHECK(result.report.compatibility.fresh == item_nodes("d1"));
  REQUIRE(result.report.checkpoint.has_value());
  CHECK(result.report.checkpoint->membership_epoch == 1);

  REQUIRE(sink.wait_for('B', "d0", 20));
  REQUIRE(sink.wait_for('B', "d1", 20));
  stop(*result.instance);
  // d0 continues where the old run stopped; d1 starts at its beginning.
  check_contiguous(sink.of("d0"));
  check_contiguous(sink.of("d1"));
  CHECK(sink.of('A', "d1").empty());
  check_epoch(sink.of('A', "d0"), 1);
  check_epoch(sink.of('B', "d0"), 2);
  check_epoch(sink.of('B', "d1"), 2);

  bool announced = false;
  for (;;) {
    fe::Result<fe::Event> event = (*events)->poll(0);
    if (!event.ok()) {
      break;
    }
    announced = announced || (event->kind == fe::EventKind::Cutover && event->error.ok() &&
                              event->message.find("Membership Epoch 1 -> 2 (2 nodes joined, "
                                                  "0 left)") != std::string::npos);
  }
  CHECK(announced);
}

TEST_CASE("Membership change: a leaving item's nodes and state are dropped") {
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  const fe::GraphRevision a = devices_graph(registry, {"d0", "d1"});
  const fe::GraphRevision b = devices_graph(registry, {"d0"});
  const auto engine = fe_test::make_engine();
  Sink sink;
  fe::InstanceOptions first;
  first.membership_epoch = 4;
  auto old_instance = engine->instantiate(a, first);
  REQUIRE(old_instance.ok());
  REQUIRE((*old_instance)->start(stream(sink, 'A')).ok());
  REQUIRE(sink.wait_for('A', "d0", 10));
  REQUIRE(sink.wait_for('A', "d1", 10));

  CHECK(has_issue(fe::check_cutover(a, b), "cams__d1__src"));
  fe::CutoverOptions options;
  options.instance.membership_change.left = item_nodes("d1");
  options.instance.membership_epoch = 9;  // any later epoch may be given
  options.run = stream(sink, 'B');
  fe::CutoverResult result = engine->cutover(**old_instance, b, std::move(options));
  INFO(result.status.to_string());
  REQUIRE(result.status.ok());
  CHECK(result.report.mode == fe::CutoverMode::Warm);
  CHECK(result.report.compatibility.dropped == item_nodes("d1"));
  CHECK(result.report.compatibility.carried == item_nodes("d0"));
  CHECK(result.instance->membership_epoch() == 9);
  const std::size_t old_d1 = sink.of('A', "d1").size();
  REQUIRE(sink.wait_for('B', "d0", 20));
  stop(*result.instance);
  check_contiguous(sink.of("d0"));
  CHECK(sink.of('B', "d1").empty());
  CHECK(sink.of('A', "d1").size() == old_d1);
  check_epoch(sink.of('A', "d0"), 4);
  check_epoch(sink.of('B', "d0"), 9);
}

TEST_CASE("Membership change: a shared consumer of every item keeps running when one leaves") {
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  fe::NodeDescriptor merge = fe_test::describe("m.merge", {"in"}, {"out"});
  merge.inputs[0].fan_in = fe::FanIn::Merge;
  fe_test::NodeHooks forward;
  forward.process = [](fe::ProcessContext& ctx) {
    const fe::Status status = ctx.emit(0, ctx.input_ref(0));
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  };
  fe_test::add_type(registry, merge, forward);
  // cams[*].out -> merge.in (one port, an edge per item) -> output "all".
  const auto graph = [&](const std::vector<std::string>& devices) {
    fe::GraphBuilder builder("devices", registry);
    builder.add_node("merge", "m.merge").add_output("all", {"merge", "out"});
    for (const std::string& device : devices) {
      const std::string src = "cams__" + device + "__src";
      const std::string count = "cams__" + device + "__count";
      builder.add_node(src, "c.src")
          .add_node(count, "c.count")
          .connect({src, "out"}, {count, "in"})
          .connect({count, "out"}, {"merge", "in"});
    }
    return fe_test::build(builder);
  };
  const fe::GraphRevision a = graph({"d0", "d1"});
  const fe::GraphRevision b = graph({"d0"});
  const auto engine = fe_test::make_engine();
  Sink sink;
  auto old_instance = engine->instantiate(a);
  REQUIRE(old_instance.ok());
  REQUIRE((*old_instance)->start(stream(sink, 'A')).ok());
  REQUIRE(sink.wait_for('A', "all", 20));

  fe::CutoverOptions options;
  options.instance.membership_change.left = item_nodes("d1");
  options.run = stream(sink, 'B');
  fe::CutoverResult result = engine->cutover(**old_instance, b, std::move(options));
  INFO(result.status.to_string());
  REQUIRE(result.status.ok());
  CHECK(result.report.mode == fe::CutoverMode::Warm);
  CHECK(result.report.compatibility.dropped == item_nodes("d1"));
  REQUIRE(sink.wait_for('B', "all", 20));
  stop(*result.instance);
  check_epoch(sink.of('B', "all"), 2);
}

TEST_CASE("Membership change: the lists name exactly the changed nodes, the epoch advances") {
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  const fe::GraphRevision a = devices_graph(registry, {"d0", "d1"});
  const fe::GraphRevision b = devices_graph(registry, {"d0", "d2"});

  fe::MembershipChange change;
  change.left = item_nodes("d1");
  change.joined = item_nodes("d2");
  CHECK(fe::check_cutover(a, b, change).compatible);
  // A node listed as leaving that stays, or as joining that was there, is an issue; so is a
  // change of a node no list names.
  fe::MembershipChange wrong = change;
  wrong.left.push_back("cams__d0__src");
  CHECK(has_issue(fe::check_cutover(a, b, wrong), "cams__d0__src"));
  wrong = change;
  wrong.joined.push_back("cams__d0__count");
  CHECK(has_issue(fe::check_cutover(a, b, wrong), "cams__d0__count"));
  wrong = change;
  wrong.left.push_back("cams__d7__src");
  CHECK(has_issue(fe::check_cutover(a, b, wrong), "cams__d7__src"));
  wrong = change;
  wrong.joined.pop_back();
  CHECK(has_issue(fe::check_cutover(a, b, wrong), "cams__d2__count"));

  const auto engine = fe_test::make_engine();
  Sink sink;
  auto old_instance = engine->instantiate(a);
  REQUIRE(old_instance.ok());
  fe::GraphInstance& old_run = **old_instance;
  REQUIRE(old_run.start(stream(sink, 'A')).ok());
  REQUIRE(sink.wait_for('A', "d0", 5));

  SUBCASE("the epoch must advance") {
    fe::CutoverOptions options;
    options.instance.membership_change = change;
    options.instance.membership_epoch = 1;
    options.run = stream(sink, 'B');
    const fe::CutoverResult result = engine->cutover(old_run, b, std::move(options));
    CHECK(result.status.code() == fe::StatusCode::InvalidArgument);
    CHECK(result.status.message().find("Membership Epoch") != std::string::npos);
  }
  SUBCASE("wrong lists are refused like any incompatible state") {
    fe::CutoverOptions options;
    options.instance.membership_change = change;
    options.instance.membership_change.joined.pop_back();
    options.run = stream(sink, 'B');
    const fe::CutoverResult result = engine->cutover(old_run, b, std::move(options));
    CHECK(result.status.code() == fe::StatusCode::FailedPrecondition);
    CHECK(result.status.message().find("cams__d2__count") != std::string::npos);
  }
  SUBCASE("a joining item that fails to start") {
    const fe::GraphRevision bad = [&] {
      fe::GraphBuilder builder("devices", registry);
      for (const std::string& device : {"d0", "d1"}) {
        const std::string src = "cams__" + std::string(device) + "__src";
        const std::string count = "cams__" + std::string(device) + "__count";
        builder.add_node(src, "c.src")
            .add_node(count, "c.count")
            .connect({src, "out"}, {count, "in"})
            .add_output(device, {count, "out"});
      }
      builder.add_node("cams__d2__probe", "c.badstart")
          .connect({"cams__d0__src", "out"}, {"cams__d2__probe", "in"});
      return fe_test::build(builder);
    }();
    fe::CutoverOptions options;
    options.instance.membership_change.joined = {"cams__d2__probe"};
    options.run = stream(sink, 'B');
    const fe::CutoverResult result = engine->cutover(old_run, bad, std::move(options));
    CHECK(result.status.code() == fe::StatusCode::Unavailable);
    CHECK(result.instance == nullptr);
    REQUIRE_FALSE(result.report.steps.empty());
    CHECK(result.report.steps.back().step == fe::CutoverStep::ResumeOld);
  }
  // The old run continues in its epoch.
  CHECK(old_run.state() == fe::RunState::Running);
  CHECK(old_run.membership_epoch() == 1);
  const std::size_t before = sink.of('A', "d0").size();
  REQUIRE(sink.wait_for('A', "d0", before + 10));
  CHECK(sink.of('B', "d0").empty());
  stop(old_run);
  check_contiguous(sink.of("d0"));
  check_epoch(sink.of('A', "d0"), 1);
}

TEST_CASE("Restoring a checkpoint after a membership change") {
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  const fe::GraphRevision a = devices_graph(registry, {"d0"});
  const fe::GraphRevision b = devices_graph(registry, {"d0", "d1"});
  const auto engine = fe_test::make_engine();
  const std::shared_ptr<fe::StateStore> store = fe::make_memory_state_store();
  fe::InstanceOptions first;
  first.state_store = store;
  first.membership_epoch = 3;
  auto instance = engine->instantiate(a, first);
  REQUIRE(instance.ok());
  Sink sink;
  REQUIRE((*instance)->start(stream(sink, 'A')).ok());
  REQUIRE(sink.wait_for('A', "d0", 10));
  fe::CheckpointRequest request;
  request.timeout_ns = kWait;
  const fe::Result<fe::CheckpointInfo> info = (*instance)->checkpoint(request);
  REQUIRE(info.ok());
  stop(**instance);

  fe::InstanceOptions options;
  options.state_store = store;
  options.restore_from = info->location;
  // Without the change the joining item's stateful nodes block the restore.
  CHECK(engine->instantiate(b, options).status().code() == fe::StatusCode::FailedPrecondition);
  options.membership_change.joined = item_nodes("d1");
  options.membership_epoch = 3;
  const auto same = engine->instantiate(b, options);
  CHECK(same.status().code() == fe::StatusCode::InvalidArgument);
  options.membership_epoch = 0;  // the checkpoint's + 1
  const auto restored = engine->instantiate(b, options);
  INFO(restored.status().to_string());
  REQUIRE(restored.ok());
  CHECK((*restored)->membership_epoch() == 4);
}

TEST_CASE("Membership change downgraded to stop/start still moves to the next epoch") {
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  const fe::GraphRevision a = devices_graph(registry, {"d0"});
  // d1 joins, and d0's counter is retyped (not part of the membership change: incompatible).
  fe::GraphBuilder builder("devices", registry);
  builder.add_node("cams__d0__src", "c.src")
      .add_node("cams__d0__count", "c.pass")
      .connect({"cams__d0__src", "out"}, {"cams__d0__count", "in"})
      .add_output("d0", {"cams__d0__count", "out"})
      .add_node("cams__d1__src", "c.src")
      .add_node("cams__d1__count", "c.count")
      .connect({"cams__d1__src", "out"}, {"cams__d1__count", "in"})
      .add_output("d1", {"cams__d1__count", "out"});
  const fe::GraphRevision b = fe_test::build(builder);
  const auto engine = fe_test::make_engine();
  Sink sink;
  auto old_instance = engine->instantiate(a);
  REQUIRE(old_instance.ok());
  REQUIRE((*old_instance)->start(stream(sink, 'A')).ok());
  REQUIRE(sink.wait_for('A', "d0", 5));

  fe::CutoverOptions options;
  options.instance.membership_change.joined = item_nodes("d1");
  options.run = stream(sink, 'B');
  const fe::CutoverResult refused = engine->cutover(**old_instance, b, options);
  CHECK(refused.status.code() == fe::StatusCode::FailedPrecondition);
  CHECK(has_issue(refused.report.compatibility, "cams__d0__count"));
  CHECK_FALSE(has_issue(refused.report.compatibility, "cams__d1__count"));
  options.allow_stop_start = true;
  fe::CutoverResult result = engine->cutover(**old_instance, b, std::move(options));
  INFO(result.status.to_string());
  REQUIRE(result.status.ok());
  CHECK(result.report.mode == fe::CutoverMode::StopStart);
  CHECK(result.instance->membership_epoch() == 2);
  REQUIRE(sink.wait_for('B', "d1", 5));
  stop(*result.instance);
  check_epoch(sink.of('B', "d1"), 2);
}
