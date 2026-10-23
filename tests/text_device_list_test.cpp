// Prepare-supplied device lists (FR-PREP-005): a Prepare phase lists devices, and the Main
// phase runs its published graph with the named device template expanded once per listed
// device (item keys and parameters only); invalid lists fail Prepare's commit check, and
// without a list Main runs the template's own items.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/phase_context.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "run_support.h"

namespace {

using fe::PhaseKind;
using fe::PhaseState;
using fe::RunOutcome;

using Params = std::map<std::string, fe::ParamValue>;

fe::ParamSpec param(std::string id, fe::ParamType type) {
  fe::ParamSpec spec;
  spec.id = std::move(id);
  spec.type = type;
  return spec;
}

// Node types: "d.prepare" lists `devices` (and registers a rollback counted in `rollbacks`),
// "d.cam" emits one packet naming its node, device and exposure, "d.merge" forwards packets.
struct Fixture {
  std::vector<std::pair<std::string, Params>> devices;
  // Lists of Prepare attempts other than the first (by attempt number), else `devices`.
  std::map<std::uint32_t, std::vector<std::pair<std::string, Params>>> retry_devices;
  // Activations of "d.cam" that fail before the others succeed.
  std::shared_ptr<int> cam_failures = std::make_shared<int>(0);
  std::shared_ptr<int> rollbacks = std::make_shared<int>(0);
  fe::NodeRegistry registry;
  fe_test::ScratchDir dir;
  std::unique_ptr<fe::Engine> engine = fe_test::make_engine(fe_test::artifact_engine(dir));

  Fixture() {
    fe_test::add_step_type(registry, "d.prepare", [this](fe::ProcessContext& ctx) -> fe::Status {
      fe::PhaseContext phase = ctx.phase();
      std::shared_ptr<int> count = rollbacks;
      FE_RETURN_IF_ERROR(phase.register_rollback("release devices", [count] {
        ++*count;
        return fe::Status();
      }));
      const auto retry = retry_devices.find(phase.attempt());
      for (const auto& [key, params] : retry != retry_devices.end() ? retry->second : devices) {
        FE_RETURN_IF_ERROR(phase.add_device(key, params));
      }
      return fe::Status();
    });
    fe::NodeDescriptor cam = fe_test::describe("d.cam", {}, {"out"});
    cam.params = {param("device", fe::ParamType::String), param("exposure", fe::ParamType::Int)};
    fe_test::NodeHooks cam_hooks;
    cam_hooks.process = [failures = cam_failures](fe::ProcessContext& ctx) {
      if (*failures > 0) {
        --*failures;
        return fe::Status(fe::StatusCode::Unavailable, "camera not ready");
      }
      fe::Packet packet;
      const fe::ParamSet& values = ctx.config().values;
      (void)packet.metadata().set_string("node", std::string(ctx.instance_id()));
      (void)packet.metadata().set_string("device", *values.get<std::string>("device"));
      (void)packet.metadata().set_int("exposure", *values.get<std::int64_t>("exposure"));
      const fe::Status status = ctx.emit(0, std::move(packet));
      ctx.source_done();
      return status;
    };
    fe_test::add_type(registry, cam, cam_hooks);
    fe::NodeDescriptor merge = fe_test::describe("d.merge", {"in"}, {"out"});
    merge.inputs[0].fan_in = fe::FanIn::Merge;
    fe_test::NodeHooks merge_hooks;
    merge_hooks.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
    fe_test::add_type(registry, merge, merge_hooks);
  }

  fe::text::LoadOptions load() const {
    fe::text::LoadOptions options;
    options.registry = &registry;
    return options;
  }

  fe::Result<fe::RunPlan> plan(const std::string& json) const {
    return fe::text::load_run_plan(json, load());
  }
};

// Main graph "rig": template "cams" of subgraph "camera" (node "cap", parameters device and
// exposure) with item "doc0", every item feeding "merge", whose output is graph output
// "frames".
const char* const kRigGraph = R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "rig",
  "subgraphs": [{"schemaVersion": 1, "kind": "flowengine.subgraph", "name": "camera",
    "version": 1,
    "nodes": [{"id": "cap", "type": "d.cam"}],
    "outputs": [{"name": "frames", "from": "cap.out"}],
    "params": [{"name": "device", "targets": ["cap.device"], "default": "none"},
               {"name": "exposure", "targets": ["cap.exposure"], "default": 10}]}],
  "nodes": [{"id": "merge", "type": "d.merge"}],
  "instances": [{"id": "cams", "subgraph": "camera", "version": 1,
                 "items": [{"key": "doc0", "params": {"device": "/dev/doc0"}}]}],
  "edges": [{"from": "cams[*].frames", "to": "merge.in"}],
  "outputs": [{"name": "frames", "from": "merge.out"}]})";

const char* const kPrepGraph = R"({"schemaVersion": 1, "kind": "flowengine.graph",
  "name": "prep", "nodes": [{"id": "step", "type": "d.prepare"}]})";

// Plan "scan": Prepare (graph "prep", unless `with_prepare` is false) and Main (graph `rig`)
// with `main_options`.
std::string plan_document(const std::string& main_options, bool with_prepare = true,
                          const std::string& rig = kRigGraph) {
  return std::string(R"({"schemaVersion": 1, "kind": "flowengine.runplan", "name": "scan",
    "graphs": [)") +
         kPrepGraph + ", " + rig + R"(],
    "phases": [)" +
         (with_prepare ? R"({"kind": "Prepare", "graph": "prep"}, )" : "") +
         R"({"kind": "Main", "graph": "rig", "options": )" + main_options + "}]}";
}

const char* const kTemplated = R"({"deviceTemplate": "cams"})";

// "<node> <device> <exposure> epoch <membership epoch>" of every packet of Main's "frames".
std::vector<std::string> frames(const fe::PlanRunResult& result) {
  const fe::PhaseResult* main = result.phase(PhaseKind::Main);
  REQUIRE(main != nullptr);
  std::vector<std::string> out;
  const auto it = main->outputs.find("frames");
  if (it == main->outputs.end()) {
    return out;
  }
  for (const fe::PacketRef& packet : it->second) {
    const fe::Metadata& metadata = packet->metadata();
    out.push_back(*metadata.get<std::string>("node") + " " + *metadata.get<std::string>("device") +
                  " " + std::to_string(*metadata.get<std::int64_t>("exposure")) + " epoch " +
                  std::to_string(packet->header().membership_epoch));
  }
  std::sort(out.begin(), out.end());
  return out;
}

// The inputs of Main's PhaseEntered record.
std::vector<std::string> main_inputs(const fe::PlanRunResult& result) {
  for (const fe::RunEvent& event : result.events) {
    if (event.kind == fe::RunEventKind::PhaseEntered && event.phase == PhaseKind::Main) {
      return event.inputs;
    }
  }
  return {};
}

bool has_input(const std::vector<std::string>& inputs, const std::string& prefix) {
  return std::any_of(inputs.begin(), inputs.end(),
                     [&prefix](const std::string& input) { return input.rfind(prefix, 0) == 0; });
}

}  // namespace

TEST_CASE("a Prepare device list expands Main's device template") {
  Fixture f;
  f.devices = {{"d1", Params{{"device", std::string("/dev/a")}, {"exposure", std::int64_t{5}}}},
               {"d2", Params{}}};
  const fe::Result<fe::RunPlan> plan = f.plan(plan_document(kTemplated));
  REQUIRE_MESSAGE(plan.ok(), plan.status().to_string());
  const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, *plan);
  INFO(result.status.to_string());
  REQUIRE(result.outcome == RunOutcome::Succeeded);
  // The listed devices replace the template's own item; the rest of the graph is unchanged.
  CHECK(frames(result) == std::vector<std::string>{"cams__d1__cap /dev/a 5 epoch 1",
                                                   "cams__d2__cap none 10 epoch 1"});
  REQUIRE(result.prepared != nullptr);
  CHECK(result.prepared->devices == std::vector<std::string>{"d1", "d2"});
  CHECK(result.prepared->device_params.count("d1") == 1);
  CHECK(result.prepared->device_params.count("d2") == 0);
  const std::vector<std::string> inputs = main_inputs(result);
  CHECK(has_input(inputs, "devices cams (2 from Prepare)"));
  CHECK(*f.rollbacks == 0);
  // The published plan is not changed by the Run.
  CHECK(plan->phase(PhaseKind::Main)->graph.find_node("cams__doc0__cap") != nullptr);
  CHECK(plan->phase(PhaseKind::Main)->graph.find_node("cams__d1__cap") == nullptr);
}

TEST_CASE("a template whose subgraph the loader resolved expands too") {
  // The Control API resolves published subgraphs: the graph does not define "camera" inline.
  Fixture f;
  f.devices = {{"d1", Params{{"device", std::string("/dev/a")}}}};
  std::string rig = kRigGraph;
  const std::size_t begin = rig.find(R"("subgraphs": [)");
  const std::size_t end = rig.find(R"("nodes": [{"id": "merge")");
  REQUIRE(begin != std::string::npos);
  REQUIRE(end != std::string::npos);
  const std::size_t open = rig.find('[', begin) + 1;
  const std::string subgraph = rig.substr(open, end - open);
  const std::string definition = subgraph.substr(0, subgraph.rfind(']'));
  rig.erase(begin, end - begin);
  fe::text::LoadOptions options = f.load();
  options.resolve_subgraph = [definition](std::string_view name,
                                          std::uint64_t version) -> fe::Result<std::string> {
    if (name == "camera" && version == 1) {
      return definition;
    }
    return fe::not_found_error("no subgraph " + std::string(name));
  };
  const fe::Result<fe::RunPlan> plan =
      fe::text::load_run_plan(plan_document(kTemplated, true, rig), options);
  REQUIRE_MESSAGE(plan.ok(), plan.status().to_string());
  const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, *plan);
  INFO(result.status.to_string());
  REQUIRE(result.outcome == RunOutcome::Succeeded);
  CHECK(frames(result) == std::vector<std::string>{"cams__d1__cap /dev/a 10 epoch 1"});
}

TEST_CASE("retries keep the device list of the Prepare attempt that committed") {
  Fixture f;
  SUBCASE("a Main retry runs the expanded graph again") {
    f.devices = {{"d1", Params{}}};
    *f.cam_failures = 1;
    const fe::Result<fe::RunPlan> plan =
        f.plan(plan_document(R"({"deviceTemplate": "cams", "maxRetries": 1})"));
    REQUIRE_MESSAGE(plan.ok(), plan.status().to_string());
    const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, *plan);
    INFO(result.status.to_string());
    REQUIRE(result.outcome == RunOutcome::Succeeded);
    CHECK(result.phase(PhaseKind::Main)->attempts == 2);
    CHECK(frames(result) == std::vector<std::string>{"cams__d1__cap none 10 epoch 1"});
  }
  SUBCASE("a Prepare retry with a valid list after an invalid one") {
    f.devices = {{"bad key", Params{}}};
    f.retry_devices[2] = {{"d2", Params{}}};
    const std::string json = plan_document(kTemplated);
    const std::string prepare = R"({"kind": "Prepare", "graph": "prep"})";
    std::string retried = json;
    retried.replace(retried.find(prepare), prepare.size(),
                    R"({"kind": "Prepare", "graph": "prep", "options": {"maxRetries": 1}})");
    const fe::Result<fe::RunPlan> plan = f.plan(retried);
    REQUIRE_MESSAGE(plan.ok(), plan.status().to_string());
    const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, *plan);
    INFO(result.status.to_string());
    REQUIRE(result.outcome == RunOutcome::Succeeded);
    CHECK(result.phase(PhaseKind::Prepare)->attempts == 2);
    CHECK(*f.rollbacks == 1);
    CHECK(frames(result) == std::vector<std::string>{"cams__d2__cap none 10 epoch 1"});
  }
}

TEST_CASE("without a Prepare device list Main runs the template's own items") {
  Fixture f;
  SUBCASE("Prepare lists no device") {
    const fe::Result<fe::RunPlan> plan = f.plan(plan_document(kTemplated));
    REQUIRE_MESSAGE(plan.ok(), plan.status().to_string());
    const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, *plan);
    REQUIRE(result.outcome == RunOutcome::Succeeded);
    CHECK(frames(result) == std::vector<std::string>{"cams__doc0__cap /dev/doc0 10 epoch 1"});
    CHECK_FALSE(has_input(main_inputs(result), "devices "));
  }
  SUBCASE("the plan has no Prepare phase") {
    const fe::Result<fe::RunPlan> plan = f.plan(plan_document(kTemplated, false));
    REQUIRE_MESSAGE(plan.ok(), plan.status().to_string());
    const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, *plan);
    REQUIRE(result.outcome == RunOutcome::Succeeded);
    CHECK(frames(result) == std::vector<std::string>{"cams__doc0__cap /dev/doc0 10 epoch 1"});
  }
  SUBCASE("Main names no device template: Prepare's devices are an inventory only") {
    f.devices = {{"d1", Params{}}};
    const fe::Result<fe::RunPlan> plan = f.plan(plan_document("{}"));
    REQUIRE_MESSAGE(plan.ok(), plan.status().to_string());
    const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, *plan);
    REQUIRE(result.outcome == RunOutcome::Succeeded);
    CHECK(frames(result) == std::vector<std::string>{"cams__doc0__cap /dev/doc0 10 epoch 1"});
    REQUIRE(result.prepared != nullptr);
    CHECK(result.prepared->devices == std::vector<std::string>{"d1"});
  }
}

TEST_CASE("an invalid Prepare device list fails Prepare and rolls it back") {
  Fixture f;
  std::string expected;
  SUBCASE("a key that is not an identifier") {
    f.devices = {{"bad key", Params{}}};
    expected = "item key 'bad key'";
  }
  SUBCASE("a key shaped like JSON content") {
    f.devices = {{R"(x"}, {"id": "evil", "type": "d.cam)", Params{}}};
    expected = "must use letters, digits";
  }
  SUBCASE("a key with the separator") {
    f.devices = {{"a__b", Params{}}};
    expected = "item key 'a__b'";
  }
  SUBCASE("a device listed twice") {
    f.devices = {{"d1", Params{}}, {"d1", Params{}}};
    expected = "duplicate item key 'd1'";
  }
  SUBCASE("a parameter the template does not declare") {
    f.devices = {{"d1", Params{{"type", std::string("d.prepare")}}}};
    expected = "has no parameter 'type'";
  }
  SUBCASE("a parameter of the wrong type") {
    f.devices = {{"d1", Params{{"exposure", std::string("high")}}}};
    expected = "exposure";
  }
  std::string rig = kRigGraph;
  SUBCASE("a list without an item the graph names") {
    // Graph output "first" names item doc0, which the list leaves out.
    const std::string outputs = R"("outputs": [{"name": "frames", "from": "merge.out"}])";
    rig.replace(rig.find(outputs), outputs.size(),
                R"("outputs": [{"name": "frames", "from": "merge.out"},
                               {"name": "first", "from": "cams[doc0].frames"}])");
    f.devices = {{"d1", Params{}}};
    expected = "template 'cams' has no item 'doc0'";
  }
  const fe::Result<fe::RunPlan> plan = f.plan(plan_document(kTemplated, true, rig));
  REQUIRE_MESSAGE(plan.ok(), plan.status().to_string());
  const fe::PlanRunResult result = fe_test::run_to_end(*f.engine, *plan);
  INFO(result.status.to_string());
  CHECK(result.outcome == RunOutcome::PrepareFailed);
  CHECK(result.failed_phase == PhaseKind::Prepare);
  const std::string& message = result.status.message();
  CHECK(message.find("Prepare commit check: phase Main is not deployable: Prepare device list "
                     "for device template 'cams': ") != std::string::npos);
  CHECK(message.find(expected) != std::string::npos);
  CHECK(fe_test::state_of(result, PhaseKind::Prepare) == PhaseState::Failed);
  CHECK(fe_test::state_of(result, PhaseKind::Main) == PhaseState::Skipped);
  CHECK(result.prepared == nullptr);
  CHECK(*f.rollbacks == 1);
  CHECK(fe_test::count_events(result.events, fe::RunEventKind::RolledBack, PhaseKind::Prepare) ==
        1);
}

TEST_CASE("a device template is checked when the plan is built") {
  Fixture f;
  SUBCASE("on a phase other than Main") {
    const std::string json = std::string(R"({"schemaVersion": 1, "kind": "flowengine.runplan",
      "name": "scan", "graphs": [)") +
                             kPrepGraph + ", " + kRigGraph + R"(],
      "phases": [{"kind": "Prepare", "graph": "rig", "options": {"deviceTemplate": "cams"}},
                 {"kind": "Main", "graph": "prep"}]})";
    const fe::Result<fe::RunPlan> plan = f.plan(json);
    CHECK(plan.status().code() == fe::StatusCode::InvalidArgument);
    CHECK(plan.status().message().find("device_template applies to the Main phase only") !=
          std::string::npos);
  }
  SUBCASE("a template the graph does not have") {
    const fe::Result<fe::RunPlan> plan = f.plan(plan_document(R"({"deviceTemplate": "nope"})"));
    CHECK(plan.status().code() == fe::StatusCode::NotFound);
    CHECK(plan.status().message().find("has no device template 'nope'") != std::string::npos);
  }
  SUBCASE("a graph built without a document") {
    fe::GraphBuilder builder("flat", f.registry);
    builder.add_node("cap", "d.cam");
    fe::PhaseOptions options;
    options.device_template = "cams";
    fe::RunPlanBuilder plan("flat");
    plan.set_phase(PhaseKind::Main, fe_test::build(builder), options)
        .set_device_template_expander(fe::text::device_template_expander(f.load()));
    CHECK(plan.build().status().code() == fe::StatusCode::NotFound);
  }
  SUBCASE("a RunPlanBuilder without an expander") {
    const fe::Result<fe::GraphRevision> rig = fe::text::load_graph(kRigGraph, f.load());
    REQUIRE(rig.ok());
    fe::PhaseOptions options;
    options.device_template = "cams";
    fe::RunPlanBuilder plan("rig");
    plan.set_phase(PhaseKind::Main, *rig, options);
    const fe::Result<fe::RunPlan> built = plan.build();
    CHECK(built.status().code() == fe::StatusCode::InvalidArgument);
    CHECK(built.status().message().find("needs a device template expander") != std::string::npos);
    plan.set_device_template_expander(fe::text::device_template_expander(f.load()));
    CHECK(plan.build().ok());
  }
}

TEST_CASE("deviceTemplate round-trips through the Run Plan document") {
  Fixture f;
  const fe::Result<fe::RunPlan> plan = f.plan(plan_document(kTemplated));
  REQUIRE_MESSAGE(plan.ok(), plan.status().to_string());
  CHECK(plan->phase(PhaseKind::Main)->options.device_template == "cams");
  const fe::Result<std::string> saved = fe::text::save_run_plan(*plan);
  REQUIRE(saved.ok());
  CHECK(saved->find(R"("deviceTemplate": "cams")") != std::string::npos);
  const fe::Result<fe::RunPlan> again = fe::text::load_run_plan(*saved, f.load());
  REQUIRE_MESSAGE(again.ok(), again.status().to_string());
  CHECK(fe::text::save_run_plan(*again).value() == *saved);
  // Without the option nothing is written.
  const fe::Result<fe::RunPlan> plain = f.plan(plan_document("{}"));
  REQUIRE(plain.ok());
  CHECK(fe::text::save_run_plan(*plain).value().find("deviceTemplate") == std::string::npos);
}
