// Gateway identity and per-resource authorization of the Control API (FR-SEC-001/002, E14):
// trusted gateway addresses (IPv4, IPv6, CIDR), header validation, the mapping of users and
// groups to grants, the resource each command checks, list filtering, the NotFound /
// PermissionDenied rule, Record and Debug as separate permissions, and their audit records.
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <functional>
#include <memory>
#include <set>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/control/commands.h"
#include "flowengine/control/control.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"
#include "flowengine/text/json.h"

#include "control/control_core.h"
#include "control_support.h"
#include "doctest/doctest.h"

namespace {

namespace fs = std::filesystem;
using fe::StatusCode;
using fe::control::GatewayVerdict;
using fe::control::Grant;
using fe::control::Permission;
using fe::control::Principal;
using fe::control::ResourceKind;
using fe::control::ResourcePattern;
using fe::text::JsonValue;
using fe_test::kAdmin;
using Headers = std::vector<std::pair<std::string, std::string>>;

class TempDir {
 public:
  explicit TempDir(const std::string& name) {
    path_ =
        fs::temp_directory_path() /
        (name + "-" + std::to_string(std::chrono::steady_clock::now().time_since_epoch().count()));
    fs::create_directories(path_);
  }
  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;
  TempDir(TempDir&&) = delete;
  TempDir& operator=(TempDir&&) = delete;
  ~TempDir() {
    std::error_code ignored;
    fs::remove_all(path_, ignored);
  }
  std::string file(const std::string& name) const { return (path_ / name).string(); }

 private:
  fs::path path_;
};

JsonValue parse(const std::string& json) {
  fe::Result<JsonValue> value = fe::text::parse_json(json);
  REQUIRE(value.ok());
  return std::move(value).value();
}

fe::Result<JsonValue> run(fe::control::ControlPlane& plane, const Principal& caller,
                          const std::string& command, const std::string& args = "{}") {
  return fe::control::dispatch(plane, caller, command, parse(args));
}

JsonValue call(fe::control::ControlPlane& plane, const Principal& caller,
               const std::string& command, const std::string& args = "{}") {
  fe::Result<JsonValue> result = run(plane, caller, command, args);
  INFO(command << ": " << result.status().to_string());
  REQUIRE(result.ok());
  return std::move(result).value();
}

std::vector<Permission> every_permission() {
  std::vector<Permission> out;
  for (std::size_t p = 0; p < fe::control::kPermissionCount; ++p) {
    out.push_back(static_cast<Permission>(p));
  }
  return out;
}

Grant grant(std::vector<Permission> permissions, std::vector<ResourcePattern> resources = {}) {
  Grant out;
  out.permissions = std::move(permissions);
  out.resources = std::move(resources);
  return out;
}

// A gateway identity with `grants` (as authenticate_gateway() makes one).
Principal scoped(std::string name, std::vector<Grant> grants) {
  Principal out(std::move(name), fe::control::Role::ReadOnly);
  out.grants = std::move(grants);
  out.groups = {"testers"};
  out.gateway = "10.0.0.1:4000";
  return out;
}

std::uint64_t fnv1a(const std::string& text) {
  std::uint64_t hash = 14695981039346656037ULL;
  for (const char c : text) {
    hash ^= static_cast<unsigned char>(c);
    hash *= 1099511628211ULL;
  }
  return hash;
}

std::string hex(std::uint64_t value) {
  constexpr const char* kDigits = "0123456789abcdef";
  std::string out(16, '0');
  for (int i = 15; i >= 0; --i) {
    out[static_cast<std::size_t>(i)] = kDigits[value & 0xFU];
    value >>= 4U;
  }
  return out;
}

std::vector<std::string> names_of(const JsonValue& list, const char* key = "name") {
  std::vector<std::string> out;
  for (const JsonValue& item : list.items()) {
    out.push_back(item.find(key)->as_string());
  }
  return out;
}

std::size_t access_records(fe::control::ControlPlane& plane, const std::string& action) {
  const fe::Result<std::vector<fe::control::AuditRecord>> records = plane.audit(kAdmin, 0, 10'000);
  REQUIRE(records.ok());
  return static_cast<std::size_t>(
      std::count_if(records->begin(), records->end(), [&action](const auto& record) {
        return record.audit_class == fe::control::AuditClass::Access && record.action == action;
      }));
}

// A control plane with graphs "scan" and "counting" and plan "batch" published, deployment 1
// of "scan", a finished Run of "batch", artifact 3 "model" (and 4 "other"), and, when built
// with fe_recording, recording "rec0" of that Run (stopped) and recording "rec1" active.
struct World {
  fe::NodeRegistry registry;
  TempDir dir{"fe-access"};
  std::unique_ptr<fe::control::ControlPlane> plane;
  std::uint64_t deployment = 0;
  std::uint64_t run = 0;
  bool recording = false;

  explicit World(fe::control::GatewayOptions gateway = {}) {
    fe_test::register_control_types(registry);
    const fs::path root = dir.file("artifacts");
    fs::create_directories(root / "run-7" / "main");
    for (const char* name : {"model", "other"}) {
      std::ofstream file(root / "run-7" / "main" / name, std::ios::binary);
      file << name;
    }
    {
      std::ofstream index(root / ".catalog", std::ios::binary);
      index << "flowengine-artifact-catalog 1 next_id=5\n"
            << "id=3 name=model type=acme.model schema=1 run=7 phase=Main storage=File "
               "path=run-7/main/model size=5 fnv="
            << hex(fnv1a("model")) << "\n"
            << "id=4 name=other type=acme.model schema=1 run=7 phase=Main storage=File "
               "path=run-7/main/other size=5 fnv="
            << hex(fnv1a("other")) << "\n";
    }
    fe::control::ControlOptions options = fe_test::control_options(registry);
    options.engine.artifact_directory = root.string();
    options.engine.persist_artifact_catalog = true;
    options.recording_root = dir.file("recordings");
    fs::create_directories(options.recording_root);
    options.audit_log = dir.file("audit.jsonl");
    options.audit_history = 100'000;  // access_records() counts them all
    options.gateway = std::move(gateway);
    plane = fe_test::make_control(std::move(options));
    fe_test::publish_control_documents(*plane);
    deployment =
        call(*plane, kAdmin, "deployments.create", R"({"graph": "scan"})").find("id")->as_uint();
    recording = start_recording("rec0");
    run = call(*plane, kAdmin, "runs.start", R"({"plan": "batch"})").find("id")->as_uint();
    REQUIRE(plane->wait_run(kAdmin, run, 30'000'000'000).ok());
    if (recording) {
      call(*plane, kAdmin, "recording.stop");
      REQUIRE(start_recording("rec1"));
    }
  }
  // Starts recording `name` as the admin; false without fe_recording.
  bool start_recording(const std::string& name) {
    JsonValue start = JsonValue::object();
    start.set("directory", JsonValue::string(name));
    start.set("policy", fe_test::unbounded_recording_policy());
    const fe::Result<JsonValue> started =
        fe::control::dispatch(*plane, kAdmin, "recording.start", start);
    if (!started.ok()) {
      CHECK(started.status().code() == StatusCode::Unimplemented);
    }
    return started.ok();
  }
  std::string id(std::uint64_t value) const { return std::to_string(value); }
};

}  // namespace

// ---- Gateway addresses ----

TEST_CASE("Gateway networks parse IPv4, IPv6 and CIDR blocks and refuse anything else") {
  using fe::control::detail::IpNetwork;
  using fe::control::detail::parse_ip_network;
  using fe::control::detail::peer_in;
  const auto networks = [](std::initializer_list<const char*> texts) {
    std::vector<IpNetwork> out;
    for (const char* text : texts) {
      const fe::Result<IpNetwork> network = parse_ip_network(text);
      INFO(text << ": " << network.status().to_string());
      REQUIRE(network.ok());
      out.push_back(*network);
    }
    return out;
  };
  const std::vector<IpNetwork> v4 = networks({"10.0.0.0/8", "192.168.1.7"});
  CHECK(peer_in("10.200.3.4:5000", v4));
  CHECK(peer_in("192.168.1.7:1", v4));
  CHECK_FALSE(peer_in("192.168.1.8:1", v4));
  CHECK_FALSE(peer_in("11.0.0.1:1", v4));
  // Loopback is not implied.
  CHECK_FALSE(peer_in("127.0.0.1:80", v4));
  // An IPv4 peer seen through a dual-stack socket matches the IPv4 entry.
  CHECK(peer_in("[::ffff:10.1.2.3]:80", v4));
  CHECK(peer_in("[::FFFF:192.168.1.7]:80", v4));

  const std::vector<IpNetwork> v6 = networks({"fd00::/8", "::1", "2001:db8::1:0:0:1/128"});
  CHECK(peer_in("[fd12:3456::1]:443", v6));
  CHECK(peer_in("[::1]:5000", v6));
  CHECK(peer_in("[2001:db8:0:0:1::1]:1", v6));
  CHECK_FALSE(peer_in("[fe80::1]:443", v6));
  CHECK_FALSE(peer_in("[::2]:5000", v6));
  CHECK_FALSE(peer_in("127.0.0.1:5000", v6));
  // Malformed peers are never gateways.
  for (const char* peer : {"", "10.0.0.1", "[fd00::1]", "host:80", "[fd00::1:80", "10.0.0.1:x"}) {
    CAPTURE(peer);
    CHECK_FALSE(peer_in(peer, v4));
    CHECK_FALSE(peer_in(peer, v6));
  }
  CHECK(peer_in("[::]:1", networks({"::/0"})));
  CHECK(peer_in("1.2.3.4:1", networks({"0.0.0.0/0"})));
  CHECK(peer_in("[1:2:3:4:5:6:1.2.3.4]:9", networks({"1:2:3:4:5:6:102:304"})));

  for (const char* bad : {"",
                          "localhost",
                          "gateway.example",
                          "10.0.0.1/8",
                          "10.0.0.0/33",
                          "10.0.0.0/",
                          "10.0.0/8",
                          "010.0.0.1",
                          "10.0.0.256",
                          "fd00::/129",
                          "fd00::1/8",
                          "fe80::1%eth0",
                          ":::1",
                          "1::2::3",
                          "1:2:3:4:5:6:7:8:9",
                          "1:2:3:4:5:6:7",
                          "12345::",
                          "fd00::/08",
                          "[::1]",
                          "10.0.0.0/8 "}) {
    CAPTURE(bad);
    CHECK(parse_ip_network(bad).status().code() == StatusCode::InvalidArgument);
  }
}

TEST_CASE("Gateway configuration parses grants and refuses malformed entries") {
  const fe::Result<fe::control::GatewayOptions> options = fe::control::parse_gateway_options(R"({
    "addresses": ["127.0.0.1", "fd00::/8"],
    "userHeader": "X-Auth-User", "groupsHeader": "X-Auth-Groups",
    "grants": [
      {"user": "alice", "role": "debug"},
      {"group": "line3", "permissions": ["read", "operate"],
       "resources": [{"kind": "Deployment", "name": "line3-*"}, {"kind": "Artifact", "name": "*"}]},
      {"user": "*", "permissions": ["read"], "resources": [{"kind": "Graph", "name": "public"}]}]
  })");
  INFO(options.status().to_string());
  REQUIRE(options.ok());
  CHECK(options->addresses.size() == 2);
  CHECK(options->user_header == "X-Auth-User");
  REQUIRE(options->grants.size() == 3);
  // A role is its permissions: the debug role holds record.
  CHECK(options->grants[0].grant.permissions ==
        std::vector<Permission>{Permission::Read, Permission::Debug, Permission::Record});
  CHECK(options->grants[0].grant.resources.empty());
  CHECK(options->grants[1].group == "line3");
  REQUIRE(options->grants[1].grant.resources.size() == 2);
  CHECK(options->grants[1].grant.resources[0].kind == ResourceKind::Deployment);
  CHECK(options->grants[1].grant.resources[0].name == "line3-*");
  // Defaults.
  const fe::Result<fe::control::GatewayOptions> plain =
      fe::control::parse_gateway_options(R"({"addresses": []})");
  REQUIRE(plain.ok());
  CHECK(plain->user_header == "X-Forwarded-User");
  CHECK(plain->groups_header == "X-Forwarded-Groups");

  for (const char* bad : {
           R"({})",
           R"({"addresses": "127.0.0.1"})",
           R"({"addresses": ["localhost"]})",
           R"({"addresses": [], "extra": 1})",
           R"({"addresses": [], "userHeader": "Authorization"})",
           R"({"addresses": [], "userHeader": "X-A", "groupsHeader": "x-a"})",
           R"({"addresses": [], "userHeader": "bad header"})",
           R"({"addresses": [], "grants": [{"role": "admin"}]})",
           R"({"addresses": [], "grants": [{"user": "a", "group": "b", "role": "admin"}]})",
           R"({"addresses": [], "grants": [{"user": "a"}]})",
           R"({"addresses": [], "grants": [{"user": "a", "role": "admin", "permissions": []}]})",
           R"({"addresses": [], "grants": [{"user": "a", "role": "root"}]})",
           R"({"addresses": [], "grants": [{"user": "a", "permissions": ["recording"]}]})",
           R"({"addresses": [], "grants": [{"user": "a", "permissions": []}]})",
           R"({"addresses": [], "grants": [{"user": "a b", "role": "admin"}]})",
           R"({"addresses": [], "grants": [{"user": "a", "role": "admin", "resources": []}]})",
           R"({"addresses": [], "grants": [{"user": "a", "role": "admin",
               "resources": [{"kind": "Project", "name": "x"}]}]})",
           R"({"addresses": [], "grants": [{"user": "a", "role": "admin",
               "resources": [{"kind": "Graph", "name": "a*b"}]}]})",
           R"({"addresses": [], "grants": [{"user": "a", "role": "admin",
               "resources": [{"kind": "Graph", "name": ""}]}]})",
       }) {
    CAPTURE(bad);
    CHECK(fe::control::parse_gateway_options(bad).status().code() == StatusCode::InvalidArgument);
  }
  // create() refuses invalid options given in code as well.
  fe::NodeRegistry registry;
  fe::control::ControlOptions control = fe_test::control_options(registry);
  control.gateway.addresses = {"10.0.0.1/8"};
  CHECK(fe::control::ControlPlane::create(std::move(control)).status().code() ==
        StatusCode::InvalidArgument);
}

TEST_CASE("authenticate_gateway trusts configured peers only and validates the assertion") {
  fe::control::GatewayOptions gateway = *fe::control::parse_gateway_options(R"({
    "addresses": ["10.0.0.0/8", "fd00::/8"],
    "grants": [
      {"user": "alice", "role": "read-only"},
      {"group": "ops", "permissions": ["operate"],
       "resources": [{"kind": "Deployment", "name": "scan"}]},
      {"group": "auditors", "role": "admin"}]
  })");
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  fe::control::ControlOptions options = fe_test::control_options(registry);
  options.gateway = gateway;
  auto plane = fe_test::make_control(std::move(options));
  fe::control::ControlPlane& p = *plane;
  const auto user = [](const std::string& name) { return Headers{{"x-forwarded-user", name}}; };

  // No identity headers from another peer: the token decides (nothing audited).
  CHECK(p.authenticate_gateway("127.0.0.1:5000", {{"authorization", "Bearer x"}}).verdict ==
        GatewayVerdict::NotGateway);
  CHECK(access_records(p, "authenticate") == 0);
  // Identity headers from another peer: refused and audited, loopback included.
  for (const char* peer : {"127.0.0.1:5000", "[::1]:5000", "11.0.0.1:80", "[fe80::1]:1"}) {
    CAPTURE(peer);
    const fe::control::GatewayAuthentication refused = p.authenticate_gateway(
        peer, Headers{{"x-forwarded-user", "alice"}, {"x-forwarded-groups", "auditors"}});
    CHECK(refused.verdict == GatewayVerdict::Refused);
    CHECK(refused.reason.find("not a trusted gateway") != std::string::npos);
  }
  CHECK(
      p.authenticate_gateway("127.0.0.1:1", Headers{{"x-forwarded-groups", "auditors"}}).verdict ==
      GatewayVerdict::Refused);
  CHECK(access_records(p, "authenticate") == 5);
  {
    const fe::Result<std::vector<fe::control::AuditRecord>> records = p.audit(kAdmin, 0, 100);
    REQUIRE(records.ok());
    const fe::control::AuditRecord& first = records->front();
    CHECK(first.principal == "alice");
    CHECK(first.groups == std::vector<std::string>{"auditors"});
    CHECK(first.gateway == "127.0.0.1:5000");
    CHECK(first.outcome == StatusCode::PermissionDenied);
  }

  // A gateway peer (IPv4 CIDR, IPv6 CIDR): mapped to the union of the matching grants.
  const fe::control::GatewayAuthentication accepted = p.authenticate_gateway(
      "10.1.2.3:443",
      Headers{{"x-forwarded-user", "alice"}, {"x-forwarded-groups", " ops,dev , ops"}});
  REQUIRE(accepted.verdict == GatewayVerdict::Accepted);
  CHECK(accepted.principal.name == "alice");
  CHECK(accepted.principal.gateway == "10.1.2.3:443");
  CHECK(accepted.principal.groups == std::vector<std::string>{"ops", "dev"});
  REQUIRE(accepted.principal.grants.size() == 2);
  CHECK(fe::control::principal_allows(accepted.principal, Permission::Read));
  CHECK(fe::control::principal_allows(accepted.principal, Permission::Operate,
                                      ResourceKind::Deployment, "scan"));
  CHECK_FALSE(fe::control::principal_allows(accepted.principal, Permission::Operate,
                                            ResourceKind::Deployment, "scan2"));
  CHECK_FALSE(fe::control::principal_allows(accepted.principal, Permission::Operate));
  const fe::control::GatewayAuthentication v6 = p.authenticate_gateway(
      "[fd00::9]:443", Headers{{"x-forwarded-user", "bob"}, {"x-forwarded-groups", "auditors"}});
  REQUIRE(v6.verdict == GatewayVerdict::Accepted);
  CHECK(fe::control::principal_allows(v6.principal, Permission::Admin));

  // No user header from a gateway: unauthenticated (a token is not consulted there).
  CHECK(p.authenticate_gateway("10.0.0.1:1", {}).verdict == GatewayVerdict::Unauthenticated);
  CHECK(p.authenticate_gateway("10.0.0.1:1", Headers{{"x-forwarded-groups", "ops"}}).verdict ==
        GatewayVerdict::Unauthenticated);
  CHECK(p.authenticate_gateway("10.0.0.1:1", user("")).verdict == GatewayVerdict::Unauthenticated);
  // Duplicate, oversized and malformed assertions; a user that maps to no grant.
  std::string many;
  for (std::size_t i = 0; i <= fe::control::kMaxIdentityGroups; ++i) {
    many += (i == 0 ? "g" : ",g") + std::to_string(i);
  }
  for (const Headers& bad : {
           Headers{{"x-forwarded-user", "alice"}, {"x-forwarded-user", "alice"}},
           Headers{{"x-forwarded-user", "alice"},
                   {"x-forwarded-groups", "ops"},
                   {"x-forwarded-groups", "auditors"}},
           user(std::string(fe::control::kMaxIdentityName + 1, 'a')),
           user("alice smith"),
           user("alice\tsmith"),
           user("al\"ice"),
           Headers{{"x-forwarded-user", "alice"}, {"x-forwarded-groups", "ops,,dev"}},
           Headers{{"x-forwarded-user", "alice"}, {"x-forwarded-groups", "ops,"}},
           Headers{{"x-forwarded-user", "alice"}, {"x-forwarded-groups", "o p"}},
           Headers{{"x-forwarded-user", "alice"},
                   {"x-forwarded-groups", std::string(fe::control::kMaxIdentityName + 1, 'g')}},
           Headers{{"x-forwarded-user", "alice"}, {"x-forwarded-groups", many}},
           user("mallory"),
       }) {
    CAPTURE(bad.front().second.substr(0, 40));
    CHECK(p.authenticate_gateway("10.0.0.1:1", bad).verdict == GatewayVerdict::Refused);
  }
  // Exactly the limits are accepted.
  CHECK(p.authenticate_gateway("10.0.0.1:1", user(std::string(fe::control::kMaxIdentityName, 'a')))
            .verdict == GatewayVerdict::Refused);  // valid, but maps to no grant
  many = many.substr(0, many.rfind(','));
  CHECK(p.authenticate_gateway("10.0.0.1:1",
                               Headers{{"x-forwarded-user", "alice"}, {"x-forwarded-groups", many}})
            .verdict == GatewayVerdict::Accepted);
}

// ---- Per-resource authorization ----

TEST_CASE("Graph grants: documents by name or prefix; others read as missing") {
  World w;
  fe::control::ControlPlane& p = *w.plane;
  // Read every document whose name starts with "sc", publish "scan" only.
  const Principal alice =
      scoped("alice", {grant({Permission::Read}, {{ResourceKind::Graph, "sc*"}}),
                       grant({Permission::Publish}, {{ResourceKind::Graph, "scan"}})});
  CHECK(names_of(call(p, alice, "documents.list")) == std::vector<std::string>{"scan"});
  call(p, alice, "documents.get", R"({"kind": "graph", "name": "scan"})");
  // Hidden: exactly what a missing document answers.
  const fe::Result<JsonValue> hidden =
      run(p, alice, "documents.get", R"({"kind": "graph", "name": "counting"})");
  const fe::Result<JsonValue> missing =
      run(p, alice, "documents.get", R"({"kind": "graph", "name": "scanner"})");
  CHECK(hidden.status().code() == StatusCode::NotFound);
  CHECK(hidden.status().message() == "no graph 'counting'");
  CHECK(missing.status().code() == StatusCode::NotFound);
  CHECK(run(p, kAdmin, "documents.get", R"({"kind": "graph", "name": "nothing"})")
            .status()
            .message() == "no graph 'nothing'");
  for (const char* command : {"documents.validate", "documents.report", "documents.publish"}) {
    CAPTURE(command);
    CHECK(run(p, alice, command, R"({"kind": "graph", "name": "counting"})").status().code() ==
          StatusCode::NotFound);
  }
  CHECK(
      run(p, alice, "documents.diff", R"({"kind": "runplan", "name": "batch", "from": 1, "to": 1})")
          .status()
          .code() == StatusCode::NotFound);
  // Readable but not publishable: PermissionDenied. Creating a name outside: PermissionDenied.
  call(p, kAdmin, "documents.put",
       R"({"kind": "graph", "name": "scanner", "document": {"schemaVersion": 1,
           "kind": "flowengine.graph", "name": "scanner", "nodes": [], "edges": []}})");
  CHECK(run(p, alice, "documents.publish", R"({"kind": "graph", "name": "scanner"})")
            .status()
            .code() == StatusCode::PermissionDenied);
  CHECK(run(p, alice, "documents.put",
            R"({"kind": "graph", "name": "fresh", "document": {"kind": "flowengine.graph"}})")
            .status()
            .code() == StatusCode::PermissionDenied);
  CHECK(run(p, alice, "documents.put",
            R"({"kind": "graph", "name": "counting", "document": {"kind": "flowengine.graph"}})")
            .status()
            .code() == StatusCode::PermissionDenied);
  call(p, alice, "documents.put",
       R"({"kind": "graph", "name": "scan", "document": )" + std::string(fe_test::kControlGraph) +
           "}");
  call(p, alice, "documents.publish", R"({"kind": "graph", "name": "scan"})");
  // A draft cannot inline a document its author may not read: a Run Plan that references
  // graph "counting" does not resolve it.
  const Principal planner =
      scoped("planner",
             {grant({Permission::Read, Permission::Publish}, {{ResourceKind::Graph, "batch"}})});
  call(p, planner, "documents.put",
       R"({"kind": "runplan", "name": "batch", "document": )" + std::string(fe_test::kControlPlan) +
           "}");
  const fe::Result<JsonValue> inlined =
      run(p, planner, "documents.publish", R"({"kind": "runplan", "name": "batch"})");
  CHECK(inlined.status().code() == StatusCode::NotFound);
  CHECK(inlined.status().message().find("counting") != std::string::npos);
  call(p, kAdmin, "documents.publish", R"({"kind": "runplan", "name": "batch"})");
  // Refusals are audited (Access) with the reason, hidden ones too.
  CHECK(access_records(p, "documents.get") == 1);  // "scanner" is readable: really missing
  CHECK(access_records(p, "documents.put") == 2);
}

TEST_CASE("Deployment grants: deployments by graph, Runs by plan; lists filtered") {
  World w;
  fe::control::ControlPlane& p = *w.plane;
  const std::string target = R"({"id": )" + w.id(w.deployment) + "}";
  const Principal reader =
      scoped("reader", {grant({Permission::Read}, {{ResourceKind::Deployment, "scan"}})});
  const Principal outsider =
      scoped("outsider", {grant(every_permission(), {{ResourceKind::Deployment, "other"}})});
  const Principal operator_ =
      scoped("op", {grant({Permission::Read, Permission::Operate},
                          {{ResourceKind::Deployment, "scan"}, {ResourceKind::Deployment, "b*"}})});

  CHECK(call(p, reader, "deployments.list").items().size() == 1);
  CHECK(call(p, outsider, "deployments.list").items().empty());
  CHECK(call(p, reader, "runs.list").items().empty());
  CHECK(call(p, operator_, "runs.list").items().size() == 1);
  const JsonValue snapshot = call(p, outsider, "snapshot");
  CHECK(snapshot.find("deployments")->items().empty());
  CHECK(snapshot.find("runs")->items().empty());
  call(p, reader, "deployments.get", target);
  // Hidden from the outsider (NotFound, as for an unknown ID), refused to the reader.
  const fe::Result<JsonValue> hidden = run(p, outsider, "deployments.get", target);
  CHECK(hidden.status().code() == StatusCode::NotFound);
  CHECK(hidden.status().message() == "no deployment " + w.id(w.deployment));
  CHECK(run(p, kAdmin, "deployments.get", R"({"id": 99})").status().message() ==
        "no deployment 99");
  CHECK(run(p, outsider, "deployments.start", target).status().code() == StatusCode::NotFound);
  CHECK(run(p, reader, "deployments.start", target).status().code() ==
        StatusCode::PermissionDenied);
  CHECK(run(p, reader, "runs.get", R"({"id": )" + w.id(w.run) + "}").status().code() ==
        StatusCode::NotFound);
  // Its metrics too: a Run the caller cannot read answers as a missing one.
  const fe::Result<JsonValue> hidden_metrics =
      run(p, reader, "runs.metrics", R"({"id": )" + w.id(w.run) + "}");
  CHECK(hidden_metrics.status().code() == StatusCode::NotFound);
  CHECK(hidden_metrics.status().message() == "no run " + w.id(w.run));
  CHECK(run(p, operator_, "runs.metrics", R"({"id": )" + w.id(w.run) + "}").ok());
  // A Run names the graphs of its phases to whoever may read the Run (its events name them
  // too), without read on the graph document.
  const fe::Result<JsonValue> scoped_run =
      run(p, operator_, "runs.get", R"({"id": )" + w.id(w.run) + "}");
  REQUIRE(scoped_run.ok());
  const JsonValue& run_phases = *scoped_run->find("phases");
  REQUIRE(run_phases.size() == 1);
  CHECK(run_phases.items()[0].find("phase")->as_string() == "Main");
  CHECK(run_phases.items()[0].find("graph")->as_string() == "counting");
  CHECK(call(p, operator_, "runs.list").items()[0].find("phases")->size() == 1);
  // Starting a Run or deploying names the resource: outside the grants, PermissionDenied.
  CHECK(run(p, reader, "runs.start", R"({"plan": "batch"})").status().code() ==
        StatusCode::PermissionDenied);
  CHECK(run(p, operator_, "deployments.create", R"({"graph": "scan"})").status().code() ==
        StatusCode::PermissionDenied);
  // Allowed in scope; the Operation sees the caller's permissions on the deployment.
  call(p, operator_, "deployments.start", target);
  const JsonValue op =
      call(p, operator_, "deployments.operation",
           R"({"id": )" + w.id(w.deployment) + R"(, "node": "source", "operation": "reset"})");
  CHECK(op.find("state")->as_string() == "Succeeded");
  CHECK(run(p, operator_, "deployments.operation",
            R"({"id": )" + w.id(w.deployment) + R"(, "node": "source", "operation": "calibrate"})")
            .status()
            .code() == StatusCode::PermissionDenied);
  call(p, operator_, "deployments.stop",
       R"({"id": )" + w.id(w.deployment) + R"(, "mode": "Immediate"})");
  // Events of other deployments are left out.
  const JsonValue events = call(p, outsider, "events.list", R"({"timeoutNs": 0})");
  // Gap markers reach everyone (they tell a client to resynchronize); nothing else does.
  const auto non_gap = [](const JsonValue& list) {
    std::vector<const JsonValue*> out;
    for (const JsonValue& event : list.find("events")->items()) {
      if (event.find("kind")->as_string() != "Gap") {
        out.push_back(&event);
      }
    }
    return out;
  };
  CHECK(non_gap(events).empty());
  CHECK(events.find("lastSequence")->as_uint() > 0);
  const JsonValue visible = call(p, reader, "events.list", R"({"timeoutNs": 0, "limit": 1000})");
  CHECK_FALSE(non_gap(visible).empty());
  for (const JsonValue* event : non_gap(visible)) {
    CHECK(event->find("graph")->as_string() == "scan");
  }
}

TEST_CASE("Starting or rerunning a Run needs read on every graph its plan uses") {
  World w;
  fe::control::ControlPlane& p = *w.plane;
  // "batch" with a Finalize phase too (only Finalize and Cleanup rerun).
  call(p, kAdmin, "documents.put",
       R"({"kind": "runplan", "name": "batch", "document": {"schemaVersion": 1,
           "kind": "flowengine.runplan", "name": "batch", "graphs": [{"file": "counting.json"}],
           "phases": [{"kind": "Main", "graph": "counting", "options": {"mode": "FiniteBatch"}},
                      {"kind": "Finalize", "graph": "counting",
                       "options": {"mode": "FiniteBatch"}}]}})");
  call(p, kAdmin, "documents.publish", R"({"kind": "runplan", "name": "batch"})");
  const auto start_batch = [&p](const Principal& caller) {
    const std::uint64_t id =
        call(p, caller, "runs.start", R"({"plan": "batch"})").find("id")->as_uint();
    REQUIRE(p.wait_run(kAdmin, id, 30'000'000'000).ok());
    return id;
  };
  const auto rerun_args = [](std::uint64_t id) {
    return R"({"run": )" + std::to_string(id) + R"(, "phase": "Finalize"})";
  };
  const std::uint64_t source = start_batch(kAdmin);
  // Operate on Runs of "batch" and read on the plan document, not on graph "counting" that
  // the plan runs (a published plan inlines it).
  const std::vector<Grant> plan_only = {
      grant({Permission::Read, Permission::Operate}, {{ResourceKind::Deployment, "batch"}}),
      grant({Permission::Read}, {{ResourceKind::Graph, "batch"}})};
  const Principal starter = scoped("starter", plan_only);
  // Hidden: what a missing graph answers; audited (Access) with the reason.
  const std::size_t started_before = access_records(p, "runs.start");
  const fe::Result<JsonValue> start = run(p, starter, "runs.start", R"({"plan": "batch"})");
  CHECK(start.status().code() == StatusCode::NotFound);
  CHECK(start.status().message() == "no graph 'counting'");
  CHECK(access_records(p, "runs.start") == started_before + 1);
  const std::size_t rerun_before = access_records(p, "runs.rerun");
  const fe::Result<JsonValue> again = run(p, starter, "runs.rerun", rerun_args(source));
  CHECK(again.status().code() == StatusCode::NotFound);
  CHECK(again.status().message() == "no graph 'counting'");
  CHECK(access_records(p, "runs.rerun") == rerun_before + 1);
  // With read on the graph both pass.
  std::vector<Grant> with_graph = plan_only;
  with_graph.push_back(grant({Permission::Read}, {{ResourceKind::Graph, "counting"}}));
  const Principal reader = scoped("reader", with_graph);
  const std::uint64_t started = start_batch(reader);
  const std::uint64_t rerun =
      call(p, reader, "runs.rerun", rerun_args(started)).find("id")->as_uint();
  REQUIRE(p.wait_run(kAdmin, rerun, 30'000'000'000).ok());
  // Unscoped roles (tokens) and local trust are unchanged: no Access record.
  const std::size_t unscoped_start = access_records(p, "runs.start");
  const std::size_t unscoped_rerun = access_records(p, "runs.rerun");
  for (const Principal& caller : {fe_test::as(fe::control::Role::Operate), kAdmin}) {
    CAPTURE(caller.name);
    call(p, caller, "runs.rerun", rerun_args(start_batch(caller)));
  }
  CHECK(access_records(p, "runs.start") == unscoped_start);
  CHECK(access_records(p, "runs.rerun") == unscoped_rerun);
}

TEST_CASE("Acting on a graph or plan needs read on every subgraph it uses") {
  World w;
  fe::control::ControlPlane& p = *w.plane;
  // Published subgraphs "camsrc", "camaux" and "tally"; graph "rig" uses camsrc twice (once as
  // a device template) and camaux; plan "rigplan" runs graph "tallied", which uses tally.
  const auto subgraph = [](const std::string& name, const std::string& body) {
    return R"({"kind": "subgraph", "name": ")" + name +
           R"(", "document": {"schemaVersion": 1, "kind": "flowengine.subgraph", "name": ")" +
           name + "\", " + body + "}}";
  };
  const std::string source_body =
      R"("nodes": [{"id": "src", "type": "c.source"}, {"id": "sink", "type": "c.sink"}],
         "edges": [{"from": "src.out", "to": "sink.in"}])";
  call(p, kAdmin, "documents.put", subgraph("camsrc", source_body));
  call(p, kAdmin, "documents.put", subgraph("camaux", source_body));
  call(p, kAdmin, "documents.put", subgraph("tally", R"("nodes": [{"id": "sink", "type": "c.sink"}],
                            "inputs": [{"name": "frames", "to": "sink.in"}])"));
  call(p, kAdmin, "documents.put",
       R"({"kind": "graph", "name": "rig", "document": {"schemaVersion": 1,
           "kind": "flowengine.graph", "name": "rig", "nodes": [],
           "instances": [{"id": "a", "subgraph": "camsrc", "version": 1},
                         {"id": "cams", "subgraph": "camsrc", "version": 1,
                          "items": [{"key": "d0"}]},
                         {"id": "c", "subgraph": "camaux", "version": 1}]}})");
  call(p, kAdmin, "documents.put",
       R"({"kind": "graph", "name": "tallied", "document": {"schemaVersion": 1,
           "kind": "flowengine.graph", "name": "tallied", "nodes": [],
           "instances": [{"id": "t", "subgraph": "tally", "version": 1}],
           "inputs": [{"name": "frames", "to": "t.frames"}]}})");
  call(p, kAdmin, "documents.put",
       R"({"kind": "runplan", "name": "rigplan", "document": {"schemaVersion": 1,
           "kind": "flowengine.runplan", "name": "rigplan", "graphs": [{"file": "tallied.json"}],
           "phases": [{"kind": "Main", "graph": "tallied", "options": {"mode": "FiniteBatch"}},
                      {"kind": "Finalize", "graph": "tallied",
                       "options": {"mode": "FiniteBatch"}}]}})");
  for (const char* kind_name : {"subgraph:camsrc", "subgraph:camaux", "subgraph:tally", "graph:rig",
                                "graph:tallied", "runplan:rigplan"}) {
    const std::string spec = kind_name;
    const std::size_t colon = spec.find(':');
    call(p, kAdmin, "documents.publish",
         R"({"kind": ")" + spec.substr(0, colon) + R"(", "name": ")" + spec.substr(colon + 1) +
             "\"}");
  }
  const std::string deployment =
      w.id(call(p, kAdmin, "deployments.create", R"({"graph": "rig"})").find("id")->as_uint());
  call(p, kAdmin, "deployments.start", R"({"id": )" + deployment + "}");
  const auto start_rigplan = [&p](const Principal& caller) {
    const std::uint64_t id =
        call(p, caller, "runs.start", R"({"plan": "rigplan"})").find("id")->as_uint();
    REQUIRE(p.wait_run(kAdmin, id, 30'000'000'000).ok());
    return id;
  };
  const std::string rerun =
      R"({"run": )" + w.id(start_rigplan(kAdmin)) + R"(, "phase": "Finalize"})";
  const std::string dep = R"({"deployment": )" + deployment;
  const std::string id = R"({"id": )" + deployment;

  // Every permission on the deployments, Runs and graph documents, none on the subgraphs.
  const std::vector<Grant> documents_only = {
      grant(every_permission(), {{ResourceKind::Deployment, "rig"},
                                 {ResourceKind::Deployment, "rigplan"},
                                 {ResourceKind::Graph, "rig"},
                                 {ResourceKind::Graph, "rigplan"},
                                 {ResourceKind::Graph, "tallied"},
                                 {ResourceKind::Recording, "rec0"}})};
  const Principal outsider = scoped("outsider", documents_only);
  // Hidden: what a missing subgraph document answers; one Access record with the reason.
  struct Refused {
    const char* command;
    std::string args;
    const char* subgraph;
    bool needs_recording;
  };
  const std::vector<Refused> refused = {
      {"runs.start", R"({"plan": "rigplan"})", "tally", false},
      {"runs.rerun", rerun, "tally", false},
      {"deployments.create", R"({"graph": "rig"})", "camsrc", false},
      {"deployments.cutover", id + R"(, "timeoutNs": 1000000000})", "camsrc", false},
      {"deployments.membership",
       id + R"(, "instance": "cams", "add": [{"key": "d1"}], "timeoutNs": 1000000000})", "camsrc",
       false},
      {"shadow.start", dep + R"(, "graph": {"graph": "rig"}})", "camsrc", true},
      {"replay.compare",
       R"({"recording": "rec0", "base": {"graph": "rig"}, "candidates": [{"graph": "rig"}]})",
       "camsrc", true},
  };
  for (const Refused& row : refused) {
    if (row.needs_recording && !w.recording) {
      continue;
    }
    CAPTURE(row.command);
    const std::size_t before = access_records(p, row.command);
    const fe::Result<JsonValue> result = run(p, outsider, row.command, row.args);
    CHECK(result.status().code() == StatusCode::NotFound);
    CHECK(result.status().message() == "no subgraph '" + std::string(row.subgraph) + "'");
    CHECK(access_records(p, row.command) == before + 1);
  }
  // The same answer as for a subgraph document that does not exist.
  CHECK(run(p, kAdmin, "documents.get", R"({"kind": "subgraph", "name": "nothing"})")
            .status()
            .message() == "no subgraph 'nothing'");
  // Read on one of the graph's subgraphs is not enough: each one is checked.
  std::vector<Grant> one_subgraph = documents_only;
  one_subgraph.push_back(grant({Permission::Read}, {{ResourceKind::Graph, "camsrc"}}));
  const fe::Result<JsonValue> partial =
      run(p, scoped("partial", one_subgraph), "deployments.create", R"({"graph": "rig"})");
  CHECK(partial.status().code() == StatusCode::NotFound);
  CHECK(partial.status().message() == "no subgraph 'camaux'");

  // With read on every subgraph the checks pass: no Access record.
  std::vector<Grant> with_subgraphs = documents_only;
  with_subgraphs.push_back(
      grant({Permission::Read}, {{ResourceKind::Graph, "cam*"}, {ResourceKind::Graph, "tally"}}));
  const Principal reader = scoped("reader", with_subgraphs);
  const auto unchanged = [&p](const std::vector<const char*>& commands,
                              const std::function<void()>& calls) {
    std::vector<std::size_t> before;
    for (const char* command : commands) {
      before.push_back(access_records(p, command));
    }
    calls();
    for (std::size_t i = 0; i < commands.size(); ++i) {
      CAPTURE(commands[i]);
      CHECK(access_records(p, commands[i]) == before[i]);
    }
  };
  const std::vector<const char*> commands = {"runs.start", "runs.rerun", "deployments.create",
                                             "deployments.cutover"};
  const auto act = [&](const Principal& caller) {
    CAPTURE(caller.name);
    const std::uint64_t started = start_rigplan(caller);
    const std::uint64_t again =
        call(p, caller, "runs.rerun",
             R"({"run": )" + std::to_string(started) + R"(, "phase": "Finalize"})")
            .find("id")
            ->as_uint();
    REQUIRE(p.wait_run(kAdmin, again, 30'000'000'000).ok());
    call(p, caller, "deployments.create", R"({"graph": "rig"})");
    call(p, caller, "deployments.cutover", id + R"(, "timeoutNs": 1000000000})");
  };
  unchanged(commands, [&] { act(reader); });
  // Unscoped roles (tokens) and local trust are unchanged: no Access record.
  unchanged(commands, [&] {
    act(fe_test::as(fe::control::Role::Publish));
    act(kAdmin);
  });
}

TEST_CASE("Returned documents leave out the inlined subgraphs and graphs the caller may not read") {
  World w;
  fe::control::ControlPlane& p = *w.plane;
  // Subgraphs "camsrc" (nodes src, sink) and "camaux", whose node IDs all contain "hid" so that
  // any trace of its body shows; version 2 of each adds a node. Graph "rig" uses camsrc (a) and
  // camaux (c, wired to the graph's output); revision 2 moves both to version 2. Plan
  // "rigplan" inlines graph "tallied", which inlines subgraph "tally" (node "hidtally").
  const auto subgraph = [](const std::string& name, const std::string& body) {
    return R"({"kind": "subgraph", "name": ")" + name +
           R"(", "document": {"schemaVersion": 1, "kind": "flowengine.subgraph", "name": ")" +
           name + "\", " + body + "}}";
  };
  const auto publish = [&p](const std::string& kind, const std::string& name) {
    call(p, kAdmin, "documents.publish", R"({"kind": ")" + kind + R"(", "name": ")" + name + "\"}");
  };
  const auto pair_body = [](const std::string& src, const std::string& sink,
                            const std::string& extra) {
    std::string nodes = R"({"id": ")" + src + R"(", "type": "c.source"}, {"id": ")" + sink +
                        R"(", "type": "c.sink"})";
    if (!extra.empty()) {
      nodes += R"(, {"id": ")" + extra + R"(", "type": "c.source"})";
    }
    return R"("nodes": [)" + nodes + R"(], "edges": [{"from": ")" + src + R"(.out", "to": ")" +
           sink + R"(.in"}], "outputs": [{"name": "o", "from": ")" + src + R"(.out"}])";
  };
  for (const bool extra : {false, true}) {
    call(p, kAdmin, "documents.put",
         subgraph("camsrc", pair_body("src", "sink", extra ? "srcextra" : "")));
    call(p, kAdmin, "documents.put",
         subgraph("camaux", pair_body("hidsrc", "hidsink", extra ? "hidextra" : "")));
    publish("subgraph", "camsrc");
    publish("subgraph", "camaux");
  }
  call(p, kAdmin, "documents.put",
       subgraph("tally", R"("nodes": [{"id": "hidtally", "type": "c.sink"}],
                            "inputs": [{"name": "frames", "to": "hidtally.in"}])"));
  publish("subgraph", "tally");
  for (const int version : {1, 2}) {
    const std::string v = std::to_string(version);
    call(p, kAdmin, "documents.put",
         R"({"kind": "graph", "name": "rig", "document": {"schemaVersion": 1,
             "kind": "flowengine.graph", "name": "rig", "nodes": [],
             "instances": [{"id": "a", "subgraph": "camsrc", "version": )" +
             v + R"(}, {"id": "c", "subgraph": "camaux", "version": )" + v + R"(}],
             "outputs": [{"name": "out", "from": "c.o"}]}})");
    publish("graph", "rig");
  }
  call(p, kAdmin, "documents.put",
       R"({"kind": "graph", "name": "tallied", "document": {"schemaVersion": 1,
           "kind": "flowengine.graph", "name": "tallied", "nodes": [],
           "instances": [{"id": "t", "subgraph": "tally", "version": 1}],
           "inputs": [{"name": "frames", "to": "t.frames"}]}})");
  publish("graph", "tallied");
  call(p, kAdmin, "documents.put",
       R"({"kind": "runplan", "name": "rigplan", "document": {"schemaVersion": 1,
           "kind": "flowengine.runplan", "name": "rigplan", "graphs": [{"file": "tallied.json"}],
           "phases": [{"kind": "Main", "graph": "tallied", "options": {"mode": "FiniteBatch"}}]}})");
  publish("runplan", "rigplan");
  // The draft of "rig": its current revision as stored, both subgraphs inlined.
  const fe::Result<std::string> stored =
      p.get_document(kAdmin, fe::text::DocumentKind::Graph, "rig", 0);
  REQUIRE(stored.ok());
  REQUIRE(stored->find("hidsrc") != std::string::npos);
  REQUIRE(p.put_draft(kAdmin, fe::text::DocumentKind::Graph, "rig", *stored).ok());

  const auto text = [](const JsonValue& value) { return fe::text::write_json(value); };
  const std::string get_rig = R"({"kind": "graph", "name": "rig", "revision": 0})";
  const std::string get_plan = R"({"kind": "runplan", "name": "rigplan", "revision": 0})";
  const std::string report_rig = R"({"kind": "graph", "name": "rig", "revision": 2})";
  const std::string report_plan = R"({"kind": "runplan", "name": "rigplan", "revision": 1})";
  const std::string diff_rig = R"({"kind": "graph", "name": "rig", "from": 1, "to": 2})";
  const std::string validate_rig = R"({"kind": "graph", "name": "rig"})";

  // Read on the graphs, the plan and camsrc; none on camaux and tally.
  const Principal partial =
      scoped("partial", {grant({Permission::Read}, {{ResourceKind::Graph, "rig"},
                                                    {ResourceKind::Graph, "rigplan"},
                                                    {ResourceKind::Graph, "tallied"},
                                                    {ResourceKind::Graph, "camsrc"}})});
  const std::vector<std::string> commands = {"documents.get", "documents.report", "documents.diff",
                                             "documents.validate"};
  std::vector<std::size_t> audited;
  for (const std::string& command : commands) {
    audited.push_back(access_records(p, command));
  }
  // documents.get: camaux's body is replaced by the marker; camsrc's and the instances stay.
  const JsonValue got = *call(p, partial, "documents.get", get_rig).find("document");
  INFO(text(got));
  CHECK(text(got).find("hid") == std::string::npos);
  REQUIRE(got.find("subgraphs") != nullptr);
  REQUIRE(got.find("subgraphs")->size() == 2);
  CHECK(got.find("subgraphs")->items()[0] ==
        parse(R"({"schemaVersion": 1, "kind": "flowengine.subgraph", "name": "camaux",
                  "version": 2, "redacted": true})"));
  CHECK(got.find("subgraphs")->items()[1].find("name")->as_string() == "camsrc");
  CHECK(got.find("subgraphs")->items()[1].find("nodes")->size() == 3);
  CHECK(got.find("instances")->size() == 2);
  // The draft the same way.
  const JsonValue draft =
      *call(p, partial, "documents.get", R"({"kind": "graph", "name": "rig", "revision": "draft"})")
           .find("document");
  CHECK(text(draft).find("hid") == std::string::npos);
  CHECK(draft.find("subgraphs")->items()[0] == got.find("subgraphs")->items()[0]);
  // A plan: the inlined graph stays, its subgraph tally is replaced.
  const JsonValue plan = *call(p, partial, "documents.get", get_plan).find("document");
  INFO(text(plan));
  CHECK(text(plan).find("hid") == std::string::npos);
  const JsonValue& tallied = plan.find("graphs")->items()[0];
  CHECK(tallied.find("name")->as_string() == "tallied");
  CHECK(tallied.find("subgraphs")->items()[0] ==
        parse(R"({"schemaVersion": 1, "kind": "flowengine.subgraph", "name": "tally",
                  "version": 1, "redacted": true})"));
  // Without read on the graph a plan inlines, the whole graph is replaced.
  const Principal plan_only =
      scoped("plan-only", {grant({Permission::Read}, {{ResourceKind::Graph, "rigplan"}})});
  const JsonValue bare = *call(p, plan_only, "documents.get", get_plan).find("document");
  INFO(text(bare));
  CHECK(text(bare).find("hid") == std::string::npos);
  CHECK(bare.find("graphs")->items()[0] ==
        parse(R"({"schemaVersion": 1, "kind": "flowengine.graph", "name": "tallied",
                  "redacted": true})"));
  CHECK(bare.find("phases")->items()[0].find("graph")->as_string() == "tallied");
  // documents.diff: what changed inside instance c is one entry; instance a shows.
  const JsonValue diff = call(p, partial, "documents.diff", diff_rig);
  INFO(text(diff));
  CHECK(text(diff).find("hid") == std::string::npos);
  CHECK(text(diff).find("a__srcextra") != std::string::npos);
  std::size_t markers = 0;
  for (const JsonValue& entry : diff.find("entries")->items()) {
    if (entry.find("path")->as_string() == "instances[c]") {
      ++markers;
      CHECK(entry.find("change")->as_string() == "changed");
      CHECK(*entry.find("before") == parse(R"({"redacted": true})"));
      CHECK(*entry.find("after") == parse(R"({"redacted": true})"));
    }
  }
  CHECK(markers == 1);
  // documents.report and documents.validate: camaux and tally do not resolve for this caller,
  // as when its own draft names them; nothing of their bodies shows.
  for (const std::string& args : {report_rig, report_plan}) {
    const JsonValue report = call(p, partial, "documents.report", args);
    INFO(text(report));
    CHECK(text(report).find("hid") == std::string::npos);
    CHECK(text(report).find("has no published version") != std::string::npos);
  }
  const JsonValue validation = call(p, partial, "documents.validate", validate_rig);
  INFO(text(validation));
  CHECK(text(validation).find("hid") == std::string::npos);
  CHECK(!validation.find("ok")->as_bool());
  CHECK(text(validation).find("subgraph 'camaux' has no published version 2") != std::string::npos);
  // A plan graph the caller may not read does not resolve either.
  const JsonValue unread = call(p, plan_only, "documents.report", report_plan);
  INFO(text(unread));
  CHECK(text(unread).find("hid") == std::string::npos);
  CHECK(text(unread).find("no published graph for reference 'tallied'") != std::string::npos);
  // Redaction is no refusal: no Access record.
  for (std::size_t i = 0; i < commands.size(); ++i) {
    CAPTURE(commands[i]);
    CHECK(access_records(p, commands[i]) == audited[i]);
  }
  // diagnostics.export: Debug on every resource is not read on every resource, and the bundle's
  // logs and events are not filtered per resource: refused (audited), even with read on some.
  std::vector<Grant> debugger_grants = {grant({Permission::Debug})};
  debugger_grants.push_back(grant({Permission::Read}, {{ResourceKind::Graph, "rig"},
                                                       {ResourceKind::Graph, "camsrc"},
                                                       {ResourceKind::Deployment, "*"}}));
  const std::size_t exports = access_records(p, "diagnostics.export");
  const fe::Result<JsonValue> refused =
      run(p, scoped("debugger", debugger_grants), "diagnostics.export", "{}");
  CHECK(refused.status().code() == StatusCode::PermissionDenied);
  CHECK(access_records(p, "diagnostics.export") == exports + 1);
  // With read and debug on every resource it holds every document, unredacted.
  const JsonValue bundle =
      call(p, scoped("all", {grant({Permission::Debug}), grant({Permission::Read})}),
           "diagnostics.export");
  CHECK(text(*bundle.find("config")->find("documents")).find("hid") != std::string::npos);

  // Read on every document, an unscoped role, local trust: the whole documents.
  const Principal everything =
      scoped("everything", {grant({Permission::Read}, {{ResourceKind::Graph, "rig"},
                                                       {ResourceKind::Graph, "rigplan"},
                                                       {ResourceKind::Graph, "tallied"},
                                                       {ResourceKind::Graph, "cam*"},
                                                       {ResourceKind::Graph, "tally"}})});
  const auto full_view = [&](const Principal& caller) {
    std::string out;
    for (const std::pair<const char*, std::string>& row :
         {std::pair<const char*, std::string>{"documents.get", get_rig},
          {"documents.get", get_plan},
          {"documents.report", report_rig},
          {"documents.report", report_plan},
          {"documents.diff", diff_rig},
          {"documents.validate", validate_rig}}) {
      out += text(call(p, caller, row.first, row.second)) + "\n";
    }
    return out;
  };
  const std::string admin_view = full_view(kAdmin);
  CHECK(admin_view.find("hidsrc") != std::string::npos);
  CHECK(admin_view.find("hidtally") != std::string::npos);
  CHECK(admin_view.find("redacted") == std::string::npos);
  CHECK(full_view(fe_test::as(fe::control::Role::ReadOnly)) == admin_view);
  CHECK(full_view(everything) == admin_view);
  // Byte for byte the stored text when nothing is left out.
  const std::string spaced =
      "{ \"schemaVersion\":1,  \"kind\": \"flowengine.graph\",\n"
      "\"name\": \"rig\", \"nodes\": [],\n  \"subgraphs\": [ ] }";
  REQUIRE(p.put_draft(kAdmin, fe::text::DocumentKind::Graph, "rig", spaced).ok());
  for (const Principal& caller :
       {kAdmin, fe_test::as(fe::control::Role::ReadOnly), everything, partial}) {
    CAPTURE(caller.name);
    CHECK(*p.get_document(caller, fe::text::DocumentKind::Graph, "rig", fe::control::kDraft) ==
          spaced);
  }
  CHECK(*p.get_document(everything, fe::text::DocumentKind::Graph, "rig", 0) == *stored);
  // A redacted document does not publish: the marker is no subgraph.
  REQUIRE(p.put_draft(kAdmin, fe::text::DocumentKind::Graph, "rig", text(got)).ok());
  CHECK(p.publish(kAdmin, fe::text::DocumentKind::Graph, "rig").status().code() ==
        StatusCode::InvalidArgument);
}

TEST_CASE("Recording and Artifact grants; engine-wide calls need every resource") {
  World w;
  fe::control::ControlPlane& p = *w.plane;
  const Principal artifacts =
      scoped("art", {grant({Permission::Read}, {{ResourceKind::Artifact, "mod*"}}),
                     grant({Permission::Operate}, {{ResourceKind::Artifact, "other"}})});
  CHECK(names_of(*call(p, artifacts, "artifacts.list").find("artifacts")) ==
        std::vector<std::string>{"model"});
  call(p, artifacts, "artifacts.get", R"({"id": 3})");
  const fe::Result<JsonValue> hidden = run(p, artifacts, "artifacts.get", R"({"id": 4})");
  CHECK(hidden.status().code() == StatusCode::NotFound);
  CHECK(hidden.status().message() == "artifact #4 is not in the catalog");
  CHECK(run(p, kAdmin, "artifacts.get", R"({"id": 99})").status().message() ==
        "artifact #99 is not in the catalog");
  CHECK(run(p, artifacts, "artifacts.pin", R"({"id": 3})").status().code() ==
        StatusCode::PermissionDenied);
  CHECK(run(p, artifacts, "artifacts.download", R"({"id": 3})").status().code() ==
        StatusCode::PermissionDenied);
  call(p, artifacts, "artifacts.pin", R"({"id": 4})");  // operate without read
  call(p, artifacts, "artifacts.unpin", R"({"id": 4})");

  if (w.recording) {
    const Principal recorder = scoped("rec", {grant({Permission::Read, Permission::Record},
                                                    {{ResourceKind::Recording, "night-*"}})});
    // The active recording "rec1" is not theirs: status shows none, stop finds none.
    CHECK_FALSE(call(p, recorder, "recording.status").find("active")->as_bool());
    CHECK(call(p, recorder, "recordings.list").items().empty());
    CHECK(names_of(call(p, kAdmin, "recordings.list")) == std::vector<std::string>{"rec0", "rec1"});
    const fe::Result<JsonValue> stop = run(p, recorder, "recording.stop");
    CHECK(stop.status().code() == StatusCode::FailedPrecondition);
    CHECK(stop.status().message() == "no recording is active");
    CHECK(run(p, recorder, "recording.timeline", R"({"recording": "rec1"})").status().message() ==
          "no recording 'rec1'");
    CHECK(run(p, recorder, "recording.timeline").status().message() ==
          "no recording has been made");
    // The admin reaches it (an active recording may not have a segment header yet).
    CHECK(run(p, kAdmin, "recording.timeline", R"({"recording": "rec1"})").status().message() !=
          "no recording 'rec1'");
    call(p, kAdmin, "recording.stop");
    // A recording captures every deployment created while it runs: starting one needs read on
    // every resource besides record on its name.
    JsonValue start = JsonValue::object();
    start.set("directory", JsonValue::string("night-1"));
    start.set("policy", fe_test::unbounded_recording_policy());
    CHECK(fe::control::dispatch(p, recorder, "recording.start", start).status().code() ==
          StatusCode::PermissionDenied);
    const Principal starter =
        scoped("starter", {grant({Permission::Read}),
                           grant({Permission::Record}, {{ResourceKind::Recording, "night-*"}})});
    start.set("directory", JsonValue::string("rec2"));
    CHECK(fe::control::dispatch(p, starter, "recording.start", start).status().code() ==
          StatusCode::PermissionDenied);
    start.set("directory", JsonValue::string("night-1"));
    REQUIRE(fe::control::dispatch(p, starter, "recording.start", start).ok());
    CHECK(call(p, recorder, "recording.status").find("name")->as_string() == "night-1");
    call(p, starter, "recording.stop");
    CHECK(names_of(call(p, recorder, "recordings.list")) == std::vector<std::string>{"night-1"});
    // A recording holds the timeline, events and logs of every deployment that ran while it was
    // active, listed or not: its contents read as missing to a caller without read on every
    // resource, whatever the recording's name.
    const fe::Result<JsonValue> covered =
        run(p, recorder, "recording.timeline", R"({"recording": "night-1"})");
    CHECK(covered.status().code() == StatusCode::NotFound);
    CHECK(covered.status().message() == "no recording 'night-1'");
    CHECK(run(p, recorder, "recording.timeline").status().message() ==
          "no recording has been made");
    const Principal both =
        scoped("both",
               {grant({Permission::Read, Permission::Record}, {{ResourceKind::Recording, "night-*"},
                                                               {ResourceKind::Graph, "*"},
                                                               {ResourceKind::Deployment, "*"}})});
    for (
        const std::pair<std::string, std::string>& row :
        {std::pair<std::string, std::string>{
             "replay.compare",
             R"({"recording": "night-1", "base": {"graph": "scan"}, "candidates": [{"graph": "scan"}]})"},
         {"debug.repro", R"({"recording": "night-1", "packetId": 1, "directory": "night-b"})"},
         {"recording.timeline", R"({"recording": "night-1"})"}}) {
      CAPTURE(row.first);
      CHECK(run(p, both, row.first, row.second).status().message() == "no recording 'night-1'");
    }
    CHECK(run(p, starter, "recording.timeline", R"({"recording": "night-1"})").ok());
    CHECK(call(p, kAdmin, "recordings.list").items().size() == 3);
  }

  // Engine-wide calls: the permission on some resources is not enough.
  const Principal scoped_admin =
      scoped("sa", {grant(every_permission(), {{ResourceKind::Deployment, "scan"}})});
  const Principal full = scoped("full", {grant(every_permission())});
  for (const std::pair<std::string, std::string>& row :
       {std::pair<std::string, std::string>{"domains.update",
                                            R"({"domain": {"name": "nowhere", "workers": 1}})"},
        {"diagnostics.export", "{}"},
        {"tokens.list", "{}"},
        {"tokens.create", R"({"name": "t1", "role": "read-only"})"},
        {"audit.list", "{}"}}) {
    CAPTURE(row.first);
    CHECK(run(p, scoped_admin, row.first, row.second).status().code() ==
          StatusCode::PermissionDenied);
    CHECK(run(p, full, row.first, row.second).status().code() != StatusCode::PermissionDenied);
  }
}

TEST_CASE("Record and Debug are independent permissions") {
  World w;
  fe::control::ControlPlane& p = *w.plane;
  const std::string target = R"({"deployment": )" + w.id(w.deployment) + "}";
  const Principal recorder = scoped("rec", {grant({Permission::Read, Permission::Record})});
  const Principal debugger = scoped("dbg", {grant({Permission::Read, Permission::Debug})});
  // Debug sessions, shadow runs, diagnostics and downloads need Debug, not Record.
  for (const std::pair<std::string, std::string>& row :
       {std::pair<std::string, std::string>{"debug.open", target},
        {"debug.break", R"({"deployment": )" + w.id(w.deployment) +
                            R"(, "kind": "BeforeActivation", "node": "source"})"},
        {"shadow.start",
         R"({"deployment": )" + w.id(w.deployment) + R"(, "graph": {"graph": "scan"}})"},
        {"diagnostics.export", "{}"},
        {"artifacts.download", R"({"id": 3})"}}) {
    CAPTURE(row.first);
    CHECK(run(p, recorder, row.first, row.second).status().code() == StatusCode::PermissionDenied);
    CHECK(run(p, debugger, row.first, row.second).status().code() != StatusCode::PermissionDenied);
  }
  // Recordings, version comparison and repro bundles need Record, not Debug.
  JsonValue start = JsonValue::object();
  start.set("directory", JsonValue::string("rec9"));
  start.set("policy", fe_test::unbounded_recording_policy());
  for (const std::pair<std::string, JsonValue>& row :
       {std::pair<std::string, JsonValue>{"recording.stop", JsonValue::object()},
        {"recording.start", start},
        {"replay.compare",
         parse(R"({"base": {"graph": "scan"}, "candidates": [{"graph": "scan"}]})")},
        {"debug.repro", parse(R"({"packetId": 1, "directory": "bundle"})")}}) {
    CAPTURE(row.first);
    CHECK(fe::control::dispatch(p, debugger, row.first, row.second).status().code() ==
          StatusCode::PermissionDenied);
    CHECK(fe::control::dispatch(p, recorder, row.first, row.second).status().code() !=
          StatusCode::PermissionDenied);
  }
  // session reports each.
  const auto permissions = [&p](const Principal& caller) {
    std::set<std::string> out;
    const JsonValue session = call(p, caller, "session");
    for (const JsonValue& name : session.find("permissions")->items()) {
      out.insert(name.as_string());
    }
    return out;
  };
  CHECK(permissions(recorder) == std::set<std::string>{"read", "record"});
  CHECK(permissions(debugger) == std::set<std::string>{"read", "debug"});
  CHECK(permissions(fe_test::as(fe::control::Role::Debug)) ==
        std::set<std::string>{"read", "debug", "record"});
}

// Every command, the resource it checks and how: a caller whose grants cover other names of
// every kind is refused (audited as Access) or sees a filtered list; a caller whose grants
// cover the fixture's resources passes the check (no Access record), whatever the command
// itself then answers. Engine-wide commands pass only with a grant over every resource.
TEST_CASE("The resource each Control API command checks") {
  enum class Scope { Resource, Engine, Filtered, Any };
  struct Row {
    Row(const char* name, Scope where, std::string arguments, bool recording = false)
        : command(name), scope(where), args(std::move(arguments)), needs_recording(recording) {}
    const char* command;
    Scope scope;
    std::string args;
    bool needs_recording;
  };
  World w;
  fe::control::ControlPlane& p = *w.plane;
  const std::string d = w.id(w.deployment);
  const std::string r = w.id(w.run);
  const std::string dep = R"({"deployment": )" + d;
  const std::string id = R"({"id": )" + d;
  const std::string run_id = R"({"id": )" + r;
  const std::string policy = R"({"limits": {"maxTotalBytes": "unbounded"}})";
  // In order: the insider's calls change the fixture, destructive ones come last.
  const std::vector<Row> rows = {
      {"engine.info", Scope::Any, "{}"},
      {"session", Scope::Any, "{}"},
      {"snapshot", Scope::Filtered, "{}"},
      {"events.list", Scope::Filtered, R"({"timeoutNs": 0})"},
      {"documents.list", Scope::Filtered, "{}"},
      {"documents.get", Scope::Resource, R"({"kind": "graph", "name": "scan"})"},
      {"documents.validate", Scope::Resource, R"({"kind": "graph", "name": "scan"})"},
      {"documents.report", Scope::Resource, R"({"kind": "graph", "name": "scan"})"},
      {"documents.diff", Scope::Resource,
       R"({"kind": "graph", "name": "scan", "from": 1, "to": 1})"},
      {"documents.put", Scope::Resource,
       R"({"kind": "graph", "name": "scan", "document": )" + std::string(fe_test::kControlGraph) +
           "}"},
      {"documents.publish", Scope::Resource, R"({"kind": "graph", "name": "scan"})"},
      {"documents.rollback", Scope::Resource,
       R"({"kind": "graph", "name": "scan", "revision": 1})"},
      {"deployments.list", Scope::Filtered, "{}"},
      {"deployments.get", Scope::Resource, id + "}"},
      {"deployments.metrics", Scope::Resource, id + "}"},
      {"deployments.provenance", Scope::Resource, id + R"(, "node": "source"})"},
      {"deployments.start", Scope::Resource, id + R"(, "mode": "ContinuousStream"})"},
      {"deployments.pause", Scope::Resource, id + "}"},
      {"deployments.resume", Scope::Resource, id + "}"},
      {"deployments.config", Scope::Resource,
       id + R"(, "expectedEpoch": 0, "set": {"source": {"gain": 2.0}}})"},
      {"deployments.operation", Scope::Resource,
       id + R"(, "node": "source", "operation": "reset"})"},
      {"deployments.watchOperation", Scope::Resource, id + R"(, "operation": 1, "timeoutNs": 0})"},
      {"deployments.drain", Scope::Resource, id + "}"},
      {"deployments.stop", Scope::Resource, id + R"(, "mode": "Immediate"})"},
      {"deployments.cutover", Scope::Resource, id + R"(, "timeoutNs": 1000000000})"},
      {"deployments.membership", Scope::Resource,
       id + R"(, "instance": "camera", "add": [{"key": "k"}], "timeoutNs": 1000000000})"},
      {"deployments.create", Scope::Resource, R"({"graph": "scan"})"},
      {"domains.update", Scope::Engine, R"({"domain": {"name": "nowhere", "workers": 1}})"},
      {"runs.list", Scope::Filtered, "{}"},
      {"runs.get", Scope::Resource, run_id + "}"},
      {"runs.metrics", Scope::Resource, run_id + "}"},
      {"runs.wait", Scope::Resource, run_id + R"(, "timeoutNs": 0})"},
      {"runs.cancel", Scope::Resource, run_id + "}"},
      {"runs.stopPhase", Scope::Resource, run_id + "}"},
      {"runs.rerun", Scope::Resource, R"({"run": )" + r + R"(, "phase": "Finalize"})"},
      {"runs.start", Scope::Resource, R"({"plan": "batch"})"},
      {"artifacts.list", Scope::Filtered, "{}"},
      {"artifacts.get", Scope::Resource, R"({"id": 3})"},
      {"artifacts.pin", Scope::Resource, R"({"id": 3})"},
      {"artifacts.unpin", Scope::Resource, R"({"id": 3})"},
      {"artifacts.download", Scope::Resource, R"({"id": 3})"},
      {"artifacts.export", Scope::Resource, R"({"id": 3})"},
      {"recording.status", Scope::Filtered, "{}"},
      {"recording.validate", Scope::Any, R"({"policy": )" + policy + "}", true},
      {"recordings.list", Scope::Filtered, "{}"},
      // Contents: the recording, and read on every resource (it holds every deployment's
      // timeline).
      {"recording.timeline", Scope::Engine, R"({"recording": "rec0"})", true},
      {"replay.compare", Scope::Engine,
       R"({"recording": "rec0", "base": {"graph": "scan"}, "candidates": [{"graph": "scan"}]})",
       true},
      {"debug.repro", Scope::Engine,
       R"({"recording": "rec0", "packetId": 1, "directory": "bundle"})", true},
      // Record on the name, and read on every resource (a recording captures them all).
      {"recording.start", Scope::Engine, R"({"directory": "rec1", "policy": )" + policy + "}",
       true},
      {"recording.stop", Scope::Resource, "{}", true},
      // Without recording support it answers Unimplemented before any resource check.
      {"shadow.start", Scope::Resource, dep + R"(, "graph": {"graph": "scan"}})", true},
      {"shadow.status", Scope::Resource, dep + "}"},
      {"shadow.stop", Scope::Resource, dep + "}"},
      {"diagnostics.export", Scope::Engine, "{}"},
      {"debug.open", Scope::Resource, dep + "}"},
      {"debug.status", Scope::Resource, dep + "}"},
      {"debug.break", Scope::Resource, dep + R"(, "kind": "BeforeActivation", "node": "source"})"},
      {"debug.unbreak", Scope::Resource, dep + R"(, "id": 1})"},
      {"debug.step", Scope::Resource, dep + R"(, "kind": "Packet"})"},
      {"debug.inspect", Scope::Resource, dep + R"(, "node": "source"})"},
      {"debug.wait", Scope::Resource, dep + R"(, "timeoutNs": 0})"},
      {"debug.inject", Scope::Resource, dep + R"(, "edge": "source.out->sink.in", "packet": {}})"},
      {"debug.replace", Scope::Resource, dep + R"(, "packet": {}})"},
      {"debug.drop", Scope::Resource, dep + "}"},
      {"debug.duplicate", Scope::Resource, dep + "}"},
      {"debug.resume", Scope::Resource, dep + "}"},
      {"debug.close", Scope::Resource, dep + "}"},
      {"tokens.list", Scope::Engine, "{}"},
      {"tokens.create", Scope::Engine, R"({"name": "t1", "role": "read-only"})"},
      {"tokens.revoke", Scope::Engine, R"({"name": "t1"})"},
      {"audit.list", Scope::Engine, "{}"},
      {"artifacts.delete", Scope::Resource, R"({"id": 3})"},
      {"deployments.delete", Scope::Resource, id + "}"},
  };
  REQUIRE(rows.size() == fe::control::commands().size());
  std::set<std::string> covered;
  for (const Row& row : rows) {
    REQUIRE_MESSAGE(fe::control::find_command(row.command) != nullptr, row.command);
    covered.insert(row.command);
  }
  REQUIRE(covered.size() == rows.size());

  // Every permission on names of every kind that the fixture does not use.
  std::vector<ResourcePattern> elsewhere;
  std::vector<ResourcePattern> here;
  for (std::size_t k = 0; k < fe::control::kResourceKindCount; ++k) {
    const auto kind = static_cast<ResourceKind>(k);
    elsewhere.push_back({kind, "zzz*"});
  }
  for (const char* name : {"scan", "counting", "batch"}) {
    here.push_back({ResourceKind::Graph, name});
  }
  here.push_back({ResourceKind::Deployment, "scan"});
  here.push_back({ResourceKind::Deployment, "batch"});
  here.push_back({ResourceKind::Deployment, "counting"});  // a graph recording "rec0" holds
  here.push_back({ResourceKind::Recording, "rec0"});
  here.push_back({ResourceKind::Recording, "rec1"});
  here.push_back({ResourceKind::Recording, "bundle"});
  here.push_back({ResourceKind::Artifact, "model"});
  const Principal outsider = scoped("outsider", {grant(every_permission(), elsewhere)});
  const Principal insider = scoped("insider", {grant(every_permission(), here)});
  const Principal full = scoped("full", {grant(every_permission())});

  for (const Row& row : rows) {
    if (row.needs_recording && !w.recording) {
      continue;
    }
    INFO("outsider: " << row.command);
    const std::size_t before = access_records(p, row.command);
    const fe::Result<JsonValue> result = run(p, outsider, row.command, row.args);
    INFO(result.status().to_string());
    switch (row.scope) {
      case Scope::Resource:
      case Scope::Engine:
        // What a missing resource answers: NotFound, or "none active" for the singletons.
        CHECK((result.status().code() == StatusCode::NotFound ||
               result.status().code() == StatusCode::PermissionDenied ||
               ((std::string(row.command) == "recording.stop" ||
                 std::string(row.command) == "shadow.stop") &&
                result.status().code() == StatusCode::FailedPrecondition)));
        CHECK(access_records(p, row.command) > before);
        break;
      case Scope::Filtered:
      case Scope::Any:
        CHECK(result.ok());
        CHECK(access_records(p, row.command) == before);
        break;
    }
    if (row.scope == Scope::Filtered && result.ok()) {
      const std::string text = fe::text::write_json(*result);
      CHECK(text.find("\"scan\"") == std::string::npos);
      CHECK(text.find("\"model\"") == std::string::npos);
      CHECK(text.find("rec1") == std::string::npos);
      CHECK(text.find("rec0") == std::string::npos);
    }
  }
  for (const Row& row : rows) {
    if (row.needs_recording && !w.recording) {
      continue;
    }
    const Principal& caller = row.scope == Scope::Engine ? full : insider;
    INFO("insider: " << row.command);
    const std::size_t before = access_records(p, row.command);
    const fe::Result<JsonValue> result = run(p, caller, row.command, row.args);
    INFO(result.status().to_string());
    CHECK(access_records(p, row.command) == before);
    if (row.scope == Scope::Engine) {
      // The insider's grants are limited to resources: refused (recording contents read as
      // missing).
      const StatusCode refused = run(p, insider, row.command, row.args).status().code();
      CHECK((refused == StatusCode::PermissionDenied || refused == StatusCode::NotFound));
    }
  }
}

TEST_CASE("Without a recording root, a scoped caller names recordings by plain names only") {
  fe::NodeRegistry registry;
  fe_test::register_control_types(registry);
  TempDir dir("fe-access-noroot");
  auto plane = fe_test::make_control(fe_test::control_options(registry));
  const Principal recorder =
      scoped("rec", {grant({Permission::Read}),
                     grant({Permission::Record}, {{ResourceKind::Recording, "line3-*"}})});
  JsonValue start = JsonValue::object();
  start.set("policy", fe_test::unbounded_recording_policy());
  // A prefix grant cannot bound a path.
  start.set("directory", JsonValue::string("line3-x/../" + dir.file("elsewhere")));
  CHECK(fe::control::dispatch(*plane, recorder, "recording.start", start).status().code() ==
        StatusCode::PermissionDenied);
  start.set("directory", JsonValue::string(dir.file("line3-y")));
  CHECK(fe::control::dispatch(*plane, recorder, "recording.start", start).status().code() ==
        StatusCode::PermissionDenied);
  // The token roles keep paths (local trust, the CLI).
  start.set("directory", JsonValue::string(dir.file("line3-z")));
  const fe::Status admin = fe::control::dispatch(*plane, kAdmin, "recording.start", start).status();
  CHECK((admin.ok() || admin.code() == StatusCode::Unimplemented));
}
