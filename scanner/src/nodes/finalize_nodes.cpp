// The Finalize nodes (flowengine_scanner/nodes.h): scan.bundle_adjust, scan.fragment_merge,
// scan.outlier_filter, scan.mesher and scan.quality.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <initializer_list>
#include <iomanip>
#include <locale>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/phase_context.h"
#include "flowengine/status.h"

#include "../io/file_stream.h"
#include "flowengine_scanner/bundle_adjust.h"
#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/finalize.h"
#include "flowengine_scanner/fragments.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/preview.h"
#include "flowengine_scanner/tracking.h"
#include "node_support.h"

namespace fe::scanner::detail {
namespace {

const std::uint8_t* bytes_of(const BufferView& view) {
  return reinterpret_cast<const std::uint8_t*>(view.data());  // NOLINT(*-reinterpret-cast)
}

std::uint64_t steady_ns() {
  return static_cast<std::uint64_t>(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                        std::chrono::steady_clock::now().time_since_epoch())
                                        .count());
}

Status cancelled_status(std::string_view node) {
  return {StatusCode::Cancelled, std::string(node) + ": cancelled"};
}

// The file of artifact `name` bound to the phase, else the file `fallback`; `what` names the
// source in errors. FailedPrecondition when neither is available.
struct InputFile {
  std::string path;
  std::string source;
};

Result<InputFile> input_file(const LifecycleContext& ctx, std::string_view name,
                             const std::string& fallback) {
  const PhaseContext phase = ctx.phase();
  const Artifact artifact = phase.valid() ? phase.input_artifact(name) : Artifact();
  if (artifact.valid()) {
    if (artifact.info().storage != StorageDomain::File) {
      return invalid_argument_error("artifact \"" + std::string(name) +
                                    "\" must be a file artifact");
    }
    return InputFile{artifact.info().uri,
                     "artifact \"" + std::string(name) + "\" (" + artifact.info().uri + ")"};
  }
  if (!fallback.empty()) {
    return InputFile{fallback, std::string(name) + " file " + fallback};
  }
  return failed_precondition_error("no " + std::string(name) + ": bind a \"" + std::string(name) +
                                   "\" artifact to the phase or set the path parameter");
}

Status prefixed(const Status& status, const std::string& prefix) {
  return status.ok() ? status
                     : Status(status.code(), prefix + ": " + std::string(status.message()));
}

// Writes declared file artifact `name` with `write` (nothing when the phase does not
// declare it), and to `path` when set.
template <typename Write>
Status publish_with(PhaseContext phase, std::string_view name, const std::string& path,
                    const Write& write) {
  if (phase.valid()) {
    Result<std::string> temp = phase.create_file_artifact(name);
    if (temp.ok()) {
      FE_RETURN_IF_ERROR(write(*temp));
      FE_RETURN_IF_ERROR(phase.publish_file_artifact(name));
    } else if (temp.status().code() != StatusCode::NotFound) {
      return temp.status();
    }
  }
  if (!path.empty()) {
    FE_RETURN_IF_ERROR(write(path));
  }
  return {};
}

// publish_with() for a file holding `bytes`.
Status publish_bytes(PhaseContext phase, std::string_view name, const std::string& path,
                     const std::vector<std::uint8_t>& bytes) {
  return publish_with(phase, name, path,
                      [&bytes](const std::string& file) { return write_file(file, bytes); });
}

// A packet with one payload holding `bytes`, in a buffer of exactly that size.
Result<Packet> exact_packet(std::string_view name, const std::vector<std::uint8_t>& bytes) {
  BufferPoolOptions options;
  options.name = std::string(name);
  options.size_classes.push_back(SizeClassOptions{std::max<std::size_t>(bytes.size(), 1), 1, 0});
  FE_ASSIGN_OR_RETURN(BufferPool pool, BufferPool::create(std::move(options)));
  FE_ASSIGN_OR_RETURN(WritableLease lease, pool.acquire(bytes.size()));
  std::memcpy(lease.data(), bytes.data(), bytes.size());
  Packet packet;
  FE_RETURN_IF_ERROR(packet.add_payload(BufferView(std::move(lease).publish())));
  return packet;
}

struct IntEntry {
  std::string_view key;
  std::uint64_t value = 0;
};

// Sets each entry as an Int.
Status set_ints(Metadata& m, std::initializer_list<IntEntry> entries) {
  for (const IntEntry& e : entries) {
    FE_RETURN_IF_ERROR(m.set_int(e.key, static_cast<std::int64_t>(e.value)));
  }
  return {};
}

Status set_entry(Metadata& to, const std::string& key, const MetadataValue& value) {
  if (const auto* i = std::get_if<std::int64_t>(&value)) {
    return to.set_int(key, *i);
  }
  if (const auto* d = std::get_if<double>(&value)) {
    return to.set_double(key, *d);
  }
  if (const auto* b = std::get_if<bool>(&value)) {
    return to.set_bool(key, *b);
  }
  return to.set_string(key, std::get<std::string>(value));
}

Status copy_metadata(const Metadata& from, Metadata& to) {
  for (const auto& [key, value] : from.entries()) {
    FE_RETURN_IF_ERROR(set_entry(to, key, value));
  }
  return {};
}

// ---- scan.bundle_adjust ----

constexpr std::string_view kSolverLm = "lm";
constexpr std::string_view kSolverIdentity = "identity";
constexpr double kDefaultMinSpreadMm = 5.0;

class BundleAdjustNode final : public Node {
 public:
  static NodeDescriptor descriptor() {
    const BaOptions defaults;
    NodeDescriptor d;
    d.type_id = std::string(kBundleAdjustType);
    d.display_name = "Bundle adjustment";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p5b";
    d.concurrency = Concurrency::instance_serial();
    d.state = StateKind::Stateless;
    d.outputs.push_back(PortDescriptor::of("report", std::string(kBundleReportDataType)));
    d.outputs.push_back(PortDescriptor::of("correction", std::string(kFragmentCorrectionDataType)));
    d.params.push_back(string_param("marker_map_path", "", ParamCategory::Run,
                                    "marker_map file used when no artifact is bound."));
    d.params.push_back(string_param("marker_obs_path", "", ParamCategory::Run,
                                    "marker_obs file used when no artifact is bound."));
    d.params.push_back(string_param("store_path", "", ParamCategory::Run,
                                    "Fragment store used when no artifact is bound."));
    d.params.push_back(string_param("marker_map_final_path", "", ParamCategory::Run,
                                    "Also write marker_map_final here (optional)."));
    d.params.push_back(string_param("keyframes_final_path", "", ParamCategory::Run,
                                    "Write the adjusted keyframe poses here (marker_obs "
                                    "format; optional, for evaluation)."));
    d.params.push_back(calibration_path_param());
    d.params.push_back(enum_param("solver", {std::string(kSolverLm), std::string(kSolverIdentity)},
                                  std::string(kSolverLm), ParamCategory::Run,
                                  "lm: bundle adjustment and Kabsch corrections; identity: the "
                                  "map unchanged and identity corrections (for comparison)."));
    d.params.push_back(int_param("max_iterations",
                                 static_cast<std::int64_t>(defaults.max_iterations), {0, 1000},
                                 ParamCategory::Run, "Levenberg-Marquardt iterations."));
    d.params.push_back(double_param("huber_px", defaults.huber_px, {1e-3, 100}, ParamCategory::Run,
                                    "Huber threshold of a camera's reprojection error (px)."));
    d.params.push_back(double_param("min_spread_mm", kDefaultMinSpreadMm, {0, 1000},
                                    ParamCategory::Run,
                                    "A fragment whose adjusted markers spread less than this "
                                    "across their best line keeps the identity."));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    map_path_ = value_or<std::string>(config.values, "marker_map_path", "");
    obs_path_ = value_or<std::string>(config.values, "marker_obs_path", "");
    store_path_ = value_or<std::string>(config.values, "store_path", "");
    final_path_ = value_or<std::string>(config.values, "marker_map_final_path", "");
    keyframes_path_ = value_or<std::string>(config.values, "keyframes_final_path", "");
    calibration_path_ = value_or<std::string>(config.values, "calibration_path", "");
    identity_ =
        value_or<std::string>(config.values, "solver", std::string(kSolverLm)) == kSolverIdentity;
    options_.max_iterations = static_cast<std::size_t>(value_or<std::int64_t>(
        config.values, "max_iterations", static_cast<std::int64_t>(options_.max_iterations)));
    options_.huber_px = value_or<double>(config.values, "huber_px", options_.huber_px);
    min_spread_mm_ = value_or<double>(config.values, "min_spread_mm", kDefaultMinSpreadMm);
    return validate_ba_options(options_);
  }

  // Reads and checks the frozen tracking state, the store's index and (lm) the calibration.
  Status prepare(LifecycleContext& ctx) override {
    FE_ASSIGN_OR_RETURN(const InputFile map, input_file(ctx, kMarkerMapArtifact, map_path_));
    FE_ASSIGN_OR_RETURN(const InputFile obs, input_file(ctx, kMarkerObsArtifact, obs_path_));
    FE_ASSIGN_OR_RETURN(const InputFile store,
                        input_file(ctx, kFragmentStoreArtifact, store_path_));
    Result<std::vector<std::uint8_t>> map_bytes = read_file(map.path);
    FE_RETURN_IF_ERROR(prefixed(map_bytes.status(), "bundle_adjust: " + map.source));
    Result<MarkerMapExport> decoded_map = decode_marker_map(map_bytes->data(), map_bytes->size());
    FE_RETURN_IF_ERROR(prefixed(decoded_map.status(), "bundle_adjust: " + map.source));
    Result<std::vector<std::uint8_t>> obs_bytes = read_file(obs.path);
    FE_RETURN_IF_ERROR(prefixed(obs_bytes.status(), "bundle_adjust: " + obs.source));
    Result<MarkerObsExport> decoded_obs = decode_marker_obs(obs_bytes->data(), obs_bytes->size());
    FE_RETURN_IF_ERROR(prefixed(decoded_obs.status(), "bundle_adjust: " + obs.source));
    if (decoded_map->world_epoch != decoded_obs->world_epoch) {
      return invalid_argument_error(
          "bundle_adjust: marker_map and marker_obs are of different "
          "world epochs");
    }
    Result<FragmentStoreReader> reader = FragmentStoreReader::open(store.path);
    FE_RETURN_IF_ERROR(prefixed(reader.status(), "bundle_adjust: " + store.source));
    if (!identity_) {
      Result<StereoCalibration> calibration = load_calibration(ctx, calibration_path_, 0);
      FE_RETURN_IF_ERROR(prefixed(calibration.status(), "bundle_adjust"));
      calibration_ = std::move(calibration).value();
    }
    map_ = std::move(decoded_map).value();
    obs_ = std::move(decoded_obs).value();
    reader_ = std::move(reader).value();
    store_source_ = store.source;
    return {};
  }

  Status start(LifecycleContext& /*ctx*/) override {
    cancelled_.store(false);
    corrections_.clear();
    next_ = 0;
    reported_ = false;
    return {};
  }

  // First activation: the solve, the corrections, marker_map_final and the report; then one
  // correction per activation (Block back-pressure paces them), for the fragments of the final
  // world epoch in store order.
  Status process(ProcessContext& ctx) override {
    if (cancelled_.load()) {
      return cancelled_status(kBundleAdjustType);
    }
    if (!reported_) {
      reported_ = true;
      return solve_and_report(ctx);
    }
    if (next_ >= corrections_.size()) {
      ctx.source_done();
      return {};
    }
    const FragmentCorrection& c = corrections_[next_++];
    FE_ASSIGN_OR_RETURN(Packet packet,
                        exact_packet("scan.ba_correction", encode_fragment_correction(c)));
    packet.header().sequence = c.index;
    return ctx.emit(1, std::move(packet));
  }

  void on_cancel() noexcept override { cancelled_.store(true); }

 private:
  struct Counts {
    BaSummary summary;
    double consistency_before_mm = 0;
    double consistency_after_mm = 0;
    std::size_t markers_adjusted = 0;
    std::size_t keyframes_adjusted = 0;
    std::size_t keyframes_skipped = 0;
    std::size_t observations_skipped = 0;
    std::size_t fragments_fitted = 0;
    std::size_t fragments_identity = 0;
    double max_correction_mm = 0;
    double fit_squares = 0;
    std::size_t fit_markers = 0;
    double fit_max_mm = 0;
  };

  // The final map (lm: bundle adjusted) and the encoded keyframes with their final poses.
  Result<MarkerMapExport> adjust(const PhaseContext& phase, Counts& n,
                                 std::vector<std::uint8_t>& keyframes) {
    adjusted_.clear();
    if (identity_) {
      keyframes = encode_marker_obs(obs_);
      return map_;
    }
    FE_ASSIGN_OR_RETURN(BaInput in, build_ba_input(calibration_, map_, obs_));
    n.keyframes_skipped = in.keyframes_skipped;
    n.observations_skipped = in.observations_skipped;
    n.consistency_before_mm = ba_consistency_mm(in);
    const BaCancel cancel = [this, &phase] {
      return cancelled_.load() || (phase.valid() && phase.cancelled());
    };
    Result<BaSummary> summary = bundle_adjust(calibration_, in.problem, options_, cancel);
    if (!summary.ok()) {
      return summary.status().code() == StatusCode::Cancelled
                 ? cancelled_status(kBundleAdjustType)
                 : prefixed(summary.status(), "bundle_adjust");
    }
    n.summary = *summary;
    n.consistency_after_mm = ba_consistency_mm(in);
    n.markers_adjusted = in.problem.points.size();
    n.keyframes_adjusted = in.problem.poses.size();
    keyframes = encode_marker_obs(adjusted_keyframes(obs_, in));
    MarkerMapExport adjusted = adjusted_map(map_, in);
    for (const std::uint32_t i : in.map_index) {
      adjusted_.emplace(adjusted.markers[i].id, adjusted.markers[i].position);
    }
    return adjusted;
  }

  // One correction per fragment of the final world epoch, in store order.
  Status correct_fragments(const FragmentStoreReader& store, Counts& n) {
    for (std::size_t i = 0; i < store.index().size(); ++i) {
      const FragmentIndexEntry& e = store.index()[i];
      if (e.world_epoch != map_.world_epoch) {
        continue;
      }
      if (cancelled_.load()) {
        return cancelled_status(kBundleAdjustType);
      }
      FragmentCorrection c;
      c.fragment_id = e.id;
      c.index = static_cast<std::uint32_t>(i);
      c.world_epoch = e.world_epoch;
      if (identity_) {
        ++n.fragments_identity;
        corrections_.push_back(c);
        continue;
      }
      Result<std::vector<FragmentMarker>> markers = store.markers(i);
      FE_RETURN_IF_ERROR(prefixed(markers.status(), "bundle_adjust: " + store_source_));
      const FragmentFit fit = fit_fragment_correction(
          *markers,
          [this](std::uint32_t id) -> const Vec3* {
            const auto found = adjusted_.find(id);
            return found == adjusted_.end() ? nullptr : &found->second;
          },
          min_spread_mm_);
      c.corrected_from_world = fit.corrected_from_world;
      n.fragments_fitted += fit.fitted ? 1 : 0;
      n.fragments_identity += fit.fitted ? 0 : 1;
      n.max_correction_mm = std::max(n.max_correction_mm, fit.max_shift_mm);
      if (fit.fitted) {
        n.fit_squares += fit.rms_mm * fit.rms_mm * static_cast<double>(fit.markers);
        n.fit_markers += fit.markers;
        n.fit_max_mm = std::max(n.fit_max_mm, fit.max_mm);
      }
      corrections_.push_back(c);
    }
    return {};
  }

  Status solve_and_report(ProcessContext& ctx) {
    if (!reader_.has_value()) {
      return failed_precondition_error("bundle_adjust: not prepared");
    }
    const FragmentStoreReader& store = *reader_;
    Counts n;
    std::vector<std::uint8_t> keyframes;
    FE_ASSIGN_OR_RETURN(const MarkerMapExport final_map, adjust(ctx.phase(), n, keyframes));
    FE_RETURN_IF_ERROR(correct_fragments(store, n));
    FE_RETURN_IF_ERROR(publish_bytes(ctx.phase(), kMarkerMapFinalArtifact, final_path_,
                                     encode_marker_map(final_map)));
    if (!keyframes_path_.empty()) {
      FE_RETURN_IF_ERROR(write_file(keyframes_path_, keyframes));
    }
    Packet packet;
    FE_RETURN_IF_ERROR(fill_report(packet.metadata(), n, store.index().size()));
    return ctx.emit(0, std::move(packet));
  }

  // The report of the solve; `stored` is the number of fragments in the store.
  Status fill_report(Metadata& m, const Counts& n, std::size_t stored) const {
    std::uint64_t observations = 0;
    for (const Keyframe& k : obs_.keyframes) {
      observations += k.observations.size();
    }
    const std::size_t merged = corrections_.size();
    FE_RETURN_IF_ERROR(m.set_string("ba.solver", identity_ ? "identity" : "lm_schur_pcg"));
    FE_RETURN_IF_ERROR(set_ints(m, {{"ba.world_epoch", map_.world_epoch},
                                    {"ba.markers", map_.markers.size()},
                                    {"ba.keyframes", obs_.keyframes.size()},
                                    {"ba.observations", observations},
                                    {"ba.iterations", n.summary.iterations},
                                    {"ba.accepted_steps", n.summary.accepted},
                                    {"ba.pcg_iterations", n.summary.pcg_iterations},
                                    {"ba.markers_adjusted", n.markers_adjusted},
                                    {"ba.keyframes_adjusted", n.keyframes_adjusted},
                                    {"ba.keyframes_skipped", n.keyframes_skipped},
                                    {"ba.observations_skipped", n.observations_skipped},
                                    {"ba.fragments_corrected", n.fragments_fitted},
                                    {"ba.fragments_identity", n.fragments_identity},
                                    {"store.fragments", stored},
                                    {"store.fragments_merged", merged},
                                    {"store.fragments_other_epochs", stored - merged}}));
    FE_RETURN_IF_ERROR(m.set_bool("ba.converged", identity_ || n.summary.converged));
    // Finding 5 of P5a: a final epoch without fragments (a reset near the end) gives an empty
    // cloud and mesh, not a failure.
    FE_RETURN_IF_ERROR(m.set_bool("store.final_epoch_empty", merged == 0));
    return identity_ ? Status{} : fill_lm_report(m, n);
  }

  // The accuracy fields of an lm solve (see the bundle_adjust entry in nodes.h for the units).
  static Status fill_lm_report(Metadata& m, const Counts& n) {
    const double fit_rms =
        n.fit_markers > 0 ? std::sqrt(n.fit_squares / static_cast<double>(n.fit_markers)) : 0;
    FE_RETURN_IF_ERROR(m.set_double("ba.rms_before_px", n.summary.rms_before_px));
    FE_RETURN_IF_ERROR(m.set_double("ba.rms_after_px", n.summary.rms_after_px));
    FE_RETURN_IF_ERROR(m.set_double("ba.rms_before_mm", n.consistency_before_mm));
    FE_RETURN_IF_ERROR(m.set_double("ba.rms_after_mm", n.consistency_after_mm));
    FE_RETURN_IF_ERROR(m.set_double("ba.max_correction_mm", n.max_correction_mm));
    FE_RETURN_IF_ERROR(m.set_double("ba.fragment_fit_rms_mm", fit_rms));
    return m.set_double("ba.fragment_fit_max_mm", n.fit_max_mm);
  }

  std::string map_path_;
  std::string obs_path_;
  std::string store_path_;
  std::string final_path_;
  std::string keyframes_path_;
  std::string calibration_path_;
  std::string store_source_;
  bool identity_ = false;
  BaOptions options_;
  double min_spread_mm_ = kDefaultMinSpreadMm;
  StereoCalibration calibration_;
  MarkerMapExport map_;
  MarkerObsExport obs_;
  std::optional<FragmentStoreReader> reader_;
  // Marker ID -> adjusted position (lm).
  std::unordered_map<std::uint32_t, Vec3> adjusted_;
  std::vector<FragmentCorrection> corrections_;
  std::size_t next_ = 0;
  bool reported_ = false;
  std::atomic<bool> cancelled_{false};
};

// ---- Scratch files and streamed outputs of the merge, the filter and the mesher ----

// A scratch file removed when the holder is reset or destroyed.
class ScratchFile {
 public:
  ScratchFile() = default;
  ScratchFile(const ScratchFile&) = delete;
  ScratchFile& operator=(const ScratchFile&) = delete;
  ScratchFile(ScratchFile&&) = delete;
  ScratchFile& operator=(ScratchFile&&) = delete;
  ~ScratchFile() { detail::remove_quietly(path_); }

  void reset(std::string path = {}) {
    detail::remove_quietly(path_);
    path_ = std::move(path);
  }
  const std::string& path() const noexcept { return path_; }

 private:
  std::string path_;
};

// Removes `path` when the phase attempt fails or is canceled (a node destroyed early has
// removed it already).
Status remove_on_rollback(const PhaseContext& phase, const std::string& path) {
  if (!phase.valid()) {
    return {};
  }
  PhaseContext copy = phase;
  // NOLINTNEXTLINE(bugprone-exception-escape): only removes a file (std::remove, no throw).
  return copy.register_rollback("remove scratch file " + path, [path] {
    detail::remove_quietly(path);
    return Status{};
  });
}

// The prefix of the Finalize scratch files: `work_dir` when set, else the phase's staging
// directory (the temporary path of the undeclared-content artifact kFinalizeWorkArtifact,
// which the engine deletes when the attempt ends), else the system's temporary directory.
Result<std::string> scratch_prefix(PhaseContext phase, const std::string& work_dir) {
  static std::atomic<std::uint64_t> counter{0};
  const auto unique = [](const std::string& dir) {
    return (std::filesystem::path(dir) /
            ("fe-finalize-" + std::to_string(steady_ns()) + "-" + std::to_string(counter++)))
        .string();
  };
  if (!work_dir.empty()) {
    return unique(work_dir);
  }
  if (phase.valid()) {
    Result<std::string> temp = phase.create_file_artifact(kFinalizeWorkArtifact);
    if (temp.ok()) {
      std::string prefix = std::move(temp).value();
      constexpr std::string_view kSuffix = ".tmp";
      if (prefix.size() > kSuffix.size() &&
          prefix.compare(prefix.size() - kSuffix.size(), kSuffix.size(), kSuffix) == 0) {
        prefix.resize(prefix.size() - kSuffix.size());
      }
      return prefix;
    }
    if (temp.status().code() != StatusCode::NotFound) {
      return temp.status();
    }
  }
  std::error_code error;
  const std::filesystem::path temp = std::filesystem::temp_directory_path(error);
  if (error) {
    return failed_precondition_error("no directory for the Finalize scratch files: set work_dir");
  }
  return unique(temp.string());
}

// Where a streamed output goes: the temporary file of declared artifact `name` (when the
// phase declares it) and `path` (when set).
struct OutputTargets {
  std::vector<std::string> paths;
  bool artifact = false;
};

Result<OutputTargets> output_targets(PhaseContext phase, std::string_view name,
                                     const std::string& path) {
  OutputTargets out;
  if (phase.valid()) {
    Result<std::string> temp = phase.create_file_artifact(name);
    if (temp.ok()) {
      out.paths.push_back(std::move(temp).value());
      out.artifact = true;
    } else if (temp.status().code() != StatusCode::NotFound) {
      return temp.status();
    }
  }
  if (!path.empty()) {
    out.paths.push_back(path);
  }
  return out;
}

Status publish_targets(PhaseContext phase, std::string_view name, const OutputTargets& targets) {
  return targets.artifact ? phase.publish_file_artifact(name) : Status{};
}

// Removes partly written outputs.
void remove_targets(const OutputTargets& targets) {
  for (const std::string& path : targets.paths) {
    detail::remove_quietly(path);
  }
}

// The cloud reference of a "scan.cloud" packet.
Result<CloudFileRef> cloud_ref_of(const Packet& packet) {
  if (packet.payload_count() != 1) {
    return invalid_argument_error("cloud packet must have one payload");
  }
  const BufferView& view = packet.payload(0);
  return decode_cloud_ref(bytes_of(view), view.length());
}

// A library status of node `node`: Cancelled becomes the node's cancel status, other errors
// get the node's prefix.
Status node_status(const Status& status, std::string_view node) {
  if (status.code() == StatusCode::Cancelled) {
    return cancelled_status(node);
  }
  return prefixed(status, std::string(node.substr(node.find('.') + 1)));
}

std::string_view cloud_ref_mismatch() {
  return "the cloud file does not match its reference";
}

// Opens the cloud file of `ref` and checks it against the reference; errors name `type`.
Status open_cloud(CloudFileReader& reader, const CloudFileRef& ref, std::string_view type) {
  FE_RETURN_IF_ERROR(node_status(reader.open(ref.path), type));
  if (reader.voxel_count() != ref.voxels) {
    return node_status({StatusCode::DataLoss, std::string(cloud_ref_mismatch())}, type);
  }
  return {};
}

// The keep mask of a cloud reference: u64 little-endian words.
Status write_keep_mask(const std::string& path, const std::vector<std::uint64_t>& keep) {
  detail::OutFile out;
  FE_RETURN_IF_ERROR(out.open(path));
  std::vector<std::uint8_t> bytes;
  bytes.reserve(keep.size() * sizeof(std::uint64_t));
  for (const std::uint64_t word : keep) {
    for (unsigned i = 0; i < 8; ++i) {
      bytes.push_back(static_cast<std::uint8_t>((word >> (8U * i)) & 0xFFU));
    }
  }
  out.write(bytes.data(), bytes.size());
  return out.close();
}

Result<std::vector<std::uint64_t>> read_keep_mask(const std::string& path, std::uint64_t voxels) {
  FE_ASSIGN_OR_RETURN(const std::vector<std::uint8_t> bytes, read_file(path));
  const std::uint64_t words = (voxels + 63) / 64;
  if (bytes.size() != words * sizeof(std::uint64_t)) {
    return Status{StatusCode::DataLoss, "keep mask '" + path + "' does not match its cloud"};
  }
  std::vector<std::uint64_t> keep(words, 0);
  for (std::size_t i = 0; i < bytes.size(); ++i) {
    keep[i / 8] |= static_cast<std::uint64_t>(bytes[i]) << (8U * (i % 8));
  }
  return keep;
}

// The voxels of `in` whose bit is set in `keep` (bit i: the i-th voxel in order).
class KeptCloud final : public CloudSource {
 public:
  KeptCloud(CloudFileReader& in, std::vector<std::uint64_t> keep)
      : in_(&in), keep_(std::move(keep)), first_(in.block_count() + 1, 0) {
    for (std::size_t i = 0; i < in.block_count(); ++i) {
      first_[i + 1] = first_[i] + in.block_voxels(i);
    }
  }

  double voxel_mm() const override { return in_->voxel_mm(); }
  std::size_t block_count() const override { return in_->block_count(); }
  BlockCoord block_coord(std::size_t i) const override { return in_->block_coord(i); }
  Status read_block(std::size_t i, PreviewBlock& out) override {
    FE_RETURN_IF_ERROR(in_->read_block(i, out));
    std::uint64_t n = first_[i];
    std::size_t kept = 0;
    for (const PreviewVoxel& v : out.voxels) {
      if (((keep_[n / 64] >> (n % 64)) & 1U) != 0) {
        out.voxels[kept++] = v;
      }
      ++n;
    }
    out.voxels.resize(kept);
    return {};
  }

 private:
  CloudFileReader* in_;
  std::vector<std::uint64_t> keep_;
  std::vector<std::uint64_t> first_;
};

// ---- scan.fragment_merge ----

class FragmentMergeNode final : public Node {
 public:
  static NodeDescriptor descriptor() {
    const MergeOptions defaults;
    NodeDescriptor d;
    d.type_id = std::string(kFragmentMergeType);
    d.display_name = "Fragment merge";
    d.version = {1, 1, 0};
    d.implementation_version = "scanner-p5c";
    d.concurrency = Concurrency::instance_serial();
    d.state = StateKind::RunScoped;
    d.inputs.push_back(PortDescriptor::of("correction", std::string(kFragmentCorrectionDataType)));
    d.outputs.push_back(PortDescriptor::of("cloud", std::string(kCloudDataType)));
    d.params.push_back(string_param("store_path", "", ParamCategory::Run,
                                    "Fragment store used when no artifact is bound."));
    d.params.push_back(string_param("work_dir", "", ParamCategory::Run,
                                    "Directory of the Finalize scratch files (default: the "
                                    "phase's staging directory, else the system's)."));
    d.params.push_back(int_param("tile_voxels", static_cast<std::int64_t>(defaults.tile_voxels),
                                 {0, std::int64_t{1} << 40}, ParamCategory::Run,
                                 "Voxels merged per tile (0: one tile)."));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    store_path_ = value_or<std::string>(config.values, "store_path", "");
    work_dir_ = value_or<std::string>(config.values, "work_dir", "");
    options_.tile_voxels = static_cast<std::uint64_t>(value_or<std::int64_t>(
        config.values, "tile_voxels", static_cast<std::int64_t>(MergeOptions{}.tile_voxels)));
    return {};
  }

  Status prepare(LifecycleContext& ctx) override {
    FE_ASSIGN_OR_RETURN(const InputFile store,
                        input_file(ctx, kFragmentStoreArtifact, store_path_));
    Result<FragmentStoreReader> reader = FragmentStoreReader::open(store.path);
    FE_RETURN_IF_ERROR(prefixed(reader.status(), "fragment_merge: " + store.source));
    reader_ = std::move(reader).value();
    source_ = store.source;
    return {};
  }

  Status start(LifecycleContext& /*ctx*/) override {
    cancelled_.store(false);
    merge_.reset();
    entries_.clear();
    cloud_.reset();
    return {};
  }

  // Reads the corrected fragment and counts its voxels (the census of the tiled merge).
  Status process(ProcessContext& ctx) override {
    if (cancelled_.load()) {
      return cancelled_status(kFragmentMergeType);
    }
    if (!reader_.has_value()) {
      return failed_precondition_error("fragment_merge: no store (prepare failed)");
    }
    const Packet* packet = ctx.input(0);
    if (packet == nullptr) {
      return {};
    }
    if (packet->payload_count() != 1) {
      return invalid_argument_error("fragment_correction packet must have one payload");
    }
    const BufferView& view = packet->payload(0);
    FE_ASSIGN_OR_RETURN(const FragmentCorrection c,
                        decode_fragment_correction(bytes_of(view), view.length()));
    if (c.index >= reader_->index().size()) {
      return invalid_argument_error("fragment_merge: correction names store entry " +
                                    std::to_string(c.index) + " of " +
                                    std::to_string(reader_->index().size()));
    }
    FE_ASSIGN_OR_RETURN(const Fragment fragment, read_fragment(c));
    if (!merge_.has_value()) {
      merge_.emplace(fragment.voxel_mm);
    } else if (fragment.voxel_mm != merge_->voxel_mm()) {
      return invalid_argument_error("fragment_merge: fragments of different voxel sizes");
    }
    merge_->add(fragment, c.corrected_from_world);
    entries_.push_back(c);
    return {};
  }

  // Merges tile by tile into a scratch cloud file and emits its reference.
  Status flush(ProcessContext& ctx) override {
    if (cancelled_.load()) {
      return cancelled_status(kFragmentMergeType);
    }
    if (!reader_.has_value()) {
      return failed_precondition_error("fragment_merge: no store (prepare failed)");
    }
    const std::uint64_t store_bytes = reader_->file_size();
    if (!merge_.has_value()) {
      // No fragment in the final world epoch (a map reset near the end): an empty cloud at the
      // default spacing; bundle_adjust reports store.final_epoch_empty.
      merge_.emplace(FragmentOptions{}.voxel_mm);
    }
    TiledMerge& merge = *merge_;
    FE_ASSIGN_OR_RETURN(const CloudFileRef ref, write_cloud(ctx.phase(), merge));
    const MergeStats stats = merge.stats();
    merge_.reset();
    entries_.clear();
    FE_ASSIGN_OR_RETURN(Packet packet, exact_packet("scan.merged_cloud", encode_cloud_ref(ref)));
    Metadata& m = packet.metadata();
    FE_RETURN_IF_ERROR(m.set_double("cloud.voxel_mm", ref.voxel_mm));
    FE_RETURN_IF_ERROR(m.set_double("merge.points", stats.points));
    FE_RETURN_IF_ERROR(set_ints(m, {{"merge.fragments", stats.fragments},
                                    {"merge.records", stats.records},
                                    {"merge.voxels", stats.voxels},
                                    {"merge.with_normal", stats.with_normal},
                                    {"merge.tiles", stats.tiles},
                                    {"merge.fragment_reads", stats.fragment_reads},
                                    {"merge.max_tile_voxels", stats.max_tile_voxels},
                                    {"merge.scratch_bytes", ref.bytes},
                                    {"store.bytes", store_bytes}}));
    return ctx.emit(0, std::move(packet));
  }

  void on_cancel() noexcept override { cancelled_.store(true); }

 private:
  // Merges into the scratch cloud file (removed on failure) and returns its reference.
  Result<CloudFileRef> write_cloud(const PhaseContext& phase, TiledMerge& merge) {
    Result<std::string> prefix = scratch_prefix(phase, work_dir_);
    FE_RETURN_IF_ERROR(prefixed(prefix.status(), "fragment_merge"));
    cloud_.reset(*prefix + "-merged-cloud.tmp");
    FE_RETURN_IF_ERROR(remove_on_rollback(phase, cloud_.path()));
    const std::uint64_t bytes = cloud_file_bytes(merge.block_count(), merge.voxel_count());
    FE_RETURN_IF_ERROR(
        detail::check_free_disk(cloud_.path(), bytes, "fragment_merge: the merged cloud"));
    Result<CloudFileRef> ref = merge_into(cloud_.path(), phase, merge);
    if (!ref.ok()) {
      // The writer is closed: the file can be removed on every platform.
      cloud_.reset();
      return node_status(ref.status(), kFragmentMergeType);
    }
    ref->scratch_prefix = *prefix;
    return ref;
  }

  // Merges tile by tile into the cloud file `path`.
  Result<CloudFileRef> merge_into(const std::string& path, const PhaseContext& phase,
                                  TiledMerge& merge) {
    CloudFileWriter writer;
    FE_RETURN_IF_ERROR(writer.open(path, merge.voxel_mm()));
    const CancelCheck cancel = [this, phase] {
      return cancelled_.load() || (phase.valid() && phase.cancelled());
    };
    FE_RETURN_IF_ERROR(merge.run([this](std::size_t i) { return read_fragment(entries_[i]); },
                                 options_, writer, cancel));
    FE_RETURN_IF_ERROR(writer.finish());
    CloudFileRef ref;
    ref.path = path;
    ref.voxel_mm = merge.voxel_mm();
    ref.blocks = writer.blocks();
    ref.voxels = writer.voxels();
    ref.bytes = writer.bytes();
    return ref;
  }

  // The fragment of correction `c`, checked against it.
  Result<Fragment> read_fragment(const FragmentCorrection& c) const {
    if (!reader_.has_value()) {
      return failed_precondition_error("fragment_merge: no store (prepare failed)");
    }
    Result<Fragment> fragment = reader_->fragment(c.index);
    FE_RETURN_IF_ERROR(prefixed(fragment.status(), "fragment_merge: " + source_));
    if (fragment->id != c.fragment_id || fragment->world_epoch != c.world_epoch) {
      return invalid_argument_error("fragment_merge: correction does not match store entry " +
                                    std::to_string(c.index));
    }
    return fragment;
  }

  std::string store_path_;
  std::string work_dir_;
  std::string source_;
  MergeOptions options_;
  std::optional<FragmentStoreReader> reader_;
  std::optional<TiledMerge> merge_;
  std::vector<FragmentCorrection> entries_;
  // Until the mesher has read it (it removes it) or the node goes.
  ScratchFile cloud_;
  std::atomic<bool> cancelled_{false};
};

// ---- scan.outlier_filter ----

class OutlierFilterNode final : public Node {
 public:
  static NodeDescriptor descriptor() {
    const OutlierOptions defaults;
    NodeDescriptor d;
    d.type_id = std::string(kOutlierFilterType);
    d.display_name = "Outlier filter";
    d.version = {1, 1, 0};
    d.implementation_version = "scanner-p5c";
    d.concurrency = Concurrency::instance_serial();
    d.state = StateKind::Stateless;
    d.inputs.push_back(PortDescriptor::of("cloud", std::string(kCloudDataType)));
    d.outputs.push_back(PortDescriptor::of("cloud", std::string(kCloudDataType)));
    d.outputs.push_back(PortDescriptor::of("stats", std::string(kStageStatsDataType)));
    d.params.push_back(double_param("cell_mm", defaults.cell_mm, {0.01, 100}, ParamCategory::Run,
                                    "Component cell size (mm): touching cells are linked."));
    d.params.push_back(double_param("min_component_fraction", defaults.min_component_fraction,
                                    {0, 1}, ParamCategory::Run,
                                    "Components smaller than this fraction of the largest one "
                                    "are removed."));
    d.params.push_back(
        int_param("min_component_voxels", static_cast<std::int64_t>(defaults.min_component_voxels),
                  {0, 1 << 30}, ParamCategory::Run, "Components with fewer voxels are removed."));
    d.params.push_back(string_param("path", "", ParamCategory::Run,
                                    "Also write the filtered cloud (PLY) here (optional)."));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    options_.cell_mm = value_or<double>(config.values, "cell_mm", options_.cell_mm);
    options_.min_component_fraction =
        value_or<double>(config.values, "min_component_fraction", options_.min_component_fraction);
    options_.min_component_voxels = static_cast<std::size_t>(
        value_or<std::int64_t>(config.values, "min_component_voxels",
                               static_cast<std::int64_t>(options_.min_component_voxels)));
    path_ = value_or<std::string>(config.values, "path", "");
    return validate_outlier_options(options_);
  }

  Status start(LifecycleContext& /*ctx*/) override {
    cancelled_.store(false);
    keep_.reset();
    return {};
  }

  // Reads the merged cloud twice: the components, then the kept voxels into the PLY files and
  // a keep mask; the mesher gets the merged cloud with the mask.
  Status process(ProcessContext& ctx) override {
    const Packet* packet = ctx.input(0);
    if (packet == nullptr) {
      return {};
    }
    FE_ASSIGN_OR_RETURN(const CloudFileRef ref, cloud_ref_of(*packet));
    CloudFileReader reader;
    FE_RETURN_IF_ERROR(open_cloud(reader, ref, kOutlierFilterType));
    const PhaseContext phase = ctx.phase();
    const CancelCheck cancel = [this, phase] {
      return cancelled_.load() || (phase.valid() && phase.cancelled());
    };
    OutlierFilter filter(options_);
    FE_RETURN_IF_ERROR(node_status(filter.count(reader, cancel), kOutlierFilterType));
    FE_ASSIGN_OR_RETURN(const OutputTargets targets,
                        output_targets(phase, kFinalCloudArtifact, path_));
    std::uint64_t ply_bytes = 0;
    std::vector<std::uint64_t> keep;
    const Status status =
        write_outputs(filter, reader, ref, phase, cancel, targets, ply_bytes, keep);
    if (!status.ok()) {
      keep_.reset();
      remove_targets(targets);
      return node_status(status, kOutlierFilterType);
    }
    FE_RETURN_IF_ERROR(publish_targets(phase, kFinalCloudArtifact, targets));
    const OutlierStats& stats = filter.stats();
    Packet info;
    Metadata& m = info.metadata();
    FE_RETURN_IF_ERROR(copy_metadata(packet->metadata(), m));
    FE_RETURN_IF_ERROR(
        set_ints(m, {{"outliers.input", stats.input},
                     {"outliers.kept", stats.kept},
                     {"outliers.removed", stats.removed},
                     {"outliers.components", stats.components},
                     {"outliers.largest_component", stats.largest_component},
                     {"outliers.largest_removed_component", stats.largest_removed_component},
                     {"outliers.cells", stats.cells},
                     {"outliers.scratch_bytes", keep.size() * sizeof(std::uint64_t)},
                     {"cloud.ply_bytes", ply_bytes}}));
    CloudFileRef out = ref;
    out.keep_path = keep_.path();
    FE_ASSIGN_OR_RETURN(Packet cloud, exact_packet("scan.filtered_cloud", encode_cloud_ref(out)));
    FE_RETURN_IF_ERROR(ctx.emit(0, std::move(cloud)));
    return ctx.emit(1, std::move(info));
  }

  void on_cancel() noexcept override { cancelled_.store(true); }

 private:
  // The second pass: the kept voxels into the PLY targets (closed on return, so that a
  // failed output can be removed) and the keep mask file.
  Status write_outputs(OutlierFilter& filter, CloudFileReader& reader, const CloudFileRef& ref,
                       const PhaseContext& phase, const CancelCheck& cancel,
                       const OutputTargets& targets, std::uint64_t& ply_bytes,
                       std::vector<std::uint64_t>& keep) {
    {
      CloudPlyWriter ply;
      FE_RETURN_IF_ERROR(ply.open(targets.paths, filter.kept()));
      FE_RETURN_IF_ERROR(filter.filter(reader, ply, cancel, &keep));
      FE_RETURN_IF_ERROR(ply.finish());
      ply_bytes = ply.bytes();
    }
    keep_.reset(ref.scratch_prefix + "-keep.tmp");
    FE_RETURN_IF_ERROR(remove_on_rollback(phase, keep_.path()));
    return write_keep_mask(keep_.path(), keep);
  }

  OutlierOptions options_;
  std::string path_;
  // Until the mesher has read it (it removes it) or the node goes.
  ScratchFile keep_;
  std::atomic<bool> cancelled_{false};
};

// ---- scan.mesher ----

class MesherNode final : public Node {
 public:
  static NodeDescriptor descriptor() {
    const MeshOptions defaults;
    NodeDescriptor d;
    d.type_id = std::string(kMesherType);
    d.display_name = "Mesher";
    d.version = {1, 1, 0};
    d.implementation_version = "scanner-p5c";
    d.concurrency = Concurrency::instance_serial();
    d.state = StateKind::Stateless;
    d.inputs.push_back(PortDescriptor::of("cloud", std::string(kCloudDataType)));
    d.outputs.push_back(PortDescriptor::of("stats", std::string(kStageStatsDataType)));
    d.params.push_back(double_param("mesh_voxel_mm", defaults.mesh_voxel_mm, {0, 100},
                                    ParamCategory::Run,
                                    "TSDF grid spacing (mm); 0: the cloud's voxel size."));
    d.params.push_back(int_param("band_voxels", defaults.band_voxels, {1, 8}, ParamCategory::Run,
                                 "Half width of the TSDF band (voxels)."));
    d.params.push_back(double_param("min_weight", defaults.min_weight, {1e-6, 1e6},
                                    ParamCategory::Run,
                                    "TSDF weight every corner of a meshed cell needs."));
    d.params.push_back(double_param("max_point_weight", defaults.max_point_weight, {1e-6, 1e6},
                                    ParamCategory::Run, "Cap on a point's TSDF weight."));
    d.params.push_back(int_param("tile_points", static_cast<std::int64_t>(defaults.tile_points),
                                 {0, std::int64_t{1} << 40}, ParamCategory::Run,
                                 "Points meshed per tile (0: one tile)."));
    d.params.push_back(
        string_param("path", "", ParamCategory::Run, "Also write the mesh (PLY) here (optional)."));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    options_.mesh_voxel_mm =
        value_or<double>(config.values, "mesh_voxel_mm", options_.mesh_voxel_mm);
    options_.band_voxels = static_cast<int>(
        value_or<std::int64_t>(config.values, "band_voxels", options_.band_voxels));
    options_.min_weight = value_or<double>(config.values, "min_weight", options_.min_weight);
    options_.max_point_weight =
        value_or<double>(config.values, "max_point_weight", options_.max_point_weight);
    options_.tile_points = static_cast<std::uint64_t>(value_or<std::int64_t>(
        config.values, "tile_points", static_cast<std::int64_t>(options_.tile_points)));
    path_ = value_or<std::string>(config.values, "path", "");
    return validate_mesh_options(options_);
  }

  Status start(LifecycleContext& /*ctx*/) override {
    cancelled_.store(false);
    return {};
  }

  // Meshes the kept voxels of the merged cloud tile by tile into the PLY files and removes the
  // cloud and its mask.
  Status process(ProcessContext& ctx) override {
    const Packet* packet = ctx.input(0);
    if (packet == nullptr) {
      return {};
    }
    FE_ASSIGN_OR_RETURN(const CloudFileRef ref, cloud_ref_of(*packet));
    ScratchFile input;
    input.reset(ref.path);
    ScratchFile mask;
    mask.reset(ref.keep_path);
    CloudFileReader reader;
    FE_RETURN_IF_ERROR(open_cloud(reader, ref, kMesherType));
    std::optional<KeptCloud> kept;
    if (!ref.keep_path.empty()) {
      Result<std::vector<std::uint64_t>> keep = read_keep_mask(ref.keep_path, ref.voxels);
      FE_RETURN_IF_ERROR(node_status(keep.status(), kMesherType));
      kept.emplace(reader, std::move(keep).value());
    }
    CloudSource& cloud = kept.has_value() ? static_cast<CloudSource&>(*kept) : reader;
    const PhaseContext phase = ctx.phase();
    const CancelCheck cancel = [this, phase] {
      return cancelled_.load() || (phase.valid() && phase.cancelled());
    };
    FE_ASSIGN_OR_RETURN(const OutputTargets targets,
                        output_targets(phase, kFinalMeshArtifact, path_));
    MeshStats stats;
    WrittenBytes written;
    const Status status = write_mesh(cloud, ref, targets, cancel, stats, written);
    if (!status.ok()) {
      remove_targets(targets);
      return node_status(status, kMesherType);
    }
    FE_RETURN_IF_ERROR(publish_targets(phase, kFinalMeshArtifact, targets));
    Packet info;
    Metadata& m = info.metadata();
    FE_RETURN_IF_ERROR(
        set_ints(m, {{"mesh.points", stats.points},
                     {"mesh.tsdf_vertices", stats.tsdf_vertices},
                     {"mesh.blocks", stats.blocks},
                     {"mesh.cells", stats.cells},
                     {"mesh.vertices", stats.vertices},
                     {"mesh.triangles", stats.triangles},
                     {"mesh.shared_boundary_vertices", stats.shared_boundary_vertices},
                     {"mesh.tiles", stats.tiles},
                     {"mesh.max_tile_points", stats.max_tile_points},
                     {"mesh.max_carried_edges", stats.max_carried_edges},
                     {"mesh.scratch_bytes", written.scratch},
                     {"mesh.ply_bytes", written.ply}}));
    return ctx.emit(0, std::move(info));
  }

  void on_cancel() noexcept override { cancelled_.store(true); }

 private:
  struct WrittenBytes {
    std::uint64_t ply = 0;
    // Staged in scratch files.
    std::uint64_t scratch = 0;
  };

  // Meshes `cloud` into the PLY targets (closed on return, so that a failed output can be
  // removed).
  Status write_mesh(CloudSource& cloud, const CloudFileRef& ref, const OutputTargets& targets,
                    const CancelCheck& cancel, MeshStats& stats, WrittenBytes& written) const {
    MeshPlyWriter ply;
    FE_RETURN_IF_ERROR(ply.open(targets.paths, ref.scratch_prefix + "-mesh"));
    FE_RETURN_IF_ERROR(mesh_cloud(cloud, options_, ply, stats, cancel));
    written.scratch = ply.scratch_bytes();
    FE_RETURN_IF_ERROR(ply.finish());
    written.ply = ply.bytes();
    return {};
  }

  MeshOptions options_;
  std::string path_;
  std::atomic<bool> cancelled_{false};
};

// ---- scan.quality ----

std::string json_number(double value) {
  if (!std::isfinite(value)) {
    return "null";
  }
  // %.9g in the classic locale, whatever the global locale.
  std::ostringstream text;
  text.imbue(std::locale::classic());
  text << std::setprecision(9) << value;
  return text.str();
}

std::string json_string(const std::string& value) {
  std::string out = "\"";
  for (const char c : value) {
    if (c == '"' || c == '\\') {
      out += '\\';
    }
    if (static_cast<unsigned char>(c) >= 0x20) {
      out += c;
    }
  }
  return out + "\"";
}

class QualityNode final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d;
    d.type_id = std::string(kQualityType);
    d.display_name = "Quality report";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p5";
    d.concurrency = Concurrency::instance_serial();
    d.state = StateKind::RunScoped;
    d.inputs.push_back(PortDescriptor::of("ba_report", std::string(kBundleReportDataType)));
    d.inputs.push_back(PortDescriptor::of("cloud_stats", std::string(kStageStatsDataType)));
    d.inputs.push_back(PortDescriptor::of("mesh_stats", std::string(kStageStatsDataType)));
    d.params.push_back(
        string_param("path", "", ParamCategory::Run, "Also write report.json here (optional)."));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    path_ = value_or<std::string>(config.values, "path", "");
    return {};
  }

  Status start(LifecycleContext& /*ctx*/) override {
    sections_.clear();
    received_ = 0;
    return {};
  }

  Status process(ProcessContext& ctx) override {
    for (std::size_t port = 0; port < 3; ++port) {
      const Packet* packet = ctx.input(port);
      if (packet == nullptr) {
        continue;
      }
      ++received_;
      for (const auto& [key, value] : packet->metadata().entries()) {
        add(key, value);
      }
    }
    return {};
  }

  // report.json: deterministic (no times, run IDs or paths), so a rerun of Finalize writes
  // the same bytes.
  Status flush(ProcessContext& ctx) override {
    if (received_ < 3) {
      return failed_precondition_error("quality: a statistics input is missing");
    }
    const double records = number("merge", "records");
    const double voxels = number("merge", "voxels");
    const double input = number("outliers", "input");
    const double kept = number("outliers", "kept");
    // d of design §2.1: fused points per record (the duplicates a fragment absorbs); the
    // overlap factor: records per final voxel (fragments covering a voxel).
    const double points = number("merge", "points");
    sections_["merge"]["dedup_factor"] = json_number(records > 0 ? points / records : NAN);
    sections_["merge"]["overlap_factor"] = json_number(voxels > 0 ? records / voxels : NAN);
    sections_["outliers"]["removed_fraction"] =
        json_number(input > 0 ? (input - kept) / input : NAN);
    sections_["store"]["bytes_per_record"] =
        json_number(records > 0 ? number("store", "bytes") / records : NAN);
    // The identity solver has no residuals: null.
    for (const char* field : {"rms_before_mm", "rms_after_mm", "max_correction_mm"}) {
      sections_["ba"].emplace(field, "null");
    }
    std::string json = "{\n  \"format\": \"flowengine.scan.report\",\n  \"version\": 1";
    for (const auto& [section, fields] : sections_) {
      json += ",\n  " + json_string(section) + ": {";
      bool first = true;
      for (const auto& [key, value] : fields) {
        json += (first ? "\n    " : ",\n    ") + json_string(key) + ": " + value;
        first = false;
      }
      json += "\n  }";
    }
    json += "\n}\n";
    const std::vector<std::uint8_t> bytes(json.begin(), json.end());
    return publish_bytes(ctx.phase(), kReportArtifact, path_, bytes);
  }

 private:
  void add(const std::string& key, const MetadataValue& value) {
    const std::size_t dot = key.find('.');
    const std::string section = dot == std::string::npos ? "misc" : key.substr(0, dot);
    const std::string field = dot == std::string::npos ? key : key.substr(dot + 1);
    std::string text;
    if (const auto* i = std::get_if<std::int64_t>(&value)) {
      text = std::to_string(*i);
    } else if (const auto* d = std::get_if<double>(&value)) {
      text = json_number(*d);
    } else if (const auto* b = std::get_if<bool>(&value)) {
      text = *b ? "true" : "false";
    } else {
      text = json_string(std::get<std::string>(value));
    }
    sections_[section][field] = text;
  }

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): section, then field.
  double number(const std::string& section, const std::string& field) const {
    const auto s = sections_.find(section);
    if (s == sections_.end()) {
      return NAN;
    }
    const auto f = s->second.find(field);
    if (f == s->second.end()) {
      return NAN;
    }
    std::istringstream text(f->second);
    text.imbue(std::locale::classic());
    double value = NAN;
    text >> value;
    return text.fail() ? NAN : value;
  }

  std::string path_;
  std::map<std::string, std::map<std::string, std::string>> sections_;
  std::size_t received_ = 0;
};

}  // namespace

Status register_finalize_nodes(NodeRegistry& registry) {
  FE_RETURN_IF_ERROR(registry.register_node<BundleAdjustNode>());
  FE_RETURN_IF_ERROR(registry.register_node<FragmentMergeNode>());
  FE_RETURN_IF_ERROR(registry.register_node<OutlierFilterNode>());
  FE_RETURN_IF_ERROR(registry.register_node<MesherNode>());
  return registry.register_node<QualityNode>();
}

}  // namespace fe::scanner::detail
