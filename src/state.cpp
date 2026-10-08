// State namespaces and the built-in state stores (FR-STATE-001/002).
#include "flowengine/state.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <memory>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "internal/identifiers.h"

namespace fe {
namespace {

bool is_key_char(char c) noexcept {
  return detail::is_identifier_char(c) || c == '.' || c == '@';
}

bool is_component(std::string_view text) noexcept {
  return !text.empty() && text != "." && text != ".." &&
         std::all_of(text.begin(), text.end(),
                     [](char c) { return detail::is_identifier_char(c) || c == '.'; });
}

// Graph names are free text: characters outside the key alphabet become '_'.
std::string sanitize(std::string_view text) {
  std::string out(text);
  for (char& c : out) {
    if (!detail::is_identifier_char(c) && c != '.') {
      c = '_';
    }
  }
  if (out.empty() || out == "." || out == "..") {
    out = "graph";
  }
  return out;
}

// Keys equal to or below `prefix`.
bool under(std::string_view key, std::string_view prefix) noexcept {
  if (prefix.empty()) {
    return true;
  }
  return key.size() >= prefix.size() && std::equal(prefix.begin(), prefix.end(), key.begin()) &&
         (key.size() == prefix.size() || key[prefix.size()] == '/');
}

class MemoryStateStore final : public StateStore {
 public:
  Status write(std::string_view key, const StateBlob& data) override {
    FE_RETURN_IF_ERROR(validate_state_key(key));
    const std::scoped_lock lock(mutex_);
    records_.insert_or_assign(std::string(key), data);
    return {};
  }
  Result<StateBlob> read(std::string_view key) const override {
    const std::scoped_lock lock(mutex_);
    const auto it = records_.find(key);
    if (it == records_.end()) {
      return not_found_error("no state record '" + std::string(key) + "'");
    }
    return it->second;
  }
  Status remove(std::string_view key) override {
    const std::scoped_lock lock(mutex_);
    const auto it = records_.find(key);
    if (it != records_.end()) {
      records_.erase(it);
    }
    return {};
  }
  Result<std::vector<std::string>> list(std::string_view prefix) const override {
    const std::scoped_lock lock(mutex_);
    std::vector<std::string> keys;
    for (auto it = records_.lower_bound(prefix); it != records_.end(); ++it) {
      if (it->first.compare(0, prefix.size(), prefix) != 0) {
        break;
      }
      if (under(it->first, prefix)) {
        keys.push_back(it->first);
      }
    }
    return keys;
  }

 private:
  mutable std::mutex mutex_;
  std::map<std::string, StateBlob, std::less<>> records_;
};

// One file per key: "<root>/<key>.rec". Writes go to "<file>.tmp-<n>" and are renamed into
// place, which replaces the record atomically.
class FileStateStore final : public StateStore {
 public:
  explicit FileStateStore(std::filesystem::path root)
      : root_(std::move(root)),
        // Keeps temporary names of stores (and processes) sharing the directory apart.
        stamp_(std::random_device{}() ^
               static_cast<std::uint64_t>(
                   std::chrono::steady_clock::now().time_since_epoch().count())) {}

  Status write(std::string_view key, const StateBlob& data) override {
    FE_RETURN_IF_ERROR(validate_state_key(key));
    const std::filesystem::path target = path_of(key);
    std::error_code error;
    std::filesystem::create_directories(target.parent_path(), error);
    if (error) {
      return io_error("cannot create the directory of", key, error.message());
    }
    const std::filesystem::path temp = target.string() + ".tmp-" + std::to_string(stamp_) + "-" +
                                       std::to_string(counter_.fetch_add(1) + 1);
    std::FILE* file = std::fopen(temp.string().c_str(), "wb");
    if (file == nullptr) {
      return io_error("cannot create a temporary file for", key, "fopen failed");
    }
    const bool written =
        data.empty() || std::fwrite(data.data(), 1, data.size(), file) == data.size();
    const bool flushed = std::fflush(file) == 0;
    const bool closed = std::fclose(file) == 0;
    if (!written || !flushed || !closed) {
      std::filesystem::remove(temp, error);
      return io_error("cannot write", key, "short write");
    }
    std::filesystem::rename(temp, target, error);
    if (error) {
      std::error_code ignored;
      std::filesystem::remove(temp, ignored);
      return io_error("cannot commit", key, error.message());
    }
    return {};
  }

  Result<StateBlob> read(std::string_view key) const override {
    FE_RETURN_IF_ERROR(validate_state_key(key));
    const std::filesystem::path target = path_of(key);
    std::FILE* file = std::fopen(target.string().c_str(), "rb");
    if (file == nullptr) {
      return not_found_error("no state record '" + std::string(key) + "'");
    }
    StateBlob data;
    std::array<std::uint8_t, 8192> chunk{};
    bool failed = false;
    for (;;) {
      const std::size_t got = std::fread(chunk.data(), 1, chunk.size(), file);
      data.insert(data.end(), chunk.begin(), chunk.begin() + static_cast<std::ptrdiff_t>(got));
      if (got < chunk.size()) {
        failed = std::ferror(file) != 0;
        break;
      }
    }
    std::fclose(file);
    if (failed) {
      return Status(StatusCode::DataLoss, "cannot read state record '" + std::string(key) + "'");
    }
    return data;
  }

  Status remove(std::string_view key) override {
    FE_RETURN_IF_ERROR(validate_state_key(key));
    std::error_code error;
    std::filesystem::remove(path_of(key), error);
    if (error) {
      return io_error("cannot remove", key, error.message());
    }
    return {};
  }

  Result<std::vector<std::string>> list(std::string_view prefix) const override {
    std::vector<std::string> keys;
    std::error_code error;
    if (!prefix.empty()) {
      FE_RETURN_IF_ERROR(validate_state_key(prefix));
      if (std::filesystem::is_regular_file(path_of(prefix), error)) {
        keys.emplace_back(prefix);
      }
    }
    const std::filesystem::path dir = prefix.empty() ? root_ : root_ / std::string(prefix);
    if (!std::filesystem::is_directory(dir, error)) {
      return keys;
    }
    std::filesystem::recursive_directory_iterator it(dir, error);
    const std::filesystem::recursive_directory_iterator end;
    for (; !error && it != end; it.increment(error)) {
      if (!it->is_regular_file(error)) {
        continue;
      }
      const std::string name = it->path().filename().string();
      if (name.size() <= kSuffix.size() ||
          name.compare(name.size() - kSuffix.size(), kSuffix.size(), kSuffix) != 0) {
        continue;  // temporary files and foreign files
      }
      std::string relative = it->path().lexically_relative(root_).generic_string();
      relative.resize(relative.size() - kSuffix.size());
      keys.push_back(std::move(relative));
    }
    if (error) {
      return Status(StatusCode::DataLoss, "cannot list state records under '" +
                                              std::string(prefix) + "': " + error.message());
    }
    std::sort(keys.begin(), keys.end());
    return keys;
  }

 private:
  static constexpr std::string_view kSuffix = ".rec";

  std::filesystem::path path_of(std::string_view key) const {
    return root_ / (std::string(key) + std::string(kSuffix));
  }

  static Status io_error(const char* what, std::string_view key, const std::string& detail) {
    return {StatusCode::DataLoss,
            std::string(what) + " state record '" + std::string(key) + "': " + detail};
  }

  std::filesystem::path root_;
  std::uint64_t stamp_;
  std::atomic<std::uint64_t> counter_{0};
};

}  // namespace

std::string_view recovery_capability_name(RecoveryCapability capability) noexcept {
  switch (capability) {
    case RecoveryCapability::None:
      return "None";
    case RecoveryCapability::AtMostOnce:
      return "AtMostOnce";
    case RecoveryCapability::AtLeastOnce:
      return "AtLeastOnce";
    case RecoveryCapability::TransactionalIdempotent:
      return "TransactionalIdempotent";
  }
  return "Unknown";
}

Status validate_state_key(std::string_view key) {
  if (key.empty()) {
    return invalid_argument_error("empty state key");
  }
  std::size_t start = 0;
  for (;;) {
    const std::size_t slash = key.find('/', start);
    const std::string_view segment =
        key.substr(start, slash == std::string_view::npos ? std::string_view::npos : slash - start);
    if (segment.empty() || segment == "." || segment == ".." ||
        !std::all_of(segment.begin(), segment.end(), is_key_char)) {
      return invalid_argument_error("invalid state key '" + std::string(key) + "'");
    }
    if (slash == std::string_view::npos) {
      return {};
    }
    start = slash + 1;
  }
}

Result<std::string> StateNamespace::path() const {
  const std::string deployment_part = deployment.empty() ? "default" : deployment;
  const std::string phase_part = phase.empty() ? "none" : phase;
  for (const std::string* part : {&project, &deployment_part, &phase_part, &node}) {
    if (!is_component(*part)) {
      return invalid_argument_error("invalid state namespace component '" + *part + "'");
    }
  }
  return project + "/plan-" + std::to_string(run_plan_revision) + "/" + sanitize(graph) + "@" +
         std::to_string(graph_revision) + "/" + deployment_part + "/run-" + std::to_string(run_id) +
         "/" + phase_part + "/" + node + "/v" + std::to_string(schema_version) + "/key-" +
         std::to_string(stream_key);
}

std::shared_ptr<StateStore> make_memory_state_store() {
  return std::make_shared<MemoryStateStore>();
}

Result<std::shared_ptr<StateStore>> make_file_state_store(const std::string& directory) {
  if (directory.empty()) {
    return invalid_argument_error("file state store: empty directory");
  }
  std::error_code error;
  std::filesystem::create_directories(directory, error);
  if (error || !std::filesystem::is_directory(directory, error)) {
    return Status(StatusCode::Unavailable,
                  "file state store: cannot create directory '" + directory + "'");
  }
  return std::shared_ptr<StateStore>(std::make_shared<FileStateStore>(directory));
}

}  // namespace fe
