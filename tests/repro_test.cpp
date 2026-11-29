// Minimal repro bundles (flowengine/control/repro.h; FR-DEBUG-007): a node fails on one
// packet, a bundle is made from the recording, and the bundle reproduces the same failure in
// the Node Test Harness. Also the bundle's contents, the selection of context packets, the
// configuration layers, every refusal, and the Control API entry point (debug.repro).
#include "flowengine/control/repro.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <memory>
#include <sstream>
#include <string>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/control/commands.h"
#include "flowengine/control/control.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "control_support.h"
#include "doctest/doctest.h"
#include "engine_support.h"
#include "platform/process.h"
#include "recording/format.h"
#include "recording_support.h"
#include "run_support.h"
#include "stream_support.h"
#include "test_support.h"

namespace {

namespace fs = std::filesystem;
namespace rec = fe::recording;
using fe::StatusCode;
using fe::control::ReproRequest;
using fe::text::JsonValue;

constexpr std::size_t kPayloadBytes = 8;
constexpr std::uint64_t kPackets = 6;
// The failing node fails on the packet whose "value" is the threshold (packet 103).
constexpr std::int64_t kThreshold = 3;
constexpr const char* kSecretToken = "tok-5e1f0a77c2";

// "r.fail_on": forwards its input; fails with InvalidArgument on the packet whose metadata
// "value" equals parameter "threshold", naming how many packets it saw before (so only the
// same history reproduces the same message) and the payload size. Parameter "token" is a plain
// string the bundle must redact. `broken` false: a fixed version that never fails.
class FailOn final : public fe::Node {
 public:
  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d = fe_test::describe("r.fail_on", {"in"}, {"out"});
    fe::ParamSpec threshold;
    threshold.id = "threshold";
    threshold.type = fe::ParamType::Int;
    threshold.default_value = std::int64_t{-1};
    fe::ParamSpec token;
    token.id = "token";
    token.type = fe::ParamType::String;
    token.default_value = std::string();
    d.params = {threshold, token};
    return d;
  }

  explicit FailOn(bool broken) : broken_(broken) {}

  fe::Status configure(const fe::NodeConfig& config) override {
    const std::int64_t* threshold = config.values.get<std::int64_t>("threshold");
    threshold_ = threshold != nullptr ? *threshold : -1;
    return {};
  }
  fe::Status start(fe::LifecycleContext&) override {
    seen_ = 0;
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    const fe::PacketRef& input = ctx.input_ref(0);
    const std::int64_t* value = input->metadata().get<std::int64_t>("value");
    if (broken_ && value != nullptr && *value == threshold_) {
      std::size_t bytes = 0;
      for (std::size_t i = 0; i < input->payload_count(); ++i) {
        bytes += input->payload(i).length();
      }
      return fe::invalid_argument_error("bad value " + std::to_string(*value) + " after " +
                                        std::to_string(seen_) + " packets, payload " +
                                        std::to_string(bytes) + " bytes");
    }
    ++seen_;
    return ctx.emit(0, input);
  }

 private:
  bool broken_;
  std::int64_t threshold_ = -1;
  std::uint64_t seen_ = 0;
};

void register_types(fe::NodeRegistry& registry, const fe::BufferPool& pool, bool broken = true) {
  fe::NodeDescriptor source = fe_test::describe("r.source", {}, {"out"});
  fe_test::NodeHooks emit;
  auto next = std::make_shared<std::uint64_t>(0);
  emit.start = [next](fe::LifecycleContext&) {
    *next = 0;
    return fe::Status();
  };
  emit.process = [next, pool](fe::ProcessContext& ctx) {
    const std::uint64_t n = (*next)++;
    fe::Packet packet = fe_test::seq_packet(n);
    packet.header().packet_id = 100 + n;
    REQUIRE(packet.metadata().set_int("value", static_cast<std::int64_t>(n)).ok());
    REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, kPayloadBytes))).ok());
    const fe::Status status = ctx.emit(0, std::move(packet));
    if (n + 1 >= kPackets) {
      ctx.source_done();
    }
    return status.code() == StatusCode::Cancelled ? fe::Status() : status;
  };
  fe_test::add_type(registry, source, emit);
  fe_test::NodeHooks pass;
  pass.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
  fe_test::add_type(registry, fe_test::describe("r.pass", {"in"}, {"out"}), pass);
  fe_test::add_type(registry, fe_test::describe("r.sink", {"in"}, {}), {});
  REQUIRE(registry
              .register_node(FailOn::descriptor(),
                             [broken] { return std::unique_ptr<fe::Node>(new FailOn(broken)); })
              .ok());
}

constexpr const char* kGraph = R"({
  "schemaVersion": 1, "kind": "flowengine.graph", "name": "chain",
  "nodes": [ {"id": "source", "type": "r.source"}, {"id": "pre", "type": "r.pass"},
             {"id": "work", "type": "r.fail_on", "config": {"threshold": 3, "token": "tok-5e1f0a77c2"}},
             {"id": "sink", "type": "r.sink"} ],
  "edges": [ {"from": "source.out", "to": "pre.in"}, {"from": "pre.out", "to": "work.in"},
             {"from": "work.out", "to": "sink.in"} ]
})";

std::string read_text(const std::string& path) {
  std::ifstream in(path, std::ios::binary);
  std::ostringstream content;
  content << in.rdbuf();
  return content.str();
}

JsonValue read_json(const std::string& path) {
  fe::Result<JsonValue> value = fe::text::parse_json(read_text(path));
  INFO(path << ": " << value.status().to_string());
  REQUIRE(value.ok());
  return std::move(value).value();
}

// Registers the node types and loads kGraph.
fe::GraphRevision chain_graph(fe::NodeRegistry& registry, const fe::BufferPool& pool) {
  register_types(registry, pool);
  fe::text::LoadOptions load;
  load.registry = &registry;
  fe::Result<fe::GraphRevision> graph = fe::text::load_graph(kGraph, load);
  INFO(graph.status().to_string());
  REQUIRE(graph.ok());
  return std::move(graph).value();
}

// A recording of one FiniteBatch run of kGraph ("work" fails on packet 103), with the timeline.
struct Recorded {
  explicit Recorded(rec::RecordLevel level = rec::RecordLevel::FullPayload)
      : pool(fe_test::make_pool(64, 64)), graph(chain_graph(registry, pool)) {
    rec::RecordingPolicy policy;
    policy.limits.max_total_bytes = rec::kUnboundedCapacity;
    policy.directory = recording();
    policy.points = {fe_test::point(rec::PointKind::Run, level),
                     fe_test::point(rec::PointKind::Run, rec::RecordLevel::Timeline)};
    auto recorder = fe_test::make_recorder(policy);
    {
      fe::EngineOptions options;
      options.hooks.packet_tap = recorder->tap();
      const auto engine = fe_test::make_engine(std::move(options));
      REQUIRE(recorder->attach(*engine).ok());
      fe::RunOptions run;
      run.mode = fe::RunMode::FiniteBatch;
      auto instance = std::move(engine->instantiate(graph)).value();
      REQUIRE(instance->start(std::move(run)).ok());
      status = fe_test::wait_result(*instance).status;
      REQUIRE(fe_test::eventually([&] { return recorder->stats().timeline_recorded >= 2; }));
      std::this_thread::sleep_for(std::chrono::milliseconds(50));
    }
    REQUIRE(recorder->stop().ok());
  }

  std::string recording() const { return dir.path() + "/recording"; }
  std::string bundle(const std::string& name = "bundle") const { return dir.path() + "/" + name; }

  fe::Result<fe::control::ReproBundleInfo> create(const ReproRequest& request,
                                                  const std::string& name = "bundle") const {
    return fe::control::create_repro_bundle(recording(), graph, request, bundle(name));
  }

  fe::NodeRegistry registry;
  fe::BufferPool pool;
  fe_test::ScratchDir dir;
  fe::GraphRevision graph;
  fe::Status status;
};

ReproRequest packet(std::uint64_t id) {
  ReproRequest request;
  request.packet_id = id;
  return request;
}

fe::control::ReproRunResult run_bundle(const std::string& directory,
                                       const fe::NodeRegistry& registry) {
  fe::Result<fe::control::ReproRunResult> result =
      fe::control::run_repro_bundle(directory, registry);
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  return std::move(result).value();
}

// Copies recording `from` to `to` as a 1.4 writer would have written it: format 1.4, no Source
// records and no control.repository metadata. The segments lose their summaries, so they are
// read like segments a crash cut short.
void write_as_format_1_4(const std::string& from, const std::string& to) {
  namespace fmt = fe::recording::detail;
  fs::create_directories(to);
  for (const fs::directory_entry& segment : fs::directory_iterator(from)) {
    std::ifstream in(segment.path(), std::ios::binary);
    const std::vector<std::uint8_t> bytes((std::istreambuf_iterator<char>(in)),
                                          std::istreambuf_iterator<char>());
    REQUIRE(bytes.size() > fmt::kFileHeaderBytes + fmt::kFooterBytes);
    std::uint64_t summary = 0;
    std::memcpy(&summary, bytes.data() + bytes.size() - fmt::kFooterBodyBytes, sizeof summary);
    std::vector<std::uint8_t> out(bytes.begin(), bytes.begin() + fmt::kFileHeaderBytes);
    out[10] = 4;  // the minor version
    std::size_t offset = fmt::kFileHeaderBytes;
    while (offset < summary) {
      const auto op = static_cast<fmt::Op>(bytes[offset]);
      std::uint64_t length = 0;
      std::memcpy(&length, bytes.data() + offset + 8, sizeof length);
      const std::uint8_t* start = bytes.data() + offset + fmt::kRecordHeaderBytes;
      std::vector<std::uint8_t> body(start, start + length);
      offset += fmt::kRecordHeaderBytes + length;
      if (op == fmt::Op::Source) {
        continue;
      }
      if (op == fmt::Op::Metadata) {
        fmt::StringPairs metadata;
        fmt::ByteReader reader(body);
        REQUIRE(fmt::decode_metadata(reader, metadata));
        fmt::StringPairs kept;
        for (auto& [key, value] : metadata) {
          if (key == "fe.format") {
            value = "1.4";
          }
          if (key != "control.repository") {
            kept.emplace_back(key, value);
          }
        }
        body = fmt::encode_metadata(kept);
      }
      fmt::append_record(out, op, body);
    }
    std::ofstream(fs::path(to) / segment.path().filename(), std::ios::binary)
        .write(reinterpret_cast<const char*>(out.data()), static_cast<std::streamsize>(out.size()));
  }
}

#ifdef FE_CLI_PATH
// The standard output of the flowengine CLI run with `args`, which must exit with 0.
std::string run_cli(std::vector<std::string> args) {
  fe::platform::SpawnOptions spawn;
  spawn.executable = FE_CLI_PATH;
  spawn.args = std::move(args);
  fe::Result<fe::platform::ChildProcess> cli = fe::platform::ChildProcess::spawn(spawn);
  REQUIRE(cli.ok());
  std::string out;
  std::array<char, 4096> buffer{};
  for (;;) {
    const fe::Result<std::size_t> n = cli->stdout_pipe().read_some(buffer.data(), buffer.size());
    if (!n.ok() || *n == 0) {
      break;
    }
    out.append(buffer.data(), *n);
  }
  // The CLI's stdout is in text mode: \r\n line ends on Windows.
  out.erase(std::remove(out.begin(), out.end(), '\r'), out.end());
  const fe::Result<fe::platform::ExitStatus> exited = cli->wait(-1);
  INFO(out);
  REQUIRE(exited.ok());
  CHECK(exited->code == 0);
  return out;
}
#endif

}  // namespace

TEST_CASE("a bundle of the packet a node failed on reproduces the failure in the harness") {
  const Recorded r;
  REQUIRE(r.status.code() == StatusCode::InvalidArgument);
  CHECK(r.status.message().find("bad value 3 after 3 packets, payload 8 bytes") !=
        std::string::npos);

  // The node is not named: the recording's error names it.
  fe::Result<fe::control::ReproBundleInfo> info = r.create(packet(103));
  INFO(info.status().to_string());
  REQUIRE(info.ok());
  CHECK(info->node == "work");
  CHECK(info->type_id == "r.fail_on");
  CHECK(info->port == "in");
  CHECK(info->packet.packet_id == 103);
  CHECK(info->packet.sequence == 3);
  CHECK(info->inputs.at("in") == 4);  // packets 0..2 before it, and the problem packet
  CHECK(info->expected.code() == StatusCode::InvalidArgument);
  CHECK(info->expected.message() == "process failed: bad value 3 after 3 packets, payload 8 bytes");

  const fe::control::ReproRunResult result = run_bundle(r.bundle(), r.registry);
  INFO(result.status.to_string());
  CHECK(result.reproduced);
  CHECK(result.status.code() == StatusCode::InvalidArgument);
  CHECK(result.status.message().find("bad value 3 after 3 packets, payload 8 bytes") !=
        std::string::npos);
  CHECK(result.inputs.at("in") == 4);

  // A fixed release of the node type does not reproduce it.
  fe::NodeRegistry fixed;
  register_types(fixed, r.pool, false);
  const fe::control::ReproRunResult after_fix = run_bundle(r.bundle(), fixed);
  CHECK_FALSE(after_fix.reproduced);
  CHECK(after_fix.status.ok());
  CHECK(after_fix.outputs.at("out") == 4);
}

TEST_CASE("a bundle holds the node alone, its redacted config, a recording subset and a script") {
  const Recorded r;
  REQUIRE(r.create(packet(103)).ok());
  CHECK(fs::exists(r.bundle() + "/repro.json"));

  const JsonValue graph = read_json(r.bundle() + "/graph.json");
  CHECK(graph.find("kind")->as_string() == "flowengine.graph");
  REQUIRE(graph.find("nodes")->size() == 1);
  const JsonValue& node = graph.find("nodes")->items()[0];
  CHECK(node.find("id")->as_string() == "work");
  CHECK(node.find("config")->find("threshold")->as_int() == kThreshold);
  CHECK(node.find("config")->find("token")->as_string() == "[REDACTED]");
  CHECK(read_text(r.bundle() + "/graph.json").find(kSecretToken) == std::string::npos);
  CHECK(graph.find("inputs")->items()[0].find("to")->as_string() == "work.in");
  CHECK(graph.find("outputs")->items()[0].find("from")->as_string() == "work.out");
  CHECK(graph.find("edges") == nullptr);

  const JsonValue script = read_json(r.bundle() + "/repro.json");
  CHECK(script.find("kind")->as_string() == "flowengine.repro");
  CHECK(script.find("schemaVersion")->as_int() == 1);
  CHECK(script.find("node")->as_string() == "work");
  CHECK(script.find("type")->as_string() == "r.fail_on");
  CHECK(script.find("version")->as_string() == "1.0.0");
  CHECK(script.find("problem")->find("packetId")->as_uint() == 103);
  CHECK(script.find("problem")->find("entrySequence")->as_uint() == 4);
  CHECK(script.find("expected")->find("code")->as_string() == "InvalidArgument");
  CHECK(script.find("source")->find("graph")->as_string() == "chain");

  const auto reader = fe_test::open_recording(r.bundle() + "/recording");
  CHECK(reader->info().format_minor == rec::kFormatMinor);
  CHECK(reader->info().metadata_value("fe.repro.node") == "work");
  CHECK(!reader->info().metadata_value("fe.repro.source").empty());
  const std::vector<rec::RecordedPacket> packets =
      fe_test::data_packets(fe_test::read_entries(*reader));
  REQUIRE(packets.size() == 4);
  for (std::size_t i = 0; i < packets.size(); ++i) {
    CHECK(packets[i].packet->header().packet_id == 100 + i);
    CHECK(packets[i].packet->payload_count() == 1);
    CHECK(packets[i].packet->payload(0).length() == kPayloadBytes);
  }
  CHECK(reader->info().channels.size() == 1);
  CHECK(reader->info().channels[0].edge == "pre.out->work.in");
}

TEST_CASE("bundles select their packet by ID or sequence and keep a bounded history") {
  const Recorded r;
  ReproRequest request;
  request.sequence = 3;
  request.node = "work";
  request.history = 1;
  fe::Result<fe::control::ReproBundleInfo> info = r.create(request, "short");
  REQUIRE(info.ok());
  CHECK(info->packet.packet_id == 103);
  CHECK(info->inputs.at("in") == 2);
  // With one packet of history the node's message differs: not reproduced.
  const fe::control::ReproRunResult result = run_bundle(r.bundle("short"), r.registry);
  CHECK(result.status.code() == StatusCode::InvalidArgument);
  CHECK(result.status.message().find("after 1 packets") != std::string::npos);
  CHECK_FALSE(result.reproduced);

  // Another node: "pre" saw packet 103 and did not fail, so the bundle expects success.
  ReproRequest pre = packet(103);
  pre.node = "pre";
  info = r.create(pre, "pre");
  REQUIRE(info.ok());
  CHECK(info->node == "pre");
  CHECK(info->expected.ok());
  CHECK(info->inputs.at("in") == 4);
  CHECK(run_bundle(r.bundle("pre"), r.registry).reproduced);
}

TEST_CASE("the bundle carries the node's Deployment and Run Config layers to the harness") {
  const Recorded r;
  ReproRequest request = packet(103);
  request.run_config["work"].set("threshold", std::int64_t{2});
  request.run_config["sink"].set("ignored", std::int64_t{1});
  REQUIRE(r.create(request).ok());
  const JsonValue script = read_json(r.bundle() + "/repro.json");
  CHECK(script.find("runConfig")->find("threshold")->as_int() == 2);
  CHECK(script.find("runConfig")->find("ignored") == nullptr);
  // The Run Config layer wins over the graph's threshold: the node now fails on packet 102.
  const fe::control::ReproRunResult result = run_bundle(r.bundle(), r.registry);
  CHECK(result.status.message().find("bad value 2 after 2 packets") != std::string::npos);
  CHECK_FALSE(result.reproduced);
}

TEST_CASE("bad bundle requests are refused with a clear status") {
  const Recorded r;
  CHECK(r.create(ReproRequest{}).status().code() == StatusCode::InvalidArgument);
  CHECK(r.create(packet(999)).status().code() == StatusCode::NotFound);
  ReproRequest unknown = packet(103);
  unknown.node = "nope";
  CHECK(r.create(unknown).status().code() == StatusCode::NotFound);
  ReproRequest source = packet(103);
  source.node = "source";
  CHECK(r.create(source).status().code() == StatusCode::InvalidArgument);
  fs::create_directories(r.bundle("taken"));
  CHECK(r.create(packet(103), "taken").status().code() == StatusCode::AlreadyExists);
  CHECK(fe::control::create_repro_bundle(r.dir.path() + "/missing", r.graph, packet(103),
                                         r.bundle("x"))
            .status()
            .code() == StatusCode::NotFound);
  CHECK_FALSE(fs::exists(r.bundle("x")));
  CHECK(fe::control::run_repro_bundle(r.bundle("missing"), r.registry).status().code() ==
        StatusCode::NotFound);

  // Packets recorded without their payloads are refused unless allowed.
  const Recorded partial(rec::RecordLevel::HeaderMetadata);
  const fe::Status refused = partial.create(packet(103)).status();
  CHECK(refused.code() == StatusCode::InvalidArgument);
  CHECK(refused.message().find("HeaderMetadata") != std::string::npos);
  CHECK_FALSE(fs::exists(partial.bundle()));
  ReproRequest allowed = packet(103);
  allowed.allow_partial_packets = true;
  REQUIRE(partial.create(allowed).ok());
  // Without payloads the node's message differs.
  CHECK_FALSE(run_bundle(partial.bundle(), partial.registry).reproduced);
}

TEST_CASE("debug.repro writes a redacted bundle under the recording root, audited as Export") {
  fe::NodeRegistry registry;
  const fe::BufferPool pool = fe_test::make_pool(64, 64);
  register_types(registry, pool);
  fe_test::ScratchDir dir;
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.recording_root = dir.path() + "/recordings";
  options.audit_log = dir.path() + "/audit.jsonl";
  auto plane = fe_test::make_control(std::move(options));
  REQUIRE(plane->put_draft(fe_test::kAdmin, fe::text::DocumentKind::Graph, "chain", kGraph).ok());
  REQUIRE(plane->publish(fe_test::kAdmin, fe::text::DocumentKind::Graph, "chain").ok());
  const auto call = [&](const fe::control::Principal& caller, const std::string& command,
                        const std::string& args) {
    fe::Result<JsonValue> parsed = fe::text::parse_json(args);
    REQUIRE(parsed.ok());
    return fe::control::dispatch(*plane, caller, command, *parsed);
  };
  REQUIRE(call(fe_test::kAdmin, "recording.start", R"({"directory": "run", "level": "payload",
                    "policy": {"limits": {"maxTotalBytes": "unbounded"}}})")
              .ok());
  fe::Result<JsonValue> created =
      call(fe_test::kAdmin, "deployments.create", R"({"graph": "chain"})");
  REQUIRE(created.ok());
  const std::string id = std::to_string(created->find("id")->as_uint());
  REQUIRE(
      call(fe_test::kAdmin, "deployments.start", R"({"id": )" + id + R"(, "mode": "FiniteBatch"})")
          .ok());
  REQUIRE(fe_test::eventually([&] {
    const fe::Result<fe::control::DeploymentInfo> deployment =
        plane->deployment(fe_test::kAdmin, std::stoull(id));
    return deployment.ok() && deployment->progress.state == fe::RunState::Failed;
  }));
  std::this_thread::sleep_for(std::chrono::milliseconds(50));
  // The active recording is refused: its last chunk may not be written yet.
  CHECK(call(fe_test::kAdmin, "debug.repro", R"({"recording": "run", "packetId": 103,
                                                  "directory": "early"})")
            .status()
            .code() == StatusCode::FailedPrecondition);
  REQUIRE(call(fe_test::kAdmin, "recording.stop", "{}").ok());

  const fe::control::Principal debugger = fe_test::as(fe::control::Role::Debug);
  const std::string request = R"({"recording": "run", "packetId": 103, "directory": )";
  CHECK(call(fe_test::as(fe::control::Role::Operate), "debug.repro", request + R"("b"})")
            .status()
            .code() == StatusCode::PermissionDenied);
  CHECK(call(debugger, "debug.repro", request + R"("../escape"})").status().code() ==
        StatusCode::InvalidArgument);
  CHECK(call(debugger, "debug.repro", request + R"("b", "history": 1000000000})").status().code() ==
        StatusCode::InvalidArgument);
  const fe::Result<JsonValue> bundle = call(debugger, "debug.repro", request + R"("bundle"})");
  INFO(bundle.status().to_string());
  REQUIRE(bundle.ok());
  CHECK(bundle->find("directory")->as_string() == "bundle");
  CHECK(bundle->find("node")->as_string() == "work");
  CHECK(bundle->find("inputs")->find("in")->as_uint() == 4);
  CHECK(bundle->find("expected")->find("code")->as_string() == "InvalidArgument");
  const std::string path = dir.path() + "/recordings/bundle";
  CHECK(run_bundle(path, registry).reproduced);
  const fe::Status exists = call(debugger, "debug.repro", request + R"("bundle"})").status();
  CHECK(exists.code() == StatusCode::AlreadyExists);
  // Named under the recording root, never by its path under the data directory.
  CHECK(exists.message().find("'bundle'") != std::string::npos);
  CHECK(exists.message().find(dir.path()) == std::string::npos);
  CHECK(run_bundle(path, registry).reproduced);  // the first bundle is untouched
  CHECK(read_text(path + "/graph.json").find(kSecretToken) == std::string::npos);

  bool audited = false;
  std::ifstream audit(dir.path() + "/audit.jsonl");
  for (std::string line; std::getline(audit, line);) {
    const JsonValue record = std::move(fe::text::parse_json(line)).value();
    if (record.find("action")->as_string() == "debug.repro" &&
        record.find("outcome")->as_string() == "Ok") {
      audited = true;
      CHECK(record.find("class")->as_string() == "Export");
      CHECK(record.find("detail")->as_string().find("node work") != std::string::npos);
    }
  }
  CHECK(audited);
}

TEST_CASE("debug.repro carries the Deployment and Run Config layers the caller names") {
  fe::NodeRegistry registry;
  const fe::BufferPool pool = fe_test::make_pool(64, 64);
  register_types(registry, pool);
  fe_test::ScratchDir dir;
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.recording_root = dir.path() + "/recordings";
  auto plane = fe_test::make_control(std::move(options));
  using fe::text::DocumentKind;
  // The Run Config layer (threshold 2) wins over the profile's (5) and the graph's (3).
  const std::vector<std::tuple<DocumentKind, std::string, std::string>> documents = {
      {DocumentKind::Graph, "chain", kGraph},
      {DocumentKind::Deployment, "lab",
       R"({"schemaVersion": 1, "kind": "flowengine.deployment",
           "params": {"work": {"threshold": 5}}})"},
      {DocumentKind::RunConfig, "two",
       R"({"schemaVersion": 1, "kind": "flowengine.runconfig",
           "params": {"work": {"threshold": 2}}})"}};
  for (const auto& [kind, name, json] : documents) {
    REQUIRE(plane->put_draft(fe_test::kAdmin, kind, name, json).ok());
    const fe::Result<std::uint64_t> published = plane->publish(fe_test::kAdmin, kind, name);
    INFO(published.status().to_string());
    REQUIRE(published.ok());
  }
  const auto call = [&](const std::string& command, const std::string& args) {
    fe::Result<JsonValue> parsed = fe::text::parse_json(args);
    REQUIRE(parsed.ok());
    return fe::control::dispatch(*plane, fe_test::kAdmin, command, *parsed);
  };
  REQUIRE(call("recording.start", R"({"directory": "run", "level": "payload",
                    "policy": {"limits": {"maxTotalBytes": "unbounded"}}})")
              .ok());
  const fe::Result<JsonValue> created =
      call("deployments.create", R"({"graph": "chain", "profile": "lab", "runConfig": "two"})");
  REQUIRE(created.ok());
  const std::uint64_t id = created->find("id")->as_uint();
  REQUIRE(
      call("deployments.start", R"({"id": )" + std::to_string(id) + R"(, "mode": "FiniteBatch"})")
          .ok());
  REQUIRE(fe_test::eventually([&] {
    const fe::Result<fe::control::DeploymentInfo> deployment =
        plane->deployment(fe_test::kAdmin, id);
    return deployment.ok() && deployment->progress.state == fe::RunState::Failed;
  }));
  REQUIRE(call("recording.stop", "{}").ok());

  const fe::Result<JsonValue> bundle =
      call("debug.repro", R"({"recording": "run", "packetId": 102, "directory": "bundle",
                             "profile": "lab", "runConfig": "two"})");
  INFO(bundle.status().to_string());
  REQUIRE(bundle.ok());
  const std::string path = dir.path() + "/recordings/bundle";
  const JsonValue script = read_json(path + "/repro.json");
  CHECK(script.find("deployment")->find("threshold")->as_int() == 5);
  CHECK(script.find("runConfig")->find("threshold")->as_int() == 2);
  const fe::control::ReproRunResult result = run_bundle(path, registry);
  CHECK(result.status.message().find("bad value 2 after 2 packets") != std::string::npos);
  CHECK(result.reproduced);
  // A document that does not exist is named.
  CHECK(call("debug.repro", R"({"recording": "run", "packetId": 102, "directory": "other",
                               "profile": "missing"})")
            .status()
            .code() == StatusCode::NotFound);
}

TEST_CASE("debug.repro takes the graph revision the recording was made with by default") {
  fe::NodeRegistry registry;
  const fe::BufferPool pool = fe_test::make_pool(64, 64);
  register_types(registry, pool);
  fe_test::ScratchDir dir;
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.recording_root = dir.path() + "/recordings";
  options.repository_directory = dir.path() + "/repository";
  auto plane = fe_test::make_control(options);
  using fe::text::DocumentKind;
  const auto publish = [&](fe::control::ControlPlane& target, const std::string& json) {
    REQUIRE(target.put_draft(fe_test::kAdmin, DocumentKind::Graph, "chain", json).ok());
    const fe::Result<std::uint64_t> published =
        target.publish(fe_test::kAdmin, DocumentKind::Graph, "chain");
    REQUIRE(published.ok());
    return *published;
  };
  const auto call = [&](fe::control::ControlPlane& target, const std::string& command,
                        const std::string& args) {
    fe::Result<JsonValue> parsed = fe::text::parse_json(args);
    REQUIRE(parsed.ok());
    return fe::control::dispatch(target, fe_test::kAdmin, command, *parsed);
  };
  const auto threshold = [&](const std::string& bundle) {
    const JsonValue graph = read_json(dir.path() + "/recordings/" + bundle + "/graph.json");
    return graph.find("nodes")->items()[0].find("config")->find("threshold")->as_int();
  };
  REQUIRE(publish(*plane, kGraph) == 1);
  REQUIRE(call(*plane, "recording.start", R"({"directory": "run", "level": "payload",
                    "policy": {"limits": {"maxTotalBytes": "unbounded"}}})")
              .ok());
  const fe::Result<JsonValue> created = call(*plane, "deployments.create", R"({"graph": "chain"})");
  REQUIRE(created.ok());
  const std::uint64_t id = created->find("id")->as_uint();
  REQUIRE(call(*plane, "deployments.start",
               R"({"id": )" + std::to_string(id) + R"(, "mode": "FiniteBatch"})")
              .ok());
  REQUIRE(fe_test::eventually([&] {
    const fe::Result<fe::control::DeploymentInfo> deployment =
        plane->deployment(fe_test::kAdmin, id);
    return deployment.ok() && deployment->progress.state == fe::RunState::Failed;
  }));
  REQUIRE(call(*plane, "recording.stop", "{}").ok());

  // The recording (format 1.5) names the repository revision its graph was loaded from.
  {
    const auto reader = fe_test::open_recording(dir.path() + "/recordings/run");
    const rec::RecordingInfo& info = reader->info();
    CHECK(!info.metadata_value("control.repository").empty());
    REQUIRE(info.sources.size() == 1);
    CHECK(info.sources[0].graph == "chain");
    CHECK(info.sources[0].source_revision == 1);
    REQUIRE(info.graphs.size() == 1);
    CHECK(info.sources[0].graph_revision == info.graphs[0].revision);
  }
  // The same recording as a 1.4 writer wrote it: no Source records, no repository.
  write_as_format_1_4(dir.path() + "/recordings/run", dir.path() + "/recordings/run-1-4");
  // The recording's header shows the Source records as recorded (none in the 1.4 copy), in the
  // Control API and in flowengine recording info.
  {
    const auto reader = fe_test::open_recording(dir.path() + "/recordings/run");
    const rec::RecordedGraphSource& recorded = reader->info().sources.at(0);
    const fe::Result<JsonValue> page =
        call(*plane, "recording.timeline", R"({"recording": "run", "limit": 1})");
    REQUIRE(page.ok());
    const JsonValue& sources = *page->find("recording")->find("sources");
    REQUIRE(sources.size() == 1);
    const JsonValue& source = sources.items()[0];
    CHECK(source.find("graph")->as_string() == "chain");
    CHECK(source.find("revision")->as_uint() == recorded.graph_revision);
    CHECK(source.find("sourceRevision")->as_uint() == 1);
    CHECK(source.find("membershipEpoch")->as_uint() == recorded.membership_epoch);
    const fe::Result<JsonValue> old_page =
        call(*plane, "recording.timeline", R"({"recording": "run-1-4", "limit": 1})");
    REQUIRE(old_page.ok());
    CHECK(old_page->find("recording")->find("sources")->size() == 0);
#ifdef FE_CLI_PATH
    const std::string text = run_cli({"recording", "info", dir.path() + "/recordings/run"});
    CHECK(text.find("source: chain@" + std::to_string(recorded.graph_revision) +
                    " from revision 1 epoch " + std::to_string(recorded.membership_epoch) + "\n") !=
          std::string::npos);
    const fe::Result<JsonValue> json = fe::text::parse_json(
        run_cli({"recording", "info", dir.path() + "/recordings/run", "--format", "json"}));
    REQUIRE(json.ok());
    REQUIRE(json->find("sources")->size() == 1);
    const JsonValue& listed = json->find("sources")->items()[0];
    CHECK(listed.find("graph")->as_string() == "chain");
    CHECK(listed.find("revision")->as_uint() == recorded.graph_revision);
    CHECK(listed.find("sourceRevision")->as_uint() == 1);
    CHECK(listed.find("membershipEpoch")->as_uint() == recorded.membership_epoch);
    CHECK(run_cli({"recording", "info", dir.path() + "/recordings/run-1-4"}).find("source: ") ==
          std::string::npos);
#endif
  }

  // Republished after the recording: revision 2 changes the node's threshold.
  std::string changed = kGraph;
  const std::string option = R"("threshold": 3)";
  changed.replace(changed.find(option), option.size(), R"("threshold": 4)");
  REQUIRE(publish(*plane, changed) == 2);
  const std::string request = R"({"recording": "run", "packetId": 103, "directory": )";
  fe::Result<JsonValue> bundle = call(*plane, "debug.repro", request + R"("recorded"})");
  INFO(bundle.status().to_string());
  REQUIRE(bundle.ok());
  CHECK(threshold("recorded") == 3);
  // A revision named explicitly is used as named.
  bundle = call(*plane, "debug.repro", request + R"("named", "revision": 2})");
  REQUIRE(bundle.ok());
  CHECK(threshold("named") == 4);
  // A 1.4 recording this plane made: the revisions its deployments ran.
  const std::string old_request = R"({"recording": "run-1-4", "packetId": 103, "directory": )";
  bundle = call(*plane, "debug.repro", old_request + R"("old"})");
  INFO(bundle.status().to_string());
  REQUIRE(bundle.ok());
  CHECK(threshold("old") == 3);

  // A restart over the same data directory: the recording still names the revision it ran.
  plane.reset();
  auto restarted = fe_test::make_control(options);
  bundle = call(*restarted, "debug.repro", request + R"("restarted"})");
  INFO(bundle.status().to_string());
  REQUIRE(bundle.ok());
  CHECK(threshold("restarted") == 3);
  // A 1.4 recording made before the restart cannot tell: its graph revision numbers are the
  // recording process's.
  fe::Result<JsonValue> refused = call(*restarted, "debug.repro", old_request + R"("unknown"})");
  INFO(refused.status().to_string());
  CHECK(refused.status().code() == StatusCode::FailedPrecondition);
  CHECK(refused.status().message().find("\"revision\"") != std::string::npos);
  CHECK(call(*restarted, "debug.repro", old_request + R"("explicit", "revision": 1})").ok());
  CHECK(threshold("explicit") == 3);
  restarted.reset();

  // Another repository (another data directory) refuses the recording: its revisions are not
  // the ones the recording names.
  options.repository_directory = dir.path() + "/elsewhere";
  auto foreign = fe_test::make_control(options);
  publish(*foreign, kGraph);
  refused = call(*foreign, "debug.repro", request + R"("foreign"})");
  INFO(refused.status().to_string());
  CHECK(refused.status().code() == StatusCode::FailedPrecondition);
  CHECK(refused.status().message().find("this repository") != std::string::npos);
  CHECK(call(*foreign, "debug.repro", request + R"("foreign-explicit", "revision": 1})").ok());
  CHECK(threshold("foreign-explicit") == 3);
}
