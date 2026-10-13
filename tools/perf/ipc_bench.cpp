// flowengine-ipc-bench: large frames from one engine source to several process plugin nodes,
// over the B8 copy path and the C13 shared memory path (PRD §24.3 "大帧一对多"; see
// docs/shm-ipc-admission.md).
//
// Per configuration (payload size P, consumers N, mode) and round: an unpaced source emits F
// frames of P bytes from a pool of B blocks -> N example.checksum nodes, all served by one
// flowengine-plugin-host (each reads every payload byte and forwards a packet sharing the
// payload) -> one sink in the engine (reads a stamp). Mode "copy" fills HostHeap buffers,
// which cross the process boundary by copy both ways (the B8 baseline); mode "shm" fills
// SharedMemory buffers, which travel as references both ways (FE_WITH_SHM_IPC builds only).
// Measured: the wall time from the first frame emitted to the last packet the sink took, as
// source frames per second and delivered GiB/s (N x F x P / time); payload copies
// (CopyReason::Ipc) per source frame; source-to-sink latency P50/P99. The median round of each
// configuration is reported.
//
// Exit codes: 0 every run completed, 1 a run failed, 2 usage or setup error.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <iomanip>
#include <iostream>
#include <memory>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/metrics.h"
#include "flowengine/node_registry.h"
#include "flowengine/process_plugin.h"
#include "flowengine/status.h"

#include "args.h"
#include "nodes.h"
#include "platform/build_info.h"
#include "report.h"
#ifdef FE_WITH_SHM_IPC
#include "process_plugin/shm_link.h"
#endif

namespace {

using fe::perf::Args;

constexpr int kPass = 0;
constexpr int kFail = 1;
constexpr int kUsage = 2;
constexpr double kNsPerSecond = 1e9;
constexpr double kNsPerMs = 1e6;
constexpr double kGiB = 1024.0 * 1024.0 * 1024.0;

constexpr std::string_view kUsageText = R"(usage: flowengine-ipc-bench [options]

Large frames from one engine source to N process plugin nodes (example.checksum), copied
(B8 baseline) and through shared memory (C13, FE_WITH_SHM_IPC builds); docs/shm-ipc-admission.md.

  --payload-kib <list>   frame sizes, comma separated (default 1024,4096,16384)
  --consumers <list>     plugin nodes per frame, comma separated (default 1,2,4)
  --frames <n>           frames per run (default 200)
  --pool-frames <n>      source pool blocks (default 8)
  --rounds <n>           runs per configuration; the median is reported (default 3)
  --modes <list>         copy, shm or both (default copy,shm; shm needs FE_WITH_SHM_IPC)
  --plugin <path>        the example plugin library (default: the one built with this tool)
  --plugin-host <path>   flowengine-plugin-host (default: the one built with this tool)
  --report <file>        report (JSON, or CSV without fe_text; default
                         flowengine-ipc-bench-report.json / .csv)
  --label <text>         hardware label written into the report

exit codes: 0 every run completed, 1 a run failed, 2 usage or setup error.
)";

struct Options {
  std::vector<std::size_t> payload_bytes;
  std::vector<std::uint32_t> consumers;
  std::uint64_t frames = 200;
  std::uint32_t pool_frames = 8;
  std::uint32_t rounds = 3;
  std::vector<std::string> modes;
  std::string plugin = FE_IPC_BENCH_PLUGIN;
  std::string plugin_host = FE_IPC_BENCH_PLUGIN_HOST;
  std::string report;
  std::string label = "unlabelled";
};

// One run's figures.
struct Sample {
  double seconds = 0.0;
  std::uint64_t delivered = 0;
  std::uint64_t copies = 0;
  std::uint64_t copied_bytes = 0;
  std::uint64_t shared = 0;
  double p50_ms = 0.0;
  double p99_ms = 0.0;
};

std::vector<std::string> split(const std::string& list) {
  std::vector<std::string> items;
  std::stringstream in(list);
  for (std::string item; std::getline(in, item, ',');) {
    if (!item.empty()) {
      items.push_back(item);
    }
  }
  return items;
}

fe::Status not_a_number(std::string message, const std::string& item) {
  message += ": '";
  message += item;
  message += "' is not a positive number";
  return fe::invalid_argument_error(std::move(message));
}

// The positive numbers of comma separated `list`, the value of option `option`.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the option, then its value.
fe::Result<std::vector<std::uint64_t>> numbers(const std::string& option, const std::string& list) {
  std::vector<std::uint64_t> out;
  for (const std::string& item : split(list)) {
    std::uint64_t value = 0;
    for (const char c : item) {
      if (c < '0' || c > '9' || value > (UINT64_MAX - 9) / 10) {
        return not_a_number(option, item);
      }
      value = (value * 10) + static_cast<std::uint64_t>(c - '0');
    }
    if (value == 0) {
      return not_a_number(option, item);
    }
    out.push_back(value);
  }
  if (out.empty()) {
    return fe::invalid_argument_error(option + " needs at least one value");
  }
  return out;
}

fe::Result<Options> parse(int argc, char** argv) {
  FE_ASSIGN_OR_RETURN(
      const Args args,
      Args::parse(argc, argv,
                  {"--payload-kib", "--consumers", "--frames", "--pool-frames", "--rounds",
                   "--modes", "--plugin", "--plugin-host", "--report", "--label"},
                  {}));
  Options o;
  FE_ASSIGN_OR_RETURN(const std::vector<std::uint64_t> sizes,
                      numbers("--payload-kib", args.text("--payload-kib", "1024,4096,16384")));
  for (const std::uint64_t kib : sizes) {
    o.payload_bytes.push_back(static_cast<std::size_t>(kib) << 10U);
  }
  FE_ASSIGN_OR_RETURN(const std::vector<std::uint64_t> consumers,
                      numbers("--consumers", args.text("--consumers", "1,2,4")));
  for (const std::uint64_t n : consumers) {
    o.consumers.push_back(static_cast<std::uint32_t>(std::min<std::uint64_t>(n, 64)));
  }
  FE_ASSIGN_OR_RETURN(o.frames, args.count("--frames", 200, 1, 1'000'000));
  FE_ASSIGN_OR_RETURN(const std::uint64_t pool, args.count("--pool-frames", 8, 1, 1024));
  o.pool_frames = static_cast<std::uint32_t>(pool);
  FE_ASSIGN_OR_RETURN(const std::uint64_t rounds, args.count("--rounds", 3, 1, 100));
  o.rounds = static_cast<std::uint32_t>(rounds);
  o.modes = split(args.text("--modes", "copy,shm"));
  for (const std::string& mode : o.modes) {
    if (mode != "copy" && mode != "shm") {
      return fe::invalid_argument_error("--modes: '" + mode + "' is neither copy nor shm");
    }
  }
  o.plugin = args.text("--plugin", o.plugin);
  o.plugin_host = args.text("--plugin-host", o.plugin_host);
  o.report = args.text("--report", fe::perf::Report::json() ? "flowengine-ipc-bench-report.json"
                                                            : "flowengine-ipc-bench-report.csv");
  o.label = args.text("--label", o.label);
  return o;
}

#ifdef FE_WITH_SHM_IPC
constexpr bool kSharedMemoryBuilt = true;

std::uint64_t shared_sent() {
  return fe::process_plugin::shared_payload_counters().shared_sent;
}
#else
constexpr bool kSharedMemoryBuilt = false;

std::uint64_t shared_sent() {
  return 0;
}
#endif

class IpcBench {
 public:
  explicit IpcBench(Options options) : o_(std::move(options)) {}

  int run() {
    report_.set("schemaVersion", std::int64_t{1});
    report_.set("kind", std::string("flowengine.ipc-bench-report"));
    report_.set("host.label", o_.label);
    report_.set("host.os", std::string(fe::platform::os_name()));
    report_.set("host.arch", std::string(fe::platform::arch_name()));
    report_.set("host.compiler", fe::platform::compiler_name());
    report_.set("host.logicalCpus",
                static_cast<std::uint64_t>(std::thread::hardware_concurrency()));
    report_.set("config.frames", o_.frames);
    report_.set("config.poolFrames", static_cast<std::uint64_t>(o_.pool_frames));
    report_.set("config.rounds", static_cast<std::uint64_t>(o_.rounds));
    std::cout << "flowengine-ipc-bench on '" << o_.label << "' (" << fe::platform::os_name() << " "
              << fe::platform::arch_name() << ", " << std::thread::hardware_concurrency()
              << " logical CPUs), " << o_.frames << " frames per run, median of " << o_.rounds
              << "\n";
    const fe::Status loaded = load();
    if (!loaded.ok()) {
      std::cerr << "flowengine-ipc-bench: " << loaded.to_string() << "\n";
      return kUsage;
    }
    std::cout << std::left << std::setw(6) << "mode" << std::right << std::setw(10) << "MiB"
              << std::setw(11) << "consumers" << std::setw(12) << "frames/s" << std::setw(14)
              << "deliv. GiB/s" << std::setw(14) << "copies/frame" << std::setw(11) << "p50 ms"
              << std::setw(11) << "p99 ms"
              << "\n";
    if constexpr (!kSharedMemoryBuilt) {
      std::cout << "shm: not built (FE_WITH_SHM_IPC=OFF); only the copy baseline runs\n";
      o_.modes.erase(std::remove(o_.modes.begin(), o_.modes.end(), "shm"), o_.modes.end());
    }
    bool failed = false;
    for (const std::size_t bytes : o_.payload_bytes) {
      for (const std::uint32_t consumers : o_.consumers) {
        for (const std::string& mode : o_.modes) {
          failed = !configuration(mode, bytes, consumers) || failed;
        }
      }
    }
    report_.set("verdict", std::string(failed ? "fail" : "pass"));
    const fe::Status written = report_.write(o_.report);
    if (!written.ok()) {
      std::cerr << "flowengine-ipc-bench: " << written.to_string() << "\n";
      return kUsage;
    }
    std::cout << "report " << o_.report << "\n";
    return failed ? kFail : kPass;
  }

 private:
  fe::Status load() {
    fe::ProcessPluginOptions options;
    options.host_executable = o_.plugin_host;
    options.copy_stats = &copies_;
    options.host_domain.workers =
        std::max<std::uint32_t>(4, *std::max_element(o_.consumers.begin(), o_.consumers.end()));
    // Room for every consumer's frame in the host at once.
    options.max_inflight_bytes =
        std::max<std::size_t>(options.max_inflight_bytes,
                              *std::max_element(o_.payload_bytes.begin(), o_.payload_bytes.end()));
    options.max_message_bytes = options.max_inflight_bytes + (std::size_t{1} << 20U);
    FE_ASSIGN_OR_RETURN(const fe::ProcessPluginInfo info, loader_.load(o_.plugin, options));
    const bool shared = std::find(info.capabilities.begin(), info.capabilities.end(),
                                  "shared-memory") != info.capabilities.end();
    report_.set("plugin.sharedMemory", shared);
    std::cout << "plugin " << info.plugin.name << " (host pid " << info.pid << "), shared memory "
              << (shared ? "negotiated" : "not available") << "\n";
    return {};
  }

  // Runs one configuration `o_.rounds` times and reports the median; false when a run failed.
  bool configuration(const std::string& mode, std::size_t bytes, std::uint32_t consumers) {
    std::vector<Sample> samples;
    for (std::uint32_t round = 0; round < o_.rounds; ++round) {
      fe::Result<Sample> sample = once(mode, bytes, consumers);
      if (!sample.ok()) {
        std::cout << std::left << std::setw(6) << mode << std::right << std::setw(10)
                  << bytes / (1U << 20U) << std::setw(11) << consumers << "  "
                  << sample.status().to_string() << "\n";
        report_.append("failures", mode + " " + std::to_string(bytes) + " x " +
                                       std::to_string(consumers) + ": " +
                                       sample.status().to_string());
        return false;
      }
      samples.push_back(*sample);
    }
    std::sort(samples.begin(), samples.end(),
              [](const Sample& a, const Sample& b) { return a.seconds < b.seconds; });
    print(mode, bytes, consumers, samples[samples.size() / 2]);
    return true;
  }

  void print(const std::string& mode, std::size_t bytes, std::uint32_t consumers, const Sample& s) {
    const double frames_per_s = static_cast<double>(o_.frames) / s.seconds;
    const double delivered = static_cast<double>(s.delivered) / kGiB / s.seconds;
    const double copies = static_cast<double>(s.copies) / static_cast<double>(o_.frames);
    std::cout << std::left << std::setw(6) << mode << std::right << std::setw(10)
              << static_cast<double>(bytes) / (1U << 20U) << std::setw(11) << consumers
              << std::fixed << std::setprecision(1) << std::setw(12) << frames_per_s
              << std::setprecision(2) << std::setw(14) << delivered << std::setw(14) << copies
              << std::setw(11) << s.p50_ms << std::setw(11) << s.p99_ms << "\n"
              << std::defaultfloat;
    const std::string base =
        "runs." + mode + "." + std::to_string(bytes >> 10U) + "KiB.x" + std::to_string(consumers);
    report_.set(base + ".seconds", s.seconds);
    report_.set(base + ".framesPerSecond", frames_per_s);
    report_.set(base + ".deliveredGiBPerSecond", delivered);
    report_.set(base + ".ipcCopies", s.copies);
    report_.set(base + ".ipcBytesCopied", s.copied_bytes);
    report_.set(base + ".sharedPayloads", s.shared);
    report_.set(base + ".latencyP50Ms", s.p50_ms);
    report_.set(base + ".latencyP99Ms", s.p99_ms);
  }

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): frame size, then consumers.
  fe::Result<Sample> once(const std::string& mode, std::size_t bytes, std::uint32_t consumers) {
    const std::string tag = std::to_string(next_++);
    auto sources = std::make_shared<fe::perf::SourceStats>();
    auto sink = std::make_shared<fe::perf::SinkStats>();
    fe::perf::SourceOptions source;
    source.rate_hz = 0.0;
    source.frames = o_.frames;
    source.payload_bytes = bytes;
    source.pool_blocks = o_.pool_frames;
    source.touch = fe::perf::Touch::Pages;
    source.memory_domain =
        mode == "shm" ? fe::MemoryDomain::SharedMemory : fe::MemoryDomain::HostHeap;
    FE_RETURN_IF_ERROR(
        fe::perf::register_source(registry_, "bench.source." + tag, source, sources));
    FE_RETURN_IF_ERROR(
        fe::perf::register_sink(registry_, "bench.sink." + tag, fe::perf::Touch::Stamp, sink));
    fe::GraphBuilder builder("ipc", registry_);
    builder.add_node("source", "bench.source." + tag).add_node("sink", "bench.sink." + tag);
    for (std::uint32_t i = 0; i < consumers; ++i) {
      const std::string id = "checksum" + std::to_string(i);
      builder.add_node(id, "example.checksum")
          .connect({"source", "out"}, {id, "in"})
          .connect({id, "out"}, {"sink", "in"});
    }
    FE_ASSIGN_OR_RETURN(const fe::GraphRevision graph, builder.build());
    FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::Engine> engine, fe::Engine::create({}));
    FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::GraphInstance> instance, engine->instantiate(graph));
    copies_.reset();
    const std::uint64_t shared_before = shared_sent();
    fe::RunOptions run;
    run.mode = fe::RunMode::ContinuousStream;
    FE_RETURN_IF_ERROR(instance->start(std::move(run)));
    FE_ASSIGN_OR_RETURN(const fe::RunResult result, instance->wait(600 * 1'000'000'000LL));
    FE_RETURN_IF_ERROR(result.status);
    const std::uint64_t expected = o_.frames * consumers;
    if (sink->packets.load() != expected) {
      return fe::Status(fe::StatusCode::Internal, "the sink took " +
                                                      std::to_string(sink->packets.load()) +
                                                      " packets of " + std::to_string(expected));
    }
    Sample s;
    s.seconds = static_cast<double>(sink->last_receive_ns.load() - sources->first_emit_ns.load()) /
                kNsPerSecond;
    s.delivered = expected * bytes;
    const fe::CopyStatsSnapshot copied = copies_.snapshot();
    s.copies = copied.ipc_copies;
    s.copied_bytes = copied.bytes_copied;
    s.shared = shared_sent() - shared_before;
    const fe::LatencySummary latency = sink->latency.summary();
    s.p50_ms = static_cast<double>(latency.p50_ns) / kNsPerMs;
    s.p99_ms = static_cast<double>(latency.p99_ns) / kNsPerMs;
    return s;
  }

  Options o_;
  fe::perf::Report report_;
  fe::CopyStats copies_;
  fe::NodeRegistry registry_;
  fe::ProcessPluginLoader loader_{registry_};
  std::uint64_t next_ = 0;
};

}  // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): an allocation failure may terminate the tool.
int main(int argc, char** argv) {
  fe::Result<Options> options = parse(argc, argv);
  if (!options.ok()) {
    std::cerr << "flowengine-ipc-bench: " << options.status().to_string() << "\n\n" << kUsageText;
    return kUsage;
  }
  IpcBench bench(std::move(options).value());
  return bench.run();
}
