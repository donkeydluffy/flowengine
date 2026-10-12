// flowengine-remote-host: serves a plugin's node types to engines over TCP (remote nodes,
// src/remote/remote_host.h).
#include "remote/remote_host.h"

int main(int argc, char** argv) {
  return fe::remote::run_remote_host(argc, argv);
}
