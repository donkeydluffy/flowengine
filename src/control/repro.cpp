// Minimal repro bundles (flowengine/control/repro.h, docs/recording-format.md "Repro
// bundles"): the problem packet and the input packets its node needed, taken from a recording
// with the recording reader, written as a recording subset next to the node's graph and a
// Node Test Harness script.
#include "flowengine/control/repro.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <fstream>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/node_test_harness.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"

#include "control/control_core.h"
#include "control/json_forms.h"

#ifdef FE_CONTROL_RECORDING
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#endif

namespace fe::control {
namespace {

#ifdef FE_CONTROL_RECORDING

namespace fs = std::filesystem;
using text::JsonValue;

constexpr std::string_view kScriptFile = "repro.json";
constexpr std::string_view kGraphFile = "graph.json";
constexpr std::string_view kRecordingDir = "recording";

std::string where(const std::string& directory, std::string_view file) {
  return (fs::path(directory) / std::string(file)).string();
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): path, then content.
Status write_text(const std::string& path, const std::string& content) {
  std::ofstream out(path, std::ios::binary | std::ios::trunc);
  out << content;
  out.close();
  if (!out) {
    return {StatusCode::DataLoss, "repro bundle: cannot write '" + path + "'"};
  }
  return {};
}

Result<JsonValue> read_json(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return not_found_error("repro bundle: cannot read '" + path + "'");
  }
  std::ostringstream content;
  content << in.rdbuf();
  Result<JsonValue> parsed = text::parse_json(content.str());
  if (!parsed.ok()) {
    return invalid_argument_error("repro bundle: '" + path + "': " + parsed.status().message());
  }
  return parsed;
}

// The part of a node failure message after "node '<id>' (type <type>) " (the engine's
// annotation, which names the node differently in the harness), or the whole message.
std::string failure_detail(const std::string& message, std::string_view node,
                           std::string_view type) {
  const std::string marker = "node '" + std::string(node) + "' (type " + std::string(type) + ") ";
  const std::size_t at = message.find(marker);
  return at == std::string::npos ? message : message.substr(at + marker.size());
}

namespace rec = fe::recording;

bool port_level(rec::PointKind kind) noexcept {
  return kind != rec::PointKind::InputPort && kind != rec::PointKind::Edge;
}

// One edge into the node (a graph edge or a graph input binding) and its input port.
struct Feed {
  std::string edge;
  std::string from_node;
  std::string from_port;
  std::string port;
};

std::vector<Feed> feeds_of(const GraphRevision& graph, const std::string& node) {
  std::vector<Feed> feeds;
  for (const GraphEdge& edge : graph.edges()) {
    if (edge.to.node == node) {
      feeds.push_back({edge.id, edge.from.node, edge.from.port, edge.to.port});
    }
  }
  for (const GraphPortBinding& binding : graph.inputs()) {
    if (binding.node == node) {
      const std::string input = "input:" + binding.name;
      std::string edge = input;
      edge += "->";
      edge += node;
      edge += ".";
      edge += binding.port;
      feeds.push_back({std::move(edge), input, {}, binding.port});
    }
  }
  return feeds;
}

bool records(const rec::RecordedChannel& channel, const Feed& feed) {
  if (!port_level(channel.point_kind)) {
    return channel.edge == feed.edge;
  }
  return channel.from_node == feed.from_node &&
         (feed.from_port.empty() || channel.from_port == feed.from_port);
}

// Channel ID -> input port of the node: per feeding edge the channel that recorded it (the
// highest level, then the latest graph revision, then the lowest ID, as replay chooses).
std::map<std::uint32_t, std::string> port_channels(const rec::RecordingInfo& info,
                                                   const GraphRevision& graph,
                                                   const std::string& node) {
  std::map<std::uint32_t, std::string> out;
  for (const Feed& feed : feeds_of(graph, node)) {
    const rec::RecordedChannel* best = nullptr;
    for (const rec::RecordedChannel& channel : info.channels) {
      if (channel.graph != graph.name() || !records(channel, feed)) {
        continue;
      }
      if (best == nullptr || channel.level > best->level ||
          (channel.level == best->level && channel.graph_revision > best->graph_revision)) {
        best = &channel;
      }
    }
    if (best != nullptr) {
      out.emplace(best->id, feed.port);
    }
  }
  return out;
}

// The nodes a channel's packets went into (graph outputs excluded).
std::set<std::string> consumers(const rec::RecordedChannel& channel, const GraphRevision& graph) {
  std::set<std::string> out;
  for (const GraphNode& node : graph.nodes()) {
    for (const Feed& feed : feeds_of(graph, node.id)) {
      if (records(channel, feed)) {
        out.insert(node.id);
      }
    }
  }
  return out;
}

bool selects(const ReproRequest& request, const PacketHeader& header) {
  return (request.packet_id == 0 || header.packet_id == request.packet_id) &&
         (!request.sequence.has_value() || header.sequence == *request.sequence);
}

std::string describe_selector(const ReproRequest& request) {
  std::string text = "packet";
  text += request.packet_id != 0 ? " " + std::to_string(request.packet_id) : "";
  text += request.sequence.has_value() ? " sequence " + std::to_string(*request.sequence) : "";
  return text;
}

// The first error event of the timeline that names a node ("node '<id>' (type <t>) "),
// restricted to `node` when given: the node and the failure.
struct RecordedFailure {
  std::string node;
  Status status;
};

Result<std::optional<RecordedFailure>> recorded_failure(const rec::RecordingReader& reader,
                                                        const GraphRevision& graph,
                                                        const std::string& node) {
  rec::ReadQuery query;
  query.packets = false;
  query.markers = false;
  rec::RecordingCursor cursor = reader.cursor(query);
  rec::RecordingEntry entry;
  while (true) {
    FE_ASSIGN_OR_RETURN(const bool more, cursor.next(entry));
    if (!more) {
      return std::optional<RecordedFailure>();
    }
    const Status& error = entry.timeline.event.error;
    if (entry.kind != rec::EntryKind::Timeline || error.ok()) {
      continue;
    }
    for (const GraphNode& candidate : graph.nodes()) {
      const std::string marker = "node '" + candidate.id + "' (type " + candidate.type_id + ") ";
      if ((node.empty() || node == candidate.id) &&
          error.message().find(marker) != std::string::npos) {
        return std::optional<RecordedFailure>(RecordedFailure{candidate.id, error});
      }
    }
  }
}

// The node a bundle is for: the requested one, the one the recording's first error names,
// or the only consumer of the first selected packet.
Result<std::string> choose_node(const rec::RecordingReader& reader, const GraphRevision& graph,
                                const ReproRequest& request,
                                const std::optional<RecordedFailure>& failure) {
  if (!request.node.empty()) {
    if (graph.find_node(request.node) == nullptr) {
      return not_found_error("repro bundle: graph '" + graph.name() + "' has no node '" +
                             request.node + "'");
    }
    return request.node;
  }
  if (failure.has_value()) {
    return failure->node;
  }
  rec::ReadQuery query;
  query.timeline = false;
  query.markers = false;
  rec::RecordingCursor cursor = reader.cursor(query);
  rec::RecordingEntry entry;
  while (true) {
    FE_ASSIGN_OR_RETURN(const bool more, cursor.next(entry));
    if (!more) {
      return not_found_error("repro bundle: no recorded " + describe_selector(request));
    }
    const rec::RecordedChannel* channel = reader.info().channel(entry.packet.channel);
    if (entry.kind != rec::EntryKind::Packet || entry.packet.control || channel == nullptr ||
        channel->graph != graph.name() || !selects(request, entry.packet.packet->header())) {
      continue;
    }
    const std::set<std::string> nodes = consumers(*channel, graph);
    if (nodes.size() != 1) {
      return invalid_argument_error("repro bundle: the " + describe_selector(request) +
                                    " went into " + std::to_string(nodes.size()) +
                                    " nodes: name the node");
    }
    return *nodes.begin();
  }
}

// The entries a bundle keeps: per port the `history` packets before the problem packet, the
// problem packet, and on the other ports `lookahead` packets after it.
struct Selection {
  std::map<std::string, std::deque<rec::RecordingEntry>, std::less<>> before;
  std::map<std::string, std::vector<rec::RecordingEntry>, std::less<>> after;
  // The problem packet, once `found`.
  bool found = false;
  rec::RecordingEntry problem;
  std::string problem_port;
};

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the request, then the entry.
void take_entry(const ReproRequest& request, const std::string& port, rec::RecordingEntry entry,
                Selection& selection) {
  if (!selection.found) {
    if (selects(request, entry.packet.packet->header())) {
      selection.found = true;
      selection.problem = std::move(entry);
      selection.problem_port = port;
      return;
    }
    std::deque<rec::RecordingEntry>& kept = selection.before[port];
    kept.push_back(std::move(entry));
    while (kept.size() > request.history) {
      kept.pop_front();
    }
    return;
  }
  std::vector<rec::RecordingEntry>& kept = selection.after[port];
  if (port != selection.problem_port && kept.size() < request.lookahead) {
    kept.push_back(std::move(entry));
  }
}

Result<Selection> select_entries(const rec::RecordingReader& reader, const ReproRequest& request,
                                 const std::map<std::uint32_t, std::string>& channels) {
  rec::ReadQuery query;
  query.timeline = false;
  query.markers = false;
  for (const auto& entry : channels) {
    query.channels.push_back(entry.first);
  }
  rec::RecordingCursor cursor = reader.cursor(query);
  Selection selection;
  rec::RecordingEntry entry;
  while (true) {
    FE_ASSIGN_OR_RETURN(const bool more, cursor.next(entry));
    if (!more) {
      break;
    }
    const auto port = channels.find(entry.packet.channel);
    if (entry.kind == rec::EntryKind::Packet && port != channels.end() && !entry.packet.control) {
      take_entry(request, port->second, std::move(entry), selection);
    }
  }
  return selection;
}

Status check_levels(const rec::RecordingInfo& info,
                    const std::map<std::uint32_t, std::string>& channels,
                    const ReproRequest& request) {
  if (request.allow_partial_packets) {
    return {};
  }
  for (const auto& entry : channels) {
    const rec::RecordedChannel* channel = info.channel(entry.first);
    if (channel->level < rec::RecordLevel::FullPayload) {
      return invalid_argument_error("repro bundle: channel " + std::to_string(channel->id) + " (" +
                                    channel->edge + ") was recorded at level " +
                                    std::string(rec::record_level_name(channel->level)) +
                                    ": its packets lack data; allow partial packets to bundle it");
    }
  }
  return {};
}

// graph.json: the node alone, its ports bound to graph inputs and outputs.
Result<JsonValue> subgraph_json(const GraphRevision& graph, const GraphNode& node) {
  FE_ASSIGN_OR_RETURN(const JsonValue full, text::graph_to_json(graph));
  JsonValue out = JsonValue::object();
  for (const auto& [key, member] : full.members()) {
    if (key == "nodes") {
      JsonValue nodes = JsonValue::array();
      for (const JsonValue& item : member.items()) {
        const JsonValue* id = item.find("id");
        if (id != nullptr && id->as_string() == node.id) {
          nodes.push_back(item);
        }
      }
      out.set(key, std::move(nodes));
    } else if (key == "name") {
      out.set(key, JsonValue::string(graph.name() + "-repro"));
    } else if (key != "edges" && key != "inputs" && key != "outputs") {
      out.set(key, member);
    }
  }
  JsonValue inputs = JsonValue::array();
  for (const PortDescriptor& port : node.descriptor.inputs) {
    JsonValue binding = JsonValue::object();
    binding.set("name", JsonValue::string(port.id));
    binding.set("to", JsonValue::string(node.id + "." + port.id));
    inputs.push_back(std::move(binding));
  }
  JsonValue outputs = JsonValue::array();
  for (const PortDescriptor& port : node.descriptor.outputs) {
    JsonValue binding = JsonValue::object();
    binding.set("name", JsonValue::string(port.id));
    binding.set("from", JsonValue::string(node.id + "." + port.id));
    outputs.push_back(std::move(binding));
  }
  out.set("inputs", std::move(inputs));
  out.set("outputs", std::move(outputs));
  return out;
}

// The node's entries of a layer.
JsonValue params_json(const ConfigOverlay& layer, const std::string& node) {
  JsonValue out = JsonValue::object();
  const auto found = layer.find(node);
  if (found != layer.end()) {
    for (const auto& [id, value] : found->second.entries()) {
      out.set(id, text::param_value_to_json(value));
    }
  }
  return out;
}

struct ScriptInput {
  const GraphRevision* graph = nullptr;
  const GraphNode* node = nullptr;
  const ReproRequest* request = nullptr;
  std::string recording;
  std::string recording_id;
  std::map<std::uint32_t, std::string> channels;
  const rec::RecordingEntry* problem = nullptr;
  std::string problem_port;
  // The problem packet's sequence in the subset.
  std::uint64_t subset_sequence = 0;
  Status expected;
};

JsonValue script_json(const ScriptInput& in) {
  JsonValue out = JsonValue::object();
  out.set("schemaVersion", JsonValue::integer(kReproSchemaVersion));
  out.set("kind", JsonValue::string(std::string(kReproKind)));
  out.set("node", JsonValue::string(in.node->id));
  out.set("type", JsonValue::string(in.node->type_id));
  out.set("version", JsonValue::string(in.node->descriptor.version.to_string()));
  out.set("implementationVersion", JsonValue::string(in.node->descriptor.implementation_version));
  out.set("graph", JsonValue::string(std::string(kGraphFile)));
  out.set("recording", JsonValue::string(std::string(kRecordingDir)));
  JsonValue inputs = JsonValue::object();
  for (const PortDescriptor& port : in.node->descriptor.inputs) {
    JsonValue ids = JsonValue::array();
    for (const auto& [id, name] : in.channels) {
      if (name == port.id) {
        ids.push_back(JsonValue::unsigned_integer(id));
      }
    }
    inputs.set(port.id, std::move(ids));
  }
  out.set("inputs", std::move(inputs));
  out.set("deployment", params_json(in.request->deployment, in.node->id));
  out.set("runConfig", params_json(in.request->run_config, in.node->id));
  const PacketHeader& header = in.problem->packet.packet->header();
  JsonValue problem = JsonValue::object();
  problem.set("packetId", JsonValue::unsigned_integer(header.packet_id));
  problem.set("sequence", JsonValue::unsigned_integer(header.sequence));
  problem.set("port", JsonValue::string(in.problem_port));
  problem.set("channel", JsonValue::unsigned_integer(in.problem->packet.channel));
  problem.set("entrySequence", JsonValue::unsigned_integer(in.subset_sequence));
  out.set("problem", std::move(problem));
  out.set("expected", detail::status_json(in.expected));
  JsonValue source = JsonValue::object();
  source.set("recording", JsonValue::string(in.recording));
  source.set("recordingId", JsonValue::string(in.recording_id));
  source.set("entrySequence", JsonValue::unsigned_integer(in.problem->sequence));
  source.set("graph", JsonValue::string(in.graph->name()));
  source.set("graphRevision", JsonValue::unsigned_integer(in.graph->revision()));
  out.set("source", std::move(source));
  return out;
}

// The bundle's entries in recording order, with the problem packet's position among them.
std::vector<rec::RecordingEntry> ordered_entries(Selection& selection,
                                                 std::uint64_t& problem_index) {
  std::vector<rec::RecordingEntry> entries;
  for (auto& [port, kept] : selection.before) {
    entries.insert(entries.end(), std::make_move_iterator(kept.begin()),
                   std::make_move_iterator(kept.end()));
  }
  for (auto& [port, kept] : selection.after) {
    entries.insert(entries.end(), std::make_move_iterator(kept.begin()),
                   std::make_move_iterator(kept.end()));
  }
  entries.push_back(selection.problem);
  std::sort(entries.begin(), entries.end(),
            [](const rec::RecordingEntry& a, const rec::RecordingEntry& b) {
              return a.sequence < b.sequence;
            });
  for (std::size_t i = 0; i < entries.size(); ++i) {
    if (entries[i].sequence == selection.problem.sequence) {
      problem_index = i + 1;  // subsets number their entries from 1
    }
  }
  return entries;
}

Status check_request(const ReproRequest& request, const std::string& directory) {
  if (request.packet_id == 0 && !request.sequence.has_value()) {
    return invalid_argument_error("repro bundle: name the problem packet (packet ID or sequence)");
  }
  if (directory.empty()) {
    return invalid_argument_error("repro bundle: name the bundle directory");
  }
  std::error_code error;
  if (fs::exists(directory, error)) {
    return {StatusCode::AlreadyExists, "repro bundle: '" + directory + "' exists"};
  }
  return {};
}

// Creates the bundle directory (its parents as needed); AlreadyExists when it exists, so two
// bundles never share one.
Status claim_directory(const std::string& directory) {
  std::error_code error;
  const fs::path path(directory);
  if (path.has_parent_path()) {
    fs::create_directories(path.parent_path(), error);
  }
  const bool created = !error && fs::create_directory(path, error);
  if (error) {
    return {StatusCode::DataLoss,
            "repro bundle: cannot create '" + directory + "': " + error.message()};
  }
  if (!created) {
    return {StatusCode::AlreadyExists, "repro bundle: '" + directory + "' exists"};
  }
  return {};
}

Status expected_of(const ReproRequest& request, const std::optional<RecordedFailure>& failure,
                   const GraphNode& node) {
  Status expected;
  if (request.expected.has_value()) {
    expected = Status(request.expected->code(),
                      failure_detail(request.expected->message(), node.id, node.type_id));
  } else if (failure.has_value() && failure->node == node.id) {
    expected = Status(failure->status.code(),
                      failure_detail(failure->status.message(), node.id, node.type_id));
  }
  return expected;
}

struct Plan {
  const GraphNode* node = nullptr;
  std::map<std::uint32_t, std::string> channels;
  Selection selection;
  Status expected;
};

Result<Plan> plan_bundle(const rec::RecordingReader& reader, const GraphRevision& graph,
                         const ReproRequest& request) {
  FE_ASSIGN_OR_RETURN(const std::optional<RecordedFailure> failure,
                      recorded_failure(reader, graph, request.node));
  FE_ASSIGN_OR_RETURN(const std::string node_id, choose_node(reader, graph, request, failure));
  Plan plan;
  plan.node = graph.find_node(node_id);
  if (plan.node->descriptor.inputs.empty()) {
    return invalid_argument_error("repro bundle: node '" + node_id +
                                  "' is a source: a packet does not enter it");
  }
  plan.channels = port_channels(reader.info(), graph, node_id);
  if (plan.channels.empty()) {
    return not_found_error("repro bundle: the recording has no channel into node '" + node_id +
                           "'");
  }
  FE_RETURN_IF_ERROR(check_levels(reader.info(), plan.channels, request));
  FE_ASSIGN_OR_RETURN(plan.selection, select_entries(reader, request, plan.channels));
  if (!plan.selection.found) {
    return not_found_error("repro bundle: no recorded " + describe_selector(request) +
                           " went into node '" + node_id + "'");
  }
  plan.expected = expected_of(request, failure, *plan.node);
  return plan;
}

Result<ReproBundleInfo> write_bundle(const rec::RecordingReader& reader, const std::string& path,
                                     const GraphRevision& graph, const ReproRequest& request,
                                     const std::string& directory, Plan& plan,
                                     const Redactor& redact) {
  ReproBundleInfo info;
  info.directory = directory;
  info.node = plan.node->id;
  info.type_id = plan.node->type_id;
  info.packet = plan.selection.problem.packet.packet->header();
  info.port = plan.selection.problem_port;
  info.entry_sequence = plan.selection.problem.sequence;
  info.expected = plan.expected;
  ScriptInput script;
  script.graph = &graph;
  script.node = plan.node;
  script.request = &request;
  script.recording = path;
  script.recording_id = reader.info().metadata_value("fe.recording.id");
  script.channels = plan.channels;
  script.problem_port = plan.selection.problem_port;
  script.expected = plan.expected;
  const rec::RecordingEntry problem = plan.selection.problem;
  script.problem = &problem;
  std::vector<rec::RecordingEntry> entries =
      ordered_entries(plan.selection, script.subset_sequence);
  for (const rec::RecordingEntry& entry : entries) {
    ++info.inputs[plan.channels.at(entry.packet.channel)];
  }
  FE_ASSIGN_OR_RETURN(const JsonValue subgraph, subgraph_json(graph, *plan.node));
  FE_RETURN_IF_ERROR(rec::write_recording_subset(
      reader, entries, where(directory, kRecordingDir),
      {{"fe.repro.source", script.recording_id}, {"fe.repro.node", plan.node->id}}));
  FE_RETURN_IF_ERROR(write_text(where(directory, kGraphFile),
                                text::write_json(detail::redact_json(subgraph, redact))));
  FE_RETURN_IF_ERROR(write_text(where(directory, kScriptFile), text::write_json(detail::redact_json(
                                                                   script_json(script), redact))));
  return info;
}

// ---- Running a bundle ----

struct Script {
  std::string node;
  std::string type;
  std::map<std::uint32_t, std::string> channels;
  ParamSet deployment;
  ParamSet run_config;
  Status expected;
};

Result<ParamSet> params_from_json(const JsonValue* value, std::string_view member) {
  ParamSet params;
  if (value == nullptr) {
    return params;
  }
  if (!value->is_object()) {
    return invalid_argument_error("repro.json: \"" + std::string(member) + "\" must be an object");
  }
  for (const auto& [id, item] : value->members()) {
    FE_ASSIGN_OR_RETURN(ParamValue parsed, text::param_value_from_json(item));
    params.set(id, std::move(parsed));
  }
  return params;
}

// The bundle's expected status into `expected`.
Status expected_from_json(const JsonValue* value, Status& expected) {
  const JsonValue* code = value != nullptr ? value->find("code") : nullptr;
  const JsonValue* message = value != nullptr ? value->find("message") : nullptr;
  if (code == nullptr || !code->is_string()) {
    return invalid_argument_error(R"(repro.json: "expected" needs a "code")");
  }
  for (std::uint32_t i = 0; i <= static_cast<std::uint32_t>(StatusCode::RequiresNewGraphRevision);
       ++i) {
    const auto candidate = static_cast<StatusCode>(i);
    if (status_code_name(candidate) == code->as_string()) {
      expected = Status(candidate, message != nullptr ? message->as_string() : std::string());
      return {};
    }
  }
  return invalid_argument_error("repro.json: unknown status code '" + code->as_string() + "'");
}

Result<std::map<std::uint32_t, std::string>> channels_from_json(const JsonValue* inputs) {
  if (inputs == nullptr || !inputs->is_object()) {
    return invalid_argument_error("repro.json: \"inputs\" must be an object");
  }
  std::map<std::uint32_t, std::string> channels;
  for (const auto& [port, ids] : inputs->members()) {
    for (const JsonValue& id : ids.items()) {
      if (!id.is_integer() || id.as_uint() > std::numeric_limits<std::uint32_t>::max()) {
        return invalid_argument_error("repro.json: inputs." + port + " lists channel IDs");
      }
      channels.emplace(static_cast<std::uint32_t>(id.as_uint()), port);
    }
  }
  return channels;
}

Result<Script> read_script(const std::string& directory) {
  FE_ASSIGN_OR_RETURN(const JsonValue json, read_json(where(directory, kScriptFile)));
  const JsonValue* kind = json.find("kind");
  const JsonValue* version = json.find("schemaVersion");
  if (kind == nullptr || kind->as_string() != kReproKind || version == nullptr ||
      version->as_int() != kReproSchemaVersion) {
    return invalid_argument_error("repro.json: not a \"" + std::string(kReproKind) +
                                  "\" script of schemaVersion " +
                                  std::to_string(kReproSchemaVersion));
  }
  Script script;
  const JsonValue* node = json.find("node");
  const JsonValue* type = json.find("type");
  if (node == nullptr || type == nullptr || !node->is_string() || !type->is_string()) {
    return invalid_argument_error(R"(repro.json: "node" and "type" must be strings)");
  }
  script.node = node->as_string();
  script.type = type->as_string();
  FE_ASSIGN_OR_RETURN(script.channels, channels_from_json(json.find("inputs")));
  FE_ASSIGN_OR_RETURN(script.deployment, params_from_json(json.find("deployment"), "deployment"));
  FE_ASSIGN_OR_RETURN(script.run_config, params_from_json(json.find("runConfig"), "runConfig"));
  FE_RETURN_IF_ERROR(expected_from_json(json.find("expected"), script.expected));
  return script;
}

Status read_inputs(const std::string& directory, const Script& script, NodeTestCase& test,
                   ReproRunResult& result) {
  FE_ASSIGN_OR_RETURN(const std::unique_ptr<rec::RecordingReader> reader,
                      rec::RecordingReader::open(where(directory, kRecordingDir)));
  rec::ReadQuery query;
  query.timeline = false;
  query.markers = false;
  rec::RecordingCursor cursor = reader->cursor(query);
  rec::RecordingEntry entry;
  while (true) {
    FE_ASSIGN_OR_RETURN(const bool more, cursor.next(entry));
    if (!more) {
      return {};
    }
    const auto port = script.channels.find(entry.packet.channel);
    if (entry.kind != rec::EntryKind::Packet || port == script.channels.end() ||
        entry.packet.control) {
      continue;
    }
    test.inputs[port->second].push_back(*entry.packet.packet);
    ++result.inputs[port->second];
  }
}

#endif  // FE_CONTROL_RECORDING

}  // namespace

Result<ReproBundleInfo> create_repro_bundle(const std::string& recording,
                                            const GraphRevision& graph, const ReproRequest& request,
                                            const std::string& directory, const Redactor& redact) {
#ifdef FE_CONTROL_RECORDING
  FE_RETURN_IF_ERROR(check_request(request, directory));
  FE_ASSIGN_OR_RETURN(const std::unique_ptr<rec::RecordingReader> reader,
                      rec::RecordingReader::open(recording));
  FE_ASSIGN_OR_RETURN(Plan plan, plan_bundle(*reader, graph, request));
  FE_RETURN_IF_ERROR(claim_directory(directory));
  Result<ReproBundleInfo> info =
      write_bundle(*reader, recording, graph, request, directory, plan, redact);
  if (!info.ok()) {
    std::error_code error;
    fs::remove_all(directory, error);  // ours (claimed above): no half-written bundle
  }
  return info;
#else
  (void)recording, (void)graph, (void)request, (void)directory, (void)redact;
  return Status(StatusCode::Unimplemented,
                "repro bundles need recording support (FE_WITH_RECORDING=OFF)");
#endif
}

Result<ReproRunResult> run_repro_bundle(const std::string& directory, const NodeRegistry& registry,
                                        EngineOptions engine) {
#ifdef FE_CONTROL_RECORDING
  FE_ASSIGN_OR_RETURN(const Script script, read_script(directory));
  FE_ASSIGN_OR_RETURN(const JsonValue graph_json, read_json(where(directory, kGraphFile)));
  text::LoadOptions load;
  load.registry = &registry;
  FE_ASSIGN_OR_RETURN(const GraphRevision graph, text::load_graph(graph_json, load));
  const GraphNode* node = graph.find_node(script.node);
  if (node == nullptr || node->type_id != script.type) {
    return invalid_argument_error("repro bundle: graph.json has no node '" + script.node +
                                  "' of type " + script.type);
  }
  FE_ASSIGN_OR_RETURN(const NodeTestHarness harness,
                      NodeTestHarness::of(registry, script.type, std::move(engine)));
  ReproRunResult result;
  result.node = script.node;
  result.type_id = script.type;
  result.expected = script.expected;
  NodeTestCase test;
  test.options = node->options;
  test.deployment = script.deployment;
  test.run_config = script.run_config;
  FE_RETURN_IF_ERROR(read_inputs(directory, script, test, result));
  Result<NodeTestResult> run = harness.run(test);
  result.status = run.status();
  if (run.ok()) {
    for (const auto& [port, packets] : run->outputs) {
      result.outputs[port] = packets.size();
    }
  }
  const std::string actual = failure_detail(result.status.message(), kNodeTestNodeId, script.type);
  result.reproduced = result.status.code() == result.expected.code() &&
                      actual.find(result.expected.message()) != std::string::npos;
  return result;
#else
  (void)directory, (void)registry, (void)engine;
  return Status(StatusCode::Unimplemented,
                "repro bundles need recording support (FE_WITH_RECORDING=OFF)");
#endif
}

#ifdef FE_CONTROL_RECORDING
namespace detail {

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): the recording, then the graph.
Result<std::uint64_t> ControlCore::recorded_revision(const std::string& recording,
                                                     const std::string& graph) const {
  FE_ASSIGN_OR_RETURN(const std::unique_ptr<rec::RecordingReader> reader,
                      rec::RecordingReader::open(recording));
  const rec::RecordingInfo& info = reader->info();
  const std::string advice = ": name its \"revision\"";
  // A recording names the engine's GraphRevision numbers. Its Source records (format 1.5) map
  // them to revisions of the repository it was made against; only this process's
  // deployments map those of an older recording.
  const std::string repository = info.metadata_value(kRepositoryMetadataKey);
  const bool same_repository = !repository.empty() && repository == repository_.id();
  const bool same_session = info.metadata_value(kSessionMetadataKey) == session_;
  if (!same_repository && !same_session) {
    return failed_precondition_error(
        "repro bundle: the recording was not made against this repository (elsewhere, or "
        "before a restart in format 1.4 or older), so the repository revision of graph '" +
        graph + "' it ran is unknown" + advice);
  }
  std::set<std::uint64_t> revisions;
  {
    const std::scoped_lock lock(mutex_);
    for (const rec::RecordedGraph& recorded : info.graphs) {
      if (recorded.name != graph) {
        continue;
      }
      std::optional<std::uint64_t> revision;
      for (const rec::RecordedGraphSource& source : info.sources) {
        if (same_repository && source.graph == graph &&
            source.graph_revision == recorded.revision) {
          revision = source.source_revision;
        }
      }
      const auto it = repository_revisions_.find(recorded.revision);
      if (!revision.has_value() && same_session && it != repository_revisions_.end() &&
          it->second.first == graph) {
        revision = it->second.second;
      }
      if (!revision.has_value()) {
        std::string message = "repro bundle: the recording holds a graph '" + graph;
        message += "' no deployment ran (a Run Plan's)";
        message += advice;
        return failed_precondition_error(message);
      }
      revisions.insert(*revision);
    }
  }
  if (revisions.empty()) {
    return not_found_error("repro bundle: the recording holds no graph '" + graph + "'");
  }
  if (revisions.size() > 1) {
    std::string listed;
    for (const std::uint64_t revision : revisions) {
      listed += (listed.empty() ? "" : ", ") + std::to_string(revision);
    }
    return invalid_argument_error("repro bundle: the recording holds revisions " + listed +
                                  " of graph '" + graph + "'" + advice);
  }
  return *revisions.begin();
}

}  // namespace detail
#endif  // FE_CONTROL_RECORDING

}  // namespace fe::control
