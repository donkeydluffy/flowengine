// Recording under pressure (FR-REC-005/007): a writer slower than the data never blocks
// the graph, memory stays bounded and the overflow / disk-full policies apply and are
// reported; retention; fan-out + cancel while recording (run under TSan in CI).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "recording_support.h"
#include "run_support.h"
#include "stream_support.h"
#include "test_support.h"

namespace {

namespace rec = fe::recording;
using rec::EntryKind;
using rec::PointKind;
using rec::RecordLevel;

constexpr std::size_t kPayload = std::size_t{16} << 10U;

// "src" emits `count` packets with a kPayload payload (sequence = n) as fast as it can,
// into "pass", which fans out to sinks "a" and "b".
fe::GraphRevision source_graph(fe::NodeRegistry& registry, const fe::BufferPool& pool,
                               std::uint64_t count) {
  fe_test::NodeHooks source;
  auto next = std::make_shared<std::atomic<std::uint64_t>>(0);
  source.start = [next](fe::LifecycleContext&) {
    next->store(0);
    return fe::Status();
  };
  source.process = [next, count, pool](fe::ProcessContext& ctx) {
    const std::uint64_t n = next->fetch_add(1);
    if (count != 0 && n >= count) {
      ctx.source_done();
      return fe::Status();
    }
    FE_ASSIGN_OR_RETURN(fe::WritableLease lease, pool.acquire(kPayload));
    fe::Packet packet;
    packet.header().sequence = n;
    FE_RETURN_IF_ERROR(packet.add_payload(fe::BufferView(std::move(lease).publish())));
    return ctx.emit(0, std::move(packet));
  };
  fe_test::add_type(registry, fe_test::describe("t.src", {}, {"out"}), source);
  fe_test::NodeHooks pass;
  pass.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
  fe_test::add_type(registry, fe_test::describe("t.pass", {"in"}, {"out"}), pass);
  fe_test::add_type(registry, fe_test::describe("t.sink", {"in"}, {}), {});
  fe::GraphBuilder builder("load", registry);
  builder.add_node("src", "t.src")
      .add_node("pass", "t.pass")
      .add_node("a", "t.sink")
      .add_node("b", "t.sink")
      .connect({"src", "out"}, {"pass", "in"})
      .connect({"pass", "out"}, {"a", "in"})
      .connect({"pass", "out"}, {"b", "in"});
  return fe_test::build(builder);
}

rec::RecordingPolicy payload_policy(const std::string& directory) {
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = directory;
  rec::RecordingPoint out = fe_test::point(PointKind::OutputPort, RecordLevel::FullPayload);
  out.node = "src";
  out.port = "out";
  policy.points = {out};
  policy.record_control = false;
  policy.limits.chunk_bytes = 64 << 10;
  return policy;
}

// Runs the graph as a FiniteBatch to completion; returns the wall time it took.
std::chrono::milliseconds run_batch(fe::Engine& engine, const fe::GraphRevision& graph) {
  auto instance = fe_test::instantiate(engine, graph);
  const auto started = std::chrono::steady_clock::now();
  fe::Result<fe::RunResult> result =
      instance->run_finite_batch(fe_test::stream_options(fe::RunMode::FiniteBatch));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  REQUIRE(result->status.ok());
  return std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() -
                                                               started);
}

std::vector<fe::Event> drain(fe::EventSubscription& events) {
  std::vector<fe::Event> seen;
  while (true) {
    fe::Result<fe::Event> event = events.poll(0);
    if (!event.ok()) {
      return seen;
    }
    seen.push_back(std::move(event).value());
  }
}

std::uint64_t lost(const std::vector<rec::RecordingEntry>& entries, rec::LossReason reason) {
  std::uint64_t count = 0;
  for (const rec::RecordingEntry& entry : entries) {
    if (entry.kind == EntryKind::Loss && entry.loss.reason == reason) {
      count += entry.loss.count;
    }
  }
  return count;
}

}  // namespace

TEST_CASE("a throttled writer never blocks the graph; drops are bounded, counted and marked") {
  constexpr std::uint64_t kPackets = 300;
  fe::NodeRegistry registry;
  fe::CopyStats copies;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 256, &copies);
  const fe::GraphRevision graph = source_graph(registry, pool, kPackets);
  fe_test::ScratchDir dir;
  rec::RecordingPolicy policy = payload_policy(dir.path());
  policy.limits.queue_bytes = std::size_t{512} << 10U;
  policy.limits.overflow = rec::OverflowPolicy::DropNewest;
  policy.limits.write_bytes_per_second = std::uint64_t{1} << 20U;  // 1 MiB/s for ~5 MiB
  auto recorder = fe_test::make_recorder(policy);
  std::chrono::milliseconds took{};
  std::vector<fe::Event> events;
  {
    fe::EngineOptions options;
    options.hooks.packet_tap = recorder->tap();
    options.hooks.copy_stats = &copies;
    const auto engine = fe_test::make_engine(std::move(options));
    fe::SubscribeOptions only;
    only.kinds = fe::event_kind_bit(fe::EventKind::Recording);
    auto subscription = engine->subscribe(only).value();
    REQUIRE(recorder->attach(*engine).ok());
    took = run_batch(*engine, graph);
    events = drain(*subscription);
  }
  const rec::RecorderStats running = recorder->stats();
  REQUIRE(recorder->stop().ok());
  const rec::RecorderStats stats = recorder->stats();
  // Writing everything would take ~5 s at the limit; the graph did not wait for it.
  CHECK(took < std::chrono::milliseconds(fe_test::kSanitized ? 20000 : 3000));
  CHECK(stats.packets_dropped > 0);
  CHECK(stats.packets_recorded + stats.packets_dropped == kPackets);
  CHECK(stats.peak_queue_bytes <= policy.limits.queue_bytes + kPayload + 1024);
  CHECK(stats.throttled_ns > 0);
  CHECK(running.state == rec::RecorderState::Recording);
  CHECK(copies.snapshot().copies == 0);
  bool reported = false;
  for (const fe::Event& event : events) {
    reported = reported ||
               (event.component == "recording" && event.message.find("drops") != std::string::npos);
  }
  CHECK(reported);

  const auto reader = fe_test::open_recording(dir.path());
  const auto entries = fe_test::read_entries(*reader);
  const auto packets = fe_test::data_packets(entries);
  CHECK(packets.size() == stats.packets_recorded);
  CHECK(lost(entries, rec::LossReason::QueueFull) == stats.packets_dropped);
  CHECK(reader->info().statistic("packets_dropped") == stats.packets_dropped);
  // Recorded packets keep their order.
  for (std::size_t i = 1; i < packets.size(); ++i) {
    CHECK(packets[i - 1].packet->header().sequence < packets[i].packet->header().sequence);
  }
}

TEST_CASE("a slow disk degrades the level, then restores it") {
  constexpr std::uint64_t kPackets = 400;
  fe::NodeRegistry registry;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 256);
  const fe::GraphRevision graph = source_graph(registry, pool, kPackets);
  fe_test::ScratchDir dir;
  rec::RecordingPolicy policy = payload_policy(dir.path());
  policy.limits.queue_bytes = std::size_t{256} << 10U;
  policy.limits.overflow = rec::OverflowPolicy::DegradeLevel;
  rec::RecorderOptions options;
  auto storage = std::make_shared<fe_test::TestStorage>(std::chrono::microseconds(3000));
  options.storage = storage;
  auto recorder = fe_test::make_recorder(policy, options);
  {
    fe::EngineOptions engine_options;
    engine_options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(engine_options));
    run_batch(*engine, graph);
  }
  storage->set_delay({});
  REQUIRE(recorder->stop().ok());
  const rec::RecorderStats stats = recorder->stats();
  CHECK(stats.packets_degraded > 0);
  CHECK(stats.peak_queue_bytes <= policy.limits.queue_bytes + kPayload + 1024);
  CHECK(stats.packets_recorded + stats.packets_dropped == kPackets);

  const auto reader = fe_test::open_recording(dir.path());
  const auto entries = fe_test::read_entries(*reader);
  std::size_t degraded = 0;
  std::size_t full = 0;
  for (const rec::RecordedPacket& packet : fe_test::data_packets(entries)) {
    if (packet.degraded) {
      ++degraded;
      CHECK(packet.level < RecordLevel::FullPayload);
      CHECK(packet.packet->payload_count() == 0);
      CHECK(packet.payload_bytes == kPayload);
    } else {
      ++full;
      CHECK(packet.packet->payload_count() == 1);
    }
  }
  CHECK(degraded == stats.packets_degraded);
  CHECK(full > 0);
  std::vector<RecordLevel> levels;
  for (const rec::RecordingEntry& entry : entries) {
    if (entry.kind == EntryKind::LevelChange) {
      levels.push_back(entry.level_change.level);
    }
  }
  REQUIRE(!levels.empty());
  CHECK(levels.front() < RecordLevel::FullPayload);
  CHECK(levels.back() == RecordLevel::FullPayload);  // restored once the queue drained
}

TEST_CASE("the StopRecording overflow policy stops the recording, not the graph") {
  fe::NodeRegistry registry;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 256);
  const fe::GraphRevision graph = source_graph(registry, pool, 200);
  fe_test::ScratchDir dir;
  rec::RecordingPolicy policy = payload_policy(dir.path());
  policy.limits.queue_records = 4;
  policy.limits.overflow = rec::OverflowPolicy::StopRecording;
  rec::RecorderOptions options;
  options.storage = std::make_shared<fe_test::TestStorage>(std::chrono::microseconds(5000));
  auto recorder = fe_test::make_recorder(policy, options);
  {
    fe::EngineOptions engine_options;
    engine_options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(engine_options));
    fe::SubscribeOptions only;
    only.kinds = fe::event_kind_bit(fe::EventKind::Recording);
    auto subscription = engine->subscribe(only).value();
    REQUIRE(recorder->attach(*engine).ok());
    run_batch(*engine, graph);
    CHECK(recorder->stats().state == rec::RecorderState::Stopped);
    bool stopped = false;
    for (const fe::Event& event : drain(*subscription)) {
      stopped =
          stopped || (event.error.code() == fe::StatusCode::ResourceExhausted &&
                      event.message.find("stopped") != std::string::npos &&
                      event.component == "recording" && event.severity == fe::LogLevel::Error);
    }
    CHECK(stopped);
  }
  const fe::Status reason = recorder->stop();
  CHECK(reason.code() == fe::StatusCode::ResourceExhausted);
  CHECK(recorder->stats().stop_reason.code() == fe::StatusCode::ResourceExhausted);
  CHECK(recorder->trigger("x").code() == fe::StatusCode::FailedPrecondition);
  const auto reader = fe_test::open_recording(dir.path());
  CHECK(reader->info().segments[0].complete);  // what was queued was written and closed
}

TEST_CASE("disk full: stop, drop the oldest segment, or degrade") {
  constexpr std::uint64_t kPackets = 120;
  fe::NodeRegistry registry;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 256);
  const fe::GraphRevision graph = source_graph(registry, pool, kPackets);

  SUBCASE("StopRecording") {
    fe_test::ScratchDir dir;
    rec::RecordingPolicy policy = payload_policy(dir.path());
    policy.limits.queue_records = 100000;
    policy.limits.queue_bytes = std::size_t{64} << 20U;
    rec::RecorderOptions options;
    options.storage = std::make_shared<fe_test::TestStorage>(std::chrono::microseconds(0),
                                                             std::uint64_t{256} << 10U);
    auto recorder = fe_test::make_recorder(policy, options);
    {
      fe::EngineOptions engine_options;
      engine_options.hooks.packet_tap = recorder->tap();
      const auto engine = fe_test::make_engine(std::move(engine_options));
      fe::SubscribeOptions only;
      only.kinds = fe::event_kind_bit(fe::EventKind::DiskPressure);
      auto subscription = engine->subscribe(only).value();
      REQUIRE(recorder->attach(*engine).ok());
      run_batch(*engine, graph);
      std::vector<fe::Event> pressure;
      REQUIRE(fe_test::eventually([&] {
        for (fe::Event& event : drain(*subscription)) {
          pressure.push_back(std::move(event));
        }
        return !pressure.empty();
      }));
      CHECK(recorder->stats().state == rec::RecorderState::Stopped);
      CHECK(pressure[0].component == "recording");
      CHECK(pressure[0].error.code() == fe::StatusCode::ResourceExhausted);
    }
    CHECK(recorder->stop().code() == fe::StatusCode::ResourceExhausted);
    const rec::RecorderStats stats = recorder->stats();
    CHECK(stats.disk_full >= 1);
    CHECK(stats.packets_dropped > 0);
    // What reached the disk is readable.
    const auto reader = fe_test::open_recording(dir.path());
    const auto packets = fe_test::data_packets(fe_test::read_entries(*reader));
    CHECK(!packets.empty());
    CHECK(packets.size() < kPackets);
    CHECK(packets.front().packet->header().sequence == 0);
  }

  SUBCASE("DropOldestSegment") {
    fe_test::ScratchDir dir;
    rec::RecordingPolicy policy = payload_policy(dir.path());
    policy.limits.queue_records = 100000;
    policy.limits.queue_bytes = std::size_t{64} << 20U;
    policy.limits.segment_bytes = std::uint64_t{256} << 10U;
    policy.limits.max_total_bytes = std::uint64_t{1} << 20U;
    policy.limits.disk_full = rec::DiskFullPolicy::DropOldestSegment;
    auto recorder = fe_test::make_recorder(policy);
    {
      fe::EngineOptions engine_options;
      engine_options.hooks.packet_tap = recorder->tap();
      const auto engine = fe_test::make_engine(std::move(engine_options));
      run_batch(*engine, graph);
    }
    REQUIRE(recorder->stop().ok());
    const rec::RecorderStats stats = recorder->stats();
    CHECK(stats.segments_deleted > 0);
    CHECK(stats.disk_full > 0);
    std::uint64_t on_disk = 0;
    for (const std::string& file : dir.files()) {
      on_disk += std::filesystem::file_size(file);
    }
    CHECK(on_disk <= policy.limits.max_total_bytes);
    const auto reader = fe_test::open_recording(dir.path());
    CHECK(!reader->info().truncated);
    const auto packets = fe_test::data_packets(fe_test::read_entries(*reader));
    REQUIRE(!packets.empty());
    CHECK(packets.front().packet->header().sequence > 0);             // the oldest were dropped
    CHECK(packets.back().packet->header().sequence == kPackets - 1);  // the newest are kept
    // Each remaining segment describes itself.
    CHECK(reader->info().graphs.size() == 1);
    CHECK(reader->info().channels.size() == 1);
  }

  SUBCASE("DegradeLevel") {
    fe_test::ScratchDir dir;
    rec::RecordingPolicy policy = payload_policy(dir.path());
    policy.limits.queue_records = 100000;
    policy.limits.queue_bytes = std::size_t{64} << 20U;
    policy.limits.max_total_bytes = std::uint64_t{512} << 10U;
    policy.limits.disk_full = rec::DiskFullPolicy::DegradeLevel;
    auto recorder = fe_test::make_recorder(policy);
    {
      fe::EngineOptions engine_options;
      engine_options.hooks.packet_tap = recorder->tap();
      const auto engine = fe_test::make_engine(std::move(engine_options));
      run_batch(*engine, graph);
    }
    REQUIRE(recorder->stop().ok());
    const rec::RecorderStats stats = recorder->stats();
    CHECK(stats.level_cap == RecordLevel::HeaderOnly);
    CHECK(stats.disk_full >= 1);
    const auto reader = fe_test::open_recording(dir.path());
    const auto entries = fe_test::read_entries(*reader);
    CHECK(lost(entries, rec::LossReason::DiskFull) > 0);
    const auto packets = fe_test::data_packets(entries);
    REQUIRE(!packets.empty());
    CHECK(packets.front().level == RecordLevel::FullPayload);
    CHECK(packets.back().level == RecordLevel::HeaderOnly);
    CHECK(packets.back().packet->header().sequence == kPackets - 1);
    CHECK(packets.size() + lost(entries, rec::LossReason::DiskFull) == kPackets);
  }
}

namespace {

// Local files that fill up after `capacity` bytes, naming the file in the error as local
// storage does ("cannot write recording file '<path>': ...").
class NamingFullStorage final : public rec::RecordingStorage {
 public:
  explicit NamingFullStorage(std::uint64_t capacity) : capacity_(capacity) {}
  fe::Status create_directory(const std::string& path) override {
    return inner_->create_directory(path);
  }
  fe::Result<std::unique_ptr<rec::RecordingFile>> create(const std::string& path) override {
    FE_ASSIGN_OR_RETURN(std::unique_ptr<rec::RecordingFile> file, inner_->create(path));
    return std::unique_ptr<rec::RecordingFile>(new File(std::move(file), *this, path));
  }
  fe::Status remove(const std::string& path) override { return inner_->remove(path); }

 private:
  class File final : public rec::RecordingFile {
   public:
    File(std::unique_ptr<rec::RecordingFile> inner, NamingFullStorage& storage, std::string path)
        : inner_(std::move(inner)), storage_(storage), path_(std::move(path)) {}
    fe::Status write(const std::uint8_t* data, std::size_t size) override {
      if (storage_.used_.fetch_add(size) + size > storage_.capacity_) {
        return fe::resource_exhausted_error("cannot write recording file '" + path_ +
                                            "': No space left on device");
      }
      return inner_->write(data, size);
    }
    fe::Status flush() override { return inner_->flush(); }
    fe::Status close() override { return inner_->close(); }

   private:
    std::unique_ptr<rec::RecordingFile> inner_;
    NamingFullStorage& storage_;
    std::string path_;
  };

  std::shared_ptr<rec::RecordingStorage> inner_ = rec::local_storage();
  const std::uint64_t capacity_;
  std::atomic<std::uint64_t> used_{0};
};

}  // namespace

TEST_CASE("recorder events name the recording by RecorderOptions::name, not its directory") {
  fe::NodeRegistry registry;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 256);
  const fe::GraphRevision graph = source_graph(registry, pool, 120);
  fe_test::ScratchDir dir;
  rec::RecordingPolicy policy = payload_policy(dir.path() + "/data/recordings/field-7");
  policy.limits.queue_records = 100000;
  policy.limits.queue_bytes = std::size_t{64} << 20U;
  rec::RecorderOptions options;
  options.storage = std::make_shared<NamingFullStorage>(std::uint64_t{256} << 10U);
  options.name = "field-7";
  auto recorder = fe_test::make_recorder(policy, options);
  std::vector<fe::Event> events;
  {
    fe::EngineOptions engine_options;
    engine_options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(engine_options));
    fe::SubscribeOptions only;
    only.kinds = fe::event_kind_bit(fe::EventKind::Recording) |
                 fe::event_kind_bit(fe::EventKind::DiskPressure);
    auto subscription = engine->subscribe(only).value();
    REQUIRE(recorder->attach(*engine).ok());
    run_batch(*engine, graph);
    REQUIRE(fe_test::eventually([&] {
      for (fe::Event& event : drain(*subscription)) {
        events.push_back(std::move(event));
      }
      return std::any_of(events.begin(), events.end(), [](const fe::Event& event) {
        return event.kind == fe::EventKind::DiskPressure;
      });
    }));
  }
  (void)recorder->stop();
  REQUIRE(!events.empty());
  CHECK(events.front().message == "recording to 'field-7'");
  bool named_file = false;
  for (const fe::Event& event : events) {
    INFO(event.message);
    CHECK(event.message.find(dir.path()) == std::string::npos);
    CHECK(event.error.message().find(dir.path()) == std::string::npos);
    named_file = named_file || event.error.message().find("'field-7/segment-") != std::string::npos;
  }
  CHECK(named_file);
  // The recorder's own view keeps the directory.
  CHECK(recorder->directory() == policy.directory);
}

TEST_CASE("retention keeps the newest segments") {
  fe::NodeRegistry registry;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 256);
  const fe::GraphRevision graph = source_graph(registry, pool, 100);
  for (const std::uint32_t keep : {1U, 2U}) {
    INFO("max_segments " << keep);
    fe_test::ScratchDir dir;
    rec::RecordingPolicy policy = payload_policy(dir.path());
    policy.limits.queue_records = 100000;
    policy.limits.queue_bytes = std::size_t{64} << 20U;
    policy.limits.segment_bytes = std::uint64_t{128} << 10U;
    policy.limits.max_segments = keep;
    auto recorder = fe_test::make_recorder(policy);
    {
      fe::EngineOptions engine_options;
      engine_options.hooks.packet_tap = recorder->tap();
      const auto engine = fe_test::make_engine(std::move(engine_options));
      run_batch(*engine, graph);
    }
    REQUIRE(recorder->stop().ok());
    const rec::RecorderStats stats = recorder->stats();
    CHECK(stats.segments_deleted > 0);
    CHECK(dir.files().size() == keep);  // exactly the newest `keep`, after the final close
    const auto reader = fe_test::open_recording(dir.path());
    CHECK(reader->info().segments.size() == keep);
    CHECK(!reader->info().truncated);
    // Statistics are the recorder's cumulative counters, not a sum over segments.
    CHECK(reader->info().statistic("packets_recorded") == stats.packets_recorded);
    CHECK(fe_test::data_packets(fe_test::read_entries(*reader)).back().packet->header().sequence ==
          99);
  }
}

TEST_CASE("a disk that stays full ends DropOldestSegment instead of looping") {
  fe::NodeRegistry registry;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 256);
  const fe::GraphRevision graph = source_graph(registry, pool, 60);
  fe_test::ScratchDir dir;
  rec::RecordingPolicy policy = payload_policy(dir.path());
  policy.limits.queue_records = 100000;
  policy.limits.queue_bytes = std::size_t{64} << 20U;
  policy.limits.chunk_bytes = std::size_t{128} << 10U;  // larger than the disk
  policy.limits.disk_full = rec::DiskFullPolicy::DropOldestSegment;
  rec::RecorderOptions options;
  options.storage = std::make_shared<fe_test::TestStorage>(std::chrono::microseconds(0),
                                                           std::uint64_t{64} << 10U);
  auto recorder = fe_test::make_recorder(policy, options);
  {
    fe::EngineOptions engine_options;
    engine_options.hooks.packet_tap = recorder->tap();
    const auto engine = fe_test::make_engine(std::move(engine_options));
    run_batch(*engine, graph);
  }
  REQUIRE(
      fe_test::eventually([&] { return recorder->stats().state == rec::RecorderState::Stopped; }));
  CHECK(recorder->stop().code() == fe::StatusCode::ResourceExhausted);
  CHECK(recorder->stats().segments_written < 50);
}

TEST_CASE("fan-out, triggers and cancel while recording (stress)") {
  const int rounds = fe_test::kSanitized ? 4 : 10;
  fe::NodeRegistry registry;
  fe::CopyStats copies;
  const fe::BufferPool pool = fe_test::make_pool(kPayload, 512, &copies);
  const fe::GraphRevision graph = source_graph(registry, pool, 0);  // unbounded source
  fe_test::ScratchDir dir;
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = dir.path();
  rec::RecordingPoint a = fe_test::point(PointKind::Edge, RecordLevel::FullPayload);
  a.edge = "pass.out->a.in";
  rec::RecordingPoint b = fe_test::point(PointKind::InputPort, RecordLevel::HeaderMetadata);
  b.node = "b";
  b.port = "in";
  policy.points = {a, b, fe_test::point(PointKind::Run, RecordLevel::HeaderOnly),
                   fe_test::point(PointKind::Run, RecordLevel::Timeline)};
  policy.mode = rec::RecordMode::Triggered;
  policy.trigger.pre_window_ns = 2'000'000;
  policy.trigger.post_window_ns = 2'000'000;
  policy.trigger.ring_packets = 64;
  policy.limits.queue_bytes = std::size_t{2} << 20U;
  auto recorder = fe_test::make_recorder(policy);
  {
    fe::EngineOptions options;
    options.hooks.packet_tap = recorder->tap();
    options.hooks.copy_stats = &copies;
    options.default_domain_workers = 4;
    const auto engine = fe_test::make_engine(std::move(options));
    REQUIRE(recorder->attach(*engine).ok());
    std::atomic<bool> done{false};
    std::thread triggers([&] {
      while (!done.load()) {
        (void)recorder->trigger("stress");
        std::this_thread::sleep_for(std::chrono::milliseconds(3));
      }
    });
    for (int round = 0; round < rounds; ++round) {
      auto instance = fe_test::instantiate(*engine, graph);
      REQUIRE(instance->start(fe_test::stream_options()).ok());
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      if (round % 2 == 0) {
        instance->cancel();
      } else {
        REQUIRE(instance->stop(fe::StopRequest::immediate()).ok());
      }
      (void)fe_test::wait_result(*instance);
    }
    done.store(true);
    triggers.join();
  }
  REQUIRE(recorder->stop().ok());
  CHECK(copies.snapshot().copies == 0);
  CHECK(pool.stats().in_use_blocks == 0);  // the rings and the queue released every payload
  const rec::RecorderStats stats = recorder->stats();
  CHECK(stats.triggers > 0);
  CHECK(stats.queue_records == 0);
  const auto reader = fe_test::open_recording(dir.path());
  CHECK(!reader->info().truncated);
  // Every chunk reads back, one at a time: read_all() holds every restored payload, more than
  // the reader's pool holds when a fast machine records tens of MB here.
  rec::RecordingCursor cursor = reader->cursor();
  rec::RecordingEntry entry;
  std::size_t entries = 0;
  for (;;) {
    const fe::Result<bool> next = cursor.next(entry);
    REQUIRE_MESSAGE(next.ok(), next.status().to_string());
    if (!*next) {
      break;
    }
    ++entries;
  }
  CHECK(entries > 0);
}
