// Helpers for process plugin tests: a loader with the test plugin running in a plugin host
// process (paths compiled in as FE_TEST_PLUGIN_PATH and FE_PLUGIN_HOST_PATH).
#pragma once

#include <cstdint>
#include <memory>
#include <string>

#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/node_registry.h"
#include "flowengine/process_plugin.h"

#include "doctest/doctest.h"

namespace fe_test {

// Options for tests: quick heartbeats, the host built with the tests.
inline fe::ProcessPluginOptions process_options(fe::CopyStats* stats = nullptr) {
  fe::ProcessPluginOptions options;
  options.host_executable = FE_PLUGIN_HOST_PATH;
  options.heartbeat_interval_ns = 50'000'000;
  options.heartbeat_timeout_ns = 10'000'000'000;
  options.restart_backoff_ns = 1'000'000;
  options.copy_stats = stats;
  return options;
}

// A registry with the test plugin loaded out of process. Members are destroyed in reverse
// order: the loader before the registry, and any engine given before both.
struct ProcessPlugins {
  fe::NodeRegistry registry;
  fe::ProcessPluginLoader loader;
  fe::ProcessPluginInfo info;

  explicit ProcessPlugins(fe::ProcessPluginOptions options = process_options(),
                          const fe::Engine* engine = nullptr,
                          const std::string& library = FE_TEST_PLUGIN_PATH)
      : loader(registry, engine) {
    auto loaded = loader.load(library, std::move(options));
    INFO(loaded.status().to_string());
    REQUIRE(loaded.ok());
    info = std::move(loaded).value();
  }
};

}  // namespace fe_test
