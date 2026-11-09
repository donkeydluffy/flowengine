// scan.laser_extract's algorithm (extract_stripes) against the simulator's ground truth.
#include <cstddef>
#include <cstdint>
#include <vector>

#include "doctest/doctest.h"
#include "flowengine_scanner/image.h"
#include "flowengine_scanner/parallel.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/simulator.h"
#include "flowengine_scanner/stripes.h"
#include "scanner_eval.h"

namespace {

using fe::scanner::Simulator;
using fe::scanner::SimulatorConfig;
using fe::scanner::Stripes2D;

constexpr std::uint64_t kFrames[] = {0, 250, 500, 750, 1000, 1250, 1500, 1750};

SimulatorConfig config_1600(double noise) {
  SimulatorConfig config;
  config.width = 1600;
  config.height = 1200;
  config.seed = 5;
  config.noise_sigma = noise;
  return config;
}

scan_eval::StripeMetrics measure(double noise) {
  const fe::Result<Simulator> sim = Simulator::create(config_1600(noise));
  REQUIRE(sim.ok());
  scan_eval::StripeMetrics metrics;
  for (const std::uint64_t frame : kFrames) {
    const scan_eval::EvalFrame f = scan_eval::render_eval_frame(*sim, frame);
    for (const std::uint32_t camera : {fe::scanner::kLeftCamera, fe::scanner::kRightCamera}) {
      Stripes2D stripes;
      stripes.camera = camera;
      const fe::scanner::GrayImage& image =
          camera == fe::scanner::kLeftCamera ? f.full.left : f.full.right;
      const fe::scanner::StripeExtractorOptions o;
      REQUIRE(fe::scanner::extract_stripes(image.view(), o, stripes).ok());
      scan_eval::add_stripe_metrics(stripes, f.full.truth, f, sim->config().stripe_peak, 0.3,
                                    metrics);
    }
  }
  return metrics;
}

}  // namespace

TEST_CASE("laser_extract: stripe centres vs truth, noise off" * doctest::test_suite("accuracy")) {
  const scan_eval::StripeMetrics m = measure(0.0);
  scan_eval::print_stripe_metrics("1600x1200 noise 0", m);
  CHECK(m.recall_evaluated() >= 0.95);
  CHECK(m.errors.median() < 0.1);
}

TEST_CASE("laser_extract: stripe centres vs truth, noise 2 DN" * doctest::test_suite("accuracy")) {
  const scan_eval::StripeMetrics m = measure(2.0);
  scan_eval::print_stripe_metrics("1600x1200 noise 2", m);
  CHECK(m.recall_evaluated() >= 0.95);
  CHECK(m.errors.median() < 0.1);
}
