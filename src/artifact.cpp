// Artifact handles and the Artifact Catalog (FR-ART-001..004), with its persistent index.
#include "flowengine/artifact.h"

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/buffer_view.h"
#include "flowengine/log.h"
#include "flowengine/status.h"

#include "internal/artifact_catalog.h"
#include "internal/clock.h"
#include "platform/sha256.h"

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

std::string_view failure_cleanup_name(FailureCleanup cleanup) noexcept {
  switch (cleanup) {
    case FailureCleanup::Keep:
      return "Keep";
    case FailureCleanup::Delete:
      return "Delete";
  }
  return "Unknown";
}

namespace {

constexpr std::string_view kHandleScheme = "artifact://";
constexpr std::size_t kMaxEngineId = 64;

}  // namespace

bool valid_engine_id(std::string_view engine) noexcept {
  return !engine.empty() && engine.size() <= kMaxEngineId &&
         std::all_of(engine.begin(), engine.end(), [](char c) {
           return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') ||
                  c == '.' || c == '_' || c == '-';
         });
}

std::string format_artifact_handle(std::string_view engine, std::uint64_t id) {
  return std::string(kHandleScheme) + std::string(engine) + "/" + std::to_string(id);
}

Result<ArtifactHandle> parse_artifact_handle(std::string_view text) {
  const auto bad = [&] {
    return invalid_argument_error("'" + std::string(text.substr(0, kMaxEngineId * 2)) +
                                  "' is not an artifact handle (artifact://<engine>/<id>)");
  };
  if (text.substr(0, kHandleScheme.size()) != kHandleScheme) {
    return bad();
  }
  const std::string_view rest = text.substr(kHandleScheme.size());
  const std::size_t slash = rest.find('/');
  if (slash == std::string_view::npos) {
    return bad();
  }
  ArtifactHandle handle;
  handle.engine = std::string(rest.substr(0, slash));
  const std::string_view id = rest.substr(slash + 1);
  const auto [end, error] = std::from_chars(id.data(), id.data() + id.size(), handle.id);
  if (!valid_engine_id(handle.engine) || id.empty() || id.front() == '0' || error != std::errc() ||
      end != id.data() + id.size()) {
    return bad();
  }
  return handle;
}

std::string_view artifact_state_name(ArtifactState state) noexcept {
  switch (state) {
    case ArtifactState::Ok:
      return "Ok";
    case ArtifactState::Missing:
      return "Missing";
    case ArtifactState::Damaged:
      return "Damaged";
  }
  return "Unknown";
}

namespace detail {
namespace {

constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
constexpr std::size_t kReadChunk = std::size_t{64} * 1024;

// Index format (flowengine/artifact.h "Persistence"): a header line
// "flowengine-artifact-catalog <version> next_id=<n>", then one line per file artifact of
// space-separated key=value tokens. Values are percent-encoded outside [A-Za-z0-9._/:+-];
// readers ignore keys they do not know and default the ones that are missing, so fields can
// be added without a new version.
constexpr std::string_view kIndexMagic = "flowengine-artifact-catalog";
constexpr std::string_view kIndexVersion = "1";

std::string id_text(std::uint64_t id) {
  return "artifact #" + std::to_string(id);
}

std::string hex_digest(const platform::Sha256Digest& digest) {
  static constexpr std::string_view kDigits = "0123456789abcdef";
  std::string out;
  out.reserve(digest.size() * 2);
  for (const std::uint8_t byte : digest) {
    out.push_back(kDigits[byte >> 4U]);
    out.push_back(kDigits[byte & 0x0FU]);
  }
  return out;
}

// ---- Index encoding ----

bool plain(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '.' ||
         c == '_' || c == '/' || c == ':' || c == '+' || c == '-';
}

std::string escape(std::string_view text) {
  static constexpr std::string_view kDigits = "0123456789ABCDEF";
  std::string out;
  out.reserve(text.size());
  for (const char c : text) {
    if (plain(c)) {
      out.push_back(c);
    } else {
      const auto byte = static_cast<unsigned char>(c);
      out.push_back('%');
      out.push_back(kDigits[byte >> 4U]);
      out.push_back(kDigits[byte & 0x0FU]);
    }
  }
  return out;
}

int hex_value(char c) noexcept {
  if (c >= '0' && c <= '9') {
    return c - '0';
  }
  if (c >= 'A' && c <= 'F') {
    return c - 'A' + 10;
  }
  if (c >= 'a' && c <= 'f') {
    return c - 'a' + 10;
  }
  return -1;
}

std::optional<std::string> unescape(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (std::size_t i = 0; i < text.size(); ++i) {
    if (text[i] != '%') {
      if (!plain(text[i])) {
        return std::nullopt;
      }
      out.push_back(text[i]);
      continue;
    }
    if (i + 2 >= text.size()) {
      return std::nullopt;
    }
    const int high = hex_value(text[i + 1]);
    const int low = hex_value(text[i + 2]);
    if (high < 0 || low < 0) {
      return std::nullopt;
    }
    out.push_back(
        static_cast<char>((static_cast<unsigned>(high) << 4U) | static_cast<unsigned>(low)));
    i += 2;
  }
  return out;
}

// One line of key=value tokens.
class LineWriter {
 public:
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): key, then value.
  void put(std::string_view key, std::string_view value) {
    if (!line_.empty()) {
      line_.push_back(' ');
    }
    line_.append(key);
    line_.push_back('=');
    line_.append(escape(value));
  }
  void put(std::string_view key, std::uint64_t value) { put(key, std::to_string(value)); }
  void put(std::string_view key, std::int64_t value) { put(key, std::to_string(value)); }
  void put(std::string_view key, std::uint32_t value) { put(key, std::to_string(value)); }
  void put(std::string_view key, bool value) { put(key, std::string_view(value ? "1" : "0")); }
  void put_hex(std::string_view key, std::uint64_t value) {
    std::array<char, 16> text{};
    const auto result = std::to_chars(text.data(), text.data() + text.size(), value, 16);
    put(key, std::string_view(text.data(), static_cast<std::size_t>(result.ptr - text.data())));
  }

  std::string take() { return std::move(line_); }

 private:
  std::string line_;
};

// The decoded tokens of one line; the first problem is kept.
class LineReader {
 public:
  LineReader(std::string_view line, std::size_t skip) {
    std::size_t index = 0;
    while (!line.empty()) {
      const std::size_t space = line.find(' ');
      const std::string_view token = line.substr(0, space);
      line = space == std::string_view::npos ? std::string_view() : line.substr(space + 1);
      if (index++ < skip) {
        continue;
      }
      const std::size_t equals = token.find('=');
      std::optional<std::string> value =
          equals == std::string_view::npos ? std::nullopt : unescape(token.substr(equals + 1));
      if (!value.has_value() || equals == 0) {
        fail("malformed token '" + std::string(token.substr(0, 64)) + "'");
        continue;
      }
      values_.insert_or_assign(std::string(token.substr(0, equals)), std::move(*value));
    }
  }

  bool has(const std::string& key) const { return values_.find(key) != values_.end(); }

  std::string text(const std::string& key, bool required = false) {
    const auto it = values_.find(key);
    if (it == values_.end()) {
      if (required) {
        fail("missing '" + key + "'");
      }
      return {};
    }
    return it->second;
  }

  template <typename T>
  T number(const std::string& key, T fallback = 0, bool required = false, int base = 10) {
    const auto it = values_.find(key);
    if (it == values_.end()) {
      if (required) {
        fail("missing '" + key + "'");
      }
      return fallback;
    }
    T value{};
    const std::string& text = it->second;
    const auto result = std::from_chars(text.data(), text.data() + text.size(), value, base);
    if (result.ec != std::errc() || result.ptr != text.data() + text.size()) {
      fail("bad number '" + key + "'");
      return fallback;
    }
    return value;
  }

  bool flag(const std::string& key) { return number<unsigned>(key, 0) != 0; }

  void fail(std::string problem) {
    if (problem_.empty()) {
      problem_ = std::move(problem);
    }
  }
  const std::string& problem() const noexcept { return problem_; }

 private:
  std::map<std::string, std::string> values_;
  std::string problem_;
};

std::optional<PhaseKind> phase_named(const std::string& text) {
  for (std::size_t i = 0; i < kPhaseCount; ++i) {
    if (phase_kind_name(static_cast<PhaseKind>(i)) == text) {
      return static_cast<PhaseKind>(i);
    }
  }
  return std::nullopt;
}

std::optional<FailureCleanup> failure_cleanup_named(const std::string& text) {
  for (const FailureCleanup cleanup : {FailureCleanup::Keep, FailureCleanup::Delete}) {
    if (failure_cleanup_name(cleanup) == text) {
      return cleanup;
    }
  }
  return std::nullopt;
}

// `recording` (an absolute directory) relative to the absolute artifact directory `root` where
// it can be, so a data directory moved as a whole keeps its recordings.
std::string recording_text(const std::string& recording, const std::filesystem::path& root) {
  const std::filesystem::path relative = std::filesystem::path(recording).lexically_relative(root);
  return relative.empty() ? recording : relative.generic_string();
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the artifact's path, then the root.
std::string encode_entry(const ArtifactInfo& info, const std::string& path, std::uint32_t pins,
                         const std::set<std::string>& recordings,
                         const std::filesystem::path& root) {
  LineWriter out;
  out.put("id", info.id);
  out.put("name", info.name);
  out.put("type", info.type);
  out.put("schema", info.schema_version);
  out.put("run", info.run_id);
  out.put("phase", phase_kind_name(info.phase));
  out.put("attempt", info.attempt);
  out.put("producer", info.producer_node);
  out.put("storage", storage_domain_name(info.storage));
  out.put("path", path);
  out.put("size", info.size);
  out.put_hex("fnv", info.checksum);
  out.put("sha256", info.sha256);
  out.put("epoch", info.config_epoch);
  out.put("committed", info.committed_wall_ns);
  out.put("pins", pins);
  if (!recordings.empty()) {
    out.put("recordings", static_cast<std::uint64_t>(recordings.size()));
    std::size_t i = 0;
    for (const std::string& recording : recordings) {
      out.put("recording." + std::to_string(i++), recording_text(recording, root));
    }
  }
  const ArtifactPolicy& policy = info.policy;
  out.put("keepFor", policy.keep_for_ns);
  out.put("keepLast", policy.keep_last);
  out.put("shareable", policy.shareable_across_runs);
  out.put("remote", policy.remote_readable);
  out.put("failure", failure_cleanup_name(policy.failure_cleanup));
  out.put("encryption", policy.encryption);
  if (!info.origin.empty()) {
    out.put("origin", info.origin);
  }
  if (info.freeze.has_value()) {
    const FreezePoint& freeze = *info.freeze;
    out.put("freeze.run", freeze.run_id);
    out.put("freeze.barrier", freeze.barrier_id);
    out.put("freeze.barrierName", freeze.barrier_name);
    out.put("freeze.graph", freeze.graph);
    out.put("freeze.revision", freeze.graph_revision);
    out.put("freeze.epoch", freeze.config_epoch);
    out.put("freeze.snapshot", freeze.snapshot_location);
    out.put("freeze.membership", freeze.membership_epoch);
    out.put("freeze.participants", static_cast<std::uint64_t>(freeze.participants.size()));
    for (std::size_t i = 0; i < freeze.participants.size(); ++i) {
      out.put("freeze.participant." + std::to_string(i), freeze.participants[i]);
    }
    out.put("freeze.sources", static_cast<std::uint64_t>(freeze.sources.size()));
    for (std::size_t i = 0; i < freeze.sources.size(); ++i) {
      const SourceCheckpoint& source = freeze.sources[i];
      const std::string key = "freeze.source." + std::to_string(i) + ".";
      out.put(key + "node", source.node);
      out.put(key + "recovery", static_cast<std::uint32_t>(source.recovery));
      out.put(key + "hasPosition", source.has_position);
      out.put(key + "offset", source.position.offset);
      out.put(key + "begin", source.position.range_begin);
      out.put(key + "end", source.position.range_end);
      out.put(key + "total", source.position.total);
    }
  }
  return out.take();
}

// A path of the index: relative, without "..", "." or a root, and not under one of the
// engine's own names (".catalog", ".staging", ...).
bool safe_relative(const std::filesystem::path& path) {
  if (path.empty() || path.has_root_path() || path.begin()->string().rfind('.', 0) == 0) {
    return false;
  }
  return std::none_of(path.begin(), path.end(), [](const std::filesystem::path& part) {
    return part == ".." || part == "." || part.empty();
  });
}

struct LoadedEntry {
  std::shared_ptr<ArtifactData> data;
  std::uint32_t pins = 0;
  std::set<std::string> recordings;
  // Relative to the artifact directory, '/' separators.
  std::string path;
};

Result<LoadedEntry> decode_entry(std::string_view line, const std::filesystem::path& root) {
  LineReader in(line, 0);
  LoadedEntry out;
  out.data = std::make_shared<ArtifactData>();
  ArtifactInfo& info = out.data->info;
  info.id = in.number<std::uint64_t>("id", 0, true);
  info.name = in.text("name", true);
  info.type = in.text("type");
  info.schema_version = in.number<std::uint32_t>("schema", 1);
  info.run_id = in.number<std::uint64_t>("run");
  if (const auto phase = phase_named(in.text("phase"))) {
    info.phase = *phase;
  } else if (in.has("phase")) {
    in.fail("unknown phase");
  }
  info.attempt = in.number<std::uint32_t>("attempt");
  info.producer_node = in.text("producer");
  if (in.text("storage") != storage_domain_name(StorageDomain::File)) {
    in.fail("not a file artifact");
  }
  info.storage = StorageDomain::File;
  const std::filesystem::path path =
      std::filesystem::path(in.text("path", true)).lexically_normal();
  if (in.problem().empty() && !safe_relative(path)) {
    in.fail("path outside the artifact directory");
  }
  info.uri = (root / path).string();
  out.path = path.generic_string();
  info.size = in.number<std::uint64_t>("size");
  info.checksum = in.number<std::uint64_t>("fnv", 0, true, 16);
  info.sha256 = in.text("sha256");
  info.config_epoch = in.number<std::uint64_t>("epoch");
  info.committed_wall_ns = in.number<std::int64_t>("committed");
  out.pins = in.number<std::uint32_t>("pins");
  const auto recordings = in.number<std::size_t>("recordings");
  for (std::size_t i = 0; i < recordings && in.problem().empty(); ++i) {
    // Relative to the artifact directory, or absolute.
    out.recordings.insert(
        (std::filesystem::absolute(root) / in.text("recording." + std::to_string(i), true))
            .lexically_normal()
            .string());
  }
  ArtifactPolicy& policy = info.policy;
  policy.keep_for_ns = in.number<std::int64_t>("keepFor");
  policy.keep_last = in.number<std::uint32_t>("keepLast");
  policy.shareable_across_runs = in.flag("shareable");
  policy.remote_readable = in.flag("remote");
  if (const auto cleanup = failure_cleanup_named(in.text("failure"))) {
    policy.failure_cleanup = *cleanup;
  } else if (in.has("failure")) {
    in.fail("unknown failure cleanup");
  }
  if (in.has("encryption")) {
    policy.encryption = in.text("encryption");
  }
  info.origin = in.text("origin");
  if (in.has("freeze.run")) {
    FreezePoint freeze;
    freeze.run_id = in.number<std::uint64_t>("freeze.run");
    freeze.barrier_id = in.number<std::uint64_t>("freeze.barrier");
    freeze.barrier_name = in.text("freeze.barrierName");
    freeze.graph = in.text("freeze.graph");
    freeze.graph_revision = in.number<std::uint64_t>("freeze.revision");
    freeze.config_epoch = in.number<std::uint64_t>("freeze.epoch");
    freeze.snapshot_location = in.text("freeze.snapshot");
    freeze.membership_epoch = in.number<std::uint64_t>("freeze.membership");
    const auto participants = in.number<std::size_t>("freeze.participants");
    for (std::size_t i = 0; i < participants && in.problem().empty(); ++i) {
      freeze.participants.push_back(in.text("freeze.participant." + std::to_string(i), true));
    }
    const auto sources = in.number<std::size_t>("freeze.sources");
    for (std::size_t i = 0; i < sources && in.problem().empty(); ++i) {
      const std::string key = "freeze.source." + std::to_string(i) + ".";
      SourceCheckpoint source;
      source.node = in.text(key + "node", true);
      const auto recovery = in.number<std::uint32_t>(key + "recovery");
      if (recovery > static_cast<std::uint32_t>(SourceRecovery::FrameRange)) {
        in.fail("unknown source recovery");
      }
      source.recovery = static_cast<SourceRecovery>(recovery);
      source.has_position = in.flag(key + "hasPosition");
      source.position.offset = in.number<std::uint64_t>(key + "offset");
      source.position.range_begin = in.number<std::uint64_t>(key + "begin");
      source.position.range_end = in.number<std::uint64_t>(key + "end");
      source.position.total = in.number<std::uint64_t>(key + "total");
      freeze.sources.push_back(std::move(source));
    }
    info.freeze = std::move(freeze);
  }
  if (!in.problem().empty()) {
    return Status(StatusCode::DataLoss, in.problem());
  }
  return out;
}

// Checks a reloaded file against its recorded size and checksums.
void verify(ArtifactInfo& info, const std::string& relative) {
  const Result<FileDigest> digest = digest_file(info.uri);
  if (!digest.ok()) {
    std::error_code error;
    const bool exists = std::filesystem::exists(info.uri, error);
    info.state = exists ? ArtifactState::Damaged : ArtifactState::Missing;
    info.problem =
        exists ? "file '" + relative + "' cannot be read" : "file '" + relative + "' is missing";
    return;
  }
  std::string problem;
  if (digest->size != info.size) {
    problem = "size " + std::to_string(digest->size) + ", expected " + std::to_string(info.size);
  } else if (digest->checksum != info.checksum) {
    problem = "FNV-1a checksum differs";
  } else if (!info.sha256.empty() && !digest->sha256.empty() && digest->sha256 != info.sha256) {
    problem = "SHA-256 differs";
  }
  if (!problem.empty()) {
    info.state = ArtifactState::Damaged;
    info.problem = "file '" + relative + "': " + problem;
  }
}

// "run-<digits>" -> the number.
std::optional<std::uint64_t> run_directory_id(const std::string& name) {
  constexpr std::string_view kPrefix = "run-";
  if (name.size() <= kPrefix.size() || name.compare(0, kPrefix.size(), kPrefix) != 0) {
    return std::nullopt;
  }
  std::uint64_t id = 0;
  const char* begin = name.data() + kPrefix.size();
  const char* end = name.data() + name.size();
  const auto result = std::from_chars(begin, end, id);
  if (result.ec != std::errc() || result.ptr != end) {
    return std::nullopt;
  }
  return id;
}

bool ends_with(const std::string& text, std::string_view suffix) {
  return text.size() >= suffix.size() &&
         text.compare(text.size() - suffix.size(), suffix.size(), suffix) == 0;
}

// Deletes the temporary files of commits and fetches a crash interrupted (only the engine's
// own names: "<root>/.staging/run-*.tmp", "<root>/.staging/cache-*.tmp" and the index's
// temporary file); how many.
std::size_t remove_orphans(const std::filesystem::path& root) {
  std::size_t removed = 0;
  std::error_code error;
  const std::filesystem::path staging = root / std::string(kStagingDirectory);
  for (std::filesystem::directory_iterator it(staging, error), end; !error && it != end;
       it.increment(error)) {
    const std::string name = it->path().filename().string();
    if ((name.rfind("run-", 0) == 0 || name.rfind("cache-", 0) == 0) && ends_with(name, ".tmp") &&
        it->is_regular_file(error) && remove_file(it->path().string()).ok()) {
      ++removed;
    }
  }
  const std::filesystem::path temporary = root / std::string(kCatalogIndexTemp);
  if (std::filesystem::exists(temporary, error) && remove_file(temporary.string()).ok()) {
    ++removed;
  }
  return removed;
}

// The highest id of a "run-<id>" directory under `root` (0 = none): a version without the
// index (after a revert) may have committed files the index does not list.
std::uint64_t highest_run_directory(const std::filesystem::path& root) {
  std::uint64_t highest = 0;
  std::error_code error;
  for (std::filesystem::directory_iterator it(root, error), end; !error && it != end;
       it.increment(error)) {
    if (const auto id = run_directory_id(it->path().filename().string())) {
      highest = std::max(highest, *id);
    }
  }
  return highest;
}

struct LoadedIndex {
  std::map<std::uint64_t, LoadedEntry> entries;
  std::uint64_t next_id = 1;
};

// DataLoss naming the line for anything this version cannot read.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the index file, then the directory.
Result<LoadedIndex> read_index(const std::filesystem::path& index,
                               const std::filesystem::path& root) {
  std::ifstream in(index, std::ios::binary);
  const auto bad = [&index](std::size_t number, const std::string& problem) -> Status {
    return {StatusCode::DataLoss,
            "artifact index '" + index.string() + "':" + std::to_string(number) + ": " + problem};
  };
  if (!in) {
    return bad(0, "cannot be read");
  }
  LoadedIndex out;
  std::set<std::string> paths;
  std::string line;
  if (!std::getline(in, line)) {
    return bad(1, "empty");
  }
  const std::size_t space = line.find(' ');
  const std::size_t after = space == std::string::npos ? line.size() : space + 1;
  const std::string version = line.substr(after, line.find(' ', after) - after);
  if (line.substr(0, space) != kIndexMagic) {
    return bad(1, "not an artifact index");
  }
  if (version != kIndexVersion) {
    return bad(1, "version " + version + " is not supported (this version reads " +
                      std::string(kIndexVersion) + ")");
  }
  LineReader header(line, 2);
  out.next_id = header.number<std::uint64_t>("next_id", 1);
  if (!header.problem().empty()) {
    return bad(1, header.problem());
  }
  for (std::size_t number = 2; std::getline(in, line); ++number) {
    if (line.empty()) {
      continue;
    }
    Result<LoadedEntry> entry = decode_entry(line, root);
    if (!entry.ok()) {
      return bad(number, entry.status().message());
    }
    const std::uint64_t id = entry->data->info.id;
    if (!paths.insert(entry->path).second) {
      return bad(number, "duplicate path '" + entry->path + "'");
    }
    if (!out.entries.emplace(id, std::move(entry).value()).second) {
      return bad(number, "duplicate " + id_text(id));
    }
    out.next_id = std::max(out.next_id, id + 1);
  }
  return out;
}

}  // namespace

std::uint64_t fnv1a(std::uint64_t hash, const std::byte* data, std::size_t size) noexcept {
  for (std::size_t i = 0; i < size; ++i) {
    hash ^= static_cast<std::uint64_t>(data[i]);
    hash *= kFnvPrime;
  }
  return hash;
}

Result<FileDigest> digest_file(const std::string& path, bool sha256) {
  std::FILE* file = std::fopen(path.c_str(), "rb");  // NOLINT(cppcoreguidelines-owning-memory)
  if (file == nullptr) {
    return not_found_error("cannot open '" + path + "'");
  }
  // SHA-256 where the platform offers it; FNV-1a alone otherwise.
  std::unique_ptr<platform::Sha256> sha;
  if (sha256) {
    Result<std::unique_ptr<platform::Sha256>> created = platform::Sha256::create();
    sha = created.ok() ? std::move(created).value() : nullptr;
  }
  FileDigest digest;
  digest.checksum = kFnvOffset;
  std::vector<std::byte> buffer(kReadChunk);
  while (true) {
    const std::size_t read = std::fread(buffer.data(), 1, buffer.size(), file);
    digest.checksum = fnv1a(digest.checksum, buffer.data(), read);
    digest.size += read;
    if (sha != nullptr && read > 0 &&
        // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes as bytes.
        !sha->update(reinterpret_cast<const std::uint8_t*>(buffer.data()), read).ok()) {
      sha = nullptr;
    }
    if (read < buffer.size()) {
      break;
    }
  }
  const bool failed = std::ferror(file) != 0;
  (void)std::fclose(file);
  if (failed) {
    return Status(StatusCode::DataLoss, "cannot read '" + path + "'");
  }
  if (sha != nullptr) {
    const Result<platform::Sha256Digest> finished = sha->finish();
    if (finished.ok()) {
      digest.sha256 = hex_digest(*finished);
    }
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

CatalogCore::CatalogCore(std::string directory, bool persistent, CatalogLog log,
                         std::string engine_id)
    : directory_(std::move(directory)),
      engine_id_(engine_id.empty() ? std::string(kDefaultEngineId) : std::move(engine_id)),
      persistent_option_(persistent),
      log_(std::move(log)) {}

std::string CatalogCore::relative_text(std::string text) const {
  std::string base = directory_;
  while (base.size() > 1 && (base.back() == '/' || base.back() == '\\')) {
    base.pop_back();
  }
  for (const std::string& root : {base + "/", base + "\\"}) {
    for (std::size_t at = text.find(root); at != std::string::npos; at = text.find(root)) {
      text.replace(at, root.size(), "");
    }
  }
  return text;
}

void CatalogCore::log(LogLevel level, const std::string& message) const {
  if (!log_) {
    return;
  }
  // Files are named relative to the directory (log lines reach the event stream).
  log_(level, relative_text(message));
}

void CatalogCore::note_locked(LogLevel level, std::string message) const {
  pending_logs_.emplace_back(level, std::move(message));
}

void CatalogCore::flush_logs() const {
  std::vector<std::pair<LogLevel, std::string>> pending;
  {
    const std::scoped_lock lock(mutex_);
    pending.swap(pending_logs_);
  }
  for (const auto& line : pending) {
    log(line.first, line.second);
  }
}

Status CatalogCore::open() {
  const std::filesystem::path root(directory_);
  std::error_code error;
  if (!persistent_option_ || !std::filesystem::is_directory(root, error)) {
    return {};
  }
  load_report_.orphans_removed = remove_orphans(root);
  highest_run_id_ = highest_run_directory(root);
  const std::filesystem::path index = root / std::string(kCatalogIndex);
  if (std::filesystem::exists(index, error)) {
    FE_ASSIGN_OR_RETURN(LoadedIndex loaded, read_index(index, root));
    std::map<std::uint64_t, Entry> entries;
    for (auto& item : loaded.entries) {
      ArtifactInfo& info = item.second.data->info;
      verify(info, item.second.path);
      highest_run_id_ = std::max(highest_run_id_, info.run_id);
      ++load_report_.artifacts;
      if (info.state != ArtifactState::Ok) {
        ++(info.state == ArtifactState::Missing ? load_report_.missing : load_report_.damaged);
        log(LogLevel::Warn, id_text(info.id) + " ('" + info.name + "') is " +
                                std::string(artifact_state_name(info.state)) + ": " + info.problem +
                                "; kept in the catalog");
      }
      entries[item.first] = Entry{
          std::move(item.second.data), item.second.pins, 0, {}, std::move(item.second.recordings)};
    }
    load_report_.loaded = true;
    const std::scoped_lock lock(mutex_);
    entries_ = std::move(entries);
    next_id_ = loaded.next_id;
    persistent_ = true;
  }
  {
    const std::scoped_lock lock(mutex_);
    load_report_.expired = sweep_locked(wall_clock_ns()).size();
  }
  flush_logs();
  return {};
}

Status CatalogCore::write_index_locked(const std::map<std::uint64_t, Entry>& entries) const {
  const std::filesystem::path root(directory_);
  std::error_code error;
  std::filesystem::create_directories(root, error);
  if (error) {
    return internal_error("cannot create '" + root.string() + "': " + error.message());
  }
  const std::filesystem::path temporary = root / std::string(kCatalogIndexTemp);
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    if (!out) {
      return internal_error("cannot write '" + temporary.string() + "'");
    }
    out << kIndexMagic << ' ' << kIndexVersion << " next_id=" << next_id_ << '\n';
    for (const auto& item : entries) {
      const ArtifactInfo& info = item.second.data->info;
      if (info.storage == StorageDomain::File) {
        out << encode_entry(info, relative_uri(info), item.second.pins, item.second.recordings,
                            std::filesystem::absolute(root))
            << '\n';
      }
    }
    if (!out.flush()) {
      return internal_error("cannot write '" + temporary.string() + "'");
    }
  }
  std::filesystem::rename(temporary, root / std::string(kCatalogIndex), error);
  if (error) {
    (void)remove_file(temporary.string());
    return internal_error("cannot replace the artifact index in '" + root.string() +
                          "': " + error.message());
  }
  return {};
}

void CatalogCore::persist_locked() {
  if (!persistent_) {
    return;
  }
  const Status written = write_index_locked(entries_);
  if (!written.ok()) {
    note_locked(LogLevel::Error, "artifact index not updated: " + written.message());
  }
}

std::uint64_t CatalogCore::reserve_id() noexcept {
  const std::scoped_lock lock(mutex_);
  return next_id_++;
}

Status CatalogCore::insert(const std::vector<std::shared_ptr<const ArtifactData>>& artifacts,
                           const std::vector<std::uint64_t>& retained) {
  Status result = [&]() -> Status {
    const std::scoped_lock lock(mutex_);
    const bool files = std::any_of(artifacts.begin(), artifacts.end(), [](const auto& artifact) {
      return artifact->info.storage == StorageDomain::File;
    });
    std::map<std::uint64_t, Entry> next = entries_;
    for (const auto& artifact : artifacts) {
      next[artifact->info.id].data = artifact;
      if (artifact->info.policy.failure_cleanup == FailureCleanup::Delete) {
        unsettled_runs_.insert(artifact->info.run_id);
      }
    }
    for (const std::uint64_t id : retained) {
      const auto it = next.find(id);
      if (it != next.end()) {
        ++it->second.retains;
      }
    }
    if (persistent_option_ && (files || persistent_)) {
      const Status written = write_index_locked(next);
      if (!written.ok() && files) {
        return written;
      }
      if (!written.ok()) {
        note_locked(LogLevel::Error, "artifact index not updated: " + written.message());
      }
    }
    entries_ = std::move(next);
    persistent_ = persistent_ || (persistent_option_ && files);
    return {};
  }();
  flush_logs();
  return result;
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

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the id, then the expiry.
Status CatalogCore::lease(std::uint64_t id, std::int64_t until_ns) {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(id);
  if (it == entries_.end()) {
    return not_found_error(id_text(id) + " is not in the catalog");
  }
  std::vector<std::int64_t>& leases = it->second.leases;
  const std::int64_t now = monotonic_ns();
  leases.erase(std::remove_if(leases.begin(), leases.end(),
                              [now](std::int64_t until) { return until <= now; }),
               leases.end());
  leases.push_back(until_ns);
  return {};
}

std::uint32_t CatalogCore::holds(const Entry& entry, std::int64_t now_ns) noexcept {
  const auto leased = std::count_if(entry.leases.begin(), entry.leases.end(),
                                    [now_ns](std::int64_t until) { return until > now_ns; });
  return entry.retains + static_cast<std::uint32_t>(leased);
}

CatalogEntry CatalogCore::listing(const Entry& entry, std::int64_t now_ns) {
  return CatalogEntry{entry.data->info, entry.pins, holds(entry, now_ns),
                      std::vector<std::string>(entry.recordings.begin(), entry.recordings.end())};
}

std::vector<std::uint64_t> CatalogCore::hold(const std::vector<std::uint64_t>& ids,
                                             const std::string& recording) {
  std::vector<std::uint64_t> held;
  {
    const std::scoped_lock lock(mutex_);
    bool files = false;
    for (const std::uint64_t id : ids) {
      // Gone already (removed since it was listed): nothing left to hold.
      const auto it = entries_.find(id);
      if (it == entries_.end()) {
        continue;
      }
      held.push_back(id);
      if (it->second.recordings.insert(recording).second) {
        files = files || it->second.data->info.storage == StorageDomain::File;
      }
    }
    if (files) {
      persist_locked();
    }
  }
  flush_logs();
  return held;
}

bool CatalogCore::held_by_recording_locked(Entry& entry, bool& changed) {
  std::set<std::string>& recordings = entry.recordings;
  for (auto it = recordings.begin(); it != recordings.end();) {
    // Gone only when it certainly is: a directory that cannot be looked at now (permissions,
    // an unmounted volume) still holds.
    std::error_code error;
    const std::filesystem::file_status status = std::filesystem::status(*it, error);
    const bool gone = status.type() == std::filesystem::file_type::not_found ||
                      (!error && !std::filesystem::is_directory(status));
    if (!gone) {
      ++it;
      continue;
    }
    // The recording's name only: log lines reach the event stream.
    note_locked(LogLevel::Info, id_text(entry.data->info.id) + " ('" + entry.data->info.name +
                                    "'): recording '" +
                                    std::filesystem::path(*it).filename().string() +
                                    "' no longer exists, its reference is released");
    changed = changed || entry.data->info.storage == StorageDomain::File;
    it = recordings.erase(it);
  }
  return !recordings.empty();
}

void CatalogCore::set_fetcher(ArtifactFetcher fetcher) {
  const std::scoped_lock lock(mutex_);
  fetcher_ = std::move(fetcher);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): name, then type.
Result<Artifact> CatalogCore::latest(std::string_view name, PhaseKind phase, std::string_view type,
                                     std::uint32_t schema_version, StorageDomain storage,
                                     std::uint64_t exclude_run) const {
  const std::scoped_lock lock(mutex_);
  for (auto it = entries_.rbegin(); it != entries_.rend(); ++it) {
    const ArtifactInfo& info = it->second.data->info;
    if (info.name == name && info.phase == phase && info.type == type &&
        info.schema_version == schema_version && info.storage == storage &&
        info.run_id != exclude_run && info.state == ArtifactState::Ok &&
        info.policy.shareable_across_runs && unsettled_runs_.count(info.run_id) == 0) {
      return ArtifactAccess::make(it->second.data);
    }
  }
  return not_found_error("no artifact '" + std::string(name) + "' (" + std::string(type) + " v" +
                         std::to_string(schema_version) + ", " +
                         std::string(storage_domain_name(storage)) + ") of phase " +
                         std::string(phase_kind_name(phase)) +
                         " of an earlier Run is shareable across Runs");
}

void CatalogCore::remove_for_failed_run(std::uint64_t run_id) {
  [&]() {
    const std::scoped_lock lock(mutex_);
    unsettled_runs_.erase(run_id);
    bool changed = false;
    for (auto it = entries_.begin(); it != entries_.end();) {
      Entry& entry = it->second;
      const ArtifactInfo& info = entry.data->info;
      if (info.run_id != run_id || info.policy.failure_cleanup != FailureCleanup::Delete ||
          entry.pins + holds(entry, monotonic_ns()) > 0 ||
          held_by_recording_locked(entry, changed)) {
        ++it;
        continue;
      }
      const std::string label = id_text(info.id) + " ('" + info.name + "')";
      auto next = std::next(it);
      const Status erased = erase_locked(it);
      if (erased.ok()) {
        changed = true;
        note_locked(LogLevel::Info, label + " removed: its Run failed (failure cleanup Delete)");
      } else {
        note_locked(LogLevel::Warn,
                    label + " not removed after its Run failed: " + erased.message());
      }
      it = next;
    }
    if (changed) {
      persist_locked();
    }
  }();
  flush_logs();
}

void CatalogCore::settle_run(std::uint64_t run_id) {
  const std::scoped_lock lock(mutex_);
  unsettled_runs_.erase(run_id);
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

std::vector<CatalogEntry> CatalogCore::entries() const {
  const std::scoped_lock lock(mutex_);
  std::vector<CatalogEntry> out;
  out.reserve(entries_.size());
  const std::int64_t now = monotonic_ns();
  for (const auto& entry : entries_) {
    out.push_back(listing(entry.second, now));
  }
  return out;
}

Result<CatalogEntry> CatalogCore::entry(std::uint64_t id) const {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(id);
  if (it == entries_.end()) {
    return not_found_error(id_text(id) + " is not in the catalog");
  }
  return listing(it->second, monotonic_ns());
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
  if (persistent_ && it->second.data->info.storage == StorageDomain::File) {
    const Status written = write_index_locked(entries_);
    if (!written.ok()) {
      --it->second.pins;
      return written;
    }
  }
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
  if (persistent_ && it->second.data->info.storage == StorageDomain::File) {
    const Status written = write_index_locked(entries_);
    if (!written.ok()) {
      ++it->second.pins;
      return written;
    }
  }
  return {};
}

Result<std::uint32_t> CatalogCore::references(std::uint64_t id) const {
  const std::scoped_lock lock(mutex_);
  const auto it = entries_.find(id);
  if (it == entries_.end()) {
    return not_found_error(id_text(id) + " is not in the catalog");
  }
  return it->second.pins + holds(it->second, monotonic_ns()) +
         static_cast<std::uint32_t>(it->second.recordings.size());
}

Status CatalogCore::erase_locked(std::map<std::uint64_t, Entry>::iterator it) {
  const ArtifactInfo& info = it->second.data->info;
  if (info.storage == StorageDomain::File) {
    FE_RETURN_IF_ERROR(remove_file(info.uri));
  }
  entries_.erase(it);
  return {};
}

Status CatalogCore::remove(std::uint64_t id) {
  Status result = [&]() -> Status {
    const std::scoped_lock lock(mutex_);
    const auto it = entries_.find(id);
    if (it == entries_.end()) {
      return not_found_error(id_text(id) + " is not in the catalog");
    }
    Entry& entry = it->second;
    bool changed = false;
    // A recording removed meanwhile does not keep it.
    if (held_by_recording_locked(entry, changed) || entry.pins + holds(entry, monotonic_ns()) > 0) {
      if (changed) {
        persist_locked();
      }
      const std::uint32_t references = entry.pins + holds(entry, monotonic_ns()) +
                                       static_cast<std::uint32_t>(entry.recordings.size());
      const std::string held =
          entry.recordings.empty()
              ? std::string()
              : ", " + std::to_string(entry.recordings.size()) + " of them by recordings";
      return failed_precondition_error(id_text(id) + " ('" + entry.data->info.name +
                                       "') is still referenced (" + std::to_string(references) +
                                       " reference(s)" + held + ")");
    }
    FE_RETURN_IF_ERROR(erase_locked(it));
    persist_locked();
    return {};
  }();
  flush_logs();
  return result;
}

std::vector<std::uint64_t> CatalogCore::sweep() {
  std::vector<std::uint64_t> result = [&]() -> std::vector<std::uint64_t> {
    const std::scoped_lock lock(mutex_);
    return sweep_locked(wall_clock_ns());
  }();
  flush_logs();
  return result;
}

std::string CatalogCore::expiry_locked(std::map<std::uint64_t, Entry>::const_iterator it,
                                       std::int64_t now_ns) const {
  const Entry& entry = it->second;
  const ArtifactInfo& info = entry.data->info;
  const ArtifactPolicy& policy = info.policy;
  if (entry.pins + holds(entry, monotonic_ns()) > 0 || info.state != ArtifactState::Ok) {
    return {};
  }
  if (policy.keep_for_ns > 0 && now_ns - info.committed_wall_ns >= policy.keep_for_ns) {
    return "kept for " + std::to_string(policy.keep_for_ns) + " ns";
  }
  if (policy.keep_last == 0) {
    return {};
  }
  std::uint32_t newer = 0;
  for (auto other = std::next(it); other != entries_.end() && newer < policy.keep_last; ++other) {
    // Only good copies count: never trade the last Ok one for a damaged one, or for one
    // its unfinished Run may still delete.
    const ArtifactInfo& later = other->second.data->info;
    // Cached copies of other engines' artifacts are not newer versions of this engine's.
    newer += later.name == info.name && later.type == info.type && later.origin.empty() &&
                     later.state == ArtifactState::Ok && unsettled_runs_.count(later.run_id) == 0
                 ? 1
                 : 0;
  }
  if (newer < policy.keep_last) {
    return {};
  }
  std::string reason = std::to_string(newer);
  reason += " newer artifact(s) of its name (keep last ";
  reason += std::to_string(policy.keep_last);
  reason += ")";
  return reason;
}

std::vector<std::uint64_t> CatalogCore::sweep_locked(std::int64_t now_ns) {
  std::vector<std::uint64_t> removed;
  bool changed = false;
  for (auto it = entries_.begin(); it != entries_.end();) {
    // Recordings are asked only about artifacts that would go otherwise.
    const std::string reason = expiry_locked(it, now_ns);
    if (reason.empty() || held_by_recording_locked(it->second, changed)) {
      ++it;
      continue;
    }
    const std::uint64_t id = it->first;
    std::string label = id_text(id);
    label += " ('" + it->second.data->info.name + "')";
    auto next = std::next(it);
    const Status erased = erase_locked(it);
    if (erased.ok()) {
      removed.push_back(id);
      note_locked(LogLevel::Info, label.append(" removed by retention: ").append(reason));
    } else {
      note_locked(LogLevel::Warn, label + " not removed by retention: " + erased.message());
    }
    it = next;
  }
  if (changed || !removed.empty()) {
    persist_locked();
  }
  return removed;
}

std::string CatalogCore::relative_uri(const ArtifactInfo& info) const {
  if (info.storage != StorageDomain::File) {
    return info.uri;
  }
  const std::filesystem::path relative =
      std::filesystem::path(info.uri).lexically_relative(std::filesystem::path(directory_));
  if (relative.empty() || *relative.begin() == "..") {
    // Not under the directory (never for a committed artifact): the file name only.
    return std::filesystem::path(info.uri).filename().generic_string();
  }
  return relative.generic_string();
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

std::vector<CatalogEntry> ArtifactCatalog::entries() const {
  return core_->entries();
}

Result<CatalogEntry> ArtifactCatalog::entry(std::uint64_t id) const {
  return core_->entry(id);
}

std::vector<std::uint64_t> ArtifactCatalog::sweep() {
  return core_->sweep();
}

const std::string& ArtifactCatalog::directory() const noexcept {
  return core_->directory();
}

const std::string& ArtifactCatalog::engine_id() const noexcept {
  return core_->engine_id();
}

std::string ArtifactCatalog::handle(std::uint64_t id) const {
  return format_artifact_handle(core_->engine_id(), id);
}

std::string ArtifactCatalog::relative_uri(const ArtifactInfo& info) const {
  return core_->relative_uri(info);
}

const CatalogLoadReport& ArtifactCatalog::load_report() const noexcept {
  return core_->load_report();
}

void ArtifactCatalog::set_fetcher(ArtifactFetcher fetcher) {
  core_->set_fetcher(std::move(fetcher));
}

}  // namespace fe
