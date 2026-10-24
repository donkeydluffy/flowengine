// The Artifact Catalog through the Control API (flowengine/control/control.h;
// docs/control-api.md "Artifacts"): no response carries an absolute path.
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>

#include "flowengine/artifact.h"
#include "flowengine/control/control.h"
#include "flowengine/engine.h"
#include "flowengine/status.h"

#include "control/control_core.h"

namespace fe::control {

namespace {

std::string artifact_target(std::uint64_t id) {
  return "artifact " + std::to_string(id);
}

ArtifactListing artifact_listing(const ArtifactCatalog& catalog, CatalogEntry entry) {
  ArtifactListing out;
  out.location = catalog.relative_uri(entry.info);
  out.info = std::move(entry.info);
  out.pins = entry.pins;
  out.retains = entry.retains;
  return out;
}

// `status` with the artifact directory ("<dir>/" or "<dir>\\") taken out of its message.
Status relative_status(const Status& status, const std::string& directory) {
  if (status.ok() || directory.empty()) {
    return status;
  }
  std::string base = directory;
  while (base.size() > 1 && (base.back() == '/' || base.back() == '\\')) {
    base.pop_back();
  }
  std::string message = status.message();
  for (const std::string& root : {base + "/", base + "\\"}) {
    for (std::size_t at = message.find(root); at != std::string::npos; at = message.find(root)) {
      message.replace(at, root.size(), "");
    }
  }
  return {status.code(), message};
}

}  // namespace

Result<ArtifactPage> ControlPlane::artifacts(const Principal& caller, const ArtifactQuery& query) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "artifacts.list"));
  if (query.limit == 0 || query.limit > kMaxArtifactPage) {
    return invalid_argument_error("artifacts.list: \"limit\" must be 1.." +
                                  std::to_string(kMaxArtifactPage));
  }
  const ArtifactCatalog catalog = core_->engine_->artifacts();
  ArtifactPage page;
  for (CatalogEntry& entry : catalog.entries()) {
    const ArtifactInfo& info = entry.info;
    const bool wanted = info.id > query.after && (query.name.empty() || info.name == query.name) &&
                        (query.type.empty() || info.type == query.type) &&
                        (query.run_id == 0 || info.run_id == query.run_id) &&
                        (!query.storage.has_value() || info.storage == *query.storage) &&
                        (!query.state.has_value() || info.state == *query.state) &&
                        (!query.pinned || entry.pins > 0);
    if (!wanted) {
      continue;
    }
    if (page.artifacts.size() == query.limit) {
      page.next = page.artifacts.back().info.id;
      break;
    }
    page.artifacts.push_back(artifact_listing(catalog, std::move(entry)));
  }
  return page;
}

Result<ArtifactListing> ControlPlane::artifact(const Principal& caller, std::uint64_t id) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "artifacts.get"));
  const ArtifactCatalog catalog = core_->engine_->artifacts();
  FE_ASSIGN_OR_RETURN(CatalogEntry entry, catalog.entry(id));
  return artifact_listing(catalog, std::move(entry));
}

Status ControlPlane::pin_artifact(const Principal& caller, std::uint64_t id) {
  constexpr std::string_view kAction = "artifacts.pin";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Operate, kAction));
  ArtifactCatalog catalog = core_->engine_->artifacts();
  return core_->audit(caller, AuditClass::Artifact, kAction, artifact_target(id),
                      relative_status(catalog.pin(id), catalog.directory()));
}

Status ControlPlane::unpin_artifact(const Principal& caller, std::uint64_t id) {
  constexpr std::string_view kAction = "artifacts.unpin";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Operate, kAction));
  ArtifactCatalog catalog = core_->engine_->artifacts();
  return core_->audit(caller, AuditClass::Artifact, kAction, artifact_target(id),
                      relative_status(catalog.unpin(id), catalog.directory()));
}

Status ControlPlane::delete_artifact(const Principal& caller, std::uint64_t id) {
  constexpr std::string_view kAction = "artifacts.delete";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Operate, kAction));
  ArtifactCatalog catalog = core_->engine_->artifacts();
  // Named in the audit record: the artifact is gone afterwards.
  const Result<CatalogEntry> entry = catalog.entry(id);
  const Status status = relative_status(catalog.remove(id), catalog.directory());
  return core_->audit(
      caller, AuditClass::Artifact, kAction, artifact_target(id), status,
      entry.ok() ? "'" + entry->info.name + "' (" + entry->info.type + ")" : std::string());
}

}  // namespace fe::control
