// P0 acceptance #9 (PRD §24.1): every edge is bounded and applies its queue-full policy at
// capacity (FR-QUEUE-001..004, 006).
//
// Deterministic harness: a "burst" source emits all packets in one activation. The first
// packet is taken at once by the consumer's first activation, which then blocks on a gate
// until the source has emitted everything, so the remaining packets meet a full queue in a
// known order. The consumer runs on its own single-worker domain.
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "test_support.h"

namespace {

using fe::QueueFullPolicy;
using fe_test::describe;

constexpr const char* kEdge = "src.out->dst.in";

struct Harness {
  std::uint64_t count = 5;
  // Payload bytes per packet (0 = no payload). Byte i of packet s is (s + i) % 251.
  std::size_t payload = 0;
  const fe::BufferPool* pool = nullptr;
  fe::EngineOptions engine;
  // Checked from inside the source after its last emit (e.g. spill files exist).
  std::function<void()> after_burst;
  // Runs on the same instance; the outcome is the last run's.
  int rounds = 1;
};

struct Outcome {
  fe::Status status;
  std::vector<fe::PacketRef> received;
  fe::EdgeMetrics edge;
};

fe::Packet make_packet(std::uint64_t sequence, std::size_t payload, const fe::BufferPool* pool) {
  fe::Packet packet = fe_test::seq_packet(sequence);
  // CHECK, not REQUIRE: this runs inside node code on engine workers.
  CHECK(packet.metadata().set_int("v", static_cast<std::int64_t>(sequence)).ok());
  if (payload > 0) {
    fe::Result<fe::WritableLease> lease = pool->acquire(payload);
    CHECK(lease.ok());
    if (!lease.ok()) {
      return packet;
    }
    for (std::size_t i = 0; i < payload; ++i) {
      lease->data()[i] = static_cast<std::byte>((sequence + i) % 251);
    }
    CHECK(packet.add_payload(fe::BufferView(std::move(lease).value().publish())).ok());
  }
  return packet;
}

bool payload_matches(const fe::Packet& packet, std::size_t payload) {
  if (payload == 0) {
    return packet.payload_count() == 0;
  }
  if (packet.payload_count() != 1 || packet.payload(0).length() != payload) {
    return false;
  }
  const std::byte* data = packet.payload(0).data();
  for (std::size_t i = 0; i < payload; ++i) {
    if (data[i] != static_cast<std::byte>((packet.header().sequence + i) % 251)) {
      return false;
    }
  }
  return true;
}

Outcome run_burst(const fe::EdgeOptions& edge, Harness harness) {
  fe::NodeRegistry registry;
  auto gate = std::make_shared<fe_test::Gate>();
  auto received = std::make_shared<fe_test::Recorder<fe::PacketRef>>();

  fe_test::NodeHooks source;
  source.process = [gate, harness](fe::ProcessContext& ctx) {
    fe::Status status;
    for (std::uint64_t i = 0; i < harness.count && status.ok(); ++i) {
      status = ctx.emit(0, make_packet(i, harness.payload, harness.pool));
    }
    if (harness.after_burst) {
      harness.after_burst();
    }
    ctx.source_done();
    gate->open();
    return status;
  };
  fe_test::add_type(registry, describe("t.burst", {}, {"out"}), source);

  fe_test::NodeHooks sink;
  sink.process = [gate, received](fe::ProcessContext& ctx) {
    gate->wait();
    received->add(ctx.input_ref(0));
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.gated_sink", {"in"}, {}), sink);

  fe::GraphBuilder builder("policy", registry);
  builder.add_node("src", "t.burst")
      .add_node("dst", "t.gated_sink", fe_test::on_domain("consumer"))
      .connect({"src", "out"}, {"dst", "in"}, edge);
  harness.engine.domains.push_back(fe_test::domain("consumer", 1));
  const auto engine = fe_test::make_engine(std::move(harness.engine));
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
      engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());

  Outcome outcome;
  for (int round = 0; round < harness.rounds; ++round) {
    gate->reset();
    received->clear();
    outcome.status = (*instance)->run_single_shot({}).status();
  }
  outcome.received = received->values();
  outcome.edge = fe_test::edge_metrics(**instance, kEdge);
  REQUIRE(outcome.edge.id == kEdge);
  CHECK(outcome.edge.peak_depth <= edge.max_packets);
  CHECK(outcome.edge.peak_staged <= edge.max_staged_packets);
  return outcome;
}

std::vector<std::uint64_t> received_sequences(const Outcome& outcome) {
  return fe_test::sequences(outcome.received);
}

fe::EdgeOptions policy(QueueFullPolicy queue_policy, std::size_t capacity) {
  return fe::EdgeOptions::with_policy(queue_policy, capacity);
}

using Seq = std::vector<std::uint64_t>;

}  // namespace

TEST_CASE("queue-full policies at capacity 1") {
  Harness harness;
  harness.count = 5;

  SUBCASE("Block holds the overflow on the producer side and loses nothing") {
    const Outcome outcome = run_burst(policy(QueueFullPolicy::Block, 1), harness);
    REQUIRE(outcome.status.ok());
    CHECK(received_sequences(outcome) == Seq{0, 1, 2, 3, 4});
    CHECK(outcome.edge.peak_depth == 1);
    CHECK(outcome.edge.peak_staged == 3);
    CHECK(outcome.edge.overflows == 3);
    CHECK(outcome.edge.dropped == 0);
    CHECK(outcome.edge.backpressure_events >= 1);
  }
  SUBCASE("DropOldest keeps the newest") {
    const Outcome outcome = run_burst(policy(QueueFullPolicy::DropOldest, 1), harness);
    REQUIRE(outcome.status.ok());
    CHECK(received_sequences(outcome) == Seq{0, 4});
    CHECK(outcome.edge.dropped == 3);
    CHECK(outcome.edge.overflows == 3);
  }
  SUBCASE("DropNewest keeps the oldest") {
    const Outcome outcome = run_burst(policy(QueueFullPolicy::DropNewest, 1), harness);
    REQUIRE(outcome.status.ok());
    CHECK(received_sequences(outcome) == Seq{0, 1});
    CHECK(outcome.edge.dropped == 3);
  }
  SUBCASE("LatestOnly keeps only the latest") {
    const Outcome outcome = run_burst(policy(QueueFullPolicy::LatestOnly, 1), harness);
    REQUIRE(outcome.status.ok());
    CHECK(received_sequences(outcome) == Seq{0, 4});
  }
  SUBCASE("Sample keeps every sample_every-th overflow") {
    fe::EdgeOptions options = policy(QueueFullPolicy::Sample, 1);
    options.sample_every = 2;
    const Outcome outcome = run_burst(options, harness);
    REQUIRE(outcome.status.ok());
    CHECK(received_sequences(outcome) == Seq{0, 3});
    CHECK(outcome.edge.dropped == 3);  // 2 and 4 discarded, 1 replaced by 3

    options.sample_every = 1;
    CHECK(received_sequences(run_burst(options, harness)) == Seq{0, 4});

    // The overflow count restarts with every run of an instance.
    options.sample_every = 2;
    harness.rounds = 2;
    CHECK(received_sequences(run_burst(options, harness)) == Seq{0, 3});
  }
  SUBCASE("Coalesce without a function keeps the newest packet") {
    const Outcome outcome = run_burst(policy(QueueFullPolicy::Coalesce, 1), harness);
    REQUIRE(outcome.status.ok());
    CHECK(received_sequences(outcome) == Seq{0, 4});
    CHECK(outcome.edge.coalesced == 3);
    CHECK(outcome.edge.dropped == 0);  // merges are not drops: `coalesced` accounts for them
  }
  SUBCASE("Coalesce merges with the given function") {
    fe::EdgeOptions options = policy(QueueFullPolicy::Coalesce, 1);
    options.coalesce = [](const fe::Packet& queued,
                          const fe::Packet& incoming) -> fe::Result<fe::Packet> {
      fe::Packet merged = incoming;
      const std::int64_t sum =
          *queued.metadata().get<std::int64_t>("v") + *incoming.metadata().get<std::int64_t>("v");
      FE_RETURN_IF_ERROR(merged.metadata().set_int("v", sum));
      return merged;
    };
    const Outcome outcome = run_burst(options, harness);
    REQUIRE(outcome.status.ok());
    REQUIRE(outcome.received.size() == 2);
    CHECK(outcome.received[1]->header().sequence == 4);
    CHECK(*outcome.received[1]->metadata().get<std::int64_t>("v") == 1 + 2 + 3 + 4);
    CHECK(outcome.edge.coalesced == 3);
  }
  SUBCASE("Coalesce function errors fail the run") {
    fe::EdgeOptions options = policy(QueueFullPolicy::Coalesce, 1);
    options.coalesce = [](const fe::Packet&, const fe::Packet&) -> fe::Result<fe::Packet> {
      return fe::invalid_argument_error("cannot merge");
    };
    const Outcome outcome = run_burst(options, harness);
    CHECK(outcome.status.code() == fe::StatusCode::InvalidArgument);
    CHECK(outcome.status.message().find("edge 'src.out->dst.in': coalesce failed: cannot merge") !=
          std::string::npos);
  }
  SUBCASE("Fail fails the run with a clear status") {
    const fe::BufferPool pool = fe_test::make_pool(64, 16);
    harness.payload = 32;
    harness.pool = &pool;
    {
      const Outcome outcome = run_burst(policy(QueueFullPolicy::Fail, 1), harness);
      CHECK(outcome.status.code() == fe::StatusCode::ResourceExhausted);
      CHECK(outcome.status.message() ==
            "edge 'src.out->dst.in' is full (policy Fail, max_packets 1, max_bytes 268435456)");
    }
    CHECK(pool.stats().in_use_blocks == 0);
  }
}

TEST_CASE("queue-full policies at capacity 2") {
  Harness harness;
  harness.count = 7;
  CHECK(received_sequences(run_burst(policy(QueueFullPolicy::DropOldest, 2), harness)) ==
        Seq{0, 5, 6});
  CHECK(received_sequences(run_burst(policy(QueueFullPolicy::DropNewest, 2), harness)) ==
        Seq{0, 1, 2});
  CHECK(received_sequences(run_burst(policy(QueueFullPolicy::LatestOnly, 2), harness)) ==
        Seq{0, 5, 6});
  fe::EdgeOptions sample = policy(QueueFullPolicy::Sample, 2);
  sample.sample_every = 2;
  CHECK(received_sequences(run_burst(sample, harness)) == Seq{0, 4, 6});
  CHECK(received_sequences(run_burst(policy(QueueFullPolicy::Block, 2), harness)) ==
        Seq{0, 1, 2, 3, 4, 5, 6});
}

TEST_CASE("the byte bound applies alongside the packet bound") {
  const fe::BufferPool pool = fe_test::make_pool(1024, 16);
  Harness harness;
  harness.count = 5;
  harness.payload = 1000;
  harness.pool = &pool;
  fe::EdgeOptions options = policy(QueueFullPolicy::DropNewest, 10);
  options.max_bytes = 2000;
  {
    const Outcome outcome = run_burst(options, harness);
    REQUIRE(outcome.status.ok());
    CHECK(received_sequences(outcome) == Seq{0, 1, 2});
    CHECK(outcome.edge.peak_bytes == 2000);
  }
  CHECK(pool.stats().in_use_blocks == 0);
}

TEST_CASE("Block fails the run when a producer overflows max_staged_packets") {
  Harness harness;
  harness.count = 6;
  fe::EdgeOptions options = policy(QueueFullPolicy::Block, 1);
  options.max_staged_packets = 2;
  const Outcome outcome = run_burst(options, harness);
  CHECK(outcome.status.code() == fe::StatusCode::ResourceExhausted);
  CHECK(outcome.status.message().find("more than max_staged_packets (2)") != std::string::npos);
}

TEST_CASE("Block exerts backpressure on the upstream producer") {
  fe::NodeRegistry registry;
  fe_test::Gate gate;
  std::atomic<int> source_activations{0};
  constexpr std::uint64_t kCount = 12;

  fe_test::NodeHooks source;
  auto next = std::make_shared<std::uint64_t>(0);
  source.process = [&source_activations, next](fe::ProcessContext& ctx) {
    source_activations.fetch_add(1);
    FE_RETURN_IF_ERROR(ctx.emit(0, fe_test::seq_packet((*next)++)));
    if (*next == kCount) {
      ctx.source_done();
    }
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.source", {}, {"out"}), source);
  fe_test::Recorder<std::uint64_t> received;
  fe_test::NodeHooks sink;
  sink.process = [&](fe::ProcessContext& ctx) {
    gate.wait();
    received.add(ctx.input(0)->header().sequence);
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.sink", {"in"}, {}), sink);

  fe::GraphBuilder builder("backpressure", registry);
  builder.add_node("src", "t.source")
      .add_node("dst", "t.sink", fe_test::on_domain("consumer"))
      .connect({"src", "out"}, {"dst", "in"}, policy(QueueFullPolicy::Block, 2));
  fe::EngineOptions options;
  options.domains.push_back(fe_test::domain("consumer", 1));
  const auto engine = fe_test::make_engine(std::move(options));
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance =
      engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());

  fe::Status status;
  std::thread runner([&] { status = (*instance)->run_single_shot({}).status(); });
  // The consumer holds packet 0; packets 1 and 2 fill the edge; the producer is held back.
  CHECK(fe_test::eventually([&] {
    const fe::EdgeMetrics edge = fe_test::edge_metrics(**instance, kEdge);
    return edge.depth == 2 && edge.backpressure_events >= 1;
  }));
  CHECK(source_activations.load() == 3);
  for (int i = 0; i < 1000; ++i) {
    std::this_thread::yield();
  }
  CHECK(source_activations.load() == 3);  // still held: no activation without room
  CHECK(fe_test::edge_metrics(**instance, kEdge).staged == 0);
  gate.open();
  runner.join();
  REQUIRE(status.ok());

  std::vector<std::uint64_t> expected;
  for (std::uint64_t i = 0; i < kCount; ++i) {
    expected.push_back(i);
  }
  CHECK(received.values() == expected);
  const fe::EdgeMetrics edge = fe_test::edge_metrics(**instance, kEdge);
  CHECK(edge.peak_depth == 2);
  CHECK(edge.peak_staged == 0);
  CHECK(edge.backpressure_ns > 0);
  CHECK(edge.total_wait_ns > 0);
  CHECK(source_activations.load() == static_cast<int>(kCount));
}

TEST_CASE("SpillToDisk spills to local files and restores in order") {
  const std::filesystem::path directory =
      std::filesystem::temp_directory_path() /
      ("fe_spill_test_" + std::to_string(reinterpret_cast<std::uintptr_t>(&directory)));
  std::error_code error;
  std::filesystem::remove_all(directory, error);
  REQUIRE(std::filesystem::create_directories(directory, error));
  const auto file_count = [&directory] {
    std::error_code ignored;
    return std::distance(std::filesystem::directory_iterator(directory, ignored),
                         std::filesystem::directory_iterator());
  };

  fe::CopyStats spill_stats;
  const fe::BufferPool source_pool = fe_test::make_pool(4096, 64);
  const fe::BufferPool restore_pool = fe_test::make_pool(4096, 64, &spill_stats);
  std::atomic<long> files_during_burst{0};

  Harness harness;
  harness.payload = 3000;
  harness.pool = &source_pool;
  harness.engine.spill_directory = directory.string();
  harness.engine.spill_pool = restore_pool;
  harness.after_burst = [&] { files_during_burst.store(static_cast<long>(file_count())); };

  SUBCASE("overflow goes to disk and comes back in FIFO order") {
    harness.count = 12;
    const Outcome outcome = run_burst(policy(QueueFullPolicy::SpillToDisk, 2), harness);
    REQUIRE(outcome.status.ok());
    Seq expected;
    for (std::uint64_t i = 0; i < harness.count; ++i) {
      expected.push_back(i);
    }
    CHECK(received_sequences(outcome) == expected);
    for (const fe::PacketRef& packet : outcome.received) {
      CHECK(payload_matches(*packet, harness.payload));
      CHECK(*packet->metadata().get<std::int64_t>("v") ==
            static_cast<std::int64_t>(packet->header().sequence));
    }
    CHECK(files_during_burst.load() >= 1);
    CHECK(outcome.edge.spilled == 9);  // 1 in flight + 2 queued, the rest spilled
    CHECK(outcome.edge.restored == 9);
    CHECK(outcome.edge.peak_depth <= 2);
    CHECK(outcome.edge.dropped == 0);
    CHECK(spill_stats.snapshot().spill_copies == 9);
    CHECK(spill_stats.snapshot().bytes_copied == 9 * harness.payload);
  }
  SUBCASE("a full spill store falls back to Block") {
    harness.count = 10;
    fe::EdgeOptions options = policy(QueueFullPolicy::SpillToDisk, 1);
    options.spill.max_packets = 3;
    const Outcome outcome = run_burst(options, harness);
    REQUIRE(outcome.status.ok());
    CHECK(received_sequences(outcome) == Seq{0, 1, 2, 3, 4, 5, 6, 7, 8, 9});
    CHECK(outcome.edge.peak_staged == 5);
    CHECK(outcome.edge.spilled >= 3);
    CHECK(outcome.edge.restored == outcome.edge.spilled);
  }
  // Spill files are deleted once the run's queues are released.
  CHECK(file_count() == 0);
  CHECK(source_pool.stats().in_use_blocks == 0);
  CHECK(restore_pool.stats().in_use_blocks == 0);
  std::filesystem::remove_all(directory, error);
}

TEST_CASE("SpillToDisk restores multi-MiB payloads through the engine's default spill pool") {
  const fe::BufferPool source_pool = fe_test::make_pool(std::size_t{2} << 20U, 64);
  Harness harness;
  harness.count = 40;
  harness.payload = std::size_t{2} << 20U;
  harness.pool = &source_pool;
  {
    const Outcome outcome = run_burst(policy(QueueFullPolicy::SpillToDisk, 16), harness);
    INFO(outcome.status.to_string());
    REQUIRE(outcome.status.ok());
    REQUIRE(outcome.received.size() == harness.count);
    for (std::uint64_t i = 0; i < harness.count; ++i) {
      CHECK(outcome.received[i]->header().sequence == i);
    }
    CHECK(payload_matches(*outcome.received.back(), harness.payload));
    CHECK(outcome.edge.spilled == 23);  // 1 in flight + 16 queued, the rest spilled
    CHECK(outcome.edge.restored == 23);
  }
  CHECK(source_pool.stats().in_use_blocks == 0);
}

namespace {

// Restore pool of `max_blocks` 64-byte buffers, named for the errors it appears in.
fe::BufferPool small_restore_pool(std::uint32_t max_blocks) {
  fe::BufferPoolOptions options;
  options.name = "small_restore";
  options.size_classes.push_back({64, max_blocks, 0});
  fe::Result<fe::BufferPool> pool = fe::BufferPool::create(std::move(options));
  REQUIRE(pool.ok());
  return std::move(pool).value();
}

// "src" emits `count` packets with 64-byte payloads in one activation into a SpillToDisk edge
// of capacity 1; "fwd" forwards them zero-copy and waits until the burst is complete, so
// every packet after the first two is spilled and restored into the engine's spill pool.
// Each packet carries `payloads` copies of its payload.
void add_spill_chain(fe::NodeRegistry& registry, const fe::BufferPool& source_pool,
                     std::uint64_t count, std::size_t payloads = 1) {
  auto burst_done = std::make_shared<fe_test::Gate>();
  fe_test::NodeHooks source;
  source.process = [burst_done, &source_pool, count, payloads](fe::ProcessContext& ctx) {
    fe::Status status;
    for (std::uint64_t i = 0; i < count && status.ok(); ++i) {
      fe::Packet packet = make_packet(i, 64, &source_pool);
      for (std::size_t extra = 1; extra < payloads && status.ok(); ++extra) {
        status = packet.add_payload(make_packet(i, 64, &source_pool).payload(0));
      }
      status = status.ok() ? ctx.emit(0, std::move(packet)) : status;
    }
    ctx.source_done();
    burst_done->open();
    return status;
  };
  fe_test::add_type(registry, describe("t.burst", {}, {"out"}), source);
  fe_test::NodeHooks forward;
  forward.process = [burst_done](fe::ProcessContext& ctx) {
    burst_done->wait();
    return ctx.emit(0, ctx.input_ref(0));
  };
  fe_test::add_type(registry, describe("t.forward", {"in"}, {"out"}), forward);
}

fe::GraphRevision spill_to_output(const fe::NodeRegistry& registry) {
  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.burst")
      .add_node("fwd", "t.forward")
      .connect({"src", "out"}, {"fwd", "in"}, policy(QueueFullPolicy::SpillToDisk, 1))
      .add_output("frames", {"fwd", "out"});
  return fe_test::build(builder);
}

fe::EngineOptions spill_engine(const fe::BufferPool& restore_pool) {
  fe::EngineOptions options;
  options.spill_pool = restore_pool;
  return options;
}

}  // namespace

TEST_CASE("A full spill restore pool holds the restore back until a buffer returns") {
  // The forwarder passes restored payloads zero-copy into a 16-packet edge while the sink
  // holds its first packet, so more restored payloads would be alive at once than the
  // restore pool has.
  constexpr std::uint64_t kCount = 30;
  const fe::BufferPool source_pool = fe_test::make_pool(64, 64);
  const fe::BufferPool restore_pool = small_restore_pool(4);
  fe::NodeRegistry registry;
  add_spill_chain(registry, source_pool, kCount);
  auto received = std::make_shared<fe_test::Recorder<std::uint64_t>>();
  auto wrong = std::make_shared<std::atomic<int>>(0);
  fe_test::NodeHooks sink;
  sink.process = [received, wrong](fe::ProcessContext& ctx) {
    if (received->size() == 0) {
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    received->add(ctx.input(0)->header().sequence);
    wrong->fetch_add(payload_matches(*ctx.input(0), 64) ? 0 : 1);
    return fe::Status();
  };
  fe_test::add_type(registry, describe("t.slow_sink", {"in"}, {}), sink);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.burst")
      .add_node("fwd", "t.forward")
      .add_node("dst", "t.slow_sink")
      .connect({"src", "out"}, {"fwd", "in"}, policy(QueueFullPolicy::SpillToDisk, 1))
      .connect({"fwd", "out"}, {"dst", "in"});
  {
    const auto engine = fe_test::make_engine(spill_engine(restore_pool));
    auto instance = engine->instantiate(fe_test::build(builder));
    REQUIRE(instance.ok());
    const fe::Result<fe::SingleShotResult> result = (*instance)->run_single_shot({});
    INFO(result.status().to_string());
    REQUIRE(result.ok());
    Seq expected;
    for (std::uint64_t i = 0; i < kCount; ++i) {
      expected.push_back(i);
    }
    CHECK(received->values() == expected);
    CHECK(wrong->load() == 0);
    const fe::EdgeMetrics edge = fe_test::edge_metrics(**instance, "src.out->fwd.in");
    CHECK(edge.spilled == kCount - 2);  // 1 in flight + 1 queued, the rest spilled
    CHECK(edge.restored == kCount - 2);
    CHECK(edge.dropped == 0);
  }
  const fe::BufferPoolStats stats = restore_pool.stats();
  CHECK(stats.in_use_blocks == 0);
  // The restore did wait: an acquire found the pool full, and was retried only after a
  // buffer came back (at most once per release, not once per take or poll).
  CHECK(stats.acquire_failures >= 1);
  CHECK(stats.acquire_failures <= stats.acquisitions);
}

TEST_CASE("A spill restore whose buffers nothing releases fails the run as a stall") {
  // A single-shot run keeps every output until it ends: the third restore can never get a
  // buffer, and the run must fail rather than wait forever or end without the spilled packets.
  const fe::BufferPool source_pool = fe_test::make_pool(64, 64);
  const fe::BufferPool restore_pool = small_restore_pool(2);
  fe::NodeRegistry registry;
  add_spill_chain(registry, source_pool, 8);
  const auto engine = fe_test::make_engine(spill_engine(restore_pool));
  const fe::Result<fe::SingleShotResult> result =
      engine->run_single_shot(spill_to_output(registry), {});
  REQUIRE_FALSE(result.ok());
  CHECK(result.status().code() == fe::StatusCode::Aborted);
  CHECK(result.status().message() ==
        "run stalled: edge 'src.out->fwd.in' waits to restore a spilled packet, but its "
        "restore pool 'small_restore' had no free buffer for it for 1000 ms while nothing else "
        "in the graph could run; give EngineOptions::spill_pool more max_blocks or bound what "
        "the consumers keep");
}

TEST_CASE("A spill restore waits for buffers a holder outside the graph releases later") {
  // The output callback keeps every packet, and another thread lets them go every 20 ms: the
  // graph goes idle with the restore pool full each time, and must wait instead of failing.
  constexpr std::uint64_t kCount = 8;
  const fe::BufferPool source_pool = fe_test::make_pool(64, 64);
  const fe::BufferPool restore_pool = small_restore_pool(2);
  fe::NodeRegistry registry;
  add_spill_chain(registry, source_pool, kCount);
  const auto engine = fe_test::make_engine(spill_engine(restore_pool));
  auto instance = engine->instantiate(spill_to_output(registry));
  REQUIRE(instance.ok());
  std::mutex mutex;
  std::vector<fe::PacketRef> kept;
  std::atomic<int> outputs{0};
  std::atomic<bool> done{false};
  fe::RunOptions options;
  options.on_output = [&](std::string_view /*name*/, const fe::PacketRef& packet) {
    const std::scoped_lock lock(mutex);
    kept.push_back(packet);
    outputs.fetch_add(1);
  };
  REQUIRE((*instance)->start(std::move(options)).ok());
  std::thread releaser([&] {
    while (!done.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      const std::scoped_lock lock(mutex);
      kept.clear();
    }
  });
  const fe::Result<fe::RunResult> result = (*instance)->wait();
  done.store(true);
  releaser.join();
  REQUIRE(result.ok());
  INFO(result->status.to_string());
  CHECK(result->status.ok());
  CHECK(outputs.load() == static_cast<int>(kCount));
}

TEST_CASE("A spill restore retries while an Input Group timer is pending") {
  // The join's timeout is armed by the right side, which arrives at once; the left side comes
  // through a SpillToDisk edge whose restored payloads the output callback keeps and another
  // thread releases every 20 ms. Each release must restore the next left packet before the
  // timeout, not when it fires: every key joins, none is resolved as partial.
  constexpr std::uint64_t kCount = 6;
  const fe::BufferPool source_pool = fe_test::make_pool(64, 64);
  const fe::BufferPool restore_pool = small_restore_pool(2);
  fe::NodeRegistry registry;
  add_spill_chain(registry, source_pool, kCount);
  fe_test::NodeHooks right;
  right.process = [](fe::ProcessContext& ctx) {
    fe::Status status;
    for (std::uint64_t i = 0; i < kCount && status.ok(); ++i) {
      fe::Packet packet = fe_test::seq_packet(i);
      status = packet.metadata().set_int("v", static_cast<std::int64_t>(i));
      status = status.ok() ? ctx.emit(0, std::move(packet)) : status;
    }
    ctx.source_done();
    return status;
  };
  fe_test::add_type(registry, describe("t.keys", {}, {"out"}), right);
  auto complete = std::make_shared<std::atomic<int>>(0);
  auto partial = std::make_shared<std::atomic<int>>(0);
  fe_test::NodeHooks join;
  join.process = [complete, partial](fe::ProcessContext& ctx) {
    const bool both = ctx.input(0) != nullptr && ctx.input(1) != nullptr;
    (both ? complete : partial)->fetch_add(1);
    return ctx.emit(0, ctx.input(0) != nullptr ? ctx.input_ref(0) : ctx.input_ref(1));
  };
  fe::NodeDescriptor join_type = describe("t.join", {"left", "right"}, {"out"});
  fe::InputGroupDescriptor group;
  group.id = "by_key";
  group.ports = {"left", "right"};
  group.defaults = fe::InputGroupConfig::exact_key({fe::PacketField::metadata("v")});
  group.defaults.timeout_ns = 2'000'000'000;
  group.defaults.missing = fe::MissingPolicy::EmitPartial;
  join_type.input_groups = {group};
  fe_test::add_type(registry, join_type, join);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.burst")
      .add_node("fwd", "t.forward")
      .add_node("keys", "t.keys")
      .add_node("join", "t.join")
      .connect({"src", "out"}, {"fwd", "in"}, policy(QueueFullPolicy::SpillToDisk, 1))
      .connect({"fwd", "out"}, {"join", "left"})
      .connect({"keys", "out"}, {"join", "right"})
      .add_output("frames", {"join", "out"});
  const auto engine = fe_test::make_engine(spill_engine(restore_pool));
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  std::mutex mutex;
  std::vector<fe::PacketRef> kept;
  std::atomic<bool> done{false};
  fe::RunOptions options;
  options.on_output = [&](std::string_view /*name*/, const fe::PacketRef& packet) {
    const std::scoped_lock lock(mutex);
    kept.push_back(packet);
  };
  const auto started = std::chrono::steady_clock::now();
  REQUIRE((*instance)->start(std::move(options)).ok());
  std::thread releaser([&] {
    while (!done.load()) {
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
      const std::scoped_lock lock(mutex);
      kept.clear();
    }
  });
  const fe::Result<fe::RunResult> result = (*instance)->wait();
  const auto took = std::chrono::steady_clock::now() - started;
  done.store(true);
  releaser.join();
  REQUIRE(result.ok());
  INFO(result->status.to_string());
  CHECK(result->status.ok());
  CHECK(complete->load() == static_cast<int>(kCount));
  CHECK(partial->load() == 0);
  CHECK(took < std::chrono::milliseconds(1500));  // not held until the 2 s timeout
}

TEST_CASE("A multi-payload spill restore is retried only after a buffer returns") {
  // Each packet needs two restore buffers; the pool has three, and the single-shot run keeps
  // its outputs. The second restored packet gets one buffer and gives it back: that must not
  // count as a release that makes room, or the restore is retried on every poll.
  const fe::BufferPool source_pool = fe_test::make_pool(64, 64);
  const fe::BufferPool restore_pool = small_restore_pool(3);
  fe::NodeRegistry registry;
  add_spill_chain(registry, source_pool, 8, 2);
  const auto engine = fe_test::make_engine(spill_engine(restore_pool));
  const fe::Result<fe::SingleShotResult> result =
      engine->run_single_shot(spill_to_output(registry), {});
  REQUIRE_FALSE(result.ok());
  CHECK(result.status().code() == fe::StatusCode::Aborted);
  CHECK(result.status().message().find("run stalled: edge 'src.out->fwd.in'") != std::string::npos);
  const fe::BufferPoolStats stats = restore_pool.stats();
  CHECK(stats.acquire_failures >= 1);
  CHECK(stats.acquire_failures <= 2);
}
