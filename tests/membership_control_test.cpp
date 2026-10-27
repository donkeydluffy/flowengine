// Membership changes through the Control API (deployments.membership, FR-GRAPH-009): items
// join and leave a device template of a deployment's graph, which is cut over to the
// re-expanded revision with the next Membership Epoch and published only once the cutover
// succeeded; permissions, audit, refusals that publish nothing, and a recording that holds
// both epochs.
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
#include "flowengine/node.h"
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

// "m.probe": consumes its input; start() fails while parameter "fail" is true (a device
// that does not answer) and waits for `gate` while parameter "hold" is true.
class DeviceProbe final : public fe::Node {
 public:
  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d = fe_test::describe("m.probe", {"in"}, {});
    fe::ParamSpec fail;
    fail.id = "fail";
    fail.type = fe::ParamType::Bool;
    fail.default_value = false;
    fe::ParamSpec hold = fail;
    hold.id = "hold";
    d.params = {fail, hold};
    return d;
  }
  explicit DeviceProbe(fe_test::Hold& gate) : gate_(gate) {}

  fe::Status configure(const fe::NodeConfig& config) override {
    const bool* fail = config.values.get<bool>("fail");
    fail_ = fail != nullptr && *fail;
    const bool* hold = config.values.get<bool>("hold");
    hold_ = hold != nullptr && *hold;
    return {};
  }
  fe::Status start(fe::LifecycleContext& /*ctx*/) override {
    if (hold_) {
      gate_.pass();
    }
    return fail_ ? fe::Status(fe::StatusCode::Unavailable, "device does not answer") : fe::Status();
  }
  fe::Status process(fe::ProcessContext& /*ctx*/) override { return {}; }

 private:
  fe_test::Hold& gate_;
  bool fail_ = false;
  bool hold_ = false;
};

// Graph "devices": template "cams" of subgraph "chain" (src -> count -> output "out", and a
// probe fed by src) with items `items` (JSON), graph output "first" from item d0.
std::string devices_document(const std::string& items) {
  return R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "devices",
    "subgraphs": [{"schemaVersion": 1, "kind": "flowengine.subgraph", "name": "chain",
      "version": 1,
      "nodes": [{"id": "src", "type": "c.src"}, {"id": "count", "type": "c.count"},
                {"id": "probe", "type": "m.probe"}],
      "edges": [{"from": "src.out", "to": "count.in"}, {"from": "src.out", "to": "probe.in"}],
      "outputs": [{"name": "out", "from": "count.out"}],
      "params": [{"name": "fail", "targets": ["probe.fail"], "default": false},
                 {"name": "hold", "targets": ["probe.hold"], "default": false}]}],
    "nodes": [],
    "instances": [{"id": "cams", "subgraph": "chain", "version": 1, "items": )" +
         items + R"(}],
    "outputs": [{"name": "first", "from": "cams[d0].out"}]})";
}

// Polls until `done` (the deployment's counters have no notification).
void wait_until(const std::function<bool()>& done) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (!done()) {
    REQUIRE(std::chrono::steady_clock::now() < deadline);
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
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

struct Fixture {
  // Holds item probes with "hold" in start() (destroyed open, after the plane).
  fe_test::Hold gate;
  fe::NodeRegistry registry;
  std::unique_ptr<fe::control::ControlPlane> plane;
  std::uint64_t first = 0;
  std::uint64_t deployment = 0;

  explicit Fixture(bool deploy_now = true, fe::control::ControlOptions options = {},
                   bool publish_now = true) {
    fe_test::register_cutover_types(registry);
    REQUIRE(registry
                .register_node(DeviceProbe::descriptor(),
                               [this] { return std::make_unique<DeviceProbe>(gate); })
                .ok());
    options.registry = &registry;
    plane = fe_test::make_control(std::move(options));
    if (publish_now) {
      first = publish(devices_document(R"([{"key": "d0"}])"));
    }
    if (deploy_now) {
      deploy();
    }
  }
  std::uint64_t publish(const std::string& json) const {
    REQUIRE(plane->put_draft(kAdmin, DocumentKind::Graph, "devices", json).ok());
    const fe::Result<std::uint64_t> revision =
        plane->publish(kAdmin, DocumentKind::Graph, "devices");
    INFO(revision.status().to_string());
    REQUIRE(revision.ok());
    return *revision;
  }
  void deploy() {
    fe::control::DeployRequest request;
    request.graph = "devices";
    request.revision = first;
    const fe::Result<std::uint64_t> id = plane->deploy(kAdmin, request);
    INFO(id.status().to_string());
    REQUIRE(id.ok());
    deployment = *id;
  }
  void start() const {
    REQUIRE(plane->start(kAdmin, deployment, fe::RunMode::ContinuousStream).ok());
  }
  fe::control::DeploymentInfo info() const {
    const fe::Result<fe::control::DeploymentInfo> got = plane->deployment(kAdmin, deployment);
    REQUIRE(got.ok());
    return *got;
  }
  std::uint64_t outputs() const {
    const fe::control::DeploymentInfo got = info();
    const auto it = got.outputs.find("first");
    return it != got.outputs.end() ? it->second : 0;
  }
  // Activations of `node` in the deployment's current run.
  std::uint64_t activations(const std::string& node) const {
    const auto metrics = plane->deployment_metrics(kAdmin, deployment);
    REQUIRE(metrics.ok());
    for (const fe::NodeMetrics& metric : metrics->nodes) {
      if (metric.id == node) {
        return metric.activations;
      }
    }
    return 0;
  }
  fe::control::DocumentInfo document() const {
    const auto documents = plane->list_documents(kAdmin);
    REQUIRE(documents.ok());
    for (const fe::control::DocumentInfo& document : *documents) {
      if (document.kind == DocumentKind::Graph && document.name == "devices") {
        return document;
      }
    }
    return {};
  }
  std::size_t revisions() const { return document().revisions.size(); }
  // The item keys of the current revision.
  std::vector<std::string> current_keys() const;
  std::vector<fe::control::AuditRecord> audit() const {
    std::vector<fe::control::AuditRecord> out;
    const auto records = plane->audit(kAdmin, 0, 10'000);
    REQUIRE(records.ok());
    std::copy_if(records->begin(), records->end(), std::back_inserter(out),
                 [&](const auto& record) { return record.action == "deployments.membership"; });
    return out;
  }
  fe::control::MembershipRequest request() const {
    fe::control::MembershipRequest out;
    out.deployment = deployment;
    out.instance = "cams";
    return out;
  }
};

std::vector<std::string> item_keys(const JsonValue& document) {
  std::vector<std::string> keys;
  for (const JsonValue& item : document.find("instances")->items()[0].find("items")->items()) {
    keys.push_back(item.find("key")->as_string());
  }
  return keys;
}

std::vector<std::string> Fixture::current_keys() const {
  const auto json = plane->get_document(kAdmin, DocumentKind::Graph, "devices", 0);
  REQUIRE(json.ok());
  return item_keys(parse(*json));
}

}  // namespace

TEST_CASE("Control API membership: a device joins, then leaves, each in a new epoch") {
  Fixture f;
  f.start();
  wait_until([&] { return f.outputs() >= 10; });

  fe::control::MembershipRequest join = f.request();
  join.add.push_back({"d1", {}});
  CHECK(f.plane->change_membership(fe_test::as(Role::Configure), join).status().code() ==
        fe::StatusCode::PermissionDenied);
  fe::SubscribeOptions subscribe;
  subscribe.kinds = fe::event_kind_bit(fe::EventKind::Cutover);
  const std::unique_ptr<fe::EventSubscription> events =
      f.plane->subscribe(kAdmin, subscribe).value();
  const fe::Result<fe::control::MembershipReport> joined = f.plane->change_membership(kAdmin, join);
  INFO(joined.status().to_string());
  REQUIRE(joined.ok());
  // The Cutover event names the repository revision it left; the new one is published after.
  const fe::Result<fe::Event> event = events->poll(30'000'000'000);
  REQUIRE(event.ok());
  INFO(event->message);
  CHECK(event->message.find(" cutover from revision " + std::to_string(f.first) +
                            " to a new revision: ") != std::string::npos);
  CHECK(event->message.find("Membership Epoch 1 -> 2") != std::string::npos);
  CHECK(joined->instance == "cams");
  CHECK(joined->added == std::vector<std::string>{"d1"});
  CHECK(joined->removed.empty());
  CHECK(joined->from_revision == f.first);
  CHECK(joined->revision == f.first + 1);
  CHECK(joined->previous_membership_epoch == 1);
  CHECK(joined->membership_epoch == 2);
  CHECK(joined->cutover.mode == fe::CutoverMode::Warm);
  CHECK(joined->cutover.compatibility.fresh ==
        std::vector<std::string>{"cams__d1__src", "cams__d1__count"});
  CHECK(joined->cutover.to_revision == joined->revision);

  fe::control::DeploymentInfo info = f.info();
  CHECK(info.graph_revision == joined->revision);
  CHECK(info.progress.membership_epoch == 2);
  CHECK(info.progress.state == fe::RunState::Running);
  // The joining device's nodes run; the existing one keeps producing.
  wait_until([&] { return f.activations("cams__d1__count") >= 10; });
  const std::uint64_t before = f.outputs();
  wait_until([&] { return f.outputs() >= before + 10; });
  // The published revision holds the new item list.
  const auto document = f.plane->get_document(kAdmin, DocumentKind::Graph, "devices", 0);
  REQUIRE(document.ok());
  CHECK(item_keys(parse(*document)) == std::vector<std::string>{"d0", "d1"});

  // The JSON command: d1 leaves.
  const fe::Result<JsonValue> left = fe::control::dispatch(
      *f.plane, kAdmin, "deployments.membership",
      parse(R"({"id": )" + std::to_string(f.deployment) +
            R"(, "instance": "cams", "remove": ["d1"], "timeoutNs": 20000000000})"));
  INFO(left.status().to_string());
  REQUIRE(left.ok());
  CHECK(left->find("removed")->items()[0].as_string() == "d1");
  CHECK(left->find("previousMembershipEpoch")->as_uint() == 2);
  CHECK(left->find("membershipEpoch")->as_uint() == 3);
  CHECK(left->find("revision")->as_uint() == f.first + 2);
  const JsonValue* compatibility = left->find("cutover")->find("compatibility");
  CHECK(compatibility->find("dropped")->size() == 3);  // src, count, probe
  info = f.info();
  CHECK(info.progress.membership_epoch == 3);
  CHECK(f.activations("cams__d1__count") == 0);
  const std::uint64_t after = f.outputs();
  wait_until([&] { return f.outputs() >= after + 10; });

  const auto audits = f.audit();
  REQUIRE(audits.size() == 3);
  CHECK(audits[0].audit_class == AuditClass::Access);
  CHECK(audits[1].audit_class == AuditClass::Publish);
  CHECK(audits[1].outcome == fe::StatusCode::Ok);
  CHECK(audits[1].target == "deployment " + std::to_string(f.deployment));
  CHECK(audits[1].detail.find("instance cams; add d1; remove -") != std::string::npos);
  CHECK(audits[1].detail.find("Membership Epoch 1 -> 2") != std::string::npos);
  CHECK(audits[1].detail.find("Warm") != std::string::npos);
  CHECK(audits[2].detail.find("remove d1") != std::string::npos);
  REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
}

TEST_CASE("Control API membership: refusals and failures publish nothing") {
  Fixture f;
  f.start();
  wait_until([&] { return f.outputs() >= 5; });
  const std::size_t revisions = f.revisions();
  const auto refused = [&](const fe::control::MembershipRequest& request, fe::StatusCode code) {
    const fe::Result<fe::control::MembershipReport> report =
        f.plane->change_membership(kAdmin, request);
    INFO(report.status().to_string());
    CHECK(report.status().code() == code);
    CHECK(f.revisions() == revisions);
    const fe::control::DeploymentInfo info = f.info();
    CHECK(info.graph_revision == f.first);
    CHECK(info.progress.membership_epoch == 1);
    CHECK(info.progress.state == fe::RunState::Running);
  };

  fe::control::MembershipRequest request = f.request();
  refused(request, fe::StatusCode::InvalidArgument);  // nothing to change
  request.add.push_back({"d0", {}});
  refused(request, fe::StatusCode::AlreadyExists);
  request.remove = {"d0"};
  refused(request, fe::StatusCode::InvalidArgument);  // added and removed
  request.add.clear();
  request.remove = {"d9"};
  refused(request, fe::StatusCode::NotFound);
  request.remove = {"d0"};  // the graph output names cams[d0]: the edited graph does not load
  refused(request, fe::StatusCode::NotFound);
  request.remove.clear();
  request.instance = "nothing";
  request.add.push_back({"d1", {}});
  refused(request, fe::StatusCode::NotFound);
  request.instance = "cams";
  request.timeout_ns = 0;
  refused(request, fe::StatusCode::InvalidArgument);

  // The new device does not answer: the cutover fails, the old run continues.
  request = f.request();
  request.add.push_back({"d1", {{"fail", true}}});
  refused(request, fe::StatusCode::Unavailable);
  fe::control::DeploymentInfo info = f.info();
  REQUIRE(info.last_cutover.has_value());
  CHECK(info.last_cutover->to_revision == 0);
  const std::uint64_t before = f.outputs();
  wait_until([&] { return f.outputs() >= before + 10; });

#ifdef FE_HAVE_DEBUG
  // A debug session holds the deployment.
  const fe::control::DebugTarget target{f.deployment, 0};
  REQUIRE(f.plane->debug_open(kAdmin, target).ok());
  request = f.request();
  request.add.push_back({"d1", {}});
  refused(request, fe::StatusCode::FailedPrecondition);
  REQUIRE(f.plane->debug_close(kAdmin, target).ok());
#endif

  // A membership change edits the revision the deployment runs, which must be current.
  const std::uint64_t other = f.publish(devices_document(R"([{"key": "d0"}, {"key": "x"}])"));
  const fe::Result<fe::control::MembershipReport> stale =
      f.plane->change_membership(kAdmin, request);
  CHECK(stale.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(stale.status().message().find("current revision " + std::to_string(other)) !=
        std::string::npos);
  CHECK(f.revisions() == revisions + 1);

  const auto audits = f.audit();
#ifdef FE_HAVE_DEBUG
  REQUIRE(audits.size() == 10);
#else
  REQUIRE(audits.size() == 9);  // without the debug-session refusal
#endif
  for (const fe::control::AuditRecord& record : audits) {
    CHECK(record.audit_class == AuditClass::Publish);
    CHECK(record.outcome != fe::StatusCode::Ok);
  }
  CHECK(audits[7].detail.find("Unavailable") == std::string::npos);  // the summary, not codes
  CHECK(audits[7].detail.find("ResumeOld") != std::string::npos);
  CHECK(audits[7].detail.find("Membership Epoch 1 (unchanged)") != std::string::npos);
  REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
}

TEST_CASE("Control API membership: concurrent changes of one deployment are serialized") {
  Fixture f;
  f.start();
  wait_until([&] { return f.outputs() >= 5; });
  fe::control::MembershipRequest a = f.request();
  a.add.push_back({"d1", {}});
  fe::control::MembershipRequest b = f.request();
  b.add.push_back({"d2", {}});
  fe::Result<fe::control::MembershipReport> first = fe::internal_error("not run");
  std::thread other([&] { first = f.plane->change_membership(kAdmin, a); });
  const fe::Result<fe::control::MembershipReport> second = f.plane->change_membership(kAdmin, b);
  other.join();
  // Either both ran one after the other, or one found the other running: never two revisions
  // edited from the same one.
  const int succeeded = (first.ok() ? 1 : 0) + (second.ok() ? 1 : 0);
  REQUIRE(succeeded >= 1);
  for (const fe::Result<fe::control::MembershipReport>* result :
       {static_cast<const fe::Result<fe::control::MembershipReport>*>(&first), &second}) {
    if (!result->ok()) {
      CHECK(result->status().code() == fe::StatusCode::FailedPrecondition);
    }
  }
  CHECK(f.revisions() == static_cast<std::size_t>(1 + succeeded));
  const fe::control::DeploymentInfo info = f.info();
  CHECK(info.progress.membership_epoch == static_cast<std::uint64_t>(1 + succeeded));
  const auto document = f.plane->get_document(kAdmin, DocumentKind::Graph, "devices", 0);
  REQUIRE(document.ok());
  CHECK(item_keys(parse(*document)).size() == static_cast<std::size_t>(1 + succeeded));
  REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
}

TEST_CASE("Control API membership: a revision published during the change stays current") {
  Fixture f;
  f.start();
  wait_until([&] { return f.outputs() >= 5; });
  fe::control::MembershipRequest join = f.request();
  join.add.push_back({"d1", {{"hold", true}}});  // its probe holds the cutover's Start step
  fe::Result<fe::control::MembershipReport> joined = fe::internal_error("not run");
  std::thread change([&] { joined = f.plane->change_membership(kAdmin, join); });
  const bool held = f.gate.wait_entered();
  // Another user publishes the graph meanwhile.
  fe::Result<std::uint64_t> published = fe::internal_error("not run");
  if (held) {
    const fe::Status put = f.plane->put_draft(kAdmin, DocumentKind::Graph, "devices",
                                              devices_document(R"([{"key": "d0"}, {"key": "x"}])"));
    published = put.ok() ? f.plane->publish(kAdmin, DocumentKind::Graph, "devices")
                         : fe::Result<std::uint64_t>(put);
  }
  f.gate.open();
  change.join();
  REQUIRE(held);
  INFO(published.status().to_string());
  REQUIRE(published.ok());
  INFO(joined.status().to_string());
  REQUIRE(joined.ok());

  // The change is published (the deployment runs it), but the user's revision stays current.
  CHECK(joined->revision == *published + 1);
  CHECK(f.info().graph_revision == joined->revision);
  CHECK(f.info().progress.membership_epoch == 2);
  CHECK(f.document().current == *published);
  CHECK(f.current_keys() == std::vector<std::string>{"d0", "x"});
  const auto edited =
      f.plane->get_document(kAdmin, DocumentKind::Graph, "devices", joined->revision);
  REQUIRE(edited.ok());
  CHECK(item_keys(parse(*edited)) == std::vector<std::string>{"d0", "d1"});
  const auto audits = f.audit();
  REQUIRE(audits.size() == 1);
  CHECK(audits[0].detail.find("not made current") != std::string::npos);
  // The next change needs the deployment on the current revision.
  fe::control::MembershipRequest leave = f.request();
  leave.remove = {"d1"};
  const fe::Result<fe::control::MembershipReport> refused =
      f.plane->change_membership(kAdmin, leave);
  CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(refused.status().message().find("current revision " + std::to_string(*published)) !=
        std::string::npos);
  REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
}

TEST_CASE("Control API membership: a draft put before the change does not undo it") {
  Fixture f;
  f.start();
  wait_until([&] { return f.outputs() >= 5; });
  // The draft (put to publish revision 1) predates the change.
  fe::control::MembershipRequest join = f.request();
  join.add.push_back({"d1", {}});
  const fe::Result<fe::control::MembershipReport> joined = f.plane->change_membership(kAdmin, join);
  INFO(joined.status().to_string());
  REQUIRE(joined.ok());
  const fe::Result<std::uint64_t> stale = f.plane->publish(kAdmin, DocumentKind::Graph, "devices");
  CHECK(stale.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(stale.status().message().find("revision " + std::to_string(joined->revision)) !=
        std::string::npos);
  CHECK(f.revisions() == 2);
  CHECK(f.document().current == joined->revision);
  CHECK(f.current_keys() == std::vector<std::string>{"d0", "d1"});
  // A draft put after the change publishes, and so does publishing it again.
  CHECK(f.publish(devices_document(R"([{"key": "d0"}, {"key": "d1"}, {"key": "d2"}])")) == 3);
  const fe::Result<std::uint64_t> again = f.plane->publish(kAdmin, DocumentKind::Graph, "devices");
  CHECK(again.ok());
  REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
}

TEST_CASE("A draft that predates a membership change is still refused after a restart") {
  TempDir dir("fe-membership-draft");
  fe::control::ControlOptions options;
  options.repository_directory = dir.file("repo");
  std::uint64_t changed = 0;
  {
    Fixture f(/*deploy_now=*/true, options);
    f.start();
    wait_until([&] { return f.outputs() >= 5; });
    fe::control::MembershipRequest join = f.request();
    join.add.push_back({"d1", {}});
    const fe::Result<fe::control::MembershipReport> joined =
        f.plane->change_membership(kAdmin, join);
    INFO(joined.status().to_string());
    REQUIRE(joined.ok());
    changed = joined->revision;
    REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
  }
  const Fixture g(/*deploy_now=*/false, options, /*publish_now=*/false);
  const fe::Result<std::uint64_t> stale = g.plane->publish(kAdmin, DocumentKind::Graph, "devices");
  CHECK(stale.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(g.document().current == changed);
  CHECK(g.revisions() == 2);
}

#ifdef FE_TEST_RECORDING

TEST_CASE("A recording spanning a membership change holds both epochs and the switch") {
  TempDir dir("fe-membership-recording");
  Fixture f(/*deploy_now=*/false);
  REQUIRE(f.plane
              ->start_recording(
                  kAdmin, {dir.file("rec"), "metadata", fe_test::unbounded_recording_policy()})
              .ok());
  f.deploy();
  f.start();
  wait_until([&] { return f.outputs() >= 5; });
  fe::control::MembershipRequest join = f.request();
  join.add.push_back({"d1", {}});
  const fe::Result<fe::control::MembershipReport> report = f.plane->change_membership(kAdmin, join);
  INFO(report.status().to_string());
  REQUIRE(report.ok());
  const std::uint64_t before = f.outputs();
  wait_until([&] { return f.outputs() >= before + 5; });
  REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
  REQUIRE(f.plane->stop_recording(kAdmin).ok());

  const auto reader = fe::recording::RecordingReader::open(dir.file("rec"));
  INFO(reader.status().to_string());
  REQUIRE(reader.ok());
  std::set<std::uint64_t> epochs;
  for (const fe::recording::RecordedMembership& membership : (*reader)->info().memberships) {
    CHECK(membership.graph == "devices");
    epochs.insert(membership.membership_epoch);
  }
  CHECK(epochs == std::set<std::uint64_t>{1, 2});
  const auto entries = (*reader)->read_all({});
  REQUIRE(entries.ok());
  bool switched = false;
  std::set<std::uint64_t> packet_epochs;
  for (const fe::recording::RecordingEntry& entry : *entries) {
    switched = switched ||
               (entry.kind == fe::recording::EntryKind::Timeline &&
                entry.timeline.event.kind == fe::EventKind::Cutover &&
                entry.timeline.event.message.find("Membership Epoch 1 -> 2") != std::string::npos);
    if (entry.kind == fe::recording::EntryKind::Packet && entry.packet.packet != nullptr &&
        !entry.packet.control) {
      packet_epochs.insert(entry.packet.packet->header().membership_epoch);
    }
  }
  CHECK(switched);
  CHECK(packet_epochs == std::set<std::uint64_t>{1, 2});
}

#endif

TEST_CASE(
    "Control API membership: a profile over its resource budget is refused, nothing changes") {
  Fixture f(false);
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
  deploy.graph = "devices";
  deploy.revision = f.first;
  deploy.profile = "budgeted";
  const fe::Result<std::uint64_t> id = f.plane->deploy(kAdmin, deploy);
  INFO(id.status().to_string());
  REQUIRE(id.ok());
  f.deployment = *id;
  f.start();
  wait_until([&] { return f.outputs() >= 5; });
  const std::size_t revisions = f.revisions();

  fe::control::MembershipRequest join = f.request();
  join.add.push_back({"d1", {}});
  profile(std::uint64_t{512} << 20U);
  const fe::Result<fe::control::MembershipReport> refused =
      f.plane->change_membership(kAdmin, join);
  INFO(refused.status().to_string());
  CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(refused.status().message().find("does not fit its resource budget") != std::string::npos);
  CHECK(refused.status().message().find("plugin host for 'libacme.so' 1073741824") !=
        std::string::npos);
  CHECK(f.revisions() == revisions);
  const fe::control::DeploymentInfo unchanged = f.info();
  CHECK(unchanged.graph_revision == f.first);
  CHECK(unchanged.progress.membership_epoch == 1);
  CHECK(unchanged.progress.state == fe::RunState::Running);
  CHECK(f.current_keys() == std::vector<std::string>{"d0"});
  const std::uint64_t before = f.outputs();
  wait_until([&] { return f.outputs() >= before + 10; });

  // Within the budget again, the change goes on.
  profile(std::uint64_t{2} << 30U);
  const fe::Result<fe::control::MembershipReport> joined = f.plane->change_membership(kAdmin, join);
  INFO(joined.status().to_string());
  REQUIRE(joined.ok());
  CHECK(joined->membership_epoch == 2);
  CHECK(f.revisions() == revisions + 1);
  REQUIRE(f.plane->stop(kAdmin, f.deployment, fe::StopRequest::immediate()).ok());
}
