// The Finalize nodes (flowengine_scanner/nodes.h): scan.bundle_adjust, scan.fragment_merge,
// scan.outlier_filter, scan.mesher and scan.quality.
#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <initializer_list>
#include <iomanip>
#include <locale>
#include <map>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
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

class BundleAdjustNode final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d;
    d.type_id = std::string(kBundleAdjustType);
    d.display_name = "Bundle adjustment";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p5a-identity";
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
    return d;
  }

  Status configure(const NodeConfig& config) override {
    map_path_ = value_or<std::string>(config.values, "marker_map_path", "");
    obs_path_ = value_or<std::string>(config.values, "marker_obs_path", "");
    store_path_ = value_or<std::string>(config.values, "store_path", "");
    final_path_ = value_or<std::string>(config.values, "marker_map_final_path", "");
    return {};
  }

  // Reads and checks the frozen tracking state and the store's index.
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
    map_bytes_ = std::move(map_bytes).value();
    map_ = std::move(decoded_map).value();
    obs_ = std::move(decoded_obs).value();
    index_ = reader->index();
    return {};
  }

  Status start(LifecycleContext& /*ctx*/) override {
    cancelled_.store(false);
    next_ = 0;
    reported_ = false;
    return {};
  }

  // First activation: marker_map_final (P5a: the input unchanged) and the report; then one
  // correction per activation (Block back-pressure paces it), identity in P5a.
  Status process(ProcessContext& ctx) override {
    if (cancelled_.load()) {
      return cancelled_status(kBundleAdjustType);
    }
    if (!reported_) {
      reported_ = true;
      return report(ctx);
    }
    while (next_ < index_.size() && index_[next_].world_epoch != map_.world_epoch) {
      ++next_;
    }
    if (next_ >= index_.size()) {
      ctx.source_done();
      return {};
    }
    const FragmentIndexEntry& e = index_[next_];
    FragmentCorrection c;
    c.fragment_id = e.id;
    c.index = static_cast<std::uint32_t>(next_);
    c.world_epoch = e.world_epoch;
    ++next_;
    FE_ASSIGN_OR_RETURN(Packet packet,
                        exact_packet("scan.ba_correction", encode_fragment_correction(c)));
    packet.header().sequence = c.index;
    return ctx.emit(1, std::move(packet));
  }

  void on_cancel() noexcept override { cancelled_.store(true); }

 private:
  Status report(ProcessContext& ctx) {
    FE_RETURN_IF_ERROR(
        publish_bytes(ctx.phase(), kMarkerMapFinalArtifact, final_path_, map_bytes_));
    std::uint64_t observations = 0;
    for (const Keyframe& k : obs_.keyframes) {
      observations += k.observations.size();
    }
    std::uint64_t merged = 0;
    for (const FragmentIndexEntry& e : index_) {
      merged += e.world_epoch == map_.world_epoch ? 1 : 0;
    }
    Packet packet;
    Metadata& m = packet.metadata();
    FE_RETURN_IF_ERROR(m.set_string("ba.solver", "identity"));
    FE_RETURN_IF_ERROR(set_ints(m, {{"ba.world_epoch", map_.world_epoch},
                                    {"ba.markers", map_.markers.size()},
                                    {"ba.keyframes", obs_.keyframes.size()},
                                    {"ba.observations", observations},
                                    {"ba.iterations", 0},
                                    {"store.fragments", index_.size()},
                                    {"store.fragments_merged", merged},
                                    {"store.fragments_other_epochs", index_.size() - merged}}));
    return ctx.emit(0, std::move(packet));
  }

  std::string map_path_;
  std::string obs_path_;
  std::string store_path_;
  std::string final_path_;
  std::vector<std::uint8_t> map_bytes_;
  MarkerMapExport map_;
  MarkerObsExport obs_;
  std::vector<FragmentIndexEntry> index_;
  std::size_t next_ = 0;
  bool reported_ = false;
  std::atomic<bool> cancelled_{false};
};

// ---- scan.fragment_merge ----

class FragmentMergeNode final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d;
    d.type_id = std::string(kFragmentMergeType);
    d.display_name = "Fragment merge";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p5";
    d.concurrency = Concurrency::instance_serial();
    d.state = StateKind::RunScoped;
    d.inputs.push_back(PortDescriptor::of("correction", std::string(kFragmentCorrectionDataType)));
    d.outputs.push_back(PortDescriptor::of("cloud", std::string(kCloudDataType)));
    d.params.push_back(string_param("store_path", "", ParamCategory::Run,
                                    "Fragment store used when no artifact is bound."));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    store_path_ = value_or<std::string>(config.values, "store_path", "");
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
    merger_.reset();
    return {};
  }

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
    Result<Fragment> fragment = reader_->fragment(c.index);
    FE_RETURN_IF_ERROR(prefixed(fragment.status(), "fragment_merge: " + source_));
    if (fragment->id != c.fragment_id || fragment->world_epoch != c.world_epoch) {
      return invalid_argument_error("fragment_merge: correction does not match store entry " +
                                    std::to_string(c.index));
    }
    if (!merger_.has_value()) {
      merger_.emplace(fragment->voxel_mm);
      voxel_mm_ = fragment->voxel_mm;
    } else if (fragment->voxel_mm != voxel_mm_) {
      return invalid_argument_error("fragment_merge: fragments of different voxel sizes");
    }
    merger_->add(*fragment, c.corrected_from_world);
    return {};
  }

  Status flush(ProcessContext& ctx) override {
    if (cancelled_.load()) {
      return cancelled_status(kFragmentMergeType);
    }
    if (!merger_.has_value() || !reader_.has_value()) {
      return failed_precondition_error("fragment_merge: no fragment to merge");
    }
    const Cloud cloud = merger_->finish();
    const MergeStats stats = merger_->stats();
    merger_.reset();
    FE_ASSIGN_OR_RETURN(Packet packet, exact_packet("scan.merged_cloud", encode_cloud(cloud)));
    Metadata& m = packet.metadata();
    FE_RETURN_IF_ERROR(m.set_double("cloud.voxel_mm", cloud.voxel_mm));
    FE_RETURN_IF_ERROR(m.set_double("merge.points", stats.points));
    FE_RETURN_IF_ERROR(set_ints(m, {{"merge.fragments", stats.fragments},
                                    {"merge.records", stats.records},
                                    {"merge.voxels", stats.voxels},
                                    {"merge.with_normal", stats.with_normal},
                                    {"store.bytes", reader_->file_size()}}));
    return ctx.emit(0, std::move(packet));
  }

  void on_cancel() noexcept override { cancelled_.store(true); }

 private:
  std::string store_path_;
  std::string source_;
  std::optional<FragmentStoreReader> reader_;
  std::optional<CloudMerger> merger_;
  double voxel_mm_ = 0;
  std::atomic<bool> cancelled_{false};
};

Result<Cloud> cloud_of(const Packet& packet) {
  if (packet.payload_count() != 1) {
    return invalid_argument_error("cloud packet must have one payload");
  }
  const BufferView& view = packet.payload(0);
  return decode_cloud(bytes_of(view), view.length());
}

// ---- scan.outlier_filter ----

class OutlierFilterNode final : public Node {
 public:
  static NodeDescriptor descriptor() {
    const OutlierOptions defaults;
    NodeDescriptor d;
    d.type_id = std::string(kOutlierFilterType);
    d.display_name = "Outlier filter";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p5";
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

  Status process(ProcessContext& ctx) override {
    const Packet* packet = ctx.input(0);
    if (packet == nullptr) {
      return {};
    }
    FE_ASSIGN_OR_RETURN(const Cloud in, cloud_of(*packet));
    OutlierStats stats;
    const Cloud out = filter_outliers(in, options_, stats);
    FE_RETURN_IF_ERROR(publish_with(
        ctx.phase(), kFinalCloudArtifact, path_,
        [&out](const std::string& file) { return write_preview_ply(file, out.blocks); }));
    Packet info;
    Metadata& m = info.metadata();
    FE_RETURN_IF_ERROR(copy_metadata(packet->metadata(), m));
    FE_RETURN_IF_ERROR(
        set_ints(m, {{"outliers.input", stats.input},
                     {"outliers.kept", stats.kept},
                     {"outliers.removed", stats.removed},
                     {"outliers.components", stats.components},
                     {"outliers.largest_component", stats.largest_component},
                     {"outliers.largest_removed_component", stats.largest_removed_component}}));
    FE_ASSIGN_OR_RETURN(Packet cloud, exact_packet("scan.filtered_cloud", encode_cloud(out)));
    FE_RETURN_IF_ERROR(ctx.emit(0, std::move(cloud)));
    return ctx.emit(1, std::move(info));
  }

 private:
  OutlierOptions options_;
  std::string path_;
};

// ---- scan.mesher ----

class MesherNode final : public Node {
 public:
  static NodeDescriptor descriptor() {
    const MeshOptions defaults;
    NodeDescriptor d;
    d.type_id = std::string(kMesherType);
    d.display_name = "Mesher";
    d.version = {1, 0, 0};
    d.implementation_version = "scanner-p5";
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
    path_ = value_or<std::string>(config.values, "path", "");
    return validate_mesh_options(options_);
  }

  Status process(ProcessContext& ctx) override {
    const Packet* packet = ctx.input(0);
    if (packet == nullptr) {
      return {};
    }
    FE_ASSIGN_OR_RETURN(const Cloud cloud, cloud_of(*packet));
    MeshStats stats;
    const TriangleMesh mesh = mesh_cloud(cloud, options_, stats);
    FE_RETURN_IF_ERROR(
        publish_with(ctx.phase(), kFinalMeshArtifact, path_,
                     [&mesh](const std::string& file) { return write_mesh_ply(file, mesh); }));
    Packet info;
    Metadata& m = info.metadata();
    FE_RETURN_IF_ERROR(
        set_ints(m, {{"mesh.points", stats.points},
                     {"mesh.tsdf_vertices", stats.tsdf_vertices},
                     {"mesh.blocks", stats.blocks},
                     {"mesh.cells", stats.cells},
                     {"mesh.vertices", stats.vertices},
                     {"mesh.triangles", stats.triangles},
                     {"mesh.shared_boundary_vertices", stats.shared_boundary_vertices}}));
    return ctx.emit(0, std::move(info));
  }

 private:
  MeshOptions options_;
  std::string path_;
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
    sections_["ba"]["rms_before_mm"] = "null";
    sections_["ba"]["rms_after_mm"] = "null";
    sections_["ba"]["max_correction_mm"] = "null";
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
