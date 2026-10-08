#include "flowengine/text/diff.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#include "text/codec.h"
#include "text/model.h"

namespace fe::text {
namespace {

constexpr std::size_t kMaxValueText = 200;

std::string text_of(const JsonValue* value, std::string_view key) {
  if (value == nullptr) {
    return {};
  }
  const JsonValue* member = value->find(key);
  return member != nullptr && member->is_string() ? member->as_string() : std::string();
}

// Identity of an item of the array member `collection`; empty = compared by position.
std::string key_of(std::string_view collection, const JsonValue& item) {
  if (collection == "nodes") {
    return text_of(&item, "id");
  }
  if (collection == "edges") {
    return text_of(&item, "from") + "->" + text_of(&item, "to");
  }
  if (collection == "inputs" || collection == "outputs" || collection == "graphs" ||
      collection == "executionDomains" || collection == "artifacts") {
    return text_of(&item, "name");
  }
  if (collection == "phases") {
    return text_of(&item, "kind");
  }
  if (collection == "values") {
    return text_of(&item, "key");
  }
  if (collection == "bindings") {
    return text_of(&item, "kind") + ":" + text_of(&item, "to") + ":" + text_of(&item, "target");
  }
  return {};
}

bool keyed(std::string_view collection) {
  constexpr std::array<std::string_view, 10> kKeyed = {
      "nodes",     "edges",  "inputs", "outputs", "graphs", "executionDomains",
      "artifacts", "phases", "values", "bindings"};
  return std::find(kKeyed.begin(), kKeyed.end(), collection) != kKeyed.end();
}

// Keys of every item, or empty when some item has none or two share one.
std::vector<std::string> keys_of(std::string_view collection, const JsonValue& array) {
  std::vector<std::string> keys;
  std::map<std::string, int> seen;
  for (const JsonValue& item : array.items()) {
    std::string key = key_of(collection, item);
    if (key.empty() || key == "->" || key == "::" || seen[key]++ > 0) {
      return {};
    }
    keys.push_back(std::move(key));
  }
  return keys;
}

std::string join(const std::string& path, std::string_view member) {
  return path.empty() ? std::string(member) : path + "." + std::string(member);
}

bool starts_with(std::string_view text, std::string_view prefix) {
  return text.substr(0, prefix.size()) == prefix;
}

// "<collection>[<key>]<rest>" -> rest (empty when `path` is not in that collection).
bool in_collection(std::string_view path, std::string_view collection, std::string_view& rest) {
  if (!starts_with(path, std::string(collection) + "[")) {
    return false;
  }
  const std::size_t close = path.find(']');
  rest = close == std::string_view::npos ? std::string_view() : path.substr(close + 1);
  return true;
}

std::string graph_category(std::string_view path) {
  std::string_view rest;
  if (in_collection(path, "nodes", rest)) {
    if (starts_with(rest, ".domain")) {
      return "domain";
    }
    if (starts_with(rest, ".config") || starts_with(rest, ".params")) {
      return "param";
    }
    if (starts_with(rest, ".inputGroups") || starts_with(rest, ".matcherBudget")) {
      return "matcher";
    }
    return "node";
  }
  if (in_collection(path, "edges", rest)) {
    return "edge";
  }
  if (in_collection(path, "inputs", rest)) {
    return "input";
  }
  if (in_collection(path, "outputs", rest)) {
    return "output";
  }
  if (starts_with(path, "matcherBudget")) {
    return "matcher";
  }
  return "graph";
}

std::string category_of(DocumentKind kind, std::string_view path) {
  std::string_view rest;
  switch (kind) {
    case DocumentKind::Graph:
      return graph_category(path);
    case DocumentKind::RunPlan:
      if (in_collection(path, "graphs", rest)) {
        return rest.empty() ? "graph" : graph_category(rest.substr(1));
      }
      if (in_collection(path, "phases", rest)) {
        return "phase";
      }
      if (in_collection(path, "bindings", rest)) {
        return "binding";
      }
      return "document";
    case DocumentKind::Deployment:
      if (starts_with(path, "params")) {
        return "param";
      }
      if (starts_with(path, "executionDomains") || starts_with(path, "defaultDomainWorkers")) {
        return "domain";
      }
      return "document";
    case DocumentKind::RunConfig:
      if (starts_with(path, "params")) {
        return "param";
      }
      return starts_with(path, "inputs") ? "input" : "document";
  }
  return "document";
}

// Recurses over the nesting of the documents, which their parse bounded.
// NOLINTBEGIN(misc-no-recursion)
class Differ {
 public:
  explicit Differ(DocumentKind kind) : kind_(kind) {}

  void diff(const std::string& path, std::string_view member, const JsonValue& a,
            const JsonValue& b) {
    if (a.is_object() && b.is_object()) {
      diff_objects(path, a, b);
      return;
    }
    if (a.is_array() && b.is_array() && keyed(member)) {
      const std::vector<std::string> keys_a = keys_of(member, a);
      const std::vector<std::string> keys_b = keys_of(member, b);
      // Arrays whose items lack unique identities are compared as values.
      if (keys_a.size() == a.size() && keys_b.size() == b.size()) {
        diff_keyed(path, a, keys_a, b, keys_b);
        return;
      }
    }
    if (a != b) {
      add(DiffChange::Changed, path, a, b);
    }
  }

  std::vector<DiffEntry> take() { return std::move(entries_); }

 private:
  void add(DiffChange change, const std::string& path, JsonValue before, JsonValue after) {
    entries_.push_back(
        DiffEntry{change, category_of(kind_, path), path, std::move(before), std::move(after)});
  }

  void diff_objects(const std::string& path, const JsonValue& a, const JsonValue& b) {
    for (const JsonValue::Member& member : a.members()) {
      const JsonValue* other = b.find(member.first);
      const std::string at = join(path, member.first);
      if (other == nullptr) {
        add(DiffChange::Removed, at, member.second, JsonValue());
      } else {
        diff(at, member.first, member.second, *other);
      }
    }
    for (const JsonValue::Member& member : b.members()) {
      if (a.find(member.first) == nullptr) {
        add(DiffChange::Added, join(path, member.first), JsonValue(), member.second);
      }
    }
  }

  void diff_keyed(const std::string& path, const JsonValue& a,
                  const std::vector<std::string>& keys_a, const JsonValue& b,
                  const std::vector<std::string>& keys_b) {
    std::map<std::string, std::size_t> index_b;
    for (std::size_t i = 0; i < keys_b.size(); ++i) {
      index_b[keys_b[i]] = i;
    }
    std::map<std::string, std::size_t> index_a;
    for (std::size_t i = 0; i < keys_a.size(); ++i) {
      index_a[keys_a[i]] = i;
      const std::string at = path + "[" + keys_a[i] + "]";
      const auto other = index_b.find(keys_a[i]);
      if (other == index_b.end()) {
        add(DiffChange::Removed, at, a.items()[i], JsonValue());
      } else {
        diff(at, {}, a.items()[i], b.items()[other->second]);
      }
    }
    for (std::size_t i = 0; i < keys_b.size(); ++i) {
      if (index_a.count(keys_b[i]) == 0) {
        add(DiffChange::Added, path + "[" + keys_b[i] + "]", JsonValue(), b.items()[i]);
      }
    }
  }

  DocumentKind kind_;
  std::vector<DiffEntry> entries_;
};
// NOLINTEND(misc-no-recursion)

// The document in canonical form with every default written out.
Result<JsonValue> canonical(std::string_view text, const DiffOptions& options,
                            const FileReader& read_file, DocumentKind& kind) {
  FE_ASSIGN_OR_RETURN(JsonValue document, parse_json(text, options.json));
  FE_ASSIGN_OR_RETURN(kind, document_kind(document));
  detail::Decoder decoder;
  detail::Decoder errors;
  JsonValue out;
  switch (kind) {
    case DocumentKind::Graph: {
      detail::GraphSpec spec;
      detail::decode_graph(decoder, document, "$", options.registry, spec);
      out = detail::encode_graph(spec, true, errors);
      break;
    }
    case DocumentKind::RunPlan: {
      detail::PlanSpec spec;
      detail::decode_plan(decoder, document, options.registry, read_file, options.json, spec);
      out = detail::encode_plan(spec, true, errors);
      break;
    }
    case DocumentKind::Deployment: {
      DeploymentDocument deployment;
      detail::decode_deployment(decoder, document, deployment);
      out = detail::encode_deployment(deployment, true);
      break;
    }
    case DocumentKind::RunConfig: {
      RunConfigDocument run_config;
      detail::decode_run_config(decoder, document, run_config);
      out = detail::encode_run_config(run_config, true, errors);
      break;
    }
  }
  if (!decoder.ok()) {
    return decoder.status();
  }
  if (!errors.ok()) {
    return errors.status();
  }
  return out;
}

std::string value_text(const JsonValue& value) {
  std::string text = write_json(value, {0});
  if (text.size() > kMaxValueText) {
    text = text.substr(0, kMaxValueText) + "...";
  }
  return text;
}

}  // namespace

std::string_view diff_change_name(DiffChange change) noexcept {
  switch (change) {
    case DiffChange::Added:
      return "added";
    case DiffChange::Removed:
      return "removed";
    case DiffChange::Changed:
      return "changed";
  }
  return "unknown";
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): before, then after, as in diff(1).
Result<std::vector<DiffEntry>> diff_documents(std::string_view before, std::string_view after,
                                              const DiffOptions& options) {
  DocumentKind kind_a = DocumentKind::Graph;
  DocumentKind kind_b = DocumentKind::Graph;
  Result<JsonValue> a = canonical(before, options, options.read_file, kind_a);
  if (!a.ok()) {
    return Status(a.status().code(), "first document: " + a.status().message());
  }
  Result<JsonValue> b =
      canonical(after, options,
                options.read_file_after ? options.read_file_after : options.read_file, kind_b);
  if (!b.ok()) {
    return Status(b.status().code(), "second document: " + b.status().message());
  }
  if (kind_a != kind_b) {
    return invalid_argument_error("cannot compare a " + std::string(document_kind_name(kind_a)) +
                                  " document with a " + std::string(document_kind_name(kind_b)) +
                                  " document");
  }
  Differ differ(kind_a);
  differ.diff({}, {}, *a, *b);
  return differ.take();
}

std::string format_diff(const std::vector<DiffEntry>& entries) {
  std::string out;
  for (const DiffEntry& entry : entries) {
    std::string category = entry.category;
    category.resize(std::max<std::size_t>(category.size(), 8), ' ');
    switch (entry.change) {
      case DiffChange::Added:
        out +=
            "+ " + category + " " + printable(entry.path) + ": " + value_text(entry.after) + "\n";
        break;
      case DiffChange::Removed:
        out +=
            "- " + category + " " + printable(entry.path) + ": " + value_text(entry.before) + "\n";
        break;
      case DiffChange::Changed:
        out += "~ " + category + " " + printable(entry.path) + ": " + value_text(entry.before) +
               " -> " + value_text(entry.after) + "\n";
        break;
    }
  }
  return out;
}

JsonValue diff_to_json(const std::vector<DiffEntry>& entries) {
  JsonValue list = JsonValue::array();
  for (const DiffEntry& entry : entries) {
    JsonValue item = JsonValue::object();
    item.set("change", JsonValue::string(std::string(diff_change_name(entry.change))));
    item.set("category", JsonValue::string(entry.category));
    item.set("path", JsonValue::string(entry.path));
    if (entry.change != DiffChange::Added) {
      item.set("before", entry.before);
    }
    if (entry.change != DiffChange::Removed) {
      item.set("after", entry.after);
    }
    list.push_back(std::move(item));
  }
  JsonValue out = JsonValue::object();
  out.set("identical", JsonValue::boolean(entries.empty()));
  out.set("differences", JsonValue::unsigned_integer(entries.size()));
  out.set("entries", std::move(list));
  return out;
}

}  // namespace fe::text
