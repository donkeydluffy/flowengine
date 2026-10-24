// The persistent Artifact Catalog (FR-ART-004, FR-BIND-003): restart over the same
// directory, verification of reloaded files, orphan cleanup, retention, failure cleanup and
// cross-Run bindings.
#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/phase_context.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "artifact_read_support.h"
#include "doctest/doctest.h"
#include "engine_support.h"
#include "run_support.h"
#include "test_support.h"

namespace {

namespace fs = std::filesystem;
using fe::PhaseKind;
using fe::RunOutcome;
using fe::StatusCode;
using fe::StorageDomain;

fe::ArtifactDecl decl(std::string name, StorageDomain storage) {
  fe::ArtifactDecl out;
  out.name = std::move(name);
  out.type = "test.model";
  out.storage = storage;
  return out;
}

fe::EngineOptions persistent(const fe_test::ScratchDir& dir) {
  fe::EngineOptions options = fe_test::artifact_engine(dir);
  options.persist_artifact_catalog = true;
  return options;
}

// Main writes file artifact "model" (content `content`) and memory artifact "blob";
// Finalize fails when `fail_finalize` is set.
struct Producer {
  fe::NodeRegistry registry;
  fe::BufferPool pool = fe_test::make_pool(64, 64);
  std::string content = "model v1";
  bool fail_finalize = false;

  Producer() {
    fe_test::add_step_type(registry, "t.produce", [this](fe::ProcessContext& ctx) -> fe::Status {
      FE_ASSIGN_OR_RETURN(const std::string path, ctx.phase().create_file_artifact("model"));
      fe_test::write_file(path, content);
      FE_RETURN_IF_ERROR(ctx.phase().publish_file_artifact("model"));
      return ctx.phase().publish_artifact("blob", fe::BufferView(fe_test::make_filled(pool, 4)));
    });
    fe_test::add_step_type(registry, "t.finalize", [this](fe::ProcessContext&) {
      return fail_finalize ? fe::Status(StatusCode::Internal, "finalize failed") : fe::Status();
    });
  }

  fe::RunPlan plan(const fe::ArtifactPolicy& policy, bool finalize = false) {
    fe::PhaseOptions main;
    main.artifacts = {decl("model", StorageDomain::File), decl("blob", StorageDomain::Memory)};
    main.artifact_policies["model"] = policy;
    fe::RunPlanBuilder builder("producer");
    builder.set_phase(PhaseKind::Main, fe_test::step_graph(registry, "m", "t.produce"), main);
    if (finalize) {
      builder.set_phase(PhaseKind::Finalize, fe_test::step_graph(registry, "f", "t.finalize"));
    }
    return fe_test::build_plan(builder);
  }
};

const fe::Artifact& model_of(const fe::PlanRunResult& result) {
  return result.phase(PhaseKind::Main)->artifacts.at("model");
}

std::uint64_t model_id(const fe::PlanRunResult& result) {
  return model_of(result).info().id;
}

TEST_CASE("the catalog of file artifacts survives an engine restart") {
  fe_test::ScratchDir dir;
  Producer producer;
  fe::ArtifactPolicy policy;
  policy.shareable_across_runs = true;
  policy.remote_readable = true;
  std::vector<fe::CatalogEntry> before;
  std::uint64_t first_run = 0;
  {
    const auto engine = fe_test::make_engine(persistent(dir));
    CHECK_FALSE(engine->artifacts().load_report().loaded);
    const fe::PlanRunResult result = fe_test::run_to_end(*engine, producer.plan(policy));
    REQUIRE(result.outcome == RunOutcome::Succeeded);
    first_run = result.run_id;
    const fe::ArtifactInfo& info = model_of(result).info();
    CHECK(info.committed_wall_ns > 0);
    CHECK(info.policy.shareable_across_runs);
    CHECK((info.sha256.empty() || info.sha256.size() == 64));
    REQUIRE(engine->artifacts().pin(info.id).ok());
    REQUIRE(engine->artifacts().pin(info.id).ok());
    before = engine->artifacts().entries();
    CHECK(before.size() == 2);
  }
  // Memory artifacts are not persisted; the file artifact keeps its metadata and pins.
  before.erase(std::remove_if(before.begin(), before.end(),
                              [](const fe::CatalogEntry& entry) {
                                return entry.info.storage == StorageDomain::Memory;
                              }),
               before.end());
  REQUIRE(before.size() == 1);
  const auto engine = fe_test::make_engine(persistent(dir));
  fe::ArtifactCatalog catalog = engine->artifacts();
  const fe::CatalogLoadReport& report = catalog.load_report();
  CHECK(report.loaded);
  CHECK(report.artifacts == 1);
  CHECK(report.missing + report.damaged == 0);
  const std::vector<fe::CatalogEntry> after = catalog.entries();
  REQUIRE(after.size() == 1);
  const fe::ArtifactInfo& a = before[0].info;
  const fe::ArtifactInfo& b = after[0].info;
  CHECK(b.id == a.id);
  CHECK(b.name == a.name);
  CHECK(b.type == a.type);
  CHECK(b.schema_version == a.schema_version);
  CHECK(b.run_id == a.run_id);
  CHECK(b.phase == a.phase);
  CHECK(b.attempt == a.attempt);
  CHECK(b.producer_node == a.producer_node);
  CHECK(b.storage == a.storage);
  CHECK(fs::path(b.uri) == fs::path(a.uri));
  CHECK(b.size == a.size);
  CHECK(b.checksum == a.checksum);
  CHECK(b.sha256 == a.sha256);
  CHECK(b.config_epoch == a.config_epoch);
  CHECK(b.committed_wall_ns == a.committed_wall_ns);
  CHECK(b.policy.shareable_across_runs);
  CHECK(b.policy.remote_readable);
  CHECK(b.policy.encryption == "none");
  CHECK(b.state == fe::ArtifactState::Ok);
  CHECK(after[0].pins == 2);
  CHECK(after[0].retains == 0);
  CHECK(catalog.relative_uri(b) == "run-" + std::to_string(a.run_id) + "/main/model");

  // A new Run commits next to the reloaded artifact: its Run id and catalog id are new.
  const fe::PlanRunResult again = fe_test::run_to_end(*engine, producer.plan(policy));
  REQUIRE(again.outcome == RunOutcome::Succeeded);
  CHECK(again.run_id > first_run);
  CHECK(model_id(again) > a.id);
  CHECK(fe_test::read_file(a.uri) == "model v1");
  CHECK(catalog.size() == 3);
}

TEST_CASE("reloading reports missing and damaged files and deletes orphaned temporaries") {
  fe_test::ScratchDir dir;
  Producer producer;
  std::string damaged_path;
  std::string missing_path;
  std::uint64_t damaged_id = 0;
  std::uint64_t missing_id = 0;
  {
    const auto engine = fe_test::make_engine(persistent(dir));
    const fe::PlanRunResult first = fe_test::run_to_end(*engine, producer.plan({}));
    const fe::PlanRunResult second = fe_test::run_to_end(*engine, producer.plan({}));
    damaged_id = model_id(first);
    damaged_path = model_of(first).info().uri;
    missing_id = model_id(second);
    missing_path = model_of(second).info().uri;
  }
  fe_test::write_file(damaged_path, "tampered content");
  fs::remove(missing_path);
  const fs::path staging = fs::path(dir.path()) / ".staging";
  fs::create_directories(staging);
  fe_test::write_file((staging / "run-9-123-main-a1-model.tmp").string(), "partial");
  fe_test::write_file((staging / "notes.txt").string(), "not ours");
  fe_test::write_file((fs::path(dir.path()) / ".catalog.tmp").string(), "partial index");

  fe::EngineOptions options = persistent(dir);
  fe_test::CapturingLogSink logs;
  options.hooks.log_sink = &logs;
  const auto engine = fe_test::make_engine(options);
  fe::ArtifactCatalog catalog = engine->artifacts();
  const fe::CatalogLoadReport& report = catalog.load_report();
  CHECK(report.artifacts == 2);
  CHECK(report.damaged == 1);
  CHECK(report.missing == 1);
  CHECK(report.orphans_removed == 2);
  CHECK_FALSE(fs::exists(staging / "run-9-123-main-a1-model.tmp"));
  CHECK(fs::exists(staging / "notes.txt"));
  CHECK_FALSE(fs::exists(fs::path(dir.path()) / ".catalog.tmp"));
  const fe::CatalogEntry damaged = catalog.entry(damaged_id).value();
  CHECK(damaged.info.state == fe::ArtifactState::Damaged);
  CHECK(damaged.info.problem.find("size") != std::string::npos);
  // No absolute path in the problem text.
  CHECK(damaged.info.problem.find(dir.path()) == std::string::npos);
  CHECK(catalog.entry(missing_id).value().info.state == fe::ArtifactState::Missing);
  const std::vector<std::string> messages = logs.messages();
  CHECK(std::any_of(messages.begin(), messages.end(), [](const std::string& message) {
    return message.find("is Damaged") != std::string::npos;
  }));
  CHECK(std::none_of(messages.begin(), messages.end(), [&dir](const std::string& message) {
    return message.find(dir.path()) != std::string::npos;
  }));
  // The damaged file is kept: neither the reload nor a sweep deletes it.
  CHECK(catalog.sweep().empty());
  CHECK(fe_test::read_file(damaged_path) == "tampered content");
  // Explicit removal still works.
  REQUIRE(catalog.remove(missing_id).ok());
  REQUIRE(catalog.remove(damaged_id).ok());
  CHECK_FALSE(fs::exists(damaged_path));
}

TEST_CASE("an index this version cannot read fails engine creation") {
  for (const std::string& index :
       {std::string("garbage\n"), std::string("flowengine-artifact-catalog 2 next_id=1\n"),
        std::string("flowengine-artifact-catalog 1 next_id=1\nid=1 name=x storage=File "
                    "path=../outside fnv=0\n"),
        std::string("flowengine-artifact-catalog 1 next_id=1\nid=1 name=x%2 storage=File "
                    "path=run-1/main/x fnv=0\n"),
        std::string("flowengine-artifact-catalog 1 next_id=1\nid=1 name=x storage=File "
                    "path=.staging/x fnv=0\n"),
        std::string("flowengine-artifact-catalog 1 next_id=3\nid=1 name=x storage=File "
                    "path=run-1/main/x fnv=0\nid=2 name=y storage=File path=run-1/main/x "
                    "fnv=0\n")}) {
    fe_test::ScratchDir dir;
    fe_test::write_file((fs::path(dir.path()) / ".catalog").string(), index);
    const fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create(persistent(dir));
    INFO(index);
    CHECK(engine.status().code() == StatusCode::DataLoss);
    // Nothing is overwritten.
    CHECK(fe_test::read_file((fs::path(dir.path()) / ".catalog").string()) == index);
  }
}

TEST_CASE("without persistence nothing is written or deleted in the directory") {
  fe_test::ScratchDir dir;
  const fs::path staging = fs::path(dir.path()) / ".staging";
  fs::create_directories(staging);
  fe_test::write_file((staging / "run-1-1-main-a1-x.tmp").string(), "another engine's");
  Producer producer;
  const auto engine = fe_test::make_engine(fe_test::artifact_engine(dir));
  (void)fe_test::run_to_end(*engine, producer.plan({}));
  CHECK(fs::exists(staging / "run-1-1-main-a1-x.tmp"));
  CHECK_FALSE(fs::exists(fs::path(dir.path()) / ".catalog"));
}

TEST_CASE("retention keeps the newest artifacts of a name and never referenced ones") {
  fe_test::ScratchDir dir;
  Producer producer;
  fe::ArtifactPolicy policy;
  policy.keep_last = 2;
  const auto engine = fe_test::make_engine(persistent(dir));
  fe::ArtifactCatalog catalog = engine->artifacts();
  std::vector<std::uint64_t> ids;
  std::vector<std::string> paths;
  for (int i = 0; i < 5; ++i) {
    const fe::PlanRunResult result = fe_test::run_to_end(*engine, producer.plan(policy));
    REQUIRE(result.outcome == RunOutcome::Succeeded);
    ids.push_back(model_id(result));
    paths.push_back(model_of(result).info().uri);
    if (i == 0) {
      REQUIRE(catalog.pin(ids[0]).ok());
    }
  }
  // Pinned #0 survives; #1 and #2 are gone; the newest two remain.
  CHECK(catalog.find(ids[0]).ok());
  CHECK(fe_test::file_exists(paths[0]));
  for (int i : {1, 2}) {
    CHECK(catalog.find(ids[i]).status().code() == StatusCode::NotFound);
    CHECK_FALSE(fe_test::file_exists(paths[i]));
  }
  CHECK(catalog.find(ids[3]).ok());
  CHECK(catalog.find(ids[4]).ok());

  // Unpinned, #0 has two newer artifacts of its name: the next sweep removes it.
  REQUIRE(catalog.unpin(ids[0]).ok());
  CHECK(catalog.sweep() == std::vector<std::uint64_t>{ids[0]});
  CHECK_FALSE(fe_test::file_exists(paths[0]));

  // keep-for: removed once expired and unreferenced (here at its own commit's sweep).
  fe::ArtifactPolicy brief;
  brief.keep_for_ns = 1;
  const fe::PlanRunResult result = fe_test::run_to_end(*engine, producer.plan(brief));
  CHECK(catalog.find(model_id(result)).status().code() == StatusCode::NotFound);
  CHECK_FALSE(fe_test::file_exists(model_of(result).info().uri));
}

TEST_CASE("failure cleanup Delete removes a failed Run's artifacts") {
  fe_test::ScratchDir dir;
  Producer producer;
  producer.fail_finalize = true;
  const auto engine = fe_test::make_engine(persistent(dir));
  fe::ArtifactPolicy remove;
  remove.failure_cleanup = fe::FailureCleanup::Delete;
  const fe::PlanRunResult failed = fe_test::run_to_end(*engine, producer.plan(remove, true));
  CHECK(failed.outcome == RunOutcome::MainSucceededFinalizeFailed);
  CHECK(engine->artifacts().find(model_id(failed)).status().code() == StatusCode::NotFound);
  CHECK_FALSE(fe_test::file_exists(model_of(failed).info().uri));
  // The default keeps them.
  const fe::PlanRunResult kept = fe_test::run_to_end(*engine, producer.plan({}, true));
  CHECK(engine->artifacts().find(model_id(kept)).ok());

  // keep_last does not trade a good copy for one its failing Run deletes afterwards.
  fe::ArtifactPolicy last;
  last.keep_last = 1;
  last.failure_cleanup = fe::FailureCleanup::Delete;
  producer.fail_finalize = false;
  const fe::PlanRunResult good = fe_test::run_to_end(*engine, producer.plan(last, true));
  REQUIRE(good.outcome == RunOutcome::Succeeded);
  producer.fail_finalize = true;
  const fe::PlanRunResult bad = fe_test::run_to_end(*engine, producer.plan(last, true));
  CHECK(bad.outcome == RunOutcome::MainSucceededFinalizeFailed);
  CHECK(engine->artifacts().find(model_id(bad)).status().code() == StatusCode::NotFound);
  CHECK(engine->artifacts().find(model_id(good)).ok());
  CHECK(fe_test::file_exists(model_of(good).info().uri));
}

TEST_CASE("a cross-Run binding binds the latest shareable artifact of an earlier Run") {
  fe_test::ScratchDir dir;
  Producer producer;
  std::uint64_t bound = 0;
  std::uint32_t references = 0;
  fe::ArtifactCatalog* catalog_ptr = nullptr;
  fe_test::add_step_type(producer.registry, "t.consume", [&](fe::ProcessContext& ctx) {
    const fe::Artifact artifact = ctx.phase().input_artifact("model");
    bound = artifact.valid() ? artifact.info().id : 0;
    if (artifact.valid() && catalog_ptr != nullptr) {
      references = catalog_ptr->references(bound).value();
    }
    return fe::Status();
  });
  const auto consumer_plan = [&](bool required) {
    fe::RunPlanBuilder builder("consumer");
    builder.set_phase(PhaseKind::Main, fe_test::step_graph(producer.registry, "c", "t.consume"))
        .add_binding(fe::PhaseBinding::previous_run_artifact(
            PhaseKind::Main, "model", PhaseKind::Main, "model", decl("model", StorageDomain::File),
            required));
    return fe_test::build_plan(builder);
  };
  const auto engine = fe_test::make_engine(persistent(dir));
  fe::ArtifactCatalog catalog = engine->artifacts();
  catalog_ptr = &catalog;
  // None yet: a required binding fails the phase, an optional one binds nothing.
  const fe::PlanRunResult none = fe_test::run_to_end(*engine, consumer_plan(true));
  CHECK(none.outcome == RunOutcome::MainFailed);
  CHECK(none.status.code() == StatusCode::FailedPrecondition);
  CHECK(fe_test::run_to_end(*engine, consumer_plan(false)).outcome == RunOutcome::Succeeded);
  CHECK(bound == 0);
  // Not shareable: still not bound.
  (void)fe_test::run_to_end(*engine, producer.plan({}));
  CHECK(fe_test::run_to_end(*engine, consumer_plan(true)).outcome == RunOutcome::MainFailed);
  fe::ArtifactPolicy shared;
  shared.shareable_across_runs = true;
  (void)fe_test::run_to_end(*engine, producer.plan(shared));
  const std::uint64_t latest = model_id(fe_test::run_to_end(*engine, producer.plan(shared)));
  const fe::PlanRunResult result = fe_test::run_to_end(*engine, consumer_plan(true));
  CHECK(result.outcome == RunOutcome::Succeeded);
  CHECK(bound == latest);
  // Held while the Run was active, released after.
  CHECK(references == 1);
  CHECK(catalog.references(latest).value() == 0);
}

TEST_CASE("plan validation of artifact policies and cross-Run bindings") {
  Producer producer;
  fe::PhaseOptions main;
  main.artifacts = {decl("model", StorageDomain::File)};
  const auto build = [&](const fe::PhaseOptions& options, const fe::PhaseBinding* binding) {
    fe::RunPlanBuilder builder("p");
    builder.set_phase(PhaseKind::Main, fe_test::step_graph(producer.registry, "m", "t.produce"),
                      options);
    if (binding != nullptr) {
      builder.add_binding(*binding);
    }
    return builder.build().status();
  };
  fe::PhaseOptions encrypted = main;
  encrypted.artifact_policies["model"].encryption = "aes-256";
  CHECK(build(encrypted, nullptr).code() == StatusCode::InvalidArgument);
  fe::PhaseOptions negative = main;
  negative.artifact_policies["model"].keep_for_ns = -1;
  CHECK(build(negative, nullptr).code() == StatusCode::InvalidArgument);
  fe::PhaseOptions undeclared = main;
  undeclared.artifact_policies["other"] = {};
  CHECK(build(undeclared, nullptr).code() == StatusCode::NotFound);
  // A cross-Run binding needs no producer phase in the plan, but only artifacts qualify.
  const fe::PhaseBinding cross = fe::PhaseBinding::previous_run_artifact(
      PhaseKind::Prepare, "calib", PhaseKind::Main, "calib", decl("calib", StorageDomain::File));
  CHECK(build(main, &cross).ok());
  fe::PhaseBinding value =
      fe::PhaseBinding::value(PhaseKind::Prepare, "k", PhaseKind::Main, "k", fe::ValueType::Int);
  value.cross_run = true;
  CHECK(build(main, &value).code() == StatusCode::InvalidArgument);
}

// ---- Artifacts of other engines (D11) ----

// Stands in for an engine manager: lists the artifacts of engine B's catalog and copies their
// files (corrupted, or not at all when "offline").
struct FakeFetcher {
  fe::ArtifactCatalog source;
  int exports = 0;
  int transfers = 0;
  bool offline = false;
  bool corrupt = false;

  fe::ArtifactFetcher fetcher() {
    return
        [this](const fe::ArtifactHandle& handle,
               const std::function<fe::Result<std::string>(const fe::ArtifactInfo&)>& destination)
            -> fe::Result<fe::ArtifactInfo> {
          if (offline) {
            return fe::Status(StatusCode::Unavailable, "engine 'b' is offline since its last poll");
          }
          if (handle.engine != source.engine_id()) {
            return fe::not_found_error("no peer engine has engine id '" + handle.engine + "'");
          }
          FE_ASSIGN_OR_RETURN(const fe::Artifact artifact, source.find(handle.id));
          ++exports;
          fe::ArtifactInfo listed = artifact.info();
          listed.uri.clear();
          FE_ASSIGN_OR_RETURN(const std::string path, destination(listed));
          if (!path.empty()) {
            ++transfers;
            std::string content = fe_test::read_file(artifact.info().uri);
            if (corrupt) {
              content[0] = static_cast<char>(content[0] ^ 1);
            }
            fe_test::write_file(path, content);
          }
          return listed;
        };
  }
};

// Main does nothing; Finalize reads the artifact bound as "model".
struct Consumer {
  fe::NodeRegistry registry;
  std::string content;
  std::uint64_t bound = 0;
  std::uint32_t references = 0;
  fe::ArtifactCatalog* catalog = nullptr;

  Consumer() {
    fe_test::add_step_type(registry, "t.main", [](fe::ProcessContext&) { return fe::Status(); });
    fe_test::add_step_type(registry, "t.read", [this](fe::ProcessContext& ctx) {
      const fe::Artifact artifact = ctx.phase().input_artifact("model");
      bound = artifact.valid() ? artifact.info().id : 0;
      content = artifact.valid() ? fe_test::read_file(artifact.info().uri) : std::string();
      references = artifact.valid() && catalog != nullptr ? *catalog->references(bound) : 0;
      return fe::Status();
    });
  }

  fe::RunPlan plan(const std::string& handle) {
    fe::PhaseBinding binding = fe::PhaseBinding::previous_run_artifact(
        PhaseKind::Main, "model", PhaseKind::Finalize, "model", decl("model", StorageDomain::File));
    binding.handle = handle;
    fe::RunPlanBuilder builder("consumer");
    builder.set_phase(PhaseKind::Main, fe_test::step_graph(registry, "m", "t.main"))
        .set_phase(PhaseKind::Finalize, fe_test::step_graph(registry, "f", "t.read"))
        .add_binding(binding);
    return fe_test::build_plan(builder);
  }
};

fe::EngineOptions named(const fe_test::ScratchDir& dir, const std::string& engine_id) {
  fe::EngineOptions options = persistent(dir);
  options.engine_id = engine_id;
  return options;
}

// Cached copies of `origin` in `catalog`.
std::vector<fe::CatalogEntry> copies_of(const fe::ArtifactCatalog& catalog,
                                        const std::string& origin) {
  std::vector<fe::CatalogEntry> out;
  for (const fe::CatalogEntry& entry : catalog.entries()) {
    if (entry.info.origin == origin) {
      out.push_back(entry);
    }
  }
  return out;
}

}  // namespace

TEST_CASE("a Finalize binds another engine's artifact by handle: fetched, verified, cached") {
  fe_test::ScratchDir dir_b;
  fe_test::ScratchDir dir_a;
  Producer producer;
  producer.content = fe_test::artifact_content(300'000);
  const auto engine_b = fe_test::make_engine(named(dir_b, "site-b"));
  fe::ArtifactPolicy exported;
  exported.shareable_across_runs = true;
  exported.remote_readable = true;
  const fe::Artifact original = model_of(fe_test::run_to_end(*engine_b, producer.plan(exported)));
  if (original.info().sha256.empty()) {
    MESSAGE("no SHA-256 on this platform: artifacts of other engines cannot be verified");
    return;
  }
  const std::string handle = engine_b->artifacts().handle(original.info().id);
  Consumer consumer;
  FakeFetcher fake{engine_b->artifacts()};
  {
    const auto engine_a = fe_test::make_engine(named(dir_a, "site-a"));
    fe::ArtifactCatalog catalog = engine_a->artifacts();
    consumer.catalog = &catalog;
    // Without a fetcher (an engine that is no engine manager) a foreign handle is refused.
    const fe::PlanRunResult refused = fe_test::run_to_end(*engine_a, consumer.plan(handle));
    CHECK(refused.outcome == RunOutcome::MainSucceededFinalizeFailed);
    CHECK(refused.status.code() == StatusCode::FailedPrecondition);
    CHECK(refused.status.message().find("cannot fetch artifacts of other engines") !=
          std::string::npos);

    catalog.set_fetcher(fake.fetcher());
    const fe::PlanRunResult first = fe_test::run_to_end(*engine_a, consumer.plan(handle));
    INFO(first.status.to_string());
    REQUIRE(first.outcome == RunOutcome::Succeeded);
    CHECK(consumer.content == producer.content);
    CHECK(consumer.references == 1);
    CHECK(fake.transfers == 1);
    const std::vector<fe::CatalogEntry> copies = copies_of(catalog, handle);
    REQUIRE(copies.size() == 1);
    const fe::ArtifactInfo& copy = copies[0].info;
    CHECK(copy.id == consumer.bound);
    CHECK(copy.name == "model");
    CHECK(copy.storage == StorageDomain::File);
    CHECK(copy.run_id == 0);
    CHECK(copy.sha256 == original.info().sha256);
    CHECK(copy.size == original.info().size);
    CHECK(copy.policy.keep_for_ns == fe::kCachedArtifactKeepForNs);
    CHECK_FALSE(copy.policy.shareable_across_runs);
    CHECK_FALSE(copy.policy.remote_readable);
    CHECK(catalog.relative_uri(copy) == "cache/" + std::to_string(copy.id));
    CHECK(copies[0].retains == 0);

    // The second use takes the cached copy: listed again, not transferred.
    REQUIRE(fe_test::run_to_end(*engine_a, consumer.plan(handle)).outcome == RunOutcome::Succeeded);
    CHECK(consumer.bound == copy.id);
    CHECK(fake.exports == 2);
    CHECK(fake.transfers == 1);
    // A cached copy is not this engine's to share: bound by its own handle, it is refused.
    CHECK(fe_test::run_to_end(*engine_a, consumer.plan(catalog.handle(copy.id)))
              .status.message()
              .find("not shareable") != std::string::npos);
  }
  // The copy and its origin survive a restart.
  const auto engine_a = fe_test::make_engine(named(dir_a, "site-a"));
  fe::ArtifactCatalog catalog = engine_a->artifacts();
  consumer.catalog = &catalog;
  catalog.set_fetcher(fake.fetcher());
  REQUIRE(copies_of(catalog, handle).size() == 1);
  REQUIRE(fe_test::run_to_end(*engine_a, consumer.plan(handle)).outcome == RunOutcome::Succeeded);
  CHECK(fake.transfers == 1);
  CHECK(consumer.content == producer.content);
}

TEST_CASE("a foreign artifact that is not exported, unreachable or corrupted is not cached") {
  fe_test::ScratchDir dir_b;
  fe_test::ScratchDir dir_a;
  Producer producer;
  const auto engine_b = fe_test::make_engine(named(dir_b, "site-b"));
  fe::ArtifactPolicy exported;
  exported.shareable_across_runs = true;
  exported.remote_readable = true;
  const fe::Artifact original = model_of(fe_test::run_to_end(*engine_b, producer.plan(exported)));
  if (original.info().sha256.empty()) {
    MESSAGE("no SHA-256 on this platform: artifacts of other engines cannot be verified");
    return;
  }
  fe::ArtifactPolicy local;
  local.shareable_across_runs = true;
  const fe::Artifact hidden = model_of(fe_test::run_to_end(*engine_b, producer.plan(local)));
  const auto engine_a = fe_test::make_engine(named(dir_a, "site-a"));
  fe::ArtifactCatalog catalog = engine_a->artifacts();
  FakeFetcher fake{engine_b->artifacts()};
  catalog.set_fetcher(fake.fetcher());
  Consumer consumer;
  const auto failure = [&](const std::string& handle) {
    const fe::PlanRunResult result = fe_test::run_to_end(*engine_a, consumer.plan(handle));
    CHECK(result.outcome == RunOutcome::MainSucceededFinalizeFailed);
    CHECK(result.status.message().find(handle) != std::string::npos);
    CHECK(result.status.message().find(dir_a.path()) == std::string::npos);
    return result.status.message();
  };
  const std::string handle = engine_b->artifacts().handle(original.info().id);

  // Not remote readable on B: refused before anything is fetched.
  CHECK(failure(engine_b->artifacts().handle(hidden.info().id)).find("not exported") !=
        std::string::npos);
  // B offline: the Run fails like any unavailable required binding.
  fake.offline = true;
  CHECK(failure(handle).find("offline") != std::string::npos);
  fake.offline = false;
  // An engine no peer has.
  CHECK(failure("artifact://site-z/1").find("site-z") != std::string::npos);
  // A copy that does not match the original is rejected and deleted.
  fake.corrupt = true;
  CHECK(failure(handle).find("not cached") != std::string::npos);
  CHECK(fake.transfers == 1);
  CHECK(copies_of(catalog, handle).empty());
  for (const std::string& file : dir_a.files()) {
    CAPTURE(file);
    CHECK(file.find("cache-") == std::string::npos);
    CHECK(file.find(std::string(1, fs::path::preferred_separator) + "cache" +
                    std::string(1, fs::path::preferred_separator)) == std::string::npos);
  }
  // A contract that differs: refused, nothing fetched.
  fake.corrupt = false;
  fe::PhaseBinding other = fe::PhaseBinding::previous_run_artifact(
      PhaseKind::Main, "blob", PhaseKind::Finalize, "model", decl("model", StorageDomain::File));
  other.handle = handle;
  fe::RunPlanBuilder builder("other");
  builder.set_phase(PhaseKind::Main, fe_test::step_graph(consumer.registry, "m", "t.main"))
      .set_phase(PhaseKind::Finalize, fe_test::step_graph(consumer.registry, "f", "t.read"))
      .add_binding(other);
  const fe::PlanRunResult mismatched = fe_test::run_to_end(*engine_a, fe_test::build_plan(builder));
  CHECK(mismatched.status.message().find("is named 'model', not 'blob'") != std::string::npos);
  CHECK(fake.transfers == 1);
  CHECK(catalog.entries().empty());
}

TEST_CASE("a cached copy is no newer version for this engine's keep_last") {
  fe_test::ScratchDir dir_b;
  fe_test::ScratchDir dir_a;
  Producer producer;
  const auto engine_b = fe_test::make_engine(named(dir_b, "site-b"));
  fe::ArtifactPolicy exported;
  exported.shareable_across_runs = true;
  exported.remote_readable = true;
  const fe::Artifact original = model_of(fe_test::run_to_end(*engine_b, producer.plan(exported)));
  if (original.info().sha256.empty()) {
    MESSAGE("no SHA-256 on this platform: artifacts of other engines cannot be verified");
    return;
  }
  const auto engine_a = fe_test::make_engine(named(dir_a, "site-a"));
  fe::ArtifactCatalog catalog = engine_a->artifacts();
  // A's own "model" (same name and type as B's), keep the last one.
  fe::ArtifactPolicy keep_one;
  keep_one.keep_last = 1;
  const std::uint64_t own = model_id(fe_test::run_to_end(*engine_a, producer.plan(keep_one)));
  FakeFetcher fake{engine_b->artifacts()};
  catalog.set_fetcher(fake.fetcher());
  Consumer consumer;
  REQUIRE(fe_test::run_to_end(*engine_a,
                              consumer.plan(engine_b->artifacts().handle(original.info().id)))
              .outcome == RunOutcome::Succeeded);
  CHECK(catalog.sweep().empty());
  CHECK(catalog.find(own).ok());
}

TEST_CASE("plan validation of cross-Run bindings by handle") {
  Producer producer;
  const auto build = [&](const fe::PhaseBinding& binding) {
    fe::RunPlanBuilder builder("p");
    builder.set_phase(PhaseKind::Main, fe_test::step_graph(producer.registry, "m", "t.produce"))
        .add_binding(binding);
    return builder.build().status();
  };
  fe::PhaseBinding binding = fe::PhaseBinding::previous_run_artifact(
      PhaseKind::Main, "model", PhaseKind::Main, "model", decl("model", StorageDomain::File));
  binding.handle = "artifact://site-b/3";
  CHECK(build(binding).ok());
  fe::PhaseBinding malformed = binding;
  malformed.handle = "artifact://site-b/";
  CHECK(build(malformed).code() == StatusCode::InvalidArgument);
  fe::PhaseBinding memory = binding;
  memory.storage = StorageDomain::Memory;
  CHECK(build(memory).code() == StatusCode::InvalidArgument);
  fe::PhaseBinding same_run = binding;
  same_run.cross_run = false;
  CHECK(build(same_run).code() == StatusCode::InvalidArgument);
}

TEST_CASE("artifact handles name an artifact by engine ID and catalog id") {
  CHECK(fe::format_artifact_handle("engine-a", 12) == "artifact://engine-a/12");
  const fe::Result<fe::ArtifactHandle> parsed = fe::parse_artifact_handle("artifact://e.1_b/42");
  REQUIRE(parsed.ok());
  CHECK(parsed->engine == "e.1_b");
  CHECK(parsed->id == 42);
  for (const char* bad :
       {"", "artifact://", "artifact://e", "artifact://e/", "artifact:///3", "artifact://e/0",
        "artifact://e/07", "artifact://e/3/", "artifact://e/3x", "artifact://e f/3",
        "artifact://e/18446744073709551616", "file:///tmp/x", "run-3/main/model"}) {
    CAPTURE(bad);
    CHECK(fe::parse_artifact_handle(bad).status().code() == StatusCode::InvalidArgument);
  }
  CHECK(fe::valid_engine_id(std::string(64, 'a')));
  CHECK_FALSE(fe::valid_engine_id(std::string(65, 'a')));
  CHECK_FALSE(fe::valid_engine_id("a/b"));

  fe_test::ScratchDir dir;
  fe::EngineOptions options = fe_test::artifact_engine(dir);
  CHECK(fe_test::make_engine(options)->artifacts().engine_id() == fe::kDefaultEngineId);
  options.engine_id = "site-7";
  const auto engine = fe_test::make_engine(options);
  CHECK(engine->artifacts().engine_id() == "site-7");
  CHECK(engine->artifacts().handle(3) == "artifact://site-7/3");
  options.engine_id = "bad id";
  CHECK(fe::Engine::create(options).status().code() == StatusCode::InvalidArgument);
}
