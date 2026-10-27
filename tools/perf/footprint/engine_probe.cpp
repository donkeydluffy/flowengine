// Footprint probe (tools/perf/measure_footprint.py, NFR-LIGHT-004/005): an executable that
// links fe_core, creates an Engine with the default options and holds it idle, with no
// graph instantiated and no run started. Its stripped size minus baseline_probe's is the
// core increment; its resident set size while holding is the idle RSS of the core.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <thread>

#include "flowengine/flowengine.h"

int main(int argc, char** argv) {
  const int hold_seconds = argc > 1 ? std::atoi(argv[1]) : 0;
  auto engine = fe::Engine::create();
  if (!engine.ok()) {
    std::fprintf(stderr, "Engine::create failed\n");
    return 1;
  }
  std::printf("ready\n");
  std::fflush(stdout);
  std::this_thread::sleep_for(std::chrono::seconds(hold_seconds));
  return 0;
}
