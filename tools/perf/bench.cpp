// flowengine-bench: reference throughput and scheduling benchmark (NFR-PERF-001..005, PRD
// §24.2). See docs/benchmarking.md.
//
// Phases, each on its own engine:
//   throughput  N paced sources (camera-like, pooled payloads filled in place) -> zero-copy
//               forwarder -> fan-out to K read-only sinks; achieved input rate, frame drops,
//               payload copies (must be 0 in process, NFR-PERF-001), peak memory against a
//               static budget (NFR-PERF-002). --fps 0 runs as fast as possible.
//   latency     one paced source -> one no-op node on its own domain, nothing else running:
//               single-hop scheduling latency P50/P99 after a warm-up (NFR-PERF-003).
//   overhead    the throughput graph as fast as possible with every metric off, then with the
//               default metrics (latency histograms, event history), interleaved, best of
//               rounds; the same setups as tests/observability_overhead_test.cpp (NFR-PERF-004).
//   jitter      the latency probe while the throughput graph runs, with the probe's domain
//               Automatic and then Restrict to one CPU (the forwarding domain Restrict to the
//               others): P99 - P50 of both (NFR-PERF-005, §24.2). Not applicable where the
//               platform cannot bind (macOS, iOS): reported as such, never estimated.
// With --shadow (fe_recording) the throughput graph and the latency probe each run with a
// shadow run of an identical graph attached (flowengine/recording/shadow.h), to compare the
// production figures with and without one; its counters are reported under "*.shadow".
//
// Exit codes: 0 every gate passed (run completed, zero payload copies, peak memory within
// budget, and --min-throughput-fraction when given), 1 a gate failed, 2 usage or setup error.
// The latency, overhead and jitter numbers are reported, not gated.
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <iostream>
#include <memory>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/copy_stats.h"
#include "flowengine/cpu.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/metrics.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/version.h"

#ifdef FE_PERF_WITH_RECORDING
#include "flowengine/recording/shadow.h"
#endif

#include "args.h"
#include "nodes.h"
#include "platform/build_info.h"
#include "platform/process_stats.h"
#include "report.h"

namespace {

using fe::perf::Args;
using fe::perf::Report;

constexpr int kPass = 0;
constexpr int kFail = 1;
constexpr int kUsage = 2;
constexpr double kMiB = 1024.0 * 1024.0;
constexpr double kNsPerSecond = 1e9;
constexpr double kNsPerUs = 1e3;
// NFR-PERF-003's initial target and NFR-PERF-004's bound.
constexpr double kHopP99TargetUs = 200.0;
constexpr double kMetricsOverheadBound = 0.05;
// Frame rate of the jitter phase's load when the throughput phase is unpaced (--fps 0).
constexpr double kReferenceFps = 30.0;

constexpr std::string_view kUsageText = R"(usage: flowengine-bench [options]

Reference throughput graph (default 8 sources x 4 MiB x 30 FPS, read-only forwarding with
fan-out) plus scheduling latency, metrics overhead and placement jitter (docs/benchmarking.md).

workload:
  --channels <n>              sources (default 8)
  --payload-kib <n>           payload per frame (default 4096)
  --fps <hz>                  frames per second per source; 0 = as fast as possible (default 30)
  --duration <s>              throughput phase length (default 20)
  --frames <n>                frames per source with --fps 0 (default 240)
  --fanout <n>                read-only sinks per source (default 2)
  --pool-frames <n>           pooled payload blocks per source (default 8)
  --workers <n>               workers of the forwarding domain (default: hardware, max 8)
  --touch stamp|pages|full    how sources write and sinks read payloads (default pages)
  --warmup <s>                latency samples before this are ignored (default 1)
phases:
  --latency-duration <s>      single-hop latency phase, 0 = skip (default 5)
  --latency-rate <hz>         latency probe rate (default 1000)
  --overhead-frames <n>       frames per source per overhead round, 0 = skip (default 2000)
  --overhead-rounds <n>       interleaved rounds (default 3)
  --jitter-duration <s>       per placement mode, 0 = skip (default 10)
  --shadow                    attach a shadow run of an identical graph to the throughput
                              graph and the latency probe (needs fe_recording)
gates and output:
  --memory-overhead-mib <n>   allowance above the pools in the memory budget (default 128)
  --min-throughput-fraction <f>  fail below this fraction of the offered rate (default 0 = off)
  --report <file>             report (JSON, or CSV without fe_text; default
                              flowengine-bench-report.json / .csv)
  --label <text>              hardware label written into the report

exit codes: 0 pass, 1 a gate failed, 2 usage or setup error.
)";

struct Options {
  std::uint32_t channels = 8;
  std::size_t payload_bytes = std::size_t{4} << 20U;
  double fps = 30.0;
  double duration_s = 20.0;
  std::uint64_t frames = 240;
  std::uint32_t fanout = 2;
  std::uint32_t pool_frames = 8;
  std::uint32_t workers = 8;
  fe::perf::Touch touch = fe::perf::Touch::Pages;
  double warmup_s = 1.0;
  double latency_duration_s = 5.0;
  double latency_rate = 1000.0;
  std::uint64_t overhead_frames = 2000;
  std::uint32_t overhead_rounds = 3;
  double jitter_duration_s = 10.0;
  double memory_overhead_bytes = 128 * kMiB;
  double min_throughput_fraction = 0.0;
  bool shadow = false;
  std::string report;
  std::string label;
};

std::optional<Options> parse_options(int argc, char** argv, std::string& error) {
  const fe::Result<Args> parsed =
      Args::parse(argc, argv,
                  {"--channels", "--payload-kib", "--fps", "--duration", "--frames", "--fanout",
                   "--pool-frames", "--workers", "--touch", "--warmup", "--latency-duration",
                   "--latency-rate", "--overhead-frames", "--overhead-rounds", "--jitter-duration",
                   "--memory-overhead-mib", "--min-throughput-fraction", "--report", "--label"},
                  {"--help", "--shadow"});
  if (!parsed.ok()) {
    error = parsed.status().message();
    return std::nullopt;
  }
  const Args& args = *parsed;
  if (args.flag("--help")) {
    error = "help";
    return std::nullopt;
  }
  Options o;
  fe::Status status;
  const auto number = [&](std::string_view name, double fallback, double min, double max) {
    fe::Result<double> value = args.number(name, fallback, min, max);
    if (!value.ok() && status.ok()) {
      status = value.status();
    }
    return value.ok() ? *value : fallback;
  };
  const auto count = [&](std::string_view name, std::uint64_t fallback, std::uint64_t min,
                         std::uint64_t max) {
    fe::Result<std::uint64_t> value = args.count(name, fallback, min, max);
    if (!value.ok() && status.ok()) {
      status = value.status();
    }
    return value.ok() ? *value : fallback;
  };
  const std::uint64_t hardware = std::max(1U, std::thread::hardware_concurrency());
  o.channels = static_cast<std::uint32_t>(count("--channels", 8, 1, 256));
  o.payload_bytes = static_cast<std::size_t>(count("--payload-kib", 4096, 1, 1U << 20U)) << 10U;
  o.fps = number("--fps", 30.0, 0.0, 100000.0);
  o.duration_s = number("--duration", 20.0, 0.1, 30.0 * 24 * 3600);
  o.frames = count("--frames", 240, 1, std::uint64_t{1} << 40U);
  o.fanout = static_cast<std::uint32_t>(count("--fanout", 2, 1, 64));
  o.pool_frames = static_cast<std::uint32_t>(count("--pool-frames", 8, 2, 4096));
  o.workers =
      static_cast<std::uint32_t>(count("--workers", std::min<std::uint64_t>(hardware, 8), 1, 256));
  o.warmup_s = number("--warmup", 1.0, 0.0, 3600.0);
  o.latency_duration_s = number("--latency-duration", 5.0, 0.0, 24.0 * 3600);
  o.latency_rate = number("--latency-rate", 1000.0, 1.0, 100000.0);
  o.overhead_frames = count("--overhead-frames", 2000, 0, std::uint64_t{1} << 32U);
  o.overhead_rounds = static_cast<std::uint32_t>(count("--overhead-rounds", 3, 1, 100));
  o.jitter_duration_s = number("--jitter-duration", 10.0, 0.0, 24.0 * 3600);
  o.memory_overhead_bytes = number("--memory-overhead-mib", 128.0, 0.0, 1e6) * kMiB;
  o.min_throughput_fraction = number("--min-throughput-fraction", 0.0, 0.0, 1.0);
  o.report = args.text(
      "--report", Report::json() ? "flowengine-bench-report.json" : "flowengine-bench-report.csv");
  o.label = args.text("--label", "unlabelled");
  o.shadow = args.flag("--shadow");
#ifndef FE_PERF_WITH_RECORDING
  if (o.shadow && status.ok()) {
    status = fe::Status(fe::StatusCode::InvalidArgument,
                        "--shadow needs fe_recording (FE_WITH_RECORDING=ON)");
  }
#endif
  if (args.has("--touch")) {
    const fe::Result<fe::perf::Touch> touch = fe::perf::parse_touch(args.text("--touch"));
    if (!touch.ok() && status.ok()) {
      status = touch.status();
    }
    o.touch = touch.ok() ? *touch : o.touch;
  }
  if (!status.ok()) {
    error = status.message();
    return std::nullopt;
  }
  return o;
}

// Samples the process's resident size every few milliseconds on its own thread and keeps the
// highest value (the platform's own high-water mark is reported next to it where available).
class PeakSampler {
 public:
  PeakSampler() : thread_([this] { loop(); }) {}
  PeakSampler(const PeakSampler&) = delete;
  PeakSampler& operator=(const PeakSampler&) = delete;
  PeakSampler(PeakSampler&&) = delete;
  PeakSampler& operator=(PeakSampler&&) = delete;
  ~PeakSampler() { stop(); }

  void stop() {
    done_ = true;
    if (thread_.joinable()) {
      thread_.join();
    }
  }
  std::optional<std::uint64_t> peak() const {
    const std::uint64_t value = peak_.load();
    return supported_.load() ? std::optional<std::uint64_t>(value) : std::nullopt;
  }

 private:
  void loop() {
    while (!done_) {
      const fe::platform::ProcessStats stats = fe::platform::sample_process_stats();
      if (stats.rss_bytes) {
        supported_ = true;
        peak_ = std::max(peak_.load(), *stats.rss_bytes);
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(20));
    }
  }

  std::atomic<bool> done_{false};
  std::atomic<bool> supported_{false};
  std::atomic<std::uint64_t> peak_{0};
  std::thread thread_;
};

std::string api_version() {
  return std::to_string(fe::kApiVersionMajor) + "." + std::to_string(fe::kApiVersionMinor) + "." +
         std::to_string(fe::kApiVersionPatch);
}

double us(std::uint64_t ns) {
  return static_cast<double>(ns) / kNsPerUs;
}

void set_latency(Report& report, const std::string& base, const fe::LatencySummary& s) {
  report.set(base + ".samples", s.count);
  report.set(base + ".p50Us", us(s.p50_ns));
  report.set(base + ".p95Us", us(s.p95_ns));
  report.set(base + ".p99Us", us(s.p99_ns));
  report.set(base + ".maxUs", us(s.max_ns));
  report.set(base + ".jitterUs", us(s.p99_ns - std::min(s.p50_ns, s.p99_ns)));
}

std::string latency_text(const fe::LatencySummary& s) {
  std::ostringstream out;
  out << "P50 " << us(s.p50_ns) << " us, P99 " << us(s.p99_ns) << " us, max " << us(s.max_ns)
      << " us (" << s.count << " samples)";
  return out.str();
}

// The reference graph and its counters, registered into one registry.
struct Workload {
  fe::NodeRegistry registry;
  std::vector<std::shared_ptr<fe::perf::SourceStats>> sources;
  std::shared_ptr<fe::perf::SinkStats> sinks = std::make_shared<fe::perf::SinkStats>();
  std::optional<fe::GraphRevision> graph;

  std::uint64_t emitted() const {
    std::uint64_t total = 0;
    for (const auto& s : sources) {
      total += s->emitted.load();
    }
    return total;
  }
};

// Frame rate (0 = as fast as possible) and frames per source.
struct Pacing {
  double fps = 0.0;
  std::uint64_t frames = 0;
};

// src<c> -> fwd<c> -> sink<c>_<k> for k < fanout; the forwarder's one output port feeds
// every sink edge (fan-out shares one packet).
fe::Status build_workload(Workload& w, const Options& o, Pacing pacing, fe::perf::Touch touch,
                          const std::string& domain) {
  FE_RETURN_IF_ERROR(fe::perf::register_forward(w.registry, "bench.forward"));
  FE_RETURN_IF_ERROR(fe::perf::register_sink(w.registry, "bench.sink", touch, w.sinks));
  fe::GraphBuilder builder("bench", w.registry);
  const fe::EdgeOptions edge = fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 4);
  fe::NodeOptions placed;
  placed.domain = domain;
  for (std::uint32_t c = 0; c < o.channels; ++c) {
    fe::perf::SourceOptions source;
    source.rate_hz = pacing.fps;
    source.frames = pacing.frames;
    source.payload_bytes = o.payload_bytes;
    source.pool_blocks = o.pool_frames;
    source.touch = touch;
    source.stream_key = c;
    auto stats = std::make_shared<fe::perf::SourceStats>();
    w.sources.push_back(stats);
    const std::string id = std::to_string(c);
    FE_RETURN_IF_ERROR(fe::perf::register_source(w.registry, "bench.source" + id, source, stats));
    builder.add_node("src" + id, "bench.source" + id)
        .add_node("fwd" + id, "bench.forward", placed)
        .connect({"src" + id, "out"}, {"fwd" + id, "in"}, edge);
    for (std::uint32_t k = 0; k < o.fanout; ++k) {
      const std::string sink = "sink" + id + "_" + std::to_string(k);
      builder.add_node(sink, "bench.sink", placed).connect({"fwd" + id, "out"}, {sink, "in"}, edge);
    }
  }
  FE_ASSIGN_OR_RETURN(w.graph, builder.build());
  return {};
}

// One paced source -> one no-op sink on domain `domain` (a single scheduling hop).
struct Probe {
  fe::NodeRegistry registry;
  std::shared_ptr<fe::perf::SourceStats> source = std::make_shared<fe::perf::SourceStats>();
  std::shared_ptr<fe::perf::SinkStats> sink = std::make_shared<fe::perf::SinkStats>();
  std::optional<fe::GraphRevision> graph;
};

fe::Status build_probe(Probe& p, Pacing pacing, const std::string& domain) {
  fe::perf::SourceOptions source;
  source.rate_hz = pacing.fps;
  source.frames = pacing.frames;
  FE_RETURN_IF_ERROR(fe::perf::register_source(p.registry, "probe.source", source, p.source));
  FE_RETURN_IF_ERROR(
      fe::perf::register_sink(p.registry, "probe.sink", fe::perf::Touch::Stamp, p.sink));
  fe::NodeOptions placed;
  placed.domain = domain;
  fe::GraphBuilder builder("probe", p.registry);
  builder.add_node("src", "probe.source")
      .add_node("nop", "probe.sink", placed)
      .connect({"src", "out"}, {"nop", "in"},
               fe::EdgeOptions::with_policy(fe::QueueFullPolicy::Block, 16));
  FE_ASSIGN_OR_RETURN(p.graph, builder.build());
  return {};
}

fe::ExecutionDomainOptions domain(std::string name, std::uint32_t workers) {
  fe::ExecutionDomainOptions d;
  d.name = std::move(name);
  d.workers = workers;
  return d;
}

// --shadow: a shadow run of an identical graph (statistics of its own) beside a measured
// instance; inert without fe_recording.
class Shadow {
 public:
  fe::Status attach(fe::GraphInstance& production, const std::optional<fe::GraphRevision>& graph) {
#ifdef FE_PERF_WITH_RECORDING
    if (!graph.has_value()) {
      return {fe::StatusCode::FailedPrecondition, "shadow graph not built"};
    }
    fe::recording::ShadowOptions options;
    options.engine.default_domain_workers = 2;
    FE_ASSIGN_OR_RETURN(run_, fe::recording::ShadowRun::start(production, *graph, options));
#else
    (void)production;
    (void)graph;
#endif
    return {};
  }

  // Stops the shadow and writes its counters under `base`.
  void finish(Report& report, const std::string& base) {
#ifdef FE_PERF_WITH_RECORDING
    if (run_ == nullptr) {
      return;
    }
    const fe::Result<fe::recording::ShadowReport> stopped = run_->stop();
    if (!stopped.ok()) {
      report.set(base + ".status", stopped.status().to_string());
      return;
    }
    report.set(base + ".fed", stopped->fed);
    report.set(base + ".dropped", stopped->dropped);
    report.set(base + ".queuePeak", static_cast<std::uint64_t>(stopped->queue_peak));
    report.set(base + ".heldPeakBytes", stopped->held_peak_bytes);
    std::cout << "  shadow: fed " << stopped->fed << ", dropped " << stopped->dropped
              << ", queue peak " << stopped->queue_peak << "\n";
#else
    (void)report;
    (void)base;
#endif
  }

 private:
#ifdef FE_PERF_WITH_RECORDING
  std::unique_ptr<fe::recording::ShadowRun> run_;
#endif
};

// Starts `graph` (built by build_workload / build_probe) as a ContinuousStream run.
fe::Result<std::unique_ptr<fe::GraphInstance>> start(
    fe::Engine& engine, const std::optional<fe::GraphRevision>& graph) {
  if (!graph.has_value()) {
    return fe::Status(fe::StatusCode::FailedPrecondition, "graph not built");
  }
  FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::GraphInstance> instance, engine.instantiate(*graph));
  fe::RunOptions run;
  run.mode = fe::RunMode::ContinuousStream;
  FE_RETURN_IF_ERROR(instance->start(std::move(run)));
  return instance;
}

// Waits for a run whose sources end by themselves.
fe::Status finish(fe::GraphInstance& instance, double expected_s) {
  const auto timeout = static_cast<std::int64_t>((expected_s + 60.0) * kNsPerSecond);
  fe::Result<fe::RunResult> result = instance.wait(timeout);
  if (!result.ok()) {
    instance.cancel();
    (void)instance.wait(30 * 1'000'000'000LL);
    return result.status();
  }
  return result->status;
}

class Bench {
 public:
  explicit Bench(Options options) : o_(std::move(options)) {}

  int run() {
    report_.set("schemaVersion", std::int64_t{1});
    report_.set("kind", std::string("flowengine.bench-report"));
    report_.set("tool.name", std::string("flowengine-bench"));
    report_.set("tool.apiVersion", api_version());
    report_.set("host.label", o_.label);
    report_.set("host.os", std::string(fe::platform::os_name()));
    report_.set("host.arch", std::string(fe::platform::arch_name()));
    report_.set("host.compiler", fe::platform::compiler_name());
    report_.set("host.logicalCpus",
                static_cast<std::uint64_t>(std::thread::hardware_concurrency()));
    report_.set("config.channels", static_cast<std::uint64_t>(o_.channels));
    report_.set("config.payloadBytes", static_cast<std::uint64_t>(o_.payload_bytes));
    report_.set("config.fps", o_.fps);
    report_.set("config.fanout", static_cast<std::uint64_t>(o_.fanout));
    report_.set("config.poolFrames", static_cast<std::uint64_t>(o_.pool_frames));
    report_.set("config.workers", static_cast<std::uint64_t>(o_.workers));
    report_.set("config.touch", std::string(fe::perf::touch_name(o_.touch)));
    report_.set("config.shadow", o_.shadow);
    std::cout << "flowengine-bench on '" << o_.label << "' (" << fe::platform::os_name() << " "
              << fe::platform::arch_name() << ", " << std::thread::hardware_concurrency()
              << " logical CPUs)\n";

    fe::Status status = throughput();
    if (status.ok() && o_.latency_duration_s > 0.0) {
      status = latency();
    }
    if (status.ok() && o_.overhead_frames > 0) {
      status = overhead();
    }
    if (status.ok() && o_.jitter_duration_s > 0.0) {
      status = jitter();
    }
    if (!status.ok()) {
      failures_.push_back(status.to_string());
    }
    for (const std::string& failure : failures_) {
      report_.append("failures", failure);
      std::cout << "  FAIL " << failure << "\n";
    }
    const bool pass = failures_.empty();
    report_.set("verdict", std::string(pass ? "pass" : "fail"));
    const fe::Status written = report_.write(o_.report);
    if (!written.ok()) {
      std::cerr << "flowengine-bench: " << written.to_string() << "\n";
      return kUsage;
    }
    std::cout << "verdict: " << (pass ? "PASS" : "FAIL") << " (report " << o_.report << ")\n";
    return pass ? kPass : kFail;
  }

 private:
  fe::Status throughput() {
    const bool paced = o_.fps > 0.0;
    const std::uint64_t frames =
        paced ? std::max<std::uint64_t>(1, static_cast<std::uint64_t>(o_.fps * o_.duration_s))
              : o_.frames;
    Workload w;
    FE_RETURN_IF_ERROR(build_workload(w, o_, {o_.fps, frames}, o_.touch, "work"));
    Workload shadowed;
    if (o_.shadow) {
      FE_RETURN_IF_ERROR(build_workload(shadowed, o_, {o_.fps, frames}, o_.touch, "work"));
    }
    fe::CopyStats copies;
    const fe::CopyStatsSnapshot global_before = fe::global_copy_stats().snapshot();
    const std::optional<std::uint64_t> rss_before = fe::platform::sample_process_stats().rss_bytes;
    PeakSampler sampler;
    fe::EngineOptions options;
    options.hooks.copy_stats = &copies;
    options.domains.emplace_back(domain("work", o_.workers));
    const auto expected_s = paced ? static_cast<double>(frames) / o_.fps : 0.0;
    std::cout << "throughput: " << o_.channels << " x "
              << static_cast<double>(o_.payload_bytes) / kMiB << " MiB x "
              << (paced ? std::to_string(o_.fps) + " FPS" : std::string("as fast as possible"))
              << ", fan-out " << o_.fanout << ", " << frames << " frames per source\n";
    {
      FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::Engine> engine, fe::Engine::create(options));
      w.sinks->record_after_ns =
          fe::perf::now_ns() + static_cast<std::int64_t>(o_.warmup_s * kNsPerSecond);
      FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::GraphInstance> instance, start(*engine, w.graph));
      Shadow shadow;
      if (o_.shadow) {
        FE_RETURN_IF_ERROR(shadow.attach(*instance, shadowed.graph));
      }
      const fe::Status ended = finish(*instance, expected_s);
      if (!ended.ok()) {
        failures_.push_back("throughput run: " + ended.to_string());
      }
      shadow.finish(report_, "throughput.shadow");
      std::uint64_t edge_dropped = 0;
      for (const fe::EdgeMetrics& edge : instance->edge_metrics()) {
        edge_dropped += edge.dropped;
      }
      report_.set("throughput.edgeDropped", edge_dropped);
    }
    sampler.stop();
    report_rates(w, frames * o_.channels);
    // NFR-PERF-001: no payload byte is copied on the in-process path.
    const fe::CopyStatsSnapshot local = copies.snapshot();
    const std::uint64_t global_bytes =
        fe::global_copy_stats().snapshot().bytes_copied - global_before.bytes_copied;
    report_.set("copies.payloadCopies", local.copies);
    report_.set("copies.payloadBytesCopied", local.bytes_copied);
    report_.set("copies.globalBytesCopied", global_bytes);
    std::cout << "  payload copies: " << local.copies << " (" << local.bytes_copied << " bytes)\n";
    if (local.copies != 0 || local.bytes_copied != 0 || global_bytes != 0) {
      failures_.emplace_back("payload bytes were copied on the in-process path (NFR-PERF-001)");
    }
    report_memory(rss_before, sampler.peak());
    return {};
  }

  void report_rates(const Workload& w, std::uint64_t planned) {
    const bool paced = o_.fps > 0.0;
    std::int64_t first = 0;
    std::uint64_t late = 0;
    std::uint64_t pool = 0;
    std::uint64_t waits = 0;
    for (const auto& s : w.sources) {
      const std::int64_t f = s->first_emit_ns.load();
      if (f != 0) {  // 0: this source emitted nothing
        first = first == 0 ? f : std::min(first, f);
      }
      late += s->late_drops.load();
      pool += s->pool_drops.load();
      waits += s->pool_waits.load();
    }
    const std::uint64_t emitted = w.emitted();
    const std::int64_t last = w.sinks->last_receive_ns.load();
    const double elapsed_s = last > first ? static_cast<double>(last - first) / kNsPerSecond : 0.0;
    const auto payload = static_cast<double>(o_.payload_bytes);
    const double achieved =
        elapsed_s > 0.0 ? static_cast<double>(emitted) * payload / kMiB / elapsed_s : 0.0;
    const double consumed =
        elapsed_s > 0.0 ? static_cast<double>(w.sinks->payload_bytes.load()) / kMiB / elapsed_s
                        : 0.0;
    const double offered = paced ? o_.channels * o_.fps * payload / kMiB : 0.0;
    const std::uint64_t expected_deliveries = emitted * o_.fanout;
    const std::uint64_t delivered = w.sinks->packets.load();
    const fe::LatencySummary latency = w.sinks->latency.summary();
    report_.set("throughput.mode", std::string(paced ? "paced" : "asFastAsPossible"));
    report_.set("throughput.framesPlanned", planned);
    report_.set("throughput.framesEmitted", emitted);
    report_.set("throughput.elapsedS", elapsed_s);
    report_.set("throughput.achievedMiBps", achieved);
    report_.set("throughput.offeredMiBps", offered);
    report_.set("throughput.consumedMiBps", consumed);
    report_.set("throughput.drops.late", late);
    report_.set("throughput.drops.pool", pool);
    report_.set("throughput.drops.total", planned - std::min(planned, emitted));
    report_.set("throughput.poolWaits", waits);
    report_.set("throughput.deliveriesLost",
                expected_deliveries - std::min(expected_deliveries, delivered));
    set_latency(report_, "throughput.pipelineLatency", latency);
    std::cout << "  achieved " << achieved << " MiB/s"
              << (paced ? " of " + std::to_string(offered) + " MiB/s offered" : std::string())
              << " over " << elapsed_s << " s; frames " << emitted << "/" << planned << " (late "
              << late << ", no free buffer " << pool << ")\n"
              << "  source -> sink latency (2 hops, under load): " << latency_text(latency) << "\n";
    if (paced && o_.min_throughput_fraction > 0.0 &&
        achieved < o_.min_throughput_fraction * offered) {
      failures_.push_back("throughput " + std::to_string(achieved) + " MiB/s below " +
                          std::to_string(o_.min_throughput_fraction) + " of the offered rate");
    }
    if (delivered != expected_deliveries) {
      failures_.push_back("sinks received " + std::to_string(delivered) + " of " +
                          std::to_string(expected_deliveries) + " deliveries");
    }
  }

  // Static budget: every pool full, plus an allowance for the engine, queues and runtime.
  void report_memory(std::optional<std::uint64_t> rss_before, std::optional<std::uint64_t> peak) {
    const double pools =
        static_cast<double>(o_.channels) * o_.pool_frames * static_cast<double>(o_.payload_bytes);
    const double budget = pools + o_.memory_overhead_bytes;
    report_.set("memory.poolBytes", pools);
    report_.set("memory.budgetBytes", budget);
    if (peak.has_value() && rss_before.has_value()) {
      const double used = static_cast<double>(*peak) - static_cast<double>(*rss_before);
      report_.set("memory.rssBeforeBytes", *rss_before);
      report_.set("memory.peakRssBytes", *peak);
      report_.set("memory.peakAboveStartBytes", used);
      report_.set("memory.withinBudget", used <= budget);
      std::cout << "  peak memory: " << used / kMiB << " MiB above start (budget " << budget / kMiB
                << " MiB: pools " << pools / kMiB << " + allowance "
                << o_.memory_overhead_bytes / kMiB << ")\n";
      if (used > budget) {
        failures_.emplace_back("peak memory above the static budget");
      }
    } else {
      report_.set("memory.peakRssBytes", std::string("unsupported"));
      std::cout << "  peak memory: unsupported on this platform\n";
    }
    if (const std::optional<std::uint64_t> hwm =
            fe::platform::sample_process_stats().peak_rss_bytes) {
      report_.set("memory.processHighWaterBytes", *hwm);
    }
  }

  // Runs the latency probe on `engine` for `duration_s`, with `load` running alongside when
  // given; returns the hop latency after the warm-up.
  fe::Result<fe::LatencySummary> probe(fe::Engine& engine, double duration_s,
                                       const Workload* load) {
    Probe p;
    const auto frames =
        std::max<std::uint64_t>(1, static_cast<std::uint64_t>(o_.latency_rate * duration_s));
    FE_RETURN_IF_ERROR(build_probe(p, {o_.latency_rate, frames}, "probe"));
    p.sink->record_after_ns =
        fe::perf::now_ns() + static_cast<std::int64_t>(o_.warmup_s * kNsPerSecond);
    std::unique_ptr<fe::GraphInstance> background;
    if (load != nullptr) {
      FE_ASSIGN_OR_RETURN(background, start(engine, load->graph));
    }
    FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::GraphInstance> instance, start(engine, p.graph));
    Probe shadowed;
    Shadow shadow;
    if (o_.shadow) {
      FE_RETURN_IF_ERROR(build_probe(shadowed, {o_.latency_rate, frames}, "probe"));
      FE_RETURN_IF_ERROR(shadow.attach(*instance, shadowed.graph));
    }
    fe::Status ended = finish(*instance, duration_s);
    shadow.finish(report_, load == nullptr ? "latency.shadow" : "jitter.shadow");
    if (background != nullptr) {
      (void)background->stop(fe::StopRequest::immediate());
      (void)background->wait(30 * 1'000'000'000LL);
    }
    FE_RETURN_IF_ERROR(ended);
    return p.sink->latency.summary();
  }

  fe::Status latency() {
    fe::EngineOptions options;
    options.domains.emplace_back(domain("probe", 1));
    FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::Engine> engine, fe::Engine::create(options));
    FE_ASSIGN_OR_RETURN(const fe::LatencySummary s, probe(*engine, o_.latency_duration_s, nullptr));
    set_latency(report_, "latency.singleHop", s);
    report_.set("latency.rateHz", o_.latency_rate);
    report_.set("latency.targetP99Us", kHopP99TargetUs);
    report_.set("latency.withinTarget", us(s.p99_ns) <= kHopP99TargetUs);
    std::cout << "latency: single hop, idle, " << o_.latency_rate << " Hz: " << latency_text(s)
              << (us(s.p99_ns) <= kHopP99TargetUs ? " (within" : " (above")
              << " the initial 200 us P99 target)\n";
    return {};
  }

  // Frames per second of the reference topology run as fast as possible, with every metric off
  // or with the defaults. Payloads are small (4 KiB, stamped only) so the per-activation work
  // the metrics add is what the rate reflects, not memory bandwidth.
  fe::Result<double> overhead_round(bool metrics) {
    Options small = o_;
    small.payload_bytes = std::size_t{4} << 10U;
    small.pool_frames = 64;
    Workload w;
    FE_RETURN_IF_ERROR(
        build_workload(w, small, {0.0, o_.overhead_frames}, fe::perf::Touch::Stamp, "work"));
    fe::EngineOptions options;
    options.domains.emplace_back(domain("work", o_.workers));
    if (!metrics) {
      options.node_latency_metrics = false;
      options.event_history = 0;
    }
    FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::Engine> engine, fe::Engine::create(options));
    FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::GraphInstance> instance, start(*engine, w.graph));
    FE_RETURN_IF_ERROR(finish(*instance, 60.0));
    std::int64_t first = 0;
    for (const auto& source : w.sources) {
      const std::int64_t f = source->first_emit_ns.load();
      if (f != 0) {  // 0: this source emitted nothing
        first = first == 0 ? f : std::min(first, f);
      }
    }
    const double elapsed =
        static_cast<double>(w.sinks->last_receive_ns.load() - first) / kNsPerSecond;
    return elapsed > 0.0 ? static_cast<double>(w.emitted()) / elapsed : 0.0;
  }

  fe::Status overhead() {
    double off = 0.0;
    double on = 0.0;
    for (std::uint32_t round = 0; round < o_.overhead_rounds; ++round) {
      FE_ASSIGN_OR_RETURN(const double o, overhead_round(false));
      FE_ASSIGN_OR_RETURN(const double d, overhead_round(true));
      off = std::max(off, o);
      on = std::max(on, d);
    }
    const double cost = off > 0.0 ? (off - on) / off : 0.0;
    report_.set("overhead.framesPerSecondMetricsOff", off);
    report_.set("overhead.framesPerSecondDefaultMetrics", on);
    report_.set("overhead.throughputLoss", cost);
    report_.set("overhead.bound", kMetricsOverheadBound);
    report_.set("overhead.withinBound", cost <= kMetricsOverheadBound);
    std::cout << "overhead: default metrics " << on << " frames/s vs off " << off << " ("
              << cost * 100.0 << "% loss; NFR-PERF-004 bound 5%, best of " << o_.overhead_rounds
              << " rounds)\n";
    return {};
  }

  fe::Status jitter() {
    const fe::EngineCapabilities caps = fe::engine_capabilities();
    const std::vector<std::uint32_t> allowed = fe::cpu_topology().allowed();
    report_.set("jitter.durationS", o_.jitter_duration_s);
    if (!caps.placement_restrict || allowed.size() < 2) {
      const std::string why =
          !caps.placement_restrict
              ? "the platform cannot bind workers to CPUs (Restrict unsupported)"
              : "fewer than 2 allowed CPUs";
      report_.set("jitter.applicable", false);
      report_.set("jitter.reason", why);
      std::cout << "jitter: not applicable: " << why << "\n";
      return {};
    }
    report_.set("jitter.applicable", true);
    const std::uint32_t probe_cpu = allowed.back();
    std::vector<std::uint32_t> others(allowed.begin(), allowed.end() - 1);
    report_.set("jitter.probeCpu", static_cast<std::uint64_t>(probe_cpu));
    report_.set("jitter.workCpus", fe::format_cpu_list(others));
    std::array<fe::LatencySummary, 2> results{};
    for (int mode = 0; mode < 2; ++mode) {
      const bool restrict = mode == 1;
      // The load outlasts the probe (which stops it): paced for the probe's duration plus a
      // margin; with --fps 0 at the reference 30 FPS, since an unpaced load of a few frames
      // would end long before the probe.
      const double fps = o_.fps > 0.0 ? o_.fps : kReferenceFps;
      const auto frames = static_cast<std::uint64_t>(fps * (o_.jitter_duration_s + 5.0)) + 1;
      Workload load;
      FE_RETURN_IF_ERROR(build_workload(load, o_, {fps, frames}, o_.touch, "work"));
      fe::EngineOptions options;
      fe::ExecutionDomainOptions work = domain("work", o_.workers);
      fe::ExecutionDomainOptions probe_domain = domain("probe", 1);
      if (restrict) {
        probe_domain.placement = fe::PlacementMode::Restrict;
        probe_domain.cpus.logical_cpus = {probe_cpu};
        work.placement = fe::PlacementMode::Restrict;
        work.cpus.logical_cpus = others;
      }
      options.domains = {work, probe_domain};
      FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::Engine> engine, fe::Engine::create(options));
      FE_ASSIGN_OR_RETURN(results[mode], probe(*engine, o_.jitter_duration_s, &load));
      const std::string base = restrict ? "jitter.restrict" : "jitter.automatic";
      set_latency(report_, base, results[mode]);
      std::cout << "jitter: probe under load, " << (restrict ? "Restrict" : "Automatic") << ": "
                << latency_text(results[mode]) << "\n";
    }
    const auto spread = [](const fe::LatencySummary& s) {
      return us(s.p99_ns) - us(std::min(s.p50_ns, s.p99_ns));
    };
    const double automatic = spread(results[0]);
    const double restricted = spread(results[1]);
    // §24.2: Restrict must improve the P99 jitter or at least not worsen it (10% tolerance
    // for run-to-run noise); otherwise the report asks for an analysis.
    const char* verdict = "worse (analyse: see docs/benchmarking.md)";
    if (restricted < automatic) {
      verdict = "improved";
    } else if (restricted <= automatic * 1.1) {
      verdict = "not worse";
    }
    report_.set("jitter.verdict", std::string(verdict));
    std::cout << "jitter: P99 - P50 Automatic " << automatic << " us, Restrict " << restricted
              << " us: " << verdict << "\n";
    return {};
  }

  Options o_;
  Report report_;
  std::vector<std::string> failures_;
};

}  // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): an allocation failure may terminate the tool.
int main(int argc, char** argv) {
  std::string error;
  std::optional<Options> options = parse_options(argc, argv, error);
  if (!options) {
    if (error == "help") {
      std::cout << kUsageText;
      return kPass;
    }
    std::cerr << "flowengine-bench: " << error << "\n" << kUsageText;
    return kUsage;
  }
  Bench bench(std::move(*options));
  return bench.run();
}
