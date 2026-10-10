// flowengine-plugin-host: runs one plugin out of process for the engine that started it
// (src/process_plugin/host.h).
#include "process_plugin/host.h"

int main(int argc, char** argv) {
  return fe::process_plugin::run_plugin_host(argc, argv);
}
