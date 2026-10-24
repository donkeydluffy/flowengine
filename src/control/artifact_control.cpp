// The Artifact Catalog through the Control API (flowengine/control/control.h;
// docs/control-api.md "Artifacts"): no response carries an absolute path. Downloads are
// short-lived, single-use tokens kept here; the service streams the content (FR-ART-005).
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/control/control.h"
#include "flowengine/engine.h"
#include "flowengine/status.h"

#include "control/control_core.h"
#include "internal/clock.h"

namespace fe::control {

namespace {

std::string artifact_target(std::uint64_t id) {
  return "artifact " + std::to_string(id);
}

ArtifactListing artifact_listing(const ArtifactCatalog& catalog, CatalogEntry entry) {
  ArtifactListing out;
  out.location = catalog.relative_uri(entry.info);
  out.handle = catalog.handle(entry.info.id);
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
  if (status.ok()) {
    // Its download tokens are revoked.
    const std::scoped_lock lock(core_->downloads_mutex_);
    auto& downloads = core_->downloads_;
    downloads.erase(std::remove_if(downloads.begin(), downloads.end(),
                                   [id](const detail::ControlCore::DownloadGrant& grant) {
                                     return grant.artifact == id;
                                   }),
                    downloads.end());
  }
  return core_->audit(
      caller, AuditClass::Artifact, kAction, artifact_target(id), status,
      entry.ok() ? "'" + entry->info.name + "' (" + entry->info.type + ")" : std::string());
}

Result<ArtifactDownload> ControlPlane::download_artifact(const Principal& caller, std::uint64_t id,
                                                         std::int64_t ttl_ns) {
  constexpr std::string_view kAction = "artifacts.download";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, kAction));
  const auto fail = [&](const Status& status) {
    return core_->audit(caller, AuditClass::Export, kAction, artifact_target(id), status);
  };
  if (ttl_ns <= 0 || ttl_ns > kMaxDownloadTtlNs) {
    return fail(invalid_argument_error("artifacts.download: \"ttlNs\" must be 1.." +
                                       std::to_string(kMaxDownloadTtlNs)));
  }
  const ArtifactCatalog catalog = core_->engine_->artifacts();
  Result<CatalogEntry> entry = catalog.entry(id);
  if (!entry.ok()) {
    return fail(entry.status());
  }
  if (entry->info.state != ArtifactState::Ok) {
    return fail(failed_precondition_error(artifact_target(id) + " is " +
                                          std::string(artifact_state_name(entry->info.state))));
  }
  ArtifactDownload download;
  download.token = detail::random_token();
  download.path = "/v1/artifacts/download/" + download.token;
  download.expires_in_ns = ttl_ns;
  download.artifact = artifact_listing(catalog, std::move(entry).value());
  {
    const std::scoped_lock lock(core_->downloads_mutex_);
    auto& downloads = core_->downloads_;
    const std::int64_t now = fe::detail::monotonic_ns();
    downloads.erase(std::remove_if(downloads.begin(), downloads.end(),
                                   [now](const detail::ControlCore::DownloadGrant& grant) {
                                     return grant.expires_ns <= now;
                                   }),
                    downloads.end());
    if (downloads.size() >= kMaxDownloads) {
      return fail(Status(StatusCode::ResourceExhausted,
                         std::to_string(kMaxDownloads) + " artifact downloads are outstanding"));
    }
    downloads.push_back({download.token, id, now + ttl_ns, caller.name});
  }
  // The token is the credential: never in the audit record.
  static_cast<void>(core_->audit(
      caller, AuditClass::Export, kAction, artifact_target(id), {},
      "'" + download.artifact.info.name + "' (" + std::to_string(download.artifact.info.size) +
          " bytes), expires in " + std::to_string(ttl_ns / 1'000'000) + " ms"));
  return download;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): token, then peer.
Result<Artifact> ControlPlane::redeem_download(const Principal& caller, std::string_view token,
                                               std::string_view peer) {
  constexpr std::string_view kAction = "artifacts.fetch";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, kAction));
  std::uint64_t id = 0;
  {
    const std::scoped_lock lock(core_->downloads_mutex_);
    auto& downloads = core_->downloads_;
    const std::int64_t now = fe::detail::monotonic_ns();
    for (auto it = downloads.begin(); it != downloads.end(); ++it) {
      if (detail::tokens_equal(it->token, token) && it->expires_ns > now &&
          it->principal == caller.name) {
        id = it->artifact;
        downloads.erase(it);
        break;
      }
    }
  }
  const std::string detail = "from " + std::string(peer);
  if (id == 0) {
    return core_->audit(caller, AuditClass::Export, kAction, "download token",
                        not_found_error("unknown, used or expired download token"), detail);
  }
  const ArtifactCatalog catalog = core_->engine_->artifacts();
  Result<Artifact> artifact = catalog.find(id);
  Status status = artifact.status();
  if (artifact.ok() && artifact->info().state != ArtifactState::Ok) {
    status = failed_precondition_error(artifact_target(id) + " is " +
                                       std::string(artifact_state_name(artifact->info().state)));
  }
  FE_RETURN_IF_ERROR(core_->audit(caller, AuditClass::Export, kAction, artifact_target(id), status,
                                  artifact.ok()
                                      ? detail + ", '" + artifact->info().name + "' (" +
                                            std::to_string(artifact->info().size) + " bytes)"
                                      : detail));
  return artifact;
}

}  // namespace fe::control
