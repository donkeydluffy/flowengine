// Replay (FR-REPLAY-001..005, NFR-DET-003): round trip, time modes, playback control,
// injection points, side-effect isolation, version comparison and truncated recordings.
#include "flowengine/recording/replay.h"

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/node_test_harness.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "recording_support.h"
#include "replay_support.h"
#include "run_support.h"
#include "test_support.h"

namespace {

namespace rec = fe::recording;
using rec::ReplayTimeMode;

// A recorded line graph and an engine to replay it on.
struct Fixture {
  explicit Fixture(fe_test::LineOptions line = {},
                   rec::RecordLevel level = rec::RecordLevel::FullPayload, bool schemas = false) {
    fe_test::register_line_types(registry, schemas);
    line.clock = &clock;
    graph.emplace(fe_test::line_graph(registry, line));
    original = fe_test::record_line(*graph, dir.path() + "/rec", clock, level);
    reader = fe_test::open_recording(dir.path() + "/rec");
    engine = fe_test::make_engine();
  }

  rec::ReplayResult run(rec::ReplayOptions options) const {
    auto replay = fe_test::make_replay(*reader, *engine, *graph, std::move(options));
    REQUIRE(replay->start().ok());
    return fe_test::finish_replay(*replay);
  }

  std::uint32_t channel(const std::string& node) const {
    const std::uint32_t id = fe_test::producer_channel(reader->info(), node);
    REQUIRE(id != 0);
    return id;
  }

  // Recorded data packets of the channel emitted by `node`, in order.
  std::vector<rec::RecordingEntry> entries(const std::string& node) const {
    std::vector<rec::RecordingEntry> result;
    for (rec::RecordingEntry& entry : fe_test::read_entries(*reader)) {
      if (entry.kind == rec::EntryKind::Packet && !entry.packet.control &&
          entry.packet.channel == channel(node)) {
        result.push_back(std::move(entry));
      }
    }
    return result;
  }

  fe_test::ScratchDir dir;
  fe_test::FakeClock clock;
  fe::NodeRegistry registry;
  std::optional<fe::GraphRevision> graph;
  std::vector<fe::PacketRef> original;
  std::unique_ptr<rec::RecordingReader> reader;
  std::unique_ptr<fe::Engine> engine;
};

std::vector<std::int64_t> event_times(const std::vector<fe::PacketRef>& packets) {
  std::vector<std::int64_t> times;
  for (const fe::PacketRef& packet : packets) {
    times.push_back(packet->header().event_time_ns);
  }
  return times;
}

std::vector<std::int64_t> indices(const std::vector<fe::PacketRef>& packets) {
  std::vector<std::int64_t> result;
  for (const fe::PacketRef& packet : packets) {
    result.push_back(*packet->metadata().get<std::int64_t>("i"));
  }
  return result;
}

const std::vector<fe::PacketRef>& out_packets(const rec::ReplayResult& result) {
  const rec::ReplayOutput* out = result.output("out");
  REQUIRE(out != nullptr);
  return out->packets;
}

}  // namespace

TEST_CASE("record -> replay round trip gives identical output digests (deterministic clock)") {
  const Fixture f;
  REQUIRE(f.original.size() == 6);
  // The recorded output channel and the original run agree.
  std::vector<fe::PacketRef> recorded;
  for (const rec::RecordingEntry& entry : f.entries("tag")) {
    recorded.push_back(entry.packet.packet);
  }
  const rec::PacketDigest original = fe_test::digest_of(f.original);
  CHECK(fe_test::digest_of(recorded) == original);

  rec::ReplayOptions options;
  options.time_mode = ReplayTimeMode::DeterministicStep;
  options.max_output_packets = 16;
  const rec::ReplayResult first = f.run(options);
  const rec::ReplayResult second = f.run(options);
  REQUIRE(first.output("out") != nullptr);
  CHECK(first.output("out")->digest == original);
  CHECK(second.output("out")->digest == original);
  CHECK(first.progress.packets == 6);
  CHECK(first.progress.barriers == 6);
  CHECK(first.progress.state == rec::ReplayState::Finished);
  CHECK(first.run.state == fe::RunState::Completed);
  for (const fe::PacketRef& packet : out_packets(first)) {
    CHECK(packet->has_flag(fe::PacketFlags::Replay));
    REQUIRE(packet->payload_count() == 1);
    CHECK(packet->payload(0).length() == 16);
  }

  // Replayed from the source: gen was replaced by the replay source, device was stubbed.
  auto replay = fe_test::make_replay(*f.reader, *f.engine, *f.graph, options);
  const rec::ReplayInfo& info = replay->info();
  CHECK(info.source_node == "fe-replay");
  CHECK(info.removed_nodes == std::vector<std::string>{"gen"});
  CHECK(info.stubbed_nodes == std::vector<std::string>{"device"});
  REQUIRE(info.injections.size() == 1);
  CHECK(info.injections[0].channel == f.channel("gen"));
  CHECK(info.injections[0].port == "c" + std::to_string(f.channel("gen")));
  REQUIRE(info.injections[0].targets.size() == 1);
  CHECK(info.injections[0].targets[0].node == "scale");
  CHECK(info.injections[0].data_type == "test.frame");
  CHECK(info.graph.name() == "line");
  CHECK(info.graph.find_node("gen") == nullptr);
  CHECK(info.graph.find_node("fe-replay") != nullptr);
  CHECK(!info.truncated);
  CHECK(replay->progress().state == rec::ReplayState::Ready);
}

TEST_CASE("time modes: original, remapped to now, virtual clock") {
  const Fixture f;
  const std::vector<std::int64_t> recorded = event_times(f.original);
  CHECK(recorded == std::vector<std::int64_t>{1000, 1100, 1200, 1300, 1400, 1500});

  rec::ReplayOptions options;
  options.speed = 0;
  options.max_output_packets = 64;
  SUBCASE("original event times") {
    CHECK(event_times(out_packets(f.run(options))) == recorded);
  }
  SUBCASE("remapped to now, per pass") {
    options.time_mode = ReplayTimeMode::RemapToNow;
    options.loops = 2;
    std::int64_t now = 1'000'000'000;
    options.now = [&now] { return now += 1'000'000; };
    const std::vector<std::int64_t> times = event_times(out_packets(f.run(options)));
    REQUIRE(times.size() == 12);
    for (std::size_t i = 1; i < 6; ++i) {
      CHECK(times[i] - times[0] == recorded[i] - recorded[0]);  // deltas kept
      CHECK(times[6 + i] - times[6] == recorded[i] - recorded[0]);
    }
    CHECK(times[0] > 1'000'000'000);
    CHECK(times[6] > times[5]);  // the second pass is remapped again: time goes on
  }
  SUBCASE("virtual clock continues across passes") {
    options.time_mode = ReplayTimeMode::VirtualClock;
    options.virtual_origin_ns = 50'000;
    options.loops = 3;
    const rec::ReplayResult result = f.run(options);
    const std::vector<std::int64_t> times = event_times(out_packets(result));
    REQUIRE(times.size() == 18);
    CHECK(times[0] == 50'000);
    CHECK(times[5] == 50'500);
    CHECK(times[6] == 50'501);
    CHECK(times[17] == 51'502);
    CHECK(result.progress.pass == 3);
    CHECK(result.progress.clock_ns == 51'502);
    CHECK(indices(out_packets(result))[6] == 0);
  }
}

TEST_CASE("pacing: recorded speed, speed factor and as fast as possible") {
  // Record times 20 ms apart: 5 gaps = 100 ms at the recorded speed.
  const Fixture f;
  const auto timed = [&f](double speed) {
    rec::ReplayOptions options;
    options.speed = speed;
    const auto begin = std::chrono::steady_clock::now();
    const rec::ReplayResult result = f.run(options);
    CHECK(result.progress.packets == 6);
    return std::chrono::steady_clock::now() - begin;
  };
  CHECK(timed(1.0) >= std::chrono::milliseconds(95));
  CHECK(timed(2.0) >= std::chrono::milliseconds(45));
  const auto fast = timed(0.0);
  if (!fe_test::kSanitized) {
    CHECK(fast < std::chrono::milliseconds(95));
  }
}

TEST_CASE("pause, single packet and frame steps, seek, injection, resume") {
  fe_test::LineOptions line;
  line.count = 8;
  line.frame = 2;  // frames of two packets
  const Fixture f(line);
  const std::vector<rec::RecordingEntry> gen = f.entries("gen");
  REQUIRE(gen.size() == 8);

  fe_test::Recorder<fe::PacketRef> out;
  rec::ReplayOptions options;
  options.time_mode = ReplayTimeMode::DeterministicStep;
  options.start_paused = true;
  options.on_output = [&out](std::string_view name, const fe::PacketRef& packet) {
    if (name == "out") {
      out.add(packet);
    }
  };
  auto replay = fe_test::make_replay(*f.reader, *f.engine, *f.graph, options);
  CHECK(replay->pause().code() == fe::StatusCode::FailedPrecondition);  // not started
  CHECK(replay->step().code() == fe::StatusCode::FailedPrecondition);
  REQUIRE(replay->start().ok());
  CHECK(replay->start().code() == fe::StatusCode::FailedPrecondition);
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  CHECK(out.size() == 0);  // paused from the start
  CHECK(replay->progress().state == rec::ReplayState::Paused);

  REQUIRE(replay->step().ok());  // DeterministicStep: processed when step() returns
  CHECK(indices(out.values()) == std::vector<std::int64_t>{0});
  REQUIRE(replay->step_frame().ok());  // the rest of frame 0
  CHECK(indices(out.values()) == std::vector<std::int64_t>{0, 1});
  REQUIRE(replay->step_frame().ok());  // frame 1
  CHECK(indices(out.values()) == std::vector<std::int64_t>{0, 1, 2, 3});
  CHECK(replay->progress().packets == 4);
  CHECK(replay->progress().last_sequence == gen[3].sequence);

  // Seek back to packet 1 (by recording sequence) and to packet 6 (by record time).
  REQUIRE(replay->seek_sequence(gen[1].sequence).ok());
  REQUIRE(replay->step().ok());
  CHECK(indices(out.values()).back() == 1);
  REQUIRE(replay->seek_time(gen[6].time_ns).ok());
  REQUIRE(replay->step().ok());
  CHECK(indices(out.values()).back() == 6);

  // Inject one recorded packet and one constructed packet while paused.
  REQUIRE(replay->inject_sequence(gen[4].sequence).ok());
  CHECK(indices(out.values()).back() == 4);
  fe::Packet custom = fe_test::seq_packet(99);
  REQUIRE(custom.metadata().set_int("i", 42).ok());
  REQUIRE(replay->inject(f.channel("gen"), custom).ok());
  CHECK(indices(out.values()).back() == 42);
  CHECK(replay->inject(9999, custom).code() == fe::StatusCode::NotFound);
  CHECK(replay->inject(f.channel("gen"), fe::make_end_of_stream()).code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(replay->inject_sequence(gen[0].sequence + 100000).code() == fe::StatusCode::NotFound);
  CHECK(replay->progress().injected == 2);

  // Resume: the rest (packet 7) plays out.
  REQUIRE(replay->resume().ok());
  CHECK(replay->step().code() == fe::StatusCode::FailedPrecondition);  // playing
  const rec::ReplayResult result = fe_test::finish_replay(*replay);
  CHECK(indices(out.values()) == std::vector<std::int64_t>{0, 1, 2, 3, 1, 6, 4, 42, 7});
  CHECK(result.output("out")->digest.packets == 9);
  CHECK(replay->step().code() == fe::StatusCode::FailedPrecondition);  // finished
  CHECK(replay->seek_time(0).code() == fe::StatusCode::FailedPrecondition);
}

TEST_CASE("interval, loop, seek bounds, step past the end and stop") {
  fe_test::LineOptions line;
  line.count = 10;
  const Fixture f(line);
  const std::vector<rec::RecordingEntry> gen = f.entries("gen");
  REQUIRE(gen.size() == 10);

  rec::ReplayOptions options;
  options.speed = 0;
  options.max_output_packets = 64;
  SUBCASE("interval by sequence, twice") {
    options.from_sequence = gen[2].sequence;
    options.to_sequence = gen[5].sequence;
    options.loops = 2;
    CHECK(indices(out_packets(f.run(options))) ==
          std::vector<std::int64_t>{2, 3, 4, 5, 2, 3, 4, 5});
  }
  SUBCASE("interval by record time") {
    options.from_time_ns = gen[7].time_ns;
    CHECK(indices(out_packets(f.run(options))) == std::vector<std::int64_t>{7, 8, 9});
  }
  SUBCASE("an empty pass ends the replay, also with endless loops") {
    options.from_time_ns = gen[9].time_ns + 1;
    options.loops = 0;
    CHECK(out_packets(f.run(options)).empty());
  }
  SUBCASE("seek outside the interval, step after the end") {
    options.from_sequence = gen[2].sequence;
    options.start_paused = true;
    options.time_mode = ReplayTimeMode::DeterministicStep;
    auto replay = fe_test::make_replay(*f.reader, *f.engine, *f.graph, options);
    REQUIRE(replay->start().ok());
    CHECK(replay->seek_sequence(gen[1].sequence).code() == fe::StatusCode::OutOfRange);
    REQUIRE(replay->seek_sequence(gen[9].sequence).ok());
    REQUIRE(replay->step().ok());
    CHECK(replay->step().code() == fe::StatusCode::OutOfRange);  // nothing left
    const rec::ReplayResult result = fe_test::finish_replay(*replay);
    CHECK(indices(out_packets(result)) == std::vector<std::int64_t>{9});
  }
  SUBCASE("endless loop until stop()") {
    options.loops = 0;
    options.max_output_packets = 0;
    auto replay = fe_test::make_replay(*f.reader, *f.engine, *f.graph, options);
    REQUIRE(replay->start().ok());
    REQUIRE(fe_test::eventually([&] { return replay->progress().pass >= 3; }));
    REQUIRE(replay->stop().ok());
    const rec::ReplayResult result = fe_test::finish_replay(*replay);
    CHECK(result.run.state == fe::RunState::Completed);
    CHECK(result.output("out")->digest.packets == result.progress.packets);
  }
  CHECK(rec::Replay::create(*f.reader, *f.engine, *f.graph,
                            [] {
                              rec::ReplayOptions bad;
                              bad.speed = -1;
                              return bad;
                            }())
            .status()
            .code() == fe::StatusCode::InvalidArgument);
}

TEST_CASE("replay applies the registry's schema version ranges to the ports it feeds") {
  // gen writes schema 7 v2 and scale reads it at v3 (registered range 2..3): the recorded
  // graph is valid, so is replaying gen's packets into scale.in, both when Replay checks the
  // channel against the port and when it builds the derived graph.
  const Fixture f({}, rec::RecordLevel::FullPayload, /*schemas=*/true);
  REQUIRE(f.graph->find_schema(7) != nullptr);
  rec::ReplayOptions options;
  options.speed = 0;
  options.max_output_packets = 64;
  options.injections = {{f.channel("gen"), "scale", "in"}};
  const rec::ReplayResult result = f.run(options);
  CHECK(result.run.state == fe::RunState::Completed);
  CHECK(result.output("out")->digest == fe_test::digest_of(f.original));
}

TEST_CASE("mid-graph injection into a compatible input port; incompatible ports are rejected") {
  const Fixture f;
  const std::uint32_t scale = f.channel("scale");
  rec::ReplayOptions options;
  options.speed = 0;
  options.max_output_packets = 64;

  SUBCASE("explicit target: tag.in gets scale's recorded packets") {
    options.injections = {{scale, "tag", "in"}};
    auto replay = fe_test::make_replay(*f.reader, *f.engine, *f.graph, options);
    // scale still feeds device, so it (and gen) stay and run live; only the edge into tag.in
    // is replaced.
    CHECK(replay->info().removed_nodes.empty());
    REQUIRE(replay->info().injections.size() == 1);
    CHECK(replay->info().injections[0].targets.size() == 1);
    REQUIRE(replay->start().ok());
    const rec::ReplayResult result = fe_test::finish_replay(*replay);

    // Expected: the tag node run in isolation on the recorded packets (Node Test Harness).
    fe::Result<fe::NodeTestHarness> harness = fe::NodeTestHarness::of(f.registry, "t.tag");
    REQUIRE(harness.ok());
    fe::NodeTestCase test;
    for (const rec::RecordingEntry& entry : f.entries("scale")) {
      test.inputs["in"].push_back(*entry.packet.packet);
    }
    fe::Result<fe::NodeTestResult> expected = harness->run(test);
    REQUIRE(expected.ok());
    CHECK(fe_test::digest_of(expected->output("out")) == result.output("out")->digest);
    CHECK(fe_test::digest_of(expected->output("out")) == fe_test::digest_of(f.original));
  }
  SUBCASE("at the producer: scale's consumers are fed, scale and gen are removed") {
    options.injections = {{scale, "", ""}};
    auto replay = fe_test::make_replay(*f.reader, *f.engine, *f.graph, options);
    CHECK(replay->info().removed_nodes == std::vector<std::string>{"gen", "scale"});
    REQUIRE(replay->info().injections[0].targets.size() == 2);  // tag.in, device.in
    REQUIRE(replay->start().ok());
    CHECK(fe_test::finish_replay(*replay).output("out")->digest == fe_test::digest_of(f.original));
  }
  SUBCASE("incompatible data type") {
    fe::GraphBuilder builder("line", f.registry);
    builder.add_node("cloud", "t.cloud")
        .add_input("in", {"cloud", "in"})
        .add_output("out", {"cloud", "out"});
    const fe::GraphRevision cloud = fe_test::build(builder);
    options.injections = {{scale, "cloud", "in"}};
    const fe::Status status = rec::Replay::create(*f.reader, *f.engine, cloud, options).status();
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
    CHECK(status.message().find("is not compatible with input port 'cloud.in'") !=
          std::string::npos);
  }
  SUBCASE("unknown channel, port, or no recorded source") {
    options.injections = {{9999, "tag", "in"}};
    CHECK(rec::Replay::create(*f.reader, *f.engine, *f.graph, options).status().code() ==
          fe::StatusCode::NotFound);
    options.injections = {{scale, "tag", "nope"}};
    CHECK(rec::Replay::create(*f.reader, *f.engine, *f.graph, options).status().code() ==
          fe::StatusCode::NotFound);
    options.injections.clear();
    fe::GraphBuilder builder("other", f.registry);
    builder.add_node("tag", "t.tag")
        .add_input("in", {"tag", "in"})
        .add_output("out", {"tag", "out"});
    CHECK(rec::Replay::create(*f.reader, *f.engine, fe_test::build(builder), options)
              .status()
              .code() == fe::StatusCode::NotFound);
  }
}

TEST_CASE("channels recorded below FullPayload need allow_partial_packets") {
  const Fixture f({}, rec::RecordLevel::HeaderMetadata);
  rec::ReplayOptions options;
  options.speed = 0;
  options.max_output_packets = 64;
  const fe::Status rejected = rec::Replay::create(*f.reader, *f.engine, *f.graph, options).status();
  CHECK(rejected.code() == fe::StatusCode::InvalidArgument);
  CHECK(rejected.message().find("HeaderMetadata") != std::string::npos);
  options.allow_partial_packets = true;
  const rec::ReplayResult result = f.run(options);
  CHECK(indices(out_packets(result)) == std::vector<std::int64_t>{0, 1, 2, 3, 4, 5});
  CHECK(out_packets(result)[0]->payload_count() == 0);  // metadata only
}

TEST_CASE("side effects are disabled by default and run with explicit authorization") {
  const Fixture f;
  rec::ReplayOptions options;
  options.speed = 0;
  const int before = fe_test::device_writes().load();
  {
    auto replay = fe_test::make_replay(*f.reader, *f.engine, *f.graph, options);
    CHECK(replay->info().stubbed_nodes == std::vector<std::string>{"device"});
    fe::OperationRequest fire;
    fire.node = "device";
    fire.operation = "fire";
    const fe::Result<fe::OperationRecord> record = replay->instance().invoke_operation(fire);
    REQUIRE(record.ok());
    CHECK(record->state == fe::OperationState::Failed);
    CHECK(record->status.code() == fe::StatusCode::PermissionDenied);
    REQUIRE(replay->start().ok());
    fe_test::finish_replay(*replay);
  }
  CHECK(fe_test::device_writes().load() == before);

  options.allow_side_effects = true;
  auto replay = fe_test::make_replay(*f.reader, *f.engine, *f.graph, options);
  CHECK(replay->info().stubbed_nodes.empty());
  REQUIRE(replay->start().ok());
  fe_test::finish_replay(*replay);
  CHECK(fe_test::device_writes().load() == before + 6);
}

TEST_CASE("version comparison detects a changed node") {
  const Fixture f;
  fe_test::LineOptions changed;
  changed.factor = 3;  // scale multiplies differently
  const fe::GraphRevision candidate = fe_test::line_graph(f.registry, changed);
  rec::ReplayOptions options;
  options.time_mode = ReplayTimeMode::DeterministicStep;

  fe::Result<rec::ReplayComparison> same =
      rec::compare_replays(*f.reader, *f.graph, *f.graph, options);
  REQUIRE(same.ok());
  CHECK(same->equal);
  REQUIRE(same->outputs.size() == 1);
  CHECK(same->outputs[0].name == "out");
  CHECK(same->outputs[0].base.packets == 6);
  CHECK(same->base.copies.copies == 0);
  CHECK(!same->base.nodes.empty());

  fe::Result<rec::ReplayComparison> differs =
      rec::compare_replays(*f.reader, *f.graph, candidate, options);
  REQUIRE(differs.ok());
  CHECK(!differs->equal);
  CHECK(!differs->outputs[0].equal);
  CHECK(differs->outputs[0].base.packets == differs->outputs[0].candidate.packets);

  options.time_mode = ReplayTimeMode::RemapToNow;
  CHECK(rec::compare_replays(*f.reader, *f.graph, candidate, options).status().code() ==
        fe::StatusCode::InvalidArgument);
}

TEST_CASE("a truncated recording replays up to its last complete record") {
  fe_test::ScratchDir dir;
  fe_test::FakeClock clock;
  fe::NodeRegistry registry;
  fe_test::register_line_types(registry);
  fe_test::LineOptions line;
  line.count = 40;
  line.clock = &clock;
  const fe::GraphRevision graph = fe_test::line_graph(registry, line);
  fe_test::record_line(graph, dir.path() + "/rec", clock, rec::RecordLevel::FullPayload,
                       /*chunk_bytes=*/512);
  const auto full = fe_test::open_recording(dir.path() + "/rec");
  REQUIRE(full->info().chunks.size() > 4);
  const std::string segment = full->info().segments[0].path;
  const std::string bytes = fe_test::read_file(segment);
  const std::string cut = dir.path() + "/cut.ferec";
  fe_test::write_file(cut, bytes.substr(0, full->info().chunks[3].offset + 20));
  const auto reader = fe_test::open_recording(cut);
  REQUIRE(reader->info().truncated);

  const auto engine = fe_test::make_engine();
  rec::ReplayOptions options;
  options.time_mode = ReplayTimeMode::DeterministicStep;
  options.max_output_packets = 64;
  auto replay = fe_test::make_replay(*reader, *engine, graph, options);
  CHECK(replay->info().truncated);
  REQUIRE(replay->start().ok());
  const rec::ReplayResult result = fe_test::finish_replay(*replay);
  const std::vector<std::int64_t> replayed = indices(out_packets(result));
  REQUIRE(!replayed.empty());
  CHECK(replayed.size() < 40);
  for (std::size_t i = 0; i < replayed.size(); ++i) {
    CHECK(replayed[i] == static_cast<std::int64_t>(i));
  }
}

TEST_CASE("frame steps end with their pass; timed-out steps are withdrawn") {
  fe_test::LineOptions line;
  line.count = 2;
  line.frame = 2;  // the whole interval is one frame
  const Fixture f(line);
  rec::ReplayOptions options;
  options.time_mode = ReplayTimeMode::DeterministicStep;
  options.start_paused = true;
  options.loops = 0;
  auto replay = fe_test::make_replay(*f.reader, *f.engine, *f.graph, options);
  REQUIRE(replay->start().ok());
  // A step that times out before the driver serves it is not carried out later.
  CHECK(replay->step(0).code() == fe::StatusCode::DeadlineExceeded);
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  CHECK(replay->progress().packets == 0);
  // Endless loops: each frame step releases one pass's frame, not every pass.
  REQUIRE(replay->step_frame(10'000'000'000).ok());
  CHECK(replay->progress().packets == 2);
  REQUIRE(replay->step_frame(10'000'000'000).ok());
  CHECK(replay->progress().packets == 4);
  CHECK(replay->progress().pass >= 2);
  replay->cancel();
  REQUIRE(replay->wait().ok());
}

TEST_CASE("a step after pause() releases a new packet, not the one play had in flight") {
  const Fixture f;
  fe_test::Gate gate;
  std::atomic<bool> entered{false};
  rec::ReplayOptions options;
  options.time_mode = ReplayTimeMode::DeterministicStep;
  options.on_output = [&](std::string_view name, const fe::PacketRef& /*packet*/) {
    if (name == "out" && !entered.exchange(true)) {
      gate.wait();  // holds the first packet's barrier: the driver is inside its release
    }
  };
  auto replay = fe_test::make_replay(*f.reader, *f.engine, *f.graph, options);
  REQUIRE(replay->start().ok());
  REQUIRE(fe_test::eventually([&] { return entered.load(); }));
  REQUIRE(replay->pause().ok());
  fe::Status stepped = fe::internal_error("not run");
  std::thread stepper([&] { stepped = replay->step(); });
  std::this_thread::sleep_for(std::chrono::milliseconds(20));
  gate.open();
  stepper.join();
  CHECK(stepped.ok());
  CHECK(replay->progress().packets == 2);  // the in-flight packet and the step's own
  replay->cancel();
  REQUIRE(replay->wait().ok());
}

TEST_CASE("default injection covers every recorded edge of a source without a port channel") {
  fe_test::ScratchDir dir;
  fe::NodeRegistry registry;
  fe_test::register_line_types(registry);
  fe::GraphBuilder builder("fork", registry);
  builder.add_node("gen", "t.gen")
      .add_node("scale", "t.scale")
      .add_node("tag", "t.tag")
      .connect({"gen", "out"}, {"scale", "in"})
      .connect({"gen", "out"}, {"tag", "in"})
      .add_output("a", {"scale", "out"})
      .add_output("b", {"tag", "out"});
  const fe::GraphRevision graph = fe_test::build(builder);

  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path() + "/rec";
  for (const char* node : {"scale", "tag"}) {
    rec::RecordingPoint input =
        fe_test::point(rec::PointKind::InputPort, rec::RecordLevel::FullPayload);
    input.node = node;
    input.port = "in";
    policy.points.push_back(input);
  }
  auto recorder = fe_test::make_recorder(policy);
  std::map<std::string, std::vector<fe::PacketRef>> original;
  {
    fe::EngineOptions engine_options;
    engine_options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(engine_options));
    fe::Result<fe::SingleShotResult> run = engine->run_single_shot(graph, {});
    REQUIRE(run.ok());
    original = run->outputs;
  }
  REQUIRE(recorder->stop().ok());
  const auto reader = fe_test::open_recording(policy.directory);
  const auto engine = fe_test::make_engine();
  rec::ReplayOptions options;
  options.time_mode = ReplayTimeMode::DeterministicStep;
  auto replay = fe_test::make_replay(*reader, *engine, graph, options);
  CHECK(replay->info().injections.size() == 2);
  CHECK(replay->info().removed_nodes == std::vector<std::string>{"gen"});
  REQUIRE(replay->start().ok());
  const rec::ReplayResult result = fe_test::finish_replay(*replay);
  CHECK(result.output("a")->digest == fe_test::digest_of(original["a"]));
  CHECK(result.output("b")->digest == fe_test::digest_of(original["b"]));
  CHECK(result.output("b")->digest.packets == 6);
}
