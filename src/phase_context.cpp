// PhaseContext and the phase services behind it: candidate outputs, staging, rollback.
#include "flowengine/phase_context.h"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer_view.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "internal/artifact_catalog.h"
#include "internal/clock.h"
#include "internal/phase_services.h"

namespace fe {

std::string_view value_type_name(ValueType type) noexcept {
  switch (type) {
    case ValueType::Bool:
      return "Bool";
    case ValueType::Int:
      return "Int";
    case ValueType::Double:
      return "Double";
    case ValueType::String:
      return "String";
  }
  return "Unknown";
}

ValueType value_type_of(const MetadataValue& value) noexcept {
  if (std::holds_alternative<bool>(value)) {
    return ValueType::Bool;
  }
  if (std::holds_alternative<std::int64_t>(value)) {
    return ValueType::Int;
  }
  if (std::holds_alternative<double>(value)) {
    return ValueType::Double;
  }
  return ValueType::String;
}

namespace detail {
namespace {

Status closed_error() {
  return failed_precondition_error("the phase no longer accepts outputs (its graph run ended)");
}

}  // namespace

std::string phase_dir_name(PhaseKind phase) {
  std::string name(phase_kind_name(phase));
  std::transform(name.begin(), name.end(), name.begin(), [](char c) {
    return c >= 'A' && c <= 'Z' ? static_cast<char>(c - 'A' + 'a') : c;
  });
  return name;
}

PhaseServices::PhaseServices(PhaseSetup setup) : setup_(std::move(setup)) {}

const MetadataValue* PhaseServices::input_value(std::string_view name) const noexcept {
  const auto it = setup_.input_values.find(name);
  return it != setup_.input_values.end() ? &it->second : nullptr;
}

Artifact PhaseServices::input_artifact(std::string_view name) const {
  const auto it = setup_.input_artifacts.find(name);
  return it != setup_.input_artifacts.end() ? it->second : Artifact();
}

const ArtifactDecl* PhaseServices::find_artifact_decl(std::string_view name) const noexcept {
  for (const ArtifactDecl& decl : setup_.options->artifacts) {
    if (decl.name == name) {
      return &decl;
    }
  }
  return nullptr;
}

Status PhaseServices::writable_locked() const {
  return closed_ ? closed_error() : Status();
}

Status PhaseServices::prepare_only_locked() const {
  if (setup_.phase != PhaseKind::Prepare) {
    return failed_precondition_error("PreparedRunContext content is set by the Prepare phase only");
  }
  return writable_locked();
}

Status PhaseServices::set_value(std::string_view key, MetadataValue value) {
  const auto& decls = setup_.options->values;
  const auto decl =
      std::find_if(decls.begin(), decls.end(), [key](const ValueDecl& d) { return d.key == key; });
  if (decl == decls.end()) {
    return not_found_error("phase " + std::string(phase_kind_name(setup_.phase)) +
                           " does not declare value '" + std::string(key) + "'");
  }
  if (value_type_of(value) != decl->type) {
    return invalid_argument_error("value '" + std::string(key) + "' is declared " +
                                  std::string(value_type_name(decl->type)) + ", got " +
                                  std::string(value_type_name(value_type_of(value))));
  }
  const std::scoped_lock lock(mutex_);
  FE_RETURN_IF_ERROR(writable_locked());
  values_.insert_or_assign(std::string(key), std::move(value));
  return {};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node, then artifact name.
Status PhaseServices::publish_artifact(std::string_view node, std::string_view name,
                                       BufferView data, std::uint64_t config_epoch) {
  const ArtifactDecl* decl = find_artifact_decl(name);
  if (decl == nullptr) {
    return not_found_error("phase " + std::string(phase_kind_name(setup_.phase)) +
                           " does not declare artifact '" + std::string(name) + "'");
  }
  if (decl->storage != StorageDomain::Memory) {
    return invalid_argument_error("artifact '" + std::string(name) +
                                  "' is declared with File storage; use create_file_artifact()");
  }
  if (!data.valid()) {
    return invalid_argument_error("artifact '" + std::string(name) + "': empty buffer view");
  }
  const std::uint64_t checksum = fnv1a(kFnvOffset, data.data(), data.length());
  const std::scoped_lock lock(mutex_);
  FE_RETURN_IF_ERROR(writable_locked());
  if (memory_.find(name) != memory_.end()) {
    return {StatusCode::AlreadyExists, "artifact '" + std::string(name) + "' is already published"};
  }
  memory_.emplace(std::string(name), MemoryCandidate{std::string(node), std::move(data), checksum,
                                                     config_epoch, exporting_});
  return {};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node, then artifact name.
Result<std::string> PhaseServices::create_file_artifact(std::string_view node,
                                                        std::string_view name,
                                                        std::uint64_t config_epoch) {
  const ArtifactDecl* decl = find_artifact_decl(name);
  if (decl == nullptr) {
    return not_found_error("phase " + std::string(phase_kind_name(setup_.phase)) +
                           " does not declare artifact '" + std::string(name) + "'");
  }
  if (decl->storage != StorageDomain::File) {
    return invalid_argument_error("artifact '" + std::string(name) +
                                  "' is declared with Memory storage; use publish_artifact()");
  }
  const std::scoped_lock lock(mutex_);
  FE_RETURN_IF_ERROR(writable_locked());
  if (files_.find(name) != files_.end()) {
    return Status(StatusCode::AlreadyExists,
                  "file artifact '" + std::string(name) + "' was already created");
  }
  const std::filesystem::path staging =
      std::filesystem::path(setup_.artifact_directory) / std::string(kStagingDirectory);
  std::error_code error;
  std::filesystem::create_directories(staging, error);
  if (error) {
    return internal_error("cannot create '" + staging.string() + "': " + error.message());
  }
  // The stamp keeps names of processes sharing the directory apart (run ids are only
  // process-unique).
  const std::string file = "run-" + std::to_string(setup_.run_id) + "-" +
                           std::to_string(static_cast<std::uint64_t>(monotonic_ns())) + "-" +
                           phase_dir_name(setup_.phase) + "-a" + std::to_string(setup_.attempt) +
                           "-" + std::string(name) + ".tmp";
  std::string path = (staging / file).string();
  files_.emplace(std::string(name),
                 FileCandidate{std::string(node), path, false, 0, 0, config_epoch, false});
  return path;
}

Status PhaseServices::publish_file_artifact(std::string_view name) {
  std::string path;
  {
    const std::scoped_lock lock(mutex_);
    FE_RETURN_IF_ERROR(writable_locked());
    const auto it = files_.find(name);
    if (it == files_.end()) {
      return not_found_error("file artifact '" + std::string(name) +
                             "': create_file_artifact() was not called");
    }
    if (it->second.published) {
      return {StatusCode::AlreadyExists,
              "artifact '" + std::string(name) + "' is already published"};
    }
    path = it->second.temp_path;
  }
  // Size and FNV-1a only: stage() digests the committed content again, SHA-256 included.
  FE_ASSIGN_OR_RETURN(const FileDigest digest, digest_file(path, false));
  const std::scoped_lock lock(mutex_);
  FE_RETURN_IF_ERROR(writable_locked());
  FileCandidate& candidate = files_.find(name)->second;
  if (candidate.published) {
    return {StatusCode::AlreadyExists, "artifact '" + std::string(name) + "' is already published"};
  }
  candidate.published = true;
  candidate.exported = exporting_;
  candidate.size = digest.size;
  candidate.checksum = digest.checksum;
  return {};
}

Status PhaseServices::register_rollback(std::string description, RollbackAction action) {
  if (!action) {
    return invalid_argument_error("rollback action '" + description + "' is empty");
  }
  const std::scoped_lock lock(mutex_);
  FE_RETURN_IF_ERROR(writable_locked());
  rollbacks_.push_back({std::move(description), std::move(action)});
  return {};
}

Status PhaseServices::add_device(std::string device, std::map<std::string, ParamValue> params) {
  const std::scoped_lock lock(mutex_);
  FE_RETURN_IF_ERROR(prepare_only_locked());
  if (!params.empty()) {
    device_params_[device] = std::move(params);
  }
  devices_.push_back(std::move(device));
  return {};
}

Status PhaseServices::set_prepared(PreparedSection section, std::string_view key,
                                   MetadataValue value) {
  if (key.empty()) {
    return invalid_argument_error("PreparedRunContext key must not be empty");
  }
  const std::scoped_lock lock(mutex_);
  FE_RETURN_IF_ERROR(prepare_only_locked());
  sections_[section].insert_or_assign(std::string(key), std::move(value));
  return {};
}

Status PhaseServices::set_output_location(std::string location) {
  const std::scoped_lock lock(mutex_);
  FE_RETURN_IF_ERROR(prepare_only_locked());
  output_location_ = std::move(location);
  return {};
}

void PhaseServices::request_cancel(CancelReason reason) noexcept {
  CancelReason expected = CancelReason::None;
  (void)cancel_.compare_exchange_strong(expected, reason, std::memory_order_acq_rel);
}

void PhaseServices::begin_freeze(const FreezePoint& point) {
  const std::scoped_lock lock(mutex_);
  freeze_ = FreezeRecord{};
  freeze_.attempted = true;
  freeze_.point = point;
}

void PhaseServices::freeze_prepared() {
  const std::scoped_lock lock(mutex_);
  freeze_.prepared = true;
}

void PhaseServices::begin_export(const FreezePoint& point) {
  const std::scoped_lock lock(mutex_);
  freeze_.point = point;
  exporting_ = true;
}

void PhaseServices::end_freeze(const Status& status) {
  const std::scoped_lock lock(mutex_);
  exporting_ = false;
  freeze_.frozen = status.ok();
  freeze_.error = status;
}

FreezeRecord PhaseServices::freeze_record() const {
  const std::scoped_lock lock(mutex_);
  return freeze_;
}

void PhaseServices::close() noexcept {
  const std::scoped_lock lock(mutex_);
  closed_ = true;
}

Status PhaseServices::validate() {
  const std::scoped_lock lock(mutex_);
  for (const ValueDecl& decl : setup_.options->values) {
    if (decl.required && values_.find(decl.key) == values_.end()) {
      return failed_precondition_error("required value '" + decl.key + "' was not produced");
    }
  }
  for (const ArtifactDecl& decl : setup_.options->artifacts) {
    const bool published =
        decl.storage == StorageDomain::Memory
            ? memory_.find(decl.name) != memory_.end()
            : files_.find(decl.name) != files_.end() && files_.find(decl.name)->second.published;
    if (decl.required && !published) {
      return failed_precondition_error("required artifact '" + decl.name + "' was not published");
    }
  }
  // Files created but never published are not part of the result.
  for (auto it = files_.begin(); it != files_.end();) {
    if (!it->second.published) {
      FE_RETURN_IF_ERROR(remove_file(it->second.temp_path));
      it = files_.erase(it);
    } else {
      ++it;
    }
  }
  return {};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): declaration, producer, epoch, export.
ArtifactInfo PhaseServices::base_info(const ArtifactDecl& decl, const std::string& node,
                                      std::uint64_t config_epoch, bool exported) const {
  ArtifactInfo info;
  info.name = decl.name;
  info.type = decl.type;
  info.schema_version = decl.schema_version;
  info.run_id = setup_.run_id;
  info.phase = setup_.phase;
  info.attempt = setup_.attempt;
  info.producer_node = node;
  info.storage = decl.storage;
  info.config_epoch = config_epoch;
  const auto policy = setup_.options->artifact_policies.find(decl.name);
  if (policy != setup_.options->artifact_policies.end()) {
    info.policy = policy->second;
  }
  if (exported && freeze_.frozen) {
    info.freeze = freeze_.point;
  }
  return info;
}

Result<StagedOutputs> PhaseServices::stage(CatalogCore& catalog) {
  const std::scoped_lock lock(mutex_);
  const std::int64_t committed_ns = wall_clock_ns();
  StagedOutputs staged;
  staged.values = values_;
  for (const auto& entry : memory_) {
    auto data = std::make_shared<ArtifactData>();
    data->info = base_info(*find_artifact_decl(entry.first), entry.second.node,
                           entry.second.config_epoch, entry.second.exported);
    data->info.id = catalog.reserve_id();
    data->info.uri = "memory://run-" + std::to_string(setup_.run_id) + "/" +
                     phase_dir_name(setup_.phase) + "/" + entry.first;
    data->info.size = entry.second.data.length();
    data->info.checksum = entry.second.checksum;
    data->info.committed_wall_ns = committed_ns;
    data->data = entry.second.data;
    staged.artifacts.emplace(entry.first, ArtifactAccess::make(data));
    staged.catalog_entries.push_back(std::move(data));
  }
  if (!files_.empty()) {
    const std::filesystem::path directory = std::filesystem::path(setup_.artifact_directory) /
                                            ("run-" + std::to_string(setup_.run_id)) /
                                            phase_dir_name(setup_.phase);
    std::error_code error;
    std::filesystem::create_directories(directory, error);
    if (error) {
      return internal_error("cannot create '" + directory.string() + "': " + error.message());
    }
    for (const auto& entry : files_) {
      const std::string final_path = (directory / entry.first).string();
      // Never replace an existing file (e.g. another process sharing the directory).
      if (std::filesystem::exists(final_path, error) || error) {
        return Status(StatusCode::AlreadyExists, "cannot commit artifact '" + entry.first + "': '" +
                                                     final_path + "' already exists");
      }
      // The checksum registered is that of the content committed (the node may have
      // written the file again after publishing it).
      FE_ASSIGN_OR_RETURN(const FileDigest digest, digest_file(entry.second.temp_path));
      std::filesystem::rename(entry.second.temp_path, final_path, error);
      if (error) {
        return internal_error("cannot commit artifact '" + entry.first + "' to '" + final_path +
                              "': " + error.message());
      }
      staged_files_.push_back(final_path);
      auto data = std::make_shared<ArtifactData>();
      data->info = base_info(*find_artifact_decl(entry.first), entry.second.node,
                             entry.second.config_epoch, entry.second.exported);
      data->info.id = catalog.reserve_id();
      data->info.uri = final_path;
      data->info.size = digest.size;
      data->info.checksum = digest.checksum;
      data->info.sha256 = digest.sha256;
      data->info.committed_wall_ns = committed_ns;
      staged.artifacts.emplace(entry.first, ArtifactAccess::make(data));
      staged.catalog_entries.push_back(std::move(data));
    }
  }
  return staged;
}

std::shared_ptr<const PreparedRunContext> PhaseServices::build_prepared(
    const StagedOutputs& staged) const {
  auto prepared = std::make_shared<PreparedRunContext>();
  prepared->run_id = setup_.run_id;
  prepared->plan_revision = setup_.plan_revision;
  prepared->values = staged.values;
  prepared->artifacts = staged.artifacts;
  const std::scoped_lock lock(mutex_);
  prepared->devices = devices_;
  prepared->device_params = device_params_;
  const auto section = [this](PreparedSection kind) {
    const auto it = sections_.find(kind);
    return it != sections_.end() ? it->second : ContextValues{};
  };
  prepared->resource_bindings = section(PreparedSection::ResourceBindings);
  prepared->resolved_params = section(PreparedSection::ResolvedParams);
  prepared->clock_mapping = section(PreparedSection::ClockMapping);
  prepared->report = section(PreparedSection::Report);
  prepared->output_location = output_location_;
  return prepared;
}

void PhaseServices::mark_committed() noexcept {
  const std::scoped_lock lock(mutex_);
  closed_ = true;
  rolled_back_ = true;
  staged_files_.clear();
  rollbacks_.clear();
}

RollbackReport PhaseServices::rollback() {
  RollbackReport report;
  std::vector<Rollback> actions;
  {
    const std::scoped_lock lock(mutex_);
    closed_ = true;
    if (rolled_back_) {
      return report;
    }
    rolled_back_ = true;
    const auto note = [&report](const Status& status) {
      if (!status.ok() && report.error.ok()) {
        report.error = status;
      }
    };
    for (const auto& entry : memory_) {
      report.discarded.push_back(entry.first);
    }
    memory_.clear();
    for (const auto& entry : files_) {
      report.discarded.push_back(entry.first);
      note(remove_file(entry.second.temp_path));
    }
    files_.clear();
    for (const std::string& path : staged_files_) {
      note(remove_file(path));
    }
    staged_files_.clear();
    values_.clear();
    actions.swap(rollbacks_);
  }
  // Reverse registration order; no lock held while user code runs.
  for (auto it = actions.rbegin(); it != actions.rend(); ++it) {
    ++report.actions;
    const Status status = it->action();
    if (!status.ok() && report.error.ok()) {
      report.error = Status(
          status.code(), "rollback action '" + it->description + "' failed: " + status.message());
    }
  }
  return report;
}

}  // namespace detail

// ---- PhaseContext ----

namespace {

Status no_phase() {
  return failed_precondition_error("not running as a Run Plan phase");
}

}  // namespace

std::uint64_t PhaseContext::run_id() const noexcept {
  return services_ != nullptr ? services_->run_id() : 0;
}

PhaseKind PhaseContext::phase() const noexcept {
  return services_ != nullptr ? services_->phase() : PhaseKind::Main;
}

std::uint32_t PhaseContext::attempt() const noexcept {
  return services_ != nullptr ? services_->attempt() : 0;
}

bool PhaseContext::cancelled() const noexcept {
  return services_ != nullptr && services_->cancel_requested();
}

Status PhaseContext::failure() const {
  return services_ != nullptr ? services_->failure() : Status();
}

const MetadataValue* PhaseContext::input_value(std::string_view name) const noexcept {
  return services_ != nullptr ? services_->input_value(name) : nullptr;
}

Artifact PhaseContext::input_artifact(std::string_view name) const {
  return services_ != nullptr ? services_->input_artifact(name) : Artifact();
}

const FreezePoint* PhaseContext::input_snapshot() const noexcept {
  return services_ != nullptr ? services_->snapshot() : nullptr;
}

const PreparedRunContext* PhaseContext::prepared() const noexcept {
  return services_ != nullptr ? services_->prepared() : nullptr;
}

Status PhaseContext::set_value(std::string_view key, MetadataValue value) {
  return services_ != nullptr ? services_->set_value(key, std::move(value)) : no_phase();
}

Status PhaseContext::publish_artifact(std::string_view name, BufferView data) {
  return services_ != nullptr
             ? services_->publish_artifact(node_, name, std::move(data), config_epoch_)
             : no_phase();
}

Result<std::string> PhaseContext::create_file_artifact(std::string_view name) {
  if (services_ == nullptr) {
    return no_phase();
  }
  return services_->create_file_artifact(node_, name, config_epoch_);
}

Status PhaseContext::publish_file_artifact(std::string_view name) {
  return services_ != nullptr ? services_->publish_file_artifact(name) : no_phase();
}

Status PhaseContext::register_rollback(std::string description, RollbackAction action) {
  return services_ != nullptr
             ? services_->register_rollback(std::move(description), std::move(action))
             : no_phase();
}

Status PhaseContext::add_device(std::string device, std::map<std::string, ParamValue> params) {
  return services_ != nullptr ? services_->add_device(std::move(device), std::move(params))
                              : no_phase();
}

Status PhaseContext::set_prepared(PreparedSection section, std::string_view key,
                                  MetadataValue value) {
  return services_ != nullptr ? services_->set_prepared(section, key, std::move(value))
                              : no_phase();
}

Status PhaseContext::set_output_location(std::string location) {
  return services_ != nullptr ? services_->set_output_location(std::move(location)) : no_phase();
}

// ---- Node contexts ----

PhaseContext LifecycleContext::phase() const noexcept {
  return detail::PhaseAccess::make(phase_, instance_id_, config().epoch);
}

const FreezePoint& FreezeContext::point() const noexcept {
  static const FreezePoint kNone;
  return point_ != nullptr ? *point_ : kNone;
}

}  // namespace fe
