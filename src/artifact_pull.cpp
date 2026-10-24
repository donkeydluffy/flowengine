// Cross-Run bindings by handle (PhaseBinding::handle) and the cached copies of other engines'
// artifacts (D11; flowengine/artifact.h "Artifacts of other engines").
#include <cstdint>
#include <filesystem>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <system_error>
#include <utility>

#include "flowengine/artifact.h"
#include "flowengine/log.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "internal/artifact_catalog.h"
#include "internal/clock.h"

namespace fe::detail {

namespace {

std::string id_text(std::uint64_t id) {
  return "artifact #" + std::to_string(id);
}

// Why `info` is not what `binding` expects (name, phase, contract, state); empty when it is.
std::string mismatch(const PhaseBinding& binding, const ArtifactInfo& info) {
  if (info.name != binding.source) {
    return "is named '" + info.name + "', not '" + binding.source + "'";
  }
  if (info.phase != binding.from) {
    return "comes from phase " + std::string(phase_kind_name(info.phase)) + ", not " +
           std::string(phase_kind_name(binding.from));
  }
  if (info.type != binding.artifact_type || info.schema_version != binding.schema_version ||
      info.storage != binding.storage) {
    return "is " + info.type + " v" + std::to_string(info.schema_version) + " (" +
           std::string(storage_domain_name(info.storage)) + "), the binding expects " +
           binding.artifact_type + " v" + std::to_string(binding.schema_version) + " (" +
           std::string(storage_domain_name(binding.storage)) + ")";
  }
  if (info.state != ArtifactState::Ok) {
    return "is " + std::string(artifact_state_name(info.state));
  }
  return {};
}

}  // namespace

Result<Artifact> CatalogCore::bind_handle(const PhaseBinding& binding) {
  FE_ASSIGN_OR_RETURN(const ArtifactHandle handle, parse_artifact_handle(binding.handle));
  if (handle.engine != engine_id_) {
    ArtifactFetcher fetcher;
    {
      const std::scoped_lock lock(mutex_);
      fetcher = fetcher_;
    }
    if (!fetcher) {
      return failed_precondition_error(
          binding.handle +
          ": this engine cannot fetch artifacts of other engines (an engine manager, "
          "flowengine-service --manage, can)");
    }
    return bind_foreign(binding, handle, fetcher);
  }
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(handle.id);
  if (it == entries_.end()) {
    return not_found_error(binding.handle + ": " + id_text(handle.id) + " is not in the catalog");
  }
  const ArtifactInfo& info = it->second.data->info;
  std::string problem = mismatch(binding, info);
  if (problem.empty() && !info.policy.shareable_across_runs) {
    problem = "is not shareable across Runs";
  }
  if (problem.empty() && unsettled_runs_.count(info.run_id) != 0) {
    problem = "belongs to a Run that has not succeeded yet (failure cleanup Delete)";
  }
  if (!problem.empty()) {
    return failed_precondition_error(binding.handle + ": " + id_text(handle.id) + " " + problem);
  }
  ++it->second.retains;
  return ArtifactAccess::make(it->second.data);
}

Result<Artifact> CatalogCore::bind_foreign(const PhaseBinding& binding,
                                           const ArtifactHandle& handle,
                                           const ArtifactFetcher& fetcher) {
  const std::string origin = format_artifact_handle(handle.engine, handle.id);
  std::optional<Artifact> cached;
  std::uint64_t id = 0;
  std::string temporary;
  // Checks what the other engine lists before anything is fetched, and picks the cached copy
  // or the staging file.
  const auto destination = [&](const ArtifactInfo& listed) -> Result<std::string> {
    if (!listed.policy.remote_readable || !listed.policy.shareable_across_runs) {
      return Status(StatusCode::PermissionDenied,
                    "the artifact is not exported to other engines (its policy needs "
                    "remoteReadable and shareableAcrossRuns)");
    }
    const std::string problem = mismatch(binding, listed);
    if (!problem.empty()) {
      return failed_precondition_error("the artifact " + problem);
    }
    if (listed.sha256.empty()) {
      return failed_precondition_error("the artifact has no SHA-256 to verify a copy against");
    }
    Result<Artifact> hit = retain_cached(origin, listed.sha256);
    if (hit.ok()) {
      cached = *std::move(hit);
      return std::string();
    }
    id = reserve_id();
    const std::filesystem::path staging =
        std::filesystem::path(directory_) / std::string(kStagingDirectory);
    std::error_code error;
    std::filesystem::create_directories(staging, error);
    if (error) {
      return internal_error("cannot create the staging directory: " + error.message());
    }
    temporary = (staging / ("cache-" + std::to_string(id) + ".tmp")).string();
    return temporary;
  };
  const Result<ArtifactInfo> listed = fetcher(handle, destination);
  if (!listed.ok() || (!cached.has_value() && temporary.empty())) {
    if (!temporary.empty()) {
      (void)remove_file(temporary);
    }
    if (cached.has_value()) {
      release(cached->info().id);
    }
    const Status failed =
        listed.ok() ? internal_error("the fetcher delivered no content") : listed.status();
    return Status(failed.code(), origin + ": " + relative_text(failed.message()));
  }
  if (cached.has_value()) {
    log(LogLevel::Info,
        id_text(cached->info().id) + " ('" + cached->info().name + "'): cached copy of " + origin);
    return *std::move(cached);
  }
  Result<Artifact> registered = register_cached(*listed, origin, id, temporary);
  if (!registered.ok()) {
    return Status(registered.status().code(), origin + ": " + registered.status().message());
  }
  return registered;
}

Result<Artifact> CatalogCore::retain_cached(const std::string& origin, const std::string& sha256) {
  const std::scoped_lock lock(mutex_);
  for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
    const ArtifactInfo& info = it->second.data->info;
    if (info.origin == origin && info.sha256 == sha256 && info.state == ArtifactState::Ok) {
      ++it->second.retains;
      return ArtifactAccess::make(it->second.data);
    }
  }
  return not_found_error("no cached copy of " + origin);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the origin, then the staging file.
Result<Artifact> CatalogCore::register_cached(const ArtifactInfo& listed, const std::string& origin,
                                              std::uint64_t id, const std::string& temporary) {
  const Result<FileDigest> digest = digest_file(temporary);
  std::string problem;
  if (!digest.ok()) {
    problem = "the fetched copy cannot be read";
  } else if (digest->size != listed.size) {
    problem = "fetched " + std::to_string(digest->size) + " bytes, the artifact has " +
              std::to_string(listed.size);
  } else if (digest->checksum != listed.checksum) {
    problem = "the FNV-1a checksum of the fetched copy differs";
  } else if (digest->sha256.empty()) {
    problem = "this engine cannot compute SHA-256 to verify the fetched copy";
  } else if (digest->sha256 != listed.sha256) {
    problem = "the SHA-256 of the fetched copy differs";
  }
  if (!problem.empty()) {
    (void)remove_file(temporary);
    return Status(StatusCode::DataLoss, problem + "; not cached");
  }
  const std::filesystem::path cache =
      std::filesystem::path(directory_) / std::string(kCacheDirectory);
  const std::filesystem::path target = cache / std::to_string(id);
  std::error_code error;
  std::filesystem::create_directories(cache, error);
  if (!error) {
    std::filesystem::rename(temporary, target, error);
  }
  if (error) {
    (void)remove_file(temporary);
    return internal_error("cannot store the fetched copy: " + error.message());
  }
  auto data = std::make_shared<ArtifactData>();
  ArtifactInfo& info = data->info;
  info = listed;
  info.id = id;
  // Not produced by a Run of this engine: `origin` names the original.
  info.run_id = 0;
  info.storage = StorageDomain::File;
  info.uri = target.string();
  info.size = digest->size;
  info.checksum = digest->checksum;
  info.sha256 = digest->sha256;
  info.committed_wall_ns = wall_clock_ns();
  info.state = ArtifactState::Ok;
  info.problem.clear();
  info.origin = origin;
  info.freeze.reset();
  info.policy = ArtifactPolicy{};
  info.policy.keep_for_ns = kCachedArtifactKeepForNs;
  const Status inserted = insert({data}, {id});
  if (!inserted.ok()) {
    (void)remove_file(target.string());
    return Status(inserted.code(),
                  "cannot register the fetched copy: " + relative_text(inserted.message()));
  }
  log(LogLevel::Info, id_text(id) + " ('" + info.name + "'): fetched from " + origin + " (" +
                          std::to_string(info.size) + " bytes, SHA-256 verified)");
  return ArtifactAccess::make(std::move(data));
}

}  // namespace fe::detail
