// Recording (FR-REC-001..006): points, levels, filters, the pre-record ring and trigger
// windows, timeline and artifact manifests, consistency metadata, and the reader.
#include "flowengine/recording/recording.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/codec.h"
#include "flowengine/copy_stats.h"
#include "flowengine/device_backend.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/recording/reader.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "artifact_read_support.h"
#include "config_support.h"
#include "doctest/doctest.h"
#include "engine_support.h"
#include "recording_support.h"
#include "run_support.h"
#include "stream_support.h"
#include "test_support.h"

namespace {

namespace fs = std::filesystem;
namespace rec = fe::recording;
using rec::EntryKind;
using rec::PointKind;
using rec::RecordLevel;

fe::SingleShotRequest packets_request(const fe::BufferPool& pool, std::uint64_t first,
                                      std::uint64_t count, std::size_t bytes = 0) {
  fe::SingleShotRequest request;
  for (std::uint64_t i = first; i < first + count; ++i) {
    request.inputs["in"].push_back(fe_test::data_packet(pool, i, bytes, i % 2));
  }
  return request;
}

std::vector<std::uint64_t> frames(const std::vector<rec::RecordedPacket>& packets) {
  std::vector<std::uint64_t> result;
  for (const rec::RecordedPacket& packet : packets) {
    result.push_back(packet.packet->header().sequence);
  }
  return result;
}

std::size_t count_kind(const std::vector<rec::RecordingEntry>& entries, EntryKind kind) {
  return static_cast<std::size_t>(std::count_if(
      entries.begin(), entries.end(), [kind](const auto& entry) { return entry.kind == kind; }));
}

// Test-only chunk transform (not a real codec): XOR with a constant.
class XorCodec final : public rec::RecordingCodec {
 public:
  std::uint32_t id() const noexcept override { return 2000; }
  std::string_view name() const noexcept override { return "test-xor"; }
  fe::Status encode(const std::vector<std::uint8_t>& input,
                    std::vector<std::uint8_t>& output) override {
    output = input;
    for (std::uint8_t& byte : output) {
      byte ^= 0x5AU;
    }
    return {};
  }
  fe::Status decode(const std::vector<std::uint8_t>& input,
                    std::vector<std::uint8_t>& output) override {
    return encode(input, output);
  }
};

class CountingSink final : public fe::LogSink {
 public:
  void write(const fe::LogRecord& /*record*/) noexcept override { ++count; }
  std::atomic<int> count{0};
};

}  // namespace

TEST_CASE("each packet level and point kind records what it should, without copies") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = fe_test::fan_graph(registry);
  fe_test::ScratchDir dir;
  fe::CopyStats copies;
  const fe::BufferPool pool = fe_test::make_pool(4096, 16, &copies);

  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path() + "/rec";
  rec::RecordingPoint out = fe_test::point(PointKind::OutputPort, RecordLevel::HeaderOnly);
  out.node = "pass";
  out.port = "out";
  rec::RecordingPoint in = fe_test::point(PointKind::InputPort, RecordLevel::HeaderMetadata);
  in.node = "b";
  in.port = "in";
  rec::RecordingPoint edge = fe_test::point(PointKind::Edge, RecordLevel::FullPayload);
  edge.edge = "input:in->pass.in";
  rec::RecordingPoint run = fe_test::point(PointKind::Run, RecordLevel::HeaderMetadata);
  run.graph = "fan";
  rec::RecordingPoint other = fe_test::point(PointKind::Run, RecordLevel::HeaderOnly);
  other.graph = "another-graph";
  policy.points = {out, in, edge, run, other};
  policy.redact_metadata_keys = {"secret"};
  auto recorder = fe_test::make_recorder(policy);
  {
    fe::EngineOptions options;
    options.hooks.packet_tap = recorder->tap();
    options.hooks.copy_stats = &copies;
    const auto engine = fe_test::make_engine(std::move(options));
    REQUIRE(engine->run_single_shot(graph, packets_request(pool, 0, 3, 100)).ok());
  }
  REQUIRE(recorder->stop().ok());
  CHECK(copies.snapshot().copies == 0);  // FR-REC-007: the tap shares, never copies

  const auto reader = fe_test::open_recording(policy.directory);
  const rec::RecordingInfo& info = reader->info();
  const std::vector<rec::RecordingEntry> entries = fe_test::read_entries(*reader);
  REQUIRE(info.channels.size() == 5);  // out, in, edge, run x 2 output ports

  const std::uint32_t out_channel = fe_test::channel_of(info, 0);
  REQUIRE(out_channel != 0);
  CHECK(info.channel(out_channel)->edge == "pass.out->a.in");  // once per packet, not per edge
  const auto out_packets = fe_test::data_packets(entries, out_channel);
  REQUIRE(out_packets.size() == 3);
  for (const rec::RecordedPacket& packet : out_packets) {
    CHECK(packet.level == RecordLevel::HeaderOnly);
    CHECK(packet.packet->metadata().empty());
    CHECK(packet.packet->payload_count() == 0);
    CHECK(packet.payload_count == 1);
    CHECK(packet.payload_bytes == 100);
  }
  CHECK(frames(out_packets) == std::vector<std::uint64_t>{0, 1, 2});

  const std::uint32_t in_channel = fe_test::channel_of(info, 1);
  CHECK(info.channel(in_channel)->edge == "pass.out->b.in");
  CHECK(info.channel(in_channel)->to_node == "b");
  const auto in_packets = fe_test::data_packets(entries, in_channel);
  REQUIRE(in_packets.size() == 3);
  for (const rec::RecordedPacket& packet : in_packets) {
    CHECK(packet.level == RecordLevel::HeaderMetadata);
    CHECK(*packet.packet->metadata().get<std::string>("device") == "cam0");
    CHECK(*packet.packet->metadata().get<std::string>("secret") == "<redacted>");
    CHECK(packet.packet->payload_count() == 0);
  }

  const auto edge_packets = fe_test::data_packets(entries, fe_test::channel_of(info, 2));
  REQUIRE(edge_packets.size() == 3);
  for (const rec::RecordedPacket& packet : edge_packets) {
    CHECK(packet.level == RecordLevel::FullPayload);
    REQUIRE(packet.packet->payload_count() == 1);
    const fe::BufferView& view = packet.packet->payload(0);
    REQUIRE(view.length() == 100);
    for (std::size_t i = 0; i < view.length(); ++i) {
      REQUIRE(view.data()[i] == static_cast<std::byte>(i % 251));
    }
  }

  // Run: every output port once (the graph input and pass.out).
  std::vector<std::string> run_edges;
  for (const rec::RecordedChannel& channel : info.channels) {
    if (channel.point == 3) {
      run_edges.push_back(channel.edge);
      CHECK(fe_test::data_packets(entries, channel.id).size() == 3);
    }
  }
  std::sort(run_edges.begin(), run_edges.end());
  CHECK(run_edges == std::vector<std::string>{"input:in->pass.in", "pass.out->a.in"});
  CHECK(fe_test::channel_of(info, 4) == 0);  // another graph

  // Control packets: one End-of-Stream per channel.
  std::size_t control = 0;
  for (const rec::RecordingEntry& entry : entries) {
    control += entry.kind == EntryKind::Packet && entry.packet.control ? 1 : 0;
  }
  CHECK(control == 5);
  // Entries come in sequence order.
  for (std::size_t i = 1; i < entries.size(); ++i) {
    CHECK(entries[i - 1].sequence < entries[i].sequence);
  }
  const rec::RecorderStats stats = recorder->stats();
  CHECK(stats.packets_recorded == 20);
  CHECK(stats.packets_dropped == 0);
  CHECK(stats.state == rec::RecorderState::Stopped);
}

TEST_CASE("filters: stream key, device, frame range, event time and sampling") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = fe_test::fan_graph(registry);
  const fe::BufferPool pool = fe_test::make_pool(64, 4);
  struct Case {
    const char* name;
    rec::RecordFilter filter;
    std::vector<std::uint64_t> expected;
  };
  std::vector<Case> cases(5);
  cases[0].name = "stream key";
  cases[0].filter.stream_keys = {1};
  cases[0].expected = {1, 3, 5, 7, 9};
  cases[1].name = "frame range";
  cases[1].filter.min_frame = 3;
  cases[1].filter.max_frame = 5;
  cases[1].expected = {3, 4, 5};
  cases[2].name = "event time";
  cases[2].filter.min_event_time_ns = 7000;
  cases[2].expected = {7, 8, 9};
  cases[3].name = "sampling";
  cases[3].filter.sample_every = 4;
  cases[3].expected = {0, 4, 8};
  cases[4].name = "device";
  cases[4].filter.devices = {"cam1"};
  cases[4].expected = {6};
  for (const Case& c : cases) {
    INFO(c.name);
    fe_test::ScratchDir dir;
    rec::RecordingPolicy policy;
    policy.limits.max_total_bytes = rec::kUnboundedCapacity;
    policy.directory = dir.path();
    rec::RecordingPoint edge = fe_test::point(PointKind::Edge, RecordLevel::HeaderOnly);
    edge.edge = "input:in->pass.in";
    policy.points = {edge};
    policy.filter = c.filter;
    auto recorder = fe_test::make_recorder(policy);
    {
      fe::EngineOptions options;
      options.hooks.packet_tap = recorder->tap();
      const auto engine = fe_test::make_engine(std::move(options));
      fe::SingleShotRequest request = packets_request(pool, 0, 10);
      REQUIRE(request.inputs["in"][6].metadata().set_string("device", "cam1").ok());
      REQUIRE(engine->run_single_shot(graph, std::move(request)).ok());
    }
    REQUIRE(recorder->stop().ok());
    const auto reader = fe_test::open_recording(policy.directory);
    CHECK(frames(fe_test::data_packets(fe_test::read_entries(*reader))) == c.expected);
    const rec::RecorderStats stats = recorder->stats();
    CHECK(stats.packets_filtered + stats.packets_sampled_out == 10 - c.expected.size());
  }
}

TEST_CASE("a trigger writes the pre-window ring and records the post-window (FR-REC-004)") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = fe_test::fan_graph(registry);
  // The ring keeps the payloads of the packets it holds.
  const fe::BufferPool pool = fe_test::make_pool(64, 32);
  fe_test::ScratchDir dir;
  fe_test::FakeClock clock;
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path();
  rec::RecordingPoint edge = fe_test::point(PointKind::Edge, RecordLevel::FullPayload);
  edge.edge = "input:in->pass.in";
  policy.points = {edge};
  policy.mode = rec::RecordMode::Triggered;
  policy.trigger.pre_window_ns = 300;
  policy.trigger.post_window_ns = 200;
  policy.record_control = false;
  rec::RecorderOptions options;
  options.clock = clock.function();
  auto recorder = fe_test::make_recorder(policy, options);
  constexpr std::int64_t kBase = 1'000'000;
  {
    fe::EngineOptions engine_options;
    engine_options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(engine_options));
    for (std::uint64_t t = 0; t < 20; ++t) {
      clock.set(kBase + static_cast<std::int64_t>(t) * 100);
      REQUIRE(engine->run_single_shot(graph, packets_request(pool, t, 1, 16)).ok());
      if (t == 9) {
        clock.set(kBase + 950);
        REQUIRE(recorder->trigger("manual").ok());
      }
    }
  }
  const rec::RecorderStats stats = recorder->stats();
  CHECK(stats.triggers == 1);
  CHECK(stats.ring_packets > 0);  // packets after the post-window wait in the ring
  REQUIRE(recorder->stop().ok());
  CHECK(recorder->trigger("late").code() == fe::StatusCode::FailedPrecondition);

  const auto reader = fe_test::open_recording(policy.directory);
  const std::vector<rec::RecordingEntry> entries = fe_test::read_entries(*reader);
  // Pre-window [650, 950]: frames 7, 8, 9; post-window (950, 1150]: frames 10, 11.
  CHECK(frames(fe_test::data_packets(entries)) == std::vector<std::uint64_t>{7, 8, 9, 10, 11});
  REQUIRE(count_kind(entries, EntryKind::Trigger) == 1);
  for (const rec::RecordingEntry& entry : entries) {
    if (entry.kind == EntryKind::Trigger) {
      CHECK(entry.trigger.reason == "manual");
      CHECK(entry.trigger.window_from_ns == kBase + 650);
      CHECK(entry.trigger.window_to_ns == kBase + 1150);
    } else if (entry.kind == EntryKind::Packet) {
      CHECK(entry.time_ns ==
            kBase + static_cast<std::int64_t>(entry.packet.packet->header().sequence) * 100);
      CHECK(entry.packet.packet->payload_count() == 1);
    }
  }
}

TEST_CASE("an error event of the engine triggers the recording (anomaly trigger)") {
  fe::NodeRegistry registry;
  fe_test::NodeHooks fail;
  fail.process = [](fe::ProcessContext& ctx) {
    if (ctx.input(0)->header().sequence == 5) {
      return fe::Status(fe::StatusCode::DataLoss, "frame 5 is broken");
    }
    return fe::Status();
  };
  fe_test::add_type(registry, fe_test::describe("t.check", {"in"}, {}), fail);
  fe::GraphBuilder builder("checked", registry);
  builder.add_node("check", "t.check").add_input("in", {"check", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);
  const fe::BufferPool pool = fe_test::make_pool(64, 4);
  fe_test::ScratchDir dir;
  fe_test::FakeClock clock;
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path();
  rec::RecordingPoint edge = fe_test::point(PointKind::Edge, RecordLevel::HeaderOnly);
  edge.edge = "input:in->check.in";
  policy.points = {edge};
  policy.mode = rec::RecordMode::Triggered;
  policy.trigger.pre_window_ns = 300;
  policy.trigger.post_window_ns = 200;
  policy.trigger.error_codes = {fe::StatusCode::DataLoss};
  policy.record_control = false;
  rec::RecorderOptions options;
  options.clock = clock.function();
  auto recorder = fe_test::make_recorder(policy, options);
  constexpr std::int64_t kBase = 1'000'000;
  {
    fe::EngineOptions engine_options;
    engine_options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(engine_options));
    REQUIRE(recorder->attach(*engine).ok());
    CHECK(recorder->attach(*engine).code() == fe::StatusCode::FailedPrecondition);
    for (std::uint64_t t = 0; t < 10; ++t) {
      clock.set(kBase + static_cast<std::int64_t>(t) * 100);
      const bool ok = engine->run_single_shot(graph, packets_request(pool, t, 1)).ok();
      CHECK(ok == (t != 5));
      if (t == 5) {
        REQUIRE(fe_test::eventually([&] { return recorder->stats().triggers >= 1; }));
        // Let the pump settle every event of the failure before the clock moves on.
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
      }
    }
  }
  REQUIRE(recorder->stop().ok());
  const auto reader = fe_test::open_recording(policy.directory);
  const std::vector<rec::RecordingEntry> entries = fe_test::read_entries(*reader);
  // Pre-window [200, 500]: frames 2..5; post-window (500, 700]: frames 6, 7.
  CHECK(frames(fe_test::data_packets(entries)) == std::vector<std::uint64_t>{2, 3, 4, 5, 6, 7});
  bool found = false;
  for (const rec::RecordingEntry& entry : entries) {
    if (entry.kind == EntryKind::Trigger) {
      found = true;
      CHECK(entry.trigger.reason.find("frame 5 is broken") != std::string::npos);
    }
  }
  CHECK(found);
}

TEST_CASE("timeline, config epoch timeline, artifact manifests and phase points of a Run Plan") {
  fe::NodeRegistry registry;
  fe_test::ScratchDir dir;
  const fe::BufferPool pool = fe_test::make_pool(256, 8);
  fe_test::add_emitter_type(registry, "t.emit", [&pool](fe::ProcessContext& ctx) {
    FE_RETURN_IF_ERROR(
        ctx.phase().publish_artifact("blob", fe::BufferView(fe_test::make_filled(pool, 64))));
    FE_RETURN_IF_ERROR(ctx.emit(0, fe_test::seq_packet(1)));
    return ctx.emit(0, fe_test::seq_packet(2));
  });
  fe::PhaseOptions main;
  main.artifacts = {{"blob", "test.blob", 1, fe::StorageDomain::Memory, true}};
  fe::RunPlanBuilder builder("plan");
  builder.set_phase(fe::PhaseKind::Main, fe_test::emitter_graph(registry, "main", "t.emit"), main);
  const fe::RunPlan plan = fe_test::build_plan(builder);

  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path() + "/rec";
  rec::RecordingPoint phase_packets = fe_test::point(PointKind::Phase, RecordLevel::HeaderOnly);
  rec::RecordingPoint finalize_packets = phase_packets;
  finalize_packets.phase = fe::PhaseKind::Finalize;
  rec::RecordingPoint manifest = fe_test::point(PointKind::Phase, RecordLevel::ArtifactManifest);
  rec::RecordingPoint timeline = fe_test::point(PointKind::Run, RecordLevel::Timeline);
  policy.points = {phase_packets, finalize_packets, manifest, timeline};
  policy.user_metadata = {{"random_seed", "42"}};
  CountingSink forwarded;
  rec::RecorderOptions options;
  options.forward_log_sink = &forwarded;
  auto recorder = fe_test::make_recorder(policy, options);
  REQUIRE(recorder->describe(plan).ok());
  {
    fe::EngineOptions engine_options = fe_test::artifact_engine(dir);
    engine_options.hooks.packet_tap = recorder->tap();
    engine_options.hooks.log_sink = recorder->log_sink();
    const auto engine = fe_test::make_engine(std::move(engine_options));
    REQUIRE(recorder->attach(*engine).ok());
    CHECK(fe_test::run_to_end(*engine, plan).outcome == fe::RunOutcome::Succeeded);

    // A config commit is recorded with or without a Timeline point.
    fe_test::ConfigProbe probe;
    fe::NodeRegistry config_registry;
    fe_test::register_config_types(config_registry, probe);
    auto instance = fe_test::instantiate(*engine, fe_test::chain_graph(config_registry));
    REQUIRE(instance->commit_config(fe_test::gains(1, 2, 3, fe::EffectBoundary::NextPacket)).ok());

    fe::LogRecord record;
    record.level = fe::LogLevel::Warn;
    record.component = "test";
    record.message = "custom log line";
    record.graph = "main";
    recorder->log_sink()->write(record);
    REQUIRE(fe_test::eventually([&] { return recorder->stats().timeline_recorded >= 4; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  REQUIRE(recorder->stop().ok());
  CHECK(forwarded.count.load() >= 1);

  const auto reader = fe_test::open_recording(policy.directory);
  const rec::RecordingInfo& info = reader->info();
  const std::vector<rec::RecordingEntry> entries = fe_test::read_entries(*reader);

  // Phase point: the Main phase's packets.
  const std::uint32_t phase_channel = fe_test::channel_of(info, 0);
  REQUIRE(phase_channel != 0);
  REQUIRE(info.channel(phase_channel)->phase.has_value());
  CHECK(*info.channel(phase_channel)->phase == fe::PhaseKind::Main);
  CHECK(info.channel(phase_channel)->plan_run_id != 0);
  CHECK(frames(fe_test::data_packets(entries, phase_channel)) == std::vector<std::uint64_t>{1, 2});
  CHECK(fe_test::channel_of(info, 1) == 0);  // no Finalize phase

  // Artifact manifest.
  REQUIRE(count_kind(entries, EntryKind::Artifact) == 1);
  for (const rec::RecordingEntry& entry : entries) {
    if (entry.kind == EntryKind::Artifact) {
      CHECK(entry.artifact.name == "blob");
      CHECK(entry.artifact.phase == fe::PhaseKind::Main);
      CHECK(entry.artifact.size == 64);
      CHECK(entry.artifact.producer_node == "emit");
    }
  }

  // Timeline: Run Plan audit, run states, the config commit and the log line.
  bool run_finished = false;
  bool committed = false;
  bool logged = false;
  bool run_state = false;
  for (const rec::RecordingEntry& entry : entries) {
    if (entry.kind != EntryKind::Timeline) {
      continue;
    }
    const rec::TimelineEntry& item = entry.timeline;
    for (const auto& [key, value] : item.details) {
      run_finished = run_finished || (key == "run_event" && value == "RunFinished");
      committed = committed || (key == "config.epoch" && value == "2");
    }
    run_state = run_state || item.event.kind == fe::EventKind::RunStateChanged;
    logged = logged || (item.log && item.event.message == "custom log line" &&
                        item.event.severity == fe::LogLevel::Warn);
  }
  CHECK(run_finished);
  CHECK(committed);
  CHECK(logged);
  CHECK(run_state);

  // Consistency metadata (FR-REC-006, NFR-DET-001).
  CHECK(info.format_major == rec::kFormatMajor);
  CHECK(!info.metadata_value("fe.engine.version").empty());
  CHECK(!info.metadata_value("fe.platform").empty());
  CHECK(!info.metadata_value("fe.arch").empty());
  CHECK(!info.metadata_value("fe.compiler").empty());
  CHECK(!info.metadata_value("fe.recording.id").empty());
  CHECK(info.metadata_value("fe.policy.point.3") == "Run Timeline");
  CHECK(info.metadata_value("random_seed") == "42");
  REQUIRE(info.plans.size() == 1);
  CHECK(info.plans[0].name == "plan");
  CHECK(info.plans[0].revision == plan.revision());
  REQUIRE(info.plans[0].phases.size() == 1);
  CHECK(info.plans[0].phases[0].graph == "main");
  const auto main_graph = std::find_if(info.graphs.begin(), info.graphs.end(),
                                       [](const auto& g) { return g.name == "main"; });
  REQUIRE(main_graph != info.graphs.end());
  REQUIRE(main_graph->nodes.size() == 1);
  CHECK(main_graph->nodes[0].type_id == "t.emit");
  CHECK(main_graph->nodes[0].version == fe::SemVer{1, 0, 0});
  CHECK(main_graph->nodes[0].implementation_version == "test");
  REQUIRE(main_graph->nodes[0].outputs.size() == 1);
  CHECK(main_graph->nodes[0].outputs[0].data_type == "test.frame");
  CHECK(main_graph->edges.size() == 1);
  // The Membership Epoch of the Main phase's instance (format 1.3).
  const auto main_membership =
      std::find_if(info.memberships.begin(), info.memberships.end(),
                   [](const rec::RecordedMembership& m) { return m.graph == "main"; });
  REQUIRE(main_membership != info.memberships.end());
  CHECK(main_membership->graph_revision == main_graph->revision);
  CHECK(main_membership->phase == fe::PhaseKind::Main);
  CHECK(main_membership->plan_run_id != 0);
  CHECK(main_membership->membership_epoch == 1);
  CHECK(!info.clock_syncs.empty());
  REQUIRE(info.segments.size() == 1);
  CHECK(info.segments[0].complete);
  CHECK(!info.truncated);
  CHECK(info.statistic("artifacts_recorded") == 1);
}

TEST_CASE("a recording holds the artifacts it lists while its directory exists (FR-ART-004)") {
  fe_test::ScratchDir dir;
  fe_test::ArtifactSource source;
  fe::ArtifactPolicy keep_one;
  keep_one.keep_last = 1;
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path() + "/rec";
  policy.points = {fe_test::point(PointKind::Run, RecordLevel::ArtifactManifest)};
  fe::EngineOptions engine_options = fe_test::artifact_engine(dir);
  engine_options.artifact_directory = dir.path() + "/artifacts";
  const auto engine = fe_test::make_engine(std::move(engine_options));
  auto recorder = fe_test::make_recorder(policy);
  REQUIRE(recorder->attach(*engine).ok());
  const fe_test::ArtifactSource::Published first = source.publish(*engine, "v1", keep_one);
  REQUIRE(recorder->stop().ok());
  // The recording holds by its absolute directory.
  const std::string name = fs::absolute(policy.directory).lexically_normal().string();
  fe::ArtifactCatalog catalog = engine->artifacts();
  CHECK(catalog.entry(first.file.info().id)->recordings == std::vector<std::string>{name});
  // Retention keeps what the stopped recording lists...
  (void)source.publish(*engine, "v2", keep_one);
  CHECK(catalog.find(first.file.info().id).ok());
  CHECK(catalog.find(first.blob.info().id).ok());
  // ...until the recording is removed.
  fs::remove_all(policy.directory);
  std::vector<std::uint64_t> expected{first.file.info().id, first.blob.info().id};
  std::sort(expected.begin(), expected.end());
  CHECK(catalog.sweep() == expected);
}

TEST_CASE("the reader seeks by time and sequence and reads one channel") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = fe_test::fan_graph(registry);
  const fe::BufferPool pool = fe_test::make_pool(64, 4);
  fe_test::ScratchDir dir;
  fe_test::FakeClock clock;
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path();
  rec::RecordingPoint a = fe_test::point(PointKind::Edge, RecordLevel::HeaderOnly);
  a.edge = "pass.out->a.in";
  rec::RecordingPoint b = a;
  b.edge = "pass.out->b.in";
  policy.points = {a, b};
  policy.record_control = false;
  policy.limits.chunk_bytes = 400;  // many chunks
  rec::RecorderOptions options;
  options.clock = clock.function();
  auto recorder = fe_test::make_recorder(policy, options);
  {
    fe::EngineOptions engine_options;
    engine_options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(engine_options));
    for (std::uint64_t t = 0; t < 40; ++t) {
      clock.set(static_cast<std::int64_t>(t) * 10);
      REQUIRE(engine->run_single_shot(graph, packets_request(pool, t, 1)).ok());
    }
  }
  REQUIRE(recorder->stop().ok());
  const auto reader = fe_test::open_recording(policy.directory);
  const rec::RecordingInfo& info = reader->info();
  CHECK(info.chunks.size() > 5);
  CHECK(info.packets == 80);
  const std::uint32_t channel_b = fe_test::channel_of(info, 1);

  rec::ReadQuery only_b;
  only_b.channels = {channel_b};
  const auto b_entries = fe_test::read_entries(*reader, only_b);
  CHECK(b_entries.size() == 40);

  rec::RecordingCursor cursor = reader->cursor(only_b);
  cursor.seek_time(250);
  rec::RecordingEntry entry;
  REQUIRE(cursor.next(entry).value());
  CHECK(entry.time_ns == 250);
  CHECK(entry.packet.packet->header().sequence == 25);
  CHECK(entry.packet.channel == channel_b);

  const std::uint64_t target = b_entries[30].sequence;
  cursor.seek_sequence(target);
  REQUIRE(cursor.next(entry).value());
  CHECK(entry.sequence == target);
  CHECK(entry.packet.packet->header().sequence == 30);
  std::size_t rest = 1;
  while (cursor.next(entry).value()) {
    ++rest;
  }
  CHECK(rest == 10);

  rec::ReadQuery window;
  window.from_time_ns = 100;
  window.to_time_ns = 190;
  CHECK(fe_test::read_entries(*reader, window).size() == 20);  // 10 frames x 2 channels
}

TEST_CASE("a recording cut off mid-write is readable up to the last complete chunk") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = fe_test::fan_graph(registry);
  const fe::BufferPool pool = fe_test::make_pool(256, 64);
  fe_test::ScratchDir dir;
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path() + "/rec";
  rec::RecordingPoint edge = fe_test::point(PointKind::Edge, RecordLevel::FullPayload);
  edge.edge = "input:in->pass.in";
  policy.points = {edge};
  policy.limits.chunk_bytes = 1024;
  auto recorder = fe_test::make_recorder(policy);
  {
    fe::EngineOptions options;
    options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(options));
    for (std::uint64_t i = 0; i < 6; ++i) {
      REQUIRE(engine->run_single_shot(graph, packets_request(pool, i * 10, 10, 200)).ok());
    }
  }
  REQUIRE(recorder->stop().ok());
  const auto full = fe_test::open_recording(policy.directory);
  REQUIRE(full->info().segments.size() == 1);
  const std::string segment = full->info().segments[0].path;
  const std::vector<rec::ChunkInfo> chunks = full->info().chunks;
  REQUIRE(chunks.size() > 6);
  const std::string bytes = fe_test::read_file(segment);

  const auto packets_before = [&](std::size_t chunk) {
    std::uint64_t packets = 0;
    for (std::size_t i = 0; i < chunk; ++i) {
      packets += chunks[i].packets;
    }
    return packets;
  };
  struct Cut {
    const char* name;
    std::string content;
    std::size_t complete_chunks;
  };
  std::vector<Cut> cuts;
  cuts.push_back({"inside chunk 5", bytes.substr(0, chunks[5].offset + 40), 5});
  cuts.push_back({"at chunk 5", bytes.substr(0, chunks[5].offset), 5});
  cuts.push_back({"inside the footer", bytes.substr(0, bytes.size() - 10), chunks.size()});
  std::string corrupted = bytes;
  corrupted[chunks[3].offset + 60] = static_cast<char>(corrupted[chunks[3].offset + 60] ^ 0x1);
  // A crash leaves no footer: the scan stops at the damaged chunk.
  cuts.push_back({"corrupt chunk 3", corrupted.substr(0, bytes.size() - 10), 3});
  for (const Cut& cut : cuts) {
    INFO(cut.name);
    const std::string path = dir.path() + "/cut.ferec";
    fe_test::write_file(path, cut.content);
    const auto reader = fe_test::open_recording(path);
    const rec::RecordingInfo& info = reader->info();
    CHECK(info.truncated);
    CHECK(!info.segments[0].complete);
    CHECK(!info.segments[0].truncation.empty());
    CHECK(info.chunks.size() == cut.complete_chunks);
    CHECK(info.channels.size() == 1);
    CHECK(info.graphs.size() == 1);
    const auto entries = fe_test::read_entries(*reader);
    std::uint64_t packets = 0;
    for (const rec::RecordingEntry& e : entries) {
      packets += e.kind == EntryKind::Packet ? 1 : 0;
    }
    CHECK(packets == packets_before(cut.complete_chunks));
  }
  // A damaged summary (footer intact) falls back to scanning: every chunk stays readable.
  std::string summary_damaged = bytes;
  const std::size_t last_chunk_end = bytes.size() - 200;
  summary_damaged[last_chunk_end] = static_cast<char>(summary_damaged[last_chunk_end] ^ 0x1);
  fe_test::write_file(dir.path() + "/summary.ferec", summary_damaged);
  {
    const auto reader = fe_test::open_recording(dir.path() + "/summary.ferec");
    CHECK(reader->info().truncated);
    CHECK(reader->info().chunks.size() == chunks.size());
    CHECK(reader->info().channels.size() == 1);
    CHECK(fe_test::read_entries(*reader).size() == full->info().entries);
  }
  // A closed segment is read through its index: the damage shows when the chunk is read.
  const std::string damaged = dir.path() + "/damaged.ferec";
  fe_test::write_file(damaged, corrupted);
  const auto closed = fe_test::open_recording(damaged);
  CHECK(!closed->info().truncated);
  CHECK(closed->read_all().status().code() == fe::StatusCode::DataLoss);
  // Not a recording / unsupported version.
  const std::string junk = dir.path() + "/junk.ferec";
  fe_test::write_file(junk, "definitely not a recording");
  CHECK(rec::RecordingReader::open(junk).status().code() == fe::StatusCode::InvalidArgument);
  std::string future = bytes;
  future[8] = 9;  // major version 9
  fe_test::write_file(junk, future);
  CHECK(rec::RecordingReader::open(junk).status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(rec::RecordingReader::open(dir.path() + "/missing").status().code() ==
        fe::StatusCode::NotFound);
  // A segment a writer has just rolled over to is still empty: nothing in it yet, not damage.
  // An empty first segment has no header and stays a DataLoss.
  const std::string rolled = dir.path() + "/rolled";
  fs::create_directories(rolled);
  fe_test::write_file(rolled + "/segment-000001.ferec", "");
  CHECK(rec::RecordingReader::open(rolled).status().code() == fe::StatusCode::DataLoss);
  fe_test::write_file(rolled + "/segment-000001.ferec", bytes);
  fe_test::write_file(rolled + "/segment-000002.ferec", "");
  {
    const auto reader = fe_test::open_recording(rolled);
    REQUIRE(reader->info().segments.size() == 2);
    CHECK(reader->info().truncated);
    CHECK(reader->info().segments[1].truncation == "no segment header yet");
    CHECK(reader->info().chunks.size() == chunks.size());
    CHECK(fe_test::read_entries(*reader).size() == full->info().entries);
  }
}

TEST_CASE("chunk codecs are pluggable and required for reading") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = fe_test::fan_graph(registry);
  const fe::BufferPool pool = fe_test::make_pool(64, 4);
  fe_test::ScratchDir dir;
  auto codec = std::make_shared<XorCodec>();
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path();
  rec::RecordingPoint edge = fe_test::point(PointKind::Edge, RecordLevel::FullPayload);
  edge.edge = "input:in->pass.in";
  policy.points = {edge};
  policy.compression = codec;
  auto recorder = fe_test::make_recorder(policy);
  {
    fe::EngineOptions options;
    options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(options));
    REQUIRE(engine->run_single_shot(graph, packets_request(pool, 0, 4, 32)).ok());
  }
  REQUIRE(recorder->stop().ok());
  const auto plain = fe_test::open_recording(dir.path());
  CHECK(plain->info().metadata_value("fe.policy.compression") == "test-xor");
  REQUIRE(!plain->info().chunks.empty());
  CHECK(plain->info().chunks[0].compression == 2000);
  CHECK(plain->read_all().status().code() == fe::StatusCode::FailedPrecondition);
  rec::ReaderOptions options;
  options.codecs = {codec};
  const auto decoded = fe_test::open_recording(dir.path(), options);
  CHECK(fe_test::data_packets(fe_test::read_entries(*decoded)).size() == 4);
}

TEST_CASE("a reader pool too small for a chunk's payloads names ReaderOptions::pool") {
  // A chunk's FullPayload payloads are restored into the reader's pool at once (and a replay's
  // graph keeps them while it holds the packets): nothing can wait for a buffer, so reading
  // fails, saying which pool to grow.
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = fe_test::fan_graph(registry);
  const fe::BufferPool pool = fe_test::make_pool(64, 8);
  fe_test::ScratchDir dir;
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path();
  rec::RecordingPoint edge = fe_test::point(PointKind::Edge, RecordLevel::FullPayload);
  edge.edge = "input:in->pass.in";
  policy.points = {edge};
  auto recorder = fe_test::make_recorder(policy);
  {
    fe::EngineOptions options;
    options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(options));
    REQUIRE(engine->run_single_shot(graph, packets_request(pool, 0, 4, 32)).ok());
  }
  REQUIRE(recorder->stop().ok());
  fe::BufferPoolOptions small;
  small.name = "small_reader";
  small.size_classes.push_back({64, 1, 0});
  rec::ReaderOptions options;
  options.pool = fe::BufferPool::create(std::move(small)).value();
  const auto reader = fe_test::open_recording(dir.path(), options);
  const fe::Result<std::vector<rec::RecordingEntry>> read = reader->read_all();
  REQUIRE_FALSE(read.ok());
  INFO(read.status().to_string());
  CHECK(read.status().code() == fe::StatusCode::ResourceExhausted);
  CHECK(read.status().message().find("pool 'small_reader'") != std::string::npos);
  CHECK(read.status().message().find("ReaderOptions::pool") != std::string::npos);
  CHECK(options.pool.stats().in_use_blocks == 0);
}

TEST_CASE("policy validation") {
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  CHECK(rec::validate_policy(policy).code() == fe::StatusCode::InvalidArgument);  // directory
  policy.directory = "somewhere";
  CHECK(rec::validate_policy(policy).code() == fe::StatusCode::InvalidArgument);  // no point
  policy.points = {fe_test::point(PointKind::Edge, RecordLevel::Timeline)};
  CHECK(rec::validate_policy(policy).message().find("Phase or Run") != std::string::npos);
  policy.points = {fe_test::point(PointKind::OutputPort, RecordLevel::HeaderOnly)};
  CHECK(rec::validate_policy(policy).message().find("node and a port") != std::string::npos);
  policy.points = {fe_test::point(PointKind::Run, RecordLevel::HeaderOnly)};
  CHECK(rec::validate_policy(policy).ok());
  policy.filter.sample_every = 0;
  CHECK(!rec::validate_policy(policy).ok());
  policy.filter.sample_every = 1;
  policy.limits.segment_bytes = 100;
  CHECK(!rec::validate_policy(policy).ok());
  policy.limits.segment_bytes = 1 << 20;
  policy.user_metadata = {{"fe.engine.version", "spoofed"}};
  CHECK(!rec::validate_policy(policy).ok());
  policy.user_metadata.clear();
  policy.trigger.pre_window_ns = -1;
  CHECK(!rec::validate_policy(policy).ok());
}

TEST_CASE("starting and stopping a recording publish Recording events (Web Studio follows them)") {
  fe_test::ScratchDir dir;
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path() + "/rec";
  policy.points = {fe_test::point(PointKind::Run, RecordLevel::HeaderOnly)};
  auto recorder = fe_test::make_recorder(policy);
  const auto engine = fe_test::make_engine();
  fe::SubscribeOptions only;
  only.kinds = fe::event_kind_bit(fe::EventKind::Recording);
  auto subscription = engine->subscribe(only).value();
  REQUIRE(recorder->attach(*engine).ok());
  REQUIRE(recorder->stop().ok());
  std::vector<fe::Event> events;
  for (fe::Result<fe::Event> event = subscription->poll(0); event.ok();
       event = subscription->poll(0)) {
    events.push_back(std::move(event).value());
  }
  REQUIRE(events.size() == 2);
  for (const fe::Event& event : events) {
    CHECK(event.component == "recording");
    CHECK(event.severity == fe::LogLevel::Info);
    CHECK(event.error.ok());
  }
  CHECK(events[0].message == "recording to '" + policy.directory + "'");
  CHECK(events[1].message == "recording stopped");
}

#ifdef FE_HAVE_DEBUG
TEST_CASE("a debug-tainted run is marked in the recording by Debug entries") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = fe_test::fan_graph(registry);
  const fe::BufferPool pool = fe_test::make_pool(64, 8);
  fe_test::ScratchDir dir;
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path();
  policy.points = {fe_test::point(PointKind::Run, RecordLevel::HeaderOnly)};
  auto recorder = fe_test::make_recorder(policy);
  std::uint64_t run_id = 0;
  {
    fe::EngineOptions engine_options;
    engine_options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(engine_options));
    REQUIRE(recorder->attach(*engine).ok());
    auto instance = std::move(engine->instantiate(graph)).value();
    auto session = std::move(instance->open_debug_session()).value();
    fe::BreakpointSpec spec;
    spec.kind = fe::BreakpointKind::BeforeActivation;
    spec.node = "a";
    REQUIRE(session->add_breakpoint(spec).ok());
    fe::RunOptions options;
    options.mode = fe::RunMode::FiniteBatch;
    options.inputs = packets_request(pool, 0, 2).inputs;
    REQUIRE(instance->start(std::move(options)).ok());
    fe::Result<fe::DebugStop> stop = session->wait_stop(30'000'000'000);
    REQUIRE(stop.ok());
    run_id = stop->run_id;
    session.reset();  // resumes the stop
    fe::Result<fe::RunResult> result = instance->wait(30'000'000'000);
    REQUIRE(result.ok());
    CHECK(result->stats.debug_tainted);
    REQUIRE(fe_test::eventually([&] { return recorder->stats().timeline_recorded >= 4; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  REQUIRE(recorder->stop().ok());
  const auto reader = fe_test::open_recording(policy.directory);
  CHECK(reader->info().format_minor == rec::kFormatMinor);
  bool tainted = false;
  bool stopped = false;
  for (const rec::RecordingEntry& entry : fe_test::read_entries(*reader)) {
    if (entry.kind != EntryKind::Debug) {
      CHECK(
          (entry.kind != EntryKind::Timeline || entry.timeline.event.kind != fe::EventKind::Debug));
      continue;
    }
    if (entry.debug.action == fe::DebugAction::Tainted) {
      tainted = true;
      CHECK(entry.debug.run_id == run_id);
      CHECK(entry.debug.graph == "fan");
    }
    if (entry.debug.action == fe::DebugAction::Stopped) {
      stopped = true;
      CHECK(entry.debug.node == "a");
      CHECK(entry.debug.point == fe::StopPoint::BeforeActivation);
      CHECK(entry.debug.stop != 0);
    }
  }
  CHECK(tainted);
  CHECK(stopped);
}

TEST_CASE("packet interventions are recorded as Intervention entries, their packets tapped") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = fe_test::fan_graph(registry);
  const fe::BufferPool pool = fe_test::make_pool(64, 8);
  fe_test::ScratchDir dir;
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path();
  policy.points = {fe_test::point(PointKind::Run, RecordLevel::HeaderOnly)};
  auto recorder = fe_test::make_recorder(policy);
  {
    fe::EngineOptions engine_options;
    engine_options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(engine_options));
    REQUIRE(recorder->attach(*engine).ok());
    auto instance = std::move(engine->instantiate(graph)).value();
    auto session = std::move(instance->open_debug_session()).value();
    fe::BreakpointSpec spec;
    spec.kind = fe::BreakpointKind::Edge;
    spec.edge = "pass.out->a.in";
    spec.condition = "sequence == 0";
    REQUIRE(session->add_breakpoint(spec).ok());
    fe::RunOptions options;
    options.mode = fe::RunMode::FiniteBatch;
    options.inputs = packets_request(pool, 0, 2).inputs;
    REQUIRE(instance->start(std::move(options)).ok());
    fe::Result<fe::DebugStop> stop = session->wait_stop(30'000'000'000);
    REQUIRE(stop.ok());
    REQUIRE(session->inject(stop->id, "pass.out->a.in", fe_test::data_packet(pool, 77)).ok());
    REQUIRE(session->duplicate(stop->id).ok());
    session.reset();  // resumes the stop
    fe::Result<fe::RunResult> result = instance->wait(30'000'000'000);
    REQUIRE(result.ok());
    REQUIRE(fe_test::eventually([&] { return recorder->stats().timeline_recorded >= 6; }));
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }
  REQUIRE(recorder->stop().ok());
  const auto reader = fe_test::open_recording(policy.directory);
  std::vector<fe::DebugAction> interventions;
  std::size_t injected_packets = 0;
  for (const rec::RecordingEntry& entry : fe_test::read_entries(*reader)) {
    if (entry.kind == EntryKind::Packet && !entry.packet.control &&
        entry.packet.packet->header().sequence == 77) {
      ++injected_packets;
    }
    if (entry.kind != EntryKind::Debug || entry.debug.action < fe::DebugAction::Injected) {
      continue;
    }
    interventions.push_back(entry.debug.action);
    CHECK(entry.debug.edge == "pass.out->a.in");
    CHECK(entry.debug.node == "a");
    CHECK(entry.debug.has_packet);
    CHECK(entry.debug.packet_sequence ==
          (entry.debug.action == fe::DebugAction::Injected ? 77U : 0U));
  }
  CHECK(interventions ==
        std::vector<fe::DebugAction>{fe::DebugAction::Injected, fe::DebugAction::Duplicated});
  CHECK(injected_packets == 1);  // the injected packet reached the tap of its edge
}
#endif  // FE_HAVE_DEBUG

TEST_CASE(
    "a GpuDevice payload is recorded without its bytes; the host side of its transfer in full") {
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
  fe::BufferPoolOptions pool_options;
  pool_options.memory_domain = fe::MemoryDomain::GpuDevice;
  pool_options.size_classes.push_back({256, 4, 0});
  auto pool = fe::BufferPool::create(std::move(pool_options));
  REQUIRE(pool.ok());
  const fe::BufferPool host = fe_test::make_pool(256, 4);
  constexpr std::uint64_t kCount = 3;
  auto next = std::make_shared<std::atomic<std::uint64_t>>(0);
  fe_test::NodeHooks source;
  source.process = [&, next](fe::ProcessContext& ctx) {
    const std::uint64_t seq = next->fetch_add(1);
    const fe::BufferHandle bytes = fe_test::make_filled(host, 256);
    FE_ASSIGN_OR_RETURN(fe::WritableLease lease, pool->acquire(256));
    fe::DeviceBackend* backend = lease.device_backend();
    FE_ASSIGN_OR_RETURN(fe::DeviceFence fence,
                        backend->copy_to_device({}, bytes.data(), lease.device_memory(), 0, 256));
    FE_RETURN_IF_ERROR(backend->wait(fence));
    fe::Packet packet;
    packet.header().sequence = seq;
    FE_RETURN_IF_ERROR(packet.metadata().set_int("seq", static_cast<std::int64_t>(seq)));
    FE_RETURN_IF_ERROR(packet.add_payload(fe::BufferView(std::move(lease).publish())));
    if (seq + 1 == kCount) {
      ctx.source_done();
    }
    return ctx.emit(0, std::move(packet));
  };
  fe::NodeRegistry registry;
  fe::NodeDescriptor gpu = fe_test::describe("t.gpu", {}, {"out"});
  gpu.outputs[0].memory_domain = fe::MemoryDomain::GpuDevice;
  fe_test::add_type(registry, gpu, source);
  fe_test::add_type(registry, fe_test::describe("t.sink", {"in"}, {}), {});
  fe::GraphBuilder builder("gpu", registry);
  builder.add_node("gpu", "t.gpu")
      .add_node("sink", "t.sink")
      .connect({"gpu", "out"}, {"sink", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);

  fe_test::ScratchDir dir;
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path() + "/rec";
  rec::RecordingPoint device_side = fe_test::point(PointKind::OutputPort, RecordLevel::FullPayload);
  device_side.node = "gpu";
  device_side.port = "out";
  rec::RecordingPoint host_side = fe_test::point(PointKind::InputPort, RecordLevel::FullPayload);
  host_side.node = "sink";
  host_side.port = "in";
  // The edge as connected: the edge into its inserted transfer (the device side).
  rec::RecordingPoint edge = fe_test::point(PointKind::Edge, RecordLevel::FullPayload);
  edge.edge = "gpu.out->sink.in";
  policy.points = {device_side, host_side, edge};
  auto recorder = fe_test::make_recorder(policy);
  {
    fe::EngineOptions options;
    options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(options));
    REQUIRE(engine->run_single_shot(graph, {}).ok());
  }
  REQUIRE(recorder->stop().ok());
  CHECK(recorder->stats().packets_degraded == 2 * kCount);

  const auto reader = fe_test::open_recording(policy.directory);
  const std::vector<rec::RecordingEntry> entries = fe_test::read_entries(*reader);
  const auto device_packets =
      fe_test::data_packets(entries, fe_test::channel_of(reader->info(), 0));
  REQUIRE(device_packets.size() == kCount);
  for (const rec::RecordedPacket& packet : device_packets) {
    CHECK(packet.level == RecordLevel::HeaderMetadata);
    CHECK(packet.degraded);
    CHECK(packet.payload_count == 1);
    CHECK(packet.payload_bytes == 256);
    CHECK(packet.packet->payload_count() == 0);
    CHECK(packet.packet->metadata().get<std::int64_t>("seq") != nullptr);
  }
  const auto host_packets = fe_test::data_packets(entries, fe_test::channel_of(reader->info(), 1));
  REQUIRE(host_packets.size() == kCount);
  for (const rec::RecordedPacket& packet : host_packets) {
    CHECK(packet.level == RecordLevel::FullPayload);
    CHECK_FALSE(packet.degraded);
    REQUIRE(packet.packet->payload_count() == 1);
    const fe::BufferView& view = packet.packet->payload(0);
    REQUIRE(view.length() == 256);
    for (std::size_t i = 0; i < view.length(); ++i) {
      REQUIRE(view.data()[i] == static_cast<std::byte>(i % 251));
    }
  }
  const std::uint32_t edge_channel = fe_test::channel_of(reader->info(), 2);
  REQUIRE(edge_channel != 0);
  CHECK(reader->info().channel(edge_channel)->edge == "gpu.out->sink.in");
  CHECK(reader->info().channel(edge_channel)->to_node == "fe-transfer-gpu-out-sink-in");
  const auto edge_packets = fe_test::data_packets(entries, edge_channel);
  REQUIRE(edge_packets.size() == kCount);
  for (const rec::RecordedPacket& packet : edge_packets) {
    CHECK(packet.degraded);
    CHECK(packet.payload_bytes == 256);
  }
}

TEST_CASE("fe.lz compresses chunks; format 1.6 names it and readers know it unasked") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = fe_test::fan_graph(registry);
  const fe::BufferPool pool = fe_test::make_pool(4096, 16);
  // The same packets, recorded plain and compressed.
  std::uint64_t written[2] = {0, 0};
  for (const bool compress : {false, true}) {
    CAPTURE(compress);
    fe_test::ScratchDir dir;
    rec::RecordingPolicy policy;
    policy.limits.max_total_bytes = rec::kUnboundedCapacity;
    policy.directory = dir.path();
    rec::RecordingPoint edge = fe_test::point(PointKind::Edge, RecordLevel::FullPayload);
    edge.edge = "input:in->pass.in";
    policy.points = {edge};
    if (compress) {
      policy.compression = rec::lz_chunk_codec();
    }
    auto recorder = fe_test::make_recorder(policy);
    {
      fe::EngineOptions options;
      options.hooks.packet_tap = recorder->tap();
      const auto engine = fe_test::make_engine(std::move(options));
      REQUIRE(engine->run_single_shot(graph, packets_request(pool, 0, 8, 4000)).ok());
    }
    REQUIRE(recorder->stop().ok());
    written[compress ? 1 : 0] = recorder->stats().bytes_written;

    const auto reader = fe_test::open_recording(dir.path());  // no ReaderOptions::codecs
    const rec::RecordingInfo& info = reader->info();
    CHECK(info.format_minor == 6);
    CHECK(info.metadata_value("fe.policy.compression") == (compress ? "fe.lz" : "none"));
    REQUIRE(!info.chunks.empty());
    CHECK(info.chunks[0].compression == (compress ? rec::kLzChunkCodecId : 0U));
    if (compress) {
      REQUIRE(info.codecs.size() == 1);
      CHECK(info.codecs[0].id == rec::kLzChunkCodecId);
      CHECK(!info.codecs[0].encryption);
      CHECK(info.codecs[0].name == "fe.lz");
      CHECK(info.codecs[0].version == 1);
      CHECK(info.chunks[0].stored_bytes < info.chunks[0].raw_bytes / 4);
    } else {
      CHECK(info.codecs.empty());
      CHECK(info.chunks[0].stored_bytes == info.chunks[0].raw_bytes);
    }
    const std::vector<rec::RecordedPacket> packets =
        fe_test::data_packets(fe_test::read_entries(*reader));
    REQUIRE(packets.size() == 8);
    const fe::Packet expected = fe_test::data_packet(pool, 0, 4000);
    for (const rec::RecordedPacket& packet : packets) {
      REQUIRE(packet.packet->payload_count() == 1);
      const fe::BufferView& view = packet.packet->payload(0);
      REQUIRE(view.length() == 4000);
      CHECK(std::equal(view.data(), view.data() + view.length(), expected.payload(0).data()));
    }
  }
  CHECK(written[1] < written[0] / 2);
}

TEST_CASE("a chunk codec of another version than the recording names is refused") {
  class Identity final : public fe::Codec {
   public:
    explicit Identity(std::uint32_t version) noexcept : version_(version) {}
    std::string_view name() const noexcept override { return "test.identity"; }
    std::uint32_t version() const noexcept override { return version_; }
    fe::Status encode(const std::uint8_t* data, std::size_t size,
                      std::vector<std::uint8_t>& output) const override {
      output.assign(data, data + size);
      return {};
    }
    fe::Status decode(const std::uint8_t* data, std::size_t size, std::size_t max_output,
                      std::vector<std::uint8_t>& output) const override {
      if (size > max_output) {
        return {fe::StatusCode::DataLoss, "too long"};
      }
      output.assign(data, data + size);
      return {};
    }

   private:
    std::uint32_t version_;
  };
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = fe_test::fan_graph(registry);
  const fe::BufferPool pool = fe_test::make_pool(64, 4);
  fe_test::ScratchDir dir;
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path();
  policy.points = {fe_test::point(PointKind::Run, RecordLevel::FullPayload)};
  policy.compression = rec::chunk_codec(std::make_shared<Identity>(2), 2001);
  auto recorder = fe_test::make_recorder(policy);
  {
    fe::EngineOptions options;
    options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(options));
    REQUIRE(engine->run_single_shot(graph, packets_request(pool, 0, 2, 16)).ok());
  }
  REQUIRE(recorder->stop().ok());
  rec::ReaderOptions old_codec;
  old_codec.codecs = {rec::chunk_codec(std::make_shared<Identity>(1), 2001)};
  const auto refused = fe_test::open_recording(dir.path(), old_codec);
  REQUIRE(refused->info().codecs.size() == 1);
  CHECK(refused->info().codecs[0].version == 2);
  const auto status = refused->read_all().status();
  CHECK(status.code() == fe::StatusCode::FailedPrecondition);
  CHECK(status.message().find("version 2") != std::string::npos);
  rec::ReaderOptions same;
  same.codecs = {rec::chunk_codec(std::make_shared<Identity>(2), 2001)};
  CHECK(fe_test::open_recording(dir.path(), same)->read_all().ok());
}

TEST_CASE("a recording needs an explicit capacity (FR-REC-005)") {
  fe_test::ScratchDir dir;
  rec::RecordingPolicy policy;
  policy.directory = dir.path() + "/rec";
  policy.points = {fe_test::point(PointKind::Run, RecordLevel::HeaderOnly)};
  // The default is no capacity: refused, naming the option and how to say "unbounded".
  const fe::Status refused = rec::validate_policy(policy);
  CHECK(refused.code() == fe::StatusCode::InvalidArgument);
  CHECK(refused.message().find("max_total_bytes") != std::string::npos);
  CHECK(refused.message().find("kUnboundedCapacity") != std::string::npos);
  CHECK(rec::Recorder::create(policy).status().code() == fe::StatusCode::InvalidArgument);
  CHECK(!std::filesystem::exists(policy.directory));
  policy.limits.max_total_bytes = std::uint64_t{1} << 20U;
  CHECK(rec::validate_policy(policy).ok());
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  CHECK(rec::validate_policy(policy).ok());
  auto recorder = fe_test::make_recorder(policy);
  REQUIRE(recorder->stop().ok());
  CHECK(fe_test::open_recording(policy.directory)
            ->info()
            .metadata_value("fe.policy.max_total_bytes") == "unbounded");
  // Compression and encryption cannot share a chunk codec id.
  policy.directory = dir.path() + "/other";
  policy.compression = rec::lz_chunk_codec();
  policy.encryption = rec::lz_chunk_codec();
  CHECK(rec::validate_policy(policy).code() == fe::StatusCode::InvalidArgument);
}
