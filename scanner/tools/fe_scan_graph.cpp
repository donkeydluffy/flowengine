// fe_scan_graph: whole-graph throughput of the Main graph (main_graph.h) replaying
// pre-rendered frames (fe_scan_sim output) through scan.frame_replay.
//
//   fe_scan_graph --dir DIR [--fps 120,180] [--workers 0,2,3] [--loops N] [--ring R]
//                 [--frames N] [--capacity C] [--fragments MM --store PATH]
//
// For every (fps, workers) pair it builds a fresh graph instance and runs it to the end
// (FiniteBatch), then prints: posed frames delivered and the sustained rate between the first
// and the last, frames dropped in the source's ring and in the Input Groups, tracking status
// counts, end-to-end latency (graph output arrival minus the frame's capture time) and each
// node's execution time under concurrency (NodeMetrics::latency: median, p95, p99, bucketed to
// within 12.5 %). For the "preview" output: deltas received (applied to a PreviewMirror, as a
// renderer would), frames dropped on preview_fusion's DropOldest input, deltas merged by the
// Coalesce output, gaps in the delta numbering, the latency from the capture of a delta's
// newest frame to its arrival, and whether the mirror equals the producer's final state
// (preview_fusion.export_snapshot digest). With --fragments, the graph also has
// fragment_fusion (voxel_mm MM) and fragment_store writing PATH (deleted afterwards): fragments,
// records and bytes written, and the disk write rate over the run.
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <iomanip>
#include <iostream>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "flowengine_scanner/main_graph.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/preview.h"

namespace {

constexpr int kUsageError = 2;
constexpr double kNsPerMs = 1e6;
constexpr double kP95 = 0.95;

void usage() {
  std::cerr << "usage: fe_scan_graph --dir DIR [--fps 120,180] [--workers 0,2,3] [--loops N]\n"
               "                     [--ring R] [--frames N] [--capacity C]\n"
               "                     [--fragments MM --store PATH]\n";
}

struct Options {
  std::string dir;
  std::vector<double> fps = {120, 180};
  std::vector<long long> workers = {0, 2, 3};
  long long loops = 3;
  long long ring = 4;
  long long frames = 0;
  long long capacity = 2;
  double fragments = 0;
  std::string store;
};

bool parse_int(const std::string& text, long long min, long long max, long long& out) {
  char* end = nullptr;
  const long long v = std::strtoll(text.c_str(), &end, 10);
  if (end == text.c_str() || *end != '\0' || v < min || v > max) {
    return false;
  }
  out = v;
  return true;
}

template <typename T, typename Parse>
bool parse_list(const std::string& text, std::vector<T>& out, Parse parse) {
  out.clear();
  std::stringstream stream(text);
  std::string item;
  while (std::getline(stream, item, ',')) {
    T v{};
    if (!parse(item, v)) {
      return false;
    }
    out.push_back(v);
  }
  return !out.empty();
}

bool apply_option(std::string_view flag, const std::string& value, Options& o) {
  if (flag == "--dir") {
    o.dir = value;
    return true;
  }
  if (flag == "--fps") {
    return parse_list<double>(value, o.fps, [](const std::string& s, double& v) {
      char* end = nullptr;
      v = std::strtod(s.c_str(), &end);
      return end != s.c_str() && *end == '\0' && v > 0;
    });
  }
  if (flag == "--workers") {
    return parse_list<long long>(value, o.workers, [](const std::string& s, long long& v) {
      return parse_int(s, 0, 64, v);
    });
  }
  if (flag == "--loops") {
    return parse_int(value, 1, 1000000, o.loops);
  }
  if (flag == "--ring") {
    return parse_int(value, 1, 4096, o.ring);
  }
  if (flag == "--frames") {
    return parse_int(value, 0, 1000000, o.frames);
  }
  if (flag == "--capacity") {
    return parse_int(value, 1, 4096, o.capacity);
  }
  if (flag == "--fragments") {
    char* end = nullptr;
    o.fragments = std::strtod(value.c_str(), &end);
    return end != value.c_str() && *end == '\0' && o.fragments > 0;
  }
  if (flag == "--store") {
    o.store = value;
    return true;
  }
  return false;
}

bool parse_args(const std::vector<std::string_view>& args, Options& o) {
  for (std::size_t i = 0; i + 1 < args.size(); i += 2) {
    if (!apply_option(args[i], std::string(args[i + 1]), o)) {
      std::cerr << "fe_scan_graph: bad option " << args[i] << " " << args[i + 1] << "\n";
      return false;
    }
  }
  return args.size() % 2 == 0 && !o.dir.empty() && (o.fragments == 0 || !o.store.empty());
}

int fail(const fe::Status& status) {
  std::cerr << "fe_scan_graph: " << status.to_string() << "\n";
  return 1;
}

double quantile(std::vector<double> v, double q) {
  if (v.empty()) {
    return 0;
  }
  std::sort(v.begin(), v.end());
  return v[static_cast<std::size_t>(q * static_cast<double>(v.size() - 1))];
}

std::int64_t steady_now_ns() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

// What the graph output callback records.
struct Arrivals {
  std::mutex mutex;
  std::vector<std::int64_t> arrival_ns;
  std::vector<double> latency_ms;
  std::size_t ok = 0;
  std::size_t relocalized = 0;
  std::size_t lost = 0;
  std::size_t bad = 0;
  std::uint64_t last_sequence = 0;
  bool out_of_order = false;
};

void record(Arrivals& a, const fe::PacketRef& packet) {
  const std::int64_t now = steady_now_ns();
  const fe::Packet& p = *packet;
  fe::scanner::TrackingStatus status = fe::scanner::TrackingStatus::Lost;
  bool decoded = false;
  if (p.payload_count() == 1) {
    // Only the pose header is needed: decode the whole frame (cheap next to the pipeline).
    const auto* data = reinterpret_cast<const std::uint8_t*>(  // NOLINT(*-reinterpret-cast)
        p.payload(0).data());
    const fe::Result<fe::scanner::PosedFrame> f =
        fe::scanner::decode_posed_frame(data, p.payload(0).length());
    decoded = f.ok();
    if (decoded) {
      status = f->pose.status;
    }
  }
  const std::scoped_lock lock(a.mutex);
  if (!a.arrival_ns.empty() && p.header().sequence <= a.last_sequence) {
    a.out_of_order = true;
  }
  a.last_sequence = p.header().sequence;
  a.arrival_ns.push_back(now);
  a.latency_ms.push_back(static_cast<double>(now - p.header().event_time_ns) / kNsPerMs);
  if (!decoded) {
    ++a.bad;
  } else if (status == fe::scanner::TrackingStatus::Ok) {
    ++a.ok;
  } else if (status == fe::scanner::TrackingStatus::Relocalized) {
    ++a.relocalized;
  } else {
    ++a.lost;
  }
}

// What the "preview" output callback records.
struct PreviewArrivals {
  std::mutex mutex;
  fe::scanner::PreviewMirror mirror;
  std::vector<double> latency_ms;
  std::size_t deltas = 0;
  std::size_t merged = 0;
  std::size_t gaps = 0;
  std::size_t bad = 0;
};

void record_preview(PreviewArrivals& a, const fe::PacketRef& packet) {
  const std::int64_t now = steady_now_ns();
  const fe::Packet& p = *packet;
  const std::scoped_lock lock(a.mutex);
  if (p.payload_count() != 1) {
    ++a.bad;
    return;
  }
  const auto* data = reinterpret_cast<const std::uint8_t*>(  // NOLINT(*-reinterpret-cast)
      p.payload(0).data());
  const fe::Result<fe::scanner::PreviewDelta> d =
      fe::scanner::decode_preview_delta(data, p.payload(0).length());
  if (!d.ok()) {
    ++a.bad;
    return;
  }
  ++a.deltas;
  a.merged += d->last_delta - d->first_delta;
  a.gaps += a.mirror.apply(*d).ok() ? 0 : 1;
  a.latency_ms.push_back(static_cast<double>(now - p.header().event_time_ns) / kNsPerMs);
}

std::int64_t result_int(const fe::OperationRecord& record, std::string_view id) {
  const auto* v = record.result.get<std::int64_t>(id);
  return v != nullptr ? *v : -1;
}

// The fragment store's statistics after a run, as one line; deletes the store file.
fe::Result<std::string> fragment_summary(fe::GraphInstance& instance, const fe::RunResult& run,
                                         const Options& o) {
  fe::OperationRequest store_request;
  store_request.node = std::string(fe::scanner::kMainFragmentStoreNode);
  store_request.operation = std::string(fe::scanner::kFragmentStoreStatsOperation);
  store_request.caller = "fe_scan_graph";
  FE_ASSIGN_OR_RETURN(const fe::OperationRecord store, instance.invoke_operation(store_request));
  const double run_s = static_cast<double>(run.stats.duration_ns) / 1e9;
  std::ostringstream line;
  line << std::fixed << std::setprecision(2) << "fragments (" << o.fragments
       << " mm): " << result_int(store, "fragments") << " fragments, "
       << result_int(store, "records") << " records, " << result_int(store, "bytes")
       << " bytes, written at "
       << (run_s > 0 ? static_cast<double>(result_int(store, "bytes")) / run_s / 1e6 : 0.0)
       << " MB/s over the " << run_s << " s run\n";
  std::remove(o.store.c_str());
  return line.str();
}

struct PreviewEdgeCounts {
  std::uint64_t dropped = 0;
  std::uint64_t coalesced = 0;
};

// Frames dropped on the DropOldest edge in front of preview_fusion and deltas coalesced on
// the preview output.
PreviewEdgeCounts preview_edge_counts(const fe::GraphInstance& instance) {
  PreviewEdgeCounts counts;
  for (const fe::EdgeMetrics& e : instance.edge_metrics()) {
    if (e.policy == fe::QueueFullPolicy::DropOldest) {
      counts.dropped += e.dropped;
    } else if (e.policy == fe::QueueFullPolicy::Coalesce) {
      counts.coalesced += e.coalesced;
      counts.dropped += e.dropped;  // 0 unless max_bytes trimmed (it cannot with 1 packet)
    }
  }
  return counts;
}

// Median, p95, p99 and max activation time (ms) and activations of every node.
void print_node_times(const fe::GraphInstance& instance) {
  std::cout << std::left << std::setw(16) << "node" << std::right << std::setw(10) << "median"
            << std::setw(10) << "p95" << std::setw(10) << "p99" << std::setw(10) << "max"
            << std::setw(12) << "activations" << "\n";
  for (const fe::NodeMetrics& m : instance.node_metrics()) {
    std::cout << std::left << std::setw(16) << m.id << std::right << std::setprecision(3)
              << std::setw(10) << static_cast<double>(m.latency.p50_ns) / kNsPerMs << std::setw(10)
              << static_cast<double>(m.latency.p95_ns) / kNsPerMs << std::setw(10)
              << static_cast<double>(m.latency.p99_ns) / kNsPerMs << std::setw(10)
              << static_cast<double>(m.latency.max_ns) / kNsPerMs << std::setw(12) << m.activations
              << "\n";
  }
}

fe::Status run_cell(fe::Engine& engine, const fe::NodeRegistry& registry, const Options& o,
                    double fps, long long workers) {
  fe::scanner::MainGraphOptions options;
  options.source_config.set("directory", o.dir);
  options.source_config.set("fps", fps);
  options.source_config.set("loops", static_cast<std::int64_t>(o.loops));
  options.source_config.set("ring", static_cast<std::int64_t>(o.ring));
  options.source_config.set("frames", static_cast<std::int64_t>(o.frames));
  options.workers = workers;
  options.calibration_path = o.dir + "/calibration.bin";
  options.edge_capacity = static_cast<std::size_t>(o.capacity);
  options.fragments = o.fragments > 0;
  options.fragment_config.set("voxel_mm", o.fragments);
  options.store_config.set("path", o.store);
  FE_ASSIGN_OR_RETURN(const fe::GraphRevision graph,
                      fe::scanner::build_main_graph(registry, options));
  FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::GraphInstance> instance, engine.instantiate(graph));
  Arrivals arrivals;
  PreviewArrivals preview;
  fe::RunOptions run_options;
  run_options.mode = fe::RunMode::FiniteBatch;
  run_options.on_output = [&arrivals, &preview](std::string_view output,
                                                const fe::PacketRef& packet) {
    if (output == fe::scanner::kPreviewOutput) {
      record_preview(preview, packet);
    } else {
      record(arrivals, packet);
    }
  };
  FE_ASSIGN_OR_RETURN(const fe::RunResult run, instance->run_finite_batch(std::move(run_options)));
  FE_RETURN_IF_ERROR(run.status);

  fe::OperationRequest request;
  request.node = std::string(fe::scanner::kMainSourceNode);
  request.operation = std::string(fe::scanner::kReplayStatsOperation);
  request.caller = "fe_scan_graph";
  FE_ASSIGN_OR_RETURN(const fe::OperationRecord stats, instance->invoke_operation(request));
  fe::OperationRequest snapshot_request;
  snapshot_request.node = std::string(fe::scanner::kMainPreviewFusionNode);
  snapshot_request.operation = std::string(fe::scanner::kExportSnapshotOperation);
  snapshot_request.caller = "fe_scan_graph";
  FE_ASSIGN_OR_RETURN(const fe::OperationRecord snapshot,
                      instance->invoke_operation(snapshot_request));
  std::string fragment_line;
  if (options.fragments) {
    FE_ASSIGN_OR_RETURN(fragment_line, fragment_summary(*instance, run, o));
  }
  const PreviewEdgeCounts edges = preview_edge_counts(*instance);
  const std::uint64_t preview_dropped = edges.dropped;
  const std::uint64_t preview_coalesced = edges.coalesced;
  // Per group: a frame dropped in laser_recon's group also times out in tracking's, so the
  // counts are not summed.
  std::string group_drops;
  for (const fe::InputGroupMetrics& m : instance->input_group_metrics()) {
    group_drops += (group_drops.empty() ? "" : ", ") + m.node + " " + std::to_string(m.incomplete);
  }

  const std::scoped_lock lock(arrivals.mutex, preview.mutex);
  const std::size_t n = arrivals.arrival_ns.size();
  const double span_s =
      n > 1 ? static_cast<double>(arrivals.arrival_ns.back() - arrivals.arrival_ns.front()) / 1e9
            : 0;
  std::cout << std::defaultfloat << "\n== fps " << fps << ", workers " << workers << " ==\n"
            << std::fixed << std::setprecision(2) << "captured " << result_int(stats, "captured")
            << ", dropped at the source " << result_int(stats, "dropped") << " ("
            << 100.0 * static_cast<double>(result_int(stats, "dropped")) /
                   static_cast<double>(std::max<std::int64_t>(1, result_int(stats, "captured")))
            << " %), dropped in input groups: " << group_drops << "\n"
            << "posed frames out " << n << " (ok " << arrivals.ok << ", relocalized "
            << arrivals.relocalized << ", lost " << arrivals.lost << ", undecodable "
            << arrivals.bad << ")" << (arrivals.out_of_order ? ", OUT OF ORDER" : ", in order")
            << "; sustained " << (span_s > 0 ? static_cast<double>(n - 1) / span_s : 0.0)
            << " fps\n"
            << "end-to-end latency ms: median " << quantile(arrivals.latency_ms, 0.5) << ", p95 "
            << quantile(arrivals.latency_ms, kP95) << ", max " << quantile(arrivals.latency_ms, 1.0)
            << "\n"
            << "preview: deltas " << preview.deltas << " (merged away " << preview.merged
            << ", coalesced on the output " << preview_coalesced << "), frames dropped before "
            << "the fusion " << preview_dropped << ", lost frames skipped "
            << result_int(snapshot, "frames_lost") << ", delta gaps " << preview.gaps
            << ", undecodable " << preview.bad << "; " << result_int(snapshot, "voxels")
            << " voxels; mirror "
            << (preview.mirror.digest() ==
                            static_cast<std::uint64_t>(result_int(snapshot, "digest")) &&
                        preview.mirror.voxel_count() ==
                            static_cast<std::size_t>(result_int(snapshot, "voxels"))
                    ? "equals"
                    : "DIFFERS FROM")
            << " the producer\n"
            << fragment_line << "preview latency ms: median " << quantile(preview.latency_ms, 0.5)
            << ", p95 " << quantile(preview.latency_ms, kP95) << ", max "
            << quantile(preview.latency_ms, 1.0) << "\n";
  print_node_times(*instance);
  return {};
}

}  // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): an allocation failure may terminate the tool.
int main(int argc, char** argv) {
  Options o;
  if (!parse_args(std::vector<std::string_view>(argv + 1, argv + argc), o)) {
    usage();
    return kUsageError;
  }
  fe::NodeRegistry registry;
  fe::Status status = fe::scanner::register_all(registry);
  if (!status.ok()) {
    return fail(status);
  }
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create();
  if (!engine.ok()) {
    return fail(engine.status());
  }
  std::cout << "frames " << o.dir << ", loops " << o.loops << ", ring " << o.ring
            << ", edge capacity " << o.capacity << ", hardware threads "
            << std::thread::hardware_concurrency() << "\n";
  for (const double fps : o.fps) {
    for (const long long workers : o.workers) {
      status = run_cell(**engine, registry, o, fps, workers);
      if (!status.ok()) {
        return fail(status);
      }
    }
  }
  return 0;
}
