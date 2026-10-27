// Revision cutover (FR-GRAPH-013) and execution domain updates (FR-CPU-007): the Warm path
// carries state over at a barrier without repeating or losing outputs, a failing new revision
// leaves the old run producing, incompatible state is refused or explicitly downgraded to
// stop/start, and a Domain update changes the workers and the Effective CPU Set.
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "cutover_support.h"
#include "doctest/doctest.h"
#include "engine_support.h"

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::int64_t kWait = 60 * kSecond;

// One graph output packet: which instance delivered it, its source sequence and the
// stateful counter's value.
struct Output {
  char instance = '?';
  std::uint64_t sequence = 0;
  std::int64_t count = 0;
};

// Outputs of every instance, in arrival order.
class Sink {
 public:
  fe::OutputCallback callback(char instance) {
    return [this, instance](std::string_view /*output*/, const fe::PacketRef& packet) {
      Output out;
      out.instance = instance;
      out.sequence = packet->header().sequence;
      const std::int64_t* count = packet->metadata().get<std::int64_t>("count");
      out.count = count != nullptr ? *count : -1;
      {
        const std::scoped_lock lock(mutex_);
        outputs_.push_back(out);
      }
      cv_.notify_all();
    };
  }
  // Waits until `instance` delivered at least `count` outputs.
  bool wait_for(char instance, std::size_t count) {
    std::unique_lock lock(mutex_);
    return cv_.wait_for(lock, std::chrono::nanoseconds(kWait),
                        [&] { return count_locked(instance) >= count; });
  }
  std::size_t count(char instance) const {
    const std::scoped_lock lock(mutex_);
    return count_locked(instance);
  }
  std::vector<Output> outputs() const {
    const std::scoped_lock lock(mutex_);
    return outputs_;
  }

 private:
  std::size_t count_locked(char instance) const {
    return static_cast<std::size_t>(
        std::count_if(outputs_.begin(), outputs_.end(),
                      [instance](const Output& o) { return o.instance == instance; }));
  }
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  std::vector<Output> outputs_;
};

// src -> pass -> count -> output "out" (+ `extra` fed by src, of type `extra_type`), the
// nodes on `domain`.
fe::GraphRevision counting_graph(const fe::NodeRegistry& registry, const std::string& extra = {},
                                 const std::string& extra_type = {},
                                 const std::string& domain = {}) {
  const fe::NodeOptions on = domain.empty() ? fe::NodeOptions{} : fe_test::on_domain(domain);
  fe::GraphBuilder builder("counting", registry);
  builder.add_node("src", "c.src", on)
      .add_node("pass", "c.pass", on)
      .add_node("count", "c.count", on)
      .connect({"src", "out"}, {"pass", "in"})
      .connect({"pass", "out"}, {"count", "in"})
      .add_output("out", {"count", "out"});
  if (!extra.empty()) {
    builder.add_node(extra, extra_type, on).connect({"src", "out"}, {extra, "in"});
  }
  return fe_test::build(builder);
}

fe::RunOptions stream(Sink& sink, char instance) {
  fe::RunOptions options;
  options.mode = fe::RunMode::ContinuousStream;
  options.on_output = sink.callback(instance);
  return options;
}

std::vector<fe::CutoverStep> steps_of(const fe::CutoverReport& report) {
  std::vector<fe::CutoverStep> steps;
  for (const fe::CutoverStepRecord& record : report.steps) {
    steps.push_back(record.step);
  }
  return steps;
}

// Every source sequence from 0 to the last one exactly once, and counts 1, 2, 3, ... in
// order (the counter's state never restarted).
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

void stop(fe::GraphInstance& instance) {
  REQUIRE(instance.stop(fe::StopRequest::immediate()).ok());
  (void)instance.wait(kWait);
}

}  // namespace

TEST_CASE(
    "Warm cutover: state carries over at the barrier, outputs neither repeat nor go missing") {
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  const fe::GraphRevision a = counting_graph(registry);
  const fe::GraphRevision b = counting_graph(registry, "tap", "c.drop");  // a new stateless node
  REQUIRE(a.revision() != b.revision());
  const auto engine = fe_test::make_engine();
  fe::SubscribeOptions subscribe;
  subscribe.kinds = fe::event_kind_bit(fe::EventKind::Cutover);
  auto events = engine->subscribe(subscribe);
  REQUIRE(events.ok());

  Sink sink;
  auto old_instance = engine->instantiate(a);
  REQUIRE(old_instance.ok());
  REQUIRE((*old_instance)->start(stream(sink, 'A')).ok());
  REQUIRE(sink.wait_for('A', 20));

  const fe::CutoverCompatibility compatibility = fe::check_cutover(a, b);
  CHECK(compatibility.compatible);
  CHECK(compatibility.carried == std::vector<std::string>{"src", "count"});

  fe::CutoverOptions options;
  options.run = stream(sink, 'B');
  fe::CutoverResult result = engine->cutover(**old_instance, b, std::move(options));
  INFO(result.status.to_string());
  REQUIRE(result.status.ok());
  REQUIRE(result.instance != nullptr);
  const std::size_t old_outputs = sink.count('A');
  const fe::CutoverReport& report = result.report;
  CHECK(report.mode == fe::CutoverMode::Warm);
  CHECK(steps_of(report) ==
        std::vector<fe::CutoverStep>{fe::CutoverStep::Check, fe::CutoverStep::Checkpoint,
                                     fe::CutoverStep::Instantiate, fe::CutoverStep::Start,
                                     fe::CutoverStep::StopOld});
  for (const fe::CutoverStepRecord& record : report.steps) {
    CHECK(record.status.ok());
    CHECK(record.ended_ns >= record.started_ns);
  }
  REQUIRE(report.checkpoint.has_value());
  CHECK(report.graph == "counting");
  CHECK(report.from_revision == a.revision());
  CHECK(report.to_revision == b.revision());
  CHECK(report.old_halted_ns > 0);
  CHECK(report.new_running_ns >= report.old_halted_ns);
  CHECK(report.gap_ns == report.new_running_ns - report.old_halted_ns);
  CHECK(report.old_last_output_ns > 0);
  CHECK(report.old_state == fe::RunState::Cancelled);
  CHECK(report.membership_epoch == (*old_instance)->membership_epoch());
  CHECK((*old_instance)->state() == fe::RunState::Cancelled);
  CHECK(result.instance->revision().revision() == b.revision());

  REQUIRE(sink.wait_for('B', 20));
  CHECK(sink.count('A') == old_outputs);  // the old run produced nothing after the cutover
  const fe::RunProgress progress = result.instance->progress();
  CHECK(progress.first_output_ns >= report.old_last_output_ns);
  stop(*result.instance);
  check_contiguous(sink.outputs());

  bool announced = false;
  for (;;) {
    fe::Result<fe::Event> event = (*events)->poll(0);
    if (!event.ok()) {
      break;
    }
    announced = announced || (event->kind == fe::EventKind::Cutover && event->error.ok() &&
                              event->message.find("switch gap") != std::string::npos);
  }
  CHECK(announced);
}

TEST_CASE("Warm cutover: a new revision that fails leaves the old run producing") {
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  const fe::GraphRevision a = counting_graph(registry);
  const auto engine = fe_test::make_engine();
  Sink sink;
  auto old_instance = engine->instantiate(a);
  REQUIRE(old_instance.ok());
  fe::GraphInstance& old_run = **old_instance;
  REQUIRE(old_run.start(stream(sink, 'A')).ok());
  REQUIRE(sink.wait_for('A', 10));

  SUBCASE("its start fails") {
    const fe::GraphRevision b = counting_graph(registry, "probe", "c.badstart");
    fe::CutoverOptions options;
    options.run = stream(sink, 'B');
    const fe::CutoverResult result = engine->cutover(old_run, b, std::move(options));
    CHECK(result.status.code() == fe::StatusCode::Unavailable);
    CHECK(result.status.message().find("device missing") != std::string::npos);
    CHECK(result.instance == nullptr);
    CHECK(steps_of(result.report) ==
          std::vector<fe::CutoverStep>{fe::CutoverStep::Check, fe::CutoverStep::Checkpoint,
                                       fe::CutoverStep::Instantiate, fe::CutoverStep::Start,
                                       fe::CutoverStep::ResumeOld});
    CHECK_FALSE(result.report.steps[3].status.ok());
    CHECK(result.report.gap_ns == 0);
  }
  SUBCASE("its instantiation fails") {
    const fe::GraphRevision b = counting_graph(registry, "probe", "c.badprepare");
    fe::CutoverOptions options;
    options.run = stream(sink, 'B');
    const fe::CutoverResult result = engine->cutover(old_run, b, std::move(options));
    CHECK(result.status.code() == fe::StatusCode::Internal);
    CHECK(steps_of(result.report) ==
          std::vector<fe::CutoverStep>{fe::CutoverStep::Check, fe::CutoverStep::Checkpoint,
                                       fe::CutoverStep::Instantiate, fe::CutoverStep::ResumeOld});
  }
  // The old run continues after the barrier: nothing lost, nothing repeated.
  CHECK(old_run.state() == fe::RunState::Running);
  const std::size_t before = sink.count('A');
  REQUIRE(sink.wait_for('A', before + 20));
  CHECK(sink.count('B') == 0);
  // Its controls work again (the cutover's hold was released).
  REQUIRE(old_run.pause().ok());
  REQUIRE(old_run.wait_for_state(fe::RunState::Paused, kWait).ok());
  REQUIRE(old_run.resume().ok());
  stop(old_run);
  check_contiguous(sink.outputs());
}

TEST_CASE("cutover compatibility: incompatible state is refused, or downgraded to stop/start") {
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  fe::NodeRegistry v2;
  fe_test::register_cutover_types(v2, 2, /*migrate=*/false);
  const fe::GraphRevision a = counting_graph(registry, "tap", "c.drop");
  const fe::GraphRevision b = counting_graph(v2);  // "tap" removed, count at state v2

  const fe::CutoverCompatibility compatibility = fe::check_cutover(a, b);
  CHECK_FALSE(compatibility.compatible);
  REQUIRE(compatibility.issues.size() == 2);
  CHECK(compatibility.issues[0].node == "tap");
  CHECK(compatibility.issues[0].message.find("is not in the graph") != std::string::npos);
  CHECK(compatibility.issues[1].node == "count");
  CHECK(compatibility.issues[1].message.find("no state migration path") != std::string::npos);
  CHECK(compatibility.carried == std::vector<std::string>{"src"});

  const auto engine = fe_test::make_engine();
  Sink sink;
  auto old_instance = engine->instantiate(a);
  REQUIRE(old_instance.ok());
  fe::GraphInstance& old_run = **old_instance;
  REQUIRE(old_run.start(stream(sink, 'A')).ok());
  REQUIRE(sink.wait_for('A', 10));

  SUBCASE("refused by default") {
    fe::CutoverOptions options;
    options.run = stream(sink, 'B');
    const fe::CutoverResult result = engine->cutover(old_run, b, std::move(options));
    CHECK(result.status.code() == fe::StatusCode::FailedPrecondition);
    CHECK(result.status.message().find("cannot restore the state") != std::string::npos);
    CHECK(result.status.message().find("no state migration path") != std::string::npos);
    CHECK(steps_of(result.report) == std::vector<fe::CutoverStep>{fe::CutoverStep::Check});
    CHECK(result.report.compatibility.issues.size() == 2);
    CHECK(old_run.state() == fe::RunState::Running);
    const std::size_t before = sink.count('A');
    REQUIRE(sink.wait_for('A', before + 10));
    stop(old_run);
    check_contiguous(sink.outputs());
  }
  SUBCASE("downgraded to stop/start when allowed") {
    fe::CutoverOptions options;
    options.run = stream(sink, 'B');
    options.allow_stop_start = true;
    options.stop_old = fe::StopRequest::immediate();
    fe::CutoverResult result = engine->cutover(old_run, b, std::move(options));
    INFO(result.status.to_string());
    REQUIRE(result.status.ok());
    CHECK(result.report.mode == fe::CutoverMode::StopStart);
    CHECK_FALSE(result.report.checkpoint.has_value());
    CHECK(steps_of(result.report) ==
          std::vector<fe::CutoverStep>{fe::CutoverStep::Check, fe::CutoverStep::Instantiate,
                                       fe::CutoverStep::StopOld, fe::CutoverStep::Start});
    CHECK(is_terminal(old_run.state()));
    REQUIRE(sink.wait_for('B', 5));
    stop(*result.instance);
    // Fresh state: the new revision's source and counter start over.
    const std::vector<Output> outputs = sink.outputs();
    const auto first_b = std::find_if(outputs.begin(), outputs.end(),
                                      [](const Output& o) { return o.instance == 'B'; });
    REQUIRE(first_b != outputs.end());
    CHECK(first_b->sequence == 0);
    CHECK(first_b->count == 1);
  }
  SUBCASE("a stop/start whose new run fails restarts the old one") {
    fe::GraphBuilder builder(b, v2);
    builder.add_node("probe", "c.badstart").connect({"src", "out"}, {"probe", "in"});
    const fe::GraphRevision failing = fe_test::build(builder);
    fe::CutoverOptions options;
    options.run = stream(sink, 'A');  // the run the old instance restarts with
    options.allow_stop_start = true;
    options.stop_old = fe::StopRequest::immediate();
    const fe::CutoverResult result = engine->cutover(old_run, failing, std::move(options));
    CHECK(result.status.code() == fe::StatusCode::Unavailable);
    CHECK(result.instance == nullptr);
    CHECK(steps_of(result.report) ==
          std::vector<fe::CutoverStep>{fe::CutoverStep::Check, fe::CutoverStep::Instantiate,
                                       fe::CutoverStep::StopOld, fe::CutoverStep::Start,
                                       fe::CutoverStep::RestartOld});
    CHECK(result.report.steps.back().status.ok());
    CHECK(result.report.old_state == fe::RunState::Running);
    const std::size_t before = sink.count('A');
    REQUIRE(sink.wait_for('A', before + 5));
    stop(old_run);
  }
}

TEST_CASE("Warm cutover migrates a node's state to a new schema version") {
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  fe::NodeRegistry v2;
  fe_test::register_cutover_types(v2, 2, /*migrate=*/true);
  const fe::GraphRevision a = counting_graph(registry);
  const fe::GraphRevision b = counting_graph(v2);
  const fe::CutoverCompatibility compatibility = fe::check_cutover(a, b);
  CHECK(compatibility.compatible);
  CHECK(compatibility.migrated == std::vector<std::string>{"count"});

  const auto engine = fe_test::make_engine();
  Sink sink;
  auto old_instance = engine->instantiate(a);
  REQUIRE(old_instance.ok());
  REQUIRE((*old_instance)->start(stream(sink, 'A')).ok());
  REQUIRE(sink.wait_for('A', 10));
  fe::CutoverOptions options;
  options.run = stream(sink, 'B');
  fe::CutoverResult result = engine->cutover(**old_instance, b, std::move(options));
  INFO(result.status.to_string());
  REQUIRE(result.status.ok());
  REQUIRE(sink.wait_for('B', 10));
  stop(*result.instance);
  check_contiguous(sink.outputs());
}

TEST_CASE("Warm cutover moves a node to another execution domain") {
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  fe::EngineOptions engine_options;
  engine_options.domains = {fe_test::domain("left", 1), fe_test::domain("right", 1)};
  const auto engine = fe_test::make_engine(engine_options);
  const fe::GraphRevision a = counting_graph(registry, {}, {}, "left");
  const fe::GraphRevision b = counting_graph(registry, {}, {}, "right");
  Sink sink;
  auto old_instance = engine->instantiate(a);
  REQUIRE(old_instance.ok());
  REQUIRE((*old_instance)->start(stream(sink, 'A')).ok());
  REQUIRE(sink.wait_for('A', 10));
  fe::CutoverOptions options;
  options.run = stream(sink, 'B');
  fe::CutoverResult result = engine->cutover(**old_instance, b, std::move(options));
  INFO(result.status.to_string());
  REQUIRE(result.status.ok());
  for (const fe::NodeMetrics& node : result.instance->node_metrics()) {
    CHECK(node.domain == "right");
  }
  REQUIRE(sink.wait_for('B', 10));
  stop(*result.instance);
  check_contiguous(sink.outputs());
}

TEST_CASE("Warm cutover skips the graph input packets the old run consumed") {
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  fe_test::NodeHooks slow;
  slow.process = [](fe::ProcessContext& ctx) {
    std::this_thread::sleep_for(std::chrono::microseconds(500));  // rate, not synchronization
    fe::Packet out;
    out.header().sequence = ctx.input(0)->header().sequence;
    const fe::Status status = ctx.emit(0, std::move(out));
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  };
  fe_test::add_type(registry, fe_test::describe("c.slow", {"in"}, {"out"}), slow);
  fe::EdgeOptions narrow;
  narrow.max_packets = 2;
  fe::GraphBuilder builder("inputs", registry);
  builder.add_node("slow", "c.slow")
      .add_input("in", {"slow", "in"}, narrow)
      .add_output("out", {"slow", "out"});
  const fe::GraphRevision a = fe_test::build(builder);
  const fe::GraphRevision b = fe_test::build(fe::GraphBuilder(a, registry));
  constexpr std::uint64_t kPackets = 400;

  const auto engine = fe_test::make_engine();
  Sink sink;
  auto old_instance = engine->instantiate(a);
  REQUIRE(old_instance.ok());
  fe::RunOptions run = stream(sink, 'A');
  run.inputs["in"] = fe_test::seq_packets(kPackets);
  REQUIRE((*old_instance)->start(run).ok());
  REQUIRE(sink.wait_for('A', 10));
  fe::CutoverOptions options;
  options.run = stream(sink, 'B');
  options.run.mode = fe::RunMode::FiniteBatch;
  options.run.inputs["in"] = fe_test::seq_packets(kPackets);  // the same inputs again
  fe::CutoverResult result = engine->cutover(**old_instance, b, std::move(options));
  INFO(result.status.to_string());
  REQUIRE(result.status.ok());
  const fe::Result<fe::RunResult> ended = result.instance->wait(kWait);
  REQUIRE(ended.ok());
  CHECK(ended->status.ok());
  const std::vector<Output> outputs = sink.outputs();
  REQUIRE(outputs.size() == kPackets);
  for (std::size_t i = 0; i < outputs.size(); ++i) {
    CAPTURE(i);
    CHECK(outputs[i].sequence == i);
  }
  CHECK(sink.count('A') < kPackets);  // both instances took part
  REQUIRE(result.report.skipped_inputs.count("in") == 1);
  CHECK(result.report.skipped_inputs.at("in") >= sink.count('A'));
  CHECK(result.report.skipped_inputs.at("in") + sink.count('B') == kPackets);
  CHECK(sink.count('B') > 0);
}

TEST_CASE("cutover refusals leave the old run untouched") {
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  const fe::GraphRevision a = counting_graph(registry);
  const fe::GraphRevision b = counting_graph(registry);
  fe::EngineOptions engine_options;
  engine_options.debug.enabled = true;
  const auto engine = fe_test::make_engine(engine_options);
  Sink sink;
  auto old_instance = engine->instantiate(a);
  REQUIRE(old_instance.ok());
  fe::GraphInstance& old_run = **old_instance;

  fe::CutoverOptions options;
  options.run = stream(sink, 'B');
  // No run.
  CHECK(engine->cutover(old_run, b, options).status.code() == fe::StatusCode::FailedPrecondition);
  REQUIRE(old_run.start(stream(sink, 'A')).ok());
  REQUIRE(sink.wait_for('A', 5));

  fe::CutoverOptions bad = options;
  bad.instance.restore_from = "elsewhere";
  CHECK(engine->cutover(old_run, b, bad).status.code() == fe::StatusCode::InvalidArgument);
  bad = options;
  bad.run.mode = fe::RunMode::SingleShot;
  CHECK(engine->cutover(old_run, b, bad).status.code() == fe::StatusCode::InvalidArgument);
  bad = options;
  bad.step_timeout_ns = 0;
  CHECK(engine->cutover(old_run, b, bad).status.code() == fe::StatusCode::InvalidArgument);

  const auto other_engine = fe_test::make_engine();
  CHECK(other_engine->cutover(old_run, b, options).status.code() ==
        fe::StatusCode::InvalidArgument);

  REQUIRE(old_run.pause().ok());
  CHECK(engine->cutover(old_run, b, options).status.code() == fe::StatusCode::FailedPrecondition);
  REQUIRE(old_run.resume().ok());

#ifdef FE_HAVE_DEBUG
  {
    auto session = old_run.open_debug_session();
    REQUIRE(session.ok());
    const fe::CutoverResult result = engine->cutover(old_run, b, options);
    CHECK(result.status.code() == fe::StatusCode::FailedPrecondition);
    CHECK(result.status.message().find("debug session") != std::string::npos);
  }
#endif
  CHECK(old_run.state() == fe::RunState::Running);
  const std::size_t before = sink.count('A');
  REQUIRE(sink.wait_for('A', before + 5));
  stop(old_run);
  check_contiguous(sink.outputs());
}

// ---- Domain updates ----

namespace {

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

TEST_CASE("Domain update: workers change on the Warm path while the run continues") {
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  fe::EngineOptions engine_options;
  engine_options.domains = {fe_test::domain("work", 1)};
  const auto engine = fe_test::make_engine(engine_options);
  fe::SubscribeOptions subscribe;
  subscribe.kinds = fe::event_kind_bit(fe::EventKind::DomainUpdated);
  auto events = engine->subscribe(subscribe);
  REQUIRE(events.ok());
  const fe::GraphRevision graph = counting_graph(registry, {}, {}, "work");
  Sink sink;
  auto instance = engine->instantiate(graph);
  REQUIRE(instance.ok());
  REQUIRE((*instance)->start(stream(sink, 'A')).ok());
  REQUIRE(sink.wait_for('A', 10));

  fe::ExecutionDomainOptions update = fe_test::domain("work", 3);
  const fe::Result<fe::DomainUpdateReport> report = engine->update_domain(update);
  INFO(report.status().to_string());
  REQUIRE(report.ok());
  CHECK(report->before.workers == 1);
  CHECK(report->after.workers == 3);
  CHECK(report->instances == 1);
  CHECK(report->held_ns >= 0);
  CHECK(domain_metrics(*engine, "work").workers == 3);
  CHECK((*instance)->state() == fe::RunState::Running);
  const std::size_t before = sink.count('A');
  REQUIRE(sink.wait_for('A', before + 10));

  // Back to one worker.
  update.workers = 1;
  REQUIRE(engine->update_domain(update).ok());
  CHECK(domain_metrics(*engine, "work").workers == 1);
  REQUIRE(sink.wait_for('A', sink.count('A') + 10));
  stop(**instance);
  check_contiguous(sink.outputs());

  const fe::Result<fe::Event> event = (*events)->poll(kWait);
  REQUIRE(event.ok());
  CHECK(event->kind == fe::EventKind::DomainUpdated);
  CHECK(event->domain == "work");
  CHECK(event->message.find("1 workers") != std::string::npos);
  CHECK(event->message.find("3 workers") != std::string::npos);
}

TEST_CASE("Domain update: refusals change nothing") {
  fe::EngineOptions engine_options;
  engine_options.domains = {fe_test::domain("work", 2)};
  const auto engine = fe_test::make_engine(engine_options);
  CHECK(engine->update_domain(fe_test::domain("nowhere", 1)).status().code() ==
        fe::StatusCode::NotFound);
  CHECK(engine->update_domain(fe_test::domain("work", 0)).status().code() ==
        fe::StatusCode::InvalidArgument);
  fe::ExecutionDomainOptions low_latency = fe_test::domain("work", 2);
  low_latency.low_latency = true;
  CHECK(engine->update_domain(low_latency).status().code() == fe::StatusCode::InvalidArgument);
  CHECK(engine->update_domain(fe_test::domain("work", 1), 0).status().code() ==
        fe::StatusCode::InvalidArgument);
  fe::ExecutionDomainOptions restrict_default = fe_test::domain("default", 1);
  restrict_default.placement = fe::PlacementMode::Restrict;
  restrict_default.cpus.logical_cpus = {0};
  CHECK(engine->update_domain(restrict_default).status().code() == fe::StatusCode::InvalidArgument);
  CHECK(domain_metrics(*engine, "work").workers == 2);
  // The default domain takes a worker count.
  REQUIRE(engine->update_domain(fe_test::domain("default", 3)).ok());
  CHECK(domain_metrics(*engine, "default").workers == 3);
}

TEST_CASE("Domain update: the Effective CPU Set follows a new Restrict placement") {
  const fe::EngineCapabilities caps = fe::engine_capabilities();
  const std::vector<std::uint32_t> allowed = fe::cpu_topology().allowed();
  REQUIRE_FALSE(allowed.empty());
  fe::NodeRegistry registry;
  fe_test::register_cutover_types(registry);
  fe::EngineOptions engine_options;
  engine_options.domains = {fe_test::domain("rt", 1)};
  const auto engine = fe_test::make_engine(engine_options);
  const fe::GraphRevision graph = counting_graph(registry, {}, {}, "rt");
  Sink sink;
  auto instance = engine->instantiate(graph);
  REQUIRE(instance.ok());
  REQUIRE((*instance)->start(stream(sink, 'A')).ok());
  REQUIRE(sink.wait_for('A', 5));
  CHECK(domain_metrics(*engine, "rt").cpu.effective.empty());  // Automatic

  fe::ExecutionDomainOptions update = fe_test::domain("rt", 2);
  update.placement = fe::PlacementMode::Restrict;
  update.cpus.logical_cpus = {allowed.back()};
  const fe::Result<fe::DomainUpdateReport> report = engine->update_domain(update);
  if (caps.placement_restrict) {
    INFO(report.status().to_string());
    REQUIRE(report.ok());
    CHECK(report->before.cpu.effective.empty());
    CHECK(report->after.cpu.effective == std::vector<std::uint32_t>{allowed.back()});
    CHECK(report->after.cpu.effective_placement == fe::PlacementMode::Restrict);
    CHECK(domain_metrics(*engine, "rt").cpu.effective ==
          std::vector<std::uint32_t>{allowed.back()});
    if (allowed.size() >= 2) {
      update.cpus.logical_cpus = {allowed.front()};
      const fe::Result<fe::DomainUpdateReport> moved = engine->update_domain(update);
      REQUIRE(moved.ok());
      CHECK(moved->after.cpu.effective == std::vector<std::uint32_t>{allowed.front()});
    }
  } else {
    // macOS/iOS cannot bind threads: refused under Fail, nothing changed (#16) ...
    MESSAGE("this platform cannot bind threads to CPUs: Effective CPU Set changes unverified");
    CHECK(report.status().code() == fe::StatusCode::Unimplemented);
    const fe::DomainMetrics unchanged = domain_metrics(*engine, "rt");
    CHECK(unchanged.workers == 1);
    CHECK(unchanged.placement == fe::PlacementMode::Automatic);
    // ... and degraded explicitly otherwise. Darwin has no CPU binding and no affinity query,
    // so the Effective CPU Set stays empty; what an update does change there is the QoS class
    // the workers run with (pthread_set_qos_class_self_np's answer, the core-class hint).
    update.on_placement_failure = fe::CpuFailurePolicy::DegradeToPrefer;
    update.qos = fe::ThreadQos::High;
    const fe::Result<fe::DomainUpdateReport> degraded = engine->update_domain(update);
    REQUIRE(degraded.ok());
    CHECK(degraded->after.workers == 2);
    CHECK(degraded->after.placement == fe::PlacementMode::Restrict);
    CHECK(degraded->after.cpu.effective_placement != fe::PlacementMode::Restrict);
    CHECK(degraded->after.cpu.resolved == std::vector<std::uint32_t>{allowed.back()});
    CHECK(degraded->after.cpu.degradations > degraded->before.cpu.degradations);
    CHECK(degraded->after.cpu.effective.empty());
    CHECK(degraded->before.cpu.effective_qos == fe::ThreadQos::Default);
    if (caps.thread_qos) {
      CHECK(degraded->after.cpu.effective_qos == fe::ThreadQos::High);
    }
  }
  CHECK((*instance)->state() == fe::RunState::Running);
  REQUIRE(sink.wait_for('A', sink.count('A') + 5));
  stop(**instance);
  check_contiguous(sink.outputs());
}
