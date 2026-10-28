// runs.rerun through the Control API (FR-RUN-008): the round trip, the Run it records, the
// permission, the audit trail and the refusals with their status codes.
#include <algorithm>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/control/commands.h"
#include "flowengine/control/control.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#include "control_support.h"
#include "doctest/doctest.h"

namespace {

using fe::text::DocumentKind;
using fe::text::JsonValue;
using fe_test::kAdmin;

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

fe::StatusCode code_of(fe::control::ControlPlane& plane, const fe::control::Principal& caller,
                       const std::string& command, const std::string& args) {
  return fe::control::dispatch(plane, caller, command, parse(args)).status().code();
}

std::uint64_t id_of(const JsonValue& result) {
  const JsonValue* id = result.find("id");
  REQUIRE(id != nullptr);
  return id->as_uint();
}

// Main and Finalize over the "counting" graph; Main is FiniteBatch, or a stream that runs until
// canceled.
std::string two_phase_plan(const char* name, bool stream) {
  return std::string(R"({"schemaVersion": 1, "kind": "flowengine.runplan", "name": ")") + name +
         R"(", "graphs": [ {"file": "counting.json"})" +
         (stream ? R"(, {"file": "scan.json"})" : "") +
         R"( ],
      "phases": [ {"kind": "Main", "graph": ")" +
         (stream ? "scan" : "counting") + R"(", "options": {"mode": ")" +
         (stream ? "ContinuousStream" : "FiniteBatch") + R"("}},
                  {"kind": "Finalize", "graph": "counting", "options": {"mode": "FiniteBatch"}} ]})";
}

// Input packets of Finalize, and of Main where its graph (counting) takes them.
constexpr const char* kInputs =
    R"({"schemaVersion": 1, "kind": "flowengine.runconfig",
        "inputs": {"Main": {"frames": [{"header": {"sequence": 1}}]},
                   "Finalize": {"frames": [{"header": {"sequence": 2}}]}}})";
constexpr const char* kFinalizeInputs =
    R"({"schemaVersion": 1, "kind": "flowengine.runconfig",
        "inputs": {"Finalize": {"frames": [{"header": {"sequence": 2}}]}}})";

// runs.get `phases` as "<phase>:<graph>" items.
std::vector<std::string> phase_graphs(const JsonValue& info) {
  std::vector<std::string> out;
  for (const JsonValue& phase : info.find("phases")->items()) {
    CHECK(phase.find("graphRevision")->as_uint() > 0);
    out.push_back(phase.find("phase")->as_string() + ":" + phase.find("graph")->as_string());
  }
  return out;
}

std::string with_id(const char* key, std::uint64_t id) {
  return std::string("{\"") + key + "\": " + std::to_string(id);
}

struct Fixture {
  Fixture() {
    fe_test::register_control_types(registry);
    plane = fe_test::make_control(fe_test::control_options(registry));
    fe_test::publish_control_documents(*plane);
    for (const auto& [name, stream] :
         {std::pair{"twophase", false}, std::pair{"streaming", true}}) {
      REQUIRE(
          plane->put_draft(kAdmin, DocumentKind::RunPlan, name, two_phase_plan(name, stream)).ok());
      const fe::Result<std::uint64_t> published =
          plane->publish(kAdmin, DocumentKind::RunPlan, name);
      INFO(published.status().to_string());
      REQUIRE(published.ok());
    }
  }

  std::uint64_t start(const char* plan) {
    const bool stream = std::string(plan) == "streaming";
    return id_of(call(*plane, kAdmin, "runs.start",
                      std::string(R"({"plan": ")") + plan + R"(", "runConfig": )" +
                          (stream ? kFinalizeInputs : kInputs) + "}"));
  }
  JsonValue wait(std::uint64_t run) {
    return call(*plane, kAdmin, "runs.wait", with_id("id", run) + R"(, "timeoutNs": 30000000000})");
  }

  fe::NodeRegistry registry;
  std::unique_ptr<fe::control::ControlPlane> plane;
};

}  // namespace

TEST_CASE("runs.rerun: Finalize of a finished Run runs as a new Run that names its source") {
  Fixture f;
  const std::uint64_t source = f.start("twophase");
  CHECK(f.wait(source).find("outcome")->as_string() == "Succeeded");

  const std::uint64_t rerun = id_of(
      call(*f.plane, kAdmin, "runs.rerun", with_id("run", source) + R"(, "phase": "Finalize"})"));
  CHECK(rerun != source);
  const JsonValue result = f.wait(rerun);
  CHECK(result.find("outcome")->as_string() == "Succeeded");
  const JsonValue& phases = *result.find("phases");
  REQUIRE(phases.size() == 2);
  CHECK(phases.items()[0].find("phase")->as_string() == "Main");
  CHECK(phases.items()[1].find("state")->as_string() == "Succeeded");

  const JsonValue info = call(*f.plane, kAdmin, "runs.get", with_id("id", rerun) + "}");
  CHECK(info.find("rerunOf")->as_uint() == source);
  CHECK(info.find("rerunPhase")->as_string() == "Finalize");
  CHECK(info.find("done")->as_bool());
  const JsonValue original = call(*f.plane, kAdmin, "runs.get", with_id("id", source) + "}");
  CHECK(original.find("rerunOf")->is_null());
  CHECK(original.find("rerunPhase")->is_null());
  CHECK(call(*f.plane, kAdmin, "runs.list").size() == 2);
  // Both name the graphs of the plan's phases; a rerun keeps its source's.
  const std::vector<std::string> graphs{"Main:counting", "Finalize:counting"};
  CHECK(phase_graphs(original) == graphs);
  CHECK(phase_graphs(info) == graphs);

  // A plan without Cleanup has nothing to rerun there; a rerun can be rerun.
  CHECK(code_of(*f.plane, kAdmin, "runs.rerun",
                with_id("run", source) + R"(, "phase": "Cleanup"})") == fe::StatusCode::NotFound);
  const std::uint64_t again = id_of(
      call(*f.plane, kAdmin, "runs.rerun", with_id("run", rerun) + R"(, "phase": "Finalize"})"));
  CHECK(f.wait(again).find("outcome")->as_string() == "Succeeded");
  CHECK(call(*f.plane, kAdmin, "runs.get", with_id("id", again) + "}").find("rerunOf")->as_uint() ==
        rerun);
}

TEST_CASE("runs.rerun: refusals carry their status code") {
  Fixture f;
  const std::uint64_t source = f.start("twophase");
  f.wait(source);

  // Only Finalize and Cleanup, a known phase name, an existing Run.
  CHECK(code_of(*f.plane, kAdmin, "runs.rerun", with_id("run", source) + R"(, "phase": "Main"})") ==
        fe::StatusCode::InvalidArgument);
  CHECK(code_of(*f.plane, kAdmin, "runs.rerun",
                with_id("run", source) + R"(, "phase": "Prepare"})") ==
        fe::StatusCode::InvalidArgument);
  CHECK(
      code_of(*f.plane, kAdmin, "runs.rerun", with_id("run", source) + R"(, "phase": "Later"})") ==
      fe::StatusCode::InvalidArgument);
  CHECK(code_of(*f.plane, kAdmin, "runs.rerun", with_id("run", source) + R"(, "bogus": 1})") ==
        fe::StatusCode::InvalidArgument);
  CHECK(code_of(*f.plane, kAdmin, "runs.rerun", R"({"phase": "Finalize"})") ==
        fe::StatusCode::InvalidArgument);
  CHECK(code_of(*f.plane, kAdmin, "runs.rerun", R"({"run": 987654, "phase": "Finalize"})") ==
        fe::StatusCode::NotFound);

  // A Run that is still running, then one whose Main did not succeed.
  const std::uint64_t streaming = f.start("streaming");
  // A running Run names a graph per phase (here two different ones), in runs.get and snapshot.
  const std::vector<std::string> graphs{"Main:scan", "Finalize:counting"};
  CHECK(phase_graphs(call(*f.plane, kAdmin, "runs.get", with_id("id", streaming) + "}")) == graphs);
  // Kept in a local: a range-for over a member of a temporary reads it after it is destroyed.
  const JsonValue snapshot = call(*f.plane, kAdmin, "snapshot");
  for (const JsonValue& run : snapshot.find("runs")->items()) {
    if (run.find("id")->as_uint() == streaming) {
      CHECK(phase_graphs(run) == graphs);
    }
  }
  const std::string again = with_id("run", streaming) + R"(, "phase": "Finalize"})";
  CHECK(code_of(*f.plane, kAdmin, "runs.rerun", again) == fe::StatusCode::FailedPrecondition);
  call(*f.plane, kAdmin, "runs.cancel", with_id("id", streaming) + "}");
  f.wait(streaming);
  const fe::Result<JsonValue> canceled =
      fe::control::dispatch(*f.plane, kAdmin, "runs.rerun", parse(again));
  CHECK(canceled.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(canceled.status().message().find("Main") != std::string::npos);
  CHECK(call(*f.plane, kAdmin, "runs.list").size() == 2);  // nothing was started
}

TEST_CASE("runs.rerun: needs the operate permission and is audited as RunStart") {
  Fixture f;
  const std::uint64_t source = f.start("twophase");
  f.wait(source);
  const std::string args = with_id("run", source) + R"(, "phase": "Finalize"})";

  CHECK(code_of(*f.plane, fe_test::as(fe::control::Role::ReadOnly), "runs.rerun", args) ==
        fe::StatusCode::PermissionDenied);
  CHECK(code_of(*f.plane, fe_test::as(fe::control::Role::Debug), "runs.rerun", args) ==
        fe::StatusCode::PermissionDenied);
  const std::uint64_t rerun =
      id_of(call(*f.plane, fe_test::as(fe::control::Role::Operate), "runs.rerun", args));
  f.wait(rerun);
  REQUIRE(code_of(*f.plane, kAdmin, "runs.rerun", R"({"run": 987654, "phase": "Cleanup"})") ==
          fe::StatusCode::NotFound);

  const fe::Result<std::vector<fe::control::AuditRecord>> records =
      f.plane->audit(kAdmin, 0, 10'000);
  REQUIRE(records.ok());
  std::size_t started = 0;
  std::size_t refused = 0;
  std::size_t denied = 0;
  for (const fe::control::AuditRecord& record : *records) {
    if (record.action != "runs.rerun") {
      continue;
    }
    if (record.audit_class == fe::control::AuditClass::RunStart) {
      CHECK(record.detail.rfind("rerun of run ", 0) == 0);
      if (record.outcome == fe::StatusCode::Ok) {
        ++started;
      } else {
        ++refused;
      }
    } else if (record.audit_class == fe::control::AuditClass::Access) {
      ++denied;
    }
  }
  CHECK(started == 1);
  CHECK(refused == 1);
  CHECK(denied == 2);
}
