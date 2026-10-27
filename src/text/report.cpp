#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <locale>
#include <map>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/memory_transfer.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/run_plan.h"
#include "flowengine/schema_registry.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"
#include "flowengine/text/validation.h"

#include "internal/domain_phases.h"
#include "internal/endpoint.h"
#include "text/tables.h"
#include "text/validate_internal.h"

namespace fe::text {
namespace {

std::size_t saturating_add(std::size_t a, std::size_t b) noexcept {
  return b > SIZE_MAX - a ? SIZE_MAX : a + b;
}

std::uint32_t max_concurrency(const Concurrency& concurrency) noexcept {
  switch (concurrency.model) {
    case ConcurrencyModel::Reentrant:
    case ConcurrencyModel::KeySerial:
      return 0;
    case ConcurrencyModel::MaxConcurrency:
    case ConcurrencyModel::ExternalAsync:
      return concurrency.limit;
    case ConcurrencyModel::InstanceSerial:
    case ConcurrencyModel::DedicatedThread:
    case ConcurrencyModel::GpuQueueBound:
      return 1;
  }
  return 1;
}

bool is_data(TrafficClass traffic) noexcept {
  return traffic == TrafficClass::Data || traffic == TrafficClass::Preview;
}

class GraphReporter {
 public:
  GraphReporter(const GraphRevision& graph, const ValidationOptions& options)
      : graph_(&graph), options_(&options) {}

  GraphReport build(std::vector<PhaseKind> phases) {
    GraphReport report;
    report.graph = graph_->name();
    report.phases = std::move(phases);
    report.nodes = graph_->nodes().size();
    report.edges = graph_->edges().size();
    for (const GraphNode& node : graph_->nodes()) {
      place(node, report);
      boundary(node, report);
    }
    copies(report);
    transfers(report);
    schemas(report);
    budgets(report);
    for (const GraphNode& node : graph_->nodes()) {
      bottleneck(node, report);
      conflicts(node, report);
      for (const ParamSpec& spec : node.descriptor.params) {
        if (spec.update_mode != UpdateMode::Hot) {
          report.non_hot_params.push_back({node.id, spec.id, spec.update_mode, spec.category});
        }
      }
    }
    return report;
  }

 private:
  static std::string domain_of(const GraphNode& node) {
    if (node.descriptor.concurrency.model == ConcurrencyModel::DedicatedThread) {
      return "dedicated:" + node.id;
    }
    return node.options.domain.empty() ? std::string(kDefaultDomain) : node.options.domain;
  }

  const ExecutionDomainOptions* find_domain(std::string_view name) const {
    if (options_->deployment == nullptr) {
      return nullptr;
    }
    for (const ExecutionDomainOptions& domain : options_->deployment->domains) {
      if (domain.name == name) {
        return &domain;
      }
    }
    return nullptr;
  }

  // Worker count of a domain, 0 when unknown: the built-in default domain without a
  // deployment setting depends on the target's hardware, not on the host reporting.
  std::uint32_t workers_of(std::string_view name) const {
    if (const ExecutionDomainOptions* domain = find_domain(name)) {
      return domain->workers;
    }
    if (name != kDefaultDomain || options_->deployment == nullptr ||
        options_->deployment->default_domain_workers == 0) {
      return 0;
    }
    return default_domain_workers(options_->deployment->default_domain_workers);
  }

  const NodeRegistry& registry() const {
    return options_->registry != nullptr ? *options_->registry : NodeRegistry::global();
  }

  const RemotePeerSpec* find_peer(std::string_view endpoint) const {
    if (options_->deployment == nullptr) {
      return nullptr;
    }
    for (const RemotePeerSpec& peer : options_->deployment->remote_peers) {
      if (peer.endpoint == endpoint) {
        return &peer;
      }
    }
    return nullptr;
  }

  // The edges and graph ports whose packets reach or leave `node`.
  std::vector<std::string> crossings(const GraphNode& node) const {
    std::vector<std::string> out;
    for (const GraphPortBinding& input : graph_->inputs()) {
      if (input.node == node.id) {
        out.push_back("input:" + input.name);
      }
    }
    for (const GraphEdge& edge : graph_->edges()) {
      if (edge.from.node == node.id || edge.to.node == node.id) {
        out.push_back(edge.id);
      }
    }
    for (const GraphPortBinding& output : graph_->outputs()) {
      if (output.node == node.id) {
        out.push_back("output:" + output.name);
      }
    }
    return out;
  }

  // A node served by a plugin or a host: its boundaries (FR-PLUGIN-003), the edges that cross
  // them (serialized and copied) and the expected bandwidth across.
  void boundary(const GraphNode& node, GraphReport& report) const {
    const Result<NodeOrigin> origin = registry().origin(node.type_id);
    if (!origin.ok() || origin->hosting == NodeHosting::InProcess) {
      return;
    }
    ReportBoundary b;
    b.node = node.id;
    b.type = node.type_id;
    b.hosting = origin->hosting;
    b.location = origin->location;
    if (origin->hosting != NodeHosting::RemoteHost) {
      b.signature = origin->signature;
    }
    if (origin->hosting == NodeHosting::Plugin) {
      b.crosses = {"trust"};
      b.bandwidth = "in the engine's process: packets are shared, not copied";
      report.boundaries.push_back(std::move(b));
      return;
    }
    const bool remote = origin->hosting == NodeHosting::RemoteHost;
    b.crosses = remote ? std::vector<std::string>{"process", "network", "serialization", "trust"}
                       : std::vector<std::string>{"process", "serialization", "trust"};
    if (!remote) {
      b.sandbox = origin->sandbox;
    }
    if (remote) {
      std::string host;
      std::uint16_t port = 0;
      const bool loopback = fe::detail::split_endpoint(origin->location, false, host, port).ok() &&
                            fe::detail::is_loopback_host(host);
      b.network = loopback ? "loopback" : "trusted network";
    }
    b.crossings = crossings(node);
    const RemotePeerSpec* peer = remote ? find_peer(origin->location) : nullptr;
    if (peer != nullptr && peer->max_bandwidth_bytes_per_s != 0) {
      b.bandwidth_bytes_per_s = peer->max_bandwidth_bytes_per_s;
      b.bandwidth = "at most " + std::to_string(peer->max_bandwidth_bytes_per_s) +
                    " bytes/s each way (the deployment's maxBandwidthBytesPerS for peer '" +
                    origin->location + "')";
    } else {
      b.bandwidth = remote ? "unknown (no declared rate: set maxBandwidthBytesPerS for the peer)"
                           : "unknown (no declared rate; local IPC)";
    }
    const std::string where = remote ? "remote host '" + origin->location + "'"
                                     : "plugin host for '" + origin->location + "'";
    for (const std::string& crossing : b.crossings) {
      report.copies.push_back(
          {"serialization", crossing,
           "packets to or from node '" + node.id + "' on " + where +
               " are serialized (header, metadata) and their payloads copied in chunks "
               "(CopyReason::Ipc)"});
    }
    report.boundaries.push_back(std::move(b));
  }

  static void place(const GraphNode& node, GraphReport& report) {
    report.placements.push_back(
        {node.id, node.type_id, domain_of(node), node.descriptor.concurrency.model,
         max_concurrency(node.descriptor.concurrency), node.descriptor.thread_model,
         placement_guarantee(node.descriptor.thread_model), node.descriptor.determinism,
         node.descriptor.tolerance});
  }

  void copies(GraphReport& report) const {
    std::map<std::string, std::size_t> consumers;
    for (const GraphEdge& edge : graph_->edges()) {
      ++consumers[edge.from.node + "." + edge.from.port];
    }
    for (const GraphPortBinding& output : graph_->outputs()) {
      ++consumers[output.node + "." + output.port];
    }
    for (const auto& [port, count] : consumers) {
      if (count > 1) {
        report.copies.push_back({"fan-out", port,
                                 std::to_string(count) +
                                     " consumers share each packet (zero copy); a consumer "
                                     "that writes a payload copies it (copy-on-write)"});
      }
    }
    const auto queue = [&report](const std::string& where, const EdgeOptions& options) {
      if (options.policy == QueueFullPolicy::SpillToDisk) {
        report.copies.push_back({"spill", where,
                                 "overflowing packets are written to disk and copied back "
                                 "into the spill pool (CopyReason::Spill)"});
      } else if (options.policy == QueueFullPolicy::Coalesce) {
        report.copies.push_back(
            {"coalesce", where, "overflowing packets are merged; the merge may copy payloads"});
      }
    };
    for (const GraphEdge& edge : graph_->edges()) {
      queue(edge.id, edge.options);
    }
    for (const GraphPortBinding& input : graph_->inputs()) {
      queue("input:" + input.name, input.options);
    }
    for (const GraphPortBinding& output : graph_->outputs()) {
      queue("output:" + output.name, output.options);
    }
  }

  // The fe.transfer nodes: inserted on an edge between memory domains, or named by the graph.
  void transfers(GraphReport& report) const {
    for (const GraphNode& node : graph_->nodes()) {
      if (node.type_id != kTransferNodeType) {
        continue;
      }
      ReportTransfer t;
      t.node = node.id;
      t.from = node.descriptor.inputs[0].memory_domain;
      t.to = node.descriptor.outputs[0].memory_domain;
      for (const GraphTransfer& inserted : graph_->transfers()) {
        if (inserted.node == node.id) {
          t.edge = inserted.edge;
          t.inserted = true;
        }
      }
      report.copies.push_back({"memory-domain", t.inserted ? t.edge : node.id + ".in",
                               "payloads are converted " + std::string(memory_domain_name(t.from)) +
                                   " -> " + std::string(memory_domain_name(t.to)) + " by " +
                                   (t.inserted ? "inserted node '" : "node '") + node.id +
                                   "' (CopyReason::Transfer)"});
      report.transfers.push_back(std::move(t));
    }
  }

  // The schema match each edge was accepted with when the graph was built.
  void schemas(GraphReport& report) const {
    for (const GraphEdge& edge : graph_->edges()) {
      if (edge.schema.kind != SchemaMatchKind::None) {
        report.schema_matches.push_back({edge.id, edge.schema});
      }
    }
  }

  void budgets(GraphReport& report) const {
    const auto add = [&report](const EdgeOptions& options) {
      report.queue_packets = saturating_add(report.queue_packets, options.max_packets);
      report.queue_bytes = saturating_add(report.queue_bytes, options.max_bytes);
      report.staged_packets = saturating_add(report.staged_packets, options.max_staged_packets);
      if (options.policy == QueueFullPolicy::SpillToDisk) {
        report.spill_packets = saturating_add(report.spill_packets, options.spill.max_packets);
        report.spill_bytes = saturating_add(report.spill_bytes, options.spill.max_bytes);
      }
    };
    for (const GraphEdge& edge : graph_->edges()) {
      add(edge.options);
    }
    for (const GraphPortBinding& input : graph_->inputs()) {
      add(input.options);
    }
    for (const GraphPortBinding& output : graph_->outputs()) {
      add(output.options);
    }
    report.matcher_demand = graph_->matcher_demand();
    report.matcher_budget = graph_->matcher_budget();
  }

  // A node with data inputs that runs one activation at a time.
  void bottleneck(const GraphNode& node, GraphReport& report) const {
    if (max_concurrency(node.descriptor.concurrency) != 1) {
      return;
    }
    bool data_input = false;
    for (const GraphEdge& edge : graph_->edges()) {
      if (edge.to.node == node.id) {
        const std::size_t p = node.descriptor.input_index(edge.to.port);
        data_input = data_input || is_data(node.descriptor.inputs[p].traffic_class);
      }
    }
    for (const GraphPortBinding& input : graph_->inputs()) {
      data_input = data_input || input.node == node.id;
    }
    if (!data_input) {
      return;
    }
    const std::string domain = domain_of(node);
    std::string reason = std::string(concurrency_model_name(node.descriptor.concurrency.model)) +
                         ": one activation at a time limits the rate of its data path";
    const std::uint32_t workers = workers_of(domain);
    if (workers > 1) {
      reason += " (domain '" + domain + "' has " + std::to_string(workers) + " workers)";
    }
    report.bottlenecks.push_back({node.id, node.descriptor.concurrency.model, domain, reason});
  }

  void conflicts(const GraphNode& node, GraphReport& report) const {
    const std::string& domain = node.options.domain;
    if (node.descriptor.concurrency.model == ConcurrencyModel::DedicatedThread && !domain.empty()) {
      report.domain_conflicts.push_back("node '" + node.id + "' is DedicatedThread: domain '" +
                                        domain + "' is not used for its placement");
    }
    const std::string name = domain.empty() ? std::string(kDefaultDomain) : domain;
    const ExecutionDomainOptions* defined = find_domain(name);
    if (defined == nullptr && name != kDefaultDomain) {
      report.domain_conflicts.push_back("node '" + node.id + "' needs domain '" + name +
                                        "', which the engine must define (no deployment "
                                        "defines it)");
    }
    if (defined != nullptr && defined->low_latency && node.descriptor.may_block &&
        node.options.allow_blocking_on_low_latency &&
        node.descriptor.concurrency.model != ConcurrencyModel::DedicatedThread) {
      report.domain_conflicts.push_back("node '" + node.id + "' may block on low-latency domain '" +
                                        name + "' (allowed by allowBlockingOnLowLatency)");
    }
    if (defined != nullptr &&
        node.descriptor.concurrency.model != ConcurrencyModel::DedicatedThread) {
      const EngineCapabilities& caps = options_->capabilities;
      const bool supported =
          defined->placement == PlacementMode::Automatic ||
          (defined->placement == PlacementMode::Prefer && caps.placement_prefer) ||
          (defined->placement == PlacementMode::Restrict && caps.placement_restrict);
      if (!supported) {
        report.domain_conflicts.push_back(
            "node '" + node.id + "' runs on domain '" + name + "', whose " +
            std::string(placement_mode_name(defined->placement)) +
            " placement the target platform does not support (" +
            std::string(cpu_failure_policy_name(defined->on_placement_failure)) + ")");
      }
      if (!defined->active_phases.empty()) {
        report.domain_conflicts.push_back(
            "node '" + node.id + "' runs on domain '" + name + "', active only in phase(s) " +
            fe::detail::phase_list(defined->active_phases) +
            " (parked, with its CPUs released, in the other phases and outside Runs)");
      }
      if (defined->memory.policy != NumaPolicy::Any && !caps.numa_placement) {
        report.domain_conflicts.push_back(
            "node '" + node.id + "' runs on domain '" + name + "', whose NUMA memory hint (" +
            std::string(numa_policy_name(defined->memory.policy)) +
            ") the target platform does not support (" +
            std::string(numa_failure_policy_name(defined->memory.on_failure)) + ")");
      }
    }
  }

  const GraphRevision* graph_;
  const ValidationOptions* options_;
};

// "1610612736 B (1.5 GiB)".
std::string bytes_text(std::size_t bytes) {
  if (bytes == SIZE_MAX) {
    return "unbounded";
  }
  constexpr double kKiB = 1024.0;
  std::string exact = std::to_string(bytes) + " B";
  constexpr std::array<std::string_view, 4> kUnits = {"KiB", "MiB", "GiB", "TiB"};
  auto scaled = static_cast<double>(bytes);
  int unit = -1;
  while (scaled >= kKiB && unit < 3) {
    scaled /= kKiB;
    ++unit;
  }
  if (unit < 0) {
    return exact;
  }
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out.setf(std::ios::fixed);
  out.precision(scaled < 10.0 ? 1 : 0);
  out << scaled;
  return exact + " (" + out.str() + " " + std::string(kUnits[static_cast<std::size_t>(unit)]) + ")";
}

std::string bound_text(std::size_t value) {
  return value == 0 ? "unbounded" : std::to_string(value);
}

std::string phases_text(const std::vector<PhaseKind>& phases) {
  std::string out;
  for (const PhaseKind phase : phases) {
    out += (out.empty() ? "" : ", ") + std::string(phase_kind_name(phase));
  }
  return out;
}

// The execution boundaries of a graph report.
void format_boundaries(const GraphReport& g, std::string& out) {
  out += "  execution boundaries:" +
         std::string(g.boundaries.empty() ? " none (every node runs in-process)\n" : "\n");
  for (const ReportBoundary& b : g.boundaries) {
    std::string crosses;
    for (const std::string& c : b.crosses) {
      crosses += (crosses.empty() ? "" : ", ") + c;
    }
    out += "    " + printable(b.node) + " (" + printable(b.type) + ") " +
           std::string(node_hosting_name(b.hosting)) + " " + printable(b.location) +
           (b.network.empty() ? std::string() : " [" + b.network + "]") +
           (b.sandbox.empty() || b.sandbox == "none" ? std::string()
                                                     : " [sandbox: " + printable(b.sandbox) + "]") +
           (b.signature.empty() || b.signature == "unchecked"
                ? std::string()
                : " [signature: " + printable(b.signature) + "]") +
           ": " + crosses;
    if (!b.crossings.empty()) {
      std::string edges;
      for (const std::string& c : b.crossings) {
        edges += (edges.empty() ? "" : ", ") + printable(c);
      }
      out += "; crossed by " + edges;
    }
    out += "\n";
  }
}

// The expected bandwidth across each remote boundary.
void format_remote_bandwidth(const GraphReport& g, std::string& out) {
  bool remote = false;
  for (const ReportBoundary& b : g.boundaries) {
    if (b.hosting == NodeHosting::RemoteHost) {
      out += std::string(remote ? "" : "  remote bandwidth:\n") + "    " + printable(b.node) +
             " at " + printable(b.location) + ": " + printable(b.bandwidth) + "\n";
      remote = true;
    }
  }
  if (!remote) {
    out += "  remote bandwidth: none (no remote nodes)\n";
  }
}

std::string version_text(std::uint32_t version) {
  return version == 0 ? std::string("unspecified") : "v" + std::to_string(version);
}

// "schema 7 'frame' v2 -> v3, range (reads v1..v3)".
std::string schema_match_text(const SchemaMatch& m) {
  std::string out = "schema " + std::to_string(m.schema_id);
  if (!m.name.empty()) {
    out += " '" + printable(m.name) + "'";
  }
  out += " producer " + version_text(m.producer_version) + " -> consumer " +
         version_text(m.consumer_version) + ", " + std::string(schema_match_kind_name(m.kind));
  if (m.name.empty()) {
    out += " (not registered)";
  } else if (m.kind == SchemaMatchKind::Range) {
    out += " (reads v" + std::to_string(m.min_readable_version) + ".." +
           version_text(m.consumer_version) + ")";
  }
  return out;
}

void format_schema_matches(const GraphReport& g, std::string& out) {
  if (g.schema_matches.empty()) {
    out += "  schema matches: none (no edge between ports with schemas)\n";
    return;
  }
  out += "  schema matches:\n";
  for (const ReportSchemaMatch& m : g.schema_matches) {
    out += "    " + printable(m.edge) + ": " + schema_match_text(m.match) + "\n";
  }
}

// Expansion provenance: one line per instance or template item.
void format_instances(const GraphReport& g, std::string& out) {
  if (g.instances.empty()) {
    return;
  }
  out += "  subgraph instances:\n";
  for (const InstanceExpansion& instance : g.instances) {
    out += "    " + printable(instance.id) + ": " + printable(instance.subgraph) + "@" +
           std::to_string(instance.version) + " from " + printable(instance.path) + "; nodes";
    for (const std::string& node : instance.nodes) {
      out += " " + printable(node);
    }
    for (const auto& [name, target] : instance.operations) {
      out += "; operation " + printable(name) + " = " + printable(target);
    }
    for (const auto& [name, workers] : instance.domains) {
      out += "; domain " + printable(name) + " >= " + std::to_string(workers) + " workers";
    }
    out += "\n";
  }
}

// "; outputs <kind> (<tolerance>) in replay comparison" for a node type that declares
// non-determinism (NFR-DET-002), else nothing.
std::string determinism_note(const ReportPlacement& p) {
  if (p.determinism == Determinism::Deterministic) {
    return {};
  }
  std::string note = "; outputs " + std::string(determinism_name(p.determinism));
  if (p.determinism == Determinism::Numeric) {
    note += " (" + tolerance_text(p.tolerance) + ")";
  }
  return note + " in replay comparison";
}

// Names and messages come from documents: printable() keeps them on one line.
void format_graph(const GraphReport& g, std::string& out) {
  out += "graph '" + printable(g.graph) + "'";
  if (!g.phases.empty()) {
    out += " (phases: " + phases_text(g.phases) + ")";
  }
  out += ": " + std::to_string(g.nodes) + " nodes, " + std::to_string(g.edges) + " edges\n";
  format_boundaries(g, out);
  out += "  placement:\n";
  for (const ReportPlacement& p : g.placements) {
    out += "    " + printable(p.node) + " (" + printable(p.type) + ") on " + printable(p.domain) +
           ", " + std::string(concurrency_model_name(p.concurrency)) + " (" +
           (p.max_concurrency == 0 ? std::string("domain-bounded")
                                   : "max " + std::to_string(p.max_concurrency)) +
           "), " + std::string(thread_model_name(p.thread_model)) + " threads: placement covers " +
           (p.guarantee == PlacementGuarantee::AllThreads ? "all threads (Thread Service)"
                                                          : "the entry thread only");
    out += determinism_note(p) + "\n";
  }
  out += "  potential copies:" + std::string(g.copies.empty() ? " none\n" : "\n");
  for (const ReportCopy& c : g.copies) {
    out += "    " + c.kind + " " + printable(c.where) + ": " + printable(c.detail) + "\n";
  }
  if (g.transfers.empty()) {
    out +=
        "  memory-domain transitions: none (ports of an edge share one memory domain; "
        "conversions are explicit nodes)\n";
  } else {
    out += "  memory-domain transitions:\n";
    for (const ReportTransfer& t : g.transfers) {
      out += "    " + printable(t.node) + ": " + std::string(memory_domain_name(t.from)) + " -> " +
             std::string(memory_domain_name(t.to)) +
             (t.inserted ? ", inserted on edge " + printable(t.edge) : std::string()) + "\n";
    }
  }
  format_schema_matches(g, out);
  out += "  queue budget: " + std::to_string(g.queue_packets) + " packets, " +
         bytes_text(g.queue_bytes) + ", " + std::to_string(g.staged_packets) +
         " staged packets; spill " + std::to_string(g.spill_packets) + " packets, " +
         bytes_text(g.spill_bytes) + "\n";
  const bool budgeted = g.matcher_budget.max_packets != 0 || g.matcher_budget.max_bytes != 0;
  out += "  matcher buffers: " + std::to_string(g.matcher_demand.max_packets) + " packets, " +
         bytes_text(g.matcher_demand.max_bytes) + "; graph budget " +
         (budgeted ? bound_text(g.matcher_budget.max_packets) + " packets, " +
                         (g.matcher_budget.max_bytes == 0 ? std::string("unbounded bytes")
                                                          : bytes_text(g.matcher_budget.max_bytes))
                   : std::string("none")) +
         "\n";
  out += "  single-threaded bottlenecks:" + std::string(g.bottlenecks.empty() ? " none\n" : "\n");
  for (const ReportBottleneck& b : g.bottlenecks) {
    out += "    " + printable(b.node) + " on " + printable(b.domain) + ": " + printable(b.reason) +
           "\n";
  }
  out += "  domain / CPU conflicts:" + std::string(g.domain_conflicts.empty() ? " none\n" : "\n");
  for (const std::string& c : g.domain_conflicts) {
    out += "    " + printable(c) + "\n";
  }
  format_remote_bandwidth(g, out);
  out +=
      "  non-hot-updatable parameters:" + std::string(g.non_hot_params.empty() ? " none\n" : "\n");
  for (const ReportParam& p : g.non_hot_params) {
    out += "    " + printable(p.node) + "." + printable(p.param) + " (" +
           std::string(update_mode_name(p.mode)) + ", " +
           std::string(param_category_name(p.category)) + ")\n";
  }
  format_instances(g, out);
}

JsonValue str(std::string text) {
  return JsonValue::string(std::move(text));
}
JsonValue str(std::string_view text) {
  return JsonValue::string(std::string(text));
}
JsonValue num(std::size_t value) {
  return JsonValue::unsigned_integer(value);
}

// Expansion provenance of one instance or template item.
JsonValue instance_json(const InstanceExpansion& instance) {
  JsonValue out = JsonValue::object();
  out.set("id", str(instance.id));
  out.set("instance", str(instance.instance));
  out.set("item", str(instance.item));
  out.set("subgraph", str(instance.subgraph));
  out.set("version", JsonValue::unsigned_integer(instance.version));
  out.set("path", str(instance.path));
  JsonValue params = JsonValue::object();
  for (const auto& [name, value] : instance.params) {
    params.set(name, param_value_to_json(value));
  }
  out.set("params", std::move(params));
  JsonValue nodes = JsonValue::array();
  for (const std::string& node : instance.nodes) {
    nodes.push_back(str(node));
  }
  out.set("nodes", std::move(nodes));
  JsonValue operations = JsonValue::object();
  for (const auto& [name, target] : instance.operations) {
    operations.set(name, str(target));
  }
  out.set("operations", std::move(operations));
  JsonValue domains = JsonValue::object();
  for (const auto& [name, workers] : instance.domains) {
    domains.set(name, JsonValue::unsigned_integer(workers));
  }
  out.set("minWorkers", std::move(domains));
  return out;
}

JsonValue graph_json(const GraphReport& g) {
  JsonValue out = JsonValue::object();
  out.set("graph", str(g.graph));
  JsonValue phases = JsonValue::array();
  for (const PhaseKind phase : g.phases) {
    phases.push_back(str(phase_kind_name(phase)));
  }
  out.set("phases", std::move(phases));
  out.set("nodes", num(g.nodes));
  out.set("edges", num(g.edges));
  JsonValue boundaries = JsonValue::array();
  JsonValue bandwidth = JsonValue::array();
  for (const ReportBoundary& b : g.boundaries) {
    JsonValue item = JsonValue::object();
    item.set("node", str(b.node));
    item.set("type", str(b.type));
    item.set("hosting", str(node_hosting_name(b.hosting)));
    item.set("location", str(b.location));
    JsonValue crosses = JsonValue::array();
    for (const std::string& c : b.crosses) {
      crosses.push_back(str(c));
    }
    item.set("crosses", std::move(crosses));
    item.set("network", str(b.network));
    if (b.hosting == NodeHosting::ProcessHost) {
      item.set("sandbox", str(b.sandbox));
    }
    if (b.hosting != NodeHosting::RemoteHost) {
      item.set("signature", str(b.signature));
    }
    JsonValue crossings = JsonValue::array();
    for (const std::string& c : b.crossings) {
      crossings.push_back(str(c));
    }
    item.set("crossings", std::move(crossings));
    item.set("bandwidthBytesPerSecond", JsonValue::unsigned_integer(b.bandwidth_bytes_per_s));
    item.set("bandwidth", str(b.bandwidth));
    if (b.hosting == NodeHosting::RemoteHost) {
      JsonValue rate = JsonValue::object();
      rate.set("node", str(b.node));
      rate.set("endpoint", str(b.location));
      rate.set("bytesPerSecond", JsonValue::unsigned_integer(b.bandwidth_bytes_per_s));
      rate.set("detail", str(b.bandwidth));
      bandwidth.push_back(std::move(rate));
    }
    boundaries.push_back(std::move(item));
  }
  out.set("boundaries", std::move(boundaries));
  JsonValue placements = JsonValue::array();
  for (const ReportPlacement& p : g.placements) {
    JsonValue item = JsonValue::object();
    item.set("node", str(p.node));
    item.set("type", str(p.type));
    item.set("domain", str(p.domain));
    item.set("concurrency", str(concurrency_model_name(p.concurrency)));
    item.set("maxConcurrency", num(p.max_concurrency));
    item.set("threadModel", str(thread_model_name(p.thread_model)));
    item.set("placementGuarantee", str(placement_guarantee_name(p.guarantee)));
    item.set("determinism", str(determinism_name(p.determinism)));
    JsonValue tolerance = JsonValue::object();
    tolerance.set("abs", JsonValue::number(p.tolerance.abs));
    tolerance.set("rel", JsonValue::number(p.tolerance.rel));
    item.set("tolerance", std::move(tolerance));
    placements.push_back(std::move(item));
  }
  out.set("placements", std::move(placements));
  JsonValue copies = JsonValue::array();
  for (const ReportCopy& c : g.copies) {
    JsonValue item = JsonValue::object();
    item.set("kind", str(c.kind));
    item.set("where", str(c.where));
    item.set("detail", str(c.detail));
    copies.push_back(std::move(item));
  }
  out.set("copies", std::move(copies));
  JsonValue transfers = JsonValue::array();
  for (const ReportTransfer& t : g.transfers) {
    JsonValue item = JsonValue::object();
    item.set("node", str(t.node));
    item.set("edge", str(t.edge));
    item.set("from", str(memory_domain_name(t.from)));
    item.set("to", str(memory_domain_name(t.to)));
    item.set("inserted", JsonValue::boolean(t.inserted));
    transfers.push_back(std::move(item));
  }
  out.set("memoryDomainTransitions", std::move(transfers));
  JsonValue schemas = JsonValue::array();
  for (const ReportSchemaMatch& m : g.schema_matches) {
    JsonValue item = JsonValue::object();
    item.set("edge", str(m.edge));
    item.set("schemaId", JsonValue::unsigned_integer(m.match.schema_id));
    item.set("name", str(m.match.name));
    item.set("registered", JsonValue::boolean(!m.match.name.empty()));
    item.set("rule", str(schema_match_kind_name(m.match.kind)));
    item.set("producerVersion", JsonValue::unsigned_integer(m.match.producer_version));
    item.set("consumerVersion", JsonValue::unsigned_integer(m.match.consumer_version));
    item.set("minReadableVersion", JsonValue::unsigned_integer(m.match.min_readable_version));
    schemas.push_back(std::move(item));
  }
  out.set("schemaMatches", std::move(schemas));
  JsonValue queues = JsonValue::object();
  queues.set("packets", num(g.queue_packets));
  queues.set("bytes", num(g.queue_bytes));
  queues.set("stagedPackets", num(g.staged_packets));
  queues.set("spillPackets", num(g.spill_packets));
  queues.set("spillBytes", num(g.spill_bytes));
  JsonValue matchers = JsonValue::object();
  matchers.set("packets", num(g.matcher_demand.max_packets));
  matchers.set("bytes", num(g.matcher_demand.max_bytes));
  matchers.set("budgetPackets", num(g.matcher_budget.max_packets));
  matchers.set("budgetBytes", num(g.matcher_budget.max_bytes));
  queues.set("matcher", std::move(matchers));
  out.set("queueBudget", std::move(queues));
  JsonValue bottlenecks = JsonValue::array();
  for (const ReportBottleneck& b : g.bottlenecks) {
    JsonValue item = JsonValue::object();
    item.set("node", str(b.node));
    item.set("concurrency", str(concurrency_model_name(b.concurrency)));
    item.set("domain", str(b.domain));
    item.set("reason", str(b.reason));
    bottlenecks.push_back(std::move(item));
  }
  out.set("bottlenecks", std::move(bottlenecks));
  JsonValue conflicts = JsonValue::array();
  for (const std::string& c : g.domain_conflicts) {
    conflicts.push_back(str(c));
  }
  out.set("domainConflicts", std::move(conflicts));
  out.set("remoteBandwidth", std::move(bandwidth));
  JsonValue params = JsonValue::array();
  for (const ReportParam& p : g.non_hot_params) {
    JsonValue item = JsonValue::object();
    item.set("node", str(p.node));
    item.set("param", str(p.param));
    item.set("updateMode", str(update_mode_name(p.mode)));
    item.set("category", str(param_category_name(p.category)));
    params.push_back(std::move(item));
  }
  out.set("nonHotParams", std::move(params));
  JsonValue instances = JsonValue::array();
  for (const InstanceExpansion& instance : g.instances) {
    instances.push_back(instance_json(instance));
  }
  out.set("instances", std::move(instances));
  return out;
}

}  // namespace

CompileReport compile_report(std::string_view json, const ValidationOptions& options) {
  CompileReport report;
  Result<JsonValue> document = parse_json(json, options.json);
  if (!document.ok()) {
    report.validation = validate_document(json, options);
    return report;
  }
  detail::Validated validated = detail::validate(*document, options);
  report.kind = validated.report.kind;
  report.validation = std::move(validated.report);
  for (detail::ValidatedGraph& graph : validated.graphs) {
    report.graphs.push_back(GraphReporter(graph.graph, options).build(std::move(graph.phases)));
    report.graphs.back().instances = std::move(graph.instances);
  }
  return report;
}

std::string format_report(const CompileReport& report) {
  std::string out;
  for (const GraphReport& graph : report.graphs) {
    format_graph(graph, out);
  }
  return out;
}

JsonValue report_to_json(const CompileReport& report) {
  JsonValue out = JsonValue::object();
  if (report.kind.has_value()) {
    out.set("kind", str(document_kind_name(*report.kind)));
  }
  JsonValue graphs = JsonValue::array();
  for (const GraphReport& graph : report.graphs) {
    graphs.push_back(graph_json(graph));
  }
  out.set("graphs", std::move(graphs));
  out.set("validation", diagnostics_to_json(report.validation));
  return out;
}

}  // namespace fe::text
