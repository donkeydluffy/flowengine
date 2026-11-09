// scan.sim_source through the Node Test Harness and in a small graph.
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/node_test_harness.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/simulator.h"

namespace {

constexpr std::int64_t kWidth = 64;
constexpr std::int64_t kHeight = 48;
constexpr std::int64_t kFrames = 5;

fe::ParamSet small_config() {
  fe::ParamSet config;
  config.set("width", kWidth);
  config.set("height", kHeight);
  config.set("frames", kFrames);
  config.set("fps", 100.0);
  config.set("seed", std::int64_t{9});
  config.set("scene", std::string("sphere"));
  return config;
}

// Records the sequence numbers it receives and whether its input ended (flush after
// End-of-Stream).
struct Recorder {
  std::mutex mutex;
  std::vector<std::uint64_t> sequences;
  std::vector<std::size_t> payloads;
  bool ended = false;
  bool packet_after_end = false;
};

class RecordingSink final : public fe::Node {
 public:
  explicit RecordingSink(Recorder* recorder) : recorder_(recorder) {}

  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d;
    d.type_id = "test.recording_sink";
    d.version = {1, 0, 0};
    d.inputs.push_back(fe::PortDescriptor::of("in", std::string(fe::scanner::kFramesDataType)));
    return d;
  }

  fe::Status process(fe::ProcessContext& ctx) override {
    const fe::Packet* packet = ctx.input(0);
    if (packet == nullptr) {
      return {};
    }
    const std::scoped_lock lock(recorder_->mutex);
    recorder_->packet_after_end = recorder_->packet_after_end || recorder_->ended;
    recorder_->sequences.push_back(packet->header().sequence);
    recorder_->payloads.push_back(packet->payload_count());
    return {};
  }

  fe::Status flush(fe::ProcessContext& /*ctx*/) override {
    const std::scoped_lock lock(recorder_->mutex);
    recorder_->ended = true;
    return {};
  }

 private:
  Recorder* recorder_;
};

}  // namespace

TEST_CASE("(e) scan.sim_source emits one packet per frame through the Node Test Harness") {
  fe::NodeRegistry registry;
  REQUIRE(fe::scanner::register_all(registry).ok());
  CHECK(fe::scanner::register_all(registry).code() == fe::StatusCode::AlreadyExists);
  fe::Result<fe::NodeTestHarness> harness =
      fe::NodeTestHarness::of(registry, fe::scanner::kSimSourceType);
  REQUIRE(harness.ok());
  CHECK(harness->descriptor().concurrency.model == fe::ConcurrencyModel::DedicatedThread);
  CHECK(harness->descriptor().source_recovery == fe::SourceRecovery::Offset);

  fe::NodeTestCase test;
  test.options.config = small_config();
  const fe::Result<fe::NodeTestResult> result = harness->run(test);
  REQUIRE_MESSAGE(result.ok(), result.status().to_string());
  const std::vector<fe::PacketRef>& packets = result->output("frames");
  REQUIRE(packets.size() == kFrames);

  const fe::Result<fe::scanner::SimulatorConfig> config =
      fe::scanner::sim_source_config(small_config());
  REQUIRE(config.ok());
  const fe::Result<fe::scanner::Simulator> sim = fe::scanner::Simulator::create(*config);
  REQUIRE(sim.ok());
  for (std::size_t i = 0; i < packets.size(); ++i) {
    const fe::Packet& p = *packets[i];
    CHECK(p.header().sequence == i);
    CHECK(p.header().event_time_ns == static_cast<std::int64_t>(i) * 10'000'000);
    REQUIRE(p.payload_count() == 3);
    CHECK(*p.metadata().get<std::int64_t>(fe::scanner::kWidthKey) == kWidth);
    CHECK(*p.metadata().get<std::int64_t>(fe::scanner::kHeightKey) == kHeight);
    CHECK(*p.metadata().get<std::int64_t>(fe::scanner::kStrideKey) == kWidth);
    CHECK(p.payload(fe::scanner::kLeftImagePayload).length() ==
          static_cast<std::size_t>(kWidth * kHeight));
    CHECK(p.payload(fe::scanner::kRightImagePayload).length() ==
          static_cast<std::size_t>(kWidth * kHeight));
    const fe::BufferView& truth_view = p.payload(fe::scanner::kGroundTruthPayload);
    const fe::Result<fe::scanner::FrameGroundTruth> truth = fe::scanner::decode_ground_truth(
        reinterpret_cast<const std::uint8_t*>(truth_view.data()), truth_view.length());
    REQUIRE(truth.ok());
    CHECK(truth->frame == i);
    // The payload is the simulator's frame.
    fe::scanner::StereoFrame frame;
    REQUIRE(sim->render(i, frame).ok());
    const auto* left = reinterpret_cast<const std::uint8_t*>(p.payload(0).data());
    CHECK(std::vector<std::uint8_t>(left, left + p.payload(0).length()) == frame.left.pixels());
  }
}

TEST_CASE("(e) scan.sim_source in a graph: sequence 0..N-1, three payloads, then end of stream") {
  fe::NodeRegistry registry;
  REQUIRE(fe::scanner::register_all(registry).ok());
  Recorder recorder;
  REQUIRE(registry
              .register_node(RecordingSink::descriptor(),
                             [&recorder] { return std::make_unique<RecordingSink>(&recorder); })
              .ok());
  fe::NodeOptions source;
  source.config = small_config();
  fe::GraphBuilder builder("sim", registry);
  builder.add_node("sim", std::string(fe::scanner::kSimSourceType), source)
      .add_node("sink", "test.recording_sink")
      .connect({"sim", "frames"}, {"sink", "in"});
  const fe::Result<fe::GraphRevision> graph = builder.build();
  REQUIRE_MESSAGE(graph.ok(), graph.status().to_string());
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create();
  REQUIRE(engine.ok());
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance = (*engine)->instantiate(*graph);
  REQUIRE_MESSAGE(instance.ok(), instance.status().to_string());
  fe::RunOptions options;
  options.mode = fe::RunMode::FiniteBatch;
  const fe::Result<fe::RunResult> run = (*instance)->run_finite_batch(std::move(options));
  REQUIRE(run.ok());
  REQUIRE_MESSAGE(run->status.ok(), run->status.to_string());
  const std::scoped_lock lock(recorder.mutex);
  REQUIRE(recorder.sequences.size() == kFrames);
  for (std::size_t i = 0; i < recorder.sequences.size(); ++i) {
    CHECK(recorder.sequences[i] == i);
    CHECK(recorder.payloads[i] == 3);
  }
  CHECK(recorder.ended);
  CHECK_FALSE(recorder.packet_after_end);
}

TEST_CASE("scan.sim_source rejects a bad configuration at instantiation") {
  fe::NodeRegistry registry;
  REQUIRE(fe::scanner::register_all(registry).ok());
  fe::Result<fe::NodeTestHarness> harness =
      fe::NodeTestHarness::of(registry, fe::scanner::kSimSourceType);
  REQUIRE(harness.ok());
  fe::NodeTestCase test;
  test.options.config = small_config();
  test.options.config.set("ply_path", std::string("no_such_mesh.ply"));
  CHECK_FALSE(harness->run(test).ok());
  test.options.config = small_config();
  test.options.config.set("scene", std::string("teapot"));
  CHECK_FALSE(harness->run(test).ok());
}
