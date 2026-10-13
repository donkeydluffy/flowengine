#include "flowengine/text/diff.h"

#include <algorithm>
#include <array>
#include <cstddef>
#include <map>
#include <set>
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
      collection == "executionDomains" || collection == "artifacts" || collection == "params" ||
      collection == "operations" || collection == "domains") {
    return text_of(&item, "name");
  }
  if (collection == "instances") {
    return text_of(&item, "id");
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
  constexpr std::array<std::string_view, 14> kKeyed = {
      "nodes",  "edges",  "inputs",   "outputs",   "graphs", "executionDomains", "artifacts",
      "phases", "values", "bindings", "instances", "params", "operations",       "domains"};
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
  if (starts_with(path, "instances[")) {
    return "instance";
  }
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

std::string subgraph_category(std::string_view path) {
  if (starts_with(path, "params")) {
    return "param";
  }
  if (starts_with(path, "operations")) {
    return "operation";
  }
  if (starts_with(path, "resources.domains")) {
    return "domain";
  }
  return starts_with(path, "resources") ? "matcher" : graph_category(path);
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
    case DocumentKind::Subgraph:
      return subgraph_category(path);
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
        DiffEntry{change, category_of(kind_, path), path, std::move(before), std::move(after), {}});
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

// Where the elements of the expanded graphs of one document come from: per graph path prefix
// ("" in a graph document, "graphs[<name>]." in a Run Plan), the instance or item that
// contributed each flat node and edge.
struct Origins {
  std::map<std::string, std::map<std::string, std::string, std::less<>>, std::less<>> nodes;
  std::map<std::string, std::map<std::string, std::string, std::less<>>, std::less<>> edges;
};

JsonValue instance_json(const detail::ExpandedInstance& expanded) {
  const InstanceExpansion& info = expanded.info;
  JsonValue out = JsonValue::object();
  out.set("id", JsonValue::string(info.id));
  out.set("instance", JsonValue::string(info.instance));
  out.set("item", JsonValue::string(info.item));
  out.set("subgraph", JsonValue::string(info.subgraph));
  out.set("version", JsonValue::unsigned_integer(info.version));
  JsonValue params = JsonValue::object();
  for (const auto& [name, value] : info.params) {
    params.set(name, param_value_to_json(value));
  }
  out.set("params", std::move(params));
  JsonValue nodes = JsonValue::array();
  for (const std::string& node : info.nodes) {
    nodes.push_back(JsonValue::string(node));
  }
  out.set("nodes", std::move(nodes));
  return out;
}

// A graph with instances becomes its expansion result: the flat graph, and what each instance
// or item expanded to (see diff.h).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): resolver, then graph path prefix.
Status expand_for_diff(detail::GraphSpec& spec, const DiffOptions& options,
                       const SubgraphResolver& resolve, const std::string& prefix, Origins& origins,
                       std::vector<detail::ExpandedInstance>& instances) {
  if (spec.instances.empty()) {
    spec.subgraphs.clear();
    return {};
  }
  detail::Expansion expansion;
  const std::vector<detail::TextIssue> issues =
      detail::expand_graph(spec, options.registry, resolve, options.json, expansion);
  if (!issues.empty()) {
    return {issues.front().status.code(),
            issues.front().path + ": " + issues.front().status.message()};
  }
  for (const detail::ExpandedInstance& instance : expansion.instances) {
    for (const std::string& node : instance.info.nodes) {
      origins.nodes[prefix][node] = instance.info.id;
    }
    for (const std::string& edge : instance.info.edges) {
      origins.edges[prefix][edge] = instance.info.id;
    }
  }
  instances = std::move(expansion.instances);
  spec = std::move(expansion.flat);
  return {};
}

void add_instances(JsonValue& graph, const std::vector<detail::ExpandedInstance>& instances) {
  if (instances.empty()) {
    return;
  }
  JsonValue list = JsonValue::array();
  for (const detail::ExpandedInstance& instance : instances) {
    list.push_back(instance_json(instance));
  }
  graph.set("instances", std::move(list));
}

Result<JsonValue> canonical_graph(const JsonValue& document, const DiffOptions& options,
                                  const SubgraphResolver& resolve, Origins& origins) {
  detail::Decoder decoder;
  detail::Decoder errors;
  detail::GraphSpec spec;
  detail::decode_graph(decoder, document, "$", options.registry, spec);
  if (!decoder.ok()) {
    return decoder.status();
  }
  std::vector<detail::ExpandedInstance> instances;
  FE_RETURN_IF_ERROR(expand_for_diff(spec, options, resolve, "", origins, instances));
  JsonValue out = detail::encode_graph(spec, true, errors);
  add_instances(out, instances);
  if (!errors.ok()) {
    return errors.status();
  }
  return out;
}

Result<JsonValue> canonical_plan(const JsonValue& document, const DiffOptions& options,
                                 const FileReader& read_file, const SubgraphResolver& resolve,
                                 Origins& origins) {
  detail::Decoder decoder;
  detail::Decoder errors;
  detail::PlanSpec spec;
  detail::decode_plan(decoder, document, options.registry, read_file, options.json, spec);
  if (!decoder.ok()) {
    return decoder.status();
  }
  std::vector<std::vector<detail::ExpandedInstance>> instances(spec.graphs.size());
  for (std::size_t i = 0; i < spec.graphs.size(); ++i) {
    detail::GraphSpec& graph = spec.graphs[i].spec;
    FE_RETURN_IF_ERROR(expand_for_diff(graph, options, resolve, "graphs[" + graph.name + "].",
                                       origins, instances[i]));
  }
  JsonValue out = detail::encode_plan(spec, true, errors);
  if (!errors.ok()) {
    return errors.status();
  }
  JsonValue graphs = JsonValue::array();
  for (std::size_t i = 0; i < spec.graphs.size(); ++i) {
    JsonValue graph = out.find("graphs")->items()[i];
    add_instances(graph, instances[i]);
    graphs.push_back(std::move(graph));
  }
  out.set("graphs", std::move(graphs));
  return out;
}

// The document in canonical form with every default written out.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): file reader, then subgraph resolver.
Result<JsonValue> canonical(std::string_view text, const DiffOptions& options,
                            const FileReader& read_file, const SubgraphResolver& resolve,
                            DocumentKind& kind, Origins& origins) {
  FE_ASSIGN_OR_RETURN(JsonValue document, parse_json(text, options.json));
  FE_ASSIGN_OR_RETURN(kind, document_kind(document));
  detail::Decoder decoder;
  detail::Decoder errors;
  JsonValue out;
  switch (kind) {
    case DocumentKind::Graph:
      return canonical_graph(document, options, resolve, origins);
    case DocumentKind::RunPlan:
      return canonical_plan(document, options, read_file, resolve, origins);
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
    case DocumentKind::Subgraph: {
      detail::SubgraphSpec subgraph;
      detail::decode_subgraph(decoder, document, "$", options.registry, subgraph);
      out = detail::encode_subgraph(subgraph, true, errors);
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

// "<collection>[<key>]..." -> key (empty when `rest` is not in that collection).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): path, then the collection.
std::string element_key(std::string_view rest, std::string_view collection) {
  const std::string open = std::string(collection) + "[";
  if (!starts_with(rest, open)) {
    return {};
  }
  const std::size_t close = rest.find(']', open.size());
  if (close == std::string_view::npos) {
    return {};
  }
  return std::string(rest.substr(open.size(), close - open.size()));
}

// Splits "graphs[<name>].<rest>" of a Run Plan into its prefix and rest.
std::pair<std::string, std::string_view> split_graph(DocumentKind kind, std::string_view path) {
  if (kind != DocumentKind::RunPlan || !starts_with(path, "graphs[")) {
    return {std::string(), path};
  }
  const std::size_t end = path.find("].");
  if (end == std::string_view::npos) {
    return {std::string(), path};
  }
  return {std::string(path.substr(0, end + 2)), path.substr(end + 2)};
}

using OriginMap =
    std::map<std::string, std::map<std::string, std::string, std::less<>>, std::less<>>;

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): graph prefix, then element key.
std::string lookup(const OriginMap& by_graph, const std::string& prefix, const std::string& key) {
  const auto graph = by_graph.find(prefix);
  if (key.empty() || graph == by_graph.end()) {
    return {};
  }
  const auto found = graph->second.find(key);
  return found == graph->second.end() ? std::string() : found->second;
}

std::string origin_of(const Origins& origins, const std::string& prefix, std::string_view rest) {
  const std::string node = element_key(rest, "nodes");
  return node.empty() ? lookup(origins.edges, prefix, element_key(rest, "edges"))
                      : lookup(origins.nodes, prefix, node);
}

// An instance only one side has is one entry: the nodes and edges it contributed are folded
// into it. Other elements of an instance's expansion name it as their origin.
std::vector<DiffEntry> fold_instances(DocumentKind kind, std::vector<DiffEntry> entries,
                                      const Origins& before, const Origins& after) {
  constexpr std::string_view kInstances = "instances[";
  std::set<std::pair<std::string, std::string>> added;
  std::set<std::pair<std::string, std::string>> removed;
  for (const DiffEntry& entry : entries) {
    const auto split = split_graph(kind, entry.path);
    const std::string_view rest = split.second;
    if (entry.change != DiffChange::Changed && starts_with(rest, kInstances) &&
        rest.back() == ']') {
      const std::string id(rest.substr(kInstances.size(), rest.size() - kInstances.size() - 1));
      (entry.change == DiffChange::Added ? added : removed).emplace(split.first, id);
    }
  }
  std::vector<DiffEntry> out;
  for (DiffEntry& entry : entries) {
    const auto split = split_graph(kind, entry.path);
    const bool was_removed = entry.change == DiffChange::Removed;
    entry.origin = origin_of(was_removed ? before : after, split.first, split.second);
    const auto& folded = was_removed ? removed : added;
    if (!entry.origin.empty() && entry.change != DiffChange::Changed &&
        folded.count({split.first, entry.origin}) != 0) {
      continue;
    }
    out.push_back(std::move(entry));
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
  Origins origins_a;
  Origins origins_b;
  Result<JsonValue> a =
      canonical(before, options, options.read_file, options.resolve_subgraph, kind_a, origins_a);
  if (!a.ok()) {
    return Status(a.status().code(), "first document: " + a.status().message());
  }
  Result<JsonValue> b = canonical(
      after, options, options.read_file_after ? options.read_file_after : options.read_file,
      options.resolve_subgraph_after ? options.resolve_subgraph_after : options.resolve_subgraph,
      kind_b, origins_b);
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
  return fold_instances(kind_a, differ.take(), origins_a, origins_b);
}

std::string format_diff(const std::vector<DiffEntry>& entries) {
  std::string out;
  for (const DiffEntry& entry : entries) {
    std::string category = entry.category;
    category.resize(std::max<std::size_t>(category.size(), 8), ' ');
    switch (entry.change) {
      case DiffChange::Added:
        out += "+ ";
        break;
      case DiffChange::Removed:
        out += "- ";
        break;
      case DiffChange::Changed:
        out += "~ ";
        break;
    }
    out += category;
    out += " ";
    out += printable(entry.path);
    out += ": ";
    if (entry.change == DiffChange::Changed) {
      out += value_text(entry.before);
      out += " -> ";
    }
    out += value_text(entry.change == DiffChange::Removed ? entry.before : entry.after);
    if (!entry.origin.empty()) {
      out += " (";
      out += printable(entry.origin);
      out += ")";
    }
    out += "\n";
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
    if (!entry.origin.empty()) {
      item.set("origin", JsonValue::string(entry.origin));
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
