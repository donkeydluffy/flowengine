// Footprint reference program (tools/perf/measure_footprint.py, NFR-LIGHT-004/005): the same
// C++ runtime features as engine_probe.cpp (strings, smart pointers, a thread) and nothing
// of FlowEngine. Its stripped size is what the engine probe's increment is measured
// against; its idle RSS is the process floor.
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <thread>

int main(int argc, char** argv) {
  const int hold_seconds = argc > 1 ? std::atoi(argv[1]) : 0;
  auto text = std::make_unique<std::string>("baseline");
  std::thread worker([&] { text->append("!"); });
  worker.join();
  std::printf("ready %s\n", text->c_str());
  std::fflush(stdout);
  std::this_thread::sleep_for(std::chrono::seconds(hold_seconds));
  return 0;
}
