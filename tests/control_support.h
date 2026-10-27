// Shared fixtures of the Control API and service tests: node types with a Hot parameter, a
// secret and Operations, and documents that use them.
#pragma once

#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>

#include "flowengine/config.h"
#include "flowengine/control/control.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "doctest/doctest.h"
#include "engine_support.h"

namespace fe_test {

// The value the secret resolver hands out for "device/key"; must never leave the engine.
inline constexpr const char* kDeviceSecret = "device-secret-7f3a9c2e51";

// "c.source": emits a packet per activation (1 ms apart) until stopped; parameters "gain"
// (Hot) and "credential" (sensitive, SecretRef "device/key"), which it logs at start, as a
// careless node might; Operations "reset" (needs "operate") and "calibrate" (needs
// "configure").
class ControlSource final : public fe::Node {
 public:
  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d = describe("c.source", {}, {"out"});
    fe::ParamSpec gain;
    gain.id = "gain";
    gain.type = fe::ParamType::Double;
    gain.default_value = 1.0;
    gain.update_mode = fe::UpdateMode::Hot;
    fe::ParamSpec credential;
    credential.id = "credential";
    credential.type = fe::ParamType::String;
    credential.sensitive = true;
    credential.default_value = fe::SecretRef{"device/key"};
    d.params = {gain, credential};
    fe::OperationDescriptor reset;
    reset.id = "reset";
    reset.permission = "operate";
    fe::OperationDescriptor calibrate;
    calibrate.id = "calibrate";
    calibrate.permission = "configure";
    d.operations = {reset, calibrate};
    return d;
  }

  fe::Status configure(const fe::NodeConfig& config) override {
    const std::string* credential = config.values.get<std::string>("credential");
    credential_ = credential != nullptr ? *credential : std::string();
    return {};
  }
  fe::Status start(fe::LifecycleContext& ctx) override {
    ctx.log(fe::LogLevel::Warn, "connecting with credential " + credential_);
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
    fe::Packet packet;
    packet.header().sequence = next_++;
    const fe::Status status = ctx.emit(0, std::move(packet));
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  }
  fe::Status invoke(fe::OperationContext& ctx) override {
    ctx.set_result("done", true);
    return {};
  }

 private:
  std::string credential_;
  std::uint64_t next_ = 0;
};

inline void register_control_types(fe::NodeRegistry& registry) {
  REQUIRE(registry
              .register_node(ControlSource::descriptor(),
                             [] { return std::unique_ptr<fe::Node>(new ControlSource()); })
              .ok());
  add_type(registry, describe("c.sink", {"in"}, {}), NodeHooks{});
}

inline const char* kControlGraph = R"({
  "schemaVersion": 1, "kind": "flowengine.graph", "name": "scan",
  "nodes": [ {"id": "source", "type": "c.source"}, {"id": "sink", "type": "c.sink"} ],
  "edges": [ {"from": "source.out", "to": "sink.in"} ]
})";

inline const char* kControlPlan = R"({
  "schemaVersion": 1, "kind": "flowengine.runplan", "name": "batch",
  "graphs": [ {"file": "counting.json"} ],
  "phases": [ {"kind": "Main", "graph": "counting", "options": {"mode": "FiniteBatch"}} ]
})";

inline const char* kCountingGraph = R"({
  "schemaVersion": 1, "kind": "flowengine.graph", "name": "counting",
  "nodes": [ {"id": "sink", "type": "c.sink"} ],
  "inputs": [ {"name": "frames", "to": "sink.in"} ]
})";

inline fe::control::ControlOptions control_options(const fe::NodeRegistry& registry) {
  fe::control::ControlOptions options;
  options.registry = &registry;
  options.engine.secret_resolver = [](std::string_view name) -> fe::Result<std::string> {
    if (name == "device/key") {
      return std::string(kDeviceSecret);
    }
    return fe::not_found_error("unknown secret");
  };
  return options;
}

// The smallest recording policy recording.start takes: the default points, an explicit
// unbounded capacity (FR-REC-005).
inline fe::text::JsonValue unbounded_recording_policy() {
  return std::move(fe::text::parse_json(R"({"limits": {"maxTotalBytes": "unbounded"}})")).value();
}

inline fe::control::Principal as(fe::control::Role role) {
  return {std::string(fe::control::role_name(role)), role};
}

inline const fe::control::Principal kAdmin = as(fe::control::Role::Admin);

inline std::unique_ptr<fe::control::ControlPlane> make_control(
    fe::control::ControlOptions options) {
  fe::Result<std::unique_ptr<fe::control::ControlPlane>> plane =
      fe::control::ControlPlane::create(std::move(options));
  INFO(plane.status().to_string());
  REQUIRE(plane.ok());
  return std::move(plane).value();
}

// Puts and publishes the graph documents above.
inline void publish_control_documents(fe::control::ControlPlane& plane) {
  using fe::text::DocumentKind;
  for (const auto& [kind, name, json] :
       {std::tuple{DocumentKind::Graph, "scan", kControlGraph},
        std::tuple{DocumentKind::Graph, "counting", kCountingGraph},
        std::tuple{DocumentKind::RunPlan, "batch", kControlPlan}}) {
    REQUIRE(plane.put_draft(kAdmin, kind, name, json).ok());
    const fe::Result<std::uint64_t> revision = plane.publish(kAdmin, kind, name);
    INFO(revision.status().to_string());
    REQUIRE(revision.ok());
  }
}

}  // namespace fe_test
