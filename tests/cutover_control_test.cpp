// Revision cutover and execution domain updates through the Control API: permissions, audit,
// the deployment's report, refusal while a debug session is open, the explicit stop/start
// downgrade, the shadow run ended by a cutover and a recording that spans it.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <vector>

#include "flowengine/control/commands.h"
#include "flowengine/control/control.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#ifdef FE_TEST_RECORDING
#include "flowengine/recording/reader.h"
#endif

#include "control_support.h"
#include "cutover_support.h"
#include "doctest/doctest.h"

namespace {

namespace fs = std::filesystem;
using fe::control::AuditClass;
using fe::control::Role;
using fe::text::DocumentKind;
using fe::text::JsonValue;
using fe_test::kAdmin;

JsonValue parse(const std::string& json) {
  fe::Result<JsonValue> value = fe::text::parse_json(json);
  REQUIRE(value.ok());
  return std::move(value).value();
}

class TempDir {
 public:
  explicit TempDir(const std::string& name) {
    path_ =
        fs::temp_directory_path() /
        (name + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(path_);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  TempDir(TempDir&&) = delete;
  TempDir& operator=(TempDir&&) = delete;
  ~TempDir() {
    std::error_code ignored;
    fs::remove_all(path_, ignored);
  }
  std::string file(const std::string& name) const { return (path_ / name).string(); }

 private:
  fs::path path_;
};

// src -> pass -> count -> output "out", plus node `extra` (of `extra_type`) fed by src.
std::string graph_document(const std::string& count_type = "c.count", const std::string& extra = {},
                           const std::string& extra_type = "c.drop") {
  std::string nodes = R"({"id": "src", "type": "c.src"}, {"id": "pass", "type": "c.pass"},
                         {"id": "count", "type": ")" +
                      count_type + R"("})";
  std::string edges =
      R"({"from": "src.out", "to": "pass.in"}, {"from": "pass.out", "to": "count.in"})";
  if (!extra.empty()) {
    nodes += R"(, {"id": ")" + extra + R"(", "type": ")" + extra_type + R"("})";
    edges += R"(, {"from": "src.out", "to": ")" + extra + R"(.in"})";
  }
  return R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "counting",
             "nodes": [)" +
         nodes + R"(], "edges": [)" + edges + R"(],
             "outputs": [{"name": "out", "from": "count.out"}]})";
}

std::uint64_t publish(fe::control::ControlPlane& plane, const std::string& json) {
  REQUIRE(plane.put_draft(kAdmin, DocumentKind::Graph, "counting", json).ok());
  const fe::Result<std::uint64_t> revision = plane.publish(kAdmin, DocumentKind::Graph, "counting");
  INFO(revision.status().to_string());
  REQUIRE(revision.ok());
  return *revision;
}

std::uint64_t outputs(fe::control::ControlPlane& plane, std::uint64_t deployment) {
  const fe::Result<fe::control::DeploymentInfo> info = plane.deployment(kAdmin, deployment);
  REQUIRE(info.ok());
  const auto it = info->outputs.find("out");
  return it != info->outputs.end() ? it->second : 0;
}

// Polls until `done` (the deployment's counters have no notification).
void wait_until(const std::function<bool()>& done) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (!done()) {
    REQUIRE(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
}

struct Fixture {
  // Holds "c.gate" nodes in start() (destroyed open, after the plane).
  fe_test::Hold gate;
  fe::NodeRegistry registry;
  std::unique_ptr<fe::control::ControlPlane> plane;
  std::uint64_t first = 0;
  std::uint64_t deployment = 0;

  explicit Fixture(fe::control::ControlOptions options = {}, bool deploy_now = true) {
    fe_test::register_cutover_types(registry);
    fe_test::NodeHooks held;
    held.start = [this](fe::LifecycleContext& /*ctx*/) {
      gate.pass();
      return fe::Status();
    };
    fe_test::add_type(registry, fe_test::describe("c.gate", {"in"}, {}), held);
    fe_test::NodeHooks slow;
    slow.process = [](fe::ProcessContext& ctx) {
      std::this_thread::sleep_for(std::chrono::milliseconds(1));  // rate, not synchronization
      fe::Packet out;
      out.header().sequence = ctx.input(0)->header().sequence;
      const fe::Status status = ctx.emit(0, std::move(out));
      return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
    };
    fe_test::add_type(registry, fe_test::describe("c.slow", {"in"}, {"out"}), slow);
    options.registry = &registry;
    plane = fe_test::make_control(std::move(options));
    first = publish(*plane, graph_document());
    if (deploy_now) {
      deploy();
    }
  }
  void deploy() {
    fe::control::DeployRequest request;
    request.graph = "counting";
    request.revision = first;
    const fe::Result<std::uint64_t> id = plane->deploy(kAdmin, request);
    REQUIRE(id.ok());
    deployment = *id;
  }
  void start_and_wait(std::uint64_t count) {
    REQUIRE(plane->start(kAdmin, deployment, fe::RunMode::ContinuousStream).ok());
    wait_until([&] { return outputs(*plane, deployment) >= count; });
  }
  std::vector<fe::control::AuditRecord> audit(const std::string& action) const {
    std::vector<fe::control::AuditRecord> out;
    const auto records = plane->audit(kAdmin, 0, 10'000);
    REQUIRE(records.ok());
    std::copy_if(records->begin(), records->end(), std::back_inserter(out),
                 [&](const auto& record) { return record.action == action; });
    return out;
  }
};

}  // namespace

TEST_CASE("Control API cutover: the deployment switches revision, audited, outputs continue") {
  Fixture f;
  const std::uint64_t second = publish(*f.plane, graph_document("c.count", "tap"));
  f.start_and_wait(10);

  fe::control::CutoverRequest request;
  request.deployment = f.deployment;
  CHECK(f.plane->cutover(fe_test::as(Role::Configure), request).status().code() ==
        fe::StatusCode::PermissionDenied);
  const fe::Result<fe::CutoverReport> report = f.plane->cutover(kAdmin, request);
  INFO(report.status().to_string());
  REQUIRE(report.ok());
  CHECK(report->mode == fe::CutoverMode::Warm);
  CHECK(report->compatibility.compatible);

  const fe::Result<fe::control::DeploymentInfo> info = f.plane->deployment(kAdmin, f.deployment);
  REQUIRE(info.ok());
  CHECK(info->graph_revision == second);
  CHECK(info->progress.state == fe::RunState::Running);
  REQUIRE(info->last_cutover.has_value());
  CHECK(info->last_cutover->to_revision == report->to_revision);
  const std::uint64_t before = outputs(*f.plane, f.deployment);
  wait_until([&] { return outputs(*f.plane, f.deployment) >= before + 10; });

  const auto audits = f.audit("deployments.cutover");
  REQUIRE(audits.size() == 2);
  CHECK(audits[0].outcome == fe::StatusCode::PermissionDenied);
  CHECK(audits[0].audit_class == AuditClass::Access);
  CHECK(audits[1].audit_class == AuditClass::Publish);
  CHECK(audits[1].outcome == fe::StatusCode::Ok);
  CHECK(audits[1].target == "deployment " + std::to_string(f.deployment));
  CHECK(audits[1].detail.find("Warm") != std::string::npos);
  CHECK(audits[1].detail.find("revision " + std::to_string(f.first)) != std::string::npos);

  // The JSON command and the deployment's JSON form.
  const fe::Result<JsonValue> got =
      fe::control::dispatch(*f.plane, kAdmin, "deployments.get",
                            parse(R"({"id": )" + std::to_string(f.deployment) + "}"));
  REQUIRE(got.ok());
  const JsonValue* last = got->find("lastCutover");
  REQUIRE(last != nullptr);
  CHECK(last->find("mode")->as_string() == "Warm");
  CHECK(last->find("steps")->size() == 5);
  CHECK(last->find("checkpoint")->is_object());
  CHECK(got->find("progress")->find("firstOutputNs")->as_int() > 0);
  CHECK(report->from_revision == f.first);
  CHECK(report->to_revision == second);
  // Back to the first revision would drop node "tap" (its checkpoint entry has nowhere to
  // go); the same revision again carries the state over.
  const std::string back = R"({"id": )" + std::to_string(f.deployment) + R"(, "revision": )";
  fe::Result<JsonValue> again = fe::control::dispatch(*f.plane, kAdmin, "deployments.cutover",
                                                      parse(back + std::to_string(f.first) + "}"));
  CHECK(again.status().code() == fe::StatusCode::FailedPrecondition);
  again = fe::control::dispatch(*f.plane, kAdmin, "deployments.cutover",
                                parse(back + std::to_string(second) + "}"));
  INFO(again.status().to_string());
  REQUIRE(again.ok());
  CHECK(again->find("fromRevision")->as_uint() == second);
  CHECK(again->find("toRevision")->as_uint() == second);
  REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
}

TEST_CASE("Control API cutover: the Cutover event names the repository revisions of the report") {
  // Publishing and deploying loaded graphs: the engine's GraphRevision numbers of the two
  // revisions are above 1 and 2.
  Fixture f;
  const std::uint64_t second = publish(*f.plane, graph_document("c.count", "tap"));
  f.start_and_wait(5);
  fe::SubscribeOptions subscribe;
  subscribe.kinds = fe::event_kind_bit(fe::EventKind::Cutover);
  const std::unique_ptr<fe::EventSubscription> events =
      f.plane->subscribe(kAdmin, subscribe).value();
  const auto next_event = [&] {
    fe::Result<fe::Event> event = events->poll(30'000'000'000);
    INFO(event.status().to_string());
    REQUIRE(event.ok());
    return std::move(event).value();
  };

  fe::control::CutoverRequest request;
  request.deployment = f.deployment;
  const fe::Result<fe::CutoverReport> report = f.plane->cutover(kAdmin, request);
  INFO(report.status().to_string());
  REQUIRE(report.ok());
  REQUIRE(report->from_revision == f.first);
  REQUIRE(report->to_revision == second);
  const std::string switched =
      " cutover from revision " + std::to_string(f.first) + " to " + std::to_string(second) + ":";
  fe::Event event = next_event();
  INFO(event.message);
  CHECK(event.graph == "counting");
  CHECK(event.message.find(switched) != std::string::npos);

  // A failed cutover too (back to the first revision would drop node "tap").
  request.revision = f.first;
  CHECK(f.plane->cutover(kAdmin, request).status().code() == fe::StatusCode::FailedPrecondition);
  const fe::Result<fe::control::DeploymentInfo> info = f.plane->deployment(kAdmin, f.deployment);
  REQUIRE(info.ok());
  REQUIRE(info->last_cutover.has_value());
  CHECK(info->last_cutover->from_revision == second);
  CHECK(info->last_cutover->to_revision == f.first);
  event = next_event();
  INFO(event.message);
  CHECK(event.message.find(" cutover from revision " + std::to_string(second) + " to " +
                           std::to_string(f.first) + " failed") != std::string::npos);
  REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
}

TEST_CASE("Control API cutover: refused while a debug session is open; incompatible state") {
  Fixture f;
  const std::uint64_t incompatible = publish(*f.plane, graph_document("c.pass"));
  f.start_and_wait(5);
  fe::control::CutoverRequest request;
  request.deployment = f.deployment;
  request.revision = f.first;

#ifdef FE_HAVE_DEBUG
  const fe::control::DebugTarget target{f.deployment, 0};
  REQUIRE(f.plane->debug_open(kAdmin, target).ok());
  fe::Result<fe::CutoverReport> refused = f.plane->cutover(kAdmin, request);
  CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(refused.status().message().find("debug session") != std::string::npos);
  REQUIRE(f.plane->debug_close(kAdmin, target).ok());
#else
  fe::Result<fe::CutoverReport> refused = fe::CutoverReport{};
#endif

  request.revision = incompatible;
  refused = f.plane->cutover(kAdmin, request);
  CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(refused.status().message().find("cannot restore the state") != std::string::npos);
  fe::Result<fe::control::DeploymentInfo> info = f.plane->deployment(kAdmin, f.deployment);
  REQUIRE(info.ok());
  CHECK(info->graph_revision == f.first);
  CHECK(info->progress.state == fe::RunState::Running);
  REQUIRE(info->last_cutover.has_value());
  CHECK_FALSE(info->last_cutover->compatibility.compatible);

  request.allow_stop_start = true;
  const fe::Result<fe::CutoverReport> downgraded = f.plane->cutover(kAdmin, request);
  INFO(downgraded.status().to_string());
  REQUIRE(downgraded.ok());
  CHECK(downgraded->mode == fe::CutoverMode::StopStart);
  info = f.plane->deployment(kAdmin, f.deployment);
  REQUIRE(info.ok());
  CHECK(info->graph_revision == incompatible);
  const auto audits = f.audit("deployments.cutover");
#ifdef FE_HAVE_DEBUG
  constexpr std::size_t kSkipped = 0;
  REQUIRE(audits.size() == 3);
  CHECK(audits[0].outcome == fe::StatusCode::FailedPrecondition);  // the debug session
#else
  constexpr std::size_t kSkipped = 1;  // no debug session to be refused by
  REQUIRE(audits.size() == 2);
#endif
  CHECK(audits[1 - kSkipped].outcome == fe::StatusCode::FailedPrecondition);
  CHECK(audits[2 - kSkipped].outcome == fe::StatusCode::Ok);
  CHECK(audits[2 - kSkipped].detail.find("StopStart") != std::string::npos);
  CHECK(audits[2 - kSkipped].detail.find("stop/start allowed") ==
        std::string::npos);  // the summary
  request.timeout_ns = 0;
  CHECK(f.plane->cutover(kAdmin, request).status().code() == fe::StatusCode::InvalidArgument);
  REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
}

TEST_CASE("Control API cutover: a deployment being cut over cannot be deleted") {
  Fixture f;
  const std::uint64_t second = publish(*f.plane, graph_document("c.count", "held", "c.gate"));
  f.start_and_wait(5);
  fe::control::CutoverRequest request;
  request.deployment = f.deployment;
  request.revision = second;
  fe::Result<fe::CutoverReport> report = fe::internal_error("not run");
  std::thread cutover([&] { report = f.plane->cutover(kAdmin, request); });
  const bool held = f.gate.wait_entered();  // the new instance's Start step
  const fe::Status deleted = held ? f.plane->undeploy(kAdmin, f.deployment) : fe::Status();
  f.gate.open();
  cutover.join();
  REQUIRE(held);
  INFO(report.status().to_string());
  CHECK(report.ok());
  // The cutover completed into a deployment that still exists.
  INFO(deleted.to_string());
  CHECK(deleted.code() == fe::StatusCode::FailedPrecondition);
  const fe::Result<fe::control::DeploymentInfo> info = f.plane->deployment(kAdmin, f.deployment);
  REQUIRE(info.ok());
  CHECK(info->graph_revision == second);
  CHECK(info->progress.state == fe::RunState::Running);
  const auto audits = f.audit("deployments.delete");
  REQUIRE(audits.size() == 1);
  CHECK(audits[0].outcome == fe::StatusCode::FailedPrecondition);

  // Once it ended, the deployment is deleted, and a later cutover finds it gone.
  CHECK(f.plane->undeploy(kAdmin, f.deployment).ok());
  CHECK(f.plane->cutover(kAdmin, request).status().code() == fe::StatusCode::NotFound);
  CHECK(f.plane->undeploy(kAdmin, f.deployment).code() == fe::StatusCode::NotFound);
}

TEST_CASE("Control API cutovers continue the deployment's input packets where the last ended") {
  Fixture f({}, /*deploy_now=*/false);
  constexpr std::uint64_t kPackets = 3000;
  const std::string graph = R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "fed",
      "nodes": [{"id": "slow", "type": "c.slow"}],
      "inputs": [{"name": "in", "to": "slow.in", "options": {"maxPackets": 2}}],
      "outputs": [{"name": "out", "from": "slow.out"}]})";
  std::string packets;
  for (std::uint64_t i = 0; i < kPackets; ++i) {
    packets += (i == 0 ? "" : ", ") + std::string(R"({"header": {"sequence": )") +
               std::to_string(i) + "}}";
  }
  const std::string run_config =
      R"({"schemaVersion": 1, "kind": "flowengine.runconfig", "inputs": {"Main": {"in": [)" +
      packets + "]}}}";
  REQUIRE(f.plane->put_draft(kAdmin, DocumentKind::Graph, "fed", graph).ok());
  REQUIRE(f.plane->publish(kAdmin, DocumentKind::Graph, "fed").ok());
  REQUIRE(f.plane->put_draft(kAdmin, DocumentKind::RunConfig, "feed", run_config).ok());
  REQUIRE(f.plane->publish(kAdmin, DocumentKind::RunConfig, "feed").ok());
  fe::control::DeployRequest deploy;
  deploy.graph = "fed";
  deploy.run_config = "feed";
  const fe::Result<std::uint64_t> id = f.plane->deploy(kAdmin, deploy);
  INFO(id.status().to_string());
  REQUIRE(id.ok());
  REQUIRE(f.plane->start(kAdmin, *id, fe::RunMode::FiniteBatch).ok());

  // Two Warm cutovers while the inputs are being consumed: the second run starts after what
  // the first consumed, the third after what both did.
  std::uint64_t skipped = 0;
  for (int i = 0; i < 2; ++i) {
    const std::uint64_t seen = outputs(*f.plane, *id);
    wait_until([&] { return outputs(*f.plane, *id) >= seen + 50; });
    fe::control::CutoverRequest request;
    request.deployment = *id;
    const fe::Result<fe::CutoverReport> report = f.plane->cutover(kAdmin, request);
    INFO(report.status().to_string());
    REQUIRE(report.ok());
    CHECK(report->mode == fe::CutoverMode::Warm);
    const auto it = report->skipped_inputs.find("in");
    REQUIRE(it != report->skipped_inputs.end());
    CHECK(it->second > 0);  // what this cutover's old run consumed
    skipped += it->second;
  }
  CHECK(skipped < kPackets);  // the last run had packets left
  const auto done = [&] {
    const fe::Result<fe::control::DeploymentInfo> info = f.plane->deployment(kAdmin, *id);
    REQUIRE(info.ok());
    return fe::is_terminal(info->progress.state);
  };
  wait_until(done);
  const fe::Result<fe::control::DeploymentInfo> info = f.plane->deployment(kAdmin, *id);
  REQUIRE(info.ok());
  CHECK(info->progress.state == fe::RunState::Completed);
  // Every packet went through once: none repeated by a later run, none skipped.
  CHECK(outputs(*f.plane, *id) == kPackets);
}

TEST_CASE("Control API domain update: workers change, audited as Config") {
  fe::control::ControlOptions options;
  options.engine.domains = {fe_test::domain("work", 1)};
  Fixture f(std::move(options));
  f.start_and_wait(3);
  fe::ExecutionDomainOptions update = fe_test::domain("work", 2);
  CHECK(f.plane->update_domain(fe_test::as(Role::Operate), update).status().code() ==
        fe::StatusCode::PermissionDenied);
  const fe::Result<fe::DomainUpdateReport> report =
      f.plane->update_domain(fe_test::as(Role::Configure), update);
  INFO(report.status().to_string());
  REQUIRE(report.ok());
  CHECK(report->before.workers == 1);
  CHECK(report->after.workers == 2);
  const fe::Result<fe::control::EngineInfo> engine = f.plane->engine_info(kAdmin);
  REQUIRE(engine.ok());
  const auto work = std::find_if(engine->domains.begin(), engine->domains.end(),
                                 [](const fe::DomainMetrics& d) { return d.name == "work"; });
  REQUIRE(work != engine->domains.end());
  CHECK(work->workers == 2);
  CHECK(f.plane->update_domain(kAdmin, update, 0).status().code() ==
        fe::StatusCode::InvalidArgument);

  // The JSON command takes the domain in its deployment document form.
  const fe::Result<JsonValue> updated = fe::control::dispatch(
      *f.plane, kAdmin, "domains.update",
      parse(
          R"({"domain": {"name": "work", "workers": 3, "onPlacementFailure": "DegradeToPrefer"}})"));
  INFO(updated.status().to_string());
  REQUIRE(updated.ok());
  CHECK(updated->find("after")->find("workers")->as_uint() == 3);
  // The metrics carry the failure policy, from which a client's update starts.
  CHECK(updated->find("before")->find("onPlacementFailure")->as_string() == "Fail");
  CHECK(updated->find("after")->find("onPlacementFailure")->as_string() == "DegradeToPrefer");
  const fe::Result<JsonValue> bad = fe::control::dispatch(
      *f.plane, kAdmin, "domains.update", parse(R"({"domain": {"name": "work", "workerz": 3}})"));
  CHECK(bad.status().code() == fe::StatusCode::InvalidArgument);
  CHECK(bad.status().message().find("domain") != std::string::npos);

  const auto audits = f.audit("domains.update");
  REQUIRE(audits.size() == 4);
  CHECK(audits[0].audit_class == AuditClass::Access);
  CHECK(audits[1].audit_class == AuditClass::Config);
  CHECK(audits[1].target == "domain work");
  CHECK(audits[1].detail.find("workers 2") != std::string::npos);
  CHECK(audits[2].outcome == fe::StatusCode::InvalidArgument);
  CHECK(audits[3].outcome == fe::StatusCode::Ok);
  CHECK(outputs(*f.plane, f.deployment) > 0);
  REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
}

#ifdef FE_TEST_RECORDING

TEST_CASE("Control API cutover ends the deployment's shadow run") {
  Fixture f;
  f.start_and_wait(5);
  fe::control::ShadowRequest shadow;
  shadow.deployment = f.deployment;
  shadow.graph.graph = "counting";
  const fe::Result<JsonValue> started = f.plane->shadow_start(kAdmin, shadow);
  INFO(started.status().to_string());
  REQUIRE(started.ok());
  fe::control::CutoverRequest request;
  request.deployment = f.deployment;
  const fe::Result<fe::CutoverReport> report = f.plane->cutover(kAdmin, request);
  INFO(report.status().to_string());
  REQUIRE(report.ok());
  const fe::Result<JsonValue> status = f.plane->shadow_status(kAdmin, f.deployment);
  REQUIRE(status.ok());
  CHECK_FALSE(status->find("active")->as_bool());
  REQUIRE(status->find("endReason") != nullptr);
  CHECK(status->find("endReason")->as_string().find("cut over") != std::string::npos);
  CHECK(f.plane->shadow_stop(kAdmin, f.deployment).status().code() ==
        fe::StatusCode::FailedPrecondition);
  const auto audits = f.audit("deployments.cutover");
  REQUIRE(audits.size() == 1);
  CHECK(audits[0].detail.find("shadow run ended") != std::string::npos);
  // A new shadow run can be attached to the new instance.
  REQUIRE(f.plane->shadow_start(kAdmin, shadow).ok());
  REQUIRE(f.plane->shadow_stop(kAdmin, f.deployment).ok());
  REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
}

TEST_CASE("A recording spanning a cutover holds both instances and the switch") {
  TempDir dir("fe-cutover-recording");
  Fixture f({}, /*deploy_now=*/false);
  const std::uint64_t second = publish(*f.plane, graph_document("c.count", "tap"));
  // Instances are tapped when they are created: the recording starts before the deployment.
  REQUIRE(f.plane
              ->start_recording(
                  kAdmin, {dir.file("rec"), "metadata", fe_test::unbounded_recording_policy()})
              .ok());
  f.deploy();
  f.start_and_wait(5);
  fe::control::CutoverRequest request;
  request.deployment = f.deployment;
  request.revision = second;
  const fe::Result<fe::CutoverReport> report = f.plane->cutover(kAdmin, request);
  INFO(report.status().to_string());
  REQUIRE(report.ok());
  const std::uint64_t before = outputs(*f.plane, f.deployment);
  wait_until([&] { return outputs(*f.plane, f.deployment) >= before + 5; });
  REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
  REQUIRE(f.plane->stop_recording(kAdmin).ok());

  const auto reader = fe::recording::RecordingReader::open(dir.file("rec"));
  INFO(reader.status().to_string());
  REQUIRE(reader.ok());
  std::set<std::uint64_t> revisions;
  for (const fe::recording::RecordedMembership& membership : (*reader)->info().memberships) {
    CHECK(membership.graph == "counting");
    revisions.insert(membership.graph_revision);
  }
  CHECK(revisions.size() == 2);  // the old and the new instance (engine revision numbers)
  const auto entries = (*reader)->read_all({});
  REQUIRE(entries.ok());
  bool switched = false;
  for (const fe::recording::RecordingEntry& entry : *entries) {
    switched = switched || (entry.kind == fe::recording::EntryKind::Timeline &&
                            entry.timeline.event.kind == fe::EventKind::Cutover);
  }
  CHECK(switched);
}

#endif

TEST_CASE("Control API cutover: a profile over its resource budget is refused, nothing changes") {
  Fixture f({}, false);
  // A plugin host as ProcessPluginLoader registers it, with its limit.
  fe::NodeOrigin origin{fe::NodeHosting::ProcessHost, "/opt/acme/libacme.so", false};
  origin.max_memory_bytes = std::uint64_t{1} << 30U;
  REQUIRE(f.registry
              .register_node(
                  fe_test::describe("c.hosted", {"in"}, {"out"}),
                  [] { return std::unique_ptr<fe::Node>(); }, origin)
              .ok());
  const auto profile = [&](std::uint64_t memory) {
    const std::string json = R"({"schemaVersion": 1, "kind": "flowengine.deployment",
                                 "name": "budgeted", "resourceBudget": {"memoryBytes": )" +
                             std::to_string(memory) + "}}";
    REQUIRE(f.plane->put_draft(kAdmin, DocumentKind::Deployment, "budgeted", json).ok());
    REQUIRE(f.plane->publish(kAdmin, DocumentKind::Deployment, "budgeted").ok());
  };
  profile(std::uint64_t{2} << 30U);
  fe::control::DeployRequest deploy;
  deploy.graph = "counting";
  deploy.revision = f.first;
  deploy.profile = "budgeted";
  const fe::Result<std::uint64_t> id = f.plane->deploy(kAdmin, deploy);
  INFO(id.status().to_string());
  REQUIRE(id.ok());
  f.deployment = *id;
  const std::uint64_t second = publish(*f.plane, graph_document("c.count", "tap"));
  f.start_and_wait(10);

  const auto refused = [&](const char* expected) {
    fe::control::CutoverRequest request;
    request.deployment = f.deployment;
    const fe::Result<fe::CutoverReport> report = f.plane->cutover(kAdmin, request);
    INFO(report.status().to_string());
    CHECK(report.status().code() == fe::StatusCode::FailedPrecondition);
    CHECK(report.status().message().find("does not fit its resource budget") != std::string::npos);
    CHECK(report.status().message().find(expected) != std::string::npos);
    const fe::Result<fe::control::DeploymentInfo> info = f.plane->deployment(kAdmin, f.deployment);
    REQUIRE(info.ok());
    CHECK(info->graph_revision == f.first);
    CHECK(info->progress.state == fe::RunState::Running);
    CHECK(!info->last_cutover.has_value());
    const std::uint64_t before = outputs(*f.plane, f.deployment);
    wait_until([&] { return outputs(*f.plane, f.deployment) >= before + 10; });
  };
  // The profile's budget shrank below the plugin host's request.
  profile(std::uint64_t{512} << 20U);
  refused("plugin host for 'libacme.so' 1073741824");
  // A host without a limit cannot be counted against a budget.
  profile(std::uint64_t{4} << 30U);
  REQUIRE(f.registry
              .register_node(fe_test::describe("c.free", {"in"}, {"out"}),
                             [] { return std::unique_ptr<fe::Node>(); },
                             {fe::NodeHosting::ProcessHost, "/opt/acme/libfree.so", false})
              .ok());
  refused("libfree.so");

  // Within the budget again, the cutover goes on.
  REQUIRE(f.registry.unregister_node("c.free").ok());
  fe::control::CutoverRequest request;
  request.deployment = f.deployment;
  const fe::Result<fe::CutoverReport> report = f.plane->cutover(kAdmin, request);
  INFO(report.status().to_string());
  REQUIRE(report.ok());
  const fe::Result<fe::control::DeploymentInfo> info = f.plane->deployment(kAdmin, f.deployment);
  REQUIRE(info.ok());
  CHECK(info->graph_revision == second);
  REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
}

TEST_CASE("Control API phase activation: engine.info reports it, domains.update keeps it") {
  fe::control::ControlOptions options;
  fe::ExecutionDomainOptions post = fe_test::domain("post", 1);
  post.active_phases = {fe::PhaseKind::Finalize};
  options.engine.domains = {fe_test::domain("work", 1), post};
  Fixture f(std::move(options), false);
  const fe::Result<JsonValue> info =
      fe::control::dispatch(*f.plane, kAdmin, "engine.info", parse("{}"));
  REQUIRE(info.ok());
  const JsonValue* domains = info->find("domains");
  REQUIRE(domains != nullptr);
  const JsonValue* found = nullptr;
  const JsonValue* work = nullptr;
  for (std::size_t i = 0; i < domains->size(); ++i) {
    const JsonValue& d = domains->items()[i];
    if (d.find("name")->as_string() == "post") {
      found = &d;
    } else if (d.find("name")->as_string() == "work") {
      work = &d;
    }
  }
  REQUIRE(found != nullptr);
  REQUIRE(work != nullptr);
  REQUIRE(found->find("activePhases")->size() == 1);
  CHECK(found->find("activePhases")->items()[0].as_string() == "Finalize");
  CHECK_FALSE(found->find("active")->as_bool());  // parked: no Run is in Finalize
  CHECK(found->find("deactivations")->as_uint() == 0);
  CHECK_FALSE(found->find("useReleasedCpus")->as_bool());
  CHECK(found->find("borrowedCpus")->size() == 0);
  const JsonValue* phases = found->find("phases");
  REQUIRE(phases->size() == 4);
  CHECK(phases->items()[0].find("phase")->as_string() == "Prepare");
  CHECK_FALSE(phases->items()[0].find("active")->as_bool());
  CHECK(phases->items()[2].find("phase")->as_string() == "Finalize");
  CHECK(phases->items()[2].find("active")->as_bool());
  CHECK(phases->items()[2].find("cpus")->size() == 0);  // Automatic: any CPU
  CHECK(work->find("active")->as_bool());
  CHECK(work->find("activePhases")->size() == 0);

  // domains.update must repeat the phases: they cannot change.
  const fe::Result<JsonValue> changed = fe::control::dispatch(
      *f.plane, kAdmin, "domains.update", parse(R"({"domain": {"name": "post", "workers": 2}})"));
  CHECK(changed.status().code() == fe::StatusCode::InvalidArgument);
  CHECK(changed.status().message().find("active_phases") != std::string::npos);
  const fe::Result<JsonValue> kept = fe::control::dispatch(
      *f.plane, kAdmin, "domains.update",
      parse(R"({"domain": {"name": "post", "workers": 2, "activePhases": ["Finalize"]}})"));
  INFO(kept.status().to_string());
  REQUIRE(kept.ok());
  CHECK(kept->find("after")->find("workers")->as_uint() == 2);
  CHECK_FALSE(kept->find("after")->find("active")->as_bool());
}
