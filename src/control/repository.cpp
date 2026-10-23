// Document repository: drafts and immutable revisions, optionally mirrored on disk.
#include <algorithm>
#include <array>
#include <cctype>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <optional>
#include <sstream>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/control/control.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#include "control/control_core.h"

namespace fe::control::detail {

namespace fs = std::filesystem;

namespace {

constexpr std::array<text::DocumentKind, 5> kKinds = {
    text::DocumentKind::Graph, text::DocumentKind::RunPlan, text::DocumentKind::Deployment,
    text::DocumentKind::RunConfig, text::DocumentKind::Subgraph};

std::string describe(text::DocumentKind kind, const std::string& name) {
  return std::string(kind_name(kind)) + " '" + name + "'";
}

Result<std::string> read_text(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return Status(StatusCode::DataLoss, "cannot read '" + path.string() + "'");
  }
  std::ostringstream content;
  content << in.rdbuf();
  return content.str();
}

// `path` relative to the repository directory `root`, quoted: errors a Control API call
// returns name a repository file this way, never by its path under the data directory.
std::string in_repository(const fs::path& path, const fs::path& root) {
  return "'" + path.lexically_relative(root).string() + "' in the repository";
}

// Writes through a temporary file and a rename, so a reader never sees half a file.
Status write_text(const fs::path& path, const std::string& content, const fs::path& root) {
  const fs::path temporary = path.string() + ".tmp";
  {
    std::ofstream out(temporary, std::ios::binary | std::ios::trunc);
    if (!out || !out.write(content.data(), static_cast<std::streamsize>(content.size())) ||
        !out.flush()) {
      return {StatusCode::Unavailable, "cannot write " + in_repository(temporary, root)};
    }
  }
  std::error_code error;
  fs::rename(temporary, path, error);
  if (error) {
    return {StatusCode::Unavailable,
            "cannot replace " + in_repository(path, root) + ": " + error.message()};
  }
  return {};
}

}  // namespace

std::string_view kind_name(text::DocumentKind kind) noexcept {
  switch (kind) {
    case text::DocumentKind::Graph:
      return "graph";
    case text::DocumentKind::RunPlan:
      return "runplan";
    case text::DocumentKind::Deployment:
      return "deployment";
    case text::DocumentKind::RunConfig:
      return "runconfig";
    case text::DocumentKind::Subgraph:
      return "subgraph";
  }
  return "unknown";
}

Result<text::DocumentKind> parse_kind(std::string_view name) {
  for (const text::DocumentKind kind : kKinds) {
    if (name == kind_name(kind) || name == text::document_kind_name(kind)) {
      return kind;
    }
  }
  return invalid_argument_error("unknown document kind '" + std::string(name) +
                                "' (graph, runplan, deployment, runconfig, subgraph)");
}

std::string Repository::document_directory(const Key& key) const {
  return (fs::path(directory_) / std::string(kind_name(key.first)) / key.second).string();
}

Status Repository::open(const std::string& directory) {
  const std::scoped_lock lock(mutex_);
  directory_ = directory;
  if (directory.empty()) {
    id_ = new_session_id();
    return {};
  }
  for (const text::DocumentKind kind : kKinds) {
    const fs::path root = fs::path(directory) / std::string(kind_name(kind));
    std::error_code error;
    fs::create_directories(root, error);
    if (error) {
      return {StatusCode::Unavailable,
              "cannot create repository directory '" + root.string() + "': " + error.message()};
    }
    for (fs::directory_iterator it(root, error), end; !error && it != end; it.increment(error)) {
      const std::string name = it->path().filename().string();
      if (it->is_directory(error) && valid_name(name)) {
        FE_RETURN_IF_ERROR(load_document(kind, name));
      }
    }
    if (error) {
      return {StatusCode::Unavailable,
              "cannot list repository directory '" + root.string() + "': " + error.message()};
    }
  }
  return open_id();
}

Status Repository::open_id() {
  const fs::path path = fs::path(directory_) / "repository.json";
  std::error_code error;
  if (!fs::exists(path, error) && !error) {
    text::JsonValue written = text::JsonValue::object();
    written.set("id", text::JsonValue::string(new_session_id()));
    FE_RETURN_IF_ERROR(write_text(path, text::write_json(written), directory_));
  }
  FE_ASSIGN_OR_RETURN(const std::string content, read_text(path));
  const Result<text::JsonValue> parsed = text::parse_json(content);
  const text::JsonValue* id = parsed.ok() ? parsed->find("id") : nullptr;
  if (id == nullptr || !id->is_string() || id->as_string().empty()) {
    return {StatusCode::DataLoss, "corrupt " + in_repository(path, directory_)};
  }
  id_ = id->as_string();
  return {};
}

namespace {

// Reads index.json and the revision files it lists into `revisions` / `current` /
// `draft_base` (an index written before drafts had a base: the draft is based on every
// revision).
template <typename Revision>
Status load_index(const fs::path& dir, std::vector<Revision>& revisions, std::uint64_t& current,
                  std::uint64_t& draft_base) {
  const fs::path path = dir / "index.json";
  FE_ASSIGN_OR_RETURN(const std::string index_text, read_text(path));
  const Result<text::JsonValue> index = text::parse_json(index_text);
  const text::JsonValue* listed = index.ok() ? index->find("revisions") : nullptr;
  const text::JsonValue* current_value = index.ok() ? index->find("current") : nullptr;
  const text::JsonValue* base_value = index.ok() ? index->find("draftBase") : nullptr;
  Status corrupt(StatusCode::DataLoss, "corrupt repository index '" + path.string() + "'");
  if (listed == nullptr || !listed->is_array() || current_value == nullptr ||
      !current_value->is_integer() || (base_value != nullptr && !base_value->is_integer())) {
    return corrupt;
  }
  for (const text::JsonValue& item : listed->items()) {
    Revision revision;
    revision.info.revision = revisions.size() + 1;
    const text::JsonValue* published = item.find("publishedNs");
    const text::JsonValue* publisher = item.find("publisher");
    revision.info.published_ns = published != nullptr ? published->as_int() : 0;
    revision.info.publisher = publisher != nullptr ? publisher->as_string() : std::string();
    const fs::path file = dir / ("r" + std::to_string(revision.info.revision) + ".json");
    FE_ASSIGN_OR_RETURN(revision.text, read_text(file));
    revisions.push_back(std::move(revision));
  }
  current = current_value->as_uint();
  draft_base = base_value != nullptr ? base_value->as_uint() : revisions.size();
  return current <= revisions.size() && draft_base <= revisions.size() ? Status() : corrupt;
}

}  // namespace

Status Repository::load_document(text::DocumentKind kind, const std::string& name) {
  const Key key{kind, name};
  const fs::path dir = document_directory(key);
  Document document;
  std::error_code error;
  if (fs::exists(dir / "draft.json", error)) {
    FE_ASSIGN_OR_RETURN(document.draft, read_text(dir / "draft.json"));
  }
  if (fs::exists(dir / "index.json", error)) {
    FE_RETURN_IF_ERROR(load_index(dir, document.revisions, document.current, document.draft_base));
  }
  if (document.draft.has_value() || !document.revisions.empty()) {
    documents_[key] = std::move(document);
  }
  return {};
}

Status Repository::save_index_locked(const Key& key, const Document& document) const {
  if (directory_.empty()) {
    return {};
  }
  text::JsonValue index = text::JsonValue::object();
  index.set("current", text::JsonValue::unsigned_integer(document.current));
  index.set("draftBase", text::JsonValue::unsigned_integer(document.draft_base));
  text::JsonValue revisions = text::JsonValue::array();
  for (const Revision& revision : document.revisions) {
    text::JsonValue item = text::JsonValue::object();
    item.set("revision", text::JsonValue::unsigned_integer(revision.info.revision));
    item.set("publishedNs", text::JsonValue::integer(revision.info.published_ns));
    item.set("publisher", text::JsonValue::string(revision.info.publisher));
    revisions.push_back(std::move(item));
  }
  index.set("revisions", std::move(revisions));
  return write_text(fs::path(document_directory(key)) / "index.json", text::write_json(index),
                    directory_);
}

std::vector<DocumentInfo> Repository::list() const {
  const std::scoped_lock lock(mutex_);
  std::vector<DocumentInfo> out;
  out.reserve(documents_.size());
  for (const auto& [key, document] : documents_) {
    DocumentInfo info;
    info.kind = key.first;
    info.name = key.second;
    info.has_draft = document.draft.has_value();
    info.current = document.current;
    for (const Revision& revision : document.revisions) {
      info.revisions.push_back(revision.info);
    }
    out.push_back(std::move(info));
  }
  return out;
}

Result<std::string> Repository::get(text::DocumentKind kind, const std::string& name,
                                    std::uint64_t revision, std::uint64_t* resolved) const {
  const std::scoped_lock lock(mutex_);
  const auto it = documents_.find(Key{kind, name});
  if (it == documents_.end()) {
    return not_found_error("no " + describe(kind, name));
  }
  const Document& document = it->second;
  if (revision == kDraft) {
    if (!document.draft.has_value()) {
      return not_found_error(describe(kind, name) + " has no draft");
    }
    return *document.draft;
  }
  const std::uint64_t wanted = revision == 0 ? document.current : revision;
  if (wanted == 0 || wanted > document.revisions.size()) {
    return not_found_error(describe(kind, name) + " has no revision " +
                           (revision == 0 ? std::string("published") : std::to_string(revision)));
  }
  if (resolved != nullptr) {
    *resolved = wanted;
  }
  return document.revisions[wanted - 1].text;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): kind, name, then the text.
Status Repository::put_draft(text::DocumentKind kind, const std::string& name,
                             const std::string& json) {
  const std::scoped_lock lock(mutex_);
  const Key key{kind, name};
  // Names differing only in case would share a directory on macOS and Windows.
  const auto lower = [](std::string text) {
    std::transform(text.begin(), text.end(), text.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return text;
  };
  for (const auto& [other, document] : documents_) {
    if (other.first == kind && other.second != name && lower(other.second) == lower(name)) {
      return {StatusCode::AlreadyExists,
              describe(kind, other.second) + " differs from '" + name + "' only in case"};
    }
  }
  const auto it = documents_.find(key);
  Document updated = it != documents_.end() ? it->second : Document();
  updated.draft = json;
  updated.draft_base = updated.revisions.size();
  if (!directory_.empty()) {
    const fs::path dir = document_directory(key);
    std::error_code error;
    fs::create_directories(dir, error);
    if (error) {
      return {StatusCode::Unavailable,
              "cannot create " + in_repository(dir, directory_) + ": " + error.message()};
    }
    FE_RETURN_IF_ERROR(write_text(dir / "draft.json", json, directory_));
    if (!updated.revisions.empty()) {
      FE_RETURN_IF_ERROR(save_index_locked(key, updated));
    }
  }
  documents_[key] = std::move(updated);
  return {};
}

Status Repository::check_draft_base(const Key& key, const Document& document, std::uint64_t base) {
  if (base == document.revisions.size()) {
    return {};
  }
  return failed_precondition_error(
      describe(key.first, key.second) + ": the draft predates revision " +
      std::to_string(document.revisions.size()) +
      ", published since it was put (by a membership change, or by another publish of the "
      "draft); publishing it would undo that revision: get it, apply the draft's edits to it, "
      "put the result and publish again");
}

Result<std::string> Repository::get_draft(text::DocumentKind kind, const std::string& name,
                                          std::uint64_t& base) const {
  const std::scoped_lock lock(mutex_);
  const Key key{kind, name};
  const auto it = documents_.find(key);
  if (it == documents_.end()) {
    return not_found_error("no " + describe(kind, name));
  }
  if (!it->second.draft.has_value()) {
    return not_found_error(describe(kind, name) + " has no draft");
  }
  base = it->second.draft_base;
  FE_RETURN_IF_ERROR(check_draft_base(key, it->second, base));
  return *it->second.draft;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): text, publisher; current, draft base.
Result<std::uint64_t> Repository::append_locked(const Key& key, const std::string& canonical,
                                                const std::string& publisher, bool make_current,
                                                bool rebase_draft) {
  const auto it = documents_.find(key);
  if (it == documents_.end()) {
    return not_found_error("no " + describe(key.first, key.second));
  }
  Document updated = it->second;
  Revision revision;
  revision.info.revision = updated.revisions.size() + 1;
  revision.info.published_ns = wall_ns();
  revision.info.publisher = publisher;
  revision.text = canonical;
  updated.revisions.push_back(std::move(revision));
  const std::uint64_t added = updated.revisions.size();
  if (make_current) {
    updated.current = added;
  }
  if (rebase_draft) {
    updated.draft_base = added;
  }
  if (!directory_.empty()) {
    const fs::path file =
        fs::path(document_directory(key)) / ("r" + std::to_string(added) + ".json");
    FE_RETURN_IF_ERROR(write_text(file, canonical, directory_));
    FE_RETURN_IF_ERROR(save_index_locked(key, updated));
  }
  it->second = std::move(updated);
  return added;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): kind, name, text, publisher.
Result<std::uint64_t> Repository::publish_draft(text::DocumentKind kind, const std::string& name,
                                                const std::string& canonical,
                                                const std::string& publisher, std::uint64_t base) {
  const std::scoped_lock lock(mutex_);
  const Key key{kind, name};
  const auto it = documents_.find(key);
  if (it == documents_.end()) {
    return not_found_error("no " + describe(kind, name));
  }
  FE_RETURN_IF_ERROR(check_draft_base(key, it->second, base));
  return append_locked(key, canonical, publisher, /*make_current=*/true, /*rebase_draft=*/true);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): kind, name, text, publisher.
Result<std::uint64_t> Repository::add_revision(text::DocumentKind kind, const std::string& name,
                                               const std::string& canonical,
                                               const std::string& publisher, std::uint64_t edited,
                                               std::uint64_t& current) {
  const std::scoped_lock lock(mutex_);
  const Key key{kind, name};
  const auto it = documents_.find(key);
  const bool make_current = it != documents_.end() && it->second.current == edited;
  Result<std::uint64_t> added =
      append_locked(key, canonical, publisher, make_current, /*rebase_draft=*/false);
  if (it != documents_.end()) {
    current = it->second.current;
  }
  return added;
}

Status Repository::set_current(text::DocumentKind kind, const std::string& name,
                               std::uint64_t revision) {
  const std::scoped_lock lock(mutex_);
  const Key key{kind, name};
  const auto it = documents_.find(key);
  if (it == documents_.end()) {
    return not_found_error("no " + describe(kind, name));
  }
  if (revision == 0 || revision > it->second.revisions.size()) {
    return not_found_error(describe(kind, name) + " has no revision " + std::to_string(revision));
  }
  Document updated = it->second;
  updated.current = revision;
  FE_RETURN_IF_ERROR(save_index_locked(key, updated));
  it->second = std::move(updated);
  return {};
}

}  // namespace fe::control::detail
