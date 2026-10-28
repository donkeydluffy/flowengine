#include "control/redaction.h"

#include <algorithm>
#include <cctype>
#include <cstddef>
#include <initializer_list>
#include <map>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/control/control.h"
#include "flowengine/status.h"
#include "flowengine/text/diff.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

namespace fe::control::detail {
namespace {

using text::JsonValue;

bool readable(const Principal& caller, const std::string& name) {
  return principal_allows(caller, Permission::Read, ResourceKind::Graph, name);
}

// The string member `key` of `value`, empty when absent.
std::string string_of(const JsonValue& value, std::string_view key) {
  const JsonValue* member = value.find(key);
  return member != nullptr && member->is_string() ? member->as_string() : std::string();
}

// The members `keys` of `entry` that it has, and "redacted": true.
JsonValue marker(const JsonValue& entry, std::initializer_list<const char*> keys) {
  JsonValue out = JsonValue::object();
  for (const char* key : keys) {
    const JsonValue* member = entry.find(key);
    if (member != nullptr) {
      out.set(key, *member);
    }
  }
  out.set("redacted", JsonValue::boolean(true));
  return out;
}

// The inlined subgraphs of `graph` the caller may not read: replaced by markers, or removed
// (`strip`). Whether any was.
bool hide_subgraphs(const Principal& caller, JsonValue& graph, bool strip) {
  const JsonValue* list = graph.find("subgraphs");
  if (list == nullptr || !list->is_array()) {
    return false;
  }
  JsonValue::Array kept;
  bool changed = false;
  for (const JsonValue& entry : list->items()) {
    const std::string name = string_of(entry, "name");
    if (name.empty() || readable(caller, name)) {
      kept.push_back(entry);
      continue;
    }
    changed = true;
    if (!strip) {
      kept.push_back(marker(entry, {"schemaVersion", "kind", "name", "version"}));
    }
  }
  if (changed) {
    graph.set("subgraphs", JsonValue::array(std::move(kept)));
  }
  return changed;
}

// The inline graphs of `plan` the caller may not read (a marker, or a reference when
// stripping), and the subgraphs the others inline.
bool hide_plan_graphs(const Principal& caller, JsonValue& plan, bool strip) {
  const JsonValue* list = plan.find("graphs");
  if (list == nullptr || !list->is_array()) {
    return false;
  }
  JsonValue::Array kept;
  bool changed = false;
  for (const JsonValue& entry : list->items()) {
    const std::string name = string_of(entry, "name");
    if (entry.find("file") != nullptr || name.empty()) {
      kept.push_back(entry);  // a reference: nothing inlined
    } else if (!readable(caller, name)) {
      changed = true;
      JsonValue reference = JsonValue::object();
      reference.set("file", JsonValue::string(name));
      kept.push_back(strip ? std::move(reference)
                           : marker(entry, {"schemaVersion", "kind", "name"}));
    } else {
      JsonValue graph = entry;
      changed = hide_subgraphs(caller, graph, strip) || changed;
      kept.push_back(std::move(graph));
    }
  }
  if (changed) {
    plan.set("graphs", JsonValue::array(std::move(kept)));
  }
  return changed;
}

std::string hide(const Principal& caller, text::DocumentKind kind, std::string json, bool strip) {
  if ((kind != text::DocumentKind::Graph && kind != text::DocumentKind::RunPlan) ||
      principal_allows(caller, Permission::Read)) {
    return json;
  }
  Result<JsonValue> parsed = text::parse_json(json);
  if (!parsed.ok() || !parsed->is_object()) {
    return json;
  }
  const bool changed = kind == text::DocumentKind::Graph ? hide_subgraphs(caller, *parsed, strip)
                                                         : hide_plan_graphs(caller, *parsed, strip);
  return changed ? text::write_json(*parsed) : json;
}

bool identifier_char(char c) {
  return std::isalnum(static_cast<unsigned char>(c)) != 0 || c == '_';
}

// Whether `text` names a flat node of instance `id` ("<id>__..."), not inside a longer name.
bool names_flat_node(std::string_view text, const std::string& id) {
  const std::string prefix = id + "__";
  for (std::size_t at = text.find(prefix); at != std::string_view::npos;
       at = text.find(prefix, at + 1)) {
    if (at == 0 || !identifier_char(text[at - 1])) {
      return true;
    }
  }
  return false;
}

// Recurses over the nesting of a parsed value, which its parse bounded.
// NOLINTBEGIN(misc-no-recursion)
bool mentions(const JsonValue& value, const std::string& id) {
  if (value.is_string()) {
    return names_flat_node(value.as_string(), id);
  }
  if (value.is_array()) {
    return std::any_of(value.items().begin(), value.items().end(),
                       [&id](const JsonValue& item) { return mentions(item, id); });
  }
  if (value.is_object()) {
    return std::any_of(value.members().begin(), value.members().end(),
                       [&id](const JsonValue::Member& member) {
                         return names_flat_node(member.first, id) || mentions(member.second, id);
                       });
  }
  return false;
}
// NOLINTEND(misc-no-recursion)

bool starts_with(std::string_view text, std::string_view prefix) {
  return text.substr(0, prefix.size()) == prefix;
}

// Whether the diff entry (at `rest` within its graph) belongs to instance `id`: its origin, the
// instance's own entries, or an entry that names one of its flat nodes.
bool belongs_to(const text::DiffEntry& entry, std::string_view rest, const std::string& id) {
  std::string own = "instances[";
  own += id;
  return entry.origin.substr(0, entry.origin.find('[')) == id || starts_with(rest, own + "]") ||
         starts_with(rest, own + "[") || names_flat_node(rest, id) || mentions(entry.before, id) ||
         mentions(entry.after, id);
}

}  // namespace

std::string redact_document(const Principal& caller, text::DocumentKind kind, std::string json) {
  return hide(caller, kind, std::move(json), false);
}

std::string strip_document(const Principal& caller, text::DocumentKind kind, std::string json) {
  return hide(caller, kind, std::move(json), true);
}

text::FileReader strip_reader(const Principal& caller, text::FileReader read) {
  if (!read || principal_allows(caller, Permission::Read)) {
    return read;
  }
  return [&caller, read = std::move(read)](std::string_view reference) -> Result<std::string> {
    FE_ASSIGN_OR_RETURN(std::string json, read(reference));
    return strip_document(caller, text::DocumentKind::Graph, std::move(json));
  };
}

void DiffRedaction::add_graph(const std::string& prefix, const JsonValue& graph) {
  const JsonValue* instances = graph.find("instances");
  if (instances == nullptr) {
    return;
  }
  for (const JsonValue& instance : instances->items()) {
    const std::string id = string_of(instance, "id");
    const std::string subgraph = string_of(instance, "subgraph");
    if (!id.empty() && !subgraph.empty() && !readable(*caller_, subgraph)) {
      instances_.emplace_back(prefix, id);
    }
  }
}

void DiffRedaction::add_document(text::DocumentKind kind, const std::string& json) {
  if (principal_allows(*caller_, Permission::Read)) {
    return;
  }
  const Result<JsonValue> parsed = text::parse_json(json);
  if (!parsed.ok()) {
    return;
  }
  if (kind == text::DocumentKind::Graph) {
    add_graph("", *parsed);
    return;
  }
  const JsonValue* graphs = kind == text::DocumentKind::RunPlan ? parsed->find("graphs") : nullptr;
  if (graphs == nullptr) {
    return;
  }
  for (const JsonValue& entry : graphs->items()) {
    const std::string name = string_of(entry, "name");
    if (entry.find("file") != nullptr || name.empty()) {
      continue;  // read through reader()
    }
    if (readable(*caller_, name)) {
      add_graph("graphs[" + name + "].", entry);
    } else {
      graphs_.push_back(name);
    }
  }
}

text::FileReader DiffRedaction::reader(text::FileReader read) {
  if (!read || principal_allows(*caller_, Permission::Read)) {
    return read;
  }
  return [this, read = std::move(read)](std::string_view reference) -> Result<std::string> {
    FE_ASSIGN_OR_RETURN(std::string json, read(reference));
    const Result<JsonValue> parsed = text::parse_json(json);
    if (parsed.ok()) {
      const std::string name = string_of(*parsed, "name");
      if (!readable(*caller_, name)) {
        graphs_.push_back(name);
      }
      add_graph("graphs[" + name + "].", *parsed);
    }
    return json;
  };
}

std::pair<std::string, std::string> DiffRedaction::group_of(text::DocumentKind kind,
                                                            const text::DiffEntry& entry) const {
  std::string prefix;
  std::string_view rest = entry.path;
  if (kind == text::DocumentKind::RunPlan && starts_with(rest, "graphs[")) {
    const std::size_t close = rest.find(']');
    if (close != std::string_view::npos) {
      prefix = std::string(rest.substr(0, close + 1));
      if (std::find(graphs_.begin(), graphs_.end(), prefix.substr(7, close - 7)) != graphs_.end()) {
        return {prefix, "graph"};
      }
      prefix += '.';
      rest = close + 2 <= rest.size() ? rest.substr(close + 2) : std::string_view();
    }
  }
  for (const auto& [graph, id] : instances_) {
    if (graph == prefix && belongs_to(entry, rest, id)) {
      std::string group = prefix;
      group.append("instances[").append(id).append("]");
      return {group, "instance"};
    }
  }
  return {};
}

std::vector<text::DiffEntry> DiffRedaction::apply(text::DocumentKind kind,
                                                  std::vector<text::DiffEntry> entries) const {
  if (instances_.empty() && graphs_.empty()) {
    return entries;
  }
  std::vector<text::DiffEntry> out;
  std::map<std::string, std::size_t> groups;
  for (text::DiffEntry& entry : entries) {
    auto [group, category] = group_of(kind, entry);
    if (group.empty()) {
      out.push_back(std::move(entry));
      continue;
    }
    const auto found = groups.find(group);
    if (found == groups.end()) {
      groups.emplace(group, out.size());
      out.push_back(text::DiffEntry{entry.change, std::move(category), std::move(group),
                                    JsonValue(), JsonValue(), std::string()});
    } else if (out[found->second].change != entry.change) {
      out[found->second].change = text::DiffChange::Changed;
    }
  }
  JsonValue redacted = JsonValue::object();
  redacted.set("redacted", JsonValue::boolean(true));
  for (const auto& group : groups) {
    text::DiffEntry& entry = out[group.second];
    entry.before = entry.change == text::DiffChange::Added ? JsonValue() : redacted;
    entry.after = entry.change == text::DiffChange::Removed ? JsonValue() : redacted;
  }
  return out;
}

}  // namespace fe::control::detail
