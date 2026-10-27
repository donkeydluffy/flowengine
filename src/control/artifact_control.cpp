// The Artifact Catalog through the Control API (flowengine/control/control.h;
// docs/control-api.md "Artifacts"): no response carries an absolute path. Downloads are
// short-lived, single-use tokens kept here; the service streams the content (FR-ART-005).
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/control/control.h"
#include "flowengine/engine.h"
#include "flowengine/status.h"

#include "control/control_core.h"
#include "internal/artifact_catalog.h"
#include "internal/clock.h"

namespace fe::control {

namespace {

std::string artifact_target(std::uint64_t id) {
  return "artifact " + std::to_string(id);
}

// What the catalog answers for an id it does not hold (ArtifactCatalog::entry()).
Status no_artifact(std::uint64_t id) {
  return not_found_error("artifact #" + std::to_string(id) + " is not in the catalog");
}

// The catalog entry of artifact `id` when `caller` holds `permission` on it
// (ControlCore::check_resource()); the catalog's error for an unknown id.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): action, then the id.
Result<CatalogEntry> artifact_for(detail::ControlCore& core, const ArtifactCatalog& catalog,
                                  const Principal& caller, Permission permission,
                                  std::string_view action, std::uint64_t id) {
  FE_ASSIGN_OR_RETURN(CatalogEntry entry, catalog.entry(id));
  FE_RETURN_IF_ERROR(core.check_resource(caller, permission, action, artifact_target(id),
                                         ResourceKind::Artifact, entry.info.name, no_artifact(id)));
  return entry;
}

// Download tokens are bound to the principal they were issued to: a gateway user and a token
// of the same name are different principals.
std::string principal_key(const Principal& caller) {
  return (caller.gateway.empty() ? "token:" : "gateway:") + caller.name;
}

// The recordings that hold an artifact (absolute directories) by their names under
// `recording_root`, never by path; outside it (or without one) by their last component.
std::vector<std::string> recording_names(const std::vector<std::string>& recordings,
                                         const std::string& recording_root) {
  std::vector<std::string> out;
  std::error_code error;
  const std::filesystem::path root =
      recording_root.empty() ? std::filesystem::path()
                             : std::filesystem::absolute(recording_root, error).lexically_normal();
  for (const std::string& recording : recordings) {
    const std::filesystem::path relative =
        std::filesystem::path(recording).lexically_relative(root);
    const bool under = !root.empty() && !error && !relative.empty() && *relative.begin() != "..";
    out.push_back(under ? relative.generic_string()
                        : std::filesystem::path(recording).filename().string());
  }
  return out;
}

ArtifactListing artifact_listing(const ArtifactCatalog& catalog, CatalogEntry entry,
                                 const std::string& recording_root) {
  ArtifactListing out;
  out.location = catalog.relative_uri(entry.info);
  out.handle = catalog.handle(entry.info.id);
  out.info = std::move(entry.info);
  out.pins = entry.pins;
  out.retains = entry.retains;
  out.recordings = recording_names(entry.recordings, recording_root);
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
    const bool wanted =
        info.id > query.after && (query.name.empty() || info.name == query.name) &&
        (query.type.empty() || info.type == query.type) &&
        (query.run_id == 0 || info.run_id == query.run_id) &&
        (!query.storage.has_value() || info.storage == *query.storage) &&
        (!query.state.has_value() || info.state == *query.state) &&
        (!query.pinned || entry.pins > 0) &&
        principal_allows(caller, Permission::Read, ResourceKind::Artifact, info.name);
    if (!wanted) {
      continue;
    }
    if (page.artifacts.size() == query.limit) {
      page.next = page.artifacts.back().info.id;
      break;
    }
    page.artifacts.push_back(
        artifact_listing(catalog, std::move(entry), core_->options_.recording_root));
  }
  return page;
}

Result<ArtifactListing> ControlPlane::artifact(const Principal& caller, std::uint64_t id) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Read, "artifacts.get"));
  const ArtifactCatalog catalog = core_->engine_->artifacts();
  FE_ASSIGN_OR_RETURN(CatalogEntry entry,
                      artifact_for(*core_, catalog, caller, Permission::Read, "artifacts.get", id));
  return artifact_listing(catalog, std::move(entry), core_->options_.recording_root);
}

Status ControlPlane::pin_artifact(const Principal& caller, std::uint64_t id) {
  constexpr std::string_view kAction = "artifacts.pin";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Operate, kAction));
  ArtifactCatalog catalog = core_->engine_->artifacts();
  const Result<CatalogEntry> entry =
      artifact_for(*core_, catalog, caller, Permission::Operate, kAction, id);
  if (!entry.ok() && entry.status().code() != StatusCode::NotFound) {
    return entry.status();  // PermissionDenied, audited
  }
  return core_->audit(
      caller, AuditClass::Artifact, kAction, artifact_target(id),
      entry.ok() ? relative_status(catalog.pin(id), catalog.directory()) : entry.status());
}

Status ControlPlane::unpin_artifact(const Principal& caller, std::uint64_t id) {
  constexpr std::string_view kAction = "artifacts.unpin";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Operate, kAction));
  ArtifactCatalog catalog = core_->engine_->artifacts();
  const Result<CatalogEntry> entry =
      artifact_for(*core_, catalog, caller, Permission::Operate, kAction, id);
  if (!entry.ok() && entry.status().code() != StatusCode::NotFound) {
    return entry.status();  // PermissionDenied, audited
  }
  return core_->audit(
      caller, AuditClass::Artifact, kAction, artifact_target(id),
      entry.ok() ? relative_status(catalog.unpin(id), catalog.directory()) : entry.status());
}

Status ControlPlane::delete_artifact(const Principal& caller, std::uint64_t id) {
  constexpr std::string_view kAction = "artifacts.delete";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Operate, kAction));
  ArtifactCatalog catalog = core_->engine_->artifacts();
  // Named in the audit record: the artifact is gone afterwards.
  const Result<CatalogEntry> entry =
      artifact_for(*core_, catalog, caller, Permission::Operate, kAction, id);
  if (!entry.ok() && entry.status().code() != StatusCode::NotFound) {
    return entry.status();  // PermissionDenied, audited
  }
  const Status status =
      entry.ok() ? relative_status(catalog.remove(id), catalog.directory()) : entry.status();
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

Result<ArtifactDownload> detail::ControlCore::issue_download(const Principal& caller,
                                                             std::string_view action,
                                                             std::uint64_t id, std::int64_t ttl_ns,
                                                             bool held) {
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, action));
  const auto fail = [&](const Status& status) {
    return audit(caller, AuditClass::Export, action, artifact_target(id), status);
  };
  if (ttl_ns <= 0 || ttl_ns > kMaxDownloadTtlNs) {
    return fail(invalid_argument_error(std::string(action) + ": \"ttlNs\" must be 1.." +
                                       std::to_string(kMaxDownloadTtlNs)));
  }
  const ArtifactCatalog catalog = engine_->artifacts();
  Result<CatalogEntry> entry = artifact_for(*this, catalog, caller, Permission::Debug, action, id);
  if (!entry.ok()) {
    return fail(entry.status());
  }
  const ArtifactInfo& info = entry->info;
  if (info.state != ArtifactState::Ok) {
    return fail(failed_precondition_error(artifact_target(id) + " is " +
                                          std::string(artifact_state_name(info.state))));
  }
  if (held && (!info.policy.remote_readable || !info.policy.shareable_across_runs)) {
    return fail(Status(StatusCode::PermissionDenied,
                       artifact_target(id) +
                           " is not exported to other engines (its policy needs remoteReadable "
                           "and shareableAcrossRuns)"));
  }
  ArtifactDownload download;
  download.token = random_token();
  download.path = "/v1/artifacts/download/" + download.token;
  download.expires_in_ns = ttl_ns;
  download.artifact = artifact_listing(catalog, *entry, options_.recording_root);
  {
    const std::scoped_lock lock(downloads_mutex_);
    const std::int64_t now = fe::detail::monotonic_ns();
    downloads_.erase(
        std::remove_if(downloads_.begin(), downloads_.end(),
                       [now](const DownloadGrant& grant) { return grant.expires_ns <= now; }),
        downloads_.end());
    if (downloads_.size() >= kMaxDownloads) {
      return fail(Status(StatusCode::ResourceExhausted,
                         std::to_string(kMaxDownloads) + " artifact downloads are outstanding"));
    }
    // The lease lapses with the token (D11): no sweep or delete removes the artifact before.
    if (held) {
      const Status leased = fe::detail::ArtifactAccess::core(catalog).lease(
          id, fe::detail::saturating_add(now, ttl_ns));
      if (!leased.ok()) {
        return fail(leased);
      }
    }
    downloads_.push_back({download.token, id, now + ttl_ns, principal_key(caller), held});
  }
  // Listed again with the lease, which shows in `retains`.
  if (held) {
    entry = catalog.entry(id);
    if (entry.ok()) {
      download.artifact =
          artifact_listing(catalog, std::move(entry).value(), options_.recording_root);
    }
  }
  // The token is the credential: never in the audit record.
  static_cast<void>(audit(caller, AuditClass::Export, action, artifact_target(id), {},
                          "'" + download.artifact.info.name + "' (" +
                              std::to_string(download.artifact.info.size) + " bytes), expires in " +
                              std::to_string(ttl_ns / 1'000'000) + " ms"));
  return download;
}

Result<ArtifactDownload> ControlPlane::download_artifact(const Principal& caller, std::uint64_t id,
                                                         std::int64_t ttl_ns) {
  return core_->issue_download(caller, "artifacts.download", id, ttl_ns, false);
}

Result<ArtifactDownload> ControlPlane::export_artifact(const Principal& caller, std::uint64_t id,
                                                       std::int64_t ttl_ns) {
  return core_->issue_download(caller, "artifacts.export", id, ttl_ns, true);
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters): token, then peer.
Result<RedeemedDownload> ControlPlane::redeem_download(const Principal& caller,
                                                       std::string_view token,
                                                       std::string_view peer) {
  // NOLINTEND(bugprone-easily-swappable-parameters)
  constexpr std::string_view kAction = "artifacts.fetch";
  FE_RETURN_IF_ERROR(authorize(caller, Permission::Debug, kAction));
  std::uint64_t id = 0;
  bool held = false;
  {
    const std::scoped_lock lock(core_->downloads_mutex_);
    auto& downloads = core_->downloads_;
    const std::int64_t now = fe::detail::monotonic_ns();
    for (auto it = downloads.begin(); it != downloads.end(); ++it) {
      if (detail::tokens_equal(it->token, token) && it->expires_ns > now &&
          it->principal == principal_key(caller)) {
        id = it->artifact;
        held = it->held;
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
  ArtifactCatalog catalog = core_->engine_->artifacts();
  Result<Artifact> artifact = catalog.find(id);
  Status status = artifact.status();
  if (artifact.ok() && artifact->info().state != ArtifactState::Ok) {
    status = failed_precondition_error(artifact_target(id) + " is " +
                                       std::string(artifact_state_name(artifact->info().state)));
  }
  // An export stays referenced while it streams (its lease covers the time until then).
  if (status.ok() && held) {
    status = fe::detail::ArtifactAccess::core(catalog).retain(id);
  }
  FE_RETURN_IF_ERROR(core_->audit(caller, AuditClass::Export, kAction, artifact_target(id), status,
                                  artifact.ok()
                                      ? detail + ", '" + artifact->info().name + "' (" +
                                            std::to_string(artifact->info().size) + " bytes)"
                                      : detail));
  return RedeemedDownload{*std::move(artifact), held};
}

void ControlPlane::release_download(std::uint64_t id) {
  fe::detail::ArtifactAccess::core(core_->engine_->artifacts()).release(id);
}

void ControlPlane::set_artifact_fetcher(ArtifactFetcher fetcher) {
  core_->engine_->artifacts().set_fetcher(std::move(fetcher));
}

}  // namespace fe::control
