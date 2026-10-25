// Artifact reads across the process boundary (D8, FR-ART-005): a process plugin reads a
// committed artifact by its handle through its data channel, in chunks with read-ahead credit,
// and verifies the checksums; the engine refuses what the policy or the Run does not allow;
// a host or engine without the capability bit keeps working; a host killed in the middle of a
// transfer fails the run.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/phase_context.h"
#include "flowengine/plugin/abi.h"
#include "flowengine/process_plugin.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "artifact_read_support.h"
#include "doctest/doctest.h"
#include "engine_support.h"
#include "process_support.h"
#include "run_support.h"
#include "test_support.h"

#ifndef _WIN32
#include <signal.h>
#include <sys/types.h>
#endif

namespace {

using fe_test::ArtifactRead;
using fe_test::ArtifactSource;

fe::ArtifactPolicy readable(bool shareable = true) {
  fe::ArtifactPolicy policy;
  policy.remote_readable = true;
  policy.shareable_across_runs = shareable;
  return policy;
}

bool has_capability(const fe::ProcessPluginInfo& info, const char* capability) {
  return std::find(info.capabilities.begin(), info.capabilities.end(), capability) !=
         info.capabilities.end();
}

// Selects the misbehaviour of the fake plugin host (tests/plugins/bad_host.cpp).
void bad_host_mode(const char* mode) {
#ifdef _WIN32
  _putenv_s("FE_BAD_HOST_MODE", mode);
#else
  setenv("FE_BAD_HOST_MODE", mode, 1);  // NOLINT(concurrency-mt-unsafe): tests are serial.
#endif
}

}  // namespace

TEST_CASE("A process plugin reads file and memory artifacts by handle, in chunks") {
  fe_test::ScratchDir dir;
  auto engine = fe_test::make_engine(fe_test::artifact_engine(dir));
  ArtifactSource source;
  // Larger than several reads (kArtifactReadMax) and not a multiple of the plugin's reads.
  const std::string content = fe_test::artifact_content((std::size_t{1} << 20U) + 12345);
  const auto published = source.publish(*engine, content, readable());
  const fe::ArtifactCatalog catalog = engine->artifacts();
  CHECK(catalog.engine_id() == fe::kDefaultEngineId);
  fe::ProcessPluginOptions options = fe_test::process_options();
  // Smaller writes than reads: each chunk crosses in several writes.
  options.chunk_bytes = std::size_t{16} << 10U;
  fe_test::ProcessPlugins plugins(options, engine.get());
  CHECK(has_capability(plugins.info, "artifact-read"));

  const fe::ArtifactInfo& file = published.file.info();
  const std::string handle = catalog.handle(file.id);
  CHECK(handle == "artifact://local/" + std::to_string(file.id));
  const ArtifactRead read = fe_test::read_artifact(plugins.registry, *engine, handle, 100'000);
  INFO(read.status.to_string());
  REQUIRE(read.status.ok());
  INFO(read.message);
  CHECK(read.code == FE_STATUS_OK);
  CHECK(read.size == static_cast<std::int64_t>(content.size()));
  CHECK(read.content == content);
  // The host verified the content against the SHA-256 it was given (DataLoss otherwise).
  CHECK(read.sha256 == file.sha256);
  // Two readers of one activation, interleaved, share its read-ahead credit.
  const ArtifactRead both =
      fe_test::read_artifact(plugins.registry, *engine, handle, 600'000, 0, true);
  REQUIRE(both.status.ok());
  INFO(both.message);
  CHECK(both.code == FE_STATUS_OK);
  CHECK(both.content == content);

  const fe::ArtifactInfo& blob = published.blob.info();
  const ArtifactRead memory =
      fe_test::read_artifact(plugins.registry, *engine, catalog.handle(blob.id), 5);
  REQUIRE(memory.status.ok());
  INFO(memory.message);
  CHECK(memory.code == FE_STATUS_OK);
  CHECK(memory.content == "memory artifact bytes");
  CHECK(memory.sha256.empty());

  // An empty file.
  const auto empty = source.publish(*engine, "", readable());
  const ArtifactRead nothing =
      fe_test::read_artifact(plugins.registry, *engine, catalog.handle(empty.file.info().id));
  REQUIRE(nothing.status.ok());
  INFO(nothing.message);
  CHECK(nothing.code == FE_STATUS_OK);
  CHECK(nothing.content.empty());
}

TEST_CASE("The engine reads only what the policy and the Run allow") {
  fe_test::ScratchDir dir;
  fe::EngineOptions engine_options = fe_test::artifact_engine(dir);
  engine_options.engine_id = "engine-a";
  auto engine = fe_test::make_engine(engine_options);
  ArtifactSource source;
  fe::ArtifactPolicy local;  // not remote_readable
  local.shareable_across_runs = true;
  const auto hidden = source.publish(*engine, "local only", local);
  const auto run_scoped = source.publish(*engine, "this Run only", readable(false));
  fe_test::ProcessPlugins plugins(fe_test::process_options(), engine.get());
  const fe::ArtifactCatalog catalog = engine->artifacts();
  CHECK(catalog.handle(7) == "artifact://engine-a/7");

  const auto code_of = [&](const std::string& handle) {
    const ArtifactRead read = fe_test::read_artifact(plugins.registry, *engine, handle);
    INFO(read.status.to_string());
    REQUIRE(read.status.ok());
    INFO(read.message);
    CHECK(read.message.find(dir.path()) == std::string::npos);
    return read.code;
  };
  CHECK(code_of(catalog.handle(hidden.file.info().id)) == FE_STATUS_PERMISSION_DENIED);
  // Outside of a Run only artifacts shareable across Runs are visible.
  CHECK(code_of(catalog.handle(run_scoped.file.info().id)) == FE_STATUS_PERMISSION_DENIED);
  CHECK(code_of(catalog.handle(999)) == FE_STATUS_NOT_FOUND);
  CHECK(code_of("artifact://engine-b/" + std::to_string(run_scoped.file.info().id)) ==
        FE_STATUS_NOT_FOUND);
  CHECK(code_of("artifact://engine-a/x") == FE_STATUS_INVALID_ARGUMENT);
  CHECK(code_of("/tmp/file") == FE_STATUS_INVALID_ARGUMENT);

  // Within its Run: Finalize reads the artifact Main committed, through a handle it gets from
  // the catalog.
  fe::NodeRegistry& registry = plugins.registry;
  fe_test::add_emitter_type(registry, "t.handle", [&catalog](fe::ProcessContext& ctx) {
    std::uint64_t id = 0;
    for (const fe::ArtifactInfo& info : catalog.list()) {
      if (info.run_id == ctx.phase().run_id() && info.name == "file") {
        id = info.id;
      }
    }
    fe::Packet packet;
    REQUIRE(packet.metadata().set_string("handle", catalog.handle(id)).ok());
    return ctx.emit(0, std::make_shared<const fe::Packet>(std::move(packet)));
  });
  fe_test::Recorder<std::string> seen;
  fe_test::NodeHooks hooks;
  hooks.process = [&seen](fe::ProcessContext& ctx) {
    for (std::size_t i = 0; i < ctx.input_count(0); ++i) {
      const fe::Packet& packet = *ctx.input(0, i);
      const std::int64_t code = *packet.metadata().get<std::int64_t>("code");
      const fe::BufferView view =
          packet.payload_count() == 1 ? packet.payload(0) : fe::BufferView();
      seen.add(std::to_string(code) + ":" +
               std::string(reinterpret_cast<const char*>(view.data()), view.length()) +
               *packet.metadata().get<std::string>("message"));
    }
    return fe::Status();
  };
  fe_test::add_type(registry, fe_test::describe("t.record", {"in"}, {}), hooks);
  fe::GraphBuilder finalize("finalize", registry);
  finalize.add_node("handle", "t.handle")
      .add_node("read", "fe.test.read-artifact")
      .add_node("record", "t.record")
      .connect({"handle", "out"}, {"read", "in"})
      .connect({"read", "out"}, {"record", "in"});
  fe_test::add_step_type(registry, "t.produce", [](fe::ProcessContext& ctx) -> fe::Status {
    FE_ASSIGN_OR_RETURN(const std::string path, ctx.phase().create_file_artifact("file"));
    fe_test::write_file(path, "same Run");
    return ctx.phase().publish_file_artifact("file");
  });
  fe::PhaseOptions main;
  fe::ArtifactDecl decl;
  decl.name = "file";
  decl.type = "test.data";
  decl.storage = fe::StorageDomain::File;
  main.artifacts = {decl};
  main.artifact_policies["file"] = readable(false);
  fe::RunPlanBuilder plan("same-run");
  plan.set_phase(fe::PhaseKind::Main, fe_test::step_graph(registry, "m", "t.produce"), main);
  plan.set_phase(fe::PhaseKind::Finalize, fe_test::build(finalize));
  const fe::PlanRunResult result = fe_test::run_to_end(*engine, fe_test::build_plan(plan));
  INFO(result.status.to_string());
  CHECK(result.outcome == fe::RunOutcome::Succeeded);
  CHECK(seen.values() == std::vector<std::string>{"0:same Run"});
}

TEST_CASE("A file that changed after its commit fails the read with DataLoss") {
  fe_test::ScratchDir dir;
  auto engine = fe_test::make_engine(fe_test::artifact_engine(dir));
  ArtifactSource source;
  const std::string content = fe_test::artifact_content(300'000);
  const auto published = source.publish(*engine, content, readable());
  std::string changed = content;
  changed[changed.size() / 2] = static_cast<char>(changed[changed.size() / 2] ^ 0x5A);
  fe_test::write_file(published.file.info().uri, changed);
  fe_test::ProcessPlugins plugins(fe_test::process_options(), engine.get());
  const ArtifactRead read = fe_test::read_artifact(
      plugins.registry, *engine, engine->artifacts().handle(published.file.info().id));
  REQUIRE(read.status.ok());
  INFO(read.message);
  CHECK(read.code == FE_STATUS_DATA_LOSS);
  CHECK(read.message.find("checksum") != std::string::npos);
}

TEST_CASE("Without an engine to serve them, a plugin's artifact reads are Unimplemented") {
  fe_test::ScratchDir dir;
  auto engine = fe_test::make_engine(fe_test::artifact_engine(dir));
  ArtifactSource source;
  const auto published = source.publish(*engine, "content", readable());
  // The loader has no engine: the engine side does not offer the capability bit.
  fe_test::ProcessPlugins plugins(fe_test::process_options());
  CHECK_FALSE(has_capability(plugins.info, "artifact-read"));
  const ArtifactRead read = fe_test::read_artifact(
      plugins.registry, *engine, engine->artifacts().handle(published.file.info().id));
  REQUIRE(read.status.ok());
  INFO(read.message);
  CHECK(read.code == FE_STATUS_UNIMPLEMENTED);
  CHECK(read.message.find("does not serve artifact reads") != std::string::npos);
}

TEST_CASE("A plugin host without the artifact capability still runs graphs") {
  fe_test::ScratchDir dir;
  auto engine = fe_test::make_engine(fe_test::artifact_engine(dir));
  // The engine offers the bit; the fake host (tests/plugins/bad_host.cpp, current protocol
  // without the bit, or protocol version 1 without any transport field) does not.
  for (const char* mode : {"", "old"}) {
    CAPTURE(mode);
    bad_host_mode(mode);
    fe::ProcessPluginOptions options = fe_test::process_options();
    options.host_executable = FE_BAD_HOST_PATH;
    // A sandbox build would sandbox the untrusted plugin, which this host cannot (D13).
    options.sandbox.on_unsupported = fe::SandboxFailurePolicy::Degrade;
    fe_test::ProcessPlugins plugins(options, engine.get());
    CHECK_FALSE(has_capability(plugins.info, "artifact-read"));
    fe::GraphBuilder builder("bad", plugins.registry);
    builder.add_node("forward", "fe.bad.forward")
        .add_input("in", {"forward", "in"})
        .add_output("out", {"forward", "out"});
    auto instance = engine->instantiate(fe_test::build(builder));
    REQUIRE(instance.ok());
    fe::SingleShotRequest request;
    request.inputs["in"].push_back(fe_test::seq_packet(1));
    const auto result = (*instance)->run_single_shot(std::move(request));
    INFO(result.status().to_string());
    CHECK(result.ok());
  }
  bad_host_mode("");
}

#ifndef _WIN32
TEST_CASE("A plugin host killed in the middle of a transfer fails the run with its loss") {
  fe_test::ScratchDir dir;
  fe_test::CapturingLogSink logs;
  fe::EngineOptions engine_options = fe_test::artifact_engine(dir);
  engine_options.hooks.log_sink = &logs;
  auto engine = fe_test::make_engine(engine_options);
  ArtifactSource source;
  const auto published =
      source.publish(*engine, fe_test::artifact_content(std::size_t{1} << 20U), readable());
  fe_test::ProcessPlugins plugins(fe_test::process_options(), engine.get());
  std::atomic<bool> done{false};
  std::thread killer([&] {
    // Killed once the plugin has read part of the content.
    while (!done.load()) {
      const std::vector<std::string> lines = logs.messages();
      if (std::any_of(lines.begin(), lines.end(),
                      [](const std::string& line) { return line.rfind("read ", 0) == 0; })) {
        kill(static_cast<pid_t>(plugins.info.pid), SIGKILL);
        return;
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(5));
    }
  });
  const auto started = std::chrono::steady_clock::now();
  const ArtifactRead read = fe_test::read_artifact(
      plugins.registry, *engine, engine->artifacts().handle(published.file.info().id), 4096, 20);
  done.store(true);
  killer.join();
  INFO(read.status.to_string());
  CHECK(read.status.code() == fe::StatusCode::Unavailable);
  CHECK(read.status.message().find("SIGKILL") != std::string::npos);
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(20));
  // The catalog keeps the artifact.
  CHECK(engine->artifacts().find(published.file.info().id).ok());
}
#endif
