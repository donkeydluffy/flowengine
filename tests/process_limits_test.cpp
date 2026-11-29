// Resource limits of plugin hosts (D12, FR-SEC-009): open files, file size, processes, CPU
// bandwidth and the call timeout, each triggered where the platform enforces it and reported
// unsupported where it does not.
#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/packet.h"
#include "flowengine/process_plugin.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "process_support.h"
#include "test_support.h"

namespace {

constexpr std::int64_t kMs = 1'000'000;

bool any_line(const std::vector<std::string>& lines, std::string_view text) {
  return std::any_of(lines.begin(), lines.end(), [text](const std::string& line) {
    return line.find(text) != std::string::npos;
  });
}

std::string joined(const std::vector<std::string>& lines) {
  std::string out;
  for (const std::string& line : lines) {
    out += line + "\n";
  }
  return out;
}

// The graph in -> fe.test.slow (with `config`) -> out, run once on packets `sequences`.
fe::Result<fe::SingleShotResult> run_slow(fe::Engine& engine, fe::NodeRegistry& registry,
                                          const fe::ParamSet& config,
                                          const std::vector<std::uint64_t>& sequences) {
  fe::GraphBuilder builder("limits", registry);
  fe::NodeOptions slow;
  slow.config = config;
  builder.add_node("slow", "fe.test.slow", slow)
      .add_input("in", {"slow", "in"})
      .add_output("out", {"slow", "out"});
  auto instance = engine.instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  fe::SingleShotRequest request;
  for (const std::uint64_t sequence : sequences) {
    fe::Packet packet;
    packet.header().sequence = sequence;
    request.inputs["in"].push_back(std::move(packet));
  }
  return (*instance)->run_single_shot(std::move(request));
}

std::string temp_file(const std::string& name) {
  return (std::filesystem::temp_directory_path() /
          ("fe-limits-" +
           std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()) + "-" +
           name))
      .string();
}

#ifdef __linux__
// The cgroup directory of process `pid` (cgroup v2), empty when unknown.
std::string cgroup_of(std::int64_t pid) {
  std::ifstream in("/proc/" + std::to_string(pid) + "/cgroup");
  std::string line;
  while (std::getline(in, line)) {
    if (line.rfind("0::", 0) == 0) {
      return "/sys/fs/cgroup" + line.substr(3);
    }
  }
  return {};
}

std::string read_line(const std::string& path) {
  std::ifstream in(path);
  std::string line;
  std::getline(in, line);
  return line;
}
#endif

}  // namespace

TEST_CASE("An open files limit fails the plugin's opens past it") {
  fe::ProcessPluginOptions options = fe_test::process_options();
  options.max_open_files = 128;
  fe_test::ProcessPlugins plugins(options);
  const fe::ProcessPluginInfo& info = plugins.info;
  auto engine = fe_test::make_engine();
  fe::ParamSet few;
  few.set("open_files", std::int64_t{8});
  fe::ParamSet many;
  many.set("open_files", std::int64_t{512});
#ifdef _WIN32
  CHECK(any_line(info.limits_unsupported, "open files limit: Windows"));
  // Twice the limit, under the C runtime's own cap of 512 streams (stdin, stdout and stderr
  // included) that 512 more fopen() calls would reach.
  many.set("open_files", std::int64_t{256});
  const auto past = run_slow(*engine, plugins.registry, many, {1});
  INFO(past.status().to_string());
  CHECK(past.ok());
#else
  INFO(joined(info.limits_applied) << joined(info.limits_unsupported));
  CHECK(any_line(info.limits_applied, "open files 128 (RLIMIT_NOFILE)"));
  const auto within = run_slow(*engine, plugins.registry, few, {1});
  INFO(within.status().to_string());
  CHECK(within.ok());
  const auto refused = run_slow(*engine, plugins.registry, many, {1});
  INFO(refused.status().to_string());
  CHECK(refused.status().code() == fe::StatusCode::ResourceExhausted);
  CHECK(refused.status().message().find("of 512 files") != std::string::npos);
  // A refused open is the plugin's error, not a host failure.
  CHECK(plugins.loader.info("fe.test")->restarts == 0);
#endif
}

TEST_CASE("A file size limit ends the host with SIGXFSZ, then the failure policy applies") {
  const std::string path = temp_file("fsize");
  constexpr std::int64_t kLimit = std::int64_t{1} << 20U;
  fe::ParamSet large;
  large.set("write_bytes", 4 * kLimit);
  large.set("path", path);
  fe::ParamSet small = large;
  small.set("write_bytes", kLimit / 2);
  auto engine = fe_test::make_engine();
  const auto setup = [](fe::PluginFailurePolicy policy) {
    fe::ProcessPluginOptions options = fe_test::process_options();
    options.max_file_bytes = static_cast<std::uint64_t>(kLimit);
    options.on_failure = policy;
    // Where a sandbox build lets the untrusted plugin write (D13).
    options.sandbox.scratch_dir = std::filesystem::temp_directory_path().string();
    return options;
  };

  SUBCASE("FailRun: the run fails with the signal; a write within the limit works") {
    fe_test::ProcessPlugins plugins(setup(fe::PluginFailurePolicy::FailRun));
#ifdef _WIN32
    CHECK(any_line(plugins.info.limits_unsupported, "file size limit: Windows"));
    CHECK(run_slow(*engine, plugins.registry, large, {1}).ok());
#else
    INFO(joined(plugins.info.limits_applied));
    CHECK(any_line(plugins.info.limits_applied, "file size 1048576 bytes (RLIMIT_FSIZE)"));
    const auto within = run_slow(*engine, plugins.registry, small, {1});
    INFO(within.status().to_string());
    CHECK(within.ok());
    const auto failed = run_slow(*engine, plugins.registry, large, {1});
    INFO(failed.status().to_string());
    CHECK(failed.status().code() == fe::StatusCode::Unavailable);
    CHECK(failed.status().message().find("SIGXFSZ") != std::string::npos);
    CHECK(std::filesystem::file_size(path) <= static_cast<std::uintmax_t>(kLimit));
    // The next run gets a new host.
    const auto again = run_slow(*engine, plugins.registry, small, {2});
    INFO(again.status().to_string());
    CHECK(again.ok());
    const auto info = plugins.loader.info("fe.test");
    REQUIRE(info.ok());
    CHECK(info->restarts == 1);
    CHECK(info->last_failure.find("SIGXFSZ") != std::string::npos);
#endif
  }
#ifndef _WIN32
  SUBCASE("FailRun: the signal ends the host before the plugin can report the failed write") {
    // The signal goes to the process: macOS hands it to the first thread that does not block
    // it. Unless the host leaves it to the thread running the call, that is another thread and
    // the plugin's "File too large" reply wins the race (almost always).
    fe::ParamSet raised;
    raised.set("raise_xfsz", std::int64_t{1});
    for (std::uint64_t attempt = 1; attempt <= 20; ++attempt) {
      fe_test::ProcessPlugins plugins(setup(fe::PluginFailurePolicy::FailRun));
      const auto failed = run_slow(*engine, plugins.registry, raised, {attempt});
      INFO("attempt " << attempt << ": " << failed.status().to_string());
      REQUIRE(failed.status().code() == fe::StatusCode::Unavailable);
      REQUIRE(failed.status().message().find("SIGXFSZ") != std::string::npos);
    }
  }
  SUBCASE("Restart: the activation is dropped and the run goes on on a new host") {
    fe_test::ProcessPlugins plugins(setup(fe::PluginFailurePolicy::Restart));
    const auto result = run_slow(*engine, plugins.registry, large, {1});
    INFO(result.status().to_string());
    REQUIRE(result.ok());
    CHECK(result->outputs.at("out").empty());
    CHECK(plugins.loader.info("fe.test")->restarts == 1);
  }
#endif
  std::error_code ec;
  std::filesystem::remove(path, ec);
}

TEST_CASE("A call timeout cancels a call that runs too long and fails it") {
  fe::ProcessPluginOptions options = fe_test::process_options();
  options.call_timeout_ns = 200 * kMs;
  fe_test::ProcessPlugins plugins(options);
  CHECK(
      any_line(plugins.info.limits_applied, "call time: 200 ms per call (enforced by the engine)"));
  auto engine = fe_test::make_engine();
  fe::ParamSet quick;
  quick.set("delay_ms", std::int64_t{1});
  CHECK(run_slow(*engine, plugins.registry, quick, {1}).ok());
  fe::ParamSet stuck;
  stuck.set("delay_ms", std::int64_t{30'000});
  const auto failed = run_slow(*engine, plugins.registry, stuck, {2});
  INFO(failed.status().to_string());
  CHECK(failed.status().code() == fe::StatusCode::DeadlineExceeded);
  CHECK(failed.status().message().find("200 ms call timeout") != std::string::npos);
  // The plugin returned once cancelled: its host goes on.
  CHECK(plugins.loader.info("fe.test")->restarts == 0);
  CHECK(run_slow(*engine, plugins.registry, quick, {3}).ok());
}

TEST_CASE("Processes and CPU bandwidth: a cgroup where delegated, reported otherwise") {
  fe::ProcessPluginOptions options = fe_test::process_options();
  options.max_processes = 64;
  options.max_cpu_millicores = 500;
  // Sanitizers reserve far more address space than RLIMIT_AS would allow.
  const bool memory = !fe_test::kSanitized;
  if (memory) {
    options.max_memory_bytes = std::uint64_t{1} << 30U;
  }
  // FE_TEST_EXPECT_CGROUP=1: the test runs in a delegated cgroup subtree (D12 verification).
  const char* expect = std::getenv("FE_TEST_EXPECT_CGROUP");  // NOLINT(concurrency-mt-unsafe)
  const bool expected = expect != nullptr && std::string(expect) == "1";
#ifdef __linux__
  std::string group;
#endif
  {
    fe_test::ProcessPlugins plugins(options);
    const fe::ProcessPluginInfo& info = plugins.info;
    INFO(joined(info.limits_applied) << joined(info.limits_unsupported));
    const bool delegated = any_line(info.limits_applied, "(cgroup pids.max");
    CHECK(delegated == expected);
#ifdef _WIN32
    CHECK(any_line(info.limits_applied, "processes 64 (Job Object"));
    CHECK(any_line(info.limits_unsupported, "cpu bandwidth limit"));
#elif defined(__linux__)
    if (delegated) {
      CHECK(any_line(info.limits_applied, "cpu bandwidth 500 millicores (cgroup cpu.max 50000"));
      group = cgroup_of(info.pid);
      REQUIRE(group.find("/flowengine-") != std::string::npos);
      CHECK(read_line(group + "/pids.max") == "64");
      CHECK(read_line(group + "/cpu.max") == "50000 100000");
      if (memory) {
        CHECK(any_line(info.limits_applied, "memory 1073741824 bytes (cgroup memory.max)"));
        CHECK(read_line(group + "/memory.max") == "1073741824");
      }
      auto engine = fe_test::make_engine();
      CHECK(run_slow(*engine, plugins.registry, {}, {1}).ok());
    } else {
      CHECK(any_line(info.limits_unsupported,
                     "processes limit: needs a delegated cgroup v2 subtree"));
      CHECK(any_line(info.limits_unsupported,
                     "cpu bandwidth limit: needs a delegated cgroup v2 subtree"));
    }
#else
    CHECK(any_line(info.limits_unsupported, "processes limit:"));
    CHECK(any_line(info.limits_unsupported, "cpu bandwidth limit:"));
#endif
  }
#ifdef __linux__
  if (!group.empty()) {
    // Removed with its host.
    CHECK_FALSE(std::filesystem::exists(group));
    // Too few for the host's own threads: the host cannot start.
    options.max_processes = 1;
    fe::NodeRegistry registry;
    fe::ProcessPluginLoader loader(registry);
    const auto loaded = loader.load(FE_TEST_PLUGIN_PATH, options);
    INFO(loaded.status().to_string());
    CHECK_FALSE(loaded.ok());
  }
#endif
}
