// Replay control under concurrency (TSan target): pause / resume / step / seek / inject from
// several threads racing stop(), cancel() and destruction.
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <random>
#include <string>
#include <thread>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/recording/replay.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "recording_support.h"
#include "replay_support.h"
#include "run_support.h"
#include "test_support.h"

namespace {

namespace rec = fe::recording;

bool expected_control_status(const fe::Status& status) {
  switch (status.code()) {
    case fe::StatusCode::Ok:
    case fe::StatusCode::FailedPrecondition:  // not paused, playing, or already ended
    case fe::StatusCode::OutOfRange:          // ended before the step
    case fe::StatusCode::Cancelled:
    case fe::StatusCode::DeadlineExceeded:
      return true;
    default:
      return false;
  }
}

}  // namespace

TEST_CASE("pause, step, seek and inject racing stop, cancel and destruction") {
  fe_test::ScratchDir dir;
  fe_test::FakeClock clock;
  fe::NodeRegistry registry;
  fe_test::register_line_types(registry);
  fe_test::LineOptions line;
  line.count = 20;
  line.frame = 2;
  line.clock = &clock;
  const fe::GraphRevision graph = fe_test::line_graph(registry, line);
  fe_test::record_line(graph, dir.path() + "/rec", clock);
  const auto reader = fe_test::open_recording(dir.path() + "/rec");
  const std::uint32_t channel = fe_test::producer_channel(reader->info(), "gen");
  REQUIRE(channel != 0);
  const std::uint64_t first = reader->info().first_sequence;
  const std::uint64_t last = reader->info().last_sequence;
  const auto engine = fe_test::make_engine();

  const int iterations = fe_test::kSanitized ? 12 : 40;
  std::mt19937 random(7);
  for (int iteration = 0; iteration < iterations; ++iteration) {
    rec::ReplayOptions options;
    const int mode = iteration % 3;
    options.time_mode =
        mode == 0 ? rec::ReplayTimeMode::DeterministicStep : rec::ReplayTimeMode::VirtualClock;
    options.speed = mode == 2 ? 20.0 : 0.0;
    options.loops = 0;
    options.start_paused = iteration % 2 == 0;
    auto replay = fe_test::make_replay(*reader, *engine, graph, options);
    REQUIRE(replay->start().ok());

    std::atomic<bool> done{false};
    std::atomic<int> unexpected{0};
    std::vector<std::thread> controllers;
    for (int t = 0; t < 3; ++t) {
      controllers.emplace_back([&, seed = static_cast<unsigned>(iteration * 10 + t)] {
        std::mt19937 local(seed);
        constexpr std::int64_t kTimeout = 20'000'000;
        while (!done.load()) {
          fe::Status status;
          switch (local() % 7) {
            case 0:
              status = replay->pause();
              break;
            case 1:
              status = replay->resume();
              break;
            case 2:
              status = replay->step(kTimeout);
              break;
            case 3:
              status = replay->step_frame(kTimeout);
              break;
            case 4:
              status = replay->seek_sequence(first + (local() % (last - first + 1)));
              break;
            case 5:
              status = replay->inject(channel, fe_test::seq_packet(local() % 100), kTimeout);
              break;
            default:
              (void)replay->progress();
              break;
          }
          if (!expected_control_status(status)) {
            unexpected.fetch_add(1);
            MESSAGE(status.to_string());
          }
        }
      });
    }
    std::this_thread::sleep_for(std::chrono::microseconds(500 + (random() % 5000)));
    const int ending = static_cast<int>(random() % 3);
    if (ending == 0) {
      REQUIRE(replay->stop().ok());
    } else if (ending == 1) {
      replay->cancel();
    }
    if (ending != 2) {
      fe::Result<rec::ReplayResult> result = replay->wait();
      REQUIRE(result.ok());
      const fe::StatusCode code = result->status.code();
      INFO(result->status.to_string());
      INFO("ending " << ending);
      CHECK((code == fe::StatusCode::Ok || code == fe::StatusCode::Cancelled));
      CHECK(result->progress.state == rec::ReplayState::Finished);
    }
    done.store(true);
    for (std::thread& controller : controllers) {
      controller.join();
    }
    replay.reset();  // ending 2: the destructor cancels and waits
    CHECK(unexpected.load() == 0);
  }
}
