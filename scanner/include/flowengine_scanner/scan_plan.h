// The Finalize graph (design §3) and the laser_scan Run Plan.
//
//   bundle_adjust ─report──────────────────────────────────────────────┐
//          └──correction─► fragment_merge ─cloud─► outlier_filter ─stats┼─► quality
//                                                       └─cloud─► mesher ─stats┘
//
// Every edge is Block with FinalizeGraphOptions::edge_capacity packets.
//
// laser_scan:
//   Main      ContinuousStream, PhaseOptions::freeze; the Main graph with fragments and
//             without graph outputs (flowengine_scanner/main_graph.h). It ends when the
//             source ends (frame replay) or with Run::stop_phase() (a live scan). The freeze
//             exports the File artifacts marker_map and marker_obs (scan.tracking) and
//             fragment_store (scan.fragment_store).
//   Finalize  FiniteBatch; binds those three artifacts and publishes the File artifacts
//             marker_map_final (bundle_adjust), final_cloud (outlier_filter, binary PLY),
//             final_mesh (mesher, binary PLY) and report (quality, report.json). The phase
//             commits them together (FR-FINAL-007).
// No Prepare or Cleanup phase: the rig is calibrated outside the plan (calibration_path).
//
// Engine::rerun_phase(run, PhaseKind::Finalize, {}) reruns Finalize alone from the frozen Main
// artifacts; every Finalize node is deterministic, so the rerun's artifacts are byte-identical.
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include "flowengine/artifact.h"
#include "flowengine/config.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "flowengine_scanner/main_graph.h"

namespace fe::scanner {

inline constexpr std::string_view kFinalizeBundleAdjustNode = "bundle_adjust";
inline constexpr std::string_view kFinalizeMergeNode = "fragment_merge";
inline constexpr std::string_view kFinalizeOutlierNode = "outlier_filter";
inline constexpr std::string_view kFinalizeMesherNode = "mesher";
inline constexpr std::string_view kFinalizeQualityNode = "quality";

struct FinalizeGraphOptions {
  std::string name = "scan_finalize";
  // Parameters of the five nodes.
  ParamSet bundle_adjust_config;
  ParamSet merge_config;
  ParamSet outlier_config;
  ParamSet mesher_config;
  ParamSet quality_config;
  // NodeOptions::activation_timeout_ns of bundle_adjust (> 0; FailRun): bounds one
  // activation, the first one holds the whole solve. 30 min, the design's bound for the
  // solve: a 3 h scan (10800 keyframes at the measured ~1 keyframe/s, 2000 markers, 476k
  // observations; fe_scan_bench --ba-keyframes) solves in 35 s, so the bound only catches a
  // solve that does not end.
  std::int64_t bundle_adjust_timeout_ns = 1'800'000'000'000;
  std::size_t edge_capacity = 2;
};

Result<GraphRevision> build_finalize_graph(const NodeRegistry& registry,
                                           const FinalizeGraphOptions& options);

// The declaration of a laser_scan artifact (type "scan.<name>", schema 1, File, required).
ArtifactDecl scan_artifact_decl(std::string_view name);

struct ScanPlanOptions {
  std::string name = "laser_scan";
  // `fragments` is set and `outputs` cleared by build_scan_plan().
  MainGraphOptions main;
  FinalizeGraphOptions finalize;
  // PhaseOptions::timeout_ns of Finalize (0 = none).
  std::int64_t finalize_timeout_ns = 0;
};

Result<RunPlan> build_scan_plan(const NodeRegistry& registry, const ScanPlanOptions& options);

// The laser_scan plan around given graphs (a Main graph whose participants export marker_map,
// marker_obs and fragment_store; a Finalize graph that publishes the four Finalize artifacts),
// e.g. a replacement Finalize graph for Engine::rerun_phase.
Result<RunPlan> scan_plan_from_graphs(std::string name, GraphRevision main, GraphRevision finalize,
                                      std::int64_t finalize_timeout_ns = 0);

}  // namespace fe::scanner
