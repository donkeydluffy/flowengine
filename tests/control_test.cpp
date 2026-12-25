// In-process Control API (flowengine/control/): the permission matrix of every command,
// audit records of every class on disk, diagnostic bundle redaction, the repository,
// deployments, runs, recording and event resynchronization.
#include "flowengine/control/control.h"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <sstream>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/control/commands.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "artifact_read_support.h"
#include "control/json_forms.h"
#include "control/test_access.h"
#include "control_support.h"
#include "doctest/doctest.h"
#include "test_support.h"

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

// The control plane no longer holds recording `name` as the active one (debug.repro, which
// refuses the active recording, gets past that check).
bool released(fe::control::ControlPlane& plane, const std::string& name) {
  const fe::Result<JsonValue> result = fe::control::dispatch(
      plane, kAdmin, "debug.repro",
      parse(R"({"recording": ")" + name + R"(", "packetId": 1, "directory": "probe"})"));
  return result.status().message().find("is active") == std::string::npos;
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

// Waits until deployment `id` has delivered at least `min_packets` to its sinks.
void wait_packets(fe::control::ControlPlane& plane, std::uint64_t id, std::uint64_t min_packets) {
  for (int i = 0; i < 5000; ++i) {
    const fe::Result<fe::control::DeploymentInfo> info = plane.deployment(kAdmin, id);
    REQUIRE(info.ok());
    if (info->progress.sink_packets >= min_packets) {
      return;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  FAIL("deployment did not deliver " << min_packets << " packets in time");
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
      // The debug role holds Record, split from Debug: it authorizes what it did before.
      {Role::Debug, {Permission::Read, Permission::Debug, Permission::Record}},
      {Role::Admin,
       {Permission::Read, Permission::Operate, Permission::Configure, Permission::Publish,
        Permission::Debug, Permission::Admin, Permission::Record}},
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
  for (std::size_t p = 0; p < fe::control::kPermissionCount; ++p) {
    const auto permission = static_cast<Permission>(p);
    const fe::Result<Permission> parsed =
        fe::control::parse_permission(fe::control::permission_name(permission));
    REQUIRE(parsed.ok());
    CHECK(*parsed == permission);
  }
  CHECK(fe::control::permission_name(Permission::Record) == "record");
  CHECK_FALSE(fe::control::parse_permission("recording").ok());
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
      {"deployments.cutover", Permission::Publish},
      {"deployments.membership", Permission::Publish},
      {"domains.update", Permission::Configure},
      {"runs.start", Permission::Operate},
      {"runs.cancel", Permission::Operate},
      {"runs.stopPhase", Permission::Operate},
      {"runs.rerun", Permission::Operate},
      {"runs.list", Permission::Read},
      {"runs.get", Permission::Read},
      {"runs.metrics", Permission::Read},
      {"runs.wait", Permission::Read},
      {"artifacts.list", Permission::Read},
      {"artifacts.get", Permission::Read},
      {"artifacts.pin", Permission::Operate},
      {"artifacts.unpin", Permission::Operate},
      {"artifacts.delete", Permission::Operate},
      {"artifacts.download", Permission::Debug},
      {"artifacts.export", Permission::Debug},
      {"recording.start", Permission::Record},
      {"recording.stop", Permission::Record},
      {"recording.status", Permission::Read},
      {"recording.validate", Permission::Read},
      {"recordings.list", Permission::Read},
      {"recording.timeline", Permission::Read},
      {"replay.compare", Permission::Record},
      {"shadow.start", Permission::Debug},
      {"shadow.stop", Permission::Debug},
      {"shadow.status", Permission::Read},
      {"diagnostics.export", Permission::Debug},
      {"debug.open", Permission::Debug},
      {"debug.close", Permission::Debug},
      {"debug.status", Permission::Read},
      {"debug.break", Permission::Debug},
      {"debug.unbreak", Permission::Debug},
      {"debug.resume", Permission::Debug},
      {"debug.step", Permission::Debug},
      {"debug.inspect", Permission::Debug},
      {"debug.wait", Permission::Debug},
      {"debug.inject", Permission::Debug},
      {"debug.replace", Permission::Debug},
      {"debug.drop", Permission::Debug},
      {"debug.duplicate", Permission::Debug},
      {"debug.repro", Permission::Record},
      {"tokens.list", Permission::Admin},
      {"tokens.create", Permission::Admin},
      {"tokens.revoke", Permission::Admin},
      {"audit.list", Permission::Admin},
  };
  REQUIRE(fe::control::commands().size() == needs.size());
  // Before Record was split from Debug (E14) these needed Debug: every role must authorize
  // every command exactly as it did then (old token files and roles keep working).
  const std::set<std::string> was_debug = {"recording.start", "recording.stop", "replay.compare",
                                           "debug.repro"};
  const std::map<Role, std::set<Permission>> before = {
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
  for (const auto& need : needs) {
    const Permission old = was_debug.count(need.first) != 0 ? Permission::Debug : need.second;
    for (const auto& role : before) {
      INFO(need.first << " as " << fe::control::role_name(role.first));
      CHECK(fe::control::role_allows(role.first, need.second) == (role.second.count(old) != 0));
    }
  }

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
  // Built as JSON, not spliced into text: a Windows path has backslashes.
  JsonValue directory = JsonValue::object();
  directory.set("directory", JsonValue::string(dir.file("rec")));
  directory.set("policy", fe_test::unbounded_recording_policy());
  const fe::Result<JsonValue> recording =
      fe::control::dispatch(p, kAdmin, "recording.start", directory);
  if (recording.ok()) {
    call(p, kAdmin, "recording.stop");
  } else {
    CHECK(recording.status().code() == fe::StatusCode::Unimplemented);
  }
  call(p, fe_test::as(Role::Debug), "diagnostics.export");
  // Artifact (audited when refused too).
  CHECK(
      fe::control::dispatch(p, fe_test::as(Role::Operate), "artifacts.pin", parse(R"({"id": 999})"))
          .status()
          .code() == fe::StatusCode::NotFound);
  call(p, kAdmin, "tokens.create", R"({"name": "alice", "role": "operate"})");
  call(p, kAdmin, "tokens.revoke", R"({"name": "alice"})");
  // Access.
  CHECK_FALSE(fe::control::dispatch(p, fe_test::as(Role::ReadOnly), "deployments.start",
                                    parse(target + "}"))
                  .ok());
  p.audit_authentication_failure("127.0.0.1:5000", "bad token");
  // Proxy (fe_service's engine manager).
  p.audit_proxy(kAdmin, "deployments.start", "b", fe::Status());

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

TEST_CASE("audit.list pages through records from before a restart and past the history") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-audit-restart");
  const auto options = [&] {
    fe::control::ControlOptions out = fe_test::control_options(registry);
    out.audit_log = dir.file("audit.jsonl");
    out.audit_history = 2;  // most records live in the file only
    return out;
  };
  const auto as_text = [](const std::vector<fe::control::AuditRecord>& records) {
    std::vector<std::string> out;
    for (const fe::control::AuditRecord& record : records) {
      out.push_back(fe::text::write_json(fe::control::audit_record_to_json(record)));
    }
    return out;
  };
  // A gateway identity whose grants decide (its record's role reads "grants").
  fe::control::Principal gateway_caller("carol", Role::ReadOnly);
  gateway_caller.grants = {fe::control::Grant{{Permission::Read}, {}}};
  gateway_caller.groups = {"ops"};
  gateway_caller.gateway = "10.0.0.2:443";
  std::vector<std::string> before;
  {
    auto plane = fe_test::make_control(options());
    plane->audit_authentication_failure("127.0.0.1:5000", "bad token");
    plane->audit_proxy(kAdmin, "deployments.start", "b",
                       fe::Status(fe::StatusCode::Unavailable, "peer down"));
    plane->audit_proxy(gateway_caller, "deployments.stop", "c", fe::Status());
    call(*plane, kAdmin, "tokens.create", R"({"name": "alice", "role": "operate"})");
    // In this lifetime too, records past the history are read back from the file.
    const auto records = plane->audit(kAdmin, 0, 100);
    REQUIRE(records.ok());
    REQUIRE(records->size() == 4);
    before = as_text(*records);
  }
  auto plane = fe_test::make_control(options());
  plane->audit_authentication_failure("127.0.0.1:5001", "bad token");
  plane->audit_proxy(kAdmin, "deployments.start", "b", fe::Status());
  plane->audit_proxy(kAdmin, "deployments.stop", "b", fe::Status());

  const auto all = plane->audit(kAdmin, 0, 100);
  REQUIRE(all.ok());
  REQUIRE(all->size() == 7);
  for (std::size_t i = 0; i < all->size(); ++i) {
    CHECK((*all)[i].sequence == i + 1);  // continuous across the restart
  }
  // Read back from the file exactly as they were written (every field).
  const std::vector<std::string> after_restart = as_text(*all);
  CHECK(std::vector<std::string>(after_restart.begin(), after_restart.begin() + 4) == before);
  CHECK((*all)[1].outcome == fe::StatusCode::Unavailable);
  CHECK((*all)[2].groups == std::vector<std::string>{"ops"});

  // Pages of 2 by cursor visit every record once, file and memory alike.
  std::vector<std::uint64_t> paged;
  std::uint64_t after = 0;
  for (int page = 0; page < 10; ++page) {
    const JsonValue records = call(*plane, kAdmin, "audit.list",
                                   R"({"limit": 2, "after": )" + std::to_string(after) + "}");
    if (records.size() == 0) {
      break;
    }
    CHECK(records.size() <= 2);
    for (const JsonValue& record : records.items()) {
      after = record.find("sequence")->as_uint();
      paged.push_back(after);
    }
  }
  CHECK(paged == std::vector<std::uint64_t>{1, 2, 3, 4, 5, 6, 7});
  // Only the newest records once past the file part.
  const auto tail = plane->audit(kAdmin, 5, 100);
  REQUIRE(tail.ok());
  CHECK(tail->size() == 2);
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

TEST_CASE("Warmup reports reach deployments.metrics and events.list") {
  fe::NodeRegistry registry;
  fe_test::NodeHooks warm;
  warm.warmup = [](fe::LifecycleContext& ctx) {
    CHECK(ctx.report_warmup_estimate(500'000'000).ok());
    CHECK(ctx.report_warmup_progress(3, 4).ok());
    return fe::Status();
  };
  fe_test::add_type(registry, fe_test::describe("c.source", {}, {"out"}), warm);
  fe_test::add_type(registry, fe_test::describe("c.sink", {"in"}, {}), fe_test::NodeHooks{});
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  fe_test::publish_control_documents(*plane);
  const std::uint64_t id =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "scan"})"));

  const JsonValue metrics =
      call(*plane, kAdmin, "deployments.metrics", R"({"id": )" + std::to_string(id) + "}");
  const JsonValue* source = nullptr;
  for (const JsonValue& node : metrics.find("nodes")->items()) {
    if (node.find("id")->as_string() == "source") {
      source = &node;
    }
  }
  REQUIRE(source != nullptr);
  const JsonValue& warmup = *source->find("warmup");
  CHECK(warmup.find("state")->as_string() == "Done");
  CHECK(warmup.find("estimatedNs")->as_int() == 500'000'000);
  CHECK(warmup.find("done")->as_int() == 4);  // Done completes the progress
  CHECK(warmup.find("total")->as_int() == 4);
  CHECK(warmup.find("fraction")->as_double() == doctest::Approx(1.0));

  const JsonValue events =
      call(*plane, kAdmin, "events.list", R"({"kinds": ["WarmupProgress"], "limit": 100})");
  REQUIRE(events.find("events")->size() >= 2);
  const JsonValue& first = events.find("events")->items().front();
  CHECK(first.find("kind")->as_string() == "WarmupProgress");
  CHECK(first.find("node")->as_string() == "source");
  CHECK(first.find("graph")->as_string() == "scan");
  CHECK(first.find("warmup")->find("state")->as_string() == "Running");
  CHECK(first.find("warmup")->find("estimatedNs")->as_int() == 500'000'000);
  const JsonValue& last = events.find("events")->items().back();
  CHECK(last.find("warmup")->find("state")->as_string() == "Done");
}

TEST_CASE("Repository write errors name the file under the repository, not the data directory") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-repo-errors");
  const std::string data = dir.file("data");
  const fs::path repository = fs::path(data) / "repository";
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.repository_directory = repository.string();
  auto plane = fe_test::make_control(std::move(options));
  fe_test::publish_control_documents(*plane);
  // Directories where the repository writes its files.
  fs::create_directories(repository / "graph" / "scan" / "draft.json.tmp");
  fs::create_directories(repository / "graph" / "counting" / "r2.json.tmp");
  REQUIRE(plane->put_draft(kAdmin, DocumentKind::Graph, "counting", fe_test::kCountingGraph).ok());
  for (const fe::Status& status :
       {plane->put_draft(kAdmin, DocumentKind::Graph, "scan", fe_test::kControlGraph),
        plane->publish(kAdmin, DocumentKind::Graph, "counting").status()}) {
    INFO(status.to_string());
    CHECK(status.code() == fe::StatusCode::Unavailable);
    CHECK(status.message().find(".json.tmp") != std::string::npos);
    CHECK(status.message().find(data) == std::string::npos);
  }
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

TEST_CASE("Subgraphs are versioned in the repository; published graphs inline the ones they use") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  const std::string subgraph = R"({"schemaVersion": 1, "kind": "flowengine.subgraph",
    "name": "camsrc",
    "nodes": [{"id": "src", "type": "c.source"}, {"id": "sink", "type": "c.sink"}],
    "edges": [{"from": "src.out", "to": "sink.in"}],
    "params": [{"name": "gain", "targets": ["src.gain"], "default": 2}],
    "operations": [{"name": "reset", "node": "src", "operation": "reset"}]})";
  // The repository numbers versions: a draft that sets one is refused.
  std::string versioned = subgraph;
  versioned.replace(versioned.find(R"("name": "camsrc",)"), 17,
                    R"("name": "camsrc", "version": 1,)");
  REQUIRE(plane->put_draft(kAdmin, DocumentKind::Subgraph, "camsrc", versioned).ok());
  CHECK(plane->publish(kAdmin, DocumentKind::Subgraph, "camsrc").status().code() ==
        fe::StatusCode::InvalidArgument);
  REQUIRE(plane->put_draft(kAdmin, DocumentKind::Subgraph, "camsrc", subgraph).ok());
  CHECK(*plane->publish(kAdmin, DocumentKind::Subgraph, "camsrc") == 1);
  CHECK(call(*plane, kAdmin, "documents.validate", R"({"kind": "subgraph", "name": "camsrc"})")
            .find("ok")
            ->as_bool());

  const auto rig = [](const std::string& items, std::uint64_t version) {
    return R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "rig", "nodes": [],
      "instances": [{"id": "cams", "subgraph": "camsrc", "version": )" +
           std::to_string(version) + R"(, "items": [)" + items + "]}]}";
  };
  REQUIRE(plane->put_draft(kAdmin, DocumentKind::Graph, "rig", rig(R"({"key": "dev0"})", 1)).ok());
  CHECK(*plane->publish(kAdmin, DocumentKind::Graph, "rig") == 1);
  const fe::Result<std::string> stored = plane->get_document(kAdmin, DocumentKind::Graph, "rig");
  REQUIRE(stored.ok());
  CHECK(stored->find(R"("subgraphs")") != std::string::npos);  // pinned: inlined
  CHECK(stored->find(R"("instances")") != std::string::npos);
  REQUIRE(plane
              ->put_draft(kAdmin, DocumentKind::Graph, "rig",
                          rig(R"({"key": "dev0"}, {"key": "dev1", "params": {"gain": 3}})", 1))
              .ok());
  CHECK(*plane->publish(kAdmin, DocumentKind::Graph, "rig") == 2);
  // The diff of the expansion results: the added device is one instance entry.
  const JsonValue diff = call(*plane, kAdmin, "documents.diff",
                              R"({"kind": "graph", "name": "rig", "from": 1, "to": 2})");
  INFO(fe::text::write_json(diff));
  REQUIRE(diff.find("entries")->size() == 1);
  const JsonValue& entry = diff.find("entries")->items()[0];
  CHECK(entry.find("category")->as_string() == "instance");
  CHECK(entry.find("path")->as_string() == "instances[cams[dev1]]");
  // The compile report shows where each flat node came from.
  const JsonValue report = call(*plane, kAdmin, "documents.report",
                                R"({"kind": "graph", "name": "rig", "revision": 2})");
  const JsonValue& instances = *report.find("graphs")->items()[0].find("instances");
  REQUIRE(instances.size() == 2);
  CHECK(instances.items()[1].find("operations")->find("reset")->as_string() ==
        "cams__dev1__src.reset");
  // A version that would select the subgraph's draft is not a version.
  REQUIRE(plane
              ->put_draft(kAdmin, DocumentKind::Graph, "rig",
                          rig(R"({"key": "dev0"})", fe::control::kDraft))
              .ok());
  CHECK(plane->publish(kAdmin, DocumentKind::Graph, "rig").status().code() ==
        fe::StatusCode::NotFound);
  // An unknown version fails with the instance's path.
  REQUIRE(plane->put_draft(kAdmin, DocumentKind::Graph, "rig", rig(R"({"key": "dev0"})", 9)).ok());
  const fe::Result<std::uint64_t> unknown = plane->publish(kAdmin, DocumentKind::Graph, "rig");
  CHECK(unknown.status().code() == fe::StatusCode::NotFound);
  CHECK(unknown.status().message().rfind("$.instances[0].subgraph", 0) == 0);

  // A new subgraph version does not change published graphs: revision 1 deploys the version
  // it was published with, flat, at Membership Epoch 1.
  std::string changed = subgraph;
  changed.replace(changed.find(R"("default": 2)"), 12, R"("default": 5)");
  REQUIRE(plane->put_draft(kAdmin, DocumentKind::Subgraph, "camsrc", changed).ok());
  CHECK(*plane->publish(kAdmin, DocumentKind::Subgraph, "camsrc") == 2);
  const std::uint64_t id =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "rig", "revision": 2})"));
  const std::string target = R"({"id": )" + std::to_string(id);
  const JsonValue info = call(*plane, kAdmin, "deployments.get", target + "}");
  CHECK(info.find("progress")->find("membershipEpoch")->as_uint() == 1);
  const JsonValue provenance =
      call(*plane, kAdmin, "deployments.provenance", target + R"(, "node": "cams__dev1__src"})");
  // The item's value, in the Graph layer of the flat node.
  const JsonValue& gain = provenance.items()[0];
  CHECK(gain.find("param")->as_string() == "gain");
  CHECK(gain.find("graphValue")->as_double() == 3.0);
  call(*plane, kAdmin, "deployments.delete", target + "}");
  const auto listed = plane->list_documents(kAdmin);
  REQUIRE(listed.ok());
  CHECK(std::any_of(listed->begin(), listed->end(), [](const fe::control::DocumentInfo& d) {
    return d.kind == DocumentKind::Subgraph && d.name == "camsrc" && d.current == 2;
  }));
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
  CHECK(metrics.find("nodes")->items()[0].find("threads")->size() == 0);
  CHECK(metrics.find("nodes")->items()[0].find("threadsStarted")->as_int() == 0);
  // A node that reports no warmup is Unknown (FR-NODE-014).
  const JsonValue& unreported = *metrics.find("nodes")->items()[0].find("warmup");
  CHECK(unreported.find("state")->as_string() == "Unknown");
  CHECK(unreported.find("fraction")->is_null());
  // A node without deadlines has zero Deadline Hint counters (FR-QOS-003).
  const JsonValue& deadline = *metrics.find("nodes")->items()[0].find("deadline");
  CHECK(deadline.find("activations")->as_int() == 0);
  CHECK(deadline.find("misses")->as_int() == 0);
  CHECK(deadline.find("drops")->as_int() == 0);
  CHECK(deadline.find("degraded")->as_int() == 0);
  CHECK(deadline.find("totalLatenessNs")->as_int() == 0);
  CHECK(deadline.find("maxLatenessNs")->as_int() == 0);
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

TEST_CASE("A profile over its resource budget is refused for deployments and runs") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  // A plugin host as ProcessPluginLoader registers it, with its limits.
  fe::NodeOrigin origin{fe::NodeHosting::ProcessHost, "/opt/acme/libacme.so", false};
  origin.max_memory_bytes = std::uint64_t{1} << 30U;
  REQUIRE(registry
              .register_node(
                  fe_test::describe("c.hosted", {"in"}, {"out"}),
                  [] { return std::unique_ptr<fe::Node>(); }, origin)
              .ok());
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  fe_test::publish_control_documents(*plane);
  const auto profile = [&](const char* name, std::uint64_t memory) {
    const std::string json = R"({"schemaVersion": 1, "kind": "flowengine.deployment", "name": ")" +
                             std::string(name) + R"(", "resourceBudget": {"memoryBytes": )" +
                             std::to_string(memory) + "}}";
    REQUIRE(plane->put_draft(kAdmin, DocumentKind::Deployment, name, json).ok());
    REQUIRE(plane->publish(kAdmin, DocumentKind::Deployment, name).ok());
  };
  profile("small", std::uint64_t{512} << 20U);
  profile("large", std::uint64_t{2} << 30U);

  fe::control::DeployRequest request;
  request.graph = "scan";
  request.profile = "small";
  const fe::Result<std::uint64_t> refused = plane->deploy(kAdmin, request);
  INFO(refused.status().to_string());
  CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(refused.status().message().find("does not fit its resource budget") != std::string::npos);
  CHECK(refused.status().message().find("plugin host for 'libacme.so' 1073741824") !=
        std::string::npos);
  fe::control::PlanRunRequest run;
  run.plan = "batch";
  run.profile = "small";
  CHECK(plane->start_run(kAdmin, run).status().code() == fe::StatusCode::FailedPrecondition);
  // The compile report shows the same diagnostic.
  const fe::Result<fe::text::CompileReport> report =
      plane->compile_report(kAdmin, DocumentKind::Graph, "scan", 0, "small");
  REQUIRE(report.ok());
  CHECK(std::any_of(report->validation.diagnostics.begin(), report->validation.diagnostics.end(),
                    [](const fe::text::Diagnostic& d) {
                      return d.code == "budget.resource-exceeded" && d.document == "deployment";
                    }));

  // Within the budget, and without a profile, deployments go on as before.
  request.profile = "large";
  const fe::Result<std::uint64_t> deployed = plane->deploy(kAdmin, request);
  INFO(deployed.status().to_string());
  CHECK(deployed.ok());
  request.profile.clear();
  CHECK(plane->deploy(kAdmin, request).ok());
}

TEST_CASE("Control API reports name plugin libraries by file name, not by path") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  // A plugin and a plugin host as PluginLoader and ProcessPluginLoader register them.
  fe::NodeOrigin plugin{fe::NodeHosting::Plugin, "/opt/acme/libplug.so", false};
  fe::NodeOrigin hosted{fe::NodeHosting::ProcessHost, "/opt/acme/libacme.so", false};
  hosted.max_memory_bytes = std::uint64_t{1} << 30U;
  for (const auto& [type, origin] :
       {std::pair{"c.plugged", plugin}, std::pair{"c.hosted", hosted}}) {
    REQUIRE(registry
                .register_node(
                    fe_test::describe(type, {"in"}, {"out"}),
                    [] { return std::unique_ptr<fe::Node>(); }, origin)
                .ok());
  }
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  REQUIRE(plane
              ->put_draft(kAdmin, DocumentKind::Graph, "boundaries", R"({
    "schemaVersion": 1, "kind": "flowengine.graph", "name": "boundaries",
    "nodes": [ {"id": "source", "type": "c.source"}, {"id": "plugged", "type": "c.plugged"},
               {"id": "hosted", "type": "c.hosted"}, {"id": "sink", "type": "c.sink"} ],
    "edges": [ {"from": "source.out", "to": "plugged.in"}, {"from": "plugged.out", "to": "hosted.in"},
               {"from": "hosted.out", "to": "sink.in"} ]
  })")
              .ok());
  const JsonValue report =
      call(*plane, kAdmin, "documents.report", R"({"kind": "graph", "name": "boundaries"})");
  INFO(fe::text::write_json(report));
  const JsonValue& boundaries = *report.find("graphs")->items().at(0).find("boundaries");
  REQUIRE(boundaries.size() == 2);
  CHECK(boundaries.items()[0].find("location")->as_string() == "libplug.so");
  CHECK(boundaries.items()[1].find("location")->as_string() == "libacme.so");
  CHECK(fe::text::write_json(report).find("/opt/acme") == std::string::npos);

  // The budget diagnostics of documents.validate name the plugin host the same way.
  const std::string budget = R"({"schemaVersion": 1, "kind": "flowengine.deployment",
    "name": "small", "resourceBudget": {"memoryBytes": 1024}})";
  REQUIRE(plane->put_draft(kAdmin, DocumentKind::Deployment, "small", budget).ok());
  REQUIRE(plane->publish(kAdmin, DocumentKind::Deployment, "small").ok());
  const JsonValue validated =
      call(*plane, kAdmin, "documents.validate",
           R"({"kind": "graph", "name": "boundaries", "profile": "small"})");
  const std::string text = fe::text::write_json(validated);
  INFO(text);
  CHECK(text.find("plugin host for 'libacme.so'") != std::string::npos);
  CHECK(text.find("/opt/acme") == std::string::npos);
}

TEST_CASE("documents.report and documents.validate use the registry's schema ranges") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  fe::NodeDescriptor producer = fe_test::describe("c.schema_out", {}, {"out"});
  producer.outputs[0].schema_id = 7;
  producer.outputs[0].schema_version = 2;
  fe::NodeDescriptor consumer = fe_test::describe("c.schema_in", {"in"}, {});
  consumer.inputs[0].schema_id = 7;
  consumer.inputs[0].schema_version = 3;
  fe_test::add_type(registry, producer, {});
  fe_test::add_type(registry, consumer, {});
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  REQUIRE(plane
              ->put_draft(kAdmin, DocumentKind::Graph, "versions", R"({
    "schemaVersion": 1, "kind": "flowengine.graph", "name": "versions",
    "nodes": [ {"id": "a", "type": "c.schema_out"}, {"id": "b", "type": "c.schema_in"} ],
    "edges": [ {"from": "a.out", "to": "b.in"} ]
  })")
              .ok());

  // Unregistered: the versions must be equal.
  const JsonValue before =
      call(*plane, kAdmin, "documents.validate", R"({"kind": "graph", "name": "versions"})");
  CHECK_FALSE(before.find("ok")->as_bool());

  REQUIRE(registry.schemas().register_schema({7, "frame", 3, 1}).ok());
  const JsonValue report =
      call(*plane, kAdmin, "documents.report", R"({"kind": "graph", "name": "versions"})");
  INFO(fe::text::write_json(report));
  const JsonValue& matches = *report.find("graphs")->items().at(0).find("schemaMatches");
  REQUIRE(matches.size() == 1);
  CHECK(matches.items()[0].find("rule")->as_string() == "range");
  CHECK(matches.items()[0].find("name")->as_string() == "frame");
  CHECK(matches.items()[0].find("edge")->as_string() == "a.out->b.in");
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
  fe::control::RecordingRequest request{dir.file("rec"), "metadata",
                                        fe_test::unbounded_recording_policy()};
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
  fe::NodeDescriptor noisy = fe_test::describe("d.noisy", {"in"}, {"out"});
  noisy.determinism = fe::Determinism::Numeric;
  noisy.tolerance = {1e-3, 1e-6};
  noisy.deadline = {5'000'000, fe::DeadlineMissPolicy::Degrade};
  fe_test::add_type(registry, noisy, fe_test::NodeHooks{});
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
  REQUIRE(types.size() == 3);
  CHECK(types.items()[0].find("type")->as_string() == "c.sink");
  CHECK(types.items()[0].find("inputs")->items()[0].find("id")->as_string() == "in");
  CHECK(types.items()[1].find("outputs")->items()[0].find("id")->as_string() == "out");
  // Thread model and what CPU placement covers (FR-CPU-008).
  CHECK(types.items()[0].find("threadModel")->as_string() == "EngineManaged");
  CHECK(types.items()[0].find("placementGuarantee")->as_string() == "AllThreads");
  // Declared determinism and tolerance (NFR-DET-002).
  CHECK(types.items()[0].find("determinism")->as_string() == "Deterministic");
  CHECK(types.items()[0].find("tolerance")->find("abs")->as_double() == 0.0);
  CHECK(types.items()[2].find("type")->as_string() == "d.noisy");
  CHECK(types.items()[2].find("determinism")->as_string() == "Numeric");
  CHECK(types.items()[2].find("tolerance")->find("abs")->as_double() == 1e-3);
  CHECK(types.items()[2].find("tolerance")->find("rel")->as_double() == 1e-6);
  // The type's default Deadline Hint (FR-QOS-003).
  CHECK(types.items()[0].find("deadline")->find("budgetNs")->as_int() == 0);
  CHECK(types.items()[0].find("deadline")->find("onMiss")->as_string() == "Continue");
  CHECK(types.items()[2].find("deadline")->find("budgetNs")->as_int() == 5'000'000);
  CHECK(types.items()[2].find("deadline")->find("onMiss")->as_string() == "Degrade");
  const JsonValue& cpus = *info.find("topology")->find("cpus");
  CHECK(cpus.size() >= 1);
  CHECK(cpus.items()[0].find("coreClass")->is_string());
}

std::string peer_profile(const std::string& endpoint) {
  return R"({"schemaVersion": 1, "kind": "flowengine.deployment", "name": "lab",
             "remotePeers": [{"endpoint": ")" +
         endpoint + R"(", "trustedNetwork": true}]})";
}

TEST_CASE("The remote peer allow-list bounds the hosts a published profile connects") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  std::vector<std::string> connected;
  const auto options = [&](bool restrict, std::vector<std::string> allowed) {
    fe::control::ControlOptions out = fe_test::control_options(registry);
    out.connect_remote_peers = [&connected](const std::vector<fe::text::RemotePeerSpec>& peers) {
      for (const fe::text::RemotePeerSpec& peer : peers) {
        connected.push_back(peer.endpoint);
      }
      return fe::Status();
    };
    out.restrict_remote_peers = restrict;
    out.allowed_remote_peers = std::move(allowed);
    return out;
  };
  // Whether publishing a profile with `endpoint` is allowed; a refusal connects nothing,
  // publishes nothing and is audited as an Access refusal naming the endpoint.
  const auto publishes = [&](fe::control::ControlPlane& plane, const std::string& endpoint) {
    connected.clear();
    REQUIRE(plane.put_draft(kAdmin, DocumentKind::Deployment, "lab", peer_profile(endpoint)).ok());
    const fe::Result<std::uint64_t> published =
        plane.publish(kAdmin, DocumentKind::Deployment, "lab");
    INFO(endpoint << ": " << published.status().to_string());
    if (published.ok()) {
      CHECK(connected == std::vector<std::string>{endpoint});
      return true;
    }
    CHECK(published.status().code() == fe::StatusCode::PermissionDenied);
    CHECK(published.status().message().find("--allow-remote-peer") != std::string::npos);
    CHECK(connected.empty());
    const auto records = plane.audit(kAdmin, 0, 10'000);
    REQUIRE(records.ok());
    const auto access = std::find_if(records->rbegin(), records->rend(), [](const auto& r) {
      return r.audit_class == fe::control::AuditClass::Access;
    });
    REQUIRE(access != records->rend());
    CHECK(access->action == "documents.publish");
    CHECK(access->target == "remote peer " + endpoint);
    CHECK(access->outcome == fe::StatusCode::PermissionDenied);
    return false;
  };

  SUBCASE("off by default: the profile decides (the CLI)") {
    auto plane = fe_test::make_control(options(false, {}));
    CHECK(publishes(*plane, "10.0.0.5:7000"));
  }
  SUBCASE("loopback is always allowed, other hosts only when listed") {
    auto plane = fe_test::make_control(
        options(true, {"10.0.0.5", "gpu.LAB:7000", "[fd00::5]:7000", "[fd00::6]"}));
    CHECK(publishes(*plane, "127.0.0.1:7000"));
    CHECK(publishes(*plane, "localhost:7001"));
    CHECK(publishes(*plane, "[::1]:7002"));
    CHECK(publishes(*plane, "10.0.0.5:7000"));  // a host entry allows any port
    CHECK(publishes(*plane, "10.0.0.5:7123"));
    CHECK(publishes(*plane, "gpu.lab:7000"));  // host names ignore case
    CHECK_FALSE(publishes(*plane, "gpu.lab:7001"));
    CHECK(publishes(*plane, "[fd00::5]:7000"));
    CHECK_FALSE(publishes(*plane, "[fd00::5]:7001"));
    CHECK(publishes(*plane, "[FD00::6]:9000"));
    CHECK_FALSE(publishes(*plane, "10.0.0.6:7000"));
    CHECK_FALSE(publishes(*plane, "10.0.0.50:7000"));  // text match, not a prefix
  }
  SUBCASE("deploying a stored profile is checked too") {
    TempDir dir("fe-control-peer-allow");
    {
      fe::control::ControlOptions open = options(false, {});
      open.repository_directory = dir.file("repository");
      auto plane = fe_test::make_control(std::move(open));
      fe_test::publish_control_documents(*plane);
      CHECK(publishes(*plane, "10.0.0.5:7000"));
    }
    connected.clear();
    fe::control::ControlOptions restricted = options(true, {});
    restricted.repository_directory = dir.file("repository");
    auto plane = fe_test::make_control(std::move(restricted));
    CHECK(connected.empty());  // not reconnected at start (logged)
    fe::control::DeployRequest request;
    request.graph = "scan";
    request.profile = "lab";
    const fe::Result<std::uint64_t> deployed = plane->deploy(kAdmin, request);
    CHECK(deployed.status().code() == fe::StatusCode::PermissionDenied);
    CHECK(connected.empty());
    const auto records = plane->audit(kAdmin, 0, 10'000);
    REQUIRE(records.ok());
    CHECK(std::any_of(records->begin(), records->end(), [](const auto& r) {
      return r.audit_class == fe::control::AuditClass::Access && r.action == "deployments.create" &&
             r.target == "remote peer 10.0.0.5:7000";
    }));
  }
  SUBCASE("a malformed entry is refused at creation") {
    for (const char* entry : {"", "fe80::1", "[fd00::5", "[]", "host:", "host:port", "a b"}) {
      INFO(entry);
      const auto plane = fe::control::ControlPlane::create(options(true, {entry}));
      CHECK(plane.status().code() == fe::StatusCode::InvalidArgument);
    }
  }
}

TEST_CASE("Node metrics list Thread Service threads with their placement") {
  fe::NodeMetrics node;
  node.id = "w";
  node.threads_started = 3;
  fe::NodeThreadMetrics thread;
  thread.name = "io";
  thread.run_scoped = true;
  thread.predates_update = true;
  thread.cpu.effective_placement = fe::PlacementMode::Restrict;
  thread.cpu.requested = {2};
  thread.cpu.resolved = {2};
  thread.cpu.effective = {2};
  thread.cpu.effective_qos = fe::ThreadQos::Low;
  node.threads.push_back(thread);
  const JsonValue json = fe::control::detail::node_metrics_json(node);
  CHECK(json.find("threadsStarted")->as_int() == 3);
  REQUIRE(json.find("threads")->size() == 1);
  const JsonValue& item = json.find("threads")->items()[0];
  CHECK(item.find("name")->as_string() == "io");
  CHECK(item.find("runScoped")->as_bool());
  CHECK(item.find("predatesUpdate")->as_bool());
  CHECK(item.find("cpu")->find("effectivePlacement")->as_string() == "Restrict");
  CHECK(item.find("cpu")->find("effective")->items()[0].as_int() == 2);
  CHECK(item.find("cpu")->find("effectiveQos")->as_string() == "Low");
}

TEST_CASE("Edge metrics report Coalesce merges apart from drops") {
  fe::EdgeMetrics edge;
  edge.id = "p.out->slow.in";
  edge.policy = fe::QueueFullPolicy::Coalesce;
  edge.pushed = 201;
  edge.popped = 3;
  edge.coalesced = 196;
  edge.dropped = 2;
  const JsonValue json = fe::control::detail::edge_metrics_json(edge);
  CHECK(json.find("policy")->as_string() == "Coalesce");
  CHECK(json.find("coalesced")->as_uint() == 196);
  CHECK(json.find("dropped")->as_uint() == 2);
}

TEST_CASE("Redaction replaces every value under a credential key but SecretRefs") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  const JsonValue redacted = fe::control::detail::redact_json(*plane, parse(R"({
    "password": 1234, "token": true, "secret": {"inner": "x"}, "apiKey": [1, "two"],
    "sessionToken": null, "dbPassword": "hunter22",
    "credential": {"password": {"secretRef": "db/password"}},
    "lookalike": {"password": {"secretRef": "db/password", "value": "hunter22"}},
    "nested": [{"clientSecret": 7}], "count": 3, "name": "plain"
  })"));
  for (const char* key : {"password", "token", "secret", "apiKey", "sessionToken", "dbPassword"}) {
    INFO(key);
    REQUIRE(redacted.find(key) != nullptr);
    CHECK(redacted.find(key)->as_string() == "[REDACTED]");
  }
  CHECK(redacted.find("nested")->items()[0].find("clientSecret")->as_string() == "[REDACTED]");
  // A SecretRef names a secret; it is kept.
  const JsonValue* ref = redacted.find("credential")->find("password");
  REQUIRE(ref->is_object());
  CHECK(ref->find("secretRef")->as_string() == "db/password");
  // An object with more than a SecretRef's one member is not one: replaced whole.
  CHECK(redacted.find("lookalike")->find("password")->as_string() == "[REDACTED]");
  CHECK(redacted.find("count")->as_int() == 3);
  CHECK(redacted.find("name")->as_string() == "plain");
}

TEST_CASE("Redaction keeps options that only mention tokens, masks credential keys") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  const JsonValue redacted = fe::control::detail::redact_json(*plane, parse(R"({
    "max_tokens": 256, "maxTokens": 512, "tokenCount": 3, "num-tokens": 4,
    "access_token": "a", "refreshToken": 7, "authtoken": "b", "x-api-key": "c", "APIKey": 1,
    "api_key": "d", "client_secret": "e", "secretKey": "f", "secret_name": "g",
    "db_password": 9, "PASSWORD": "h", "Token": "i"
  })"));
  for (const char* key : {"max_tokens", "maxTokens", "tokenCount", "num-tokens"}) {
    INFO(key);
    REQUIRE(redacted.find(key) != nullptr);
    CHECK(redacted.find(key)->is_number());
  }
  for (const char* key :
       {"access_token", "refreshToken", "authtoken", "x-api-key", "APIKey", "api_key",
        "client_secret", "secretKey", "secret_name", "db_password", "PASSWORD", "Token"}) {
    INFO(key);
    REQUIRE(redacted.find(key) != nullptr);
    CHECK(redacted.find(key)->as_string() == "[REDACTED]");
  }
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

// 64-bit FNV-1a, the catalog's checksum of file artifacts.
std::uint64_t fnv1a(const std::string& text) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (const char c : text) {
    hash ^= static_cast<unsigned char>(c);
    hash *= 1099511628211ULL;
  }
  return hash;
}

std::string hex(std::uint64_t value) {
  std::ostringstream out;
  out << std::hex << value;
  return out.str();
}

TEST_CASE("Artifacts through the Control API carry no absolute paths") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-artifacts");
  const fs::path root = dir.file("artifacts");
  fs::create_directories(root / "run-7" / "main" / "broken");
  {
    std::ofstream model(root / "run-7" / "main" / "model", std::ios::binary);
    model << "weights";
    std::ofstream inside(root / "run-7" / "main" / "broken" / "inside", std::ios::binary);
    inside << "x";
  }
  // An index as a persistent engine writes it: "model" intact, "broken" now a directory.
  {
    std::ofstream index(root / ".catalog", std::ios::binary);
    index << "flowengine-artifact-catalog 1 next_id=5\n"
          << "id=3 name=model type=acme.model schema=1 run=7 phase=Main storage=File "
             "path=run-7/main/model size=7 fnv="
          << hex(fnv1a("weights")) << "\n"
          << "id=4 name=broken type=acme.model schema=1 run=7 phase=Main storage=File "
             "path=run-7/main/broken size=1 fnv=0\n";
  }
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.engine.artifact_directory = root.string();
  options.engine.persist_artifact_catalog = true;
  options.audit_log = dir.file("audit.jsonl");
  auto plane = fe_test::make_control(std::move(options));
  fe::control::ControlPlane& p = *plane;
  const auto no_root = [&root](const std::string& text) {
    INFO(text);
    CHECK(text.find(root.string()) == std::string::npos);
    CHECK(text.find(root.generic_string()) == std::string::npos);
  };

  const JsonValue list = call(p, fe_test::as(Role::ReadOnly), "artifacts.list");
  no_root(fe::text::write_json(list));
  REQUIRE(list.find("artifacts")->items().size() == 2);
  const JsonValue& model = list.find("artifacts")->items()[0];
  CHECK(model.find("location")->as_string() == "run-7/main/model");
  CHECK(model.find("state")->as_string() == "Ok");
  CHECK(model.find("checksum")->as_uint() == fnv1a("weights"));
  CHECK(list.find("artifacts")->items()[1].find("state")->as_string() == "Damaged");
  // Filters and paging.
  const JsonValue damaged = call(p, kAdmin, "artifacts.list", R"({"state": "Damaged"})");
  REQUIRE(damaged.find("artifacts")->items().size() == 1);
  CHECK(damaged.find("artifacts")->items()[0].find("id")->as_uint() == 4);
  const JsonValue page = call(p, kAdmin, "artifacts.list", R"({"limit": 1})");
  CHECK(page.find("artifacts")->items().size() == 1);
  CHECK(page.find("next")->as_uint() == 3);
  CHECK(call(p, kAdmin, "artifacts.list", R"({"after": 3})").find("next")->as_uint() == 0);
  CHECK(fe::control::dispatch(p, kAdmin, "artifacts.list", parse(R"({"limit": 0})"))
            .status()
            .code() == fe::StatusCode::InvalidArgument);
  no_root(fe::text::write_json(call(p, kAdmin, "artifacts.get", R"({"id": 4})")));

  // Pins are managed with operate; read-only callers are refused (and audited).
  CHECK(
      fe::control::dispatch(p, fe_test::as(Role::ReadOnly), "artifacts.pin", parse(R"({"id": 3})"))
          .status()
          .code() == fe::StatusCode::PermissionDenied);
  call(p, fe_test::as(Role::Operate), "artifacts.pin", R"({"id": 3})");
  CHECK(
      call(p, kAdmin, "artifacts.list", R"({"pinned": true})").find("artifacts")->items().size() ==
      1);
  const fe::Result<JsonValue> referenced = fe::control::dispatch(
      p, fe_test::as(Role::Operate), "artifacts.delete", parse(R"({"id": 3})"));
  CHECK(referenced.status().code() == fe::StatusCode::FailedPrecondition);
  call(p, fe_test::as(Role::Operate), "artifacts.unpin", R"({"id": 3})");
  // A deletion error names the file relative to the directory.
  const fe::Result<JsonValue> stuck = fe::control::dispatch(
      p, fe_test::as(Role::Operate), "artifacts.delete", parse(R"({"id": 4})"));
  REQUIRE_FALSE(stuck.ok());
  no_root(stuck.status().message());
  // In the platform's separators (run-7\main\broken on Windows).
  CHECK(stuck.status().message().find(fs::path("run-7/main/broken").make_preferred().string()) !=
        std::string::npos);
  call(p, fe_test::as(Role::Operate), "artifacts.delete", R"({"id": 3})");
  CHECK_FALSE(fs::exists(root / "run-7" / "main" / "model"));
  CHECK(fe::control::dispatch(p, kAdmin, "artifacts.get", parse(R"({"id": 3})")).status().code() ==
        fe::StatusCode::NotFound);

  // Audited as Artifact, failures included, without absolute paths.
  std::multiset<std::string> actions;
  const std::vector<fe::control::AuditRecord> records = p.audit(kAdmin, 0, 100).value();
  for (const fe::control::AuditRecord& record : records) {
    no_root(record.detail);
    if (record.audit_class == fe::control::AuditClass::Artifact) {
      actions.insert(record.action + " " + std::string(fe::status_code_name(record.outcome)));
    }
  }
  CHECK(actions == std::multiset<std::string>{
                       "artifacts.pin Ok", "artifacts.delete FailedPrecondition",
                       "artifacts.unpin Ok", "artifacts.delete Internal", "artifacts.delete Ok"});
}

TEST_CASE("Recordings stay under the recording root") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-recording-root");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.recording_root = dir.file("recordings");
  auto plane = fe_test::make_control(std::move(options));
  for (const char* path : {"../escape", "/tmp/escape", "a/b", ".hidden", ""}) {
    const fe::Status status =
        plane->start_recording(kAdmin, {path, "metadata", fe_test::unbounded_recording_policy()});
    INFO(path << ": " << status.to_string());
    CHECK((status.code() == fe::StatusCode::InvalidArgument ||
           status.code() == fe::StatusCode::Unimplemented));
  }
  const fe::Status started = plane->start_recording(
      kAdmin, {"session-1", "metadata", fe_test::unbounded_recording_policy()});
  if (started.code() == fe::StatusCode::Unimplemented) {
    return;
  }
  REQUIRE(started.ok());
  CHECK(fs::exists(dir.file("recordings/session-1")));
  REQUIRE(plane->stop_recording(kAdmin).ok());
}

TEST_CASE("A recording holds the artifacts it records until its directory is removed") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-recording-artifacts");
  fs::path data = dir.file("data");
  fe::Engine* engine = nullptr;
  // A service over data directory `data`, as flowengine-service sets it up.
  const auto open = [&] {
    fe::control::ControlOptions options = fe_test::control_options(registry);
    options.recording_root = (data / "recordings").string();
    options.engine.artifact_directory = (data / "artifacts").string();
    options.engine.persist_artifact_catalog = true;
    options.engine_ready = [&engine](fe::Engine& ready) {
      engine = &ready;
      return fe::Status();
    };
    return fe_test::make_control(std::move(options));
  };
  // A recording holds by its absolute directory.
  const auto held_by = [&data](const std::string& name) {
    return std::vector<std::string>{
        fs::absolute(data / "recordings" / name).lexically_normal().string()};
  };
  fe_test::ArtifactSource source;
  fe::ArtifactPolicy keep_one;
  keep_one.keep_last = 1;
  auto plane = open();
  const fe::Status started =
      plane->start_recording(kAdmin, {"rec", "header", fe_test::unbounded_recording_policy()});
  if (started.code() == fe::StatusCode::Unimplemented) {
    return;  // Built without fe_recording.
  }
  REQUIRE(started.ok());
  const fe_test::ArtifactSource::Published first = source.publish(*engine, "v1", keep_one);
  REQUIRE(plane->stop_recording(kAdmin).ok());
  const std::uint64_t id = first.file.info().id;
  // A newer artifact of the name: retention removes the first one unless something holds it.
  const fe_test::ArtifactSource::Published second = source.publish(*engine, "v2", keep_one);
  REQUIRE(engine->artifacts().find(id).ok());
  CHECK(fe_test::file_exists(first.file.info().uri));
  CHECK(engine->artifacts().entry(first.blob.info().id)->recordings == held_by("rec"));
  CHECK(*engine->artifacts().references(id) == 1);
  // Stopped, the recording records nothing more.
  CHECK(*engine->artifacts().references(second.file.info().id) == 0);
  // The Control API names it, never by path.
  const JsonValue listed =
      call(*plane, kAdmin, "artifacts.get", R"({"id": )" + std::to_string(id) + "}");
  REQUIRE(listed.find("recordings")->items().size() == 1);
  CHECK(listed.find("recordings")->items()[0].as_string() == "rec");
  CHECK(listed.find("retains")->as_uint() == 0);
  const fe::Result<JsonValue> refused = fe::control::dispatch(
      *plane, kAdmin, "artifacts.delete", parse(R"({"id": )" + std::to_string(id) + "}"));
  CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(refused.status().message().find("1 of them by recordings") != std::string::npos);
  CHECK(refused.status().message().find(dir.file("")) == std::string::npos);

  // The reference survives a restart (the memory artifact does not), and moving the data
  // directory as a whole.
  plane.reset();
  plane = open();
  CHECK(engine->artifacts().entry(id)->recordings == held_by("rec"));
  plane.reset();
  fs::rename(data, dir.file("moved"));
  data = dir.file("moved");
  plane = open();
  REQUIRE(engine->artifacts().entry(id).ok());
  CHECK(engine->artifacts().entry(id)->recordings == held_by("rec"));
  CHECK(engine->artifacts().sweep().empty());
  const std::string path = engine->artifacts().find(id)->info().uri;
  CHECK(fe_test::file_exists(path));

  // The recording is removed: the next cleanup removes the artifact.
  fs::remove_all(data / "recordings" / "rec");
  CHECK(engine->artifacts().sweep() == std::vector<std::uint64_t>{id});
  CHECK_FALSE(fe_test::file_exists(path));

  // A recording removed while the service is down releases its artifacts at start.
  REQUIRE(plane->start_recording(kAdmin, {"rec-2", "header", fe_test::unbounded_recording_policy()})
              .ok());
  const fe_test::ArtifactSource::Published third = source.publish(*engine, "v3", keep_one);
  REQUIRE(plane->stop_recording(kAdmin).ok());
  (void)source.publish(*engine, "v4", keep_one);
  REQUIRE(engine->artifacts().find(third.file.info().id).ok());
  plane.reset();
  fs::remove_all(data / "recordings" / "rec-2");
  plane = open();
  CHECK(engine->artifacts().find(third.file.info().id).status().code() == fe::StatusCode::NotFound);
  CHECK_FALSE(fe_test::file_exists(third.file.info().uri));
}

// The status of `command` called with `args` (an error expected).
fe::Status refusal(fe::control::ControlPlane& plane, const std::string& command,
                   const JsonValue& args) {
  const fe::Result<JsonValue> result = fe::control::dispatch(plane, kAdmin, command, args);
  INFO(command << ": " << result.status().to_string());
  CHECK_FALSE(result.ok());
  return result.status();
}

JsonValue recording_args(const std::string& name) {
  JsonValue args = JsonValue::object();
  args.set("recording", JsonValue::string(name));
  return args;
}

TEST_CASE("Recording errors name the recording, never its path under the data directory") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-recording-errors");
  const std::string data = dir.file("data");
  const fs::path root = fs::path(data) / "recordings";
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.recording_root = root.string();
  options.audit_log = dir.file("audit.jsonl");
  auto plane = fe_test::make_control(std::move(options));
  fe_test::publish_control_documents(*plane);
  // A recording whose segment has no header.
  fs::create_directories(root / "broken");
  std::ofstream(root / "broken" / "segment-000001.ferec").close();
  const fe::Status timeline = refusal(*plane, "recording.timeline", recording_args("broken"));
  if (timeline.code() == fe::StatusCode::Unimplemented) {
    return;  // Built without fe_recording.
  }
  CHECK(timeline.code() == fe::StatusCode::DataLoss);
  CHECK(timeline.message().find("segment-000001.ferec") != std::string::npos);
  CHECK(timeline.message().find("broken") != std::string::npos);
  CHECK(timeline.message().find(data) == std::string::npos);

  // A recording that does not exist, through every command that reads one.
  JsonValue revision = JsonValue::object();
  revision.set("graph", JsonValue::string("scan"));
  revision.set("revision", JsonValue::unsigned_integer(1));
  JsonValue compare = recording_args("nope");
  compare.set("base", revision);
  JsonValue candidates = JsonValue::array();
  candidates.push_back(revision);
  compare.set("candidates", std::move(candidates));
  JsonValue repro = recording_args("nope");
  repro.set("packetId", JsonValue::unsigned_integer(1));
  repro.set("directory", JsonValue::string("bundle"));
  JsonValue broken_repro = repro;
  broken_repro.set("recording", JsonValue::string("broken"));
  for (const auto& request : {std::pair{"recording.timeline", recording_args("nope")},
                              std::pair{"replay.compare", compare}, std::pair{"debug.repro", repro},
                              std::pair{"debug.repro", broken_repro}}) {
    const std::string command = request.first;
    const fe::Status status = refusal(*plane, command, request.second);
    INFO(command << ": " << status.to_string());
    CHECK(status.code() != fe::StatusCode::InvalidArgument);  // it reached the recording
    CHECK(status.message().find(data) == std::string::npos);
  }

  // recording.start into a directory that already holds a segment.
  fs::create_directories(root / "taken");
  std::ofstream(root / "taken" / "segment-000001.ferec") << "x";
  const fe::Status taken =
      plane->start_recording(kAdmin, {"taken", "metadata", fe_test::unbounded_recording_policy()});
  INFO(taken.to_string());
  CHECK(taken.code() == fe::StatusCode::AlreadyExists);
  CHECK(taken.message().find("taken") != std::string::npos);
  CHECK(taken.message().find(data) == std::string::npos);

  // Nor do the audit records of these calls.
  std::ifstream audit(dir.file("audit.jsonl"));
  const std::string records((std::istreambuf_iterator<char>(audit)),
                            std::istreambuf_iterator<char>());
  CHECK(records.find("replay.compare") != std::string::npos);
  CHECK(records.find("debug.repro") != std::string::npos);
  std::string escaped = fe::text::write_json(JsonValue::string(data));  // as in JSON lines
  escaped = escaped.substr(1, escaped.size() - 2);
  CHECK(records.find(escaped) == std::string::npos);
}

TEST_CASE("recording.status names the recording's directory under the recording root") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-recording-status-paths");
  const std::string data = dir.file("data");
  const fs::path root = fs::path(data) / "recordings";
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.recording_root = root.string();
  auto plane = fe_test::make_control(std::move(options));
  fe_test::publish_control_documents(*plane);
  std::string escaped = fe::text::write_json(JsonValue::string(data));  // as in JSON text
  escaped = escaped.substr(1, escaped.size() - 2);
  const auto named = [&](const JsonValue& recording) {
    INFO(fe::text::write_json(recording));
    CHECK(recording.find("directory")->as_string() == "full");
    CHECK(fe::text::write_json(recording).find(escaped) == std::string::npos);
  };
  // The second segment cannot be created: the writer fails once the first one is full.
  fs::create_directories(root / "full" / "segment-000002.ferec");
  const fe::Result<JsonValue> started =
      fe::control::dispatch(*plane, kAdmin, "recording.start", parse(R"({"directory": "full",
       "policy": {"points": [{"kind": "Run", "level": "Timeline"}],
                  "limits": {"segmentBytes": 4096, "chunkBytes": 1, "chunkIntervalNs": 1,
                             "maxTotalBytes": "unbounded"}}})"));
  if (started.status().code() == fe::StatusCode::Unimplemented) {
    return;  // Built without fe_recording.
  }
  REQUIRE(started.ok());
  named(call(*plane, kAdmin, "recording.status"));
  // Runs until the writer reaches the second segment and the recording stops by itself.
  bool stopped = false;
  for (int i = 0; i < 200 && !stopped; ++i) {
    const fe::Result<std::uint64_t> run = plane->start_run(kAdmin, {"batch", 0, {}, {}, {}});
    REQUIRE(run.ok());
    REQUIRE(plane->wait_run(kAdmin, *run, 30 * kSecond).ok());
    stopped = !call(*plane, kAdmin, "recording.status").find("active")->as_bool();
  }
  REQUIRE(stopped);
  const JsonValue status = call(*plane, kAdmin, "recording.status");
  const JsonValue* reason = status.find("stopReason");
  INFO(fe::text::write_json(*reason));
  CHECK(reason->find("code")->as_string() != "Ok");
  CHECK(reason->find("message")->as_string().find("segment-000002.ferec") != std::string::npos);
  named(status);
  named(*call(*plane, kAdmin, "snapshot").find("recording"));
  named(*call(*plane, kAdmin, "diagnostics.export").find("recording"));
  named(call(*plane, kAdmin, "recording.stop"));
  // The in-process API keeps the path the recording is written to.
  CHECK(fs::path(plane->recording(kAdmin)->directory) == root / "full");
}

// A policy as Web Studio sends it: an edge point, the timeline, filters, a trigger window
// and limits (FR-WEB-060).
const char* const kStudioPolicy = R"({
  "points": [
    {"kind": "Edge", "graph": "scan", "edge": "source.out->sink.in", "level": "HeaderMetadata"},
    {"kind": "OutputPort", "graph": "scan", "node": "source", "port": "out", "level": "HeaderOnly"},
    {"kind": "Run", "level": "Timeline"}
  ],
  "filter": {"streamKeys": [0, 7], "minFrame": 2, "sampleEvery": 2},
  "mode": "Triggered",
  "trigger": {"preWindowNs": 3000000000, "postWindowNs": 1000000000, "ringPackets": 512,
              "errorCodes": ["DataLoss"]},
  "limits": {"maxTotalBytes": 67108864, "diskFull": "DropOldestSegment", "maxSegments": 4,
             "retentionNs": 86400000000000, "writeBytesPerSecond": 1048576},
  "redactMetadataKeys": ["operator"]
})";

TEST_CASE("A recording policy round-trips through the Control API and is audited") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-policy");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.recording_root = dir.file("recordings");
  options.audit_log = dir.file("audit.jsonl");
  auto plane = fe_test::make_control(std::move(options));
  const std::string args = R"({"policy": )" + std::string(kStudioPolicy) + "}";
  const fe::Result<JsonValue> validated =
      fe::control::dispatch(*plane, fe_test::as(Role::ReadOnly), "recording.validate", parse(args));
  if (validated.status().code() == fe::StatusCode::Unimplemented) {
    return;  // Built without fe_recording.
  }
  REQUIRE(validated.ok());
  // The canonical form has every member; it is a fixed point.
  const JsonValue& canonical = *validated;
  CHECK(canonical.find("points")->size() == 3);
  CHECK(canonical.find("mode")->as_string() == "Triggered");
  CHECK(canonical.find("filter")->find("sampleEvery")->as_uint() == 2);
  CHECK(canonical.find("filter")->find("maxFrame")->is_null());
  CHECK(canonical.find("trigger")->find("errorCodes")->items()[0].as_string() == "DataLoss");
  CHECK(canonical.find("limits")->find("diskFull")->as_string() == "DropOldestSegment");
  CHECK(canonical.find("limits")->find("overflow")->as_string() == "DegradeLevel");
  CHECK(canonical.find("encryption")->as_string() == "none");
  JsonValue again = JsonValue::object();
  again.set("policy", canonical);
  CHECK(call(*plane, kAdmin, "recording.validate", fe::text::write_json(again)) == canonical);

  // Applied: recording.status reports the policy in effect and the recording's name.
  call(*plane, kAdmin, "recording.start",
       R"({"directory": "studio-1", "policy": )" + std::string(kStudioPolicy) + "}");
  const JsonValue status = call(*plane, fe_test::as(Role::ReadOnly), "recording.status");
  CHECK(status.find("active")->as_bool());
  CHECK(status.find("name")->as_string() == "studio-1");
  CHECK(*status.find("policy") == canonical);
  const JsonValue stopped = call(*plane, kAdmin, "recording.stop");
  CHECK(*stopped.find("policy") == canonical);
  CHECK(*call(*plane, kAdmin, "recording.status").find("policy") == canonical);
  const JsonValue list = call(*plane, fe_test::as(Role::ReadOnly), "recordings.list");
  REQUIRE(list.size() == 1);
  CHECK(list.items()[0].find("name")->as_string() == "studio-1");
  CHECK(list.items()[0].find("segments")->as_uint() >= 1);

  // The audit record summarizes the points, the mode and the capacity.
  const std::vector<JsonValue> lines = read_lines(dir.file("audit.jsonl"));
  const auto start = std::find_if(lines.begin(), lines.end(), [](const JsonValue& line) {
    return line.find("action")->as_string() == "recording.start";
  });
  REQUIRE(start != lines.end());
  CHECK(start->find("outcome")->as_string() == "Ok");
  CHECK(start->find("target")->as_string() == "recording studio-1");
  const std::string detail = start->find("detail")->as_string();
  CHECK(detail.find("Edge source.out->sink.in of scan:HeaderMetadata") != std::string::npos);
  CHECK(detail.find("Triggered") != std::string::npos);
  CHECK(detail.find("capacity 67108864") != std::string::npos);

  // Problems are named; what the engine does not implement is Unimplemented, not ignored.
  const auto code_of = [&](const std::string& policy) {
    return fe::control::dispatch(*plane, kAdmin, "recording.validate",
                                 parse(R"({"policy": )" + policy + "}"))
        .status()
        .code();
  };
  CHECK(code_of(R"({"points": []})") == fe::StatusCode::InvalidArgument);
  CHECK(code_of(R"({"points": [{"kind": "Edge", "level": "Timeline"}]})") ==
        fe::StatusCode::InvalidArgument);
  CHECK(code_of(R"({"points": [{"kind": "Run"}], "bogus": 1})") == fe::StatusCode::InvalidArgument);
  CHECK(code_of(R"({"points": [{"kind": "Run", "level": "Everything"}]})") ==
        fe::StatusCode::InvalidArgument);
  CHECK(code_of(R"({"points": [{"kind": "Run"}], "limits": {"diskFull": "Panic"}})") ==
        fe::StatusCode::InvalidArgument);
  CHECK(code_of(R"({"points": [{"kind": "Run"}], "filter": {"sampleEvery": 0}})") ==
        fe::StatusCode::InvalidArgument);
  CHECK(code_of(R"({"points": [{"kind": "Run"}], "filter": {"expression": "fitness < 0.5"}})") ==
        fe::StatusCode::Unimplemented);
  CHECK(code_of(R"({"points": [{"kind": "Run"}], "encryption": "aes-256"})") ==
        fe::StatusCode::Unimplemented);
  CHECK(code_of(R"({"points": [{"kind": "Run"}], "compression": "none",
                     "limits": {"maxTotalBytes": 1}})") == fe::StatusCode::Ok);
}

TEST_CASE("A recording policy needs an explicit capacity; compression is none or fe.lz") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  const auto validate = [&](const std::string& args) {
    return fe::control::dispatch(*plane, kAdmin, "recording.validate", parse(args));
  };
  const fe::Result<JsonValue> bare = validate(R"({"level": "header"})");
  if (bare.status().code() == fe::StatusCode::Unimplemented) {
    return;  // Built without fe_recording.
  }
  // FR-REC-005: no policy, or one without limits.maxTotalBytes, is refused and says how.
  CHECK(bare.status().code() == fe::StatusCode::InvalidArgument);
  CHECK(bare.status().message().find("maxTotalBytes") != std::string::npos);
  const fe::Result<JsonValue> no_capacity =
      validate(R"({"policy": {"points": [{"kind": "Run"}], "limits": {"chunkBytes": 4096}}})");
  CHECK(no_capacity.status().code() == fe::StatusCode::InvalidArgument);
  CHECK(no_capacity.status().message().find("limits.maxTotalBytes is required") !=
        std::string::npos);
  CHECK(validate(R"({"policy": {"limits": {"maxTotalBytes": 0}}})").status().code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(validate(R"({"policy": {"limits": {"maxTotalBytes": "lots"}}})").status().code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(validate(R"({"policy": {"limits": {"maxTotalBytes": -1}}})").status().code() ==
        fe::StatusCode::InvalidArgument);
  // Without points: the default ones at `level`. "unbounded" is said explicitly and stays so.
  const JsonValue unbounded =
      call(*plane, kAdmin, "recording.validate",
           R"({"level": "header", "policy": {"limits": {"maxTotalBytes": "unbounded"}}})");
  REQUIRE(unbounded.find("points")->size() == 3);
  CHECK(unbounded.find("points")->items()[0].find("level")->as_string() == "HeaderOnly");
  CHECK(unbounded.find("limits")->find("maxTotalBytes")->as_string() == "unbounded");
  CHECK(unbounded.find("compression")->as_string() == "none");
  JsonValue again = JsonValue::object();
  again.set("policy", unbounded);
  CHECK(call(*plane, kAdmin, "recording.validate", fe::text::write_json(again)) == unbounded);
  // Compression: the SDK's fe.lz, or none; anything else is named.
  const JsonValue compressed =
      call(*plane, kAdmin, "recording.validate",
           R"({"policy": {"limits": {"maxTotalBytes": 1048576}, "compression": "fe.lz"}})");
  CHECK(compressed.find("compression")->as_string() == "fe.lz");
  CHECK(compressed.find("limits")->find("maxTotalBytes")->as_uint() == 1048576);
  const fe::Result<JsonValue> unknown =
      validate(R"({"policy": {"limits": {"maxTotalBytes": 1}, "compression": "zstd"}})");
  CHECK(unknown.status().code() == fe::StatusCode::InvalidArgument);
  CHECK(unknown.status().message().find("fe.lz") != std::string::npos);
}

TEST_CASE("Recording events mark start, stop and self-stop; a self-stopped recording is inactive") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-recording-events");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.recording_root = dir.file("recordings");
  const std::string root = options.recording_root;
  auto plane = fe_test::make_control(std::move(options));
  fe_test::publish_control_documents(*plane);
  // What Web Studio follows (the service streams every kind): Recording, and DiskPressure of
  // component "recording" when a full disk stops it.
  fe::SubscribeOptions subscribe;
  subscribe.kinds = fe::event_kind_bit(fe::EventKind::Recording) |
                    fe::event_kind_bit(fe::EventKind::DiskPressure);
  auto events = plane->subscribe(fe_test::as(Role::ReadOnly), subscribe).value();
  const auto next = [&] {
    fe::Result<fe::Event> event = events->poll(10 * kSecond);
    REQUIRE(event.ok());
    CHECK(event->component == "recording");
    return std::move(event).value();
  };

  const fe::Status started =
      plane->start_recording(kAdmin, {"manual", "metadata", fe_test::unbounded_recording_policy()});
  if (started.code() == fe::StatusCode::Unimplemented) {
    return;  // Built without fe_recording.
  }
  REQUIRE(started.ok());
  fe::Event event = next();
  CHECK(event.kind == fe::EventKind::Recording);
  // Events name the recording, never its directory under the data directory.
  CHECK(event.message == "recording to 'manual'");
  CHECK(event.message.find(root) == std::string::npos);
  REQUIRE(plane->stop_recording(kAdmin).ok());
  event = next();
  CHECK(event.kind == fe::EventKind::Recording);
  CHECK(event.message == "recording stopped");
  CHECK(event.error.ok());

  // A capacity no chunk fits in: the first write stops the recording by itself.
  call(*plane, kAdmin, "recording.start", R"({"directory": "full", "level": "metadata",
       "policy": {"points": [{"kind": "Run", "level": "Timeline"}],
                  "limits": {"maxTotalBytes": 1, "diskFull": "StopRecording",
                             "chunkIntervalNs": 1000000}}})");
  CHECK(next().kind == fe::EventKind::Recording);
  const fe::Result<std::uint64_t> run = plane->start_run(kAdmin, {"batch", 0, {}, {}, {}});
  REQUIRE(run.ok());
  REQUIRE(plane->wait_run(kAdmin, *run, 30 * kSecond).ok());
  event = next();
  CHECK(event.kind == fe::EventKind::DiskPressure);
  CHECK(event.severity == fe::LogLevel::Error);
  CHECK(event.error.code() == fe::StatusCode::ResourceExhausted);
  CHECK(event.message.find(root) == std::string::npos);
  CHECK(event.error.message().find(root) == std::string::npos);
  // The control plane releases it without waiting for recording.start or recording.stop:
  // its files are closed and debug.repro no longer refuses it as the active recording.
  CHECK(fe_test::eventually([&] { return released(*plane, "full"); }));
  // recording.status, which Studio reads on the event, no longer reports it active.
  JsonValue status = call(*plane, fe_test::as(Role::ReadOnly), "recording.status");
  CHECK_FALSE(status.find("active")->as_bool());
  CHECK(status.find("name")->as_string() == "full");
  CHECK(status.find("stopReason")->find("code")->as_string() == "ResourceExhausted");
  const JsonValue list = call(*plane, kAdmin, "recordings.list");
  bool listed = false;
  for (const JsonValue& listing : list.items()) {
    listed = listed || listing.find("name")->as_string() == "full";
    CHECK_FALSE(listing.find("active")->as_bool());
  }
  CHECK(listed);
  // recording.start replaces it (before, it refused: "a recording is active").
  REQUIRE(
      plane->start_recording(kAdmin, {"after", "metadata", fe_test::unbounded_recording_policy()})
          .ok());
  CHECK(call(*plane, kAdmin, "recording.status").find("active")->as_bool());
  const fe::Result<fe::control::RecordingInfo> stopped = plane->stop_recording(kAdmin);
  REQUIRE(stopped.ok());
  CHECK(stopped->name == "after");
  CHECK(stopped->stop_reason.ok());
}

TEST_CASE("A released self-stopped recording still ends with recording.stop, once") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-recording-released");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.recording_root = dir.file("recordings");
  auto plane = fe_test::make_control(std::move(options));
  fe_test::publish_control_documents(*plane);
  const fe::Result<JsonValue> started =
      fe::control::dispatch(*plane, kAdmin, "recording.start", parse(R"({"directory": "full",
       "policy": {"points": [{"kind": "Run", "level": "Timeline"}],
                  "limits": {"maxTotalBytes": 1, "diskFull": "StopRecording",
                             "chunkIntervalNs": 1000000}}})"));
  if (started.status().code() == fe::StatusCode::Unimplemented) {
    return;  // Built without fe_recording.
  }
  REQUIRE(started.ok());
  const fe::Result<std::uint64_t> run = plane->start_run(kAdmin, {"batch", 0, {}, {}, {}});
  REQUIRE(run.ok());
  REQUIRE(plane->wait_run(kAdmin, *run, 30 * kSecond).ok());
  REQUIRE(fe_test::eventually([&] { return released(*plane, "full"); }));
  // As before the release: recording.stop returns the final state of the recording that
  // stopped by itself, then there is none.
  const fe::Result<fe::control::RecordingInfo> stopped = plane->stop_recording(kAdmin);
  REQUIRE(stopped.ok());
  CHECK(stopped->name == "full");
  CHECK_FALSE(stopped->active);
  CHECK(stopped->stop_reason.code() == fe::StatusCode::ResourceExhausted);
  CHECK(plane->stop_recording(kAdmin).status().code() == fe::StatusCode::FailedPrecondition);
  const JsonValue status = call(*plane, kAdmin, "recording.status");
  CHECK_FALSE(status.find("active")->as_bool());
  CHECK(status.find("name")->as_string() == "full");
}

TEST_CASE("Applying a recording policy needs the debug permission; refusals are audited") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-policy-denied");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.recording_root = dir.file("recordings");
  options.audit_log = dir.file("audit.jsonl");
  auto plane = fe_test::make_control(std::move(options));
  const std::string args =
      R"({"directory": "denied", "policy": )" + std::string(kStudioPolicy) + "}";
  for (const Role role : {Role::ReadOnly, Role::Operate, Role::Configure, Role::Publish}) {
    const fe::Result<JsonValue> result =
        fe::control::dispatch(*plane, fe_test::as(role), "recording.start", parse(args));
    CHECK(result.status().code() == fe::StatusCode::PermissionDenied);
    CHECK(fe::control::dispatch(*plane, fe_test::as(role), "recording.stop", parse("{}"))
              .status()
              .code() == fe::StatusCode::PermissionDenied);
  }
  CHECK_FALSE(fs::exists(dir.file("recordings/denied")));
  const std::vector<JsonValue> lines = read_lines(dir.file("audit.jsonl"));
  const auto denied = std::count_if(lines.begin(), lines.end(), [](const JsonValue& line) {
    return line.find("class")->as_string() == "Access" &&
           line.find("outcome")->as_string() == "PermissionDenied" &&
           line.find("action")->as_string().rfind("recording.", 0) == 0;
  });
  CHECK(denied == 8);
  const auto operate = std::find_if(lines.begin(), lines.end(), [](const JsonValue& line) {
    return line.find("action")->as_string() == "recording.start" &&
           line.find("role")->as_string() == "operate";
  });
  REQUIRE(operate != lines.end());
  CHECK(operate->find("principal")->as_string() == "operate");
  // The debug role may.
  const fe::Result<JsonValue> debug =
      fe::control::dispatch(*plane, fe_test::as(Role::Debug), "recording.start", parse(args));
  CHECK((debug.ok() || debug.status().code() == fe::StatusCode::Unimplemented));
  if (debug.ok()) {
    call(*plane, fe_test::as(Role::Debug), "recording.stop");
  }
}

TEST_CASE("replay.compare replays a recording into published revisions; debug only, audited") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  // A forwarder that declares its output order-only (NFR-DET-002): the comparison applies
  // that to the graph output bound to it. (A replayed graph's sources are replaced by the
  // recording, so a source's declaration never applies.)
  fe::NodeDescriptor pass = fe_test::describe("c.pass", {"in"}, {"out"});
  pass.determinism = fe::Determinism::OrderOnly;
  fe_test::NodeHooks forward;
  forward.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
  fe_test::add_type(registry, pass, forward);
  TempDir dir("fe-control-compare");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.recording_root = dir.file("recordings");
  options.audit_log = dir.file("audit.jsonl");
  // The live engine owns a persistent artifact directory; replays must not touch it.
  options.engine.artifact_directory = dir.file("artifacts");
  options.engine.persist_artifact_catalog = true;
  auto plane = fe_test::make_control(std::move(options));
  fe_test::publish_control_documents(*plane);
  const fs::path in_flight = fs::path(dir.file("artifacts")) / ".staging" / "run-1-1-main-a1-x.tmp";
  fs::create_directories(in_flight.parent_path());
  std::ofstream(in_flight) << "the live engine's";
  // Revision 2 of "scan" adds a forwarder behind the source with a graph output.
  REQUIRE(plane
              ->put_draft(kAdmin, DocumentKind::Graph, "scan", R"({
    "schemaVersion": 1, "kind": "flowengine.graph", "name": "scan",
    "nodes": [ {"id": "source", "type": "c.source"}, {"id": "sink", "type": "c.sink"},
               {"id": "pass", "type": "c.pass"} ],
    "edges": [ {"from": "source.out", "to": "sink.in"}, {"from": "source.out", "to": "pass.in"} ],
    "outputs": [ {"name": "frames", "from": "pass.out"} ]
  })")
              .ok());
  REQUIRE(plane->publish(kAdmin, DocumentKind::Graph, "scan").ok());
  const std::string request =
      R"({"recording": "cmp", "base": {"graph": "scan", "revision": 2},
          "candidates": [{"graph": "scan", "revision": 2}, {"graph": "scan", "revision": 1}]})";

  const fe::Result<JsonValue> started = fe::control::dispatch(
      *plane, kAdmin, "recording.start", parse(R"({"directory": "cmp", "level": "payload",
                                    "policy": {"limits": {"maxTotalBytes": "unbounded"}}})"));
  if (started.status().code() == fe::StatusCode::Unimplemented) {
    CHECK(fe::control::dispatch(*plane, kAdmin, "replay.compare", parse(request)).status().code() ==
          fe::StatusCode::Unimplemented);
    return;
  }
  REQUIRE(started.ok());
  const std::uint64_t id =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "scan", "revision": 1})"));
  const std::string target = R"({"id": )" + std::to_string(id);
  call(*plane, kAdmin, "deployments.start", target + "}");
  wait_state(*plane, id, fe::RunState::Running);
  std::this_thread::sleep_for(std::chrono::milliseconds(40));
  call(*plane, kAdmin, "deployments.stop", target + R"(, "mode": "Immediate"})");
  wait_state(*plane, id, fe::RunState::Cancelled);
  call(*plane, kAdmin, "recording.stop");

  // Revision 2 against itself passes; revision 1 has no output "frames".
  const JsonValue result = call(*plane, fe_test::as(Role::Debug), "replay.compare", request);
  CHECK(fs::exists(in_flight));
  CHECK_FALSE(fs::exists(fs::path(dir.file("artifacts")) / ".catalog"));
  CHECK(result.find("recording")->as_string() == "cmp");
  CHECK(result.find("timeMode")->as_string() == "DeterministicStep");
  CHECK(result.find("pairing")->as_string() == "Order");
  CHECK_FALSE(result.find("pass")->as_bool());
  const JsonValue& base = *result.find("base");
  CHECK(base.find("revision")->as_uint() == 2);
  CHECK(base.find("packets")->as_uint() > 0);
  CHECK(base.find("cost")->find("allocatorPeakBytes") != nullptr);
  CHECK(base.find("cost")->find("queuePeakBytes") != nullptr);
  const JsonValue& candidates = *result.find("candidates");
  REQUIRE(candidates.size() == 2);
  const JsonValue& same = candidates.items()[0];
  CHECK(same.find("pass")->as_bool());
  REQUIRE(same.find("outputs")->size() == 1);
  const JsonValue& frames = same.find("outputs")->items()[0];
  CHECK(frames.find("name")->as_string() == "frames");
  CHECK(frames.find("comparator")->as_string() == "unordered");
  CHECK(frames.find("comparatorSource")->as_string() == "declared");
  REQUIRE(frames.find("declared") != nullptr);
  const JsonValue& declared = *frames.find("declared");
  CHECK(declared.find("nodeType")->as_string() == "c.pass");
  CHECK(declared.find("determinism")->as_string() == "OrderOnly");
  CHECK(declared.find("absTolerance")->as_double() == 0.0);
  CHECK(declared.find("relTolerance")->as_double() == 0.0);
  CHECK(frames.find("base")->find("packets")->as_uint() == base.find("packets")->as_uint());
  CHECK(same.find("delta")->find("allocatorPeakBytes") != nullptr);
  CHECK(same.find("truncatedOutputs")->as_uint() == 0);
  const JsonValue& older = candidates.items()[1];
  CHECK_FALSE(older.find("pass")->as_bool());
  CHECK(older.find("outputs")->items()[0].find("comparator")->as_string() == "missing");
  CHECK(older.find("outputs")->items()[0].find("candidate")->is_null());

  // A comparator named for the output wins over the declaration and says so.
  const JsonValue named = call(*plane, fe_test::as(Role::Debug), "replay.compare",
                               R"({"recording": "cmp", "base": {"graph": "scan", "revision": 2},
                "candidates": [{"graph": "scan", "revision": 2}],
                "comparators": [{"output": "frames", "kind": "exact"}]})");
  const JsonValue& exact = named.find("candidates")->items()[0].find("outputs")->items()[0];
  CHECK(exact.find("comparator")->as_string() == "exact");
  CHECK(exact.find("comparatorSource")->as_string() == "rule");
  CHECK(exact.find("declared") == nullptr);

  // A float comparator on an output whose layout it does not know; bad requests.
  const auto code = [&](const std::string& args) {
    return fe::control::dispatch(*plane, kAdmin, "replay.compare", parse(args)).status().code();
  };
  const fe::Result<JsonValue> layout =
      fe::control::dispatch(*plane, kAdmin, "replay.compare",
                            parse(R"({"recording": "cmp", "base": {"graph": "scan", "revision": 2},
                "candidates": [{"graph": "scan", "revision": 2}],
                "comparators": [{"output": "frames", "kind": "float", "absTolerance": 0.5}]})"));
  CHECK(layout.status().code() == fe::StatusCode::InvalidArgument);
  CHECK(layout.status().message().find("unknown payload layout") != std::string::npos);
  CHECK(code(R"({"recording": "cmp", "base": {"graph": "scan"}, "candidates": []})") ==
        fe::StatusCode::InvalidArgument);
  std::string many = R"({"recording": "cmp", "base": {"graph": "scan"}, "candidates": [)";
  for (std::size_t i = 0; i <= fe::control::kMaxCompareCandidates; ++i) {
    many += std::string(i == 0 ? "" : ",") + R"({"graph": "scan"})";
  }
  CHECK(code(many + "]}") == fe::StatusCode::InvalidArgument);
  CHECK(code(R"({"recording": "cmp", "base": {"graph": "scan", "x": 1},
                 "candidates": [{"graph": "scan"}]})") == fe::StatusCode::InvalidArgument);
  CHECK(code(R"({"recording": "cmp", "base": {"graph": "scan"},
                 "candidates": [{"graph": "scan"}], "comparators": [{"output": "frames",
                 "kind": "fuzzy"}]})") == fe::StatusCode::InvalidArgument);
  CHECK(code(R"({"recording": "../cmp", "base": {"graph": "scan"},
                 "candidates": [{"graph": "scan"}]})") == fe::StatusCode::InvalidArgument);
  CHECK(code(R"({"recording": "cmp", "base": {"graph": "nope"},
                 "candidates": [{"graph": "scan"}]})") == fe::StatusCode::NotFound);
  // Callers may lower the bounds on kept packets, not raise them beyond the service's.
  const std::string bounds =
      R"({"recording": "cmp", "base": {"graph": "scan"}, "candidates": [{"graph": "scan"}], )";
  CHECK(code(bounds + R"("maxComparedPackets": 10, "maxComparedBytes": 4096})") ==
        fe::StatusCode::Ok);
  CHECK(code(bounds + R"("maxComparedBytes": )" +
             std::to_string(fe::control::kMaxCompareBytes + 1) + "}") ==
        fe::StatusCode::InvalidArgument);
  CHECK(code(bounds + R"("maxComparedPackets": )" +
             std::to_string(fe::control::kMaxComparePackets + 1) + "}") ==
        fe::StatusCode::InvalidArgument);

  // Other roles are refused before the arguments are read; both outcomes are audited.
  for (const Role role : {Role::ReadOnly, Role::Operate, Role::Configure, Role::Publish}) {
    CHECK(fe::control::dispatch(*plane, fe_test::as(role), "replay.compare", parse(request))
              .status()
              .code() == fe::StatusCode::PermissionDenied);
  }
  const std::vector<JsonValue> lines = read_lines(dir.file("audit.jsonl"));
  const auto count = [&lines](const std::string& audit_class, const std::string& outcome) {
    return std::count_if(lines.begin(), lines.end(), [&](const JsonValue& line) {
      return line.find("action")->as_string() == "replay.compare" &&
             line.find("class")->as_string() == audit_class &&
             line.find("outcome")->as_string() == outcome;
    });
  };
  CHECK(count("Access", "PermissionDenied") == 4);
  CHECK(count("Debug", "Ok") == 3);
  CHECK(count("Debug", "InvalidArgument") == 7);
  CHECK(count("Debug", "NotFound") == 1);
  const auto ok = std::find_if(lines.begin(), lines.end(), [](const JsonValue& line) {
    return line.find("action")->as_string() == "replay.compare" &&
           line.find("outcome")->as_string() == "Ok";
  });
  REQUIRE(ok != lines.end());
  CHECK(ok->find("role")->as_string() == "debug");
  CHECK(ok->find("target")->as_string() == "recording cmp");
  CHECK(ok->find("detail")->as_string() ==
        "base scan@2; candidates scan@2 scan@1; 0 comparators; differs");
}

TEST_CASE("shadow.start runs a published revision beside a deployment; debug only, audited") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-shadow");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.audit_log = dir.file("audit.jsonl");
  auto plane = fe_test::make_control(std::move(options));
  fe_test::publish_control_documents(*plane);
  // Revision 2 of "scan" adds a graph output on the source's port.
  REQUIRE(plane
              ->put_draft(kAdmin, DocumentKind::Graph, "scan", R"({
    "schemaVersion": 1, "kind": "flowengine.graph", "name": "scan",
    "nodes": [ {"id": "source", "type": "c.source"}, {"id": "sink", "type": "c.sink"} ],
    "edges": [ {"from": "source.out", "to": "sink.in"} ],
    "outputs": [ {"name": "frames", "from": "source.out"} ]
  })")
              .ok());
  REQUIRE(plane->publish(kAdmin, DocumentKind::Graph, "scan").ok());
  const std::uint64_t id =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "scan", "revision": 2})"));
  const std::string deployment = R"({"deployment": )" + std::to_string(id);
  const std::string request = deployment + R"(, "graph": {"graph": "scan", "revision": 2},
      "comparators": [{"output": "frames"}], "queuePackets": 8, "maxPending": 128})";
  const auto code = [&](const fe::control::Principal& caller, const std::string& command,
                        const std::string& args) {
    return fe::control::dispatch(*plane, caller, command, parse(args)).status().code();
  };
  const fe::control::Principal debug = fe_test::as(Role::Debug);

  const fe::Result<JsonValue> started =
      fe::control::dispatch(*plane, debug, "shadow.start", parse(request));
  if (started.status().code() == fe::StatusCode::Unimplemented) {
    CHECK(code(kAdmin, "shadow.status", deployment + "}") == fe::StatusCode::Unimplemented);
    return;
  }
  REQUIRE_MESSAGE(started.ok(), started.status().to_string());
  CHECK(started->find("active")->as_bool());
  CHECK(started->find("revision")->as_uint() == 2);
  CHECK(started->find("shadow")->find("removedNodes")->items()[0].as_string() == "source");
  CHECK(started->find("shadow")->find("comparedOutputs")->items()[0].as_string() == "frames");
  // One per deployment.
  CHECK(code(debug, "shadow.start", request) == fe::StatusCode::FailedPrecondition);

  const std::string target = R"({"id": )" + std::to_string(id);
  call(*plane, kAdmin, "deployments.start", target + "}");
  wait_state(*plane, id, fe::RunState::Running);
  bool paired = false;
  for (int i = 0; i < 5000 && !paired; ++i) {
    // Readers may follow it.
    const JsonValue status =
        call(*plane, fe_test::as(Role::ReadOnly), "shadow.status", deployment + "}");
    paired = status.find("pairs")->as_uint() > 0;
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(paired);
  const JsonValue stopped = call(*plane, debug, "shadow.stop", deployment + "}");
  CHECK_FALSE(stopped.find("active")->as_bool());
  CHECK(stopped.find("state")->as_string() == "Finished");
  CHECK(stopped.find("differences")->as_uint() == 0);
  const JsonValue& frames = stopped.find("outputs")->items()[0];
  CHECK(frames.find("name")->as_string() == "frames");
  CHECK(frames.find("comparator")->as_string() == "exact");
  CHECK(frames.find("pairs")->as_uint() > 0);
  CHECK(code(debug, "shadow.stop", deployment + "}") == fe::StatusCode::FailedPrecondition);
  // The last report stays readable; the deployment kept running.
  CHECK_FALSE(call(*plane, kAdmin, "shadow.status", deployment + "}").find("active")->as_bool());
  CHECK(plane->deployment(kAdmin, id)->progress.state == fe::RunState::Running);

  // Bad requests; a deployment removed with its shadow active.
  CHECK(code(debug, "shadow.start", R"({"deployment": 99, "graph": {"graph": "scan"}})") ==
        fe::StatusCode::NotFound);
  CHECK(code(debug, "shadow.start", deployment + R"(, "graph": {"graph": "scan"},
                 "queuePackets": 0})") == fe::StatusCode::InvalidArgument);
  CHECK(code(debug, "shadow.start", deployment + R"(, "graph": {"graph": "scan"},
                 "pairing": "fuzzy"})") == fe::StatusCode::InvalidArgument);
  CHECK(code(debug, "shadow.start", deployment + R"(, "graph": {"graph": "scan"},
                 "injections": [{"fromNode": "nope", "fromPort": "out"}]})") ==
        fe::StatusCode::NotFound);
  call(*plane, debug, "shadow.start", request);
  call(*plane, kAdmin, "deployments.delete", target + "}");
  CHECK(code(kAdmin, "shadow.status", deployment + "}") == fe::StatusCode::NotFound);

  // Other roles are refused; starts and stops are audited as Debug.
  for (const Role role : {Role::ReadOnly, Role::Operate, Role::Configure, Role::Publish}) {
    CHECK(code(fe_test::as(role), "shadow.start", request) == fe::StatusCode::PermissionDenied);
    CHECK(code(fe_test::as(role), "shadow.stop", deployment + "}") ==
          fe::StatusCode::PermissionDenied);
  }
  const std::vector<JsonValue> lines = read_lines(dir.file("audit.jsonl"));
  const auto count = [&lines](const std::string& action, const std::string& audit_class,
                              const std::string& outcome) {
    return std::count_if(lines.begin(), lines.end(), [&](const JsonValue& line) {
      return line.find("action")->as_string() == action &&
             line.find("class")->as_string() == audit_class &&
             line.find("outcome")->as_string() == outcome;
    });
  };
  CHECK(count("shadow.start", "Access", "PermissionDenied") == 4);
  CHECK(count("shadow.stop", "Access", "PermissionDenied") == 4);
  CHECK(count("shadow.start", "Debug", "Ok") == 2);
  CHECK(count("shadow.start", "Debug", "FailedPrecondition") == 1);
  CHECK(count("shadow.start", "Debug", "InvalidArgument") == 2);
  CHECK(count("shadow.start", "Debug", "NotFound") == 2);
  CHECK(count("shadow.stop", "Debug", "Ok") == 1);
  CHECK(count("shadow.stop", "Debug", "FailedPrecondition") == 1);
  const auto ok = std::find_if(lines.begin(), lines.end(), [](const JsonValue& line) {
    return line.find("action")->as_string() == "shadow.start" &&
           line.find("outcome")->as_string() == "Ok";
  });
  REQUIRE(ok != lines.end());
  CHECK(ok->find("role")->as_string() == "debug");
  CHECK(ok->find("target")->as_string() == "deployment " + std::to_string(id));
  CHECK(ok->find("detail")->as_string() ==
        "graph scan@2; 0 injections; 1 comparators; pairing frame; revision 2");
}

TEST_CASE("a shadow covers one run of its deployment") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  fe_test::publish_control_documents(*plane);
  const std::uint64_t id =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "scan"})"));
  const std::string target = R"({"id": )" + std::to_string(id) + "}";
  const std::string deployment = R"({"deployment": )" + std::to_string(id) + "}";
  const std::string request = R"({"deployment": )" + std::to_string(id) +
                              R"(, "graph": {"graph": "scan"}, "queuePackets": 8})";
  const fe::control::Principal debug = fe_test::as(Role::Debug);
  call(*plane, kAdmin, "deployments.start", target);
  wait_state(*plane, id, fe::RunState::Running);
  call(*plane, kAdmin, "deployments.stop", target);
  wait_state(*plane, id, fe::RunState::Completed);

  // The deployment's run ended: nothing would ever feed the shadow.
  const fe::Result<JsonValue> late =
      fe::control::dispatch(*plane, debug, "shadow.start", parse(request));
  if (late.status().code() == fe::StatusCode::Unimplemented) {
    return;
  }
  CHECK(late.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(fe::control::dispatch(*plane, kAdmin, "shadow.status", parse(deployment)).status().code() ==
        fe::StatusCode::NotFound);

  // A shadow of the next run ends with it.
  call(*plane, kAdmin, "deployments.start", target);
  wait_state(*plane, id, fe::RunState::Running);
  CHECK(call(*plane, debug, "shadow.start", request).find("state")->as_string() == "Running");
  call(*plane, kAdmin, "deployments.stop", target);
  wait_state(*plane, id, fe::RunState::Completed);
  bool finished = false;
  for (int i = 0; i < 5000 && !finished; ++i) {
    finished =
        call(*plane, kAdmin, "shadow.status", deployment).find("state")->as_string() == "Finished";
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  CHECK(finished);
  CHECK(call(*plane, debug, "shadow.stop", deployment).find("state")->as_string() == "Finished");
}

TEST_CASE("The timeline of a recording is paged by cursor and filtered by kind") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-timeline");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.recording_root = dir.file("recordings");
  auto plane = fe_test::make_control(std::move(options));
  fe_test::publish_control_documents(*plane);
  CHECK(fe::control::dispatch(*plane, kAdmin, "recording.timeline", parse("{}")).status().code() !=
        fe::StatusCode::Ok);  // Nothing recorded yet.
  const fe::Result<JsonValue> started = fe::control::dispatch(
      *plane, kAdmin, "recording.start", parse(R"({"directory": "tl", "policy": {"points": [
        {"kind": "Edge", "graph": "scan", "edge": "source.out->sink.in", "level": "HeaderMetadata"},
        {"kind": "Run", "level": "Timeline"}],
        "limits": {"chunkBytes": 4096, "maxTotalBytes": "unbounded"}, "compression": "fe.lz"}})"));
  if (started.status().code() == fe::StatusCode::Unimplemented) {
    return;
  }
  REQUIRE(started.ok());
  // Readable at once, before its first chunk is written: the segment header is on disk.
  const JsonValue fresh = call(*plane, kAdmin, "recording.timeline", R"({"limit": 5})");
  CHECK(fresh.find("recording")->find("active")->as_bool());
  CHECK(fresh.find("recording")->find("format")->as_string() == "1.6");
  // Usually no entries yet; a chunk due after chunk_interval_ns may already hold a few.
  CHECK(fresh.find("entries")->size() <= 5);
  CHECK(fresh.find("complete")->as_bool());
  // A deployment created after the recording started: packets, run states, a config
  // commit at a frame barrier (a Barrier control packet) and an Operation.
  const std::uint64_t id =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "scan"})"));
  const std::string target = R"({"id": )" + std::to_string(id);
  call(*plane, kAdmin, "deployments.start", target + "}");
  wait_state(*plane, id, fe::RunState::Running);
  wait_packets(*plane, id, 5);
  const std::uint64_t epoch = plane->deployment(kAdmin, id)->progress.config_epoch;
  call(*plane, kAdmin, "deployments.config",
       target + R"(, "expectedEpoch": )" + std::to_string(epoch) +
           R"(, "set": {"source": {"gain": 2.0}}, "boundary": "NextFrameBarrier"})");
  call(*plane, kAdmin, "deployments.operation",
       target + R"(, "node": "source", "operation": "reset"})");
  const std::uint64_t after_op = plane->deployment(kAdmin, id)->progress.sink_packets;
  wait_packets(*plane, id, std::max<std::uint64_t>(15, after_op + 5));
  call(*plane, kAdmin, "deployments.stop", target + R"(, "mode": "Immediate"})");
  wait_state(*plane, id, fe::RunState::Cancelled);

  // The active recording can be read while it is written (live run).
  const JsonValue live = call(*plane, kAdmin, "recording.timeline", R"({"limit": 5})");
  CHECK(live.find("recording")->find("active")->as_bool());
  CHECK(live.find("entries")->size() <= 5);
  call(*plane, kAdmin, "recording.stop");

  // Every entry once, in order, across pages of 7.
  const JsonValue first = call(*plane, fe_test::as(Role::ReadOnly), "recording.timeline",
                               R"({"recording": "tl", "limit": 7, "buckets": 40})");
  const JsonValue& header = *first.find("recording");
  CHECK_FALSE(header.find("active")->as_bool());
  CHECK(header.find("name")->as_string() == "tl");
  CHECK(header.find("channels")->size() >= 1);
  // Compressed with fe.lz (format 1.6): the reader knows it without being told.
  CHECK(header.find("format")->as_string() == "1.6");
  REQUIRE(header.find("codecs")->size() == 1);
  CHECK(header.find("codecs")->items()[0].find("name")->as_string() == "fe.lz");
  CHECK(header.find("codecs")->items()[0].find("version")->as_uint() == 1);
  CHECK(header.find("codecs")->items()[0].find("role")->as_string() == "compression");
  const std::uint64_t total = header.find("entries")->as_uint();
  const std::uint64_t packets = header.find("packets")->as_uint();
  REQUIRE(packets > 10);
  REQUIRE(total > packets);
  // The overview: 40 bins whose counts add up to the recording's (rounded per bin).
  const JsonValue& overview = *first.find("overview");
  REQUIRE(overview.find("packets")->size() == 40);
  std::uint64_t binned = 0;
  for (const JsonValue& bin : overview.find("packets")->items()) {
    binned += bin.as_uint();
  }
  CHECK(binned + 40 >= packets);
  CHECK(binned <= packets + 40);
  std::vector<std::uint64_t> sequences;
  std::set<std::string> kinds;
  JsonValue page = first;
  for (int pages = 0;; ++pages) {
    REQUIRE(pages < 10000);
    CHECK(page.find("entries")->size() <= 7);
    for (const JsonValue& entry : page.find("entries")->items()) {
      sequences.push_back(entry.find("sequence")->as_uint());
      kinds.insert(entry.find("kind")->as_string());
      if (entry.find("kind")->as_string() == "packet") {
        const JsonValue& packet = *entry.find("packet");
        CHECK(packet.find("payloadCount") != nullptr);
        CHECK(packet.find("payload") == nullptr);  // Header and metadata only.
        CHECK(packet.find("metadata")->is_object());
      }
    }
    if (page.find("complete")->as_bool()) {
      CHECK(page.find("next")->is_null());
      break;
    }
    page = call(*plane, kAdmin, "recording.timeline",
                R"({"recording": "tl", "limit": 7, "after": )" +
                    std::to_string(page.find("next")->as_uint()) + "}");
  }
  CHECK(sequences.size() == total);
  CHECK(std::adjacent_find(sequences.begin(), sequences.end(),
                           [](std::uint64_t a, std::uint64_t b) { return a >= b; }) ==
        sequences.end());
  for (const char* kind : {"packet", "barrier", "config", "phase", "operation"}) {
    INFO(kind);
    CHECK(kinds.count(kind) == 1);
  }

  // Kind filters: only those kinds; "error" also matches errored entries of other kinds.
  const auto only = [&](const std::string& filter, const std::set<std::string>& allowed) {
    std::size_t count = 0;
    std::uint64_t after = 0;
    for (;;) {
      const JsonValue result = call(*plane, kAdmin, "recording.timeline",
                                    R"({"recording": "tl", "limit": 3, "kinds": )" + filter +
                                        R"(, "after": )" + std::to_string(after) + "}");
      for (const JsonValue& entry : result.find("entries")->items()) {
        const std::string kind = entry.find("kind")->as_string();
        CHECK((allowed.count(kind) == 1 ||
               (allowed.count("error") == 1 && entry.find("error")->as_bool())));
        ++count;
      }
      if (result.find("complete")->as_bool()) {
        return count;
      }
      after = result.find("next")->as_uint();
    }
  };
  CHECK(only(R"(["config"])", {"config"}) >= 1);
  CHECK(only(R"(["barrier", "operation"])", {"barrier", "operation"}) >= 2);
  CHECK(only(R"(["error"])", {"error"}) < total);
  CHECK(only(R"(["packet"])", {"packet"}) <= packets);

  // A time window narrows the page; the cursor past the end is complete.
  const std::int64_t min_ns = header.find("minTimeNs")->as_int();
  const JsonValue window =
      call(*plane, kAdmin, "recording.timeline",
           R"({"recording": "tl", "limit": 1000, "toTimeNs": )" + std::to_string(min_ns) + "}");
  for (const JsonValue& entry : window.find("entries")->items()) {
    CHECK(entry.find("timeNs")->as_int() <= min_ns);
  }
  const JsonValue end = call(*plane, kAdmin, "recording.timeline",
                             R"({"recording": "tl", "after": )" +
                                 std::to_string(header.find("lastSequence")->as_uint()) + "}");
  CHECK(end.find("entries")->size() == 0);
  CHECK(end.find("complete")->as_bool());

  // Bounds: page size, bins, kinds, names (never a path).
  const auto code_of = [&](const std::string& args) {
    return fe::control::dispatch(*plane, kAdmin, "recording.timeline", parse(args)).status().code();
  };
  CHECK(code_of(R"({"recording": "tl", "limit": 0})") == fe::StatusCode::InvalidArgument);
  CHECK(code_of(R"({"recording": "tl", "limit": 1001})") == fe::StatusCode::InvalidArgument);
  CHECK(code_of(R"({"recording": "tl", "limit": 1000})") == fe::StatusCode::Ok);
  CHECK(code_of(R"({"recording": "tl", "buckets": 2001})") == fe::StatusCode::InvalidArgument);
  CHECK(code_of(R"({"recording": "tl", "kinds": ["payload"]})") == fe::StatusCode::InvalidArgument);
  CHECK(code_of(R"({"recording": "../tl"})") == fe::StatusCode::InvalidArgument);
  CHECK(code_of(R"({"recording": "missing"})") == fe::StatusCode::NotFound);
  CHECK(code_of(R"({"recording": "tl", "fromTimeNs": 5, "toTimeNs": 4})") ==
        fe::StatusCode::InvalidArgument);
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

#ifdef FE_HAVE_DEBUG
namespace {

// "c.leak": forwards its input with the device secret in metadata "note" and in the bytes of
// a payload, as a careless node might.
void register_leak_type(fe::NodeRegistry& registry, const fe::BufferPool& pool) {
  fe_test::NodeHooks hooks;
  hooks.process = [pool](fe::ProcessContext& ctx) {
    fe::Packet packet = *ctx.input(0);
    REQUIRE(
        packet.metadata().set_string("note", std::string("key ") + fe_test::kDeviceSecret).ok());
    fe::Result<fe::WritableLease> lease = pool.acquire(64);
    REQUIRE(lease.ok());
    const std::string bytes = std::string("<<") + fe_test::kDeviceSecret + ">>";
    std::memcpy(lease->data(), bytes.data(), bytes.size());
    REQUIRE(
        packet
            .add_payload(
                fe::BufferView::create(std::move(lease).value().publish(), 0, bytes.size()).value())
            .ok());
    const fe::Status status = ctx.emit(0, std::move(packet));
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  };
  fe_test::add_type(registry, fe_test::describe("c.leak", {"in"}, {"out"}), hooks);
}

constexpr const char* kLeakGraph = R"({
  "schemaVersion": 1, "kind": "flowengine.graph", "name": "leaky",
  "nodes": [ {"id": "source", "type": "c.source"}, {"id": "leak", "type": "c.leak"},
             {"id": "sink", "type": "c.sink"} ],
  "edges": [ {"from": "source.out", "to": "leak.in"}, {"from": "leak.out", "to": "sink.in"} ]
})";

std::string hex_of(const std::string& text) {
  constexpr std::string_view kDigits = "0123456789abcdef";
  std::string out;
  for (const char c : text) {
    const auto byte = static_cast<unsigned char>(c);
    out.push_back(kDigits[byte >> 4U]);
    out.push_back(kDigits[byte & 0x0FU]);
  }
  return out;
}

}  // namespace

TEST_CASE("Debug sessions over the Control API: break, wait, inspect redacted, resume, audit") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  const fe::BufferPool pool = fe_test::make_pool(64, 64);
  register_leak_type(registry, pool);
  TempDir dir("fe-control-debug");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.audit_log = dir.file("audit.jsonl");
  auto plane = fe_test::make_control(std::move(options));
  REQUIRE(plane->put_draft(kAdmin, DocumentKind::Graph, "leaky", kLeakGraph).ok());
  REQUIRE(plane->publish(kAdmin, DocumentKind::Graph, "leaky").ok());
  const std::uint64_t id =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "leaky"})"));
  const std::string target = R"({"deployment": )" + std::to_string(id);
  const fe::control::Principal debugger = fe_test::as(Role::Debug);

  const JsonValue opened = call(*plane, debugger, "debug.open", target + "}");
  CHECK(opened.find("open")->as_bool());
  CHECK(opened.find("intrusive")->as_bool());
  const std::uint64_t breakpoint = id_of(
      call(*plane, debugger, "debug.break",
           target + R"(, "kind": "BeforeActivation", "node": "sink", "condition": "frame >= 3"})"));
  call(*plane, kAdmin, "deployments.start", R"({"id": )" + std::to_string(id) + "}");
  const JsonValue waited =
      call(*plane, debugger, "debug.wait", target + R"(, "timeoutNs": 30000000000})");
  const JsonValue* stop = waited.find("stop");
  REQUIRE(stop != nullptr);
  REQUIRE(stop->is_object());
  CHECK(stop->find("node")->as_string() == "sink");
  CHECK(stop->find("point")->as_string() == "BeforeActivation");
  CHECK(stop->find("breakpoint")->as_uint() == breakpoint);
  CHECK(stop->find("packet")->find("frame")->as_uint() == 3);
  const std::uint64_t stop_id = stop->find("id")->as_uint();

  const JsonValue inspection =
      call(*plane, debugger, "debug.inspect",
           target + R"(, "stop": )" + std::to_string(stop_id) + R"(, "maxBytes": 64})");
  const std::string text = fe::text::write_json(inspection);
  CHECK(text.find(fe_test::kDeviceSecret) == std::string::npos);
  CHECK(text.find(hex_of(fe_test::kDeviceSecret)) == std::string::npos);
  const JsonValue& view = inspection.find("bundle")->items().at(0).items().at(0);
  CHECK(view.find("frame")->as_uint() == 3);
  CHECK(view.find("metadata")->find("note")->as_string().find("[REDACTED]") != std::string::npos);
  const JsonValue& payload = view.find("payloads")->items().at(0);
  CHECK(payload.find("readable")->as_bool());
  REQUIRE(payload.find("numaNode") != nullptr);
  CHECK(payload.find("numaNode")->as_int() >= -1);  // -1 when unknown (FR-DATA-012)
  CHECK(payload.find("hex")->as_string().rfind(hex_of("<<"), 0) == 0);  // the rest is redacted

  const JsonValue deployment =
      call(*plane, kAdmin, "deployments.get", R"({"id": )" + std::to_string(id) + "}");
  CHECK(deployment.find("progress")->find("debugTainted")->as_bool());
  CHECK(deployment.find("progress")->find("debugStops")->as_uint() == 1);
  const JsonValue events =
      call(*plane, kAdmin, "events.list", R"({"kinds": ["Debug"], "limit": 100})");
  bool stopped = false;
  bool tainted = false;
  for (const JsonValue& event : events.find("events")->items()) {
    const std::string action = event.find("debug")->find("action")->as_string();
    stopped = stopped || action == "Stopped";
    tainted = tainted || action == "Tainted";
  }
  CHECK(stopped);
  CHECK(tainted);

  call(*plane, debugger, "debug.unbreak",
       target + R"(, "id": )" + std::to_string(breakpoint) + "}");
  call(*plane, debugger, "debug.resume", target + R"(, "stop": )" + std::to_string(stop_id) + "}");
  const JsonValue status = call(*plane, fe_test::as(Role::ReadOnly), "debug.status", target + "}");
  CHECK(status.find("stops")->size() == 0);
  CHECK(status.find("tainted")->as_bool());
  call(*plane, debugger, "debug.close", target + "}");
  CHECK_FALSE(call(*plane, debugger, "debug.status", target + "}").find("open")->as_bool());
  call(*plane, kAdmin, "deployments.stop", R"({"id": )" + std::to_string(id) + "}");
  wait_state(*plane, id, fe::RunState::Completed);

  std::set<std::string> audited;
  for (const JsonValue& line : read_lines(dir.file("audit.jsonl"))) {
    if (line.find("class")->as_string() == "Debug") {
      audited.insert(line.find("action")->as_string());
      CHECK(line.find("principal")->as_string() == "debug");
    }
  }
  CHECK(audited == std::set<std::string>{"debug.open", "debug.break", "debug.inspect",
                                         "debug.unbreak", "debug.resume", "debug.close"});
}

TEST_CASE("Packet intervention over the Control API: replace, duplicate, inject, drop; audited") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-intervene");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.audit_log = dir.file("audit.jsonl");
  auto plane = fe_test::make_control(std::move(options));
  // A deep edge: the held sink's queue never fills during the test.
  REQUIRE(plane
              ->put_draft(kAdmin, DocumentKind::Graph, "deep", R"({
    "schemaVersion": 1, "kind": "flowengine.graph", "name": "deep",
    "nodes": [ {"id": "source", "type": "c.source"}, {"id": "sink", "type": "c.sink"} ],
    "edges": [ {"from": "source.out", "to": "sink.in",
                "options": {"policy": "Block", "maxPackets": 1000000}} ]
  })")
              .ok());
  REQUIRE(plane->publish(kAdmin, DocumentKind::Graph, "deep").ok());
  const std::uint64_t id =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "deep"})"));
  const std::string target = R"({"deployment": )" + std::to_string(id);
  const fe::control::Principal debugger = fe_test::as(Role::Debug);
  call(*plane, debugger, "debug.open", target + "}");
  call(*plane, debugger, "debug.break",
       target + R"(, "kind": "Edge", "edge": "source.out->sink.in", "condition": "frame == 2"})");
  call(*plane, kAdmin, "deployments.start", R"({"id": )" + std::to_string(id) + "}");
  const JsonValue waited =
      call(*plane, debugger, "debug.wait", target + R"(, "timeoutNs": 30000000000})");
  REQUIRE(waited.find("stop")->is_object());
  const std::string stop = std::to_string(waited.find("stop")->find("id")->as_uint());
  const std::string at = target + R"(, "stop": )" + stop;

  call(*plane, debugger, "debug.replace",
       at + R"(, "packet": {"metadata": {"label": "replaced", "n": 2, "ok": true, "gain": 0.5},
                            "payloads": [{"hex": "48690a"}]}})");
  const JsonValue inspection = call(*plane, debugger, "debug.inspect", at + R"(, "maxBytes": 8})");
  const JsonValue& held = *inspection.find("packet");
  CHECK(held.find("frame")->as_uint() == 2);
  CHECK(held.find("metadata")->find("label")->as_string() == "replaced");
  CHECK(held.find("payloads")->items()[0].find("hex")->as_string() == "48690a");
  call(*plane, debugger, "debug.duplicate", at + "}");
  call(*plane, debugger, "debug.inject", at + R"(, "edge": "source.out->sink.in",
                "packet": {"header": {"packetId": 77, "frame": 900}, "payloads": []}})");
  call(*plane, debugger, "debug.drop", at + "}");

  const auto refused = [&](const std::string& command, const std::string& args) {
    return fe::control::dispatch(*plane, debugger, command, parse(args)).status();
  };
  CHECK(refused("debug.drop", at + "}").code() == fe::StatusCode::FailedPrecondition);
  CHECK(refused("debug.inject", at + R"(, "edge": "nope", "packet": {}})").code() ==
        fe::StatusCode::NotFound);
  CHECK(refused("debug.inject", at + R"(, "packet": {}})").code() ==
        fe::StatusCode::InvalidArgument);  // no edge
  for (const char* bad :
       {R"({"payloads": [{"hex": "abc"}]})", R"({"payloads": [{"hex": "zz"}]})",
        R"({"header": {"packetId": -1}})", R"({"header": {"schemaId": 5000000000}})",
        R"({"metadata": {"list": [1]}})", R"({"other": 1})"}) {
    const fe::Status status =
        refused("debug.inject", at + R"(, "edge": "source.out->sink.in", "packet": )" + bad + "}");
    INFO(bad << ": " << status.to_string());
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
  }
  const std::string big(2 * (fe::control::kMaxDebugPacketBytes + 1), 'a');
  CHECK(refused("debug.inject",
                at + R"(, "edge": "source.out->sink.in", "packet": {"payloads": [{"hex": ")" + big +
                    R"("}]}})")
            .code() == fe::StatusCode::InvalidArgument);
  CHECK(
      fe::control::dispatch(*plane, fe_test::as(Role::Operate), "debug.duplicate", parse(at + "}"))
          .status()
          .code() == fe::StatusCode::PermissionDenied);

  const JsonValue events =
      call(*plane, kAdmin, "events.list", R"({"kinds": ["Debug"], "limit": 100})");
  std::vector<std::string> actions;
  for (const JsonValue& event : events.find("events")->items()) {
    const std::string action = event.find("debug")->find("action")->as_string();
    if (action == "Replaced" || action == "Duplicated" || action == "Injected" ||
        action == "Dropped") {
      actions.push_back(action);
    }
  }
  CHECK(actions == std::vector<std::string>{"Replaced", "Duplicated", "Injected", "Dropped"});
  CHECK(call(*plane, debugger, "debug.status", target + "}").find("tainted")->as_bool());
  call(*plane, debugger, "debug.close", target + "}");
  call(*plane, kAdmin, "deployments.stop",
       R"({"id": )" + std::to_string(id) + R"(, "mode": "Immediate"})");

  std::vector<std::string> audited;
  for (const JsonValue& line : read_lines(dir.file("audit.jsonl"))) {
    const std::string action = line.find("action")->as_string();
    if (line.find("class")->as_string() == "Debug" &&
        (action == "debug.replace" || action == "debug.duplicate" || action == "debug.inject" ||
         action == "debug.drop") &&
        line.find("outcome")->as_string() == "Ok") {
      audited.push_back(action);
      CHECK(line.find("detail")->as_string().find("stop " + stop) != std::string::npos);
    }
  }
  CHECK(audited ==
        std::vector<std::string>{"debug.replace", "debug.duplicate", "debug.inject", "debug.drop"});
}

TEST_CASE("Safe mode refuses intrusive debug calls with a clear status; refusals are audited") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-control-safe");
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.audit_log = dir.file("audit.jsonl");
  options.engine.debug.safe_mode = true;
  auto plane = fe_test::make_control(std::move(options));
  fe_test::publish_control_documents(*plane);
  const std::uint64_t id =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "scan"})"));
  const std::string target = R"({"deployment": )" + std::to_string(id);
  const fe::control::Principal debugger = fe_test::as(Role::Debug);

  for (const Role role : {Role::ReadOnly, Role::Operate, Role::Configure, Role::Publish}) {
    CHECK(fe::control::dispatch(*plane, fe_test::as(role), "debug.open", parse(target + "}"))
              .status()
              .code() == fe::StatusCode::PermissionDenied);
  }
  const JsonValue opened = call(*plane, debugger, "debug.open", target + "}");
  CHECK_FALSE(opened.find("intrusive")->as_bool());
  const fe::Result<JsonValue> refused =
      fe::control::dispatch(*plane, debugger, "debug.break",
                            parse(target + R"(, "kind": "BeforeActivation", "node": "sink"})"));
  CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(refused.status().message().find("safe mode") != std::string::npos);
  CHECK(fe::control::dispatch(*plane, debugger, "debug.step",
                              parse(target + R"(, "kind": "Packet"})"))
            .status()
            .code() == fe::StatusCode::FailedPrecondition);
  CHECK(fe::control::dispatch(*plane, debugger, "debug.resume", parse(target + "}"))
            .status()
            .code() == fe::StatusCode::FailedPrecondition);
  // Packet intervention is refused like every intrusive call, and audited.
  for (const auto& call_args :
       {std::pair{"debug.inject", R"(, "edge": "source.out->sink.in", "packet": {}})"},
        std::pair{"debug.replace", R"(, "packet": {}})"}, std::pair{"debug.drop", "}"},
        std::pair{"debug.duplicate", "}"}}) {
    const std::string command = call_args.first;
    const fe::Status status =
        fe::control::dispatch(*plane, debugger, command, parse(target + call_args.second)).status();
    INFO(command << ": " << status.to_string());
    CHECK(status.code() == fe::StatusCode::FailedPrecondition);
    CHECK(status.message().find("safe mode") != std::string::npos);
  }
  // Read-only inspection of a live node stays allowed.
  call(*plane, debugger, "debug.inspect", target + R"(, "node": "sink"})");

  const std::vector<JsonValue> lines = read_lines(dir.file("audit.jsonl"));
  const auto refusal = std::find_if(lines.begin(), lines.end(), [](const JsonValue& line) {
    return line.find("action")->as_string() == "debug.break";
  });
  REQUIRE(refusal != lines.end());
  CHECK(refusal->find("class")->as_string() == "Debug");
  CHECK(refusal->find("outcome")->as_string() == "FailedPrecondition");
  CHECK(refusal->find("detail")->as_string().find("safe mode") != std::string::npos);
  const auto denied = std::count_if(lines.begin(), lines.end(), [](const JsonValue& line) {
    return line.find("class")->as_string() == "Access" &&
           line.find("action")->as_string() == "debug.open";
  });
  CHECK(denied == 4);
  const auto interventions = std::count_if(lines.begin(), lines.end(), [](const JsonValue& line) {
    const std::string action = line.find("action")->as_string();
    return line.find("class")->as_string() == "Debug" &&
           line.find("outcome")->as_string() == "FailedPrecondition" &&
           (action == "debug.inject" || action == "debug.replace" || action == "debug.drop" ||
            action == "debug.duplicate");
  });
  CHECK(interventions == 4);
}

#else  // FE_WITH_DEBUG=OFF

TEST_CASE("FE_WITH_DEBUG=OFF: debug commands report Unimplemented, engine.info the capability") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  fe_test::publish_control_documents(*plane);
  const std::uint64_t id =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "scan"})"));
  const std::string target = R"({"deployment": )" + std::to_string(id) + "}";
  const fe::Result<JsonValue> opened =
      fe::control::dispatch(*plane, kAdmin, "debug.open", parse(target));
  REQUIRE_FALSE(opened.ok());
  CHECK(opened.status().code() == fe::StatusCode::Unimplemented);
  CHECK(opened.status().message().find("FE_WITH_DEBUG=OFF") != std::string::npos);
  const JsonValue info = call(*plane, kAdmin, "engine.info");
  const JsonValue* debugger = info.find("capabilities")->find("debugger");
  REQUIRE(debugger != nullptr);
  CHECK_FALSE(debugger->as_bool());
}

#endif  // FE_HAVE_DEBUG

TEST_CASE("Calls that act on a deployment find it gone once a concurrent delete removed it") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  fe_test::publish_control_documents(*plane);
  const std::uint64_t fresh =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "scan"})"));
  const std::uint64_t debugged =
      id_of(call(*plane, kAdmin, "deployments.create", R"({"graph": "scan"})"));
#ifdef FE_HAVE_DEBUG
  call(*plane, kAdmin, "debug.open", R"({"deployment": )" + std::to_string(debugged) + "}");
#endif
  // The calls below found both deployments before a delete marked them removed (the delete
  // has not erased them from the table yet).
  for (const std::uint64_t id : {fresh, debugged}) {
    REQUIRE(fe::control::detail::ControlPlaneTestAccess::mark_removed(*plane, id).ok());
  }
  const auto gone = [](const fe::Status& status) {
    INFO(status.to_string());
    CHECK(status.code() == fe::StatusCode::NotFound);
  };
  gone(plane->start(kAdmin, fresh, fe::RunMode::ContinuousStream));
  gone(plane->pause(kAdmin, fresh));
  gone(plane->resume(kAdmin, fresh));
  gone(plane->drain(kAdmin, fresh));
  gone(plane->stop(kAdmin, fresh, fe::StopRequest{}));
  fe::ConfigTransaction transaction;
  transaction.set["source"].set("gain", 2.0);
  gone(plane->commit_config(kAdmin, fresh, transaction).status());
  fe::OperationRequest operation;
  operation.node = "source";
  operation.operation = "reset";
  gone(plane->invoke_operation(kAdmin, fresh, operation).status());
  gone(plane->debug_open(kAdmin, {fresh, 0}).status());
#ifdef FE_HAVE_DEBUG
  fe::BreakpointSpec breakpoint;
  breakpoint.kind = fe::BreakpointKind::BeforeActivation;
  breakpoint.node = "sink";
  gone(plane->debug_add_breakpoint(kAdmin, {debugged, 0}, breakpoint).status());
  gone(plane->debug_resume(kAdmin, {debugged, 0}, 0));
#endif

  // Nothing ran, and no session was opened on the removed deployment.
  const fe::Result<fe::control::DeploymentInfo> info = plane->deployment(kAdmin, fresh);
  REQUIRE(info.ok());
  CHECK(info->progress.state == fe::RunState::Idle);
  const fe::Result<fe::control::DebugSessionInfo> session = plane->debug_status(kAdmin, {fresh, 0});
  REQUIRE(session.ok());
  CHECK_FALSE(session->open);
  const fe::Result<std::vector<fe::control::AuditRecord>> records = plane->audit(kAdmin, 0, 10'000);
  REQUIRE(records.ok());
  const auto started = std::find_if(
      records->begin(), records->end(),
      [](const fe::control::AuditRecord& record) { return record.action == "deployments.start"; });
  REQUIRE(started != records->end());
  CHECK(started->outcome == fe::StatusCode::NotFound);
}

TEST_CASE("Node metrics carry the Deadline Hint counters") {
  fe::NodeMetrics node;
  node.id = "late";
  node.deadline.activations = 7;
  node.deadline.misses = 4;
  node.deadline.drops = 2;
  node.deadline.degraded = 1;
  node.deadline.total_lateness_ns = 9'000;
  node.deadline.max_lateness_ns = 5'000;
  const JsonValue json = fe::control::detail::node_metrics_json(node);
  const JsonValue& deadline = *json.find("deadline");
  CHECK(deadline.find("activations")->as_int() == 7);
  CHECK(deadline.find("misses")->as_int() == 4);
  CHECK(deadline.find("drops")->as_int() == 2);
  CHECK(deadline.find("degraded")->as_int() == 1);
  CHECK(deadline.find("totalLatenessNs")->as_int() == 9'000);
  CHECK(deadline.find("maxLatenessNs")->as_int() == 5'000);
}
