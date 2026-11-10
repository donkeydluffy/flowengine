#include "flowengine_scanner/scan_plan.h"

#include <string>
#include <string_view>
#include <utility>

#include "flowengine/artifact.h"
#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "flowengine_scanner/main_graph.h"
#include "flowengine_scanner/nodes.h"

namespace fe::scanner {

Result<GraphRevision> build_finalize_graph(const NodeRegistry& registry,
                                           const FinalizeGraphOptions& options) {
  if (options.edge_capacity < 1) {
    return invalid_argument_error("finalize graph: edge_capacity must be at least 1");
  }
  if (options.bundle_adjust_timeout_ns <= 0) {
    return invalid_argument_error("finalize graph: bundle_adjust_timeout_ns must be positive");
  }
  const auto id = [](std::string_view s) { return std::string(s); };
  NodeOptions ba;
  ba.config = options.bundle_adjust_config;
  ba.activation_timeout_ns = options.bundle_adjust_timeout_ns;
  ba.activation_timeout_policy = ActivationTimeoutPolicy::FailRun;
  NodeOptions merge;
  merge.config = options.merge_config;
  NodeOptions outliers;
  outliers.config = options.outlier_config;
  NodeOptions mesher;
  mesher.config = options.mesher_config;
  NodeOptions quality;
  quality.config = options.quality_config;
  const EdgeOptions block = EdgeOptions::with_policy(QueueFullPolicy::Block, options.edge_capacity);
  GraphBuilder builder(options.name, registry);
  builder.add_node(id(kFinalizeBundleAdjustNode), id(kBundleAdjustType), ba)
      .add_node(id(kFinalizeMergeNode), id(kFragmentMergeType), merge)
      .add_node(id(kFinalizeOutlierNode), id(kOutlierFilterType), outliers)
      .add_node(id(kFinalizeMesherNode), id(kMesherType), mesher)
      .add_node(id(kFinalizeQualityNode), id(kQualityType), quality)
      .connect({id(kFinalizeBundleAdjustNode), "correction"},
               {id(kFinalizeMergeNode), "correction"}, block)
      .connect({id(kFinalizeBundleAdjustNode), "report"}, {id(kFinalizeQualityNode), "ba_report"},
               block)
      .connect({id(kFinalizeMergeNode), "cloud"}, {id(kFinalizeOutlierNode), "cloud"}, block)
      .connect({id(kFinalizeOutlierNode), "cloud"}, {id(kFinalizeMesherNode), "cloud"}, block)
      .connect({id(kFinalizeOutlierNode), "stats"}, {id(kFinalizeQualityNode), "cloud_stats"},
               block)
      .connect({id(kFinalizeMesherNode), "stats"}, {id(kFinalizeQualityNode), "mesh_stats"}, block);
  return builder.build();
}

ArtifactDecl scan_artifact_decl(std::string_view name) {
  ArtifactDecl decl;
  decl.name = std::string(name);
  decl.type = "scan." + std::string(name);
  decl.schema_version = 1;
  decl.storage = StorageDomain::File;
  decl.required = true;
  return decl;
}

Result<RunPlan> build_scan_plan(const NodeRegistry& registry, const ScanPlanOptions& options) {
  MainGraphOptions main_options = options.main;
  main_options.fragments = true;
  main_options.outputs = false;
  FE_ASSIGN_OR_RETURN(GraphRevision main, build_main_graph(registry, main_options));
  // bundle_adjust uses the reconstruction nodes' calibration unless told otherwise.
  FinalizeGraphOptions finalize_options = options.finalize;
  if (!finalize_options.bundle_adjust_config.contains("calibration_path") &&
      !options.main.calibration_path.empty()) {
    finalize_options.bundle_adjust_config.set("calibration_path", options.main.calibration_path);
  }
  FE_ASSIGN_OR_RETURN(GraphRevision finalize, build_finalize_graph(registry, finalize_options));
  return scan_plan_from_graphs(options.name, std::move(main), std::move(finalize),
                               options.finalize_timeout_ns);
}

Result<RunPlan> scan_plan_from_graphs(std::string name, GraphRevision main, GraphRevision finalize,
                                      std::int64_t finalize_timeout_ns) {
  PhaseOptions main_phase;
  main_phase.mode = RunMode::ContinuousStream;
  main_phase.freeze = true;
  main_phase.repeatable = false;
  for (const std::string_view artifact :
       {kMarkerMapArtifact, kMarkerObsArtifact, kFragmentStoreArtifact}) {
    main_phase.artifacts.push_back(scan_artifact_decl(artifact));
  }
  PhaseOptions finalize_phase;
  finalize_phase.mode = RunMode::FiniteBatch;
  finalize_phase.timeout_ns = finalize_timeout_ns;
  for (const std::string_view artifact :
       {kMarkerMapFinalArtifact, kFinalCloudArtifact, kFinalMeshArtifact, kReportArtifact}) {
    finalize_phase.artifacts.push_back(scan_artifact_decl(artifact));
  }
  // The scratch files of the merge, the filter and the mesher go next to this artifact's
  // temporary path; it is never published.
  ArtifactDecl work = scan_artifact_decl(kFinalizeWorkArtifact);
  work.required = false;
  finalize_phase.artifacts.push_back(std::move(work));
  RunPlanBuilder builder(std::move(name));
  builder.set_phase(PhaseKind::Main, std::move(main), main_phase)
      .set_phase(PhaseKind::Finalize, std::move(finalize), finalize_phase);
  for (const std::string_view artifact :
       {kMarkerMapArtifact, kMarkerObsArtifact, kFragmentStoreArtifact}) {
    builder.add_binding(PhaseBinding::artifact(PhaseKind::Main, std::string(artifact),
                                               PhaseKind::Finalize, std::string(artifact),
                                               scan_artifact_decl(artifact)));
  }
  return builder.build();
}

}  // namespace fe::scanner
