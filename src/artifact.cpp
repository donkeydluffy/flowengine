// Artifact handles and the Artifact Catalog (FR-ART-001..004).
#include "flowengine/artifact.h"

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/buffer_view.h"
#include "flowengine/status.h"

#include "internal/artifact_catalog.h"

namespace fe {

std::string_view phase_kind_name(PhaseKind phase) noexcept {
  switch (phase) {
    case PhaseKind::Prepare:
      return "Prepare";
    case PhaseKind::Main:
      return "Main";
    case PhaseKind::Finalize:
      return "Finalize";
    case PhaseKind::Cleanup:
      return "Cleanup";
  }
  return "Unknown";
}

std::string_view storage_domain_name(StorageDomain storage) noexcept {
  switch (storage) {
    case StorageDomain::Memory:
      return "Memory";
    case StorageDomain::File:
      return "File";
  }
  return "Unknown";
}

namespace detail {
namespace {

constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
constexpr std::size_t kReadChunk = std::size_t{64} * 1024;

std::string id_text(std::uint64_t id) {
  return "artifact #" + std::to_string(id);
}

}  // namespace

std::uint64_t fnv1a(std::uint64_t hash, const std::byte* data, std::size_t size) noexcept {
  for (std::size_t i = 0; i < size; ++i) {
    hash ^= static_cast<std::uint64_t>(data[i]);
    hash *= kFnvPrime;
  }
  return hash;
}

Result<FileDigest> digest_file(const std::string& path) {
  std::FILE* file = std::fopen(path.c_str(), "rb");  // NOLINT(cppcoreguidelines-owning-memory)
  if (file == nullptr) {
    return not_found_error("cannot open '" + path + "'");
  }
  FileDigest digest;
  digest.checksum = kFnvOffset;
  std::vector<std::byte> buffer(kReadChunk);
  while (true) {
    const std::size_t read = std::fread(buffer.data(), 1, buffer.size(), file);
    digest.checksum = fnv1a(digest.checksum, buffer.data(), read);
    digest.size += read;
    if (read < buffer.size()) {
      break;
    }
  }
  const bool failed = std::ferror(file) != 0;
  (void)std::fclose(file);
  if (failed) {
    return Status(StatusCode::DataLoss, "cannot read '" + path + "'");
  }
  return digest;
}

Status remove_file(const std::string& path) {
  std::error_code error;
  std::filesystem::remove(path, error);
  if (error) {
    return internal_error("cannot delete '" + path + "': " + error.message());
  }
  return {};
}

std::uint64_t CatalogCore::reserve_id() noexcept {
  const std::scoped_lock lock(mutex_);
  return next_id_++;
}

void CatalogCore::insert(const std::vector<std::shared_ptr<const ArtifactData>>& artifacts) {
  const std::scoped_lock lock(mutex_);
  for (const auto& artifact : artifacts) {
    entries_[artifact->info.id].data = artifact;
  }
}

Status CatalogCore::retain(std::uint64_t id) {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(id);
  if (it == entries_.end()) {
    return not_found_error(id_text(id) + " is not in the catalog");
  }
  ++it->second.retains;
  return {};
}

void CatalogCore::release(std::uint64_t id) noexcept {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(id);
  if (it != entries_.end() && it->second.retains > 0) {
    --it->second.retains;
  }
}

Result<Artifact> CatalogCore::find(std::uint64_t id) const {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(id);
  if (it == entries_.end()) {
    return not_found_error(id_text(id) + " is not in the catalog");
  }
  return ArtifactAccess::make(it->second.data);
}

std::vector<ArtifactInfo> CatalogCore::list() const {
  const std::scoped_lock lock(mutex_);
  std::vector<ArtifactInfo> infos;
  infos.reserve(entries_.size());
  for (const auto& entry : entries_) {
    infos.push_back(entry.second.data->info);
  }
  return infos;
}

std::size_t CatalogCore::size() const {
  const std::scoped_lock lock(mutex_);
  return entries_.size();
}

Status CatalogCore::pin(std::uint64_t id) {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(id);
  if (it == entries_.end()) {
    return not_found_error(id_text(id) + " is not in the catalog");
  }
  ++it->second.pins;
  return {};
}

Status CatalogCore::unpin(std::uint64_t id) {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(id);
  if (it == entries_.end()) {
    return not_found_error(id_text(id) + " is not in the catalog");
  }
  if (it->second.pins == 0) {
    return failed_precondition_error(id_text(id) + " is not pinned");
  }
  --it->second.pins;
  return {};
}

Result<std::uint32_t> CatalogCore::references(std::uint64_t id) const {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(id);
  if (it == entries_.end()) {
    return not_found_error(id_text(id) + " is not in the catalog");
  }
  return it->second.pins + it->second.retains;
}

Status CatalogCore::remove(std::uint64_t id) {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(id);
  if (it == entries_.end()) {
    return not_found_error(id_text(id) + " is not in the catalog");
  }
  const Entry& entry = it->second;
  if (entry.pins + entry.retains > 0) {
    return failed_precondition_error(id_text(id) + " ('" + entry.data->info.name +
                                     "') is still referenced (" +
                                     std::to_string(entry.pins + entry.retains) + " reference(s))");
  }
  if (entry.data->info.storage == StorageDomain::File) {
    FE_RETURN_IF_ERROR(remove_file(entry.data->info.uri));
  }
  entries_.erase(it);
  return {};
}

}  // namespace detail

// ---- Artifact ----

Artifact::Artifact(std::shared_ptr<const detail::ArtifactData> data) noexcept
    : data_(std::move(data)) {}

const ArtifactInfo& Artifact::info() const noexcept {
  return data_->info;
}

const BufferView& Artifact::data() const noexcept {
  return data_->data;
}

// ---- ArtifactCatalog ----

ArtifactCatalog::ArtifactCatalog(std::shared_ptr<detail::CatalogCore> core) noexcept
    : core_(std::move(core)) {}

Result<Artifact> ArtifactCatalog::find(std::uint64_t id) const {
  return core_->find(id);
}

std::vector<ArtifactInfo> ArtifactCatalog::list() const {
  return core_->list();
}

std::size_t ArtifactCatalog::size() const {
  return core_->size();
}

Status ArtifactCatalog::pin(std::uint64_t id) {
  return core_->pin(id);
}

Status ArtifactCatalog::unpin(std::uint64_t id) {
  return core_->unpin(id);
}

Result<std::uint32_t> ArtifactCatalog::references(std::uint64_t id) const {
  return core_->references(id);
}

Status ArtifactCatalog::remove(std::uint64_t id) {
  return core_->remove(id);
}

}  // namespace fe
