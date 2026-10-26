// Process plugins (PRD §15.3, acceptance §24.1 #13): the test plugin's node types run in a
// plugin host process and behave like the same types loaded into the engine, over the
// copy-based IPC baseline: SingleShot, FiniteBatch and ContinuousStream runs, Input Groups,
// operations, parameter validation, config transactions, checkpoint/restore, cancellation
// and backpressure across the boundary, the handshake, and the failure policies when the
// host dies.
#include "flowengine/process_plugin.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/copy_stats.h"
#include "flowengine/cpu.h"
#include "flowengine/device_backend.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/input_group.h"
#include "flowengine/node_registry.h"
#include "flowengine/node_test_harness.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/plugin_loader.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "process_support.h"
#include "stream_support.h"
#include "test_support.h"

#ifndef _WIN32
#include <signal.h>
#include <sys/types.h>
#endif

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;

fe::NodeOptions with_config(const std::string& id, std::int64_t value) {
  fe::NodeOptions options;
  options.config.set(id, value);
  return options;
}

std::int64_t metadata_int(const fe::Packet& packet, const char* key) {
  const auto* value = packet.metadata().get<std::int64_t>(key);
  REQUIRE(value != nullptr);
  return *value;
}

fe::OperationRecord invoke(fe::GraphInstance& instance, const std::string& node,
                           const std::string& operation, fe::ParamSet args = {}) {
  fe::OperationRequest request;
  request.node = node;
  request.operation = operation;
  request.args = std::move(args);
  auto record = instance.invoke_operation(request);
  INFO(record.status().to_string());
  REQUIRE(record.ok());
  return std::move(record).value();
}

// The SingleShot graph counter(scale 2) -> annotate on three 4 KiB packets; the outputs
// sorted by sequence (annotate is Reentrant).
fe::Result<fe::SingleShotResult> run_counter_annotate(fe::NodeRegistry& registry,
                                                      const fe::BufferPool& pool) {
  fe::GraphBuilder builder("single", registry);
  builder.add_node("counter", "fe.test.counter", with_config("scale", 2))
      .add_node("annotate", "fe.test.annotate")
      .add_input("in", {"counter", "in"})
      .connect({"counter", "out"}, {"annotate", "in"})
      .add_output("out", {"annotate", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  if (!instance.ok()) {
    return instance.status();
  }
  fe::SingleShotRequest request;
  for (std::uint64_t i = 0; i < 3; ++i) {
    fe::Packet packet;
    packet.header().sequence = i + 1;
    REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, 4096))).ok());
    request.inputs["in"].push_back(std::move(packet));
  }
  auto result = (*instance)->run_single_shot(std::move(request));
  if (result.ok()) {
    auto& out = result->outputs["out"];
    std::sort(out.begin(), out.end(), [](const fe::PacketRef& a, const fe::PacketRef& b) {
      return a->header().sequence < b->header().sequence;
    });
  }
  return result;
}

// Packets with sequences `sequences`, each carrying a 4 KiB payload of `pool`.
std::vector<fe::Packet> payload_packets(const fe::BufferPool& pool,
                                        const std::vector<std::uint64_t>& sequences) {
  std::vector<fe::Packet> packets;
  for (const std::uint64_t sequence : sequences) {
    fe::Packet packet;
    packet.header().sequence = sequence;
    REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, 4096))).ok());
    packets.push_back(std::move(packet));
  }
  return packets;
}

std::vector<std::uint64_t> sequences_of(const std::vector<fe::PacketRef>& packets) {
  std::vector<std::uint64_t> out;
  for (const fe::PacketRef& packet : packets) {
    out.push_back(packet->header().sequence);
  }
  return out;
}

// Selects the misbehaviour of the fake plugin host (tests/plugins/bad_host.cpp); the
// environment is inherited by the hosts the loader starts.
void bad_host_mode(const char* mode) {
#ifdef _WIN32
  _putenv_s("FE_BAD_HOST_MODE", mode);
#else
  setenv("FE_BAD_HOST_MODE", mode, 1);  // NOLINT(concurrency-mt-unsafe): tests are serial.
#endif
}

fe::ProcessPluginOptions bad_host_options(const char* mode) {
  bad_host_mode(mode);
  fe::ProcessPluginOptions options = fe_test::process_options();
  options.host_executable = FE_BAD_HOST_PATH;
  // A sandbox build would sandbox the untrusted plugin, which this host cannot (D13).
  options.sandbox.on_unsupported = fe::SandboxFailurePolicy::Degrade;
  options.max_message_bytes = std::size_t{64} << 10U;
  options.heartbeat_timeout_ns = kSecond / 2;
  return options;
}

// Runs fe.bad.forward once on one packet.
fe::Status run_bad_forward(fe::NodeRegistry& registry) {
  fe::GraphBuilder builder("bad", registry);
  builder.add_node("forward", "fe.bad.forward")
      .add_input("in", {"forward", "in"})
      .add_output("out", {"forward", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  if (!instance.ok()) {
    return instance.status();
  }
  fe::SingleShotRequest request;
  request.inputs["in"].push_back(fe_test::seq_packet(1));
  return (*instance)->run_single_shot(std::move(request)).status();
}

// The PluginProcess events published so far.
std::vector<fe::Event> plugin_events(fe::EventSubscription& events) {
  std::vector<fe::Event> out;
  for (;;) {
    auto event = events.poll(0);
    if (!event.ok()) {
      return out;
    }
    if (event->kind == fe::EventKind::PluginProcess) {
      out.push_back(std::move(event).value());
    }
  }
}

bool any_message(const std::vector<fe::Event>& events, std::string_view text) {
  for (const fe::Event& event : events) {
    if (event.message.find(text) != std::string::npos) {
      return true;
    }
  }
  return false;
}

bool any_line(const std::vector<std::string>& lines, std::string_view text) {
  for (const std::string& line : lines) {
    if (line.find(text) != std::string::npos) {
      return true;
    }
  }
  return false;
}

}  // namespace

TEST_CASE("A process plugin node runs SingleShot like the in-process plugin") {
  fe::CopyStats in_process_stats;
  const fe::BufferPool in_pool = fe_test::make_pool(4096, 8, &in_process_stats);
  fe::NodeRegistry local;
  fe::PluginLoader loader(local);
  REQUIRE(loader.load(FE_TEST_PLUGIN_PATH).ok());
  const auto expected = run_counter_annotate(local, in_pool);
  REQUIRE(expected.ok());

  fe::CopyStats ipc;
  fe_test::ProcessPlugins plugins(fe_test::process_options(&ipc));
  const fe::BufferPool pool = fe_test::make_pool(4096, 8);
  const auto result = run_counter_annotate(plugins.registry, pool);
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  const fe::Result<fe::NodeOrigin> origin = plugins.registry.origin("fe.test.counter");
  REQUIRE(origin.ok());
  CHECK(origin->hosting == fe::NodeHosting::ProcessHost);
  CHECK(local.origin("fe.test.counter")->hosting == fe::NodeHosting::Plugin);
  const auto& out = result->outputs.at("out");
  REQUIRE(out.size() == 3);
  // Same packets (header content, metadata, payload bytes) as in process.
  std::vector<fe::Packet> want;
  for (const fe::PacketRef& packet : expected->outputs.at("out")) {
    want.push_back(*packet);
  }
  const fe::Status same = fe::expect_packets(out, want);
  INFO(same.to_string());
  CHECK(same.ok());
  CHECK(metadata_int(*out.back(), "sum") == 2 * (1 + 2 + 3));
  CHECK(metadata_int(*out.back(), "fe.test.first") == 0);
  // In process nothing was copied; out of process every payload crossed by copy: three
  // inputs and three outputs per node (annotate, counter).
  CHECK(in_process_stats.snapshot().copies == 0);
  CHECK(ipc.snapshot().ipc_copies == 12);
  CHECK(ipc.snapshot().bytes_copied == 12 * 4096);
}

TEST_CASE("Process plugin nodes run FiniteBatch and ContinuousStream") {
  fe_test::ProcessPlugins plugins;
  SUBCASE("FiniteBatch: a remote source fills its own buffers") {
    fe::GraphBuilder builder("batch", plugins.registry);
    builder.add_node("produce", "fe.test.produce", with_config("count", 20))
        .add_node("hold", "fe.test.hold")
        .add_node("counter", "fe.test.counter")
        .connect({"produce", "out"}, {"hold", "in"})
        .connect({"hold", "out"}, {"counter", "in"})
        .add_output("out", {"counter", "out"});
    auto engine = fe_test::make_engine();
    auto instance = engine->instantiate(fe_test::build(builder));
    REQUIRE(instance.ok());
    const auto result = (*instance)->run_finite_batch({});
    REQUIRE(result.ok());
    INFO(result->status.to_string());
    REQUIRE(result->status.ok());
    const auto& out = result->outputs.at("out");
    REQUIRE(out.size() == 20);
    CHECK(metadata_int(*out.back(), "count") == 20);
    CHECK(metadata_int(*out.back(), "sum") == 19 * 20 / 2);
    REQUIRE(out[5]->payload_count() == 1);
    CHECK(out[5]->payload(0).length() == 1024);
    CHECK(static_cast<int>(out[5]->payload(0).data()[100]) == 5);
    // Source positions and source_done() crossed the boundary.
    REQUIRE(result->progress.sources.size() == 1);
    CHECK(result->progress.sources[0].position.offset == 20);
  }
  SUBCASE("ContinuousStream: stop while data flows") {
    fe::GraphBuilder builder("stream", plugins.registry);
    builder.add_node("produce", "fe.test.produce", with_config("count", 1'000'000'000))
        .add_node("forward", "fe.test.forward")
        .add_node("counter", "fe.test.counter")
        .connect({"produce", "out"}, {"forward", "in"})
        .connect({"forward", "out"}, {"counter", "in"})
        .add_output("out", {"counter", "out"});
    auto engine = fe_test::make_engine();
    auto instance = engine->instantiate(fe_test::build(builder));
    REQUIRE(instance.ok());
    std::atomic<std::int64_t> seen{0};
    fe::RunOptions options = fe_test::stream_options();
    options.on_output = [&](std::string_view, const fe::PacketRef& packet) {
      seen.store(*packet->metadata().get<std::int64_t>("count"));
    };
    REQUIRE((*instance)->start(std::move(options)).ok());
    REQUIRE(fe_test::eventually([&] { return seen.load() >= 50; }));
    REQUIRE((*instance)->stop().ok());
    const fe::RunResult result = fe_test::wait_result(**instance);
    INFO(result.status.to_string());
    CHECK(result.status.ok());
    CHECK(result.stop_mode == fe::StopMode::Graceful);
    CHECK(seen.load() == static_cast<std::int64_t>(result.progress.sources[0].position.offset));
  }
}

TEST_CASE("A process plugin node's declared Input Group matches in the engine") {
  fe_test::ProcessPlugins plugins;
  fe::GraphBuilder builder("join", plugins.registry);
  fe::NodeOptions join;
  fe::InputGroupConfig exact = fe::InputGroupConfig::exact_key({fe::PacketField::stream_key()});
  exact.missing = fe::MissingPolicy::DropIncomplete;
  join.input_groups["pair"] = exact;
  builder.add_node("join", "fe.test.join", join)
      .add_input("a", {"join", "a"})
      .add_input("b", {"join", "b"})
      .add_output("out", {"join", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  INFO(instance.status().to_string());
  REQUIRE(instance.ok());
  fe::SingleShotRequest request;
  for (const std::uint64_t key : {1, 2, 3}) {
    request.inputs["a"].push_back(fe_test::seq_packet(key, key));
  }
  for (const std::uint64_t key : {3, 1}) {
    request.inputs["b"].push_back(fe_test::seq_packet(100 + key, key));
  }
  const auto result = (*instance)->run_single_shot(std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  const auto& out = result->outputs.at("out");
  REQUIRE(out.size() == 2);
  for (const fe::PacketRef& packet : out) {
    CHECK(metadata_int(*packet, "b_seq") ==
          static_cast<std::int64_t>(100 + packet->header().stream_key));
    const auto* group = packet->metadata().get<std::string>("group");
    REQUIRE(group != nullptr);
    CHECK(*group == "pair");
  }
}

TEST_CASE("Operations, parameter validation and config updates cross the boundary") {
  fe_test::ProcessPlugins plugins;
  auto engine = fe_test::make_engine();

  SUBCASE("the plugin's validator runs in the host") {
    fe::GraphBuilder builder("validate", plugins.registry);
    builder.add_node("counter", "fe.test.counter", with_config("scale", 13))
        .add_input("in", {"counter", "in"});
    const auto instance = engine->instantiate(fe_test::build(builder));
    CHECK(instance.status().code() == fe::StatusCode::InvalidArgument);
    CHECK(instance.status().message().find("scale 13 is unlucky") != std::string::npos);
  }

  fe::GraphBuilder builder("ops", plugins.registry);
  builder.add_node("counter", "fe.test.counter").add_input("in", {"counter", "in"});
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());

  SUBCASE("operations with arguments and results") {
    const fe::OperationRecord added =
        invoke(**instance, "counter", "add", fe::ParamSet().set("amount", std::int64_t{5}));
    CHECK(added.state == fe::OperationState::Succeeded);
    CHECK(std::get<std::int64_t>(added.result.entries().at("count")) == 5);
  }

  SUBCASE("prepare_update vetoes a transaction; a Hot update applies") {
    fe::ConfigTransaction veto;
    veto.expected_epoch = (*instance)->config_epoch();
    veto.set["counter"].set("scale", std::int64_t{99});
    const auto refused = (*instance)->commit_config(veto);
    CHECK(refused.status().code() == fe::StatusCode::FailedPrecondition);
    CHECK(refused.status().message().find("recalibration") != std::string::npos);
    fe::ConfigTransaction hot = veto;
    hot.set["counter"].set("scale", std::int64_t{3});
    const auto committed = (*instance)->commit_config(hot);
    INFO(committed.status().to_string());
    REQUIRE(committed.ok());
    fe::SingleShotRequest request;
    request.inputs["in"].push_back(fe_test::seq_packet(4));
    REQUIRE((*instance)->run_single_shot(std::move(request)).ok());
    CHECK(std::get<std::int64_t>(
              invoke(**instance, "counter", "get").result.entries().at("count")) == 1);
  }
}

TEST_CASE("A process plugin node's state is checkpointed and restored") {
  fe_test::ProcessPlugins plugins;
  fe::GraphBuilder builder("state", plugins.registry);
  builder.add_node("produce", "fe.test.produce", with_config("count", 1'000'000'000))
      .add_node("counter", "fe.test.counter")
      .connect({"produce", "out"}, {"counter", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);
  const std::shared_ptr<fe::StateStore> store = fe::make_memory_state_store();
  auto engine = fe_test::make_engine();
  std::string location;
  std::int64_t at_checkpoint = 0;
  {
    fe::InstanceOptions options;
    options.state_store = store;
    auto instance = engine->instantiate(graph, options);
    REQUIRE(instance.ok());
    REQUIRE((*instance)->start(fe_test::stream_options()).ok());
    REQUIRE(fe_test::eventually([&] {
      return std::get<std::int64_t>(
                 invoke(**instance, "counter", "get").result.entries().at("count")) >= 20;
    }));
    fe::CheckpointRequest request;
    request.timeout_ns = 30 * kSecond;
    const auto info = (*instance)->checkpoint(request);
    INFO(info.status().to_string());
    REQUIRE(info.ok());
    location = info->location;
    at_checkpoint = std::get<std::int64_t>(
        invoke(**instance, "counter", "get").result.entries().at("last_snapshot"));
    CHECK(at_checkpoint > 0);
    (void)(*instance)->stop(fe::StopRequest::abort());
    (void)fe_test::wait_result(**instance);
  }
  fe::InstanceOptions options;
  options.state_store = store;
  options.restore_from = location;
  auto restored = engine->instantiate(graph, options);
  INFO(restored.status().to_string());
  REQUIRE(restored.ok());
  const fe::OperationRecord record = invoke(**restored, "counter", "get");
  CHECK(std::get<std::int64_t>(record.result.entries().at("count")) == at_checkpoint);
  CHECK(std::get<bool>(record.result.entries().at("restored")));
}

TEST_CASE("Cancel crosses the boundary") {
  fe_test::ProcessPlugins plugins;
  fe_test::Observed observed;
  fe_test::SourceSpec spec;
  fe_test::add_source_type(plugins.registry, "t.source", spec, observed);
  fe::GraphBuilder builder("cancel", plugins.registry);
  // Each activation would take 100 s unless the plugin sees the cancel.
  builder.add_node("source", "t.source")
      .add_node("slow", "fe.test.slow", with_config("delay_ms", 100'000))
      .connect({"source", "out"}, {"slow", "in"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  REQUIRE((*instance)->start(fe_test::stream_options()).ok());
  REQUIRE(fe_test::eventually([&] { return observed.emitted.load() >= 2; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const auto before = std::chrono::steady_clock::now();
  (*instance)->cancel();
  const fe::RunResult result = fe_test::wait_result(**instance);
  CHECK(result.status.code() == fe::StatusCode::Cancelled);
  CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(20));
}

TEST_CASE("A plugin host process cannot report warmup: the node stays Unknown") {
  fe_test::ProcessPlugins plugins;
  fe::NodeOptions slow = with_config("warmup_ms", 50);
  fe::GraphBuilder builder("warm", plugins.registry);
  builder.add_node("slow", "fe.test.slow", slow).add_input("in", {"slow", "in"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  INFO(instance.status().to_string());
  REQUIRE(instance.ok());  // the plugin ignores the refused report and warms up
  for (const fe::NodeMetrics& m : (*instance)->node_metrics()) {
    CHECK(m.warmup.state == fe::WarmupState::Unknown);
  }
}

TEST_CASE("A host that stops reading is detected even while a write to it blocks") {
  fe::ProcessPluginOptions options = bad_host_options("deaf");
  options.max_message_bytes = std::size_t{8} << 20U;
  fe::NodeRegistry registry;
  fe::ProcessPluginLoader loader(registry);
  auto loaded = loader.load(FE_TEST_PLUGIN_PATH, options);
  REQUIRE(loaded.ok());
  const fe::BufferPool pool = fe_test::make_pool(std::size_t{4} << 20U, 2);
  fe::GraphBuilder builder("deaf", registry);
  builder.add_node("forward", "fe.bad.forward")
      .add_input("in", {"forward", "in"})
      .add_output("out", {"forward", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  // 4 MiB cannot fit in the socket buffer: the write blocks until the host is killed.
  fe::SingleShotRequest request;
  fe::Packet packet;
  REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, 4 << 20U))).ok());
  request.inputs["in"].push_back(std::move(packet));
  const auto before = std::chrono::steady_clock::now();
  const fe::Status status = (*instance)->run_single_shot(std::move(request)).status();
  INFO(status.to_string());
  CHECK(status.code() == fe::StatusCode::DeadlineExceeded);
  CHECK(status.message().find("stopped reading") != std::string::npos);
  CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(20));
}

TEST_CASE("A call that ignores its cancel ends by killing the host") {
  fe::NodeRegistry registry;
  fe::ProcessPluginLoader loader(registry);
  auto loaded = loader.load(FE_TEST_PLUGIN_PATH, bad_host_options("hang"));
  REQUIRE(loaded.ok());
  fe_test::Observed observed;
  fe_test::SourceSpec spec;
  fe_test::add_source_type(registry, "t.source", spec, observed);
  fe::GraphBuilder builder("hang", registry);
  builder.add_node("source", "t.source")
      .add_node("forward", "fe.bad.forward")
      .connect({"source", "out"}, {"forward", "in"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  REQUIRE((*instance)->start(fe_test::stream_options()).ok());
  REQUIRE(fe_test::eventually([&] { return observed.emitted.load() >= 1; }));
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  const auto before = std::chrono::steady_clock::now();
  (*instance)->cancel();
  const fe::RunResult result = fe_test::wait_result(**instance);
  CHECK(result.status.code() == fe::StatusCode::Cancelled);
  CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(20));
  CHECK_FALSE(loader.info("fe.bad")->running);
  CHECK(loader.info("fe.bad")->last_failure.find("after it was cancelled") != std::string::npos);
}

TEST_CASE("A slow plugin host applies backpressure with bounded buffering") {
  // The remote source produces 64 KiB packets as fast as it can; the engine-side sink takes
  // 2 ms per packet. The bytes received from the host but not yet consumed stay bounded by
  // the Emit window and the edge queue instead of growing with the stream.
  fe::CopyStats ipc;
  fe::ProcessPluginOptions options = fe_test::process_options(&ipc);
  options.max_inflight_bytes = std::size_t{256} << 10U;
  fe_test::ProcessPlugins plugins(options);
  constexpr std::uint64_t kPacket = std::uint64_t{64} << 10U;
  constexpr std::int64_t kCount = 150;
  std::atomic<std::uint64_t> consumed{0};
  std::atomic<std::uint64_t> worst{0};
  fe_test::NodeHooks hooks;
  hooks.process = [&](fe::ProcessContext& ctx) {
    std::this_thread::sleep_for(std::chrono::milliseconds(2));
    const std::uint64_t received = ipc.snapshot().bytes_copied;
    const std::uint64_t done = consumed.fetch_add(ctx.input(0)->payload(0).length());
    const std::uint64_t ahead = received > done ? received - done : 0;
    std::uint64_t seen = worst.load();
    while (ahead > seen && !worst.compare_exchange_weak(seen, ahead)) {
    }
    return fe::Status();
  };
  fe_test::add_type(plugins.registry, fe_test::describe("t.slow_sink", {"in"}, {}), hooks);
  fe::GraphBuilder builder("backpressure", plugins.registry);
  fe::NodeOptions produce = with_config("count", kCount);
  produce.config.set("bytes", static_cast<std::int64_t>(kPacket));
  builder.add_node("produce", "fe.test.produce", produce)
      .add_node("sink", "t.slow_sink")
      .connect({"produce", "out"}, {"sink", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 4));
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  const auto result = (*instance)->run_finite_batch({});
  REQUIRE(result.ok());
  INFO(result->status.to_string());
  REQUIRE(result->status.ok());
  CHECK(consumed.load() == kCount * kPacket);
  CHECK(ipc.snapshot().bytes_copied == kCount * kPacket);
  // Window (4 packets) + edge queue and staging + the packet being consumed, far below the
  // 9.4 MiB the stream carried.
  INFO("worst backlog " << worst.load() << " bytes");
  CHECK(worst.load() <= 16 * kPacket);
}

TEST_CASE("The handshake rejects incompatible hosts and libraries") {
  SUBCASE("protocol version mismatch") {
    fe::NodeRegistry registry;
    fe::ProcessPluginLoader loader(registry);
    const auto loaded = loader.load(FE_TEST_PLUGIN_PATH, bad_host_options("version"));
    CHECK(loaded.status().code() == fe::StatusCode::FailedPrecondition);
    CHECK(loaded.status().message().find("protocol version 99") != std::string::npos);
    CHECK_FALSE(registry.contains("fe.bad.forward"));
    CHECK(loader.plugins().empty());
  }
  SUBCASE("the host refuses") {
    fe::NodeRegistry registry;
    fe::ProcessPluginLoader loader(registry);
    const auto loaded = loader.load(FE_TEST_PLUGIN_PATH, bad_host_options("refuse"));
    CHECK(loaded.status().code() == fe::StatusCode::PermissionDenied);
  }
  SUBCASE("the host applies the dynamic plugin checks") {
    fe::NodeRegistry registry;
    fe::ProcessPluginLoader loader(registry);
    const auto abi = loader.load(FE_BAD_ABI_PATH, fe_test::process_options());
    CHECK(abi.status().code() == fe::StatusCode::FailedPrecondition);
    CHECK(abi.status().message().find("ABI version 99") != std::string::npos);
    fe::ProcessPluginOptions allowlist = fe_test::process_options();
    allowlist.loader.sha256_allowlist = std::vector<std::string>{};
    const auto denied = loader.load(FE_TEST_PLUGIN_PATH, allowlist);
    // Without a platform SHA-256 (e.g. no AF_ALG in a container) the allowlist refuses
    // every load with Unimplemented, as in process.
    CHECK(denied.status().code() == (fe::sha256_file(FE_TEST_PLUGIN_PATH).ok()
                                         ? fe::StatusCode::PermissionDenied
                                         : fe::StatusCode::Unimplemented));
    fe::ProcessPluginOptions safe = fe_test::process_options();
    safe.loader.allow_dynamic_loading = false;
    CHECK(loader.load(FE_TEST_PLUGIN_PATH, safe).status().code() ==
          fe::StatusCode::PermissionDenied);
    fe::ProcessPluginOptions missing = fe_test::process_options();
    missing.host_executable = "no_such_plugin_host";
    CHECK(loader.load(FE_TEST_PLUGIN_PATH, missing).status().code() == fe::StatusCode::NotFound);
    CHECK(registry.type_ids().empty());
  }
}

TEST_CASE("The engine checks a required code signature before it starts a host") {
  fe::NodeRegistry registry;
  fe::ProcessPluginLoader loader(registry);
  {
    // By default nothing is checked.
    const auto loaded = loader.load(FE_TEST_PLUGIN_PATH, fe_test::process_options());
    INFO(loaded.status().to_string());
    REQUIRE(loaded.ok());
    CHECK(loaded->plugin.signature.status == fe::PluginSignatureStatus::Unchecked);
    const auto origin = registry.origin("fe.test.forward");
    REQUIRE(origin.ok());
    CHECK(origin->signature == "unchecked");
    REQUIRE(loader.unload("fe.test").ok());
  }
  // The test plugin is ad-hoc signed by the linker (macOS) or unsigned (Windows); Linux has no
  // code signatures.
  fe::ProcessPluginOptions required = fe_test::process_options();
  required.loader.require_signature = true;
  const auto refused = loader.load(FE_TEST_PLUGIN_PATH, required);
  INFO(refused.status().to_string());
#if defined(__APPLE__) || defined(_WIN32)
  CHECK(refused.status().code() == fe::StatusCode::PermissionDenied);
  CHECK(refused.status().message().find("lacks the required code signature") != std::string::npos);
#else
  CHECK(refused.status().code() == fe::StatusCode::Unimplemented);
#endif
  CHECK(registry.type_ids().empty());
  CHECK(loader.plugins().empty());
}

TEST_CASE("Malformed or oversized messages from the host are rejected") {
  for (const char* mode : {"oversized", "malformed", "badport"}) {
    CAPTURE(mode);
    fe::NodeRegistry registry;
    fe::ProcessPluginLoader loader(registry);
    auto loaded = loader.load(FE_TEST_PLUGIN_PATH, bad_host_options(mode));
    INFO(loaded.status().to_string());
    REQUIRE(loaded.ok());
    const fe::Status status = run_bad_forward(registry);
    INFO(status.to_string());
    CHECK(status.code() == fe::StatusCode::DataLoss);
    CHECK(status.message().find("broke the protocol") != std::string::npos);
    const auto info = loader.info("fe.bad");
    REQUIRE(info.ok());
    CHECK_FALSE(info->running);
  }
}

TEST_CASE("A payload chunk that fails its checksum ends the connection to the host") {
  fe::NodeRegistry registry;
  fe::ProcessPluginLoader loader(registry);
  auto loaded = loader.load(FE_TEST_PLUGIN_PATH, bad_host_options("badsum"));
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  CHECK(loaded->protocol_version == fe::kProcessPluginProtocolVersion);
  const fe::Status status = run_bad_forward(registry);
  INFO(status.to_string());
  CHECK(status.code() == fe::StatusCode::DataLoss);
  CHECK(status.message().find("broke the protocol") != std::string::npos);
  CHECK(status.message().find("fails its checksum") != std::string::npos);
  const auto info = loader.info("fe.bad");
  REQUIRE(info.ok());
  CHECK_FALSE(info->running);
}

TEST_CASE("A node type's determinism declaration crosses protocol version 7 only") {
  // Version 7 carries it; a version 6 or 5 host cannot, and its types are deterministic.
  for (const char* mode : {"serve", "v6", "v5"}) {
    INFO(mode);
    fe::NodeRegistry registry;
    fe::ProcessPluginLoader loader(registry);
    auto loaded = loader.load(FE_TEST_PLUGIN_PATH, bad_host_options(mode));
    INFO(loaded.status().to_string());
    REQUIRE(loaded.ok());
    const auto type = registry.descriptor("fe.bad.forward");
    REQUIRE(type.ok());
    if (loaded->protocol_version >= 7) {
      CHECK(type->determinism == fe::Determinism::Numeric);
      CHECK(type->tolerance.abs == 0.25);
      CHECK(type->tolerance.rel == 0.5);
    } else {
      CHECK(loaded->protocol_version == (std::string_view(mode) == "v6" ? 6 : 5));
      CHECK(type->determinism == fe::Determinism::Deterministic);
      CHECK(type->tolerance.abs == 0.0);
    }
  }
}

TEST_CASE("A process plugin's determinism declaration reaches the engine's registry") {
  fe_test::ProcessPlugins plugins;
  CHECK(plugins.info.protocol_version >= 7);
  const auto numeric = plugins.registry.descriptor("fe.test.numeric");
  REQUIRE(numeric.ok());
  CHECK(numeric->determinism == fe::Determinism::Numeric);
  CHECK(numeric->tolerance.abs == 1e-3);
  CHECK(numeric->tolerance.rel == 1e-6);
  const auto old_abi = plugins.registry.descriptor("fe.test.old-abi");
  REQUIRE(old_abi.ok());
  CHECK(old_abi->determinism == fe::Determinism::Deterministic);
  const auto forward = plugins.registry.descriptor("fe.test.forward");
  REQUIRE(forward.ok());
  CHECK(forward->determinism == fe::Determinism::Deterministic);
}

TEST_CASE("A protocol version 5 host exchanges payloads without chunk checksums") {
  fe::ProcessPluginOptions options = bad_host_options("v5");
  options.max_message_bytes = std::size_t{1} << 20U;
  // Several chunks per payload, in both directions.
  options.chunk_bytes = 4096;
  fe::NodeRegistry registry;
  fe::ProcessPluginLoader loader(registry);
  auto loaded = loader.load(FE_TEST_PLUGIN_PATH, options);
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  CHECK(loaded->protocol_version == 5);

  fe::GraphBuilder builder("v5", registry);
  builder.add_node("forward", "fe.bad.forward")
      .add_input("in", {"forward", "in"})
      .add_output("out", {"forward", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  const fe::BufferPool pool = fe_test::make_pool(std::size_t{64} << 10U, 4);
  fe::SingleShotRequest request;
  fe::Packet packet;
  REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, 30000))).ok());
  request.inputs["in"].push_back(std::move(packet));
  const auto result = (*instance)->run_single_shot(std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  // bad_host emits one packet with a 20 KiB payload of bytes i mod 256.
  const auto& out = result->outputs.at("out");
  REQUIRE(out.size() == 1);
  REQUIRE(out[0]->payload_count() == 1);
  REQUIRE(out[0]->payload(0).length() == 20480);
  CHECK(static_cast<int>(out[0]->payload(0).data()[300]) == 300 % 256);
  CHECK(loader.info("fe.bad")->running);
}

TEST_CASE("A message beyond the negotiated limit is refused before it is sent") {
  fe::ProcessPluginOptions options = fe_test::process_options();
  options.max_message_bytes = std::size_t{64} << 10U;
  fe_test::ProcessPlugins plugins(options);
  const fe::BufferPool pool = fe_test::make_pool(std::size_t{128} << 10U, 4);
  fe::GraphBuilder builder("limit", plugins.registry);
  builder.add_node("forward", "fe.test.forward")
      .add_input("in", {"forward", "in"})
      .add_output("out", {"forward", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  fe::SingleShotRequest big;
  fe::Packet packet;
  REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, 128 << 10U))).ok());
  big.inputs["in"].push_back(std::move(packet));
  const auto refused = (*instance)->run_single_shot(std::move(big));
  CHECK(refused.status().code() == fe::StatusCode::ResourceExhausted);
  CHECK(refused.status().message().find("message limit") != std::string::npos);
  // The host was not involved: it still runs and serves the next run.
  CHECK(plugins.loader.info("fe.test")->running);
  fe::SingleShotRequest small;
  small.inputs["in"].push_back(fe_test::seq_packet(3));
  const auto served = (*instance)->run_single_shot(std::move(small));
  REQUIRE(served.ok());
  CHECK(served->outputs.at("out").size() == 1);
  CHECK(plugins.loader.info("fe.test")->restarts == 0);
}

TEST_CASE("A frame not allowed for its call is a protocol violation") {
  // An Emit while the host creates an instance: the engine's reader must report it without
  // blocking itself (the call's lock is not held while the host is killed).
  fe::NodeRegistry registry;
  fe::ProcessPluginLoader loader(registry);
  auto loaded = loader.load(FE_TEST_PLUGIN_PATH, bad_host_options("stray"));
  REQUIRE(loaded.ok());
  const fe::Status status = run_bad_forward(registry);
  INFO(status.to_string());
  CHECK(status.code() == fe::StatusCode::DataLoss);
  CHECK(status.message().find("not allowed outside of an activation") != std::string::npos);
}

TEST_CASE("A host that stops answering misses its heartbeats") {
  fe::NodeRegistry registry;
  fe::ProcessPluginLoader loader(registry);
  auto loaded = loader.load(FE_TEST_PLUGIN_PATH, bad_host_options("silent"));
  REQUIRE(loaded.ok());
  const auto before = std::chrono::steady_clock::now();
  const fe::Status status = run_bad_forward(registry);
  INFO(status.to_string());
  CHECK(status.code() == fe::StatusCode::DeadlineExceeded);
  CHECK(status.message().find("missed its heartbeats") != std::string::npos);
  CHECK(std::chrono::steady_clock::now() - before < std::chrono::seconds(20));
}

TEST_CASE("A crashing host: each failure policy, the engine survives, buffers are released") {
  // Payloads sent to and received from the host come from tracked pools: whatever happened
  // in the host, none is left referenced once the instance is gone.
  const fe::BufferPool inputs = fe_test::make_pool(4096, 64);
  const fe::BufferPool received = fe_test::make_pool(4096, 64);
  auto engine = fe_test::make_engine();
  fe::SubscribeOptions subscribe;
  subscribe.kinds = fe::event_kind_bit(fe::EventKind::PluginProcess);
  auto events = engine->subscribe(subscribe);
  REQUIRE(events.ok());
  fe_test::CapturingLogSink log;

  const auto setup = [&](fe::PluginFailurePolicy policy) {
    fe::ProcessPluginOptions options = fe_test::process_options();
    options.on_failure = policy;
    options.receive_pool = received;
    options.log_sink = &log;
    return options;
  };
  const auto graph = [](fe::NodeRegistry& registry) {
    fe::GraphBuilder builder("crash", registry);
    fe::NodeOptions slow = with_config("crash_at", 2);
    builder.add_node("slow", "fe.test.slow", slow)
        .add_input("in", {"slow", "in"})
        .add_output("out", {"slow", "out"});
    return fe_test::build(builder);
  };
  const auto run = [&](fe::GraphInstance& instance, const std::vector<std::uint64_t>& seqs) {
    fe::SingleShotRequest request;
    request.inputs["in"] = payload_packets(inputs, seqs);
    return instance.run_single_shot(std::move(request));
  };

  SUBCASE("FailRun: the run fails, the next run gets a new host") {
    fe_test::ProcessPlugins plugins(setup(fe::PluginFailurePolicy::FailRun), engine.get());
    {
      auto instance = engine->instantiate(graph(plugins.registry));
      REQUIRE(instance.ok());
      const auto failed = run(**instance, {0, 1, 2, 3, 4});
      INFO(failed.status().to_string());
      CHECK(failed.status().code() == fe::StatusCode::Unavailable);
      CHECK(failed.status().message().find("ended") != std::string::npos);
      const auto again = run(**instance, {10, 11, 12});
      INFO(again.status().to_string());
      REQUIRE(again.ok());
      CHECK(sequences_of(again->outputs.at("out")) == std::vector<std::uint64_t>{10, 11, 12});
    }
    const auto info = plugins.loader.info("fe.test");
    REQUIRE(info.ok());
    CHECK(info->restarts == 1);
    CHECK(info->running);
    const std::vector<fe::Event> published = plugin_events(**events);
    CHECK(any_message(published, "is down; policy FailRun"));
    CHECK(any_message(published, "restarted"));
    // The host's stderr reached the log.
    CHECK(any_line(log.messages(), "fe.test.slow: crashing on packet 2"));
  }
  SUBCASE("Restart: the lost activation is dropped, the run continues on a new host") {
    fe_test::ProcessPlugins plugins(setup(fe::PluginFailurePolicy::Restart), engine.get());
    {
      auto instance = engine->instantiate(graph(plugins.registry));
      REQUIRE(instance.ok());
      const auto result = run(**instance, {0, 1, 2, 3, 4});
      INFO(result.status().to_string());
      REQUIRE(result.ok());
      CHECK(sequences_of(result->outputs.at("out")) == std::vector<std::uint64_t>{0, 1, 3, 4});
    }
    CHECK(plugins.loader.info("fe.test")->restarts == 1);
    CHECK(any_message(plugin_events(**events), "is down; policy Restart"));
  }
  SUBCASE("Restart with no restart left behaves as FailRun") {
    fe::ProcessPluginOptions options = setup(fe::PluginFailurePolicy::Restart);
    options.max_restarts = 0;
    fe_test::ProcessPlugins plugins(options, engine.get());
    auto instance = engine->instantiate(graph(plugins.registry));
    REQUIRE(instance.ok());
    const auto result = run(**instance, {0, 1, 2, 3, 4});
    CHECK(result.status().code() == fe::StatusCode::Unavailable);
    // The activation in flight fails with the crash itself.
    CHECK(result.status().message().find("ended") != std::string::npos);
    CHECK(plugins.loader.info("fe.test")->restarts == 0);
  }
  SUBCASE("Bypass with no restart left behaves as FailRun") {
    fe::ProcessPluginOptions options = setup(fe::PluginFailurePolicy::Bypass);
    options.max_restarts = 0;
    fe_test::ProcessPlugins plugins(options, engine.get());
    auto instance = engine->instantiate(graph(plugins.registry));
    REQUIRE(instance.ok());
    CHECK(run(**instance, {0, 1, 2, 3, 4}).status().code() == fe::StatusCode::Unavailable);
  }
  SUBCASE("Bypass: the node is skipped for the rest of the run") {
    fe_test::ProcessPlugins plugins(setup(fe::PluginFailurePolicy::Bypass), engine.get());
    {
      auto instance = engine->instantiate(graph(plugins.registry));
      REQUIRE(instance.ok());
      const auto result = run(**instance, {0, 1, 2, 3, 4});
      INFO(result.status().to_string());
      REQUIRE(result.ok());
      CHECK(sequences_of(result->outputs.at("out")) == std::vector<std::uint64_t>{0, 1});
      CHECK(plugins.loader.info("fe.test")->restarts == 0);
      // The next run starts a new host.
      const auto again = run(**instance, {7});
      REQUIRE(again.ok());
      CHECK(sequences_of(again->outputs.at("out")) == std::vector<std::uint64_t>{7});
    }
    CHECK(plugins.loader.info("fe.test")->restarts == 1);
  }
  CHECK(inputs.stats().in_use_blocks == 0);
  CHECK(received.stats().in_use_blocks == 0);
  CHECK(inputs.tracking_report().outstanding.empty());
  CHECK(received.tracking_report().outstanding.empty());
}

#ifndef _WIN32
TEST_CASE("A full receive pool fails the run naming the node, the pool and the option") {
  // The host's outputs are copied into the receive pool and stay alive while consumers hold
  // them: a single-shot run keeps every output, so the third output finds the pool full. The
  // reader cannot wait mid-frame, so the run fails, saying what to change.
  const fe::BufferPool inputs = fe_test::make_pool(4096, 16);
  fe::BufferPoolOptions pool_options;
  pool_options.name = "small_receive";
  pool_options.size_classes.push_back({4096, 2, 0});
  const fe::Result<fe::BufferPool> received = fe::BufferPool::create(std::move(pool_options));
  REQUIRE(received.ok());
  fe::ProcessPluginOptions options = fe_test::process_options();
  options.receive_pool = *received;
  fe_test::ProcessPlugins plugins(std::move(options));
  fe::GraphBuilder builder("full", plugins.registry);
  builder.add_node("fwd", "fe.test.forward")
      .add_input("in", {"fwd", "in"})
      .add_output("out", {"fwd", "out"});
  auto engine = fe_test::make_engine();
  {
    auto instance = engine->instantiate(fe_test::build(builder));
    REQUIRE(instance.ok());
    fe::SingleShotRequest request;
    request.inputs["in"] = payload_packets(inputs, {0, 1, 2, 3, 4, 5});
    const auto result = (*instance)->run_single_shot(std::move(request));
    REQUIRE_FALSE(result.ok());
    INFO(result.status().to_string());
    CHECK(result.status().code() == fe::StatusCode::ResourceExhausted);
    const std::string& message = result.status().message();
    CHECK(message.find("node 'fwd'") != std::string::npos);
    CHECK(message.find("receive pool 'small_receive'") != std::string::npos);
    CHECK(message.find("ProcessPluginOptions::receive_pool") != std::string::npos);
  }
  CHECK(received->stats().in_use_blocks == 0);
}

TEST_CASE("A host killed from outside fails the run with its signal") {
  fe_test::ProcessPlugins plugins;
  fe_test::Observed observed;
  fe_test::SourceSpec spec;
  fe_test::add_source_type(plugins.registry, "t.source", spec, observed);
  fe::GraphBuilder builder("kill", plugins.registry);
  builder.add_node("source", "t.source")
      .add_node("slow", "fe.test.slow", with_config("delay_ms", 5))
      .connect({"source", "out"}, {"slow", "in"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  REQUIRE((*instance)->start(fe_test::stream_options()).ok());
  REQUIRE(fe_test::eventually([&] { return observed.emitted.load() >= 10; }));
  REQUIRE(plugins.info.pid > 0);
  REQUIRE(kill(static_cast<pid_t>(plugins.info.pid), SIGKILL) == 0);
  const fe::RunResult result = fe_test::wait_result(**instance);
  INFO(result.status.to_string());
  CHECK(result.status.code() == fe::StatusCode::Unavailable);
  CHECK(result.status.message().find("SIGKILL") != std::string::npos);
}
#endif

TEST_CASE("Process plugin information, limits, placement and unload") {
  fe::ProcessPluginOptions options = fe_test::process_options();
  options.max_cpu_time_ns = 3600 * kSecond;
  // Sanitizers reserve far more address space than any useful limit.
  if (!fe_test::kSanitized) {
    options.max_memory_bytes = std::uint64_t{16} << 30U;
  }
  const fe::CpuTopology topology = fe::cpu_topology();
  REQUIRE_FALSE(topology.allowed().empty());
  const std::uint32_t cpu = topology.allowed().front();
  options.host_domain.workers = 2;
  options.host_domain.placement = fe::PlacementMode::Restrict;
  options.host_domain.cpus.logical_cpus = {cpu};
  options.host_domain.on_placement_failure = fe::CpuFailurePolicy::IgnoreWithWarning;
  fe_test::ProcessPlugins plugins(options);
  const fe::ProcessPluginInfo& info = plugins.info;
  CHECK(info.plugin.name == "fe.test");
  CHECK(info.protocol_version == fe::kProcessPluginProtocolVersion);
  CHECK(info.running);
  CHECK(info.pid > 0);
#ifdef FE_WITH_SHM_IPC
  // And "shared-memory" (C13): this engine and host both share memory.
  CHECK(info.capabilities.size() == 6);
#else
  CHECK(info.capabilities.size() == 5);
#endif
  CHECK(any_line(info.limits_applied, "cpu time 3600 s"));
  if (!fe_test::kSanitized) {
#if defined(__APPLE__)
    CHECK(any_line(info.limits_unsupported, "macOS does not enforce"));
#else
    CHECK(any_line(info.limits_applied, "memory"));
#endif
  }
  // FR-CPU-009: the host placed its workers itself (or reported why it could not).
  CHECK(info.host_cpu.requested == std::vector<std::uint32_t>{cpu});
  if (fe::engine_capabilities().placement_restrict) {
    CHECK(info.host_cpu.effective_placement == fe::PlacementMode::Restrict);
    CHECK(info.host_cpu.effective == std::vector<std::uint32_t>{cpu});
  } else {
    CHECK(info.host_cpu.effective_placement == fe::PlacementMode::Automatic);
    CHECK(info.host_cpu.degradations > 0);
    CHECK_FALSE(info.host_cpu.reasons.empty());
  }
  CHECK(fe::engine_capabilities().process_plugins);

  {
    fe::GraphBuilder builder("unload", plugins.registry);
    builder.add_node("forward", "fe.test.forward").add_input("in", {"forward", "in"});
    auto engine = fe_test::make_engine();
    auto instance = engine->instantiate(fe_test::build(builder));
    REQUIRE(instance.ok());
    const fe::Status busy = plugins.loader.unload("fe.test");
    CHECK(busy.code() == fe::StatusCode::FailedPrecondition);
    CHECK(busy.message().find("1 node instance(s)") != std::string::npos);
    CHECK(plugins.registry.contains("fe.test.forward"));
  }
  CHECK(plugins.loader.unload("fe.test").ok());
  CHECK_FALSE(plugins.registry.contains("fe.test.forward"));
  CHECK(plugins.loader.unload("fe.test").code() == fe::StatusCode::NotFound);
}

TEST_CASE("Host log lines carry the node's context") {
  fe_test::CapturingLogSink log;
  fe::EngineOptions engine_options;
  engine_options.hooks.log_sink = &log;
  auto engine = fe_test::make_engine(engine_options);
  fe_test::ProcessPlugins plugins;
  fe::GraphBuilder builder("log", plugins.registry);
  builder.add_node("slow", "fe.test.slow", with_config("verbose", 1))
      .add_input("in", {"slow", "in"});
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  fe::SingleShotRequest request;
  request.inputs["in"] = {fe_test::seq_packet(41)};
  REQUIRE((*instance)->run_single_shot(std::move(request)).ok());
  CHECK(any_line(log.messages(), "packet 41"));
}

TEST_CASE("A GpuDevice output feeding a process plugin node is downloaded before the boundary") {
  // Process plugin ports cannot declare GpuDevice: the edge into one gets a download transfer.
  const auto device = fe::emulated_device_backend();
  REQUIRE(fe::register_device_backend(device).ok());
  struct Unregister {
    Unregister() = default;
    Unregister(const Unregister&) = delete;
    Unregister& operator=(const Unregister&) = delete;
    Unregister(Unregister&&) = delete;
    Unregister& operator=(Unregister&&) = delete;
    ~Unregister() { (void)fe::unregister_device_backend(); }
  } const unregister;
  fe_test::ProcessPlugins plugins;
  fe::BufferPoolOptions pool_options;
  pool_options.memory_domain = fe::MemoryDomain::GpuDevice;
  pool_options.size_classes.push_back({4096, 4, 0});
  auto pool = fe::BufferPool::create(std::move(pool_options));
  REQUIRE(pool.ok());
  const fe::BufferPool host = fe_test::make_pool(4096, 4);
  fe_test::NodeHooks source;
  source.process = [&](fe::ProcessContext& ctx) {
    const fe::BufferHandle bytes = fe_test::make_filled(host, 4096);
    FE_ASSIGN_OR_RETURN(fe::WritableLease lease, pool->acquire(4096));
    fe::DeviceBackend* backend = lease.device_backend();
    FE_ASSIGN_OR_RETURN(fe::DeviceFence fence,
                        backend->copy_to_device({}, bytes.data(), lease.device_memory(), 0, 4096));
    FE_RETURN_IF_ERROR(backend->wait(fence));
    fe::Packet packet;
    packet.header().sequence = 1;
    FE_RETURN_IF_ERROR(packet.add_payload(fe::BufferView(std::move(lease).publish())));
    ctx.source_done();
    return ctx.emit(0, std::move(packet));
  };
  fe::NodeDescriptor gpu = fe_test::describe("t.gpu.source", {}, {"out"});
  gpu.outputs[0].memory_domain = fe::MemoryDomain::GpuDevice;
  fe_test::add_type(plugins.registry, gpu, source);
  REQUIRE(plugins.registry.descriptor("fe.test.annotate")->inputs[0].memory_domain ==
          fe::MemoryDomain::HostHeap);

  fe::GraphBuilder builder("gpu", plugins.registry);
  builder.add_node("gpu", "t.gpu.source")
      .add_node("annotate", "fe.test.annotate")
      .connect({"gpu", "out"}, {"annotate", "in"})
      .add_output("out", {"annotate", "out"});
  const fe::GraphRevision graph = fe_test::build(builder);
  REQUIRE(graph.transfers().size() == 1);
  CHECK(graph.transfers()[0].from_domain == fe::MemoryDomain::GpuDevice);
  CHECK(graph.transfers()[0].to_domain == fe::MemoryDomain::HostHeap);
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(graph);
  REQUIRE(instance.ok());
  auto result = (*instance)->run_single_shot({});
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  const auto& out = result->outputs.at("out");
  REQUIRE(out.size() == 1);
  const fe::BufferView& view = out[0]->payload(0);
  CHECK(view.memory_domain() == fe::MemoryDomain::HostHeap);
  REQUIRE(view.length() == 4096);
  bool same = true;
  for (std::size_t i = 0; i < 4096; ++i) {
    same = same && view.data()[i] == static_cast<std::byte>(i % 251);
  }
  CHECK(same);
  CHECK(device->stats().downloads == 1);
}
