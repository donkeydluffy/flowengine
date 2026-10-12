// In-process Control API (flowengine/control/): the permission matrix of every command,
// audit records of every class on disk, diagnostic bundle redaction, the repository,
// deployments, runs, recording and event resynchronization.
#include "flowengine/control/control.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/control/commands.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "control_support.h"
#include "doctest/doctest.h"

namespace {

namespace fs = std::filesystem;
using fe::control::Permission;
using fe::control::Role;
using fe::text::DocumentKind;
using fe::text::JsonValue;
using fe_test::kAdmin;

constexpr std::int64_t kSecond = 1'000'000'000;

// A fresh directory under the system temporary directory, removed afterwards.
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

JsonValue parse(const std::string& json) {
  fe::Result<JsonValue> value = fe::text::parse_json(json);
  REQUIRE(value.ok());
  return std::move(value).value();
}

JsonValue call(fe::control::ControlPlane& plane, const fe::control::Principal& caller,
               const std::string& command, const std::string& args = "{}") {
  fe::Result<JsonValue> result = fe::control::dispatch(plane, caller, command, parse(args));
  INFO(command << ": " << result.status().to_string());
  REQUIRE(result.ok());
  return std::move(result).value();
}

std::uint64_t id_of(const JsonValue& result) {
  const JsonValue* id = result.find("id");
  REQUIRE(id != nullptr);
  return id->as_uint();
}

// Waits until deployment `id` reports `state`.
void wait_state(fe::control::ControlPlane& plane, std::uint64_t id, fe::RunState state) {
  for (int i = 0; i < 5000; ++i) {
    const fe::Result<fe::control::DeploymentInfo> info = plane.deployment(kAdmin, id);
    REQUIRE(info.ok());
    if (info->progress.state == state) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  FAIL("deployment did not reach " << fe::run_state_name(state));
}

std::vector<JsonValue> read_lines(const std::string& path) {
  std::ifstream in(path);
  std::vector<JsonValue> lines;
  for (std::string line; std::getline(in, line);) {
    lines.push_back(parse(line));
  }
  return lines;
}

}  // namespace

TEST_CASE("Roles grant fixed permission sets") {
  const std::map<Role, std::set<Permission>> expected = {
      {Role::ReadOnly, {Permission::Read}},
      {Role::Operate, {Permission::Read, Permission::Operate}},
      {Role::Configure, {Permission::Read, Permission::Operate, Permission::Configure}},
      {Role::Publish,
       {Permission::Read, Permission::Operate, Permission::Configure, Permission::Publish}},
      {Role::Debug, {Permission::Read, Permission::Debug}},
      {Role::Admin,
       {Permission::Read, Permission::Operate, Permission::Configure, Permission::Publish,
        Permission::Debug, Permission::Admin}},
  };
  for (const auto& [role, permissions] : expected) {
    for (std::size_t p = 0; p < fe::control::kPermissionCount; ++p) {
      const auto permission = static_cast<Permission>(p);
      CHECK(fe::control::role_allows(role, permission) == (permissions.count(permission) != 0));
    }
    const fe::Result<Role> parsed = fe::control::parse_role(fe::control::role_name(role));
    REQUIRE(parsed.ok());
    CHECK(*parsed == role);
  }
  CHECK_FALSE(fe::control::parse_role("root").ok());
}

TEST_CASE("Every command is allowed or denied per role, and denials are audited") {
  // The permission each command needs: a change here is a security decision.
  const std::map<std::string, Permission> needs = {
      {"engine.info", Permission::Read},
      {"session", Permission::Read},
      {"snapshot", Permission::Read},
      {"events.list", Permission::Read},
      {"documents.list", Permission::Read},
      {"documents.get", Permission::Read},
      {"documents.put", Permission::Publish},
      {"documents.validate", Permission::Read},
      {"documents.report", Permission::Read},
      {"documents.publish", Permission::Publish},
      {"documents.rollback", Permission::Publish},
      {"documents.diff", Permission::Read},
      {"deployments.create", Permission::Publish},
      {"deployments.delete", Permission::Publish},
      {"deployments.list", Permission::Read},
      {"deployments.get", Permission::Read},
      {"deployments.metrics", Permission::Read},
      {"deployments.start", Permission::Operate},
      {"deployments.pause", Permission::Operate},
      {"deployments.resume", Permission::Operate},
      {"deployments.drain", Permission::Operate},
      {"deployments.stop", Permission::Operate},
      {"deployments.config", Permission::Configure},
      {"deployments.provenance", Permission::Read},
      {"deployments.operation", Permission::Operate},
      {"deployments.watchOperation", Permission::Read},
      {"runs.start", Permission::Operate},
      {"runs.cancel", Permission::Operate},
      {"runs.stopPhase", Permission::Operate},
      {"runs.list", Permission::Read},
      {"runs.get", Permission::Read},
      {"runs.wait", Permission::Read},
      {"recording.start", Permission::Debug},
      {"recording.stop", Permission::Debug},
      {"recording.status", Permission::Read},
      {"diagnostics.export", Permission::Debug},
      {"tokens.list", Permission::Admin},
      {"tokens.create", Permission::Admin},
      {"tokens.revoke", Permission::Admin},
      {"audit.list", Permission::Admin},
  };
  REQUIRE(fe::control::commands().size() == needs.size());

  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-matrix");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.audit_log = dir.file("audit.jsonl");
  auto plane = fe_test::make_control(std::move(options));

  std::size_t denials = 0;
  for (const fe::control::CommandInfo& command : fe::control::commands()) {
    const auto need = needs.find(std::string(command.name));
    REQUIRE_MESSAGE(need != needs.end(), "unexpected command " << command.name);
    CHECK(command.permission == need->second);
    for (std::size_t r = 0; r < fe::control::kRoleCount; ++r) {
      const auto role = static_cast<Role>(r);
      // Garbage arguments: a denied role is refused before they are read.
      const fe::Result<JsonValue> result = fe::control::dispatch(
          *plane, fe_test::as(role), command.name, parse(R"({"bogus": [1, 2]})"));
      const bool denied =
          !result.ok() && result.status().code() == fe::StatusCode::PermissionDenied;
      INFO(command.name << " as " << fe::control::role_name(role) << ": "
                        << result.status().to_string());
      CHECK(denied == !fe::control::role_allows(role, command.permission));
      if (denied) {
        ++denials;
      } else {
        // Allowed: the arguments are read and the unknown member rejected.
        CHECK(result.status().code() == fe::StatusCode::InvalidArgument);
      }
    }
  }
  const fe::Result<std::vector<fe::control::AuditRecord>> records = plane->audit(kAdmin, 0, 10'000);
  REQUIRE(records.ok());
  const auto access = std::count_if(records->begin(), records->end(), [](const auto& record) {
    return record.audit_class == fe::control::AuditClass::Access &&
           record.outcome == fe::StatusCode::PermissionDenied;
  });
  CHECK(static_cast<std::size_t>(access) == denials);
  CHECK(read_lines(dir.file("audit.jsonl")).size() == denials);
  CHECK(fe::control::dispatch(*plane, kAdmin, "no.such", JsonValue()).status().code() ==
        fe::StatusCode::NotFound);
}

TEST_CASE("Every audit event class lands in the audit log") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-audit");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.audit_log = dir.file("audit.jsonl");
  options.token_file = dir.file("tokens");
  auto plane = fe_test::make_control(std::move(options));
  fe::control::ControlPlane& p = *plane;

  // Publish, Rollback.
  fe_test::publish_control_documents(p);
  call(p, kAdmin, "documents.put",
       R"({"kind": "graph", "name": "scan", "document": )" + std::string(fe_test::kControlGraph) +
           "}");
  call(p, kAdmin, "documents.publish", R"({"kind": "graph", "name": "scan"})");
  call(p, kAdmin, "documents.rollback", R"({"kind": "graph", "name": "scan", "revision": 1})");
  // RunStart, RunStop, Config, Operation.
  const std::uint64_t id = id_of(call(p, kAdmin, "deployments.create", R"({"graph": "scan"})"));
  const std::string target = R"({"id": )" + std::to_string(id);
  call(p, kAdmin, "deployments.start", target + "}");
  wait_state(p, id, fe::RunState::Running);
  const std::uint64_t epoch = p.deployment(kAdmin, id)->progress.config_epoch;
  const JsonValue commit =
      call(p, fe_test::as(Role::Configure), "deployments.config",
           target + R"(, "expectedEpoch": )" + std::to_string(epoch) +
               R"(, "set": {"source": {"gain": 2.5}}, "boundary": "NextPacket"})");
  CHECK(commit.find("epoch")->as_uint() == epoch + 1);
  // A stale epoch is refused (and audited).
  CHECK(fe::control::dispatch(p, kAdmin, "deployments.config",
                              parse(target + R"(, "expectedEpoch": )" + std::to_string(epoch) +
                                    R"(, "set": {"source": {"gain": 3.0}}})"))
            .status()
            .code() == fe::StatusCode::EpochConflict);
  const JsonValue op = call(p, fe_test::as(Role::Operate), "deployments.operation",
                            target + R"(, "node": "source", "operation": "reset"})");
  CHECK(op.find("state")->as_string() == "Succeeded");
  // An operation tagged "configure" is refused to an operator, allowed to a configurer.
  const fe::Result<JsonValue> refused =
      fe::control::dispatch(p, fe_test::as(Role::Operate), "deployments.operation",
                            parse(target + R"(, "node": "source", "operation": "calibrate"})"));
  CHECK(refused.status().code() == fe::StatusCode::PermissionDenied);
  call(p, fe_test::as(Role::Configure), "deployments.operation",
       target + R"(, "node": "source", "operation": "calibrate"})");
  call(p, kAdmin, "deployments.stop", target + R"(, "mode": "Immediate"})");
  // Debug (recording, when built in), Export, Permission.
  const fe::Result<JsonValue> recording = fe::control::dispatch(
      p, kAdmin, "recording.start", parse(R"({"directory": ")" + dir.file("rec") + R"("})"));
  if (recording.ok()) {
    call(p, kAdmin, "recording.stop");
  } else {
    CHECK(recording.status().code() == fe::StatusCode::Unimplemented);
  }
  call(p, fe_test::as(Role::Debug), "diagnostics.export");
  call(p, kAdmin, "tokens.create", R"({"name": "alice", "role": "operate"})");
  call(p, kAdmin, "tokens.revoke", R"({"name": "alice"})");
  // Access.
  CHECK_FALSE(fe::control::dispatch(p, fe_test::as(Role::ReadOnly), "deployments.start",
                                    parse(target + "}"))
                  .ok());
  p.audit_authentication_failure("127.0.0.1:5000", "bad token");

  std::set<std::string> classes;
  std::set<std::string> actions;
  std::uint64_t previous = 0;
  for (const JsonValue& line : read_lines(dir.file("audit.jsonl"))) {
    classes.insert(line.find("class")->as_string());
    actions.insert(line.find("action")->as_string());
    CHECK(line.find("sequence")->as_uint() > previous);
    previous = line.find("sequence")->as_uint();
    CHECK_FALSE(line.find("principal")->as_string().empty());
  }
  for (std::size_t c = 0; c < fe::control::kAuditClassCount; ++c) {
    const auto audit_class = static_cast<fe::control::AuditClass>(c);
    INFO(fe::control::audit_class_name(audit_class));
    CHECK(classes.count(std::string(fe::control::audit_class_name(audit_class))) == 1);
  }
  for (const char* action :
       {"documents.publish", "documents.rollback", "deployments.start", "deployments.stop",
        "deployments.config", "deployments.operation", "diagnostics.export", "tokens.create",
        "tokens.revoke", "authenticate"}) {
    CHECK(actions.count(action) == 1);
  }
}

TEST_CASE("The diagnostic bundle carries every section and no secret in plain text") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-diagnostics");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.token_file = dir.file("tokens");
  auto plane = fe_test::make_control(std::move(options));
  fe_test::publish_control_documents(*plane);
  const JsonValue token =
      call(*plane, kAdmin, "tokens.create", R"({"name": "ops", "role": "debug"})");
  const std::string token_value = token.find("token")->as_string();
  REQUIRE(token_value.size() >= 32);
  // The source resolves its secret and logs it at start.
  const std::uint64_t id =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "scan"})"));
  call(*plane, kAdmin, "deployments.start", R"({"id": )" + std::to_string(id) + "}");
  wait_state(*plane, id, fe::RunState::Running);

  const JsonValue bundle = call(*plane, fe_test::as(Role::Debug), "diagnostics.export");
  for (const char* section : {"version", "system", "config", "deployments", "runs", "recording",
                              "logs", "events", "redaction"}) {
    CHECK(bundle.find(section) != nullptr);
  }
  CHECK(bundle.find("system")->find("cpuTopology") != nullptr);
  CHECK(bundle.find("deployments")->items().at(0).find("nodes")->size() == 2);
  const std::string text = fe::text::write_json(bundle);
  CHECK(text.find(fe_test::kDeviceSecret) == std::string::npos);
  CHECK(text.find(token_value) == std::string::npos);
  CHECK(text.find("connecting with credential [REDACTED]") != std::string::npos);
  // The published documents are included.
  CHECK(text.find("c.source") != std::string::npos);
  // The token file holds it (owner-only), the audit and events never do.
  std::ifstream tokens(dir.file("tokens"));
  const std::string token_file((std::istreambuf_iterator<char>(tokens)),
                               std::istreambuf_iterator<char>());
  CHECK(token_file.find(token_value) != std::string::npos);
#ifndef _WIN32
  const fs::perms perms = fs::status(dir.file("tokens")).permissions();
  CHECK((perms & (fs::perms::group_all | fs::perms::others_all)) == fs::perms::none);
#endif
  const JsonValue events = call(*plane, kAdmin, "events.list", R"({"limit": 1000})");
  CHECK(fe::text::write_json(events).find(fe_test::kDeviceSecret) == std::string::npos);
  call(*plane, kAdmin, "deployments.stop",
       R"({"id": )" + std::to_string(id) + R"(, "mode": "Immediate"})");
}

TEST_CASE("The repository keeps drafts and revisions across restarts") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-repo");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.repository_directory = dir.file("repo");
  {
    auto plane = fe_test::make_control(options);
    fe_test::publish_control_documents(*plane);
    // A second revision with another edge policy.
    std::string changed = fe_test::kControlGraph;
    changed.replace(changed.find(R"("to": "sink.in"})"), 17,
                    R"("to": "sink.in", "options": {"policy": "DropOldest", "maxPackets": 4}})");
    REQUIRE(plane->put_draft(kAdmin, DocumentKind::Graph, "scan", changed).ok());
    const JsonValue validation =
        call(*plane, kAdmin, "documents.validate", R"({"kind": "graph", "name": "scan"})");
    CHECK(validation.find("ok")->as_bool());
    CHECK(*plane->publish(kAdmin, DocumentKind::Graph, "scan") == 2);
    const JsonValue diff = call(*plane, kAdmin, "documents.diff",
                                R"({"kind": "graph", "name": "scan", "from": 1, "to": 2})");
    CHECK(diff.size() > 0);
    // Invalid drafts are kept but never published.
    CHECK(plane
              ->put_draft(kAdmin, DocumentKind::Graph, "scan", R"({"schemaVersion": 1,
          "kind": "flowengine.graph", "name": "scan", "nodes": [{"id": "x", "type": "nope"}]})")
              .ok());
    CHECK(plane->publish(kAdmin, DocumentKind::Graph, "scan").status().code() ==
          fe::StatusCode::NotFound);
    CHECK(plane->put_draft(kAdmin, DocumentKind::Graph, "other", fe_test::kControlGraph).code() ==
          fe::StatusCode::InvalidArgument);
    CHECK(plane->put_draft(kAdmin, DocumentKind::RunPlan, "scan", fe_test::kControlGraph).code() ==
          fe::StatusCode::InvalidArgument);
    CHECK(plane->put_draft(kAdmin, DocumentKind::Graph, "../x", "{}").code() ==
          fe::StatusCode::InvalidArgument);
    CHECK(plane->rollback(kAdmin, DocumentKind::Graph, "scan", 1).ok());
  }
  auto plane = fe_test::make_control(options);
  const fe::Result<std::vector<fe::control::DocumentInfo>> documents =
      plane->list_documents(kAdmin);
  REQUIRE(documents.ok());
  REQUIRE(documents->size() == 3);
  const auto scan = std::find_if(documents->begin(), documents->end(),
                                 [](const auto& info) { return info.name == "scan"; });
  REQUIRE(scan != documents->end());
  CHECK(scan->current == 1);
  CHECK(scan->revisions.size() == 2);
  CHECK(scan->revisions[0].publisher == "admin");
  CHECK(scan->has_draft);
  const fe::Result<std::string> current = plane->get_document(kAdmin, DocumentKind::Graph, "scan");
  REQUIRE(current.ok());
  CHECK(current->find("DropOldest") == std::string::npos);
  const fe::Result<std::string> second =
      plane->get_document(kAdmin, DocumentKind::Graph, "scan", 2);
  REQUIRE(second.ok());
  CHECK(second->find("DropOldest") != std::string::npos);
  // The Run Plan was stored with its graph inline: it runs without the graph reference.
  const fe::Result<std::uint64_t> run = plane->start_run(kAdmin, {"batch", 0, {}, {}, {}});
  REQUIRE(run.ok());
  const fe::Result<fe::PlanRunResult> result = plane->wait_run(kAdmin, *run, 30 * kSecond);
  REQUIRE(result.ok());
  CHECK(result->outcome == fe::RunOutcome::Succeeded);
}

TEST_CASE("Deployments run, pause, drain and stop; runs report their outcome") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  fe_test::publish_control_documents(*plane);
  const std::uint64_t id =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "scan"})"));
  const std::string target = R"({"id": )" + std::to_string(id);
  call(*plane, kAdmin, "deployments.start", target + "}");
  wait_state(*plane, id, fe::RunState::Running);
  call(*plane, kAdmin, "deployments.pause", target + "}");
  wait_state(*plane, id, fe::RunState::Paused);
  call(*plane, kAdmin, "deployments.resume", target + "}");
  wait_state(*plane, id, fe::RunState::Running);
  call(*plane, kAdmin, "deployments.drain", target + "}");
  wait_state(*plane, id, fe::RunState::Drained);
  call(*plane, kAdmin, "deployments.stop", target + "}");
  wait_state(*plane, id, fe::RunState::Completed);
  const JsonValue info = call(*plane, kAdmin, "deployments.get", target + "}");
  CHECK(info.find("result")->find("code")->as_string() == "Ok");
  const JsonValue provenance =
      call(*plane, kAdmin, "deployments.provenance", target + R"(, "node": "source"})");
  REQUIRE(provenance.size() == 2);
  // The sensitive parameter shows its reference only.
  CHECK(fe::text::write_json(provenance).find(fe_test::kDeviceSecret) == std::string::npos);
  const JsonValue metrics = call(*plane, kAdmin, "deployments.metrics", target + "}");
  CHECK(metrics.find("nodes")->size() == 2);
  CHECK(call(*plane, kAdmin, "deployments.list").size() == 1);
  call(*plane, kAdmin, "deployments.delete", target + "}");
  CHECK(call(*plane, kAdmin, "deployments.list").size() == 0);
  CHECK(fe::control::dispatch(*plane, kAdmin, "deployments.get", parse(target + "}"))
            .status()
            .code() == fe::StatusCode::NotFound);

  const std::uint64_t run = id_of(call(*plane, kAdmin, "runs.start", R"({"plan": "batch",
      "runConfig": {"schemaVersion": 1, "kind": "flowengine.runconfig",
                    "inputs": {"Main": {"frames": [{"header": {"sequence": 1}}]}}}})"));
  const JsonValue result =
      call(*plane, kAdmin, "runs.wait",
           R"({"id": )" + std::to_string(run) + R"(, "timeoutNs": 30000000000})");
  CHECK(result.find("outcome")->as_string() == "Succeeded");
  const JsonValue listed =
      call(*plane, kAdmin, "runs.get", R"({"id": )" + std::to_string(run) + "}");
  CHECK(listed.find("done")->as_bool());
  CHECK(call(*plane, kAdmin, "runs.list").size() == 1);
  CHECK(fe::control::dispatch(*plane, kAdmin, "runs.stopPhase",
                              parse(R"({"id": )" + std::to_string(run) + "}"))
            .status()
            .code() == fe::StatusCode::FailedPrecondition);
  call(*plane, kAdmin, "runs.cancel", R"({"id": )" + std::to_string(run) + "}");
}

TEST_CASE("A snapshot's event sequence lets a subscriber resume without losing events") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  fe_test::publish_control_documents(*plane);
  const std::uint64_t id =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "scan"})"));
  const JsonValue snapshot = call(*plane, kAdmin, "snapshot");
  const std::uint64_t sequence = snapshot.find("eventSequence")->as_uint();
  CHECK(snapshot.find("deployments")->size() == 1);
  // Events published after the snapshot.
  call(*plane, kAdmin, "deployments.start", R"({"id": )" + std::to_string(id) + "}");
  wait_state(*plane, id, fe::RunState::Running);
  const JsonValue events = call(*plane, kAdmin, "events.list",
                                R"({"after": )" + std::to_string(sequence) +
                                    R"(, "kinds": ["RunStateChanged"], "timeoutNs": 1000000000})");
  const JsonValue* list = events.find("events");
  REQUIRE(list->size() >= 1);
  for (const JsonValue& event : list->items()) {
    CHECK(event.find("sequence")->as_uint() > sequence);
    CHECK(event.find("kind")->as_string() == "RunStateChanged");
  }
  CHECK(events.find("lastSequence")->as_uint() > sequence);
  call(*plane, kAdmin, "deployments.stop",
       R"({"id": )" + std::to_string(id) + R"(, "mode": "Immediate"})");
}

TEST_CASE("Tokens authenticate their principal until revoked and survive restarts") {
  fe::NodeRegistry registry;
  TempDir dir("fe-control-tokens");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.token_file = dir.file("tokens");
  std::string token;
  {
    auto plane = fe_test::make_control(options);
    const fe::Result<std::string> created = plane->create_token(kAdmin, "viewer", Role::ReadOnly);
    REQUIRE(created.ok());
    token = *created;
    CHECK(plane->create_token(kAdmin, "viewer", Role::Admin).status().code() ==
          fe::StatusCode::AlreadyExists);
    CHECK(plane->create_token(fe_test::as(Role::Publish), "x", Role::Admin).status().code() ==
          fe::StatusCode::PermissionDenied);
  }
  auto plane = fe_test::make_control(options);
  const std::optional<fe::control::Principal> principal = plane->authenticate(token);
  REQUIRE(principal.has_value());
  CHECK(principal->name == "viewer");
  CHECK(principal->role == Role::ReadOnly);
  CHECK_FALSE(plane->authenticate(token + "x").has_value());
  CHECK_FALSE(plane->authenticate("").has_value());
  CHECK(plane->redact("Bearer " + token) == "Bearer [REDACTED]");
  REQUIRE(plane->revoke_token(kAdmin, "viewer").ok());
  CHECK_FALSE(plane->authenticate(token).has_value());
  CHECK(plane->revoke_token(kAdmin, "viewer").code() == fe::StatusCode::NotFound);
}

TEST_CASE("Recording control starts and stops a recording of new instances") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-recording");
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  fe_test::publish_control_documents(*plane);
  fe::control::RecordingRequest request{dir.file("rec"), "metadata"};
  const fe::Status started = plane->start_recording(kAdmin, request);
  if (started.code() == fe::StatusCode::Unimplemented) {
    return;  // Built without fe_recording.
  }
  REQUIRE(started.ok());
  CHECK(plane->start_recording(kAdmin, request).code() == fe::StatusCode::FailedPrecondition);
  CHECK(plane->recording(kAdmin)->active);
  const fe::Result<std::uint64_t> run = plane->start_run(kAdmin, {"batch", 0, {}, {}, {}});
  REQUIRE(run.ok());
  REQUIRE(plane->wait_run(kAdmin, *run, 30 * kSecond).ok());
  const fe::Result<fe::control::RecordingInfo> stopped = plane->stop_recording(kAdmin);
  REQUIRE(stopped.ok());
  CHECK(stopped->stop_reason.ok());
  CHECK(stopped->bytes_written > 0);
  CHECK_FALSE(plane->recording(kAdmin)->active);
  CHECK(plane->stop_recording(kAdmin).status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(fe::control::dispatch(*plane, kAdmin, "recording.start",
                              parse(R"({"directory": "x", "level": "everything"})"))
            .status()
            .code() == fe::StatusCode::InvalidArgument);
}

TEST_CASE("session reports the caller's role; engine.info lists node types and CPUs") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  const JsonValue viewer = call(*plane, fe_test::as(Role::ReadOnly), "session", "{}");
  CHECK(viewer.find("role")->as_string() == "read-only");
  REQUIRE(viewer.find("permissions")->size() == 1);
  CHECK(viewer.find("permissions")->items()[0].as_string() == "read");
  const JsonValue admin = call(*plane, kAdmin, "session", "{}");
  CHECK(admin.find("name")->as_string() == kAdmin.name);
  CHECK(admin.find("permissions")->size() == fe::control::kPermissionCount);

  const JsonValue info = call(*plane, fe_test::as(Role::ReadOnly), "engine.info", "{}");
  const JsonValue& types = *info.find("nodeTypes");
  REQUIRE(types.size() == 2);
  CHECK(types.items()[0].find("type")->as_string() == "c.sink");
  CHECK(types.items()[0].find("inputs")->items()[0].find("id")->as_string() == "in");
  CHECK(types.items()[1].find("outputs")->items()[0].find("id")->as_string() == "out");
  const JsonValue& cpus = *info.find("topology")->find("cpus");
  CHECK(cpus.size() >= 1);
  CHECK(cpus.items()[0].find("coreClass")->is_string());
}

#ifdef FE_TEST_CLI_SCRIPT
TEST_CASE("The CLI control script calls every command") {
  std::ifstream in(FE_TEST_CLI_SCRIPT);
  const std::string script((std::istreambuf_iterator<char>(in)), std::istreambuf_iterator<char>());
  const JsonValue steps = parse(script);
  std::set<std::string> called;
  for (const JsonValue& step : steps.items()) {
    called.insert(step.find("command")->as_string());
  }
  for (const fe::control::CommandInfo& command : fe::control::commands()) {
    CHECK_MESSAGE(called.count(std::string(command.name)) == 1, command.name);
  }
}
#endif

TEST_CASE("Recordings stay under the recording root") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-recording-root");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.recording_root = dir.file("recordings");
  auto plane = fe_test::make_control(std::move(options));
  for (const char* path : {"../escape", "/tmp/escape", "a/b", ".hidden", ""}) {
    const fe::Status status = plane->start_recording(kAdmin, {path, "metadata"});
    INFO(path << ": " << status.to_string());
    CHECK((status.code() == fe::StatusCode::InvalidArgument ||
           status.code() == fe::StatusCode::Unimplemented));
  }
  const fe::Status started = plane->start_recording(kAdmin, {"session-1", "metadata"});
  if (started.code() == fe::StatusCode::Unimplemented) {
    return;
  }
  REQUIRE(started.ok());
  CHECK(fs::exists(dir.file("recordings/session-1")));
  REQUIRE(plane->stop_recording(kAdmin).ok());
}

TEST_CASE("An audit log cut short by a crash keeps its sequence and stays parseable") {
  fe::NodeRegistry registry;
  TempDir dir("fe-control-audit-torn");
  {
    std::ofstream out(dir.file("audit.jsonl"));
    out << R"({"sequence":5,"class":"Access"})" << "\n" << R"({"sequence":6,"cla)";
  }
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.audit_log = dir.file("audit.jsonl");
  auto plane = fe_test::make_control(std::move(options));
  CHECK_FALSE(plane->authorize(fe_test::as(Role::ReadOnly), Permission::Admin, "test").ok());
  std::ifstream in(dir.file("audit.jsonl"));
  std::vector<std::string> lines;
  for (std::string line; std::getline(in, line);) {
    lines.push_back(line);
  }
  REQUIRE(lines.size() == 3);
  const JsonValue last = parse(lines.back());
  CHECK(last.find("sequence")->as_uint() == 6);
}

TEST_CASE("Document names that differ only in case are refused") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  REQUIRE(plane->put_draft(kAdmin, DocumentKind::Graph, "scan", fe_test::kControlGraph).ok());
  std::string upper = fe_test::kControlGraph;
  upper.replace(upper.find("\"scan\""), 6, "\"Scan\"");
  CHECK(plane->put_draft(kAdmin, DocumentKind::Graph, "Scan", upper).code() ==
        fe::StatusCode::AlreadyExists);
}
