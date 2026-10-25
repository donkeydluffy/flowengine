// Artifact storage behind fe::Artifact and the per-engine catalog (FR-ART-001..004), with
// its persistent index (flowengine/artifact.h "Persistence").
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer_view.h"
#include "flowengine/log.h"
#include "flowengine/run_plan.h"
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

// Size and checksums of a file; NotFound when it cannot be opened, DataLoss on a read error.
// `sha256` is empty when not asked for or where the platform has no SHA-256.
struct FileDigest {
  std::uint64_t size = 0;
  std::uint64_t checksum = 0;
  std::string sha256;
};
Result<FileDigest> digest_file(const std::string& path, bool sha256 = true);

// Removes a file if it exists; OK when it does not exist.
Status remove_file(const std::string& path);

// Names in the artifact directory: the index, its temporary file, the staging directory
// of uncommitted file artifacts (whose files are "run-*.tmp", and "cache-*.tmp" for fetches
// of other engines' artifacts) and the directory of cached copies ("cache/<id>").
inline constexpr std::string_view kCatalogIndex = ".catalog";
inline constexpr std::string_view kCatalogIndexTemp = ".catalog.tmp";
inline constexpr std::string_view kStagingDirectory = ".staging";
inline constexpr std::string_view kCacheDirectory = "cache";

// Receives the catalog's log lines (component "artifacts").
using CatalogLog = std::function<void(LogLevel level, const std::string& message)>;

class CatalogCore {
 public:
  // `persistent`: EngineOptions::persist_artifact_catalog; `engine_id`:
  // EngineOptions::engine_id (empty = kDefaultEngineId).
  CatalogCore(std::string directory, bool persistent, CatalogLog log = {},
              std::string engine_id = {});

  // Engine start. Persistent: deletes orphaned temporary files, loads and verifies the index
  // (DataLoss for an index this version cannot read) and logs every entry that is not Ok.
  // Then runs a retention sweep. Creates nothing when the directory does not exist.
  Status open();

  // Id for an artifact about to be committed (ids of rolled-back artifacts are not reused).
  std::uint64_t reserve_id() noexcept;
  // Registers committed artifacts (ids from reserve_id()), with a Run reference on each of
  // `retained` (ids among them). With file artifacts among them, the index is written
  // first; its error leaves the catalog unchanged.
  Status insert(const std::vector<std::shared_ptr<const ArtifactData>>& artifacts,
                const std::vector<std::uint64_t>& retained = {});
  // Run references (FR-ART-004). retain() fails with NotFound for an unknown id.
  Status retain(std::uint64_t id);
  void release(std::uint64_t id) noexcept;
  // A lease (an export to another engine, D11): the artifact counts as referenced (in
  // retains) until `until_ns` on the monotonic clock, then the lease lapses by itself.
  // NotFound for an unknown id.
  Status lease(std::uint64_t id, std::int64_t until_ns);
  // Recording references (FR-ART-004): recording `recording` (a Recorder's name, else its
  // absolute directory) holds each of `ids` that is still in the catalog, for as long as the
  // recording exists (see set_recording_check()). Persisted with file artifacts.
  void hold(const std::vector<std::uint64_t>& ids, const std::string& recording);
  // Whether a recording that holds artifacts still exists, asked by the cleanups (retention
  // sweeps, remove(), failure cleanup) of artifacts nothing else references; a recording that
  // does not releases its references. Called with the catalog's lock held: must not call the
  // catalog. Without one (until the control plane sets its own), a recording named by an
  // absolute directory exists while that directory does, any other is kept.
  void set_recording_check(std::function<bool(const std::string& recording)> check);
  // The artifact a cross-Run binding with a handle binds (PhaseBinding::handle), with a Run
  // reference on it: this engine's own from the catalog; another engine's as a cached copy,
  // fetched first when there is none whose SHA-256 equals the original's (flowengine/
  // artifact.h "Artifacts of other engines"). Not called with mutex_ held: fetching waits for
  // the network. FailedPrecondition without a fetcher, for a contract that differs, a copy
  // that cannot be verified or does not match (DataLoss); the fetcher's error otherwise.
  Result<Artifact> bind_handle(const PhaseBinding& binding);
  void set_fetcher(ArtifactFetcher fetcher);
  // The artifact a cross-Run binding binds (PhaseBinding::cross_run): the highest id named
  // `name` from phase `phase` of a Run other than `exclude_run`, with the contract of
  // `expected` (type, schema version, storage), ArtifactState::Ok and shareable across Runs.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): name, then type.
  Result<Artifact> latest(std::string_view name, PhaseKind phase, std::string_view type,
                          std::uint32_t schema_version, StorageDomain storage,
                          std::uint64_t exclude_run) const;
  // FailureCleanup::Delete artifacts of failed Run `run_id` that nothing references.
  void remove_for_failed_run(std::uint64_t run_id);
  // Run `run_id` succeeded: its FailureCleanup::Delete artifacts count like any other.
  void settle_run(std::uint64_t run_id);

  Result<Artifact> find(std::uint64_t id) const;
  std::vector<ArtifactInfo> list() const;
  std::vector<CatalogEntry> entries() const;
  Result<CatalogEntry> entry(std::uint64_t id) const;
  std::size_t size() const;
  Status pin(std::uint64_t id);
  Status unpin(std::uint64_t id);
  Result<std::uint32_t> references(std::uint64_t id) const;
  Status remove(std::uint64_t id);
  std::vector<std::uint64_t> sweep();

  const std::string& directory() const noexcept { return directory_; }
  const std::string& engine_id() const noexcept { return engine_id_; }
  std::string relative_uri(const ArtifactInfo& info) const;
  const CatalogLoadReport& load_report() const noexcept { return load_report_; }
  // The highest Run id open() found in the index or as a "run-<id>" directory (0 = none):
  // new Runs must use higher ids, or their files would collide with existing ones.
  std::uint64_t highest_run_id() const noexcept { return highest_run_id_; }

 private:
  struct Entry {
    std::shared_ptr<const ArtifactData> data;
    std::uint32_t pins = 0;
    std::uint32_t retains = 0;
    // Expiries of the leases (monotonic clock); lapsed ones are dropped when leasing again.
    std::vector<std::int64_t> leases;
    // Recordings that hold it (hold()).
    std::set<std::string> recordings;
  };

  // Run references plus the leases that have not lapsed at `now_ns` (monotonic).
  static std::uint32_t holds(const Entry& entry, std::int64_t now_ns) noexcept;
  static CatalogEntry listing(const Entry& entry, std::int64_t now_ns);
  // Whether a recording still holds the entry: releases the recordings the check says are
  // gone (`changed` set then: the index needs writing).
  bool held_by_recording_locked(Entry& entry, bool& changed);
  // Another engine's artifact (bind_handle()): `listed` as its engine lists it, checked
  // against the binding; then a cached copy with a Run reference.
  Result<Artifact> bind_foreign(const PhaseBinding& binding, const ArtifactHandle& handle,
                                const ArtifactFetcher& fetcher);
  // The cached copy of `origin` with SHA-256 `sha256` (state Ok), with a Run reference on
  // it; NotFound when there is none.
  Result<Artifact> retain_cached(const std::string& origin, const std::string& sha256);
  // Verifies the fetched file `temporary` against `listed` and registers it as a cached copy
  // of `origin` (id `id`, Run reference included); deletes the file when it fails.
  Result<Artifact> register_cached(const ArtifactInfo& listed, const std::string& origin,
                                   std::uint64_t id, const std::string& temporary);

  // Writes the index (temporary file, then rename) from `entries`.
  Status write_index_locked(const std::map<std::uint64_t, Entry>& entries) const;
  // Rewrites the index after a change; failures are logged (the change stands).
  void persist_locked();
  // Unregisters an entry and deletes its file; the deletion error leaves it registered.
  Status erase_locked(std::map<std::uint64_t, Entry>::iterator it);
  // Why a retention sweep at `now_ns` removes the entry; empty when it keeps it.
  std::string expiry_locked(std::map<std::uint64_t, Entry>::const_iterator it,
                            std::int64_t now_ns) const;
  std::vector<std::uint64_t> sweep_locked(std::int64_t now_ns);
  // `text` with the directory ("<dir>/" or "<dir>\\") taken out: files named relative to it.
  std::string relative_text(std::string text) const;
  // Logs at once (no lock held).
  void log(LogLevel level, const std::string& message) const;
  // Queues a log line while mutex_ is held; flush_logs() writes the queued lines after it
  // is released, so a log sink may call back into the catalog.
  void note_locked(LogLevel level, std::string message) const;
  void flush_logs() const;

  const std::string directory_;
  const std::string engine_id_;
  const bool persistent_option_;
  const CatalogLog log_;
  CatalogLoadReport load_report_;
  std::uint64_t highest_run_id_ = 0;
  mutable std::mutex mutex_;
  std::map<std::uint64_t, Entry> entries_;
  mutable std::vector<std::pair<LogLevel, std::string>> pending_logs_;
  // Runs with FailureCleanup::Delete artifacts whose outcome is not known yet (insert() adds
  // them; settle_run() and remove_for_failed_run() remove them): their artifacts are neither
  // counted for keep_last nor bound across Runs until the Run succeeded.
  std::set<std::uint64_t> unsettled_runs_;
  // Resolves handles of other engines (ArtifactCatalog::set_fetcher()).
  ArtifactFetcher fetcher_;
  std::function<bool(const std::string&)> recording_check_;
  std::uint64_t next_id_ = 1;
  // An index exists or a file artifact was committed: changes are written to the index.
  bool persistent_ = false;
};

struct ArtifactAccess {
  static Artifact make(std::shared_ptr<const ArtifactData> data) noexcept {
    return Artifact(std::move(data));
  }
  static ArtifactCatalog catalog(std::shared_ptr<CatalogCore> core) noexcept {
    return ArtifactCatalog(std::move(core));
  }
  static CatalogCore& core(const ArtifactCatalog& catalog) noexcept { return *catalog.core_; }
};

}  // namespace fe::detail
