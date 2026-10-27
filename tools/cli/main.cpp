// flowengine: command-line front end of the fe_text module (validate, report, diff), of
// the Control API (run, control) and, when built with fe_recording, of recordings (run
// --record, recording info, replay), with the reference nodes statically linked in.
//
// Exit codes: 0 success (validate/report: no errors; diff: identical; run: the Run
// succeeded), 1 failure (errors found; documents differ; run: the plan does not load, the
// engine refuses the deployment, or the Run did not succeed; replay: the replay failed or,
// with --compare, an output of a candidate differs), 2 usage or input errors (bad
// arguments, unreadable files, --profile / --run-config documents that do not load, a
// document of the wrong kind for the command).
#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <functional>
#include <iostream>
#include <locale>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/codec.h"
#include "flowengine/control/commands.h"
#include "flowengine/control/control.h"
#include "flowengine/control/repro.h"
#include "flowengine/flowengine.h"
#include "flowengine/reference_nodes.h"
#include "flowengine/text/diff.h"
#include "flowengine/text/documents.h"
#include "flowengine/text/json.h"
#include "flowengine/text/validation.h"

#ifdef FE_CLI_WITH_PLUGINS
#include "flowengine/plugin_loader.h"
#ifdef FE_CLI_WITH_PROCESS_PLUGINS
#include "flowengine/process_plugin.h"
#endif
#endif
#ifdef FE_CLI_WITH_REMOTE
#include "flowengine/remote_node.h"
#endif
#ifdef FE_CLI_RECORDING
#include "flowengine/recording/compare.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/recording/replay.h"
#endif

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

namespace {

namespace text = fe::text;
namespace fs = std::filesystem;

constexpr int kOk = 0;
constexpr int kFailed = 1;
constexpr int kUsage = 2;
constexpr std::size_t kMaxPacketsShown = 10;
constexpr double kNsPerMs = 1e6;

constexpr std::string_view kUsageText = R"(usage: flowengine <command> [arguments] [options]

commands:
  validate <document.json>        static validation of a graph, run plan, deployment or
                                  run config document (FR-GRAPH-004)
  report <document.json>          compile report of a graph or run plan (FR-GRAPH-012)
  diff <before.json> <after.json> semantic diff of two documents of one kind (FR-GRAPH-006);
                                  graphs with subgraph instances compare as their expansion
  expand <graph.json>             the flat graph a graph's subgraph instances and device
                                  templates expand to (FR-GRAPH-008), with --format json also
                                  each instance's nodes, operations and resources
  run <runplan.json>              runs a run plan with the reference nodes and prints its
                                  audit events and outputs
  types                           lists the node types this binary provides
  capabilities                    prints the platform's capability query
  control <command>               calls a Control API command (docs/control-api.md) as the
                                  local administrator and prints its JSON result;
                                  'control commands' lists them
  control --script <steps.json>   runs [{"command", "args", "as": role, "expect": code}]
                                  steps in one process and prints their outcomes; an
                                  argument "$<n>.<member>" takes step n's result member;
                                  "expect" may list several codes (any one passes)
  help, version

options:
  --profile <deployment.json>     deployment profile (parameters, execution domains); its
                                  remote peers are connected first and serve node types
                                  (FE_WITH_REMOTE)
  --run-config <runconfig.json>   run config (parameters, input packets)
  --secrets <name,name,...>       secrets the target resolves (validate, report)
  --queue-budget <bytes>          bound on the edge queue bytes of one graph (validate)
  --format text|json              output format (default text)
  --plugin <library>              loads a dynamic plugin's node types first (repeatable;
                                  validate, report, diff, run, types)
  --process-plugin <library>      as --plugin, but runs the plugin in a plugin host process
                                  (repeatable; FE_WITH_PROCESS_PLUGINS)
  --plugin-host <executable>      the plugin host for --process-plugin (default:
                                  flowengine-plugin-host next to this executable)
  --subgraph <subgraph.json>      a versioned subgraph document (with "name" and "version")
                                  that graph instances may use when the graph does not define
                                  it inline (repeatable; validate, report, diff, expand, run)
  --args <json> | @<file>         arguments of a control command (a JSON object)
  --repo <dir>                    control: document repository kept across invocations,
                                  with the audit log <dir>/audit.jsonl

exit codes: 0 success, 1 errors / differences / Run not succeeded, 2 usage or input error.
run resolves SecretRef <name> from the environment variable FLOWENGINE_SECRET_<NAME>.
)";

#ifdef FE_CLI_RECORDING
constexpr std::string_view kRecordingUsageText = R"(
recording (fe_recording):
  run <runplan.json> --record <dir> --record-capacity <bytes>|unbounded
                                      also records the Run into <dir>: the packets of every
                                      output port, the event/log timeline and the artifact
                                      manifests (docs/recording-format.md); the capacity is
                                      required (FR-REC-005)
  --record-level header|metadata|payload   packet level of --record (default metadata)
  --record-compression none|fe.lz     chunk compression of --record (default none)
  recording info <path>               prints a recording's metadata, codecs, channels and
                                      index
  replay <recording> <graph-or-runplan.json>
                                      replays a recording into a graph (a run plan's Main
                                      phase graph), from the recorded sources by default,
                                      and prints the digest of every graph output
  --speed <factor> | --fast           pacing against the recorded times (default 1)
  --from <ns> --to <ns>               interval of record times to replay
  --loop <passes>                     passes over the interval (0 = until interrupted)
  --time-mode original|remap|virtual|deterministic
                                      event times (default original; deterministic with
                                      --compare): see docs/replay.md
  --inject <channel>[=<node>.<port>]  replays a channel (ID or recorded producer
                                      <node>.<port>) into an input port (repeatable)
  --allow-side-effects                runs nodes that declare side effects (stubbed
                                      otherwise)
  --compare <graph-or-runplan.json>   also replays into this candidate (repeatable) and
                                      compares its outputs with the base's (exit 1 when
                                      one differs), with latency, copies and memory peaks
  --comparator <output>=<spec>        how an output is compared (repeatable; default exact):
                                      exact | float[:abs=<x>,rel=<x>,element=f32|f64]
                                      | pointcloud[:chamfer=<x>,hausdorff=<x>,declared]
  --pairing order|frame               packet pairing for comparators (default order)
  repro create <recording> <graph-or-runplan.json> --out <dir> --packet <id> | --frame <n>
                                      writes a minimal repro bundle (docs/recording-format.md):
                                      the first recorded packet with that packet ID and/or
                                      sequence into its node, the node's configuration (with
                                      the --profile and --run-config layers), the upstream
                                      packets it needed and a Node Test Harness script
  --node <id>                         the node that failed (default: the node the recording's
                                      first error names, else the packet's only consumer)
  --history <n> | --lookahead <n>     packets kept per port before the problem packet
                                      (default 1024) / after it on the other ports (16)
  --allow-partial-packets             bundles channels recorded below payload level
  repro run <bundle>                  runs a bundle in the Node Test Harness; exit 0 when the
                                      recorded outcome is reproduced, 1 otherwise
)";
#endif

struct Args {
  std::string command;
  std::vector<std::string> positional;
  std::map<std::string, std::string, std::less<>> options;
  // --plugin and --process-plugin libraries, in order.
  std::vector<std::string> plugins;
  std::vector<std::string> process_plugins;
  // --inject specifications, --compare candidates and --comparator rules, in order.
  std::vector<std::string> injections;
  std::vector<std::string> compares;
  std::vector<std::string> comparators;
  // --subgraph documents, in order.
  std::vector<std::string> subgraphs;
  // Options without a value (--fast, --allow-side-effects).
  std::set<std::string, std::less<>> flags;

  bool json() const {
    const auto it = options.find("--format");
    return it != options.end() && it->second == "json";
  }
  std::string option(std::string_view name) const {
    const auto it = options.find(name);
    return it != options.end() ? it->second : std::string();
  }
};

int usage_error(const std::string& message) {
  std::cerr << "flowengine: " << text::printable(message) << "\nRun 'flowengine help' for usage.\n";
  return kUsage;
}

int input_error(const std::string& message) {
  std::cerr << "flowengine: " << text::printable(message) << "\n";
  return kUsage;
}

std::optional<Args> parse_args(int argc, char** argv, std::string& error) {
  Args args;
  const std::vector<std::string> words(argv + 1, argv + argc);
  if (words.empty()) {
    error = "missing command";
    return std::nullopt;
  }
  args.command = words[0];
  for (std::size_t i = 1; i < words.size(); ++i) {
    const std::string& word = words[i];
    if (word.rfind("--", 0) != 0) {
      args.positional.push_back(word);
      continue;
    }
    static const std::vector<std::string> kValued = {"--profile",
                                                     "--run-config",
                                                     "--format",
                                                     "--secrets",
                                                     "--queue-budget",
                                                     "--plugin",
                                                     "--record",
                                                     "--record-level",
                                                     "--record-capacity",
                                                     "--record-compression",
                                                     "--speed",
                                                     "--from",
                                                     "--to",
                                                     "--inject",
                                                     "--compare",
                                                     "--time-mode",
                                                     "--loop",
                                                     "--process-plugin",
                                                     "--plugin-host",
                                                     "--args",
                                                     "--script",
                                                     "--repo",
                                                     "--comparator",
                                                     "--pairing",
                                                     "--out",
                                                     "--packet",
                                                     "--frame",
                                                     "--node",
                                                     "--history",
                                                     "--lookahead",
                                                     "--subgraph"};
    static const std::vector<std::string> kFlags = {"--fast", "--allow-side-effects",
                                                    "--allow-partial-packets"};
    if (std::find(kFlags.begin(), kFlags.end(), word) != kFlags.end()) {
      args.flags.insert(word);
      continue;
    }
    if (std::find(kValued.begin(), kValued.end(), word) == kValued.end()) {
      error = "unknown option '" + word + "'";
      return std::nullopt;
    }
    if (i + 1 >= words.size()) {
      error = "option '" + word + "' needs a value";
      return std::nullopt;
    }
    if (word == "--plugin") {
      args.plugins.push_back(words[++i]);
      continue;
    }
    if (word == "--process-plugin") {
      args.process_plugins.push_back(words[++i]);
      continue;
    }
    if (word == "--inject") {
      args.injections.push_back(words[++i]);
      continue;
    }
    if (word == "--compare") {
      args.compares.push_back(words[++i]);
      continue;
    }
    if (word == "--comparator") {
      args.comparators.push_back(words[++i]);
      continue;
    }
    if (word == "--subgraph") {
      args.subgraphs.push_back(words[++i]);
      continue;
    }
    args.options[word] = words[++i];
  }
  const std::string format = args.option("--format");
  if (!format.empty() && format != "text" && format != "json") {
    error = "--format must be 'text' or 'json'";
    return std::nullopt;
  }
  return args;
}

fe::Result<std::string> read_file(const fs::path& path) {
  std::ifstream in(path, std::ios::binary);
  if (!in) {
    return fe::not_found_error("cannot read '" + path.string() + "'");
  }
  std::ostringstream content;
  content << in.rdbuf();
  return content.str();
}

// Reads {"file": ...} references relative to the directory of `document`.
text::FileReader reader_for(const fs::path& document) {
  fs::path base = document.parent_path();
  return [base = std::move(base)](std::string_view reference) -> fe::Result<std::string> {
    const fs::path path(reference);
    return read_file(path.is_absolute() ? path : base / path);
  };
}

void print_json(const text::JsonValue& value) {
  std::cout << text::write_json(value);
}

// The --subgraph documents by name and version; empty without any. False with `error` when
// one cannot be read or has no name or version.
bool subgraph_resolver(const Args& args, text::SubgraphResolver& out, std::string& error) {
  using Key = std::pair<std::string, std::uint64_t>;
  std::map<Key, std::string> documents;
  for (const std::string& path : args.subgraphs) {
    fe::Result<std::string> content = read_file(path);
    fe::Result<text::JsonValue> json =
        content.ok() ? text::parse_json(*content) : fe::Result<text::JsonValue>(content.status());
    const text::JsonValue* name = json.ok() ? json->find("name") : nullptr;
    const text::JsonValue* version = json.ok() ? json->find("version") : nullptr;
    if (!json.ok() || name == nullptr || !name->is_string() || version == nullptr ||
        !version->is_integer() || version->as_int() < 1) {
      error = path + ": " +
              (json.ok() ? R"(a --subgraph document needs "name" and "version" (>= 1))"
                         : json.status().message());
      return false;
    }
    documents[Key{name->as_string(), version->as_uint()}] = std::move(content).value();
  }
  if (!documents.empty()) {
    out = [documents = std::move(documents)](std::string_view name,
                                             std::uint64_t version) -> fe::Result<std::string> {
      const auto found = documents.find(Key{std::string(name), version});
      if (found == documents.end()) {
        return fe::not_found_error("no --subgraph document for " + std::string(name) + "@" +
                                   std::to_string(version));
      }
      return found->second;
    };
  }
  return true;
}

// --profile / --run-config / --secrets / --queue-budget.
struct Inputs {
  std::optional<text::DeploymentDocument> deployment;
  std::optional<text::RunConfigDocument> run_config;
  std::string profile_path;
  std::string run_config_path;
  std::optional<std::vector<std::string>> secrets;
  std::size_t queue_budget = 0;
  text::SubgraphResolver subgraphs;

  text::ValidationOptions validation(const fe::NodeRegistry& registry,
                                     const fs::path& document) const {
    text::ValidationOptions options;
    options.registry = &registry;
    options.read_file = reader_for(document);
    options.resolve_subgraph = subgraphs;
    options.deployment = deployment.has_value() ? &*deployment : nullptr;
    options.run_config = run_config.has_value() ? &*run_config : nullptr;
    options.known_secrets = secrets;
    options.queue_memory_budget = queue_budget;
    return options;
  }
};

std::optional<Inputs> load_inputs(const Args& args, std::string& error) {
  Inputs inputs;
  if (!subgraph_resolver(args, inputs.subgraphs, error)) {
    return std::nullopt;
  }
  inputs.profile_path = args.option("--profile");
  if (!inputs.profile_path.empty()) {
    fe::Result<std::string> content = read_file(inputs.profile_path);
    fe::Result<text::DeploymentDocument> deployment =
        content.ok() ? text::load_deployment(*content)
                     : fe::Result<text::DeploymentDocument>(content.status());
    if (!deployment.ok()) {
      error = inputs.profile_path + ": " + deployment.status().message();
      return std::nullopt;
    }
    inputs.deployment = std::move(deployment).value();
  }
  inputs.run_config_path = args.option("--run-config");
  if (!inputs.run_config_path.empty()) {
    fe::Result<std::string> content = read_file(inputs.run_config_path);
    fe::Result<text::RunConfigDocument> run_config =
        content.ok() ? text::load_run_config(*content)
                     : fe::Result<text::RunConfigDocument>(content.status());
    if (!run_config.ok()) {
      error = inputs.run_config_path + ": " + run_config.status().message();
      return std::nullopt;
    }
    inputs.run_config = std::move(run_config).value();
  }
  if (args.options.count("--secrets") != 0) {
    std::vector<std::string> names;
    std::stringstream list(args.option("--secrets"));
    for (std::string name; std::getline(list, name, ',');) {
      if (!name.empty()) {
        names.push_back(name);
      }
    }
    inputs.secrets = std::move(names);
  }
  const std::string budget = args.option("--queue-budget");
  if (!budget.empty()) {
    std::size_t value = 0;
    for (const char c : budget) {
      const auto digit = static_cast<std::size_t>(c - '0');
      if (c < '0' || c > '9' || value > (SIZE_MAX - digit) / 10) {
        error = "--queue-budget must be a number of bytes up to " + std::to_string(SIZE_MAX);
        return std::nullopt;
      }
      value = (value * 10) + digit;
    }
    inputs.queue_budget = value;
  }
  return inputs;
}

// The document names of diagnostics that concern --profile / --run-config.
std::string with_document_names(std::string lines, const Inputs& inputs) {
  const auto replace = [&lines](const std::string& from, const std::string& to) {
    for (std::size_t at = lines.find(from); at != std::string::npos;
         at = lines.find(from, at + to.size())) {
      lines.replace(at, from.size(), to);
    }
  };
  if (!inputs.profile_path.empty()) {
    replace(" deployment:$", " " + inputs.profile_path + ":$");
  }
  if (!inputs.run_config_path.empty()) {
    replace(" run-config:$", " " + inputs.run_config_path + ":$");
  }
  return lines;
}

void print_summary(const std::string& file, const text::ValidationReport& report) {
  const std::size_t errors = report.count(text::Severity::Error);
  const std::size_t warnings = report.count(text::Severity::Warning);
  const std::string kind =
      report.kind.has_value() ? std::string(text::document_kind_name(*report.kind)) : "document";
  if (errors == 0) {
    std::cout << file << ": valid " << kind;
  } else {
    std::cout << file << ": " << errors << (errors == 1 ? " error" : " errors");
  }
  if (warnings > 0) {
    std::cout << ", " << warnings << (warnings == 1 ? " warning" : " warnings");
  }
  std::cout << "\n";
}

struct Document {
  fs::path path;
  std::string content;
};

std::optional<Document> read_document(const Args& args, std::size_t count, std::string& error) {
  if (args.positional.size() != count) {
    error = "'" + args.command + "' takes " + std::to_string(count) +
            (count == 1 ? " document" : " documents");
    return std::nullopt;
  }
  Document document{args.positional[0], {}};
  fe::Result<std::string> content = read_file(document.path);
  if (!content.ok()) {
    error = content.status().message();
    return std::nullopt;
  }
  document.content = std::move(content).value();
  return document;
}

int cmd_validate(const Args& args, const fe::NodeRegistry& registry) {
  std::string error;
  const std::optional<Document> document = read_document(args, 1, error);
  if (!document.has_value()) {
    return args.positional.size() != 1 ? usage_error(error) : input_error(error);
  }
  const std::optional<Inputs> inputs = load_inputs(args, error);
  if (!inputs.has_value()) {
    return input_error(error);
  }
  const text::ValidationReport report =
      text::validate_document(document->content, inputs->validation(registry, document->path));
  if (args.json()) {
    print_json(text::diagnostics_to_json(report));
  } else {
    std::cout << with_document_names(text::format_diagnostics(report), *inputs);
    print_summary(document->path.string(), report);
  }
  return report.ok() ? kOk : kFailed;
}

int cmd_report(const Args& args, const fe::NodeRegistry& registry) {
  std::string error;
  const std::optional<Document> document = read_document(args, 1, error);
  if (!document.has_value()) {
    return args.positional.size() != 1 ? usage_error(error) : input_error(error);
  }
  const std::optional<Inputs> inputs = load_inputs(args, error);
  if (!inputs.has_value()) {
    return input_error(error);
  }
  const text::CompileReport report =
      text::compile_report(document->content, inputs->validation(registry, document->path));
  if (report.kind.has_value() && *report.kind != text::DocumentKind::Graph &&
      *report.kind != text::DocumentKind::RunPlan) {
    return input_error("'report' takes a graph or run plan document, not a " +
                       std::string(text::document_kind_name(*report.kind)) + " document");
  }
  if (args.json()) {
    print_json(text::report_to_json(report));
  } else {
    std::cout << with_document_names(text::format_diagnostics(report.validation), *inputs);
    if (report.validation.ok()) {
      std::cout << text::format_report(report);
    } else {
      print_summary(document->path.string(), report.validation);
    }
  }
  return report.validation.ok() ? kOk : kFailed;
}

text::JsonValue expansion_json(const text::GraphExpansion& expansion) {
  text::JsonValue instances = text::JsonValue::array();
  for (const text::InstanceExpansion& instance : expansion.instances) {
    text::JsonValue item = text::JsonValue::object();
    item.set("id", text::JsonValue::string(instance.id));
    item.set("subgraph", text::JsonValue::string(instance.subgraph));
    item.set("version", text::JsonValue::unsigned_integer(instance.version));
    item.set("path", text::JsonValue::string(instance.path));
    text::JsonValue nodes = text::JsonValue::array();
    for (const std::string& node : instance.nodes) {
      nodes.push_back(text::JsonValue::string(node));
    }
    item.set("nodes", std::move(nodes));
    text::JsonValue operations = text::JsonValue::object();
    for (const auto& [name, target] : instance.operations) {
      operations.set(name, text::JsonValue::string(target));
    }
    item.set("operations", std::move(operations));
    text::JsonValue domains = text::JsonValue::object();
    for (const auto& [name, workers] : instance.domains) {
      domains.set(name, text::JsonValue::unsigned_integer(workers));
    }
    item.set("minWorkers", std::move(domains));
    instances.push_back(std::move(item));
  }
  text::JsonValue out = text::JsonValue::object();
  out.set("document", expansion.document);
  out.set("instances", std::move(instances));
  return out;
}

int cmd_expand(const Args& args, const fe::NodeRegistry& registry) {
  std::string error;
  const std::optional<Document> document = read_document(args, 1, error);
  if (!document.has_value()) {
    return args.positional.size() != 1 ? usage_error(error) : input_error(error);
  }
  text::LoadOptions load;
  load.registry = &registry;
  if (!subgraph_resolver(args, load.resolve_subgraph, error)) {
    return input_error(error);
  }
  const fe::Result<text::GraphExpansion> expansion = text::expand_graph(document->content, load);
  if (!expansion.ok()) {
    std::cerr << text::printable(document->path.string()) << ": "
              << text::printable(expansion.status().to_string()) << "\n";
    return kFailed;
  }
  print_json(args.json() ? expansion_json(*expansion) : expansion->document);
  return kOk;
}

int cmd_diff(const Args& args, const fe::NodeRegistry& registry) {
  if (args.positional.size() != 2) {
    return usage_error("'diff' takes two documents");
  }
  const fs::path before_path = args.positional[0];
  const fs::path after_path = args.positional[1];
  fe::Result<std::string> before = read_file(before_path);
  fe::Result<std::string> after = read_file(after_path);
  if (!before.ok() || !after.ok()) {
    return input_error(before.ok() ? after.status().message() : before.status().message());
  }
  text::DiffOptions options;
  options.registry = &registry;
  options.read_file = reader_for(before_path);
  options.read_file_after = reader_for(after_path);
  std::string error;
  if (!subgraph_resolver(args, options.resolve_subgraph, error)) {
    return input_error(error);
  }
  fe::Result<std::vector<text::DiffEntry>> entries = text::diff_documents(*before, *after, options);
  if (!entries.ok()) {
    return input_error(entries.status().message());
  }
  if (args.json()) {
    print_json(text::diff_to_json(*entries));
  } else if (entries->empty()) {
    std::cout << "no differences\n";
  } else {
    std::cout << text::format_diff(*entries) << entries->size()
              << (entries->size() == 1 ? " difference\n" : " differences\n");
  }
  return entries->empty() ? kOk : kFailed;
}

// ---- run ----

std::string env_name(std::string_view secret) {
  std::string name = "FLOWENGINE_SECRET_";
  for (const char c : secret) {
    const auto byte = static_cast<unsigned char>(c);
    name += std::isalnum(byte) != 0 ? static_cast<char>(std::toupper(byte)) : '_';
  }
  return name;
}

text::JsonValue metadata_json(const fe::Metadata& metadata) {
  text::JsonValue out = text::JsonValue::object();
  for (const auto& [key, value] : metadata.entries()) {
    if (const auto* b = std::get_if<bool>(&value)) {
      out.set(key, text::JsonValue::boolean(*b));
    } else if (const auto* i = std::get_if<std::int64_t>(&value)) {
      out.set(key, text::JsonValue::integer(*i));
    } else if (const auto* d = std::get_if<double>(&value)) {
      out.set(key, text::JsonValue::number(*d));
    } else {
      out.set(key, text::JsonValue::string(std::get<std::string>(value)));
    }
  }
  return out;
}

text::JsonValue packet_json(const fe::Packet& packet) {
  std::size_t bytes = 0;
  for (std::size_t i = 0; i < packet.payload_count(); ++i) {
    bytes += packet.payload(i).length();
  }
  text::JsonValue out = text::JsonValue::object();
  out.set("sequence", text::JsonValue::unsigned_integer(packet.header().sequence));
  out.set("eventTimeNs", text::JsonValue::integer(packet.header().event_time_ns));
  out.set("metadata", metadata_json(packet.metadata()));
  out.set("payloadBytes", text::JsonValue::unsigned_integer(bytes));
  return out;
}

text::JsonValue strings_json(const std::vector<std::string>& items) {
  text::JsonValue out = text::JsonValue::array();
  for (const std::string& item : items) {
    out.push_back(text::JsonValue::string(item));
  }
  return out;
}

text::JsonValue event_json(const fe::RunEvent& event) {
  text::JsonValue out = text::JsonValue::object();
  out.set("kind", text::JsonValue::string(std::string(fe::run_event_kind_name(event.kind))));
  if (event.phase.has_value()) {
    out.set("phase", text::JsonValue::string(std::string(fe::phase_kind_name(*event.phase))));
  }
  out.set("state", text::JsonValue::string(std::string(fe::phase_state_name(event.state))));
  out.set("attempt", text::JsonValue::unsigned_integer(event.attempt));
  out.set("timeNs", text::JsonValue::integer(event.time_ns));
  out.set("trigger", text::JsonValue::string(event.trigger));
  out.set("inputs", strings_json(event.inputs));
  out.set("artifacts", strings_json(event.artifacts));
  if (!event.error.ok()) {
    out.set("error", text::JsonValue::string(event.error.to_string()));
  }
  if (!event.detail.empty()) {
    out.set("detail", text::JsonValue::string(event.detail));
  }
  return out;
}

std::string join(const std::vector<std::string>& items) {
  std::string out;
  for (const std::string& item : items) {
    out += (out.empty() ? "" : ", ") + item;
  }
  return out;
}

void print_event(const fe::RunEvent& event, std::int64_t start_ns) {
  std::ostringstream line;
  line.imbue(std::locale::classic());
  line.setf(std::ios::fixed);
  line.precision(3);
  line << "  +" << static_cast<double>(event.time_ns - start_ns) / kNsPerMs << " ms "
       << fe::run_event_kind_name(event.kind);
  if (event.phase.has_value()) {
    line << " " << fe::phase_kind_name(*event.phase) << " " << fe::phase_state_name(event.state)
         << " attempt=" << event.attempt;
  }
  if (!event.trigger.empty()) {
    line << " trigger=" << event.trigger;
  }
  if (!event.inputs.empty()) {
    line << " inputs=[" << join(event.inputs) << "]";
  }
  if (!event.artifacts.empty()) {
    line << " artifacts=[" << join(event.artifacts) << "]";
  }
  if (!event.error.ok()) {
    line << " error=" << event.error.to_string();
  }
  if (!event.detail.empty()) {
    line << " (" << event.detail << ")";
  }
  std::cout << text::printable(line.str()) << "\n";
}

void print_run_text(const fe::RunPlan& plan, const fe::PlanRunResult& result) {
  std::cout << "run plan '" << text::printable(plan.name()) << "', run " << result.run_id << "\n";
  const std::int64_t start = result.events.empty() ? 0 : result.events.front().time_ns;
  for (const fe::RunEvent& event : result.events) {
    print_event(event, start);
  }
  std::cout << "outcome: " << fe::run_outcome_name(result.outcome) << "\n";
  if (!result.status.ok()) {
    std::cout << "status: " << text::printable(result.status.to_string()) << "\n";
  }
  if (!result.cleanup_status.ok()) {
    std::cout << "cleanup status: " << text::printable(result.cleanup_status.to_string()) << "\n";
  }
  for (const fe::PhaseResult& phase : result.phases) {
    std::cout << "phase " << fe::phase_kind_name(phase.phase) << ": "
              << fe::phase_state_name(phase.state) << " (" << phase.attempts
              << (phase.attempts == 1 ? " attempt, " : " attempts, ") << phase.stats.activations
              << " activations)\n";
    for (const auto& [name, packets] : phase.outputs) {
      std::cout << "  output " << text::printable(name) << ": " << packets.size() << " packets\n";
      for (std::size_t i = 0; i < packets.size() && i < kMaxPacketsShown; ++i) {
        std::cout << "    " << text::write_json(packet_json(*packets[i]), {0}) << "\n";
      }
      if (packets.size() > kMaxPacketsShown) {
        std::cout << "    ...\n";
      }
    }
  }
}

text::JsonValue run_json(const fe::RunPlan& plan, const fe::PlanRunResult& result) {
  text::JsonValue out = text::JsonValue::object();
  out.set("plan", text::JsonValue::string(plan.name()));
  out.set("runId", text::JsonValue::unsigned_integer(result.run_id));
  out.set("outcome", text::JsonValue::string(std::string(fe::run_outcome_name(result.outcome))));
  out.set("status", text::JsonValue::string(result.status.to_string()));
  out.set("cleanupStatus", text::JsonValue::string(result.cleanup_status.to_string()));
  text::JsonValue events = text::JsonValue::array();
  for (const fe::RunEvent& event : result.events) {
    events.push_back(event_json(event));
  }
  out.set("events", std::move(events));
  text::JsonValue phases = text::JsonValue::array();
  for (const fe::PhaseResult& phase : result.phases) {
    text::JsonValue item = text::JsonValue::object();
    item.set("phase", text::JsonValue::string(std::string(fe::phase_kind_name(phase.phase))));
    item.set("state", text::JsonValue::string(std::string(fe::phase_state_name(phase.state))));
    item.set("attempts", text::JsonValue::unsigned_integer(phase.attempts));
    item.set("status", text::JsonValue::string(phase.status.to_string()));
    text::JsonValue outputs = text::JsonValue::object();
    for (const auto& [name, packets] : phase.outputs) {
      text::JsonValue list = text::JsonValue::array();
      for (const fe::PacketRef& packet : packets) {
        list.push_back(packet_json(*packet));
      }
      outputs.set(name, std::move(list));
    }
    item.set("outputs", std::move(outputs));
    phases.push_back(std::move(item));
  }
  out.set("phases", std::move(phases));
  return out;
}

#ifdef FE_CLI_RECORDING
namespace rec = fe::recording;
#endif

// The CLI calls the engine through the Control API in local trust mode (FR-SEC-001): the
// local user is an administrator.
fe::control::Principal local_user() {
  return {"cli", fe::control::Role::Admin};
}

fe::SecretResolver environment_secrets() {
  return [](std::string_view name) -> fe::Result<std::string> {
    const char* value = std::getenv(env_name(name).c_str());  // NOLINT(concurrency-mt-unsafe)
    if (value == nullptr) {
      return fe::not_found_error("secret '" + std::string(name) + "' is not set (" +
                                 env_name(name) + ")");
    }
    return std::string(value);
  };
}

// Connects the remote peers of a profile (ControlOptions::connect_remote_peers); empty
// without remote node support.
using PeerConnector = std::function<fe::Status(const std::vector<text::RemotePeerSpec>&)>;
// Runs once the engine exists (ControlOptions::engine_ready); empty when nothing needs it.
using EngineReady = std::function<fe::Status(fe::Engine& engine)>;

// A control plane on the reference nodes (and loaded plugins), with the execution domains
// of --profile and secrets from the environment. `repository` keeps documents and the
// audit log (<repository>/audit.jsonl) across invocations; empty = in memory.
fe::Result<std::unique_ptr<fe::control::ControlPlane>> create_control(
    const fe::NodeRegistry& registry, const Inputs& inputs, const std::string& repository,
    text::FileReader read_file, const PeerConnector& peers, const EngineReady& ready) {
  fe::control::ControlOptions options;
  options.registry = &registry;
  options.read_file = std::move(read_file);
  options.connect_remote_peers = peers;
  options.engine_ready = ready;
  options.engine.secret_resolver = environment_secrets();
  if (inputs.deployment.has_value()) {
    options.engine.domains = inputs.deployment->domains;
    options.engine.default_domain_workers = inputs.deployment->default_domain_workers;
  }
  if (!repository.empty()) {
    options.repository_directory = repository;
    options.audit_log = (fs::path(repository) / "audit.jsonl").string();
  }
  return fe::control::ControlPlane::create(std::move(options));
}

// Publishes --profile into the control plane's repository; returns its name ("" = none).
fe::Result<std::string> publish_profile(fe::control::ControlPlane& control, const Inputs& inputs) {
  if (!inputs.deployment.has_value()) {
    return std::string();
  }
  text::DeploymentDocument deployment = *inputs.deployment;
  std::string& name = deployment.profile.name;
  for (char& c : name) {
    if (std::isalnum(static_cast<unsigned char>(c)) == 0 && c != '_' && c != '-') {
      c = '_';
    }
  }
  if (name.empty()) {
    name = "profile";
  }
  FE_ASSIGN_OR_RETURN(const std::string json, text::save_deployment(deployment));
  FE_RETURN_IF_ERROR(control.put_draft(local_user(), text::DocumentKind::Deployment, name, json));
  FE_RETURN_IF_ERROR(control.publish(local_user(), text::DocumentKind::Deployment, name).status());
  return name;
}

// --record / --record-level of run: records the Run through the Control API when fe_recording
// is built in.
class RunRecording {
 public:
  // Checks the options; kOk, or an exit code on failure. (An int, not std::optional<int>:
  // GCC's -Wmaybe-uninitialized misfires on the inlined optional in -O2 sanitizer builds.)
  int check(const Args& args) {
    const bool record = args.options.count("--record") != 0;
    const bool level = args.options.count("--record-level") != 0;
    const bool capacity = args.options.count("--record-capacity") != 0;
    const bool compression = args.options.count("--record-compression") != 0;
#ifdef FE_CLI_RECORDING
    if (!record) {
      return level || capacity || compression
                 ? usage_error(
                       "--record-level, --record-capacity and --record-compression need "
                       "--record")
                 : kOk;
    }
    const std::string name = args.option("--record-level");
    if (!name.empty() && name != "header" && name != "metadata" && name != "payload") {
      return usage_error("--record-level must be header, metadata or payload");
    }
    // FR-REC-005: a recording's capacity is explicit.
    const std::string bytes = args.option("--record-capacity");
    text::JsonValue limits = text::JsonValue::object();
    if (bytes == "unbounded") {
      limits.set("maxTotalBytes", text::JsonValue::string("unbounded"));
    } else {
      std::uint64_t value = 0;
      const char* end = bytes.data() + bytes.size();
      const auto parsed = std::from_chars(bytes.data(), end, value);
      if (bytes.empty() || parsed.ec != std::errc() || parsed.ptr != end || value == 0) {
        return usage_error(
            "--record needs --record-capacity <bytes> (at least 1) or --record-capacity "
            "unbounded");
      }
      limits.set("maxTotalBytes", text::JsonValue::unsigned_integer(value));
    }
    const std::string codec = args.option("--record-compression");
    if (!codec.empty() && codec != "none" && codec != fe::kLzCodecName) {
      return usage_error("--record-compression must be none or " + std::string(fe::kLzCodecName));
    }
    text::JsonValue policy = text::JsonValue::object();
    policy.set("limits", std::move(limits));
    policy.set("compression", text::JsonValue::string(codec.empty() ? "none" : codec));
    request_ = fe::control::RecordingRequest{args.option("--record"),
                                             name.empty() ? "metadata" : name, std::move(policy)};
#else
    if (record || level || capacity || compression) {
      return usage_error("this flowengine was built without recording (FE_WITH_RECORDING=OFF)");
    }
#endif
    return kOk;
  }

  // Starts recording the instances and Runs created from now on.
  std::optional<int> start(fe::control::ControlPlane& control) {
    if (!request_.has_value()) {
      return std::nullopt;
    }
    const fe::Status started = control.start_recording(local_user(), *request_);
    if (!started.ok()) {
      return started.code() == fe::StatusCode::InvalidArgument
                 ? usage_error(started.message())
                 : input_error("recording: " + started.to_string());
    }
    return std::nullopt;
  }

  // Stops the recording and reports it.
  void finish(fe::control::ControlPlane& control, text::JsonValue* json) {
    if (!request_.has_value()) {
      return;
    }
    const fe::Result<fe::control::RecordingInfo> info = control.stop_recording(local_user());
    if (!info.ok()) {
      std::cerr << "recording: " << text::printable(info.status().to_string()) << "\n";
      return;
    }
    const fe::Status& stopped = info->stop_reason;
    if (json != nullptr) {
      text::JsonValue out = text::JsonValue::object();
      out.set("directory", text::JsonValue::string(info->directory));
      out.set("packetsRecorded", text::JsonValue::unsigned_integer(info->packets_recorded));
      out.set("packetsDropped", text::JsonValue::unsigned_integer(info->packets_dropped));
      out.set("timelineRecorded", text::JsonValue::unsigned_integer(info->timeline_recorded));
      out.set("bytesWritten", text::JsonValue::unsigned_integer(info->bytes_written));
      if (!stopped.ok()) {
        out.set("error", text::JsonValue::string(stopped.to_string()));
      }
      json->set("recording", std::move(out));
      return;
    }
    std::cout << "recording: " << text::printable(info->directory) << " (" << info->packets_recorded
              << " packets, " << info->timeline_recorded << " timeline entries, "
              << info->packets_dropped << " dropped, " << info->bytes_written << " bytes)"
              << (stopped.ok() ? "" : " error: " + text::printable(stopped.to_string())) << "\n";
  }

 private:
  std::optional<fe::control::RecordingRequest> request_;
};

int cmd_run(const Args& args, const fe::NodeRegistry& registry, const PeerConnector& peers,
            const EngineReady& ready) {
  std::string error;
  const std::optional<Document> document = read_document(args, 1, error);
  if (!document.has_value()) {
    return args.positional.size() != 1 ? usage_error(error) : input_error(error);
  }
  std::optional<Inputs> inputs = load_inputs(args, error);
  if (!inputs.has_value()) {
    return input_error(error);
  }
  RunRecording recording;
  if (const int code = recording.check(args); code != kOk) {
    return code;
  }
  // The control plane first: the remote peers of --profile connect once its engine exists,
  // and they serve node types the plan uses.
  fe::Result<std::unique_ptr<fe::control::ControlPlane>> control =
      create_control(registry, *inputs, {}, reader_for(document->path), peers, ready);
  if (!control.ok()) {
    std::cerr << "engine: " << text::printable(control.status().to_string()) << "\n";
    return kFailed;
  }
  text::LoadOptions load;
  load.registry = &registry;
  load.read_file = reader_for(document->path);
  load.resolve_subgraph = inputs->subgraphs;
  fe::Result<fe::RunPlan> plan = text::load_run_plan(document->content, load);
  if (!plan.ok()) {
    std::cerr << document->path.string() << ": " << text::printable(plan.status().to_string())
              << "\n";
    return kFailed;
  }
  // Draft -> publish -> Run, as every Control API client does.
  fe::control::PlanRunRequest request;
  request.plan = plan->name();
  fe::Status published = (*control)->put_draft(local_user(), text::DocumentKind::RunPlan,
                                               request.plan, document->content);
  if (published.ok()) {
    published =
        (*control)->publish(local_user(), text::DocumentKind::RunPlan, request.plan).status();
  }
  fe::Result<std::string> profile =
      published.ok() ? publish_profile(**control, *inputs) : fe::Result<std::string>(published);
  if (!profile.ok()) {
    std::cerr << document->path.string() << ": " << text::printable(profile.status().to_string())
              << "\n";
    return kFailed;
  }
  request.profile = *profile;
  request.run_config_document = inputs->run_config;
  if (const std::optional<int> code = recording.start(**control)) {
    return *code;
  }
  fe::Result<std::uint64_t> run = (*control)->start_run(local_user(), request);
  fe::Result<fe::PlanRunResult> result = run.ok() ? (*control)->wait_run(local_user(), *run)
                                                  : fe::Result<fe::PlanRunResult>(run.status());
  if (!result.ok()) {
    std::cerr << "run: " << text::printable(result.status().to_string()) << "\n";
    recording.finish(**control, nullptr);
    return kFailed;
  }
  if (args.json()) {
    text::JsonValue out = run_json(*plan, *result);
    recording.finish(**control, &out);
    print_json(out);
  } else {
    print_run_text(*plan, *result);
    recording.finish(**control, nullptr);
  }
  return result->outcome == fe::RunOutcome::Succeeded ? kOk : kFailed;
}

// ---- control ----

// --args: a JSON object, or @<file> holding one.
fe::Result<text::JsonValue> control_args(const Args& args) {
  std::string json = args.option("--args");
  if (json.empty()) {
    return text::JsonValue::object();
  }
  if (json.front() == '@') {
    FE_ASSIGN_OR_RETURN(json, read_file(json.substr(1)));
  }
  return text::parse_json(json);
}

text::JsonValue command_list_json() {
  text::JsonValue out = text::JsonValue::array();
  for (const fe::control::CommandInfo& command : fe::control::commands()) {
    text::JsonValue item = text::JsonValue::object();
    item.set("command", text::JsonValue::string(std::string(command.name)));
    item.set("permission", text::JsonValue::string(
                               std::string(fe::control::permission_name(command.permission))));
    item.set("summary", text::JsonValue::string(std::string(command.summary)));
    out.push_back(std::move(item));
  }
  return out;
}

// `args` with top-level string values "$<step>.<member>" replaced by that member of an
// earlier step's result (e.g. "$3.id", the ID a deployments.create step returned).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): arguments, then earlier reports.
text::JsonValue substitute(const text::JsonValue& args, const text::JsonValue& reports) {
  text::JsonValue out = args;
  if (!args.is_object()) {
    return out;
  }
  for (const auto& [key, value] : args.members()) {
    const std::string& word = value.as_string();
    const std::size_t dot = word.find('.');
    std::size_t step = 0;
    if (!value.is_string() || word.size() < 2 || word[0] != '$' || dot == std::string::npos ||
        std::from_chars(word.data() + 1, word.data() + dot, step).ptr != word.data() + dot ||
        step >= reports.size()) {
      continue;
    }
    const text::JsonValue* result = reports.items()[step].find("result");
    const text::JsonValue* member =
        result != nullptr ? result->find(word.substr(dot + 1)) : nullptr;
    if (member != nullptr) {
      out.set(key, *member);
    }
  }
  return out;
}

// Whether `outcome` is what a step's "expect" names: a code, or an array of codes of which
// any one passes (for a command a build may leave out: ["InvalidArgument", "Unimplemented"]).
// Without "expect" the outcome must be Ok.
bool expected_outcome(const text::JsonValue* expect, const std::string& outcome) {
  if (expect == nullptr) {
    return outcome == "Ok";
  }
  if (expect->is_array()) {
    return std::any_of(expect->items().begin(), expect->items().end(),
                       [&](const text::JsonValue& code) {
                         return code.is_string() && code.as_string() == outcome;
                       });
  }
  return expect->is_string() && expect->as_string() == outcome;
}

// One step of a --script: {"command": ..., "args": {...}, "as": "<role>", "expect": "<code>"}.
// Returns whether its outcome is the expected one (default Ok); appends its report to `out`.
bool run_step(fe::control::ControlPlane& control, const text::JsonValue& step,
              text::JsonValue& out) {
  const text::JsonValue* command = step.find("command");
  const text::JsonValue step_args =
      step.find("args") != nullptr ? substitute(*step.find("args"), out) : text::JsonValue();
  const text::JsonValue* role = step.find("as");
  const text::JsonValue* expect = step.find("expect");
  fe::control::Principal caller = local_user();
  fe::Result<text::JsonValue> result = fe::invalid_argument_error(
      R"(a step is {"command": name, "args": {...}, "as": role, "expect": code or [codes]})");
  if (command != nullptr && command->is_string()) {
    fe::Result<fe::control::Role> parsed = role != nullptr && role->is_string()
                                               ? fe::control::parse_role(role->as_string())
                                               : fe::Result<fe::control::Role>(caller.role);
    if (parsed.ok()) {
      caller = {std::string(fe::control::role_name(*parsed)), *parsed};
      result = fe::control::dispatch(control, caller, command->as_string(), step_args);
    } else {
      result = parsed.status();
    }
  }
  const std::string outcome(
      fe::status_code_name(result.ok() ? fe::StatusCode::Ok : result.status().code()));
  text::JsonValue report = text::JsonValue::object();
  report.set("command", command != nullptr ? *command : text::JsonValue());
  report.set("outcome", text::JsonValue::string(outcome));
  if (result.ok()) {
    report.set("result", std::move(result).value());
  } else {
    report.set("error", text::JsonValue::string(result.status().message()));
  }
  out.push_back(std::move(report));
  return expected_outcome(expect, outcome);
}

int cmd_control(const Args& args, const fe::NodeRegistry& registry, const PeerConnector& peers,
                const EngineReady& ready) {
  const std::string script = args.option("--script");
  if (script.empty() == (args.positional.size() != 1)) {
    return usage_error("'control' takes one command or --script <steps.json>");
  }
  if (script.empty() && args.positional[0] == "commands") {
    print_json(command_list_json());
    return kOk;
  }
  std::string error;
  std::optional<Inputs> inputs = load_inputs(args, error);
  if (!inputs.has_value()) {
    return input_error(error);
  }
  fe::Result<std::unique_ptr<fe::control::ControlPlane>> control = create_control(
      registry, *inputs, args.option("--repo"), reader_for(fs::current_path() / "."), peers, ready);
  if (!control.ok()) {
    return input_error("control: " + control.status().to_string());
  }
  if (script.empty()) {
    fe::Result<text::JsonValue> command_args = control_args(args);
    if (!command_args.ok()) {
      return input_error("--args: " + command_args.status().message());
    }
    fe::Result<text::JsonValue> result =
        fe::control::dispatch(**control, local_user(), args.positional[0], *command_args);
    if (!result.ok()) {
      std::cerr << "control: " << text::printable(result.status().to_string()) << "\n";
      return kFailed;
    }
    print_json(*result);
    return kOk;
  }
  fe::Result<std::string> content = read_file(script);
  fe::Result<text::JsonValue> steps =
      content.ok() ? text::parse_json(*content) : fe::Result<text::JsonValue>(content.status());
  if (!steps.ok() || !steps->is_array()) {
    return input_error(script + ": " +
                       (steps.ok() ? "expected an array of steps" : steps.status().message()));
  }
  text::JsonValue out = text::JsonValue::array();
  bool as_expected = true;
  for (const text::JsonValue& step : steps->items()) {
    as_expected = run_step(**control, step, out) && as_expected;
  }
  print_json(out);
  return as_expected ? kOk : kFailed;
}

#ifdef FE_CLI_RECORDING
// ---- recording ----

std::string time_range(std::int64_t from, std::int64_t to) {
  return std::to_string(from) + ".." + std::to_string(to) + " ns";
}

std::string channel_text(const rec::RecordedChannel& channel) {
  std::string text = "#" + std::to_string(channel.id) + " point " + std::to_string(channel.point) +
                     " " + std::string(rec::point_kind_name(channel.point_kind)) + " " +
                     std::string(rec::record_level_name(channel.level)) + " " + channel.graph +
                     "@" + std::to_string(channel.graph_revision);
  if (channel.phase.has_value()) {
    text += " " + std::string(fe::phase_kind_name(*channel.phase));
  }
  return text + " edge " + channel.edge;
}

// Bytes of every chunk: as stored (after the codecs), or raw.
std::uint64_t chunk_bytes(const rec::RecordingInfo& info, bool stored) {
  std::uint64_t total = 0;
  for (const rec::ChunkInfo& chunk : info.chunks) {
    total += stored ? chunk.stored_bytes : chunk.raw_bytes;
  }
  return total;
}

text::JsonValue recording_info_json(const std::string& path, const rec::RecordingInfo& info) {
  text::JsonValue out = text::JsonValue::object();
  out.set("path", text::JsonValue::string(path));
  out.set("format", text::JsonValue::string(std::to_string(info.format_major) + "." +
                                            std::to_string(info.format_minor)));
  out.set("truncated", text::JsonValue::boolean(info.truncated));
  text::JsonValue metadata = text::JsonValue::object();
  for (const auto& [key, value] : info.metadata) {
    metadata.set(key, text::JsonValue::string(value));
  }
  out.set("metadata", std::move(metadata));
  text::JsonValue segments = text::JsonValue::array();
  for (const rec::SegmentInfo& segment : info.segments) {
    text::JsonValue item = text::JsonValue::object();
    item.set("path", text::JsonValue::string(segment.path));
    item.set("bytes", text::JsonValue::unsigned_integer(segment.size));
    item.set("complete", text::JsonValue::boolean(segment.complete));
    if (!segment.complete) {
      item.set("truncation", text::JsonValue::string(segment.truncation));
      item.set("ignoredBytes", text::JsonValue::unsigned_integer(segment.ignored_bytes));
    }
    segments.push_back(std::move(item));
  }
  out.set("segments", std::move(segments));
  text::JsonValue graphs = text::JsonValue::array();
  for (const rec::RecordedGraph& graph : info.graphs) {
    text::JsonValue item = text::JsonValue::object();
    item.set("name", text::JsonValue::string(graph.name));
    item.set("revision", text::JsonValue::unsigned_integer(graph.revision));
    text::JsonValue nodes = text::JsonValue::array();
    for (const rec::RecordedNode& node : graph.nodes) {
      text::JsonValue entry = text::JsonValue::object();
      entry.set("id", text::JsonValue::string(node.id));
      entry.set("type", text::JsonValue::string(node.type_id));
      entry.set("version", text::JsonValue::string(node.version.to_string()));
      entry.set("implementation", text::JsonValue::string(node.implementation_version));
      nodes.push_back(std::move(entry));
    }
    item.set("nodes", std::move(nodes));
    graphs.push_back(std::move(item));
  }
  out.set("graphs", std::move(graphs));
  text::JsonValue plans = text::JsonValue::array();
  for (const rec::RecordedPlan& plan : info.plans) {
    text::JsonValue item = text::JsonValue::object();
    item.set("name", text::JsonValue::string(plan.name));
    item.set("revision", text::JsonValue::unsigned_integer(plan.revision));
    plans.push_back(std::move(item));
  }
  out.set("plans", std::move(plans));
  text::JsonValue memberships = text::JsonValue::array();
  for (const rec::RecordedMembership& membership : info.memberships) {
    text::JsonValue item = text::JsonValue::object();
    item.set("graph", text::JsonValue::string(membership.graph));
    item.set("revision", text::JsonValue::unsigned_integer(membership.graph_revision));
    if (membership.phase.has_value()) {
      item.set("phase",
               text::JsonValue::string(std::string(fe::phase_kind_name(*membership.phase))));
    }
    item.set("planRunId", text::JsonValue::unsigned_integer(membership.plan_run_id));
    item.set("membershipEpoch", text::JsonValue::unsigned_integer(membership.membership_epoch));
    item.set("timeNs", text::JsonValue::integer(membership.time_ns));
    memberships.push_back(std::move(item));
  }
  out.set("memberships", std::move(memberships));
  text::JsonValue sources = text::JsonValue::array();
  for (const rec::RecordedGraphSource& source : info.sources) {
    text::JsonValue item = text::JsonValue::object();
    item.set("graph", text::JsonValue::string(source.graph));
    item.set("revision", text::JsonValue::unsigned_integer(source.graph_revision));
    item.set("sourceRevision", text::JsonValue::unsigned_integer(source.source_revision));
    item.set("membershipEpoch", text::JsonValue::unsigned_integer(source.membership_epoch));
    sources.push_back(std::move(item));
  }
  out.set("sources", std::move(sources));
  text::JsonValue codecs = text::JsonValue::array();
  for (const rec::RecordedCodec& codec : info.codecs) {
    text::JsonValue item = text::JsonValue::object();
    item.set("id", text::JsonValue::unsigned_integer(codec.id));
    item.set("role", text::JsonValue::string(codec.encryption ? "encryption" : "compression"));
    item.set("name", text::JsonValue::string(codec.name));
    item.set("version", text::JsonValue::unsigned_integer(codec.version));
    codecs.push_back(std::move(item));
  }
  out.set("codecs", std::move(codecs));
  text::JsonValue channels = text::JsonValue::array();
  for (const rec::RecordedChannel& channel : info.channels) {
    text::JsonValue item = text::JsonValue::object();
    item.set("id", text::JsonValue::unsigned_integer(channel.id));
    item.set("point", text::JsonValue::unsigned_integer(channel.point));
    item.set("kind",
             text::JsonValue::string(std::string(rec::point_kind_name(channel.point_kind))));
    item.set("level", text::JsonValue::string(std::string(rec::record_level_name(channel.level))));
    item.set("graph", text::JsonValue::string(channel.graph));
    item.set("edge", text::JsonValue::string(channel.edge));
    if (channel.phase.has_value()) {
      item.set("phase", text::JsonValue::string(std::string(fe::phase_kind_name(*channel.phase))));
    }
    channels.push_back(std::move(item));
  }
  out.set("channels", std::move(channels));
  text::JsonValue index = text::JsonValue::object();
  index.set("chunks", text::JsonValue::unsigned_integer(info.chunks.size()));
  index.set("entries", text::JsonValue::unsigned_integer(info.entries));
  index.set("packets", text::JsonValue::unsigned_integer(info.packets));
  index.set("rawBytes", text::JsonValue::unsigned_integer(chunk_bytes(info, false)));
  index.set("storedBytes", text::JsonValue::unsigned_integer(chunk_bytes(info, true)));
  index.set("firstSequence", text::JsonValue::unsigned_integer(info.first_sequence));
  index.set("lastSequence", text::JsonValue::unsigned_integer(info.last_sequence));
  index.set("minTimeNs", text::JsonValue::integer(info.min_time_ns));
  index.set("maxTimeNs", text::JsonValue::integer(info.max_time_ns));
  out.set("index", std::move(index));
  text::JsonValue statistics = text::JsonValue::object();
  for (const auto& [key, value] : info.statistics) {
    statistics.set(key, text::JsonValue::unsigned_integer(value));
  }
  out.set("statistics", std::move(statistics));
  return out;
}

void print_recording_info(const std::string& path, const rec::RecordingInfo& info) {
  std::size_t complete = 0;
  for (const rec::SegmentInfo& segment : info.segments) {
    complete += segment.complete ? 1 : 0;
  }
  std::cout << "recording: " << text::printable(path) << "\n"
            << "format: " << info.format_major << "." << info.format_minor << "\n"
            << "segments: " << info.segments.size() << " (" << complete << " complete)"
            << (info.truncated ? ", truncated" : "") << "\n";
  for (const rec::SegmentInfo& segment : info.segments) {
    if (!segment.complete) {
      std::cout << "  " << text::printable(segment.path) << ": " << segment.truncation << " ("
                << segment.ignored_bytes << " bytes ignored)\n";
    }
  }
  std::cout << "metadata:\n";
  for (const auto& [key, value] : info.metadata) {
    std::cout << "  " << text::printable(key) << " = " << text::printable(value) << "\n";
  }
  std::cout << "graphs:\n";
  for (const rec::RecordedGraph& graph : info.graphs) {
    std::cout << "  " << text::printable(graph.name) << "@" << graph.revision << ": "
              << graph.nodes.size() << " nodes, " << graph.edges.size() << " edges\n";
    for (const rec::RecordedNode& node : graph.nodes) {
      std::cout << "    " << text::printable(node.id) << " " << text::printable(node.type_id) << " "
                << node.version.to_string() << " " << text::printable(node.implementation_version)
                << "\n";
    }
  }
  for (const rec::RecordedPlan& plan : info.plans) {
    std::cout << "plan: " << text::printable(plan.name) << "@" << plan.revision << "\n";
  }
  for (const rec::RecordedMembership& membership : info.memberships) {
    std::cout << "membership: " << text::printable(membership.graph) << "@"
              << membership.graph_revision;
    if (membership.phase.has_value()) {
      std::cout << " " << fe::phase_kind_name(*membership.phase);
    }
    std::cout << " epoch " << membership.membership_epoch << "\n";
  }
  for (const rec::RecordedGraphSource& source : info.sources) {
    std::cout << "source: " << text::printable(source.graph) << "@" << source.graph_revision
              << " from revision " << source.source_revision << " epoch " << source.membership_epoch
              << "\n";
  }
  for (const rec::RecordedCodec& codec : info.codecs) {
    std::cout << "codec: " << (codec.encryption ? "encryption " : "compression ")
              << text::printable(codec.name) << " version " << codec.version << " (id " << codec.id
              << ")\n";
  }
  std::cout << "channels:\n";
  for (const rec::RecordedChannel& channel : info.channels) {
    std::cout << "  " << text::printable(channel_text(channel)) << "\n";
  }
  std::cout << "index: " << info.chunks.size() << " chunks, " << info.entries << " entries, "
            << info.packets << " packets, sequence " << info.first_sequence << ".."
            << info.last_sequence << ", time " << time_range(info.min_time_ns, info.max_time_ns)
            << ", " << chunk_bytes(info, true) << " of " << chunk_bytes(info, false)
            << " raw bytes stored\n";
  if (!info.statistics.empty()) {
    std::cout << "statistics:\n";
    for (const auto& [key, value] : info.statistics) {
      std::cout << "  " << text::printable(key) << " = " << value << "\n";
    }
  }
}

int cmd_recording(const Args& args) {
  if (args.positional.size() != 2 || args.positional[0] != "info") {
    return usage_error("usage: flowengine recording info <path>");
  }
  const std::string& path = args.positional[1];
  fe::Result<std::unique_ptr<rec::RecordingReader>> reader = rec::RecordingReader::open(path);
  if (!reader.ok()) {
    std::cerr << "flowengine: " << text::printable(reader.status().to_string()) << "\n";
    return reader.status().code() == fe::StatusCode::NotFound ? kUsage : kFailed;
  }
  if (args.json()) {
    print_json(recording_info_json(path, (*reader)->info()));
  } else {
    print_recording_info(path, (*reader)->info());
  }
  return kOk;
}

// ---- replay ----

// The graph of a graph document, or the Main phase's graph (else the first phase's) of a
// run plan document; replay executes that graph alone (no Prepare / Finalize).
fe::Result<fe::GraphRevision> load_replay_graph(const fs::path& path,
                                                const fe::NodeRegistry& registry) {
  FE_ASSIGN_OR_RETURN(const std::string content, read_file(path));
  FE_ASSIGN_OR_RETURN(const text::JsonValue json, text::parse_json(content));
  FE_ASSIGN_OR_RETURN(const text::DocumentKind kind, text::document_kind(json));
  text::LoadOptions load;
  load.registry = &registry;
  load.read_file = reader_for(path);
  if (kind == text::DocumentKind::Graph) {
    return text::load_graph(json, load);
  }
  if (kind != text::DocumentKind::RunPlan) {
    return fe::invalid_argument_error("'" + path.string() +
                                      "': replay takes a graph or run plan document, not a " +
                                      std::string(text::document_kind_name(kind)) + " document");
  }
  FE_ASSIGN_OR_RETURN(const fe::RunPlan plan, text::load_run_plan(json, load));
  const fe::PhasePlan* phase = plan.phase(fe::PhaseKind::Main);
  if (phase == nullptr) {
    phase = plan.phase(plan.phases().front());
  }
  return phase->graph;
}

template <typename T>
std::optional<T> parse_number(const std::string& text) {
  T value{};
  const char* end = text.data() + text.size();
  const std::from_chars_result parsed = std::from_chars(text.data(), end, value);
  if (text.empty() || parsed.ec != std::errc() || parsed.ptr != end) {
    return std::nullopt;
  }
  return value;
}

// "<n>" (channel ID), "<node>.<port>" or "input:<name>.out" (the recorded producer port).
fe::Result<std::uint32_t> parse_channel(const rec::RecordingInfo& info, const std::string& spec) {
  if (const std::optional<std::uint32_t> id = parse_number<std::uint32_t>(spec)) {
    if (info.channel(*id) == nullptr) {
      return fe::not_found_error("--inject: the recording has no channel " + spec);
    }
    return *id;
  }
  std::vector<std::uint32_t> matches;
  for (const rec::RecordedChannel& channel : info.channels) {
    if (channel.from_node + "." + channel.from_port == spec) {
      matches.push_back(channel.id);
    }
  }
  if (matches.empty()) {
    return fe::not_found_error("--inject: no recorded channel was emitted by '" + spec + "'");
  }
  if (matches.size() > 1) {
    std::string ids;
    for (const std::uint32_t id : matches) {
      ids += (ids.empty() ? "" : ", ") + std::to_string(id);
    }
    return fe::invalid_argument_error("--inject: '" + spec + "' names channels " + ids +
                                      "; give the channel ID");
  }
  return matches.front();
}

// --inject <channel>[=<node>.<port>].
fe::Result<rec::ReplayInjection> parse_injection(const rec::RecordingInfo& info,
                                                 const std::string& spec) {
  const std::size_t equals = spec.find('=');
  rec::ReplayInjection injection;
  FE_ASSIGN_OR_RETURN(injection.channel, parse_channel(info, spec.substr(0, equals)));
  if (equals != std::string::npos) {
    const std::string target = spec.substr(equals + 1);
    const std::size_t dot = target.rfind('.');
    if (dot == std::string::npos || dot == 0 || dot + 1 == target.size()) {
      return fe::invalid_argument_error("--inject: target '" + target + "' is not <node>.<port>");
    }
    injection.node = target.substr(0, dot);
    injection.port = target.substr(dot + 1);
  }
  return injection;
}

// --time-mode, --speed / --fast into `options`; false with a usage message on error.
bool parse_pacing(const Args& args, rec::ReplayOptions& options, std::string& error) {
  const std::string mode = args.option("--time-mode");
  if (mode.empty()) {
    options.time_mode = !args.compares.empty() ? rec::ReplayTimeMode::DeterministicStep
                                               : rec::ReplayTimeMode::OriginalEventTime;
  } else if (mode == "original") {
    options.time_mode = rec::ReplayTimeMode::OriginalEventTime;
  } else if (mode == "remap") {
    options.time_mode = rec::ReplayTimeMode::RemapToNow;
  } else if (mode == "virtual") {
    options.time_mode = rec::ReplayTimeMode::VirtualClock;
  } else if (mode == "deterministic") {
    options.time_mode = rec::ReplayTimeMode::DeterministicStep;
  } else {
    error = "--time-mode must be original, remap, virtual or deterministic";
    return false;
  }
  const bool fast = args.flags.count("--fast") != 0;
  const std::string speed = args.option("--speed");
  if (fast && !speed.empty()) {
    error = "--speed and --fast exclude each other";
    return false;
  }
  if (fast) {
    options.speed = 0.0;
  } else if (!speed.empty()) {
    std::istringstream in(speed);
    in.imbue(std::locale::classic());
    double factor = 0.0;
    if (!(in >> factor) || !in.eof() || !(factor > 0.0) || factor > 1e9) {
      error = "--speed must be a factor > 0 (use --fast for no pacing)";
      return false;
    }
    options.speed = factor;
  }
  return true;
}

// The replay options from the command line; a usage message on error.
std::optional<rec::ReplayOptions> replay_options(const Args& args, const rec::RecordingInfo& info,
                                                 std::string& error) {
  rec::ReplayOptions options;
  if (!parse_pacing(args, options, error)) {
    return std::nullopt;
  }
  for (const auto& [name, field] :
       {std::pair<const char*, std::int64_t*>{"--from", &options.from_time_ns},
        std::pair<const char*, std::int64_t*>{"--to", &options.to_time_ns}}) {
    const std::string value = args.option(name);
    if (value.empty()) {
      continue;
    }
    const std::optional<std::int64_t> parsed = parse_number<std::int64_t>(value);
    if (!parsed.has_value()) {
      error = std::string(name) + " must be a record time in nanoseconds";
      return std::nullopt;
    }
    *field = *parsed;
  }
  const std::string loop = args.option("--loop");
  if (!loop.empty()) {
    const std::optional<std::uint32_t> passes = parse_number<std::uint32_t>(loop);
    if (!passes.has_value()) {
      error = "--loop must be a number of passes (0 = until interrupted)";
      return std::nullopt;
    }
    if (*passes == 0 && !args.compares.empty()) {
      error =
          "--loop 0 (until interrupted) never completes; give a number of passes with --compare";
      return std::nullopt;
    }
    options.loops = *passes;
  }
  for (const std::string& spec : args.injections) {
    fe::Result<rec::ReplayInjection> injection = parse_injection(info, spec);
    if (!injection.ok()) {
      error = injection.status().message();
      return std::nullopt;
    }
    options.injections.push_back(*injection);
  }
  options.allow_side_effects = args.flags.count("--allow-side-effects") != 0;
  return options;
}

std::string hex(std::uint64_t value) {
  std::ostringstream out;
  out << std::hex;
  out.width(16);
  out.fill('0');
  out << value;
  return out.str();
}

text::JsonValue digest_json(const rec::PacketDigest& digest) {
  text::JsonValue out = text::JsonValue::object();
  out.set("packets", text::JsonValue::unsigned_integer(digest.packets));
  out.set("digest", text::JsonValue::string(hex(digest.hash)));
  return out;
}

text::JsonValue replay_info_json(const rec::ReplayInfo& info) {
  text::JsonValue out = text::JsonValue::object();
  out.set("graph", text::JsonValue::string(info.graph.name()));
  text::JsonValue injections = text::JsonValue::array();
  for (const rec::ReplayInjectionInfo& injection : info.injections) {
    text::JsonValue item = text::JsonValue::object();
    item.set("channel", text::JsonValue::unsigned_integer(injection.channel));
    std::vector<std::string> targets;
    targets.reserve(injection.targets.size());
    for (const fe::InputPortRef& target : injection.targets) {
      targets.push_back(target.node + "." + target.port);
    }
    item.set("targets", strings_json(targets));
    item.set("outputs", strings_json(injection.outputs));
    injections.push_back(std::move(item));
  }
  out.set("injections", std::move(injections));
  out.set("removedNodes", strings_json(info.removed_nodes));
  out.set("stubbedNodes", strings_json(info.stubbed_nodes));
  out.set("truncatedRecording", text::JsonValue::boolean(info.truncated));
  return out;
}

// False (with an error) when an injected channel is not in the recording.
bool print_replay_info(const rec::RecordingInfo& recording, const rec::ReplayInfo& info) {
  std::cout << "graph: " << text::printable(info.graph.name()) << "\n";
  for (const rec::ReplayInjectionInfo& injection : info.injections) {
    const rec::RecordedChannel* channel = recording.channel(injection.channel);
    if (channel == nullptr) {
      std::cerr << "replay: injected channel " << injection.channel << " is not in the recording\n";
      return false;
    }
    std::vector<std::string> targets;
    targets.reserve(injection.targets.size() + injection.outputs.size());
    for (const fe::InputPortRef& target : injection.targets) {
      targets.push_back(target.node + "." + target.port);
    }
    for (const std::string& output : injection.outputs) {
      targets.push_back("output:" + output);
    }
    std::cout << "inject: channel " << injection.channel << " ("
              << text::printable(channel->from_node + "." + channel->from_port) << ") -> "
              << text::printable(join(targets)) << "\n";
  }
  std::cout << "removed nodes: "
            << (info.removed_nodes.empty() ? "none" : text::printable(join(info.removed_nodes)))
            << "\n"
            << "stubbed nodes (side effects): "
            << (info.stubbed_nodes.empty() ? "none" : text::printable(join(info.stubbed_nodes)))
            << "\n";
  if (info.truncated) {
    std::cout << "note: the recording is truncated; replayed up to its last complete record\n";
  }
  return true;
}

// Sum of the node latency percentiles (a coarse whole-graph figure).
std::uint64_t latency_sum(const std::vector<fe::NodeMetrics>& nodes, bool p99) {
  std::uint64_t sum = 0;
  for (const fe::NodeMetrics& node : nodes) {
    sum += p99 ? node.latency.p99_ns : node.latency.p50_ns;
  }
  return sum;
}

text::JsonValue replay_result_json(const rec::ReplayResult& result) {
  text::JsonValue out = text::JsonValue::object();
  out.set("status", text::JsonValue::string(result.status.to_string()));
  out.set("runState", text::JsonValue::string(std::string(fe::run_state_name(result.run.state))));
  out.set("packets", text::JsonValue::unsigned_integer(result.progress.packets));
  out.set("watermarks", text::JsonValue::unsigned_integer(result.progress.watermarks));
  out.set("passes", text::JsonValue::unsigned_integer(result.progress.pass));
  text::JsonValue outputs = text::JsonValue::object();
  for (const rec::ReplayOutput& output : result.outputs) {
    outputs.set(output.name, digest_json(output.digest));
  }
  out.set("outputs", std::move(outputs));
  out.set("latencyP50SumNs", text::JsonValue::unsigned_integer(latency_sum(result.nodes, false)));
  out.set("latencyP99SumNs", text::JsonValue::unsigned_integer(latency_sum(result.nodes, true)));
  out.set("payloadCopies", text::JsonValue::unsigned_integer(result.copies.copies));
  return out;
}

void print_replay_result(const rec::ReplayResult& result) {
  std::cout << "outcome: " << fe::run_state_name(result.run.state) << "\n";
  if (!result.status.ok()) {
    std::cout << "status: " << text::printable(result.status.to_string()) << "\n";
  }
  std::cout << "replayed: " << result.progress.packets << " packets, " << result.progress.watermarks
            << " watermarks, " << result.progress.pass
            << (result.progress.pass == 1 ? " pass\n" : " passes\n");
  for (const rec::ReplayOutput& output : result.outputs) {
    std::cout << "output " << text::printable(output.name) << ": " << output.digest.packets
              << " packets, digest " << hex(output.digest.hash) << "\n";
  }
}

// ---- replay --compare (FR-REPLAY-004) ----

// "<x>" as a finite number >= 0.
std::optional<double> parse_limit(const std::string& text) {
  std::istringstream in(text);
  in.imbue(std::locale::classic());
  double value = 0.0;
  if (!(in >> value) || !in.eof() || !std::isfinite(value) || value < 0.0) {
    return std::nullopt;
  }
  return value;
}

using Settings = std::vector<std::pair<std::string, std::string>>;

// A "<key>=<x>" limit into `field`; false when <x> is not a finite number >= 0.
bool parse_setting(const std::pair<std::string, std::string>& setting, double& field,
                   std::string& error) {
  const std::optional<double> value = parse_limit(setting.second);
  if (!value.has_value()) {
    error = setting.first + " must be a finite number >= 0";
    return false;
  }
  field = *value;
  return true;
}

std::optional<rec::FloatToleranceOptions> float_settings(const Settings& settings,
                                                         std::string& error) {
  rec::FloatToleranceOptions options;
  for (const auto& setting : settings) {
    if (setting.first == "abs" || setting.first == "rel") {
      double& field = setting.first == "abs" ? options.abs_tolerance : options.rel_tolerance;
      if (!parse_setting(setting, field, error)) {
        return std::nullopt;
      }
    } else if (setting.first == "element" && setting.second == "f32") {
      options.element = rec::FloatElement::Float32;
    } else if (setting.first == "element" && setting.second == "f64") {
      options.element = rec::FloatElement::Float64;
    } else {
      error = "unknown float option '" + setting.first + "=" + setting.second +
              "' (abs, rel, element=f32|f64)";
      return std::nullopt;
    }
  }
  return options;
}

std::optional<rec::PointCloudOptions> cloud_settings(const Settings& settings, std::string& error) {
  rec::PointCloudOptions options;
  for (const auto& setting : settings) {
    if (setting.first == "chamfer" || setting.first == "hausdorff") {
      double& field = setting.first == "chamfer" ? options.max_chamfer : options.max_hausdorff;
      if (!parse_setting(setting, field, error)) {
        return std::nullopt;
      }
    } else if (setting.first == "declared" && setting.second.empty()) {
      options.declared_layout = true;
    } else {
      error = "unknown pointcloud option '" + setting.first + "' (chamfer, hausdorff, declared)";
      return std::nullopt;
    }
  }
  return options;
}

// --comparator <output>=<kind>[:<key>=<value>,...]; a usage message on error.
std::optional<rec::ComparatorRule> parse_comparator(const std::string& spec, std::string& error) {
  const std::size_t equals = spec.find('=');
  if (equals == std::string::npos || equals == 0) {
    error = "--comparator '" + spec + "' is not <output>=<kind>[:<options>]";
    return std::nullopt;
  }
  const std::string output = spec.substr(0, equals);
  const std::string rest = spec.substr(equals + 1);
  const std::size_t colon = rest.find(':');
  const std::string kind = rest.substr(0, colon);
  Settings settings;
  if (colon != std::string::npos) {
    std::stringstream list(rest.substr(colon + 1));
    for (std::string item; std::getline(list, item, ',');) {
      const std::size_t eq = item.find('=');
      settings.emplace_back(item.substr(0, eq),
                            eq == std::string::npos ? std::string() : item.substr(eq + 1));
    }
  }
  std::string why;
  std::optional<rec::ComparatorRule> rule;
  if (kind == "exact") {
    if (settings.empty()) {
      rule = rec::ComparatorRule::for_output(output, rec::exact_comparator());
    } else {
      why = "exact takes no options";
    }
  } else if (kind == "float") {
    if (const std::optional<rec::FloatToleranceOptions> options = float_settings(settings, why)) {
      rule = rec::ComparatorRule::for_output(output, rec::float_tolerance_comparator(*options));
    }
  } else if (kind == "pointcloud") {
    if (const std::optional<rec::PointCloudOptions> options = cloud_settings(settings, why)) {
      rule = rec::ComparatorRule::for_output(output, rec::point_cloud_comparator(*options));
    }
  } else {
    why = "unknown comparator '" + kind + "' (exact, float, pointcloud)";
  }
  if (!rule.has_value()) {
    error = "--comparator " + output + ": " + why;
  }
  return rule;
}

// A number for tables and JSON-free text: 6 significant digits.
std::string metric_text(double value) {
  std::ostringstream out;
  out.imbue(std::locale::classic());
  out.precision(6);
  out << value;
  return out.str();
}

std::string signed_text(std::int64_t value) {
  return (value >= 0 ? "+" : "") + std::to_string(value);
}

// Rows of cells printed in left-aligned columns, two spaces apart.
void print_table(const std::vector<std::vector<std::string>>& rows, const std::string& indent) {
  std::vector<std::size_t> widths;
  for (const auto& row : rows) {
    widths.resize(std::max(widths.size(), row.size()), 0);
    for (std::size_t c = 0; c < row.size(); ++c) {
      widths[c] = std::max(widths[c], row[c].size());
    }
  }
  for (const auto& row : rows) {
    std::string line = indent;
    for (std::size_t c = 0; c < row.size(); ++c) {
      line += row[c];
      if (c + 1 < row.size()) {
        line += std::string(widths[c] - row[c].size() + 2, ' ');
      }
    }
    std::cout << text::printable(line) << "\n";
  }
}

text::JsonValue cost_json(const rec::ReplayCost& cost) {
  text::JsonValue out = text::JsonValue::object();
  out.set("latencyP50SumNs", text::JsonValue::unsigned_integer(cost.latency_p50_sum_ns));
  out.set("latencyP99SumNs", text::JsonValue::unsigned_integer(cost.latency_p99_sum_ns));
  out.set("payloadCopies", text::JsonValue::unsigned_integer(cost.copies));
  out.set("copiedBytes", text::JsonValue::unsigned_integer(cost.copied_bytes));
  out.set("allocatorPeakBytes", text::JsonValue::unsigned_integer(cost.allocator_peak_bytes));
  out.set("queuePeakBytes", text::JsonValue::unsigned_integer(cost.queue_peak_bytes));
  return out;
}

text::JsonValue delta_json(const rec::ReplayCostDelta& delta) {
  text::JsonValue out = text::JsonValue::object();
  out.set("latencyP50SumNs", text::JsonValue::integer(delta.latency_p50_sum_ns));
  out.set("latencyP99SumNs", text::JsonValue::integer(delta.latency_p99_sum_ns));
  out.set("payloadCopies", text::JsonValue::integer(delta.copies));
  out.set("copiedBytes", text::JsonValue::integer(delta.copied_bytes));
  out.set("allocatorPeakBytes", text::JsonValue::integer(delta.allocator_peak_bytes));
  out.set("queuePeakBytes", text::JsonValue::integer(delta.queue_peak_bytes));
  return out;
}

text::JsonValue revision_json(const std::string& path, const rec::RevisionReplay& replay) {
  text::JsonValue out = text::JsonValue::object();
  out.set("document", text::JsonValue::string(path));
  out.set("graph", text::JsonValue::string(replay.graph));
  out.set("revision", text::JsonValue::unsigned_integer(replay.revision));
  out.set("result", replay_result_json(replay.result));
  out.set("cost", cost_json(replay.cost));
  return out;
}

text::JsonValue output_diff_json(const rec::OutputDiff& diff) {
  text::JsonValue out = text::JsonValue::object();
  out.set("name", text::JsonValue::string(diff.name));
  out.set("comparator", text::JsonValue::string(diff.comparator));
  out.set("comparatorSource",
          text::JsonValue::string(std::string(rec::comparator_source_name(diff.source))));
  if (diff.source == rec::ComparatorSource::Declared) {
    text::JsonValue declared = text::JsonValue::object();
    declared.set("nodeType", text::JsonValue::string(diff.declared_by));
    declared.set("determinism",
                 text::JsonValue::string(std::string(fe::determinism_name(diff.determinism))));
    declared.set("absTolerance", text::JsonValue::number(diff.tolerance.abs));
    declared.set("relTolerance", text::JsonValue::number(diff.tolerance.rel));
    out.set("declared", std::move(declared));
  }
  out.set("pass", text::JsonValue::boolean(diff.pass));
  out.set("base", diff.in_base ? digest_json(diff.pairing.base) : text::JsonValue());
  out.set("candidate", diff.in_candidate ? digest_json(diff.pairing.candidate) : text::JsonValue());
  out.set("pairs", text::JsonValue::unsigned_integer(diff.pairing.pairs));
  out.set("unpairedBase", text::JsonValue::unsigned_integer(diff.pairing.unpaired_base));
  out.set("unpairedCandidate", text::JsonValue::unsigned_integer(diff.pairing.unpaired_candidate));
  text::JsonValue metrics = text::JsonValue::object();
  for (const rec::ComparisonMetric& metric : diff.metrics) {
    metrics.set(metric.name, text::JsonValue::number(metric.value));
  }
  out.set("metrics", std::move(metrics));
  out.set("detail", text::JsonValue::string(diff.detail));
  return out;
}

text::JsonValue comparison_json(const Args& args, const rec::CompareOptions& options,
                                const rec::RevisionComparison& comparison) {
  text::JsonValue out = text::JsonValue::object();
  out.set("recording", text::JsonValue::string(args.positional[0]));
  out.set("timeMode", text::JsonValue::string(
                          std::string(rec::replay_time_mode_name(options.replay.time_mode))));
  out.set("pairing",
          text::JsonValue::string(std::string(rec::packet_pairing_name(options.pairing))));
  out.set("pass", text::JsonValue::boolean(comparison.pass));
  out.set("base", revision_json(args.positional[1], comparison.base));
  text::JsonValue candidates = text::JsonValue::array();
  for (std::size_t c = 0; c < comparison.candidates.size(); ++c) {
    const rec::CandidateComparison& candidate = comparison.candidates[c];
    text::JsonValue item = revision_json(args.compares[c], candidate.replay);
    item.set("pass", text::JsonValue::boolean(candidate.pass));
    text::JsonValue outputs = text::JsonValue::array();
    for (const rec::OutputDiff& diff : candidate.outputs) {
      outputs.push_back(output_diff_json(diff));
    }
    item.set("outputs", std::move(outputs));
    item.set("delta", delta_json(candidate.delta));
    candidates.push_back(std::move(item));
  }
  out.set("candidates", std::move(candidates));
  return out;
}

// The comparator cell: a comparator picked by a node type's declaration says so, and for
// Numeric the tolerance it applied.
std::string comparator_cell(const rec::OutputDiff& diff) {
  if (diff.source != rec::ComparatorSource::Declared) {
    return diff.comparator;
  }
  std::string cell = diff.comparator + " (declared by " + text::printable(diff.declared_by) + ": " +
                     std::string(fe::determinism_name(diff.determinism));
  if (diff.determinism == fe::Determinism::Numeric) {
    cell += ", " + fe::tolerance_text(diff.tolerance);
  }
  return cell + ")";
}

// The outputs table: one row per candidate and output.
std::vector<std::vector<std::string>> output_rows(const rec::RevisionComparison& comparison) {
  std::vector<std::vector<std::string>> rows = {
      {"CANDIDATE", "OUTPUT", "COMPARATOR", "PACKETS", "PAIRS", "RESULT", "DETAIL"}};
  for (std::size_t c = 0; c < comparison.candidates.size(); ++c) {
    for (const rec::OutputDiff& diff : comparison.candidates[c].outputs) {
      std::string detail = diff.detail;
      for (const rec::ComparisonMetric& metric : diff.metrics) {
        detail += (detail.empty() ? "" : "; ") + metric.name + "=" + metric_text(metric.value);
      }
      if (diff.pass && diff.comparator == "exact") {
        detail = "digest " + hex(diff.pairing.base.hash);
      }
      const bool packets = diff.comparator != "exact" && diff.comparator != "missing";
      rows.push_back({std::to_string(c + 1), diff.name, comparator_cell(diff),
                      std::to_string(diff.pairing.base.packets) + "/" +
                          std::to_string(diff.pairing.candidate.packets),
                      packets ? std::to_string(diff.pairing.pairs) : "-",
                      diff.pass ? "pass" : "differs", detail});
    }
  }
  return rows;
}

void print_comparison(const Args& args, const rec::CompareOptions& options,
                      const rec::RevisionComparison& comparison) {
  std::cout << "compare: " << text::printable(args.positional[1]) << " against "
            << comparison.candidates.size()
            << (comparison.candidates.size() == 1 ? " candidate (" : " candidates (")
            << rec::replay_time_mode_name(options.replay.time_mode) << ", pairing "
            << rec::packet_pairing_name(options.pairing) << ")\n";
  for (std::size_t c = 0; c < comparison.candidates.size(); ++c) {
    std::cout << "candidate " << c + 1 << ": " << text::printable(args.compares[c]) << "\n";
  }
  print_table(output_rows(comparison), "");
  const auto cost_cells = [](const std::string& name, const rec::ReplayCost& cost,
                             const rec::ReplayCostDelta* delta) {
    const auto with = [delta](std::uint64_t value, std::int64_t rec::ReplayCostDelta::* field) {
      return std::to_string(value) +
             (delta != nullptr ? " (" + signed_text(delta->*field) + ")" : std::string());
    };
    return std::vector<std::string>{
        name,
        with(cost.latency_p50_sum_ns, &rec::ReplayCostDelta::latency_p50_sum_ns),
        with(cost.latency_p99_sum_ns, &rec::ReplayCostDelta::latency_p99_sum_ns),
        with(cost.copies, &rec::ReplayCostDelta::copies),
        with(cost.allocator_peak_bytes, &rec::ReplayCostDelta::allocator_peak_bytes),
        with(cost.queue_peak_bytes, &rec::ReplayCostDelta::queue_peak_bytes)};
  };
  std::vector<std::vector<std::string>> costs = {{"REPLAY", "LATENCY P50 NS", "LATENCY P99 NS",
                                                  "PAYLOAD COPIES", "ALLOCATOR PEAK B",
                                                  "QUEUE PEAK B"}};
  costs.push_back(cost_cells("base", comparison.base.cost, nullptr));
  for (std::size_t c = 0; c < comparison.candidates.size(); ++c) {
    costs.push_back(cost_cells("candidate " + std::to_string(c + 1),
                               comparison.candidates[c].replay.cost,
                               &comparison.candidates[c].delta));
  }
  std::cout << "cost (latency summed over nodes; deltas against the base):\n";
  print_table(costs, "  ");
  std::cout << "result: outputs " << (comparison.pass ? "equal" : "differ") << "\n";
}

// --compare: the same recording into candidate graph revisions (FR-REPLAY-004).
int replay_compare(const Args& args, const rec::RecordingReader& reader,
                   const fe::GraphRevision& base, const rec::ReplayOptions& options,
                   const fe::EngineOptions& engine, const fe::NodeRegistry& registry) {
  rec::CompareOptions compare;
  compare.replay = options;
  compare.engine = engine;
  const std::string pairing = args.option("--pairing");
  if (pairing == "frame") {
    compare.pairing = rec::PacketPairing::StreamFrame;
  } else if (!pairing.empty() && pairing != "order") {
    return usage_error("--pairing must be order or frame");
  }
  for (const std::string& spec : args.comparators) {
    std::string error;
    std::optional<rec::ComparatorRule> rule = parse_comparator(spec, error);
    if (!rule.has_value()) {
      return usage_error(error);
    }
    compare.comparators.push_back(std::move(*rule));
  }
  std::vector<fe::GraphRevision> candidates;
  for (const std::string& path : args.compares) {
    fe::Result<fe::GraphRevision> candidate = load_replay_graph(path, registry);
    if (!candidate.ok()) {
      std::cerr << path << ": " << text::printable(candidate.status().to_string()) << "\n";
      return kFailed;
    }
    candidates.push_back(std::move(candidate).value());
  }
  fe::Result<rec::RevisionComparison> comparison =
      rec::compare_revisions(reader, base, candidates, compare);
  if (!comparison.ok()) {
    std::cerr << "replay: " << text::printable(comparison.status().to_string()) << "\n";
    return kFailed;
  }
  if (args.json()) {
    print_json(comparison_json(args, compare, *comparison));
  } else {
    print_comparison(args, compare, *comparison);
  }
  return comparison->pass ? kOk : kFailed;
}

int cmd_replay(const Args& args, const fe::NodeRegistry& registry) {
  if (args.positional.size() != 2) {
    return usage_error("usage: flowengine replay <recording> <graph-or-runplan.json> [options]");
  }
  std::string error;
  const std::optional<Inputs> inputs = load_inputs(args, error);
  if (!inputs.has_value()) {
    return input_error(error);
  }
  fe::Result<std::unique_ptr<rec::RecordingReader>> reader =
      rec::RecordingReader::open(args.positional[0]);
  if (!reader.ok()) {
    std::cerr << "flowengine: " << text::printable(reader.status().to_string()) << "\n";
    return reader.status().code() == fe::StatusCode::NotFound ? kUsage : kFailed;
  }
  const rec::RecordingInfo& recording = (*reader)->info();
  std::optional<rec::ReplayOptions> options = replay_options(args, recording, error);
  if (!options.has_value()) {
    return usage_error(error);
  }
  fe::Result<fe::GraphRevision> graph = load_replay_graph(args.positional[1], registry);
  if (!graph.ok()) {
    std::cerr << args.positional[1] << ": " << text::printable(graph.status().to_string()) << "\n";
    return kFailed;
  }
  fe::EngineOptions engine_options;
  if (inputs->deployment.has_value()) {
    engine_options.domains = inputs->deployment->domains;
    engine_options.default_domain_workers = inputs->deployment->default_domain_workers;
    options->instance.deployment = inputs->deployment->profile;
  }
  if (inputs->run_config.has_value()) {
    options->instance.run_config = inputs->run_config->params;
  }
  if (args.compares.empty() &&
      (!args.comparators.empty() || args.options.count("--pairing") != 0)) {
    return usage_error("--comparator and --pairing need --compare");
  }
  if (!args.compares.empty()) {
    return replay_compare(args, **reader, *graph, *options, engine_options, registry);
  }
  // Its own counter: the global one also counts the reader's payload restores.
  fe::CopyStats copies;
  engine_options.hooks.copy_stats = &copies;
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create(std::move(engine_options));
  if (!engine.ok()) {
    std::cerr << "engine: " << text::printable(engine.status().to_string()) << "\n";
    return kFailed;
  }
  fe::Result<std::unique_ptr<rec::Replay>> replay =
      rec::Replay::create(**reader, **engine, *graph, *options);
  if (!replay.ok()) {
    std::cerr << "replay: " << text::printable(replay.status().to_string()) << "\n";
    return kFailed;
  }
  const fe::Status started = (*replay)->start();
  fe::Result<rec::ReplayResult> result =
      started.ok() ? (*replay)->wait() : fe::Result<rec::ReplayResult>(started);
  if (!result.ok()) {
    std::cerr << "replay: " << text::printable(result.status().to_string()) << "\n";
    return kFailed;
  }
  if (args.json()) {
    text::JsonValue out = replay_info_json((*replay)->info());
    out.set("recording", text::JsonValue::string(args.positional[0]));
    out.set("timeMode",
            text::JsonValue::string(std::string(rec::replay_time_mode_name(options->time_mode))));
    out.set("result", replay_result_json(*result));
    print_json(out);
  } else {
    std::cout << "replay: " << text::printable(args.positional[0]) << " ("
              << rec::replay_time_mode_name(options->time_mode) << ")\n";
    if (!print_replay_info(recording, (*replay)->info())) {
      return kFailed;
    }
    print_replay_result(*result);
  }
  return result->status.ok() ? kOk : kFailed;
}

// ---- repro ----

// --packet / --frame / --node / --history / --lookahead / --allow-partial-packets.
std::optional<fe::control::ReproRequest> repro_request(const Args& args, const Inputs& inputs,
                                                       std::string& error) {
  fe::control::ReproRequest request;
  const auto number = [&](const char* option, std::uint64_t fallback) -> std::uint64_t {
    const std::string text = args.option(option);
    if (text.empty()) {
      return fallback;
    }
    const std::optional<std::uint64_t> parsed = parse_number<std::uint64_t>(text);
    if (!parsed.has_value()) {
      error = std::string(option) + " needs a non-negative integer";
    }
    return parsed.value_or(fallback);
  };
  request.packet_id = number("--packet", 0);
  if (!args.option("--frame").empty()) {
    request.sequence = number("--frame", 0);
  }
  request.history = number("--history", request.history);
  request.lookahead = number("--lookahead", request.lookahead);
  request.node = args.option("--node");
  request.allow_partial_packets = args.flags.count("--allow-partial-packets") != 0;
  if (error.empty() && request.packet_id == 0 && !request.sequence.has_value()) {
    error = "repro create needs --packet <id> or --frame <n>";
  }
  if (inputs.deployment.has_value()) {
    request.deployment = inputs.deployment->profile.params;
  }
  if (inputs.run_config.has_value()) {
    request.run_config = inputs.run_config->params;
  }
  return error.empty() ? std::optional<fe::control::ReproRequest>(std::move(request))
                       : std::nullopt;
}

text::JsonValue counts_json(const std::map<std::string, std::size_t, std::less<>>& counts) {
  text::JsonValue out = text::JsonValue::object();
  for (const auto& [port, count] : counts) {
    out.set(port, text::JsonValue::unsigned_integer(count));
  }
  return out;
}

std::string counts_text(const std::map<std::string, std::size_t, std::less<>>& counts) {
  std::string out;
  for (const auto& [port, count] : counts) {
    out += (out.empty() ? "" : ", ") + port + " " + std::to_string(count);
  }
  return out.empty() ? "none" : out;
}

text::JsonValue status_json(const fe::Status& status) {
  text::JsonValue out = text::JsonValue::object();
  out.set("code", text::JsonValue::string(std::string(fe::status_code_name(status.code()))));
  out.set("message", text::JsonValue::string(status.message()));
  return out;
}

int cmd_repro_create(const Args& args, const fe::NodeRegistry& registry) {
  const std::string out = args.option("--out");
  if (args.positional.size() != 3 || out.empty()) {
    return usage_error(
        "usage: flowengine repro create <recording> <graph-or-runplan.json> --out <dir> "
        "--packet <id> | --frame <n> [options]");
  }
  std::string error;
  const std::optional<Inputs> inputs = load_inputs(args, error);
  if (!inputs.has_value()) {
    return input_error(error);
  }
  const std::optional<fe::control::ReproRequest> request = repro_request(args, *inputs, error);
  if (!request.has_value()) {
    return usage_error(error);
  }
  fe::Result<fe::GraphRevision> graph = load_replay_graph(args.positional[2], registry);
  if (!graph.ok()) {
    std::cerr << args.positional[2] << ": " << text::printable(graph.status().to_string()) << "\n";
    return kFailed;
  }
  const fe::Result<fe::control::ReproBundleInfo> info =
      fe::control::create_repro_bundle(args.positional[1], *graph, *request, out);
  if (!info.ok()) {
    std::cerr << "repro: " << text::printable(info.status().to_string()) << "\n";
    return kFailed;
  }
  if (args.json()) {
    text::JsonValue json = text::JsonValue::object();
    json.set("directory", text::JsonValue::string(info->directory));
    json.set("node", text::JsonValue::string(info->node));
    json.set("type", text::JsonValue::string(info->type_id));
    json.set("packetId", text::JsonValue::unsigned_integer(info->packet.packet_id));
    json.set("sequence", text::JsonValue::unsigned_integer(info->packet.sequence));
    json.set("port", text::JsonValue::string(info->port));
    json.set("inputs", counts_json(info->inputs));
    json.set("expected", status_json(info->expected));
    print_json(json);
  } else {
    std::cout << "bundle: " << text::printable(info->directory)
              << "\nnode: " << text::printable(info->node) << " (" << text::printable(info->type_id)
              << ")\nproblem packet: " << info->packet.packet_id << " (sequence "
              << info->packet.sequence << ") on port " << text::printable(info->port)
              << "\ninputs: " << text::printable(counts_text(info->inputs))
              << "\nexpected: " << text::printable(info->expected.to_string()) << "\n";
  }
  return kOk;
}

int cmd_repro_run(const Args& args, const fe::NodeRegistry& registry) {
  if (args.positional.size() != 2) {
    return usage_error("usage: flowengine repro run <bundle>");
  }
  fe::EngineOptions engine;
  engine.secret_resolver = environment_secrets();
  const fe::Result<fe::control::ReproRunResult> result =
      fe::control::run_repro_bundle(args.positional[1], registry, std::move(engine));
  if (!result.ok()) {
    std::cerr << "repro: " << text::printable(result.status().to_string()) << "\n";
    return result.status().code() == fe::StatusCode::NotFound ? kUsage : kFailed;
  }
  if (args.json()) {
    text::JsonValue json = text::JsonValue::object();
    json.set("node", text::JsonValue::string(result->node));
    json.set("type", text::JsonValue::string(result->type_id));
    json.set("status", status_json(result->status));
    json.set("expected", status_json(result->expected));
    json.set("reproduced", text::JsonValue::boolean(result->reproduced));
    json.set("inputs", counts_json(result->inputs));
    json.set("outputs", counts_json(result->outputs));
    print_json(json);
  } else {
    std::cout << "node: " << text::printable(result->node) << " ("
              << text::printable(result->type_id)
              << ")\ninputs: " << text::printable(counts_text(result->inputs))
              << "\noutputs: " << text::printable(counts_text(result->outputs))
              << "\nstatus: " << text::printable(result->status.to_string())
              << "\nexpected: " << text::printable(result->expected.to_string())
              << "\nreproduced: " << (result->reproduced ? "yes" : "no") << "\n";
  }
  return result->reproduced ? kOk : kFailed;
}

int cmd_repro(const Args& args, const fe::NodeRegistry& registry) {
  const std::string action = args.positional.empty() ? "" : args.positional[0];
  if (action == "create") {
    return cmd_repro_create(args, registry);
  }
  if (action == "run") {
    return cmd_repro_run(args, registry);
  }
  return usage_error("usage: flowengine repro create|run ...");
}
#endif

// ---- types, capabilities ----

std::string ports_text(const std::vector<fe::PortDescriptor>& ports) {
  std::string out;
  for (const fe::PortDescriptor& port : ports) {
    out += (out.empty() ? "" : ",") + port.id;
  }
  return out.empty() ? "-" : out;
}

int cmd_types(const Args& args, const fe::NodeRegistry& registry) {
  text::JsonValue list = text::JsonValue::array();
  for (const std::string& id : registry.type_ids()) {
    const fe::NodeDescriptor descriptor = *registry.descriptor(id);
    if (args.json()) {
      text::JsonValue item = text::JsonValue::object();
      item.set("type", text::JsonValue::string(id));
      item.set("version", text::JsonValue::string(descriptor.version.to_string()));
      text::JsonValue params = text::JsonValue::array();
      for (const fe::ParamSpec& spec : descriptor.params) {
        params.push_back(text::JsonValue::string(spec.id));
      }
      item.set("params", std::move(params));
      list.push_back(std::move(item));
    } else {
      std::cout << id << " " << descriptor.version.to_string()
                << "  in: " << ports_text(descriptor.inputs)
                << "  out: " << ports_text(descriptor.outputs) << "\n";
    }
  }
  if (args.json()) {
    print_json(list);
  }
  return kOk;
}

const char* platform_name() {
#ifdef _WIN32
  return "Windows";
#elif defined(__ANDROID__)
  return "Android";
#elif defined(__APPLE__) && TARGET_OS_SIMULATOR
  return "iOS Simulator";
#elif defined(__APPLE__) && TARGET_OS_IPHONE
  return "iOS";
#elif defined(__APPLE__)
  return "macOS";
#elif defined(__linux__)
  return "Linux";
#else
  return "unknown";
#endif
}

const char* support(bool supported) {
  return supported ? "supported" : "unsupported";
}

// The remote peers of the --profile document (none when it does not load: the command
// reports that).
std::vector<text::RemotePeerSpec> profile_peers(const Args& args) {
  if (args.option("--profile").empty()) {
    return {};
  }
  const fe::Result<std::string> content = read_file(args.option("--profile"));
  if (!content.ok()) {
    return {};
  }
  fe::Result<text::DeploymentDocument> profile = text::load_deployment(*content);
  return profile.ok() ? std::move(profile->remote_peers) : std::vector<text::RemotePeerSpec>{};
}

#ifdef FE_CLI_WITH_PROCESS_PLUGINS
// The process plugin loader of a command (--process-plugin). run and control create it with
// the engine (ControlOptions::engine_ready) so that the plugins read the engine's artifacts
// (D8), and load the plugins then; the other commands create no engine and load them first.
// Declared after the registry, like the dynamic loader: it unregisters its types first.
class ProcessPlugins {
 public:
  ProcessPlugins(fe::NodeRegistry& registry, const Args& args)
      : registry_(&registry),
        args_(&args),
        with_engine_(args.command == "run" || args.command == "control") {}

  // Loads the plugins now unless the command creates an engine; kOk or the exit code.
  int load() {
    if (args_->process_plugins.empty() && !args_->option("--plugin-host").empty()) {
      return usage_error("--plugin-host needs --process-plugin");
    }
    if (with_engine_) {
      return kOk;
    }
    loader_ = std::make_unique<fe::ProcessPluginLoader>(*registry_);
    const fe::Status loaded = load_all();
    return loaded.ok() ? kOk : input_error(loaded.to_string());
  }

  // Creates the loader with the engine and loads the plugins.
  EngineReady ready() {
    if (!with_engine_ || args_->process_plugins.empty()) {
      return {};
    }
    return [this](fe::Engine& engine) -> fe::Status {
      loader_ = std::make_unique<fe::ProcessPluginLoader>(*registry_, &engine);
      const fe::Status loaded = load_all();
      failed_ = !loaded.ok();
      return loaded;
    };
  }

  // The exit code of the command: a plugin that failed to load is an input error.
  int result(int code) const { return failed_ ? kUsage : code; }

 private:
  fe::Status load_all() {
    for (const std::string& path : args_->process_plugins) {
      fe::ProcessPluginOptions options;
      options.host_executable = args_->option("--plugin-host");
      const fe::Result<fe::ProcessPluginInfo> plugin = loader_->load(path, options);
      if (!plugin.ok()) {
        return plugin.status();
      }
    }
    return {};
  }

  fe::NodeRegistry* registry_;
  const Args* args_;
  bool with_engine_;
  std::unique_ptr<fe::ProcessPluginLoader> loader_;
  bool failed_ = false;
};
#endif

#ifdef FE_CLI_WITH_REMOTE
// Runs `first`, then `second` unless `first` failed; either may be empty.
EngineReady both(EngineReady first, EngineReady second) {
  if (!first || !second) {
    return first ? first : second;
  }
  return [first = std::move(first), second = std::move(second)](fe::Engine& engine) {
    const fe::Status status = first(engine);
    return status.ok() ? second(engine) : status;
  };
}

// Connects `peers` that are not connected yet (--profile, and profiles the Control API
// publishes or deploys).
fe::Status connect_specs(fe::RemoteNodeLoader& loader,
                         const std::vector<text::RemotePeerSpec>& peers) {
  for (const text::RemotePeerSpec& peer : peers) {
    if (loader.info(peer.endpoint).ok()) {
      continue;
    }
    fe::RemoteNodeOptions options;
    options.trusted_network = peer.trusted_network;
    options.call_timeout_ns = peer.call_timeout_ns;
    if (peer.max_inflight_bytes != 0) {
      options.max_inflight_bytes = static_cast<std::size_t>(peer.max_inflight_bytes);
    }
    options.max_bandwidth_bytes_per_s = peer.max_bandwidth_bytes_per_s;
    const fe::Result<fe::RemotePeerInfo> connected = loader.connect(peer.endpoint, options);
    if (!connected.ok()) {
      return connected.status();
    }
  }
  return {};
}

// The remote node loader of a command and its peers. run and control create it with the
// engine (ControlOptions::engine_ready) so that the remote peers read the engine's artifacts
// (D8), and connect the peers of --profile then; the other commands create no engine and
// connect them first. Declared after the registry, like the plugin loaders.
class RemotePeers {
 public:
  RemotePeers(fe::NodeRegistry& registry, const Args& args)
      : registry_(&registry),
        args_(&args),
        with_engine_(args.command == "run" || args.command == "control") {}

  // Connects the peers of --profile now unless the command creates an engine; kOk or the
  // exit code.
  int connect() {
    if (with_engine_) {
      return kOk;
    }
    loader_ = std::make_unique<fe::RemoteNodeLoader>(*registry_);
    const fe::Status connected = connect_specs(*loader_, profile_peers(*args_));
    return connected.ok() ? kOk : input_error(profile_error(connected));
  }

  // Connects the peers of profiles the Control API publishes or deploys.
  PeerConnector connector() {
    return [this](const std::vector<text::RemotePeerSpec>& specs) -> fe::Status {
      if (loader_ == nullptr) {
        return fe::failed_precondition_error("remote peers connect once the engine exists");
      }
      return connect_specs(*loader_, specs);
    };
  }

  // Creates the loader with the engine and connects the peers of --profile.
  EngineReady ready() {
    if (!with_engine_) {
      return {};
    }
    return [this](fe::Engine& engine) -> fe::Status {
      loader_ = std::make_unique<fe::RemoteNodeLoader>(*registry_, &engine);
      const fe::Status connected = connect_specs(*loader_, profile_peers(*args_));
      profile_failed_ = !connected.ok();
      return connected.ok() ? connected
                            : fe::Status(connected.code(),
                                         args_->option("--profile") + ": " + connected.message());
    };
  }

  // The exit code of the command: a peer of --profile that failed is an input error.
  int result(int code) const { return profile_failed_ ? kUsage : code; }

 private:
  std::string profile_error(const fe::Status& status) const {
    return args_->option("--profile") + ": " + status.to_string();
  }

  fe::NodeRegistry* registry_;
  const Args* args_;
  bool with_engine_;
  std::unique_ptr<fe::RemoteNodeLoader> loader_;
  bool profile_failed_ = false;
};
#else
int connect_peers(const Args& args) {
  if (!profile_peers(args).empty()) {
    return usage_error(
        args.option("--profile") +
        ": remote peers: this build has no remote node support (FE_WITH_REMOTE=OFF)");
  }
  return kOk;
}
#endif

int cmd_capabilities(const Args& args) {
  const fe::EngineCapabilities caps = fe::engine_capabilities();
  const fe::CpuTopology topology = fe::cpu_topology();
  if (args.json()) {
    text::JsonValue out = text::JsonValue::object();
    out.set("platform", text::JsonValue::string(platform_name()));
    out.set("placementAutomatic", text::JsonValue::boolean(caps.placement_automatic));
    out.set("placementPrefer", text::JsonValue::boolean(caps.placement_prefer));
    out.set("placementRestrict", text::JsonValue::boolean(caps.placement_restrict));
    out.set("restrictRevocable", text::JsonValue::boolean(caps.restrict_revocable));
    out.set("numaPlacement", text::JsonValue::boolean(caps.numa_placement));
    out.set("cpuMetrics", text::JsonValue::boolean(caps.cpu_metrics));
    out.set("cpuTopology", text::JsonValue::boolean(caps.cpu_topology));
    out.set("threadQos", text::JsonValue::boolean(caps.thread_qos));
    out.set("dynamicPlugins", text::JsonValue::boolean(caps.dynamic_plugins));
    out.set("processPlugins", text::JsonValue::boolean(caps.process_plugins));
    out.set("remoteNodes", text::JsonValue::boolean(caps.remote_nodes));
    out.set("debugger", text::JsonValue::boolean(caps.debugger));
    text::JsonValue cpus = text::JsonValue::object();
    cpus.set("source", text::JsonValue::string(topology.source));
    cpus.set("logical", text::JsonValue::unsigned_integer(topology.cpus.size()));
    cpus.set("cores", text::JsonValue::unsigned_integer(topology.physical_cores()));
    cpus.set("allowed", text::JsonValue::string(fe::format_cpu_list(topology.allowed())));
    text::JsonValue notes = text::JsonValue::array();
    for (const std::string& note : topology.notes) {
      notes.push_back(text::JsonValue::string(note));
    }
    cpus.set("notes", std::move(notes));
    out.set("topology", std::move(cpus));
    print_json(out);
  } else {
    std::cout << "platform: " << platform_name() << "\n"
              << "placement: automatic=" << support(caps.placement_automatic)
              << " prefer=" << support(caps.placement_prefer)
              << " restrict=" << support(caps.placement_restrict)
              << (caps.restrict_revocable ? " (best effort, revocable)" : "") << "\n"
              << "numa memory placement: " << support(caps.numa_placement) << "\n"
              << "cpu metrics: " << support(caps.cpu_metrics) << "\n"
              << "thread qos: " << support(caps.thread_qos) << "\n"
              << "dynamic plugins: " << support(caps.dynamic_plugins) << "\n"
              << "process plugins: " << support(caps.process_plugins) << "\n"
              << "remote nodes: " << support(caps.remote_nodes) << "\n"
              << "debugger: " << support(caps.debugger) << "\n"
              << "cpu topology (" << topology.source << "): " << topology.cpus.size()
              << " logical CPUs, " << topology.physical_cores() << " cores, allowed "
              << fe::format_cpu_list(topology.allowed()) << "\n";
    for (const std::string& note : topology.notes) {
      std::cout << "  note: " << note << "\n";
    }
  }
  return kOk;
}

// The commands that check documents without running them; nullopt for another command.
std::optional<int> run_document_command(const Args& args, const fe::NodeRegistry& registry) {
  if (args.command == "validate") {
    return cmd_validate(args, registry);
  }
  if (args.command == "report") {
    return cmd_report(args, registry);
  }
  if (args.command == "diff") {
    return cmd_diff(args, registry);
  }
  if (args.command == "expand") {
    return cmd_expand(args, registry);
  }
  return std::nullopt;
}

int run(int argc, char** argv) {
  std::string error;
  const std::optional<Args> args = parse_args(argc, argv, error);
  if (!args.has_value()) {
    return usage_error(error);
  }
  const std::string& command = args->command;
  if (command == "help" || command == "--help" || command == "-h") {
    std::cout << kUsageText;
#ifdef FE_CLI_RECORDING
    std::cout << kRecordingUsageText;
#endif
    return kOk;
  }
  if (command == "version" || command == "--version") {
    std::cout << "flowengine " << fe::kApiVersionMajor << "." << fe::kApiVersionMinor << "."
              << fe::kApiVersionPatch << " (document schemaVersion " << text::kSchemaVersion
              << ")\n";
    return kOk;
  }
  fe::NodeRegistry registry;
  const fe::Status registered = fe::reference_nodes::register_all(registry);
  if (!registered.ok()) {
    std::cerr << "flowengine: " << registered.to_string() << "\n";
    return kFailed;
  }
#ifdef FE_CLI_WITH_PLUGINS
  // Declared after the registry: unloaded (and unregistered) before it goes away.
  fe::PluginLoader loader(registry);
  for (const std::string& path : args->plugins) {
    const fe::Result<fe::PluginInfo> plugin = loader.load(path);
    if (!plugin.ok()) {
      return input_error(plugin.status().to_string());
    }
  }
#else
  if (!args->plugins.empty()) {
    return usage_error("--plugin: this build has no dynamic plugin support (FE_WITH_PLUGINS=OFF)");
  }
#endif
#ifdef FE_CLI_WITH_PROCESS_PLUGINS
  ProcessPlugins process(registry, *args);
  if (const int loaded = process.load(); loaded != kOk) {
    return loaded;
  }
  const EngineReady process_ready = process.ready();
  const auto process_result = [&process](int code) { return process.result(code); };
#else
  if (!args->process_plugins.empty() || !args->option("--plugin-host").empty()) {
    return usage_error(
        "--process-plugin: this build has no process plugin support "
        "(FE_WITH_PROCESS_PLUGINS=OFF)");
  }
  const EngineReady process_ready;
  const auto process_result = [](int code) { return code; };
#endif
  // The remote peers of --profile serve node types the documents use: connected before any
  // document is loaded.
#ifdef FE_CLI_WITH_REMOTE
  RemotePeers remote(registry, *args);
  const int connected = remote.connect();
  const PeerConnector peers = remote.connector();
  // In the order of the other commands: process plugins, then remote peers.
  const EngineReady ready = both(process_ready, remote.ready());
  const auto engine_result = [&](int code) { return process_result(remote.result(code)); };
#else
  const int connected = connect_peers(*args);
  const PeerConnector peers;
  const EngineReady ready = process_ready;
  const auto engine_result = process_result;
#endif
  if (connected != kOk) {
    return connected;
  }
  if (const std::optional<int> code = run_document_command(*args, registry)) {
    return *code;
  }
  if (command == "run") {
    return engine_result(cmd_run(*args, registry, peers, ready));
  }
  if (command == "types") {
    return cmd_types(*args, registry);
  }
  if (command == "control") {
    return engine_result(cmd_control(*args, registry, peers, ready));
  }
#ifdef FE_CLI_RECORDING
  if (command == "recording") {
    return cmd_recording(*args);
  }
  if (command == "replay") {
    return cmd_replay(*args, registry);
  }
  if (command == "repro") {
    return cmd_repro(*args, registry);
  }
#else
  if (command == "replay" || command == "repro") {
    return usage_error("this flowengine was built without recording (FE_WITH_RECORDING=OFF)");
  }
#endif
  if (command == "capabilities") {
    return cmd_capabilities(*args);
  }
  return usage_error("unknown command '" + command + "'");
}

}  // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): an allocation failure may terminate the tool.
int main(int argc, char** argv) {
  return run(argc, argv);
}
