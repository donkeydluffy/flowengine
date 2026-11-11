// fe_scan_run: a whole scan through the laser_scan Run Plan (scan_plan.h) on pre-rendered frames
// (fe_scan_sim output), its Finalize alone, and the accuracy of the result.
//
//   fe_scan_run run --dir DIR --out OUT [--fps F] [--voxel MM] [--workers N] [--reruns N]
//                   [--marker-noise PX] [--solver lm|identity] [--fragment-ms MS]
//                   [--fragment-overlap J]
//       Main (scan.frame_replay at F fps, default 15) with the freeze, then Finalize; then N
//       reruns of Finalize (Engine::rerun_phase, default 1) whose artifacts are compared with
//       the first Finalize's by SHA-256. Prints phase times, artifact sizes and digests,
//       report.json and the peak RSS, and copies the artifacts and DIR/calibration.bin to OUT
//       (marker_map.bin, marker_obs.bin, fragment_store.bin, marker_map_final.bin,
//       final_cloud.ply, final_mesh.ply, report.json; bundle_adjust also writes
//       keyframes_final.bin). Engine artifacts live in OUT/artifacts. --marker-noise sets
//       scan.marker_recon's diagnostic test_noise_px (tracking drift on simulated frames).
//       --fragment-ms / --fragment-overlap set scan.fragment_fusion's max_duration_ms and
//       min_marker_overlap.
//   fe_scan_run finalize --out OUT [--solver lm|identity] [--prefix P] [--filter 0|1]
//                        [--tile-voxels N] [--tile-points N] [--outputs 0|1]
//       The Finalize graph alone (no engine Run Plan) on the copies in OUT: wall time and peak
//       RSS of a process that only finalizes, and each node's busy time. Writes OUT/P* (P
//       default standalone_); scratch files go to OUT. --tile-voxels / --tile-points set the
//       merge's and the mesher's tile budgets; --outputs 0 writes no PLY file (their sizes are
//       still reported), for scale tests on a small disk.
//   fe_scan_run synth --out OUT --points N [--voxel MM]
//       A synthetic Finalize input for scale tests: OUT/fragment_store.bin with about N
//       voxels at MM (default 0.5) of a wavy surface (z = 300 + 8 sin(2 pi x / 120)
//       sin(2 pi y / 90) mm over a square), in fragments of 512 x 512 voxels that overlap their
//       neighbours by 64 voxels, viewed from +z; empty OUT/marker_map.bin and marker_obs.bin
//       (run finalize with --solver identity). Deterministic.
//   fe_scan_run evaluate --dir DIR --out OUT [--scene test_part] [--marker-spacing MM]
//                        [--prefix P] [--solver S]
//       DIR must have been rendered with the same --scene and --marker-spacing (default 20).
//       Aligns the world frame with the truth through the keyframe poses of P keyframes_final.bin
//       (marker_obs.bin when missing) and the truth files; reports the drift (the keyframe
//       position error after aligning on the keyframes of the first 2 s only, per tenth of
//       the frames), the keyframe pose error, the
//       error of the map P marker_map_final.bin against the true markers, the fragment
//       approximation error (each fragment's markers moved by its correction, recomputed for
//       solver S, against the truth), then measures P final_cloud.ply and P final_mesh.ply
//       against the scene mesh: distances (RMS, p95, fraction beyond 0.5 mm), coverage of the
//       true laser samples, Chamfer distance in the scanned area, the mesh's edge
//       manifoldness, and the mesh vertices beyond 0.5 mm split by their mesh-edge distance to
//       the mesh boundary (on it, 1-2 edges, interior).
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "flowengine_scanner/bundle_adjust.h"
#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/evaluation.h"
#include "flowengine_scanner/fragments.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/scan_plan.h"
#include "flowengine_scanner/scene.h"
#include "flowengine_scanner/simulator.h"
#include "flowengine_scanner/tracking.h"
#include <sys/resource.h>

namespace {

constexpr int kUsageError = 2;
constexpr double kNsPerS = 1e9;
constexpr double kInlierMm = 0.5;
constexpr double kFarMm = 50.0;
constexpr double kChamferCapMm = 1.0;

void usage() {
  std::cerr << "usage: fe_scan_run run --dir DIR --out OUT [--fps F] [--voxel MM] [--workers N]\n"
               "                        [--reruns N] [--marker-noise PX] [--solver lm|identity]\n"
               "                        [--fragment-ms MS] [--fragment-overlap J]\n"
               "       fe_scan_run finalize --out OUT [--solver lm|identity] [--prefix P] "
               "[--filter 0|1]\n"
               "                        [--tile-voxels N] [--tile-points N] [--outputs 0|1]\n"
               "       fe_scan_run synth --out OUT --points N [--voxel MM]\n"
               "       fe_scan_run evaluate --dir DIR --out OUT [--scene test_part] [--prefix P]\n"
               "                        [--solver lm|identity] [--marker-spacing MM]\n";
}

struct Options {
  std::string mode;
  std::string dir;
  std::string out;
  std::string scene = "test_part";
  double fps = 15;
  double voxel = 0.5;
  long long workers = 3;
  long long reruns = 1;
  // finalize: 0 disables the outlier filter.
  long long filter = 1;
  // finalize: tile budgets (-1: the nodes' defaults).
  long long tile_voxels = -1;
  long long tile_points = -1;
  // finalize: 0 writes no PLY file.
  long long outputs = 1;
  // synth: voxels of the synthetic surface.
  long long points = 0;
  double marker_noise = 0;
  // run: scan.fragment_fusion's max_duration_ms and min_marker_overlap (< 0: the defaults).
  long long fragment_ms = -1;
  double fragment_overlap = -1;
  // evaluate: the simulator's minimum marker spacing the frames were rendered with.
  double marker_spacing = 20;
  std::string solver = "lm";
  // finalize: prefix of the files written (default standalone_); evaluate: of the files read.
  std::string prefix;
  bool prefix_set = false;
};

// Sets the option of one flag; false for an unknown flag or a malformed number.
bool parse_flag(std::string_view flag, const std::string& value, Options& o) {
  const std::map<std::string_view, std::string*> strings = {
      {"--dir", &o.dir}, {"--out", &o.out}, {"--scene", &o.scene}, {"--solver", &o.solver}};
  const std::map<std::string_view, double*> reals = {{"--fps", &o.fps},
                                                     {"--voxel", &o.voxel},
                                                     {"--marker-noise", &o.marker_noise},
                                                     {"--fragment-overlap", &o.fragment_overlap},
                                                     {"--marker-spacing", &o.marker_spacing}};
  const std::map<std::string_view, long long*> ints = {
      {"--workers", &o.workers},         {"--reruns", &o.reruns},
      {"--filter", &o.filter},           {"--tile-voxels", &o.tile_voxels},
      {"--tile-points", &o.tile_points}, {"--outputs", &o.outputs},
      {"--points", &o.points},           {"--fragment-ms", &o.fragment_ms}};
  char* end = nullptr;
  if (const auto s = strings.find(flag); s != strings.end()) {
    *s->second = value;
  } else if (const auto r = reals.find(flag); r != reals.end()) {
    *r->second = std::strtod(value.c_str(), &end);
  } else if (const auto n = ints.find(flag); n != ints.end()) {
    *n->second = std::strtoll(value.c_str(), &end, 10);
  } else if (flag == "--prefix") {
    o.prefix = value;
    o.prefix_set = true;
  } else {
    return false;
  }
  return end == nullptr || *end == '\0';
}

bool parse_args(int argc, char** argv, Options& o) {
  if (argc < 2) {
    return false;
  }
  o.mode = argv[1];
  for (int i = 2; i + 1 < argc; i += 2) {
    if (!parse_flag(argv[i], argv[i + 1], o)) {
      return false;
    }
  }
  if (argc % 2 != 0 || o.out.empty() || (o.solver != "lm" && o.solver != "identity")) {
    return false;
  }
  return o.mode == "finalize" || (o.mode == "synth" && o.points > 0) ||
         ((o.mode == "run" || o.mode == "evaluate") && !o.dir.empty());
}

int fail(const fe::Status& status) {
  std::cerr << "fe_scan_run: " << status.to_string() << "\n";
  return 1;
}

double peak_rss_mib() {
  rusage usage{};
  getrusage(RUSAGE_SELF, &usage);
#ifdef __APPLE__
  return static_cast<double>(usage.ru_maxrss) / (1024.0 * 1024.0);  // bytes
#else
  return static_cast<double>(usage.ru_maxrss) / 1024.0;  // KiB
#endif
}

double seconds_since(std::chrono::steady_clock::time_point t0) {
  return std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();
}

// The file name in OUT of each artifact.
const std::map<std::string, std::string>& copy_names() {
  static const std::map<std::string, std::string> kNames = {
      {std::string(fe::scanner::kMarkerMapArtifact), "marker_map.bin"},
      {std::string(fe::scanner::kMarkerObsArtifact), "marker_obs.bin"},
      {std::string(fe::scanner::kFragmentStoreArtifact), "fragment_store.bin"},
      {std::string(fe::scanner::kMarkerMapFinalArtifact), "marker_map_final.bin"},
      {std::string(fe::scanner::kFinalCloudArtifact), "final_cloud.ply"},
      {std::string(fe::scanner::kFinalMeshArtifact), "final_mesh.ply"},
      {std::string(fe::scanner::kReportArtifact), "report.json"}};
  return kNames;
}

double phase_seconds(const fe::PlanRunResult& result, fe::PhaseKind kind) {
  const fe::PhaseResult* phase = result.phase(kind);
  return phase == nullptr ? 0 : static_cast<double>(phase->ended_ns - phase->started_ns) / kNsPerS;
}

void print_artifacts(const fe::PhaseResult& phase) {
  for (const auto& [name, artifact] : phase.artifacts) {
    std::cout << "  " << std::left << std::setw(18) << name << std::right << std::setw(12)
              << artifact.info().size << " B  sha256 " << artifact.info().sha256.substr(0, 16)
              << "\n";
  }
}

// Copies every artifact of the run to OUT under its copy_names() name.
fe::Status copy_artifacts(const fe::PlanRunResult& result, const std::string& out) {
  for (const fe::PhaseKind kind : {fe::PhaseKind::Main, fe::PhaseKind::Finalize}) {
    for (const auto& [name, artifact] : result.phase(kind)->artifacts) {
      std::error_code error;
      std::filesystem::copy_file(artifact.info().uri, out + "/" + copy_names().at(name),
                                 std::filesystem::copy_options::overwrite_existing, error);
      if (error) {
        return fe::internal_error("copying " + artifact.info().uri + ": " + error.message());
      }
    }
  }
  return {};
}

// Reruns Finalize and prints how many artifacts equal the first Finalize's.
fe::Status rerun_finalize(fe::Engine& engine, fe::Run& run, const fe::PhaseResult& finalize,
                          long long number) {
  const auto r0 = std::chrono::steady_clock::now();
  FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::Run> rerun,
                      engine.rerun_phase(run, fe::PhaseKind::Finalize, {}));
  FE_ASSIGN_OR_RETURN(const fe::PlanRunResult again, rerun->wait());
  std::size_t identical = 0;
  const fe::PhaseResult* phase = again.phase(fe::PhaseKind::Finalize);
  for (const auto& [name, artifact] : finalize.artifacts) {
    if (phase == nullptr) {
      break;
    }
    const auto found = phase->artifacts.find(name);
    if (found != phase->artifacts.end() && found->second.info().sha256 == artifact.info().sha256 &&
        found->second.info().size == artifact.info().size) {
      ++identical;
    }
  }
  std::cout << "rerun " << number << ": " << fe::run_outcome_name(again.outcome) << " in "
            << seconds_since(r0) << " s, " << identical << " of " << finalize.artifacts.size()
            << " artifacts byte-identical (SHA-256)\n";
  return {};
}

fe::Status run_mode(const Options& o) {
  fe::NodeRegistry registry;
  FE_RETURN_IF_ERROR(fe::scanner::register_all(registry));
  std::filesystem::create_directories(o.out);
  // Run IDs restart in every process: the artifacts of an earlier invocation would collide.
  std::filesystem::remove_all(o.out + "/artifacts");
  fe::EngineOptions engine_options;
  engine_options.artifact_directory = o.out + "/artifacts";
  FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::Engine> engine, fe::Engine::create(engine_options));

  fe::scanner::ScanPlanOptions plan_options;
  plan_options.main.source_config.set("directory", o.dir);
  plan_options.main.source_config.set("fps", o.fps);
  plan_options.main.workers = o.workers;
  plan_options.main.calibration_path = o.dir + "/calibration.bin";
  plan_options.main.preview_config.set("voxel_mm", std::max(0.5, o.voxel));
  plan_options.main.fragment_config.set("voxel_mm", o.voxel);
  plan_options.main.marker_recon_config.set("test_noise_px", o.marker_noise);
  if (o.fragment_ms > 0) {
    plan_options.main.fragment_config.set("max_duration_ms",
                                          static_cast<std::int64_t>(o.fragment_ms));
  }
  if (o.fragment_overlap >= 0) {
    plan_options.main.fragment_config.set("min_marker_overlap", o.fragment_overlap);
  }
  plan_options.finalize.bundle_adjust_config.set("solver", o.solver);
  plan_options.finalize.bundle_adjust_config.set("keyframes_final_path",
                                                 o.out + "/keyframes_final.bin");
  FE_ASSIGN_OR_RETURN(const fe::RunPlan plan, fe::scanner::build_scan_plan(registry, plan_options));
  std::error_code copy_error;
  std::filesystem::copy_file(o.dir + "/calibration.bin", o.out + "/calibration.bin",
                             std::filesystem::copy_options::overwrite_existing, copy_error);
  if (copy_error) {
    return fe::internal_error("copying calibration.bin: " + copy_error.message());
  }

  const auto t0 = std::chrono::steady_clock::now();
  FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::Run> run, engine->start_run(plan, {}));
  FE_ASSIGN_OR_RETURN(const fe::PlanRunResult result, run->wait());
  const double total_s = seconds_since(t0);
  std::cout << "laser_scan: " << fe::run_outcome_name(result.outcome) << " in " << std::fixed
            << std::setprecision(2) << total_s << " s (Main "
            << phase_seconds(result, fe::PhaseKind::Main) << " s, Finalize "
            << phase_seconds(result, fe::PhaseKind::Finalize) << " s)\n";
  if (result.outcome != fe::RunOutcome::Succeeded) {
    return result.status;
  }
  std::cout << "Main artifacts:\n";
  print_artifacts(*result.phase(fe::PhaseKind::Main));
  std::cout << "Finalize artifacts:\n";
  const fe::PhaseResult& finalize = *result.phase(fe::PhaseKind::Finalize);
  print_artifacts(finalize);
  FE_RETURN_IF_ERROR(copy_artifacts(result, o.out));
  for (long long i = 0; i < o.reruns; ++i) {
    FE_RETURN_IF_ERROR(rerun_finalize(*engine, *run, finalize, i + 1));
  }
  FE_ASSIGN_OR_RETURN(const std::vector<std::uint8_t> report,
                      fe::scanner::read_file(o.out + "/report.json"));
  std::cout << std::string(report.begin(), report.end()) << "peak RSS " << peak_rss_mib()
            << " MiB\n";
  return {};
}

fe::Status finalize_mode(const Options& o) {
  fe::NodeRegistry registry;
  FE_RETURN_IF_ERROR(fe::scanner::register_all(registry));
  FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::Engine> engine, fe::Engine::create());
  const std::string prefix = o.out + "/" + (o.prefix_set ? o.prefix : "standalone_");
  fe::scanner::FinalizeGraphOptions options;
  options.bundle_adjust_config.set("marker_map_path", o.out + "/marker_map.bin");
  options.bundle_adjust_config.set("marker_obs_path", o.out + "/marker_obs.bin");
  options.bundle_adjust_config.set("store_path", o.out + "/fragment_store.bin");
  options.bundle_adjust_config.set("calibration_path", o.out + "/calibration.bin");
  options.bundle_adjust_config.set("solver", o.solver);
  options.bundle_adjust_config.set("marker_map_final_path", prefix + "marker_map_final.bin");
  options.bundle_adjust_config.set("keyframes_final_path", prefix + "keyframes_final.bin");
  options.merge_config.set("store_path", o.out + "/fragment_store.bin");
  options.merge_config.set("work_dir", o.out);
  if (o.tile_voxels >= 0) {
    options.merge_config.set("tile_voxels", static_cast<std::int64_t>(o.tile_voxels));
  }
  if (o.tile_points >= 0) {
    options.mesher_config.set("tile_points", static_cast<std::int64_t>(o.tile_points));
  }
  if (o.outputs != 0) {
    options.outlier_config.set("path", prefix + "final_cloud.ply");
    options.mesher_config.set("path", prefix + "final_mesh.ply");
  }
  if (o.filter == 0) {
    options.outlier_config.set("min_component_fraction", 0.0);
    options.outlier_config.set("min_component_voxels", std::int64_t{0});
  }
  options.quality_config.set("path", prefix + "report.json");
  FE_ASSIGN_OR_RETURN(const fe::GraphRevision graph,
                      fe::scanner::build_finalize_graph(registry, options));
  FE_ASSIGN_OR_RETURN(std::unique_ptr<fe::GraphInstance> instance, engine->instantiate(graph));
  const auto t0 = std::chrono::steady_clock::now();
  fe::RunOptions run_options;
  run_options.mode = fe::RunMode::FiniteBatch;
  FE_ASSIGN_OR_RETURN(const fe::RunResult run, instance->run_finite_batch(std::move(run_options)));
  FE_RETURN_IF_ERROR(run.status);
  std::cout << std::fixed << std::setprecision(2) << "finalize (standalone): " << seconds_since(t0)
            << " s, peak RSS " << peak_rss_mib() << " MiB\n";
  FE_ASSIGN_OR_RETURN(const std::vector<std::uint8_t> report,
                      fe::scanner::read_file(prefix + "report.json"));
  std::cout << std::string(report.begin(), report.end());
  for (const fe::NodeMetrics& m : instance->node_metrics()) {
    std::cout << "  " << std::left << std::setw(16) << m.id << std::right << std::setw(10)
              << static_cast<double>(m.latency.max_ns) / 1e6 << " ms max activation, "
              << static_cast<double>(m.latency.total_ns) / 1e6 << " ms busy\n";
  }
  return {};
}

struct Stats {
  std::vector<double> values;

  void add(double v) { values.push_back(v); }
  double rms() const {
    double sum = 0;
    for (const double v : values) {
      sum += v * v;
    }
    return values.empty() ? 0 : std::sqrt(sum / static_cast<double>(values.size()));
  }
  double mean() const {
    double sum = 0;
    for (const double v : values) {
      sum += v;
    }
    return values.empty() ? 0 : sum / static_cast<double>(values.size());
  }
  double quantile(double q) {
    if (values.empty()) {
      return 0;
    }
    std::sort(values.begin(), values.end());
    return values[static_cast<std::size_t>(q * static_cast<double>(values.size() - 1))];
  }
};

// Distances of `points` (world frame) to the mesh in the truth frame.
struct DistanceReport {
  Stats all;
  Stats inliers;
  std::size_t beyond = 0;
  // Beyond 0.5 mm: 0.5-1, 1-5 and more than 5 mm.
  std::array<std::size_t, 3> band{};
};

std::size_t band_of(double d) {
  if (d <= 1.0) {
    return 0;
  }
  return d <= 5.0 ? 1 : 2;
}

DistanceReport distances(const std::vector<fe::scanner::Vec3>& points,
                         const fe::scanner::RigidTransform& truth_from_world,
                         const fe::scanner::MeshDistance& mesh) {
  DistanceReport r;
  for (const fe::scanner::Vec3& p : points) {
    fe::scanner::Vec3 normal;
    const double d = std::min(mesh.distance(truth_from_world.apply(p), normal, 12), kFarMm);
    r.all.add(d);
    if (d > kInlierMm) {
      ++r.beyond;
      ++r.band[band_of(d)];
    } else {
      r.inliers.add(d);
    }
  }
  return r;
}

void print_distances(const char* label, DistanceReport& r) {
  const std::size_t n = r.all.values.size();
  std::cout << "  " << label << ": " << n << " points; all (capped at " << kFarMm << " mm) rms "
            << std::setprecision(4) << r.all.rms() << " p95 " << r.all.quantile(0.95)
            << " mm; within 0.5 mm: rms " << r.inliers.rms() << " p95 " << r.inliers.quantile(0.95)
            << " mm; beyond 0.5 mm " << r.beyond << " (" << std::setprecision(3)
            << 100.0 * static_cast<double>(r.beyond) /
                   static_cast<double>(std::max<std::size_t>(1, n))
            << " %: 0.5-1 mm " << r.band[0] << ", 1-5 mm " << r.band[1] << ", > 5 mm " << r.band[2]
            << "), max " << r.all.quantile(1.0) << " mm\n";
}

// Truth files in the frame directory (0 .. n-1).
std::size_t truth_frame_count(const std::string& dir) {
  std::size_t n = 0;
  while (std::filesystem::exists(fe::scanner::frame_file_name(dir, "truth", n))) {
    ++n;
  }
  return n;
}

fe::Result<fe::scanner::MarkerMapExport> load_map(const std::string& path) {
  FE_ASSIGN_OR_RETURN(const std::vector<std::uint8_t> bytes, fe::scanner::read_file(path));
  return fe::scanner::decode_marker_map(bytes.data(), bytes.size());
}

fe::Result<fe::scanner::MarkerObsExport> load_obs(const std::string& path) {
  FE_ASSIGN_OR_RETURN(const std::vector<std::uint8_t> bytes, fe::scanner::read_file(path));
  return fe::scanner::decode_marker_obs(bytes.data(), bytes.size());
}

// The true rig pose of a replayed frame (the replay loops: frame k is file k mod n).
fe::Result<fe::scanner::RigidTransform> true_pose(const Options& o, std::uint64_t frame,
                                                  std::size_t frame_count) {
  FE_ASSIGN_OR_RETURN(const std::vector<std::uint8_t> bytes,
                      fe::scanner::read_file(fe::scanner::frame_file_name(
                          o.dir, "truth", frame % std::max<std::size_t>(1, frame_count))));
  FE_ASSIGN_OR_RETURN(const fe::scanner::FrameGroundTruth truth,
                      fe::scanner::decode_ground_truth(bytes.data(), bytes.size()));
  return truth.world_from_left;
}

// Translation and rotation (degrees) difference of two poses.
void pose_error(const fe::scanner::RigidTransform& a, const fe::scanner::RigidTransform& b,
                Stats& translation, Stats& rotation) {
  translation.add(fe::scanner::norm(a.translation - b.translation));
  rotation.add(
      fe::scanner::norm(fe::scanner::so3_log(fe::scanner::transpose(a.rotation) * b.rotation)) *
      180.0 / 3.14159265358979323846);
}

// Drift: the keyframe positions after aligning on the keyframes of the first 2 s only (the
// start of the scan holds the world frame), the largest error per tenth of the frames.
fe::Status print_drift(const std::vector<fe::scanner::RigidTransform>& estimates,
                       const std::vector<fe::scanner::RigidTransform>& truths,
                       const std::vector<std::uint64_t>& frames, double fps) {
  constexpr double kAnchorS = 2.0;
  constexpr std::size_t kParts = 10;
  std::vector<fe::scanner::RigidTransform> anchor_estimates;
  std::vector<fe::scanner::RigidTransform> anchor_truths;
  for (std::size_t i = 0; i < estimates.size(); ++i) {
    if (static_cast<double>(frames[i] - frames.front()) <= kAnchorS * fps) {
      anchor_estimates.push_back(estimates[i]);
      anchor_truths.push_back(truths[i]);
    }
  }
  FE_ASSIGN_OR_RETURN(const fe::scanner::RigidTransform anchor,
                      fe::scanner::align_trajectory(anchor_estimates, anchor_truths));
  std::array<double, kParts> part{};
  double worst = 0;
  std::uint64_t worst_frame = 0;
  const auto span = static_cast<double>(frames.back() - frames.front() + 1);
  for (std::size_t i = 0; i < estimates.size(); ++i) {
    const double e = fe::scanner::norm((anchor * estimates[i]).translation - truths[i].translation);
    const auto p =
        std::min(kParts - 1,
                 static_cast<std::size_t>(static_cast<double>(kParts) *
                                          static_cast<double>(frames[i] - frames.front()) / span));
    part[p] = std::max(part[p], e);
    if (e > worst) {
      worst = e;
      worst_frame = frames[i];
    }
  }
  std::cout << std::fixed << std::setprecision(3) << "drift (aligned on the "
            << anchor_estimates.size()
            << " keyframes of the first 2 s): position error max per tenth of the frames";
  for (const double e : part) {
    std::cout << " " << e;
  }
  std::cout << " mm; max " << worst << " mm at frame " << worst_frame << ", last keyframe "
            << fe::scanner::norm((anchor * estimates.back()).translation -
                                 truths.back().translation)
            << " mm\n";
  return {};
}

// World -> truth: the keyframe poses (P keyframes_final.bin, else marker_obs.bin) aligned with
// their true poses; prints the drift and the remaining keyframe pose error.
fe::Result<fe::scanner::RigidTransform> truth_from_world_of(const Options& o,
                                                            std::size_t frame_count) {
  std::string path = o.out + "/" + o.prefix + "keyframes_final.bin";
  if (!std::filesystem::exists(path)) {
    path = o.out + "/marker_obs.bin";
  }
  FE_ASSIGN_OR_RETURN(const fe::scanner::MarkerObsExport obs, load_obs(path));
  std::vector<fe::scanner::RigidTransform> estimates;
  std::vector<fe::scanner::RigidTransform> truths;
  std::vector<std::uint64_t> frames;
  for (const fe::scanner::Keyframe& k : obs.keyframes) {
    FE_ASSIGN_OR_RETURN(const fe::scanner::RigidTransform truth,
                        true_pose(o, k.frame, frame_count));
    estimates.push_back(k.world_from_camera);
    truths.push_back(truth);
    frames.push_back(k.frame);
  }
  if (!estimates.empty()) {
    FE_RETURN_IF_ERROR(print_drift(estimates, truths, frames, o.fps));
  }
  FE_ASSIGN_OR_RETURN(const fe::scanner::RigidTransform truth_from_world,
                      fe::scanner::align_trajectory(estimates, truths));
  Stats translation;
  Stats rotation;
  for (std::size_t i = 0; i < estimates.size(); ++i) {
    pose_error(truth_from_world * estimates[i], truths[i], translation, rotation);
  }
  std::cout << std::fixed << std::setprecision(4) << "aligned on " << estimates.size()
            << " keyframes of " << path << ": position error rms " << translation.rms() << " max "
            << translation.quantile(1.0) << " mm, rotation rms " << rotation.rms() << " max "
            << rotation.quantile(1.0) << " deg\n";
  return truth_from_world;
}

// The true marker nearest to `p` (truth frame) within 3 mm, or nullptr.
const fe::scanner::Marker* true_marker(const fe::scanner::Simulator& sim, fe::scanner::Vec3 p) {
  const fe::scanner::Marker* best = nullptr;
  double best_d = 3.0;
  for (const fe::scanner::Marker& m : sim.markers()) {
    const double d = fe::scanner::norm(m.center - p);
    if (d < best_d) {
      best_d = d;
      best = &m;
    }
  }
  return best;
}

// The error of the confirmed markers of P marker_map_final.bin against the true markers.
fe::Status print_map_error(const Options& o, const fe::scanner::Simulator& sim,
                           const fe::scanner::RigidTransform& truth_from_world) {
  const std::string path = o.out + "/" + o.prefix + "marker_map_final.bin";
  FE_ASSIGN_OR_RETURN(const fe::scanner::MarkerMapExport map, load_map(path));
  Stats error;
  std::size_t confirmed = 0;
  for (const fe::scanner::MapMarker& m : map.markers) {
    if (!m.confirmed) {
      continue;
    }
    ++confirmed;
    const fe::scanner::Vec3 p = truth_from_world.apply(m.position);
    if (const fe::scanner::Marker* t = true_marker(sim, p)) {
      error.add(fe::scanner::norm(p - t->center));
    }
  }
  std::cout << std::setprecision(4) << "  marker map " << path << ": " << error.values.size()
            << " of " << confirmed << " confirmed markers matched, error rms " << error.rms()
            << " max " << error.quantile(1.0) << " mm\n";
  return {};
}

// The reprojection RMS (px) of the true poses and true marker centres on the observations of
// marker_obs.bin (observed side as in scan.bundle_adjust): the floor the bundle adjustment's
// cost would reach if the observation model had no bias.
fe::Status print_truth_reprojection(const Options& o, const fe::scanner::Simulator& sim,
                                    const fe::scanner::RigidTransform& truth_from_world,
                                    std::size_t frame_count) {
  FE_ASSIGN_OR_RETURN(const fe::scanner::MarkerMapExport map, load_map(o.out + "/marker_map.bin"));
  FE_ASSIGN_OR_RETURN(const fe::scanner::MarkerObsExport obs, load_obs(o.out + "/marker_obs.bin"));
  FE_ASSIGN_OR_RETURN(const std::vector<std::uint8_t> cal_bytes,
                      fe::scanner::read_file(o.out + "/calibration.bin"));
  FE_ASSIGN_OR_RETURN(const fe::scanner::StereoCalibration cal,
                      fe::scanner::decode_calibration(cal_bytes.data(), cal_bytes.size()));
  std::unordered_map<std::uint32_t, fe::scanner::Vec3> position;
  for (const fe::scanner::MapMarker& m : map.markers) {
    position.emplace(m.id, m.position);
  }
  Stats px;
  for (const fe::scanner::Keyframe& k : obs.keyframes) {
    FE_ASSIGN_OR_RETURN(const fe::scanner::RigidTransform pose, true_pose(o, k.frame, frame_count));
    for (const fe::scanner::MarkerObservation& ob : k.observations) {
      const auto found = position.find(ob.marker_id);
      const fe::scanner::Marker* t = found == position.end()
                                         ? nullptr
                                         : true_marker(sim, truth_from_world.apply(found->second));
      const std::optional<fe::scanner::StereoPixel> p =
          t == nullptr ? std::nullopt : fe::scanner::project_stereo(cal, pose, t->center);
      if (p) {
        const fe::scanner::StereoPixel seen = fe::scanner::marker_image_centers(cal, ob.marker);
        px.add(fe::scanner::norm(p->left - seen.left));
        px.add(fe::scanner::norm(p->right - seen.right));
      }
    }
  }
  std::cout << std::setprecision(4)
            << "  true poses and markers on the observations: " << px.values.size()
            << " camera observations, reprojection rms " << px.rms() << " px\n";
  return {};
}

// Marker ID -> adjusted position of the markers scan.bundle_adjust adjusted (empty for identity).
fe::Result<std::unordered_map<std::uint32_t, fe::scanner::Vec3>> adjusted_markers(
    const Options& o, const fe::scanner::MarkerMapExport& map,
    const fe::scanner::MarkerObsExport& obs) {
  std::unordered_map<std::uint32_t, fe::scanner::Vec3> adjusted;
  if (o.solver != "lm") {
    return adjusted;
  }
  FE_ASSIGN_OR_RETURN(const fe::scanner::MarkerMapExport final_map,
                      load_map(o.out + "/" + o.prefix + "marker_map_final.bin"));
  FE_ASSIGN_OR_RETURN(const std::vector<std::uint8_t> cal_bytes,
                      fe::scanner::read_file(o.out + "/calibration.bin"));
  FE_ASSIGN_OR_RETURN(const fe::scanner::StereoCalibration cal,
                      fe::scanner::decode_calibration(cal_bytes.data(), cal_bytes.size()));
  FE_ASSIGN_OR_RETURN(const fe::scanner::BaInput in, fe::scanner::build_ba_input(cal, map, obs));
  for (const std::uint32_t i : in.map_index) {
    adjusted.emplace(final_map.markers[i].id, final_map.markers[i].position);
  }
  return adjusted;
}

struct FragmentErrors {
  Stats marker;
  Stats fragment_rms;
  Stats to_adjusted_t;
  Stats to_adjusted_r;
  Stats to_truth_t;
  Stats to_truth_r;
  std::size_t fragments = 0;
  std::size_t fitted = 0;
  // Frames spanned and markers per fragment; frames fused; the fragments with frames that
  // were not fused (lost) inside their span.
  Stats span;
  Stats markers;
  std::uint64_t fused = 0;
  std::string gaps;
};

// The frames a fragment spans, its markers, its frames fused and the lost frames inside it.
void add_fragment_shape(const fe::scanner::Fragment& fragment, FragmentErrors& err) {
  const std::uint64_t span = fragment.last_frame - fragment.first_frame + 1;
  const std::uint32_t frames = fragment.frames;
  err.span.add(static_cast<double>(span));
  err.markers.add(static_cast<double>(fragment.markers.size()));
  err.fused += frames;
  if (frames < span) {
    err.gaps += " " + std::to_string(fragment.first_frame) + "-" +
                std::to_string(fragment.last_frame) + " (" + std::to_string(span - frames) + ")";
  }
}

// A fragment's markers moved by truth_from_fragment against the true markers.
void add_marker_errors(const fe::scanner::Simulator& sim,
                       const fe::scanner::RigidTransform& truth_from_fragment,
                       const std::vector<fe::scanner::FragmentMarker>& markers,
                       FragmentErrors& err) {
  Stats own;
  for (const fe::scanner::FragmentMarker& m : markers) {
    const fe::scanner::Vec3 p = truth_from_fragment.apply(m.position);
    if (const fe::scanner::Marker* t = true_marker(sim, p)) {
      err.marker.add(fe::scanner::norm(p - t->center));
      own.add(fe::scanner::norm(p - t->center));
    }
  }
  err.fragment_rms.add(own.rms());
}

// The poses of the keyframes inside fragment `e`: tracking pose moved by the correction
// against the adjusted and the true pose.
fe::Status add_keyframe_errors(
    const Options& o, const fe::scanner::FragmentIndexEntry& e,
    const fe::scanner::RigidTransform& correction,
    const std::array<const fe::scanner::MarkerObsExport*, 2>& tracked_adjusted,
    const fe::scanner::RigidTransform& truth_from_world, std::size_t frame_count,
    FragmentErrors& err) {
  const fe::scanner::MarkerObsExport& obs = *tracked_adjusted[0];
  const fe::scanner::MarkerObsExport& adjusted = *tracked_adjusted[1];
  for (std::size_t k = 0; k < obs.keyframes.size(); ++k) {
    const std::uint64_t frame = obs.keyframes[k].frame;
    if (frame < e.first_frame || frame > e.last_frame) {
      continue;
    }
    const fe::scanner::RigidTransform corrected = correction * obs.keyframes[k].world_from_camera;
    pose_error(corrected, adjusted.keyframes[k].world_from_camera, err.to_adjusted_t,
               err.to_adjusted_r);
    FE_ASSIGN_OR_RETURN(const fe::scanner::RigidTransform truth, true_pose(o, frame, frame_count));
    pose_error(truth_from_world * corrected, truth, err.to_truth_t, err.to_truth_r);
  }
  return {};
}

// Fragment approximation: each final-epoch fragment's markers moved by its correction (identity,
// or recomputed as scan.bundle_adjust does) against the true markers; and at the keyframes
// inside a fragment, the corrected tracking pose against the adjusted and the true pose.
fe::Status print_fragment_error(const Options& o, const fe::scanner::Simulator& sim,
                                const fe::scanner::RigidTransform& truth_from_world,
                                std::size_t frame_count) {
  FE_ASSIGN_OR_RETURN(const fe::scanner::MarkerMapExport map, load_map(o.out + "/marker_map.bin"));
  FE_ASSIGN_OR_RETURN(const fe::scanner::MarkerObsExport obs, load_obs(o.out + "/marker_obs.bin"));
  std::string kf_path = o.out + "/" + o.prefix + "keyframes_final.bin";
  if (!std::filesystem::exists(kf_path)) {
    kf_path = o.out + "/marker_obs.bin";
  }
  FE_ASSIGN_OR_RETURN(const fe::scanner::MarkerObsExport adjusted_obs, load_obs(kf_path));
  FE_ASSIGN_OR_RETURN(const fe::scanner::FragmentStoreReader store,
                      fe::scanner::FragmentStoreReader::open(o.out + "/fragment_store.bin"));
  FE_ASSIGN_OR_RETURN(const auto adjusted, adjusted_markers(o, map, obs));
  const auto lookup = [&adjusted](std::uint32_t id) -> const fe::scanner::Vec3* {
    const auto found = adjusted.find(id);
    return found == adjusted.end() ? nullptr : &found->second;
  };
  FragmentErrors err;
  for (std::size_t i = 0; i < store.index().size(); ++i) {
    const fe::scanner::FragmentIndexEntry& e = store.index()[i];
    if (e.world_epoch != map.world_epoch) {
      continue;
    }
    ++err.fragments;
    FE_ASSIGN_OR_RETURN(const std::vector<fe::scanner::FragmentMarker> markers, store.markers(i));
    FE_ASSIGN_OR_RETURN(const fe::scanner::Fragment fragment, store.fragment(i));
    add_fragment_shape(fragment, err);
    const fe::scanner::FragmentFit fit = o.solver == "lm"
                                             ? fe::scanner::fit_fragment_correction(markers, lookup)
                                             : fe::scanner::FragmentFit{};
    err.fitted += fit.fitted ? 1 : 0;
    add_marker_errors(sim, truth_from_world * fit.corrected_from_world, markers, err);
    FE_RETURN_IF_ERROR(add_keyframe_errors(o, e, fit.corrected_from_world, {&obs, &adjusted_obs},
                                           truth_from_world, frame_count, err));
  }
  std::cout << std::setprecision(4) << "  fragments (" << o.solver << "): " << err.fragments << ", "
            << err.fitted << " fitted; corrected fragment markers vs truth rms " << err.marker.rms()
            << " max " << err.marker.quantile(1.0) << " mm, worst fragment rms "
            << err.fragment_rms.quantile(1.0) << " mm; frames spanned mean " << err.span.mean()
            << " min " << err.span.quantile(0) << " max " << err.span.quantile(1.0)
            << ", markers per fragment mean " << err.markers.mean() << " min "
            << err.markers.quantile(0) << "; " << err.fused
            << " frames fused, lost inside:" << (err.gaps.empty() ? " none" : err.gaps) << "\n"
            << "  keyframes inside fragments (" << err.to_truth_t.values.size()
            << "): corrected tracking pose vs adjusted pose: position rms "
            << err.to_adjusted_t.rms() << " max " << err.to_adjusted_t.quantile(1.0)
            << " mm, rotation max " << err.to_adjusted_r.quantile(1.0)
            << " deg; vs truth: position rms " << err.to_truth_t.rms() << " max "
            << err.to_truth_t.quantile(1.0) << " mm, rotation max " << err.to_truth_r.quantile(1.0)
            << " deg\n";
  return {};
}

// Coverage and Chamfer over the true laser samples (every 4th point of every frame).
fe::Status print_coverage(const Options& o, std::size_t frame_count,
                          const fe::scanner::TriangleMesh& cloud,
                          const fe::scanner::RigidTransform& truth_from_world,
                          const DistanceReport& cloud_report) {
  fe::scanner::PointLookup lookup(kInlierMm);
  fe::scanner::PointLookup chamfer_lookup(kChamferCapMm);
  for (const fe::scanner::Vec3& p : cloud.vertices) {
    lookup.add(truth_from_world.apply(p));
    chamfer_lookup.add(truth_from_world.apply(p));
  }
  std::size_t samples = 0;
  std::size_t covered = 0;
  Stats truth_to_cloud;
  for (std::size_t i = 0; i < frame_count; ++i) {
    FE_ASSIGN_OR_RETURN(const std::vector<std::uint8_t> bytes,
                        fe::scanner::read_file(fe::scanner::frame_file_name(o.dir, "truth", i)));
    FE_ASSIGN_OR_RETURN(const fe::scanner::FrameGroundTruth truth,
                        fe::scanner::decode_ground_truth(bytes.data(), bytes.size()));
    for (std::size_t k = 0; k < truth.laser_points.size(); k += 4) {
      const fe::scanner::Vec3 p = truth.world_from_left.apply(truth.laser_points[k].point_left);
      ++samples;
      covered += lookup.near(p) ? 1 : 0;
      truth_to_cloud.add(std::min(chamfer_lookup.nearest(p), kChamferCapMm));
    }
  }
  Stats cloud_to_truth;
  for (const double d : cloud_report.all.values) {
    cloud_to_truth.add(std::min(d, kChamferCapMm));
  }
  std::cout << std::setprecision(4) << "  coverage "
            << 100.0 * static_cast<double>(covered) /
                   static_cast<double>(std::max<std::size_t>(1, samples))
            << " % of " << samples << " true laser samples within 0.5 mm of a final point\n"
            << "  Chamfer (distances capped at " << kChamferCapMm << " mm): cloud->truth mean "
            << cloud_to_truth.mean() << ", truth samples->cloud mean " << truth_to_cloud.mean()
            << ", symmetric " << 0.5 * (cloud_to_truth.mean() + truth_to_cloud.mean()) << " mm\n";
  return {};
}

// Edge counts of the mesh: boundary (one triangle) and non-manifold (more than two).
void print_topology(const fe::scanner::TriangleMesh& final_mesh) {
  std::unordered_map<std::uint64_t, int> edges;
  for (const auto& t : final_mesh.triangles) {
    for (int e = 0; e < 3; ++e) {
      const std::uint64_t a = t[static_cast<std::size_t>(e)];
      const std::uint64_t b = t[static_cast<std::size_t>((e + 1) % 3)];
      ++edges[(std::min(a, b) << 32U) | std::max(a, b)];
    }
  }
  std::size_t boundary = 0;
  std::size_t non_manifold = 0;
  for (const auto& [key, count] : edges) {
    boundary += count == 1 ? 1 : 0;
    non_manifold += count > 2 ? 1 : 0;
  }
  std::cout << "  mesh: " << final_mesh.vertices.size() << " vertices, "
            << final_mesh.triangles.size() << " triangles, " << edges.size() << " edges, "
            << boundary << " boundary, " << non_manifold << " non-manifold\n";
}

// Mesh vertices (all and beyond 0.5 mm) by their mesh-edge hops to the boundary: on a boundary
// edge (0), near it (1 to kNearBoundaryHops) and interior. Fringe artifacts of an open scan
// border fall in the first two; `distance` is per vertex, in vertex order.
struct BoundarySplit {
  std::array<std::size_t, 3> vertices{};
  std::array<std::size_t, 3> beyond{};
};
constexpr std::uint32_t kNearBoundaryHops = 2;

BoundarySplit boundary_split(const fe::scanner::TriangleMesh& final_mesh,
                             const std::vector<double>& distance) {
  const std::vector<std::uint32_t> hops = fe::scanner::boundary_hops(final_mesh, kNearBoundaryHops);
  BoundarySplit s;
  for (std::size_t i = 0; i < hops.size() && i < distance.size(); ++i) {
    std::size_t k = 2;
    if (hops[i] <= kNearBoundaryHops) {
      k = hops[i] == 0 ? 0 : 1;
    }
    ++s.vertices[k];
    s.beyond[k] += distance[i] > kInlierMm ? 1 : 0;
  }
  return s;
}

void print_boundary_split(const BoundarySplit& s) {
  std::cout << "  mesh vertices beyond 0.5 mm by edges to the mesh boundary: on it " << s.beyond[0]
            << " of " << s.vertices[0] << ", 1-" << kNearBoundaryHops << " edges " << s.beyond[1]
            << " of " << s.vertices[1] << ", interior " << s.beyond[2] << " of " << s.vertices[2]
            << "\n";
}

fe::Status evaluate_mode(const Options& o) {
  fe::scanner::SimulatorConfig config;
  FE_ASSIGN_OR_RETURN(config.scene, fe::scanner::parse_scene_preset(o.scene));
  config.markers.min_spacing_mm = o.marker_spacing;
  FE_ASSIGN_OR_RETURN(const fe::scanner::Simulator sim, fe::scanner::Simulator::create(config));
  const fe::scanner::MeshDistance mesh(sim.mesh());
  const std::size_t frame_count = truth_frame_count(o.dir);
  FE_ASSIGN_OR_RETURN(const fe::scanner::RigidTransform truth_from_world,
                      truth_from_world_of(o, frame_count));
  FE_RETURN_IF_ERROR(print_map_error(o, sim, truth_from_world));
  FE_RETURN_IF_ERROR(print_truth_reprojection(o, sim, truth_from_world, frame_count));
  FE_RETURN_IF_ERROR(print_fragment_error(o, sim, truth_from_world, frame_count));

  FE_ASSIGN_OR_RETURN(const fe::scanner::TriangleMesh cloud,
                      fe::scanner::load_ply(o.out + "/" + o.prefix + "final_cloud.ply"));
  DistanceReport cloud_report = distances(cloud.vertices, truth_from_world, mesh);
  print_distances("final cloud", cloud_report);
  FE_RETURN_IF_ERROR(print_coverage(o, frame_count, cloud, truth_from_world, cloud_report));

  FE_ASSIGN_OR_RETURN(const fe::scanner::TriangleMesh final_mesh,
                      fe::scanner::load_ply(o.out + "/" + o.prefix + "final_mesh.ply"));
  DistanceReport mesh_report = distances(final_mesh.vertices, truth_from_world, mesh);
  // Before print_distances(), which sorts the distances.
  const BoundarySplit split = boundary_split(final_mesh, mesh_report.all.values);
  print_distances("final mesh vertices", mesh_report);
  print_topology(final_mesh);
  print_boundary_split(split);
  return {};
}

// ---- synth ----

// A deterministic value in [0, 1) of an integer pair.
double hash01(std::int64_t a, std::int64_t b) {
  std::uint64_t h = (static_cast<std::uint64_t>(a) * 0x9E3779B97F4A7C15ULL) ^
                    (static_cast<std::uint64_t>(b) * 0xC2B2AE3D27D4EB4FULL);
  h ^= h >> 31U;
  h *= 0xBF58476D1CE4E5B9ULL;
  h ^= h >> 29U;
  constexpr double kScale = 1.0 / 9007199254740992.0;
  return static_cast<double>(h >> 11U) * kScale;
}

// Voxels [x0, x1) x [y0, y1) of the synthetic surface.
struct SynthPatch {
  std::int64_t x0 = 0;
  std::int64_t x1 = 0;
  std::int64_t y0 = 0;
  std::int64_t y1 = 0;
};

// The fragment covering `patch`.
fe::scanner::Fragment synth_fragment(std::uint32_t id, const SynthPatch& patch, double voxel) {
  constexpr double kPi = 3.14159265358979323846;
  constexpr double kRecordSide = fe::scanner::kRecordBlockSide;
  using Key = std::array<std::int32_t, 3>;
  std::map<std::array<std::int32_t, 3>,
           std::vector<std::pair<std::uint32_t, fe::scanner::FragmentRecord>>>
      blocks;
  const fe::scanner::Vec3 view{0, 0, 1};
  for (std::int64_t iy = patch.y0; iy < patch.y1; ++iy) {
    for (std::int64_t ix = patch.x0; ix < patch.x1; ++ix) {
      const double x = (static_cast<double>(ix) + 0.3 + (0.4 * hash01(ix, iy))) * voxel;
      const double y = (static_cast<double>(iy) + 0.3 + (0.4 * hash01(iy, ix))) * voxel;
      const double z = 300 + (8 * std::sin(2 * kPi * x / 120) * std::sin(2 * kPi * y / 90));
      const fe::scanner::Vec3 p{x, y, z};
      const Key coord = {static_cast<std::int32_t>(std::floor(x / (kRecordSide * voxel))),
                         static_cast<std::int32_t>(std::floor(y / (kRecordSide * voxel))),
                         static_cast<std::int32_t>(std::floor(z / (kRecordSide * voxel)))};
      const fe::scanner::FragmentRecord r =
          fe::scanner::make_record(p, view, 2 + std::floor(3 * hash01(ix + 7, iy)), coord, voxel);
      const auto local = static_cast<std::uint32_t>(r.offset[0] / 4096U) +
                         (16U * static_cast<std::uint32_t>(r.offset[1] / 4096U)) +
                         (256U * static_cast<std::uint32_t>(r.offset[2] / 4096U));
      blocks[{coord[2], coord[1], coord[0]}].emplace_back(local, r);
    }
  }
  fe::scanner::Fragment f;
  f.id = id;
  f.first_frame = id;
  f.last_frame = id;
  f.frames = 1;
  f.voxel_mm = voxel;
  for (auto& [zyx, records] : blocks) {
    std::stable_sort(records.begin(), records.end(),
                     [](const auto& a, const auto& b) { return a.first < b.first; });
    fe::scanner::FragmentBlock b;
    b.coord = {zyx[2], zyx[1], zyx[0]};
    for (const auto& r : records) {
      b.records.push_back(r.second);
    }
    f.blocks.push_back(std::move(b));
  }
  return f;
}

fe::Status synth_mode(const Options& o) {
  constexpr std::int64_t kPatch = 512;
  constexpr std::int64_t kOverlap = 64;
  std::error_code error;
  std::filesystem::create_directories(o.out, error);
  const auto side = static_cast<std::int64_t>(std::ceil(std::sqrt(static_cast<double>(o.points))));
  const std::int64_t patches = (side + kPatch - 1) / kPatch;
  fe::scanner::FragmentStoreWriter store;
  FE_RETURN_IF_ERROR(store.open(o.out + "/fragment_store.bin"));
  std::uint64_t records = 0;
  std::uint32_t id = 0;
  for (std::int64_t py = 0; py < patches; ++py) {
    for (std::int64_t px = 0; px < patches; ++px) {
      const SynthPatch patch{std::max<std::int64_t>(0, (px * kPatch) - kOverlap),
                             std::min(side, ((px + 1) * kPatch) + kOverlap),
                             std::max<std::int64_t>(0, (py * kPatch) - kOverlap),
                             std::min(side, ((py + 1) * kPatch) + kOverlap)};
      const fe::scanner::Fragment f = synth_fragment(id++, patch, o.voxel);
      records += f.record_count();
      const std::vector<std::uint8_t> bytes = fe::scanner::encode_fragment(f);
      FE_RETURN_IF_ERROR(store.append(bytes.data(), bytes.size()));
    }
  }
  FE_RETURN_IF_ERROR(store.finish());
  FE_RETURN_IF_ERROR(
      fe::scanner::write_file(o.out + "/marker_map.bin", fe::scanner::encode_marker_map({})));
  FE_RETURN_IF_ERROR(
      fe::scanner::write_file(o.out + "/marker_obs.bin", fe::scanner::encode_marker_obs({})));
  std::cout << "synth: " << side << " x " << side << " voxels of " << o.voxel << " mm, " << id
            << " fragments, " << records << " records, store " << store.bytes() << " B\n";
  return {};
}

}  // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): an allocation failure may terminate the tool.
int main(int argc, char** argv) {
  Options o;
  if (!parse_args(argc, argv, o)) {
    usage();
    return kUsageError;
  }
  fe::Status status;
  if (o.mode == "run") {
    status = run_mode(o);
  } else if (o.mode == "finalize") {
    status = finalize_mode(o);
  } else if (o.mode == "synth") {
    status = synth_mode(o);
  } else {
    status = evaluate_mode(o);
  }
  return status.ok() ? 0 : fail(status);
}
