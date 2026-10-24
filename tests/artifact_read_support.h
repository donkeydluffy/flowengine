// Helpers for artifact reads across the process and remote boundaries (D8): artifacts
// published by a one-phase Run Plan, and a graph that reads one by handle with the test
// plugin's fe.test.read-artifact (served by a plugin host or a remote host).
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/phase_context.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "run_support.h"
#include "test_support.h"

namespace fe_test {

// `size` bytes that differ from offset to offset (period 251).
inline std::string artifact_content(std::size_t size, unsigned seed = 1) {
  std::string content(size, '\0');
  for (std::size_t i = 0; i < size; ++i) {
    content[i] = static_cast<char>((i * 7 + seed) % 251);
  }
  return content;
}

// Publishes file artifact "file" and memory artifact "blob" with a one-phase Run Plan (Main)
// of `engine`, both with the same policy.
class ArtifactSource {
 public:
  struct Published {
    fe::Artifact file;
    fe::Artifact blob;
  };

  Published publish(fe::Engine& engine, const std::string& content,
                    const fe::ArtifactPolicy& policy,
                    const std::string& blob = "memory artifact bytes") {
    const std::string type = "t.publish." + std::to_string(++plans_);
    add_step_type(registry_, type, [this, content, blob](fe::ProcessContext& ctx) -> fe::Status {
      FE_ASSIGN_OR_RETURN(const std::string path, ctx.phase().create_file_artifact("file"));
      write_file(path, content);
      FE_RETURN_IF_ERROR(ctx.phase().publish_file_artifact("file"));
      fe::BufferHandle buffer = make_filled(pool_, blob.size());
      auto lease = fe::WritableLease::acquire(buffer, fe::WritePolicy::RequireExclusive);
      REQUIRE(lease.ok());
      std::copy(blob.begin(), blob.end(), reinterpret_cast<char*>(lease->data()));
      return ctx.phase().publish_artifact("blob", fe::BufferView(std::move(*lease).publish()));
    });
    fe::PhaseOptions main;
    fe::ArtifactDecl file;
    file.name = "file";
    file.type = "test.data";
    file.storage = fe::StorageDomain::File;
    fe::ArtifactDecl memory = file;
    memory.name = "blob";
    memory.storage = fe::StorageDomain::Memory;
    main.artifacts = {file, memory};
    main.artifact_policies["file"] = policy;
    main.artifact_policies["blob"] = policy;
    fe::RunPlanBuilder builder("publish");
    builder.set_phase(fe::PhaseKind::Main, step_graph(registry_, "m", type), main);
    const fe::PlanRunResult result = run_to_end(engine, build_plan(builder));
    REQUIRE(result.outcome == fe::RunOutcome::Succeeded);
    const auto& artifacts = result.phase(fe::PhaseKind::Main)->artifacts;
    return {artifacts.at("file"), artifacts.at("blob")};
  }

 private:
  fe::NodeRegistry registry_;
  fe::BufferPool pool_ = make_pool(4096, 16);
  int plans_ = 0;
};

// What fe.test.read-artifact emitted for one read.
struct ArtifactRead {
  // The run's status; the fields below are set when it is OK.
  fe::Status status;
  // The status code of the plugin's open or read (FE_STATUS_*) and its message.
  std::int64_t code = -1;
  std::string message;
  std::string content;
  std::int64_t size = 0;
  std::string sha256;
};

inline ArtifactRead read_artifact(const fe::NodeRegistry& registry, fe::Engine& engine,
                                  const std::string& handle, std::int64_t read_bytes = 65536,
                                  std::int64_t delay_ms = 0, bool twice = false) {
  fe::NodeOptions options;
  options.config.set("handle", handle);
  options.config.set("read_bytes", read_bytes);
  options.config.set("delay_ms", delay_ms);
  options.config.set("twice", std::int64_t{twice ? 1 : 0});
  fe::GraphBuilder builder("reader", registry);
  builder.add_node("read", "fe.test.read-artifact", std::move(options))
      .add_input("in", {"read", "in"})
      .add_output("out", {"read", "out"});
  ArtifactRead out;
  auto instance = engine.instantiate(build(builder));
  if (!instance.ok()) {
    out.status = instance.status();
    return out;
  }
  fe::SingleShotRequest request;
  request.inputs["in"].push_back(seq_packet(1));
  auto result = (*instance)->run_single_shot(std::move(request));
  if (!result.ok()) {
    out.status = result.status();
    return out;
  }
  const auto& packets = result->outputs.at("out");
  REQUIRE(packets.size() == 1);
  const fe::Packet& packet = *packets[0];
  out.code = *packet.metadata().get<std::int64_t>("code");
  out.message = *packet.metadata().get<std::string>("message");
  out.size = *packet.metadata().get<std::int64_t>("size");
  out.sha256 = *packet.metadata().get<std::string>("sha256");
  if (packet.payload_count() == 1) {
    const fe::BufferView& view = packet.payload(0);
    out.content.assign(reinterpret_cast<const char*>(view.data()), view.length());
  }
  return out;
}

}  // namespace fe_test
