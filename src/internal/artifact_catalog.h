// Artifact storage behind fe::Artifact and the per-engine catalog (FR-ART-001..004).
#pragma once

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer_view.h"
#include "flowengine/status.h"

namespace fe::detail {

struct ArtifactData {
  ArtifactInfo info;
  // Memory artifacts only.
  BufferView data;
};

// 64-bit FNV-1a.
inline constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
std::uint64_t fnv1a(std::uint64_t hash, const std::byte* data, std::size_t size) noexcept;

// Size and checksum of a file; NotFound when it cannot be opened, DataLoss on a read error.
struct FileDigest {
  std::uint64_t size = 0;
  std::uint64_t checksum = 0;
};
Result<FileDigest> digest_file(const std::string& path);

// Removes a file if it exists; OK when it does not exist.
Status remove_file(const std::string& path);

class CatalogCore {
 public:
  CatalogCore() = default;

  // Id for an artifact about to be committed (ids of rolled-back artifacts are not reused).
  std::uint64_t reserve_id() noexcept;
  // Registers committed artifacts (ids from reserve_id()).
  void insert(const std::vector<std::shared_ptr<const ArtifactData>>& artifacts);
  // Run references (FR-ART-004). retain() fails with NotFound for an unknown id.
  Status retain(std::uint64_t id);
  void release(std::uint64_t id) noexcept;

  Result<Artifact> find(std::uint64_t id) const;
  std::vector<ArtifactInfo> list() const;
  std::size_t size() const;
  Status pin(std::uint64_t id);
  Status unpin(std::uint64_t id);
  Result<std::uint32_t> references(std::uint64_t id) const;
  Status remove(std::uint64_t id);

 private:
  struct Entry {
    std::shared_ptr<const ArtifactData> data;
    std::uint32_t pins = 0;
    std::uint32_t retains = 0;
  };

  mutable std::mutex mutex_;
  std::map<std::uint64_t, Entry> entries_;
  std::uint64_t next_id_ = 1;
};

struct ArtifactAccess {
  static Artifact make(std::shared_ptr<const ArtifactData> data) noexcept {
    return Artifact(std::move(data));
  }
  static ArtifactCatalog catalog(std::shared_ptr<CatalogCore> core) noexcept {
    return ArtifactCatalog(std::move(core));
  }
};

}  // namespace fe::detail
