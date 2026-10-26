// Remote peers through the Control API (C3): a deployment profile published or deployed
// through the Control API connects its remotePeers as `--profile` does
// (ControlOptions::connect_remote_peers), with the permission checks and audit records of
// deployments; the compile report shows the remote boundary; a loader created with the
// plane's engine (ControlOptions::engine_ready) serves artifact reads. The test plugin is served by
// flowengine-remote-host on the loopback interface (FE_REMOTE_HOST_PATH).
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/control/commands.h"
#include "flowengine/control/control.h"
#include "flowengine/engine.h"
#include "flowengine/node_registry.h"
#include "flowengine/plugin/abi.h"
#include "flowengine/remote_node.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#include "artifact_read_support.h"
#include "control_support.h"
#include "doctest/doctest.h"
#include "engine_support.h"
#include "platform/process.h"
#include "remote_support.h"

namespace {

using fe::control::AuditClass;
using fe::control::AuditRecord;
using fe::control::Role;
using fe::text::DocumentKind;
using fe_test::as;
using fe_test::kAdmin;

// What flowengine and flowengine-service do: connect peers not connected yet.
fe::Status connect_specs(fe::RemoteNodeLoader& loader,
                         const std::vector<fe::text::RemotePeerSpec>& peers) {
  for (const fe::text::RemotePeerSpec& peer : peers) {
    if (loader.info(peer.endpoint).ok()) {
      continue;
    }
    fe::RemoteNodeOptions options;
    options.trusted_network = peer.trusted_network;
    options.max_bandwidth_bytes_per_s = peer.max_bandwidth_bytes_per_s;
    const auto connected = loader.connect(peer.endpoint, options);
    if (!connected.ok()) {
      return connected.status();
    }
  }
  return {};
}

std::vector<AuditRecord> audit_of(fe::control::ControlPlane& plane, const std::string& action) {
  const auto records = plane.audit(kAdmin, 0, 10'000);
  REQUIRE(records.ok());
  std::vector<AuditRecord> out;
  std::copy_if(records->begin(), records->end(), std::back_inserter(out),
               [&](const AuditRecord& r) { return r.action == action; });
  return out;
}

std::string lab_profile(const std::string& endpoint) {
  return R"({"schemaVersion": 1, "kind": "flowengine.deployment", "name": "lab",
             "remotePeers": [{"endpoint": ")" +
         endpoint + R"("}]})";
}

constexpr const char* kRemoteGraph = R"({
  "schemaVersion": 1, "kind": "flowengine.graph", "name": "remote",
  "nodes": [ {"id": "source", "type": "c.source"}, {"id": "forward", "type": "fe.test.forward"} ],
  "edges": [ {"from": "source.out", "to": "forward.in"} ],
  "outputs": [ {"name": "out", "from": "forward.out"} ]
})";

}  // namespace

TEST_CASE("A profile published and deployed through the Control API connects its remote peers") {
  // Two sessions: the disconnect below may still be ending on the host when the deployment
  // connects again.
  fe_test::RemoteHost host({"--max-concurrent-sessions", "2"});
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  fe::RemoteNodeLoader loader(registry);
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.connect_remote_peers = [&loader](const std::vector<fe::text::RemotePeerSpec>& peers) {
    return connect_specs(loader, peers);
  };
  auto plane = fe_test::make_control(std::move(options));

  // Publishing the profile connects its peer: its node types become available to graphs.
  REQUIRE(
      plane->put_draft(kAdmin, DocumentKind::Deployment, "lab", lab_profile(host.endpoint())).ok());
  CHECK_FALSE(registry.contains("fe.test.forward"));
  const auto profile = plane->publish(kAdmin, DocumentKind::Deployment, "lab");
  INFO(profile.status().to_string());
  REQUIRE(profile.ok());
  CHECK(registry.contains("fe.test.forward"));
  CHECK(registry.origin("fe.test.forward")->hosting == fe::NodeHosting::RemoteHost);
  const auto published = audit_of(*plane, "documents.publish");
  REQUIRE_FALSE(published.empty());
  CHECK(published.back().detail.find("remote peers " + host.endpoint()) != std::string::npos);

  REQUIRE(plane->put_draft(kAdmin, DocumentKind::Graph, "remote", kRemoteGraph).ok());
  REQUIRE(plane->publish(kAdmin, DocumentKind::Graph, "remote").ok());

  // The compile report shows the remote boundary of the draft with the profile.
  const auto report = fe::control::dispatch(
      *plane, as(Role::ReadOnly), "documents.report",
      *fe::text::parse_json(R"({"kind": "graph", "name": "remote", "profile": "lab"})"));
  INFO(report.status().to_string());
  REQUIRE(report.ok());
  const fe::text::JsonValue& graph = report->find("graphs")->items().at(0);
  REQUIRE(graph.find("boundaries")->size() == 1);
  const fe::text::JsonValue& boundary = graph.find("boundaries")->items()[0];
  CHECK(boundary.find("node")->as_string() == "forward");
  CHECK(boundary.find("hosting")->as_string() == "remote");
  CHECK(boundary.find("location")->as_string() == host.endpoint());
  CHECK(boundary.find("network")->as_string() == "loopback");

  // Deploying needs the publish permission: refused before anything connects, and audited.
  fe::control::DeployRequest request;
  request.graph = "remote";
  request.profile = "lab";
  const auto refused = plane->deploy(as(Role::Operate), request);
  CHECK(refused.status().code() == fe::StatusCode::PermissionDenied);
  const auto denied = audit_of(*plane, "deployments.create");
  REQUIRE(denied.size() == 1);
  CHECK(denied[0].audit_class == AuditClass::Access);
  CHECK(denied[0].outcome == fe::StatusCode::PermissionDenied);

  // A peer that went away is connected again by the deployment; the graph runs.
  REQUIRE(loader.disconnect(host.endpoint()).ok());
  CHECK_FALSE(registry.contains("fe.test.forward"));
  const auto deployed = plane->deploy(as(Role::Publish), request);
  INFO(deployed.status().to_string());
  REQUIRE(deployed.ok());
  const auto created = audit_of(*plane, "deployments.create");
  REQUIRE(created.size() == 2);
  CHECK(created[1].audit_class == AuditClass::Publish);
  CHECK(created[1].outcome == fe::StatusCode::Ok);
  CHECK(created[1].detail.find("remote peers " + host.endpoint()) != std::string::npos);
  REQUIRE(plane->start(kAdmin, *deployed, fe::RunMode::ContinuousStream).ok());
  REQUIRE(fe_test::eventually([&] {
    const auto info = plane->deployment(kAdmin, *deployed);
    const auto out = info->outputs.find("out");
    return out != info->outputs.end() && out->second >= 5;
  }));

  // deployments.metrics carries the transport of the remote node's session (E5, FR-OBS-006),
  // on both of its connections; a local node has none.
  const auto metrics =
      fe::control::dispatch(*plane, kAdmin, "deployments.metrics",
                            *fe::text::parse_json(R"({"id": )" + std::to_string(*deployed) + "}"));
  INFO(metrics.status().to_string());
  REQUIRE(metrics.ok());
  const fe::text::JsonValue* remote_node = nullptr;
  for (const fe::text::JsonValue& node : metrics->find("nodes")->items()) {
    if (node.find("id")->as_string() == "forward") {
      remote_node = &node;
    } else {
      CHECK(node.find("transport") == nullptr);
    }
  }
  REQUIRE(remote_node != nullptr);
  const fe::text::JsonValue* transport = remote_node->find("transport");
  REQUIRE(transport != nullptr);
  for (const char* connection : {"control", "data"}) {
    CAPTURE(connection);
    const fe::text::JsonValue* channel = transport->find(connection);
    REQUIRE(channel != nullptr);
    CHECK(channel->find("bytesSent")->as_int() > 0);
    CHECK(channel->find("bytesReceived")->as_int() > 0);
    CHECK(channel->find("framesSent")->as_int() > 0);
    CHECK(channel->find("rtt")->find("known") != nullptr);
    CHECK(channel->find("serializeNs") != nullptr);
    CHECK(channel->find("deserializeAvgNs") != nullptr);
  }
  // The activations travel on the data connection: their packets cost serialization time.
  CHECK(transport->find("data")->find("framesSent")->as_int() >= 5);
  CHECK(transport->find("data")->find("serializeNs")->as_int() > 0);
  CHECK(transport->find("data")->find("deserializeNs")->as_int() > 0);

  fe::StopRequest stop;
  stop.mode = fe::StopMode::Immediate;
  REQUIRE(plane->stop(kAdmin, *deployed, stop).ok());
  REQUIRE(plane->undeploy(kAdmin, *deployed).ok());
}

TEST_CASE("A profile with remote peers needs a program that can connect them") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  REQUIRE(
      plane->put_draft(kAdmin, DocumentKind::Deployment, "lab", lab_profile("127.0.0.1:7")).ok());
  const auto published = plane->publish(kAdmin, DocumentKind::Deployment, "lab");
  CHECK(published.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(published.status().message().find("cannot connect them") != std::string::npos);
  const auto records = audit_of(*plane, "documents.publish");
  REQUIRE(records.size() == 1);
  CHECK(records[0].outcome == fe::StatusCode::FailedPrecondition);
  CHECK(records[0].detail.find("remote peers 127.0.0.1:7") != std::string::npos);
}

TEST_CASE("A stored profile connects its remote peers when the control plane starts") {
  fe_test::RemoteHost host({"--max-concurrent-sessions", "2"});
  const std::filesystem::path dir =
      std::filesystem::temp_directory_path() /
      ("fe-remote-control-" + std::to_string(fe::platform::current_process_id()));
  std::filesystem::remove_all(dir);
  const auto start = [&](fe::NodeRegistry& registry, fe::RemoteNodeLoader& loader) {
    fe::control::ControlOptions options = fe_test::control_options(registry);
    options.repository_directory = dir.string();
    options.connect_remote_peers = [&loader](const std::vector<fe::text::RemotePeerSpec>& peers) {
      return connect_specs(loader, peers);
    };
    return fe_test::make_control(std::move(options));
  };
  {
    fe::NodeRegistry registry;
    fe::RemoteNodeLoader loader(registry);
    auto plane = start(registry, loader);
    REQUIRE(plane->put_draft(kAdmin, DocumentKind::Deployment, "lab", lab_profile(host.endpoint()))
                .ok());
    REQUIRE(plane->publish(kAdmin, DocumentKind::Deployment, "lab").ok());
  }
  // A restarted program: the profile in the repository connects its peer again.
  fe::NodeRegistry registry;
  fe::RemoteNodeLoader loader(registry);
  auto plane = start(registry, loader);
  CHECK(registry.contains("fe.test.forward"));
  plane.reset();
  std::filesystem::remove_all(dir);
}

TEST_CASE("A loader created with the plane's engine lets remote peers read its artifacts") {
  // What flowengine-service does (D8): its RemoteNodeLoader is created once the engine exists
  // (ControlOptions::engine_ready), before any peer connects.
  fe_test::RemoteHost host;
  fe_test::ScratchDir dir;
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  std::unique_ptr<fe::RemoteNodeLoader> loader;
  fe::Engine* engine = nullptr;
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.engine.artifact_directory = dir.path();
  options.engine_ready = [&](fe::Engine& ready) {
    engine = &ready;
    loader = std::make_unique<fe::RemoteNodeLoader>(registry, &ready);
    return fe::Status();
  };
  options.connect_remote_peers = [&loader](const std::vector<fe::text::RemotePeerSpec>& peers) {
    return connect_specs(*loader, peers);
  };
  auto plane = fe_test::make_control(std::move(options));
  REQUIRE(engine != nullptr);
  REQUIRE(
      plane->put_draft(kAdmin, DocumentKind::Deployment, "lab", lab_profile(host.endpoint())).ok());
  REQUIRE(plane->publish(kAdmin, DocumentKind::Deployment, "lab").ok());
  const auto peer = loader->info(host.endpoint());
  REQUIRE(peer.ok());
  CHECK(std::find(peer->capabilities.begin(), peer->capabilities.end(), "artifact-read") !=
        peer->capabilities.end());

  fe_test::ArtifactSource source;
  fe::ArtifactPolicy policy;
  policy.remote_readable = true;
  policy.shareable_across_runs = true;
  const std::string content = fe_test::artifact_content(300'000);
  const auto published = source.publish(*engine, content, policy);
  const fe_test::ArtifactRead read = fe_test::read_artifact(
      registry, *engine, engine->artifacts().handle(published.file.info().id), 100'000);
  INFO(read.status.to_string());
  INFO(host.errors());
  REQUIRE(read.status.ok());
  INFO(read.message);
  CHECK(read.code == FE_STATUS_OK);
  CHECK(read.content == content);
  plane.reset();
}

#ifdef FE_CLI_PATH
TEST_CASE("Remote peers of flowengine run read the artifacts of its engine") {
  // flowengine run creates its RemoteNodeLoader with the engine too, so the remote node's
  // artifact read reaches the engine, which answers NotFound for a handle of another engine
  // (no node of the CLI publishes an artifact to read). With a loader created without the
  // engine, the read is Unimplemented ("the engine does not serve artifact reads").
  fe_test::RemoteHost host;
  fe_test::ScratchDir dir;
  const auto write = [&dir](const char* name, const std::string& content) {
    const std::string path = (std::filesystem::path(dir.path()) / name).string();
    std::ofstream(path) << content;
    return path;
  };
  const std::string profile = write("lab.json", lab_profile(host.endpoint()));
  write("reader.json", R"({
    "schemaVersion": 1, "kind": "flowengine.graph", "name": "reader",
    "nodes": [ {"id": "source", "type": "fe.test.produce", "config": {"count": 1}},
               {"id": "read", "type": "fe.test.read-artifact",
                "config": {"handle": "artifact://local/1"}} ],
    "edges": [ {"from": "source.out", "to": "read.in"} ],
    "outputs": [ {"name": "out", "from": "read.out"} ]
  })");
  const std::string plan = write("plan.json", R"({
    "schemaVersion": 1, "kind": "flowengine.runplan", "name": "reader_plan",
    "graphs": [ {"file": "reader.json"} ],
    "phases": [ {"kind": "Main", "graph": "reader", "options": {"mode": "FiniteBatch"}} ]
  })");
  fe::platform::SpawnOptions spawn;
  spawn.executable = FE_CLI_PATH;
  spawn.args = {"run", plan, "--profile", profile, "--format", "json"};
  auto cli = fe::platform::ChildProcess::spawn(spawn);
  REQUIRE(cli.ok());
  std::string out;
  for (;;) {
    char buffer[4096];
    const auto n = cli->stdout_pipe().read_some(buffer, sizeof(buffer));
    if (!n.ok() || *n == 0) {
      break;
    }
    out.append(buffer, *n);
  }
  const auto exited = cli->wait(-1);
  INFO(out);
  INFO(host.errors());
  REQUIRE(exited.ok());
  CHECK(exited->code == 0);
  const auto json = fe::text::parse_json(out);
  REQUIRE(json.ok());
  const fe::text::JsonValue* phases = json->find("phases");
  REQUIRE(phases != nullptr);
  REQUIRE(phases->size() == 1);
  const fe::text::JsonValue* packets = phases->items()[0].find("outputs")->find("out");
  REQUIRE(packets != nullptr);
  REQUIRE(packets->size() == 1);
  const fe::text::JsonValue* metadata = packets->items()[0].find("metadata");
  REQUIRE(metadata != nullptr);
  CHECK(metadata->find("code")->as_int() == FE_STATUS_NOT_FOUND);
  CHECK(metadata->find("message")->as_string().find("not this engine") != std::string::npos);
}
#endif

TEST_CASE("An engine_ready error fails the control plane's creation") {
  fe::NodeRegistry registry;
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.engine_ready = [](fe::Engine&) {
    return fe::Status(fe::StatusCode::Unavailable, "peer down");
  };
  const auto plane = fe::control::ControlPlane::create(std::move(options));
  CHECK(plane.status().code() == fe::StatusCode::Unavailable);
  CHECK(plane.status().message() == "peer down");
}
