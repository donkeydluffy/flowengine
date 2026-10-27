// Plugin loading (FR-PLUGIN-002/010..013, FR-SEC-005/010, PRD §24.1 #12): load and unload,
// every compatibility check refusing its plugin with a clear status, the SHA-256 allowlist,
// safe mode, descriptor translation, and unload refused while anything from the plugin is
// alive.
#include "flowengine/plugin_loader.h"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"

namespace {

bool contains(const std::string& text, const std::string& part) {
  return text.find(part) != std::string::npos;
}

// A loaded "fe.test" plugin.
fe::PluginInfo load_test_plugin(fe::PluginLoader& loader) {
  fe::Result<fe::PluginInfo> info = loader.load(FE_TEST_PLUGIN_PATH);
  INFO(info.status().to_string());
  REQUIRE(info.ok());
  return std::move(info).value();
}

struct Rejection {
  const char* path;
  fe::StatusCode code;
  const char* message;
};

class TempFile {
 public:
  explicit TempFile(const std::string& content) {
    path_ = (std::filesystem::temp_directory_path() /
             ("fe_plugin_test_" + std::to_string(reinterpret_cast<std::uintptr_t>(this)) + ".bin"))
                .string();
    std::ofstream(path_, std::ios::binary) << content;
  }
  TempFile(const TempFile&) = delete;
  TempFile& operator=(const TempFile&) = delete;
  TempFile(TempFile&&) = delete;
  TempFile& operator=(TempFile&&) = delete;
  ~TempFile() {
    std::error_code ec;
    std::filesystem::remove(path_, ec);
  }
  const std::string& path() const { return path_; }

 private:
  std::string path_;
};

// The descriptors arrive with the same semantics as local node types' (FR-PLUGIN-001).
// Descriptor copies whose validator calls into the plugin keep it loaded, so they are
// dropped before the plugin is unloaded.
void check_descriptors(const fe::NodeRegistry& registry) {
  const auto forward = registry.descriptor("fe.test.forward");
  REQUIRE(forward.ok());
  CHECK(forward->display_name == "Forward");
  CHECK(forward->version == fe::SemVer{1, 2, 3});
  CHECK(forward->implementation_version == "test-build");
  CHECK(forward->concurrency.model == fe::ConcurrencyModel::MaxConcurrency);
  CHECK(forward->concurrency.limit == 4);
  REQUIRE(forward->inputs.size() == 1);
  CHECK(forward->inputs[0].id == "in");
  CHECK(forward->inputs[0].data_type == "test.frame");
  REQUIRE(forward->outputs.size() == 1);

  // Determinism is declared through the appended fe_node_info members (NFR-DET-002); a type
  // without them, or from a plugin whose struct_size ends before them, is deterministic.
  CHECK(forward->determinism == fe::Determinism::Deterministic);
  CHECK(forward->tolerance.abs == 0.0);
  const auto numeric = registry.descriptor("fe.test.numeric");
  REQUIRE(numeric.ok());
  CHECK(numeric->determinism == fe::Determinism::Numeric);
  CHECK(numeric->tolerance.abs == 1e-3);
  CHECK(numeric->tolerance.rel == 1e-6);
  const auto old_abi = registry.descriptor("fe.test.old-abi");
  REQUIRE(old_abi.ok());
  CHECK(old_abi->determinism == fe::Determinism::Deterministic);
  CHECK(old_abi->tolerance.abs == 0.0);

  // The Deadline Hint is declared through the members appended after the determinism
  // declaration (FR-QOS-003); a type from a plugin whose struct_size ends before them, of
  // either older header, declares none.
  CHECK(forward->deadline.budget_ns == 0);
  CHECK(forward->deadline.on_miss == fe::DeadlineMissPolicy::Continue);
  const auto deadline = registry.descriptor("fe.test.deadline");
  REQUIRE(deadline.ok());
  CHECK(deadline->deadline.budget_ns == 5'000'000);
  CHECK(deadline->deadline.on_miss == fe::DeadlineMissPolicy::Degrade);
  CHECK(old_abi->deadline.budget_ns == 0);
  const auto e6_abi = registry.descriptor("fe.test.e6-abi");
  REQUIRE(e6_abi.ok());
  CHECK(e6_abi->determinism == fe::Determinism::Numeric);
  CHECK(e6_abi->tolerance.abs == 0.5);
  CHECK(e6_abi->deadline.budget_ns == 0);
  CHECK(e6_abi->deadline.on_miss == fe::DeadlineMissPolicy::Continue);

  const auto counter = registry.descriptor("fe.test.counter");
  REQUIRE(counter.ok());
  CHECK(counter->state == fe::StateKind::Checkpointable);
  CHECK(counter->recovery == fe::RecoveryCapability::AtLeastOnce);
  REQUIRE(counter->params.size() == 1);
  CHECK(counter->params[0].id == "scale");
  CHECK(counter->params[0].update_mode == fe::UpdateMode::Hot);
  CHECK(counter->params[0].unit == "x");
  REQUIRE(counter->params[0].min.has_value());
  CHECK(*counter->params[0].default_value == fe::ParamValue(std::int64_t{1}));
  REQUIRE(counter->operations.size() == 2);
  CHECK(counter->operations[0].id == "get");
  CHECK(counter->operations[0].idempotent);
  CHECK(counter->operations[1].params.size() == 1);
  CHECK(static_cast<bool>(counter->validate_params));

  const auto join = registry.descriptor("fe.test.join");
  REQUIRE(join.ok());
  REQUIRE(join->input_groups.size() == 1);
  CHECK(join->input_groups[0].id == "pair");
  CHECK(join->input_groups[0].ports == std::vector<std::string>{"a", "b"});
  CHECK(join->input_groups[0].matchers ==
        std::vector<fe::MatcherKind>{fe::MatcherKind::ZipByOrder, fe::MatcherKind::ExactKey});
  REQUIRE(join->input_groups[0].defaults.key_fields.size() == 1);
  CHECK(join->input_groups[0].defaults.key_fields[0].source == fe::PacketField::Source::StreamKey);
}

}  // namespace

TEST_CASE("A plugin loads, registers its node types like local ones and unloads") {
  CHECK(fe::engine_capabilities().dynamic_plugins);
  fe::NodeRegistry registry;
  fe::PluginLoader loader(registry);
  const fe::PluginInfo info = load_test_plugin(loader);
  CHECK(info.name == "fe.test");
  CHECK(info.version == "1.0.0");
  CHECK(info.vendor == "FlowEngine tests");
  CHECK(info.abi_version == fe::kPluginAbiVersion);
  CHECK(std::filesystem::path(info.path).is_absolute());
  CHECK(info.sha256.empty());  // no allowlist configured
  CHECK(info.node_types ==
        std::vector<std::string>{
            "fe.test.forward", "fe.test.hold", "fe.test.annotate", "fe.test.produce",
            "fe.test.counter", "fe.test.throw", "fe.test.join", "fe.test.stash", "fe.test.slow",
            "fe.test.slow-idempotent", "fe.test.read-artifact", "fe.test.numeric",
            "fe.test.old-abi", "fe.test.deadline", "fe.test.e6-abi"});
  REQUIRE(loader.plugins().size() == 1);

  check_descriptors(registry);
  // In the engine's process, behind a trust boundary (FR-PLUGIN-003).
  const fe::Result<fe::NodeOrigin> origin = registry.origin("fe.test.forward");
  REQUIRE(origin.ok());
  CHECK(origin->hosting == fe::NodeHosting::Plugin);
  CHECK(origin->location == info.path);
  CHECK(fe::node_hosting_name(origin->hosting) == "plugin");

  // The same name cannot be loaded twice.
  CHECK(loader.load(FE_TEST_PLUGIN_PATH).status().code() == fe::StatusCode::AlreadyExists);

  const auto refs = loader.references("fe.test");
  REQUIRE(refs.ok());
  CHECK_FALSE(refs->any());
  REQUIRE(loader.unload("fe.test").ok());
  CHECK(loader.plugins().empty());
  CHECK(registry.type_ids().empty());
  CHECK(loader.unload("fe.test").code() == fe::StatusCode::NotFound);

  // Reloading after an unload works (the library was closed and is opened again).
  load_test_plugin(loader);
  CHECK(registry.contains("fe.test.counter"));
}

TEST_CASE("Every compatibility check refuses its plugin before the plugin runs") {
  const std::vector<Rejection> rejections = {
      {FE_BAD_ABI_PATH, fe::StatusCode::FailedPrecondition,
       "plugin ABI version 99 is not supported (this host loads versions 1 to 1)"},
      {FE_BAD_OLD_ABI_PATH, fe::StatusCode::FailedPrecondition, "plugin ABI version 0"},
      {FE_BAD_OS_PATH, fe::StatusCode::FailedPrecondition, "built for platform unknown"},
      {FE_BAD_ARCH_PATH, fe::StatusCode::FailedPrecondition, "built for architecture unknown"},
      {FE_BAD_POINTER_PATH, fe::StatusCode::FailedPrecondition, "(16-bit)"},
      {FE_BAD_BUILD_PATH, fe::StatusCode::FailedPrecondition, " mode, this host is a "},
      {FE_BAD_HOST_API_PATH, fe::StatusCode::FailedPrecondition, "needs a newer host"},
      {FE_BAD_EXTENSION_PATH, fe::StatusCode::FailedPrecondition,
       "requires host extension 'fe.test.no-such-extension'"},
      {FE_BAD_INIT_PATH, fe::StatusCode::Unavailable, "the device driver is missing"},
      {FE_BAD_STATEFUL_PATH, fe::StatusCode::InvalidArgument,
       "a stateful node type needs extension fe.node.state.v1"},
      {FE_BAD_ASYNC_PATH, fe::StatusCode::Unimplemented, "ExternalAsync"},
      {FE_BAD_NO_ENTRY_PATH, fe::StatusCode::NotFound, "exports no fe_plugin_entry"},
      {FE_BAD_NULL_VALIDATOR_PATH, fe::StatusCode::InvalidArgument,
       "fe.node.param-validator.v1 has no validate function"},
      {FE_BAD_GPU_PORT_PATH, fe::StatusCode::InvalidArgument,
       "node type 'fe.bad.gpu_port' port 'out' is in memory domain GpuDevice: GpuDevice payloads "
       "cannot cross the plugin, process or remote boundary"},
  };
  for (const Rejection& rejection : rejections) {
    CAPTURE(rejection.path);
    fe::NodeRegistry registry;
    fe::PluginLoader loader(registry);
    const fe::Result<fe::PluginInfo> loaded = loader.load(rejection.path);
    INFO(loaded.status().to_string());
    CHECK(loaded.status().code() == rejection.code);
    CHECK(contains(loaded.status().message(), rejection.message));
    // Nothing stays registered or loaded.
    CHECK(registry.type_ids().empty());
    CHECK(loader.plugins().empty());
  }

  SUBCASE("files that are not plugins") {
    fe::NodeRegistry registry;
    fe::PluginLoader loader(registry);
    CHECK(loader.load("/no/such/plugin.so").status().code() == fe::StatusCode::NotFound);
    const TempFile garbage("this is not a shared library");
    const auto loaded = loader.load(garbage.path());
    CHECK(loaded.status().code() == fe::StatusCode::FailedPrecondition);
    CHECK(contains(loaded.status().message(), "cannot load"));
  }

  SUBCASE("the build mode check can be disabled explicitly") {
    fe::NodeRegistry registry;
    fe::PluginLoaderOptions options;
    options.require_matching_build_mode = false;
    fe::PluginLoader loader(registry, options);
    CHECK(loader.load(FE_BAD_BUILD_PATH).ok());
  }
}

TEST_CASE("A library serves one loader at a time") {
  fe::NodeRegistry first_registry;
  fe::NodeRegistry second_registry;
  fe::PluginLoader first(first_registry);
  fe::PluginLoader second(second_registry);
  load_test_plugin(first);
  // Both loads would share the library's statics: the second loader is refused.
  const auto refused = second.load(FE_TEST_PLUGIN_PATH);
  CHECK(refused.status().code() == fe::StatusCode::AlreadyExists);
  CHECK(contains(refused.status().message(), "another PluginLoader"));
  CHECK(second_registry.type_ids().empty());
  REQUIRE(first.unload("fe.test").ok());
  // Released by the unload.
  CHECK(load_test_plugin(second).name == "fe.test");
}

TEST_CASE("Safe mode disables dynamic loading") {
  fe::NodeRegistry registry;
  fe::PluginLoaderOptions options;
  options.allow_dynamic_loading = false;
  fe::PluginLoader loader(registry, options);
  const auto loaded = loader.load(FE_TEST_PLUGIN_PATH);
  CHECK(loaded.status().code() == fe::StatusCode::PermissionDenied);
  CHECK(contains(loaded.status().message(), "safe mode"));
  CHECK(registry.type_ids().empty());
}

TEST_CASE("SHA-256 is computed by the platform and gates loading through the allowlist") {
  const fe::Result<std::string> digest = fe::sha256_file(FE_TEST_PLUGIN_PATH);
  if (!digest.ok()) {
    // A platform without a usable cryptography API: hashing is explicitly unavailable,
    // and a configured allowlist refuses every load instead of being skipped.
    INFO(digest.status().to_string());
    REQUIRE(digest.status().code() == fe::StatusCode::Unimplemented);
    fe::NodeRegistry registry;
    fe::PluginLoaderOptions options;
    options.sha256_allowlist = std::vector<std::string>{};
    fe::PluginLoader loader(registry, options);
    CHECK(loader.load(FE_TEST_PLUGIN_PATH).status().code() == fe::StatusCode::Unimplemented);
    return;
  }

  // Known answers (FIPS 180-2).
  const TempFile abc("abc");
  CHECK(*fe::sha256_file(abc.path()) ==
        "ba7816bf8f01cfea414140de5dae2223b00361a396177a9cb410ff61f20015ad");
  const TempFile empty("");
  CHECK(*fe::sha256_file(empty.path()) ==
        "e3b0c44298fc1c149afbf4c8996fb92427ae41e4649b934ca495991b7852b855");
  CHECK(fe::sha256_file("/no/such/file").status().code() == fe::StatusCode::NotFound);

  REQUIRE(digest->size() == 64);
  SUBCASE("listed: loads, any case") {
    fe::NodeRegistry registry;
    fe::PluginLoaderOptions options;
    std::string upper = *digest;
    for (char& c : upper) {
      c = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    }
    options.sha256_allowlist = std::vector<std::string>{"00", upper};
    fe::PluginLoader loader(registry, options);
    const auto loaded = loader.load(FE_TEST_PLUGIN_PATH);
    INFO(loaded.status().to_string());
    REQUIRE(loaded.ok());
    CHECK(loaded->sha256 == *digest);
  }
  SUBCASE("not listed: refused before the library is opened") {
    fe::NodeRegistry registry;
    fe::PluginLoaderOptions options;
    options.sha256_allowlist = std::vector<std::string>{std::string(64, '0')};
    fe::PluginLoader loader(registry, options);
    const auto loaded = loader.load(FE_TEST_PLUGIN_PATH);
    CHECK(loaded.status().code() == fe::StatusCode::PermissionDenied);
    CHECK(contains(loaded.status().message(), "is not in the allowlist"));
    CHECK(contains(loaded.status().message(), *digest));
    CHECK(registry.type_ids().empty());
  }
  SUBCASE("an empty allowlist allows nothing") {
    fe::NodeRegistry registry;
    fe::PluginLoaderOptions options;
    options.sha256_allowlist = std::vector<std::string>{};
    fe::PluginLoader loader(registry, options);
    CHECK(loader.load(FE_TEST_PLUGIN_PATH).status().code() == fe::StatusCode::PermissionDenied);
  }
}

TEST_CASE("A type ID that is already registered fails the whole plugin") {
  fe::NodeRegistry registry;
  REQUIRE(registry
              .register_node(fe_test::describe("fe.test.join", {"in"}, {}),
                             [] { return std::unique_ptr<fe::Node>(); })
              .ok());
  fe::PluginLoader loader(registry);
  const auto loaded = loader.load(FE_TEST_PLUGIN_PATH);
  CHECK(loaded.status().code() == fe::StatusCode::AlreadyExists);
  CHECK(registry.type_ids() == std::vector<std::string>{"fe.test.join"});
  CHECK(loader.plugins().empty());
}

TEST_CASE("Unload is refused while graphs, node instances or plugin-held handles remain") {
  fe::NodeRegistry registry;
  fe::PluginLoader loader(registry);
  load_test_plugin(loader);

  auto graph = std::make_unique<fe::GraphRevision>([&] {
    fe::GraphBuilder builder("holders", registry);
    builder.add_node("produce", "fe.test.produce").add_node("stash", "fe.test.stash");
    builder.connect({"produce", "out"}, {"stash", "in"});
    return fe_test::build(builder);
  }());

  // A built graph revision keeps copies of the node factories.
  fe::Status refused = loader.unload("fe.test");
  CHECK(refused.code() == fe::StatusCode::FailedPrecondition);
  CHECK(contains(refused.message(), "graph or factory reference"));
  // Refusing keeps the plugin usable.
  CHECK(registry.contains("fe.test.stash"));

  {
    auto engine = fe_test::make_engine();
    auto instance = engine->instantiate(*graph);
    REQUIRE(instance.ok());
    const auto refs = loader.references("fe.test");
    REQUIRE(refs.ok());
    CHECK(refs->node_instances == 2);
    refused = loader.unload("fe.test");
    CHECK(contains(refused.message(), "2 node instance(s)"));
    const auto result = (*instance)->run_finite_batch({});
    REQUIRE(result.ok());
    REQUIRE(result->status.ok());
  }
  // The stash node kept its last packet in a library-wide stash when it was destroyed.
  graph.reset();
  refused = loader.unload("fe.test");
  CHECK(refused.code() == fe::StatusCode::FailedPrecondition);
  CHECK(contains(refused.message(), "1 packet handle(s)"));
  CHECK_FALSE(contains(refused.message(), "graph or factory"));

  // Release it through an operation of a new instance, then the plugin unloads.
  {
    fe::GraphBuilder builder("release", registry);
    builder.add_node("stash", "fe.test.stash");
    auto engine = fe_test::make_engine();
    auto instance = engine->instantiate(fe_test::build(builder));
    REQUIRE(instance.ok());
    fe::OperationRequest request;
    request.node = "stash";
    request.operation = "release_stash";
    const auto record = (*instance)->invoke_operation(request);
    REQUIRE(record.ok());
    CHECK(record->state == fe::OperationState::Succeeded);
  }
  const fe::Status unloaded = loader.unload("fe.test");
  INFO(unloaded.to_string());
  CHECK(unloaded.ok());
  CHECK(registry.type_ids().empty());
}

TEST_CASE("A graph revision outliving the loader keeps its plugin loaded") {
  std::optional<fe::GraphRevision> graph;
  fe::NodeRegistry registry;
  {
    fe::PluginLoader loader(registry);
    load_test_plugin(loader);
    fe::GraphBuilder builder("survivor", registry);
    builder.add_node("produce", "fe.test.produce", [] {
      fe::NodeOptions options;
      options.config.set("count", std::int64_t{3});
      return options;
    }());
    graph = fe_test::build(builder);
  }
  // The loader is gone and the types are unregistered, but the revision still runs.
  CHECK(registry.type_ids().empty());
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(*graph);
  REQUIRE(instance.ok());
  const auto result = (*instance)->run_finite_batch({});
  REQUIRE(result.ok());
  CHECK(result->status.ok());
  instance->reset();
  graph.reset();  // the last reference: the library is closed now
}

TEST_CASE("A plugin written in C loads and forwards packets") {
  fe::NodeRegistry registry;
  fe::PluginLoader loader(registry);
  const auto loaded = loader.load(FE_TEST_C_PLUGIN_PATH);
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  CHECK(loaded->node_types == std::vector<std::string>{"fe.test.c_forward"});
  // The declared thread model decides the placement guarantee (no Thread Service in the ABI).
  const auto forward = registry.descriptor("fe.test.c_forward");
  REQUIRE(forward.ok());
  CHECK(forward->thread_model == fe::ThreadModel::NodeManaged);
  CHECK(fe::placement_guarantee(forward->thread_model) == fe::PlacementGuarantee::EntryThread);
  REQUIRE(loader.load(FE_TEST_PLUGIN_PATH).ok());

  fe::GraphBuilder builder("c", registry);
  builder.add_node("produce", "fe.test.produce")
      .add_node("forward", "fe.test.c_forward")
      .connect({"produce", "out"}, {"forward", "in"})
      .add_output("out", {"forward", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  const auto result = (*instance)->run_finite_batch({});
  REQUIRE(result.ok());
  REQUIRE(result->status.ok());
  CHECK(result->outputs.at("out").size() == 10);
}
