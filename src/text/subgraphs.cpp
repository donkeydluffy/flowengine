// Versioned subgraphs and device templates (FR-GRAPH-007/008): checks of subgraph definitions
// and the expansion of a graph's instances into the flat graph the engine runs.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <map>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <tuple>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/phase_context.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#include "internal/graph_data.h"
#include "internal/identifiers.h"
#include "text/codec.h"
#include "text/model.h"
#include "text/values.h"

namespace fe::text {
namespace detail {
namespace {

constexpr std::string_view kSeparator = "__";
constexpr std::string_view kAllItems = "*";

std::string reference(const std::string& name, std::uint64_t version) {
  return name + "@" + std::to_string(version);
}

// Instance IDs and item keys are identifiers without the separator, so that flat node IDs
// split back unambiguously.
bool valid_part(std::string_view text) {
  return fe::detail::is_identifier(text) && text.find(kSeparator) == std::string_view::npos;
}

// The declared type of `param` on `node`'s type, if the registry knows it.
const ParamType* declared_type(const NodeRegistry* registry, const NodeSpec& node,
                               std::string_view param, NodeDescriptor& storage) {
  if (registry == nullptr) {
    return nullptr;
  }
  Result<NodeDescriptor> descriptor = registry->descriptor(node.type);
  if (!descriptor.ok()) {
    return nullptr;
  }
  storage = std::move(descriptor).value();
  const auto spec = std::find_if(storage.params.begin(), storage.params.end(),
                                 [param](const ParamSpec& p) { return p.id == param; });
  return spec == storage.params.end() ? nullptr : &spec->type;
}

const NodeSpec* find_node(const GraphBody& graph, std::string_view id) {
  const auto node = std::find_if(graph.nodes.begin(), graph.nodes.end(),
                                 [id](const NodeSpec& n) { return n.id == id; });
  return node == graph.nodes.end() ? nullptr : &*node;
}

// ---- subgraph definitions ----

class SubgraphChecker {
 public:
  SubgraphChecker(const SubgraphSpec& subgraph, const NodeRegistry* registry)
      : subgraph_(&subgraph), registry_(registry) {}

  std::vector<TextIssue> run() {
    check_params();
    check_operations();
    check_domains();
    return std::move(issues_);
  }

 private:
  void add(std::string code, std::string path, StatusCode status, const std::string& message) {
    issues_.push_back(TextIssue{std::move(code), std::move(path), Status(status, message)});
  }

  void check_params() {
    std::set<std::string, std::less<>> names;
    for (const SubgraphParamSpec& param : subgraph_->params) {
      if (!names.insert(param.name).second) {
        add("subgraph.param", member_path(param.path, "name"), StatusCode::AlreadyExists,
            "duplicate subgraph parameter '" + param.name + "'");
      }
      for (std::size_t i = 0; i < param.targets.size(); ++i) {
        check_target(param, i);
      }
    }
  }

  void check_target(const SubgraphParamSpec& param, std::size_t index) {
    const auto& [node_id, param_id] = param.targets[index];
    const std::string path = index_path(member_path(param.path, "targets"), index);
    const NodeSpec* node = find_node(subgraph_->graph, node_id);
    if (node == nullptr) {
      add("subgraph.param", path, StatusCode::NotFound,
          "parameter '" + param.name + "' targets unknown node '" + node_id + "'");
      return;
    }
    NodeDescriptor descriptor;
    if (registry_ != nullptr && registry_->descriptor(node->type).ok() &&
        declared_type(registry_, *node, param_id, descriptor) == nullptr) {
      add("subgraph.param", path, StatusCode::NotFound,
          "parameter '" + param.name + "' targets '" + param_id + "', which node '" + node_id +
              "' (type " + node->type + ") does not declare");
    }
  }

  void check_operations() {
    std::set<std::string, std::less<>> names;
    for (const SubgraphOperationSpec& operation : subgraph_->operations) {
      if (!names.insert(operation.name).second) {
        add("subgraph.operation", member_path(operation.path, "name"), StatusCode::AlreadyExists,
            "duplicate subgraph Operation '" + operation.name + "'");
      }
      const NodeSpec* node = find_node(subgraph_->graph, operation.node);
      if (node == nullptr) {
        add("subgraph.operation", member_path(operation.path, "node"), StatusCode::NotFound,
            "Operation '" + operation.name + "' names unknown node '" + operation.node + "'");
        continue;
      }
      if (registry_ == nullptr) {
        continue;
      }
      const Result<NodeDescriptor> descriptor = registry_->descriptor(node->type);
      if (descriptor.ok() &&
          std::none_of(descriptor->operations.begin(), descriptor->operations.end(),
                       [&](const OperationDescriptor& d) { return d.id == operation.operation; })) {
        add("subgraph.operation", member_path(operation.path, "operation"), StatusCode::NotFound,
            "node '" + operation.node + "' (type " + node->type + ") has no Operation '" +
                operation.operation + "'");
      }
    }
  }

  void check_domains() {
    std::set<std::string, std::less<>> declared;
    for (const SubgraphDomainSpec& domain : subgraph_->domains) {
      if (!declared.insert(domain.name).second) {
        add("subgraph.resources", member_path(domain.path, "name"), StatusCode::AlreadyExists,
            "duplicate execution domain '" + domain.name + "'");
      }
      if (domain.min_workers == 0) {
        add("subgraph.resources", member_path(domain.path, "minWorkers"),
            StatusCode::InvalidArgument, "minWorkers is at least 1");
      }
    }
    for (const NodeSpec& node : subgraph_->graph.nodes) {
      if (!node.options.domain.empty() && node.options.domain != kDefaultDomain &&
          declared.count(node.options.domain) == 0) {
        add("subgraph.resources", member_path(node.path, "domain"), StatusCode::InvalidArgument,
            "execution domain '" + node.options.domain +
                "' is not declared in the subgraph's resources.domains");
      }
    }
  }

  const SubgraphSpec* subgraph_;
  const NodeRegistry* registry_;
  std::vector<TextIssue> issues_;
};

// ---- expansion ----

// An external port of an expanded instance: the flat node and its port.
struct FlatPort {
  std::string node;
  std::string port;
};

struct ExpandedPorts {
  std::map<std::string, FlatPort, std::less<>> inputs;
  std::map<std::string, FlatPort, std::less<>> outputs;
};

// A port reference of the graph: a node, or an instance ("cam"), an item ("cams[dev0]") or
// every item ("cams[*]").
struct PortRef {
  std::string target;
  // Set for "<template>[<key>]" and "<template>[*]".
  std::optional<std::string> key;
};

PortRef parse_ref(const std::string& node) {
  const std::size_t open = node.find('[');
  if (open == std::string::npos || open == 0 || node.back() != ']') {
    return PortRef{node, std::nullopt};
  }
  return PortRef{node.substr(0, open), node.substr(open + 1, node.size() - open - 2)};
}

class Expander {
 public:
  Expander(GraphSpec& source, const NodeRegistry* registry, const SubgraphResolver& resolve,
           const JsonParseOptions& json, Expansion& out)
      : source_(&source), registry_(registry), resolve_(&resolve), json_(&json), out_(&out) {}

  std::vector<TextIssue> run() {
    GraphSpec& flat = out_->flat;
    flat.name = source_->name;
    flat.matcher_budget = source_->matcher_budget;
    flat.path = source_->path;
    flat.nodes = source_->nodes;
    if (check_ids()) {
      for (const InstanceSpec& instance : source_->instances) {
        expand_instance(instance);
      }
      for (const EdgeSpec& edge : source_->edges) {
        resolve_edge(edge);
      }
      resolve_bindings(source_->inputs, true, flat.inputs);
      resolve_bindings(source_->outputs, false, flat.outputs);
    }
    return std::move(issues_);
  }

 private:
  void add(std::string code, std::string path, StatusCode status, const std::string& message) {
    issues_.push_back(TextIssue{std::move(code), std::move(path), Status(status, message)});
  }

  // Instance IDs and item keys; false when an instance is unusable.
  bool check_ids() {
    std::set<std::string, std::less<>> nodes;
    for (const NodeSpec& node : source_->nodes) {
      nodes.insert(node.id);
    }
    std::set<std::pair<std::string, std::uint64_t>> defined;
    for (const SubgraphSpec& subgraph : source_->subgraphs) {
      if (!defined.emplace(subgraph.name, subgraph.version).second) {
        add("subgraph.ref", member_path(subgraph.path, "version"), StatusCode::AlreadyExists,
            "subgraph " + reference(subgraph.name, subgraph.version) + " is defined twice");
      }
    }
    std::set<std::string, std::less<>> ids;
    for (const InstanceSpec& instance : source_->instances) {
      const std::string path = member_path(instance.path, "id");
      if (!valid_part(instance.id)) {
        add("subgraph.instance", path, StatusCode::InvalidArgument,
            "instance ID '" + instance.id + "' must use letters, digits, '_' and '-' without \"" +
                std::string(kSeparator) + "\"");
      } else if (nodes.count(instance.id) != 0) {
        add("subgraph.instance", path, StatusCode::AlreadyExists,
            "instance ID '" + instance.id + "' is also a node ID");
      } else if (!ids.insert(instance.id).second) {
        add("subgraph.instance", path, StatusCode::AlreadyExists,
            "duplicate instance ID '" + instance.id + "'");
      }
      check_keys(instance);
    }
    return issues_.empty();
  }

  void check_keys(const InstanceSpec& instance) {
    std::set<std::string, std::less<>> keys;
    for (const ItemSpec& item : instance.items) {
      const std::string path = member_path(item.path, "key");
      if (!valid_part(item.key)) {
        add("subgraph.instance", path, StatusCode::InvalidArgument,
            "item key '" + item.key + "' must use letters, digits, '_' and '-' without \"" +
                std::string(kSeparator) + "\"");
      } else if (!keys.insert(item.key).second) {
        add("subgraph.instance", path, StatusCode::AlreadyExists,
            "duplicate item key '" + item.key + "' in instance '" + instance.id + "'");
      }
    }
  }

  // A copy of the subgraph an instance uses: defined inline, else resolved (and then added
  // inline).
  std::optional<SubgraphSpec> subgraph_of(const InstanceSpec& instance) {
    for (const SubgraphSpec& subgraph : source_->subgraphs) {
      if (subgraph.name == instance.subgraph && subgraph.version == instance.version) {
        return subgraph;
      }
    }
    const std::string ref = reference(instance.subgraph, instance.version);
    const std::string path = member_path(instance.path, "subgraph");
    if (!*resolve_) {
      add("subgraph.ref", path, StatusCode::NotFound,
          "subgraph " + ref + " is not defined in the graph and no subgraph resolver is set");
      return std::nullopt;
    }
    Result<std::string> text = (*resolve_)(instance.subgraph, instance.version);
    if (!text.ok()) {
      add("subgraph.ref", path, text.status().code(),
          "subgraph " + ref + ": " + text.status().message());
      return std::nullopt;
    }
    Result<JsonValue> document = parse_json(*text, *json_);
    Decoder decoder;
    SubgraphSpec subgraph;
    if (document.ok()) {
      decode_subgraph(decoder, *document, ref + ":$", registry_, subgraph);
    }
    const Status status = !document.ok() ? document.status() : decoder.status();
    if (!status.ok() || subgraph.name != instance.subgraph ||
        (subgraph.version != 0 && subgraph.version != instance.version)) {
      add("subgraph.ref", path, status.ok() ? StatusCode::InvalidArgument : status.code(),
          "subgraph " + ref + ": " +
              (status.ok()
                   ? "the resolver returned subgraph " + reference(subgraph.name, subgraph.version)
                   : status.message()));
      return std::nullopt;
    }
    subgraph.version = instance.version;
    source_->subgraphs.push_back(subgraph);
    return subgraph;
  }

  void expand_instance(const InstanceSpec& instance) {
    const std::optional<SubgraphSpec> found = subgraph_of(instance);
    if (!found.has_value()) {
      return;
    }
    const SubgraphSpec& definition = *found;
    if (!check_values(instance.params, definition, member_path(instance.path, "params"))) {
      return;
    }
    if (!instance.templated) {
      expand_item(instance, nullptr, definition);
      return;
    }
    for (const ItemSpec& item : instance.items) {
      if (check_values(item.params, definition, member_path(item.path, "params"))) {
        expand_item(instance, &item, definition);
      }
    }
  }

  bool check_values(const ValueMap& values, const SubgraphSpec& subgraph, const std::string& path) {
    bool ok = true;
    for (const auto& entry : values) {
      const std::string& name = entry.first;
      if (std::none_of(subgraph.params.begin(), subgraph.params.end(),
                       [&name](const SubgraphParamSpec& p) { return p.name == name; })) {
        add("subgraph.param", member_path(path, name), StatusCode::NotFound,
            "subgraph " + reference(subgraph.name, subgraph.version) + " has no parameter '" +
                name + "'");
        ok = false;
      }
    }
    return ok;
  }

  void expand_item(const InstanceSpec& instance, const ItemSpec* item,
                   const SubgraphSpec& subgraph) {
    ExpandedInstance expanded;
    InstanceExpansion& info = expanded.info;
    info.instance = instance.id;
    info.item = item != nullptr ? item->key : std::string();
    info.id = item != nullptr ? instance.id + "[" + item->key + "]" : instance.id;
    info.subgraph = subgraph.name;
    info.version = subgraph.version;
    info.path = item != nullptr ? item->path : instance.path;
    expanded.templated = instance.templated;
    for (const SubgraphDomainSpec& domain : subgraph.domains) {
      info.domains[domain.name] = domain.min_workers;
    }
    const std::string prefix =
        instance.id + std::string(kSeparator) +
        (item != nullptr ? item->key + std::string(kSeparator) : std::string());
    const std::string at = info.path + " -> ";
    const std::size_t first_node = out_->flat.nodes.size();
    for (const NodeSpec& node : subgraph.graph.nodes) {
      NodeSpec flat = node;
      flat.id = prefix + node.id;
      flat.path = at + node.path;
      info.nodes.push_back(flat.id);
      out_->flat.nodes.push_back(std::move(flat));
    }
    // A parameter that fails is reported; the item is still expanded, so that edges to it
    // resolve and the graph's other problems are found too.
    apply_params(instance, item, subgraph, first_node, info);
    for (const EdgeSpec& edge : subgraph.graph.edges) {
      EdgeSpec flat = edge;
      flat.from.node = prefix + edge.from.node;
      flat.to.node = prefix + edge.to.node;
      flat.path = at + edge.path;
      info.edges.push_back(edge_key(flat));
      out_->flat.edges.push_back(std::move(flat));
    }
    ExpandedPorts& ports = ports_[info.id];
    for (const PortBindingSpec& input : subgraph.graph.inputs) {
      ports.inputs[input.name] = FlatPort{prefix + input.node, input.port};
    }
    for (const PortBindingSpec& output : subgraph.graph.outputs) {
      ports.outputs[output.name] = FlatPort{prefix + output.node, output.port};
    }
    for (const SubgraphOperationSpec& operation : subgraph.operations) {
      info.operations[operation.name] = port_text(prefix + operation.node, operation.operation);
    }
    index_[info.id] = out_->instances.size();
    out_->instances.push_back(std::move(expanded));
  }

  // Item value over instance value over the subgraph's default, written into every target.
  void apply_params(const InstanceSpec& instance, const ItemSpec* item,
                    const SubgraphSpec& subgraph, std::size_t first_node, InstanceExpansion& info) {
    for (const SubgraphParamSpec& param : subgraph.params) {
      const JsonValue* value = nullptr;
      std::string path;
      if (item != nullptr && item->params.count(param.name) != 0) {
        value = &item->params.find(param.name)->second;
        path = member_path(member_path(item->path, "params"), param.name);
      } else if (instance.params.count(param.name) != 0) {
        value = &instance.params.find(param.name)->second;
        path = member_path(member_path(instance.path, "params"), param.name);
      } else if (param.default_value.has_value()) {
        value = &*param.default_value;
        path = info.path + " -> " + member_path(param.path, "default");
      } else if (param.required) {
        add("subgraph.param", info.path, StatusCode::InvalidArgument,
            "instance " + info.id + ": subgraph " + reference(subgraph.name, subgraph.version) +
                " requires parameter '" + param.name + "'");
      }
      if (value != nullptr) {
        set_targets(param, *value, path, subgraph, first_node, info);
      }
    }
  }

  void set_targets(const SubgraphParamSpec& param, const JsonValue& value, const std::string& path,
                   const SubgraphSpec& subgraph, std::size_t first_node, InstanceExpansion& info) {
    for (const auto& target : param.targets) {
      const std::string& node_id = target.first;
      const std::string& param_id = target.second;
      const auto at = std::find_if(subgraph.graph.nodes.begin(), subgraph.graph.nodes.end(),
                                   [&node_id](const NodeSpec& n) { return n.id == node_id; });
      if (at == subgraph.graph.nodes.end()) {
        continue;  // reported by the subgraph's own checks
      }
      NodeSpec& node =
          out_->flat
              .nodes[first_node + static_cast<std::size_t>(at - subgraph.graph.nodes.begin())];
      NodeDescriptor descriptor;
      const ParamType* type = declared_type(registry_, node, param_id, descriptor);
      Decoder decoder;
      std::optional<ParamValue> converted = decode_param_value(decoder, value, path, type);
      if (!decoder.ok() || !converted.has_value()) {
        add("subgraph.param", decoder.error_path(), decoder.status().code(),
            "instance " + info.id + ": " + decoder.error_message());
        return;
      }
      node.options.config.set(param_id, *converted);
      // The effective value as the first target takes it.
      info.params.emplace(param.name, *converted);
    }
  }

  static std::string edge_key(const EdgeSpec& edge) {
    return port_text(edge.from.node, edge.from.port) + "->" + port_text(edge.to.node, edge.to.port);
  }

  // The flat ports a reference names (one per item for "[*]"), with the instance each comes
  // from (empty for a node). False with an issue when the reference is invalid.
  bool resolve_ref(const std::string& node, const std::string& port, bool input, bool allow_all,
                   const std::string& path, std::vector<std::pair<FlatPort, std::string>>& out) {
    const PortRef ref = parse_ref(node);
    const auto instance =
        std::find_if(source_->instances.begin(), source_->instances.end(),
                     [&ref](const InstanceSpec& i) { return i.id == ref.target; });
    if (instance == source_->instances.end()) {
      out.emplace_back(FlatPort{node, port}, std::string());
      return true;  // a node (an unknown one is reported by the builder)
    }
    if (instance->templated != ref.key.has_value()) {
      add("subgraph.port", path, StatusCode::InvalidArgument,
          instance->templated
              ? "'" + node + "' is a template: name an item ('" + ref.target + "[<key>]'" +
                    (allow_all ? " or '" + ref.target + "[*]'" : "") + ")"
              : "instance '" + ref.target + "' has no items");
      return false;
    }
    std::vector<std::string> ids;
    const bool all = ref.key.has_value() && *ref.key == kAllItems;
    if (!ref.key.has_value()) {
      ids.push_back(ref.target);
    } else if (all) {
      if (!allow_all) {
        add("subgraph.port", path, StatusCode::InvalidArgument,
            "'" + node + "' names every item; only one end of an edge may");
        return false;
      }
      for (const ItemSpec& item : instance->items) {
        ids.push_back(ref.target + "[" + item.key + "]");
      }
    } else if (std::none_of(instance->items.begin(), instance->items.end(),
                            [&ref](const ItemSpec& item) { return item.key == *ref.key; })) {
      add("subgraph.port", path, StatusCode::NotFound,
          "template '" + ref.target + "' has no item '" + *ref.key + "'");
      return false;
    } else {
      ids.push_back(node);
    }
    return resolve_ports(ids, all, node, port, input, path, out);
  }

  // The item each port comes from is kept for "[*]" references only: their edges are the
  // template's, while an edge naming one item is the graph's own.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): reference, then port.
  bool resolve_ports(const std::vector<std::string>& ids, bool all, const std::string& node,
                     const std::string& port, bool input, const std::string& path,
                     std::vector<std::pair<FlatPort, std::string>>& out) {
    for (const std::string& id : ids) {
      const auto expanded = ports_.find(id);
      if (expanded == ports_.end()) {
        return false;  // its subgraph could not be found (reported)
      }
      const auto& ports = input ? expanded->second.inputs : expanded->second.outputs;
      const auto found = ports.find(port);
      if (found == ports.end()) {
        std::string message = "'" + node + "' has no external ";
        message += input ? "input port '" : "output port '";
        message += port;
        message += "'";
        add("subgraph.port", path, StatusCode::NotFound, message);
        return false;
      }
      out.emplace_back(found->second, all ? id : std::string());
    }
    return true;
  }

  void resolve_edge(const EdgeSpec& edge) {
    const bool all_from = parse_ref(edge.from.node).key == std::string(kAllItems);
    const bool all_to = parse_ref(edge.to.node).key == std::string(kAllItems);
    if (all_from && all_to) {
      add("subgraph.port", edge.path, StatusCode::InvalidArgument,
          "only one end of an edge may name every item ('[*]')");
      return;
    }
    std::vector<std::pair<FlatPort, std::string>> from;
    std::vector<std::pair<FlatPort, std::string>> to;
    if (!resolve_ref(edge.from.node, edge.from.port, false, true, member_path(edge.path, "from"),
                     from) ||
        !resolve_ref(edge.to.node, edge.to.port, true, true, member_path(edge.path, "to"), to)) {
      return;
    }
    for (const auto& [from_port, from_item] : from) {
      for (const auto& [to_port, to_item] : to) {
        EdgeSpec flat = edge;
        flat.from = OutputPortRef{from_port.node, from_port.port};
        flat.to = InputPortRef{to_port.node, to_port.port};
        const std::string& item = from_item.empty() ? to_item : from_item;
        if (!item.empty()) {
          flat.path = edge.path + " -> " + item;
          out_->instances[index_.at(item)].info.edges.push_back(edge_key(flat));
        }
        out_->flat.edges.push_back(std::move(flat));
      }
    }
  }

  void resolve_bindings(const std::vector<PortBindingSpec>& bindings, bool input,
                        std::vector<PortBindingSpec>& out) {
    const std::string_view port_key = input ? "to" : "from";
    for (const PortBindingSpec& binding : bindings) {
      std::vector<std::pair<FlatPort, std::string>> ports;
      if (resolve_ref(binding.node, binding.port, input, false, member_path(binding.path, port_key),
                      ports)) {
        PortBindingSpec flat = binding;
        flat.node = ports.front().first.node;
        flat.port = ports.front().first.port;
        out.push_back(std::move(flat));
      }
    }
  }

  GraphSpec* source_;
  const NodeRegistry* registry_;
  const SubgraphResolver* resolve_;
  const JsonParseOptions* json_;
  Expansion* out_;
  std::map<std::string, ExpandedPorts, std::less<>> ports_;
  std::map<std::string, std::size_t, std::less<>> index_;
  std::vector<TextIssue> issues_;
};

}  // namespace

std::vector<TextIssue> subgraph_issues(const SubgraphSpec& subgraph, const NodeRegistry* registry) {
  return SubgraphChecker(subgraph, registry).run();
}

std::vector<TextIssue> subgraph_budget_issues(const SubgraphSpec& subgraph,
                                              const NodeRegistry& registry) {
  std::vector<TextIssue> out;
  for (const GraphIssue& issue : make_builder(subgraph.graph, registry).check()) {
    if (issue.check != GraphCheck::MatcherBudget) {
      continue;
    }
    const std::string path =
        issue.element == GraphElement::Graph
            ? member_path(member_path(subgraph.path, "resources"), "matcherBudget")
            : issue_path(subgraph.graph, issue);
    out.push_back(TextIssue{"subgraph.resources", path, issue.status});
  }
  return out;
}

std::vector<GraphIssue> subgraph_port_issues(const SubgraphSpec& subgraph,
                                             const NodeRegistry& registry) {
  std::vector<GraphIssue> out;
  for (const GraphIssue& issue : make_builder(subgraph.graph, registry).check()) {
    if (issue.element == GraphElement::Input || issue.element == GraphElement::Output) {
      out.push_back(issue);
    }
  }
  return out;
}

std::vector<TextIssue> expand_graph(GraphSpec& source, const NodeRegistry* registry,
                                    const SubgraphResolver& resolve, const JsonParseOptions& json,
                                    Expansion& out) {
  return Expander(source, registry, resolve, json, out).run();
}

void prune_subgraphs(GraphSpec& source) {
  std::set<std::pair<std::string, std::uint64_t>> used;
  for (const InstanceSpec& instance : source.instances) {
    used.emplace(instance.subgraph, instance.version);
  }
  std::vector<SubgraphSpec> kept;
  std::set<std::pair<std::string, std::uint64_t>> seen;
  for (SubgraphSpec& subgraph : source.subgraphs) {
    const auto key = std::make_pair(subgraph.name, subgraph.version);
    if (used.count(key) != 0 && seen.insert(key).second) {
      kept.push_back(std::move(subgraph));
    }
  }
  std::sort(kept.begin(), kept.end(), [](const SubgraphSpec& a, const SubgraphSpec& b) {
    return std::tie(a.name, a.version) < std::tie(b.name, b.version);
  });
  source.subgraphs = std::move(kept);
}

Result<GraphRevision> build_source_graph(GraphSpec& source, const NodeRegistry& registry,
                                         const SubgraphResolver& resolve,
                                         const JsonParseOptions& json) {
  if (source.instances.empty()) {
    return build_graph(source, registry);
  }
  Expansion expansion;
  const std::vector<TextIssue> issues = expand_graph(source, &registry, resolve, json, expansion);
  if (!issues.empty()) {
    return Status(issues.front().status.code(),
                  issues.front().path + ": " + issues.front().status.message());
  }
  std::set<std::pair<std::string, std::uint64_t>> used;
  for (const InstanceSpec& instance : source.instances) {
    used.emplace(instance.subgraph, instance.version);
  }
  for (const SubgraphSpec& subgraph : source.subgraphs) {
    std::vector<TextIssue> problems = subgraph_issues(subgraph, &registry);
    if (problems.empty()) {
      problems = subgraph_budget_issues(subgraph, registry);
    }
    if (!problems.empty()) {
      return Status(problems.front().status.code(),
                    problems.front().path + ": " + problems.front().status.message());
    }
    // As validation: only the definitions instances use (the others are pruned).
    if (used.count({subgraph.name, subgraph.version}) == 0) {
      continue;
    }
    const std::vector<GraphIssue> ports = subgraph_port_issues(subgraph, registry);
    if (!ports.empty()) {
      return Status(ports.front().status.code(), issue_path(subgraph.graph, ports.front()) + ": " +
                                                     ports.front().status.message());
    }
  }
  FE_ASSIGN_OR_RETURN(GraphRevision graph, build_graph(expansion.flat, registry));
  return with_source_document(source, graph);
}

Result<GraphRevision> with_source_document(GraphSpec& source, const GraphRevision& graph) {
  prune_subgraphs(source);
  Decoder errors;
  JsonValue document = encode_graph(source, false, errors);
  check_representable(document, "$", errors);
  if (!errors.ok()) {
    return errors.status();
  }
  std::vector<std::string> templates;
  for (const InstanceSpec& instance : source.instances) {
    if (instance.templated) {
      templates.push_back(instance.id);
    }
  }
  return fe::detail::GraphAccess::with_document(graph, write_json(document, {0}),
                                                std::move(templates));
}

}  // namespace detail

Result<std::string> canonical_subgraph(std::string_view json, const LoadOptions& options) {
  const NodeRegistry& registry =
      options.registry != nullptr ? *options.registry : NodeRegistry::global();
  FE_ASSIGN_OR_RETURN(JsonValue document, parse_json(json, options.json));
  detail::Decoder decoder;
  detail::SubgraphSpec spec;
  detail::decode_subgraph(decoder, document, "$", &registry, spec);
  if (!decoder.ok()) {
    return decoder.status();
  }
  FE_RETURN_IF_ERROR(detail::build_graph(spec.graph, registry).status());
  const std::vector<detail::TextIssue> issues = detail::subgraph_issues(spec, &registry);
  if (!issues.empty()) {
    return Status(issues.front().status.code(),
                  issues.front().path + ": " + issues.front().status.message());
  }
  detail::Decoder errors;
  JsonValue out = detail::encode_subgraph(spec, false, errors);
  detail::check_representable(out, "$", errors);
  if (!errors.ok()) {
    return errors.status();
  }
  return write_json(out);
}

Result<GraphExpansion> expand_graph(std::string_view json, const LoadOptions& options) {
  const NodeRegistry& registry =
      options.registry != nullptr ? *options.registry : NodeRegistry::global();
  FE_ASSIGN_OR_RETURN(JsonValue document, parse_json(json, options.json));
  detail::Decoder decoder;
  detail::GraphSpec spec;
  detail::decode_graph(decoder, document, "$", &registry, spec);
  if (!decoder.ok()) {
    return decoder.status();
  }
  detail::Expansion expansion;
  const std::vector<detail::TextIssue> issues =
      detail::expand_graph(spec, &registry, options.resolve_subgraph, options.json, expansion);
  if (!issues.empty()) {
    return Status(issues.front().status.code(),
                  issues.front().path + ": " + issues.front().status.message());
  }
  detail::Decoder errors;
  GraphExpansion out;
  out.document = detail::encode_graph(expansion.flat, false, errors);
  if (!errors.ok()) {
    return errors.status();
  }
  for (detail::ExpandedInstance& instance : expansion.instances) {
    out.instances.push_back(std::move(instance.info));
  }
  return out;
}

namespace {

// The template's items for the devices of `prepared`, in order: {"key", "params"}.
JsonValue device_items(const PreparedRunContext& prepared) {
  JsonValue::Array items;
  for (const std::string& device : prepared.devices) {
    JsonValue item = JsonValue::object();
    item.set("key", JsonValue::string(device));
    const auto params = prepared.device_params.find(device);
    if (params != prepared.device_params.end() && !params->second.empty()) {
      JsonValue values = JsonValue::object();
      for (const auto& [name, value] : params->second) {
        values.set(name, param_value_to_json(value));
      }
      item.set("params", std::move(values));
    }
    items.push_back(std::move(item));
  }
  return JsonValue::array(std::move(items));
}

}  // namespace

DeviceTemplateExpander device_template_expander(const LoadOptions& options) {
  // The document of a loaded graph inlines every subgraph it uses: only the registry and the
  // JSON limits are needed (and nothing that refers to the caller is kept).
  LoadOptions load;
  load.registry = options.registry;
  load.json = options.json;
  return [load](const GraphRevision& graph, const std::string& instance,
                const PreparedRunContext& prepared) -> Result<GraphRevision> {
    const std::string& source = fe::detail::GraphAccess::data(graph).document;
    if (source.empty()) {
      return failed_precondition_error("graph '" + graph.name() +
                                       "' was not loaded from a document with device templates");
    }
    FE_ASSIGN_OR_RETURN(JsonValue document, parse_json(source, load.json));
    const JsonValue* instances = document.find("instances");
    JsonValue::Array edited;
    bool found = false;
    if (instances != nullptr && instances->is_array()) {
      for (const JsonValue& entry : instances->items()) {
        const JsonValue* id = entry.find("id");
        JsonValue copy = entry;
        if (id != nullptr && id->is_string() && id->as_string() == instance &&
            entry.find("items") != nullptr) {
          // Only the items change: Prepare cannot add nodes, edges or node types.
          copy.set("items", device_items(prepared));
          found = true;
        }
        edited.push_back(std::move(copy));
      }
    }
    if (!found) {
      return not_found_error("graph '" + graph.name() + "' has no device template '" + instance +
                             "'");
    }
    document.set("instances", JsonValue::array(std::move(edited)));
    return load_graph(document, load);
  };
}

}  // namespace fe::text
