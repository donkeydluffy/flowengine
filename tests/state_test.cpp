// State stores, namespaces, checkpoints, restore and state migration (PRD §14.1-14.2,
// §24.1 #11).
#include "flowengine/state.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "internal/input_group.h"
#include "internal/state_services.h"
#include "run_support.h"
#include "stream_support.h"
#include "test_support.h"

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;

fe::StateBlob blob(const std::string& text) {
  return {text.begin(), text.end()};
}

fe::StateBlob u64_blob(std::uint64_t value) {
  fe::StateBlob out(sizeof(value));
  std::memcpy(out.data(), &value, sizeof(value));
  return out;
}

std::uint64_t u64_of(const fe::StateBlob& data) {
  std::uint64_t value = 0;
  REQUIRE(data.size() == sizeof(value));
  std::memcpy(&value, data.data(), sizeof(value));
  return value;
}

void check_store(fe::StateStore& store) {
  REQUIRE(store.write("p/run-1/n/a", blob("one")).ok());
  REQUIRE(store.write("p/run-1/n/b", blob("two")).ok());
  REQUIRE(store.write("p/run-1/nb/a", blob("other node")).ok());
  REQUIRE(store.write("p/run-2/n/a", blob("other run")).ok());
  CHECK(*store.read("p/run-1/n/a") == blob("one"));
  REQUIRE(store.write("p/run-1/n/a", blob("replaced")).ok());
  CHECK(*store.read("p/run-1/n/a") == blob("replaced"));
  CHECK(*store.read("p/run-2/n/a") == blob("other run"));
  REQUIRE(store.write("p/empty", {}).ok());
  CHECK(store.read("p/empty")->empty());
  CHECK(store.read("p/missing").status().code() == fe::StatusCode::NotFound);

  const auto keys = store.list("p/run-1/n");
  REQUIRE(keys.ok());
  CHECK(*keys == std::vector<std::string>{"p/run-1/n/a", "p/run-1/n/b"});  // not "nb"
  CHECK(store.list("p/run-3")->empty());
  CHECK(store.list("p")->size() == 5);

  REQUIRE(store.remove("p/run-1/n/a").ok());
  REQUIRE(store.remove("p/run-1/n/a").ok());  // absent: OK
  CHECK(store.read("p/run-1/n/a").status().code() == fe::StatusCode::NotFound);

  for (const char* bad : {"", "/a", "a//b", "a/../b", "a/./b", "a/b c"}) {
    CAPTURE(bad);
    CHECK(store.write(bad, blob("x")).code() == fe::StatusCode::InvalidArgument);
  }
}

// ---- Node types of the restore graph ----

struct StateProbe {
  std::mutex mutex;
  // Final results of every run that flushed: the sink's values and the sum.
  std::vector<std::vector<std::int64_t>> finals;
  std::vector<std::int64_t> sums;
  std::atomic<std::uint64_t> sunk{0};
  // Restored source state: record value and checkpointed position, per source.
  std::vector<std::pair<std::uint64_t, std::uint64_t>> restored;
  std::atomic<bool> fail_snapshot{false};
};

constexpr std::uint64_t kCount = 400;

// "s.src": `kCount` packets with metadata key/value. Left: key k at step k. Right: key k + 5
// at step k, the keys 0..4 last. Checkpointable: record "next".
class KeyedSource final : public fe::Node {
 public:
  KeyedSource(StateProbe* probe, bool right) : probe_(probe), right_(right) {}

  static fe::NodeDescriptor descriptor(const std::string& type) {
    fe::NodeDescriptor d = fe_test::describe(type, {}, {"out"});
    d.state = fe::StateKind::Checkpointable;
    d.source_recovery = fe::SourceRecovery::Offset;
    d.recovery = fe::RecoveryCapability::AtLeastOnce;
    return d;
  }

  fe::Status initialize_state(fe::InitializeStateContext& ctx) override {
    if (!ctx.restoring()) {
      return {};
    }
    const fe::StateBlob* next = ctx.record("next");
    const fe::SourceCheckpoint* position = ctx.source_position();
    if (next == nullptr || position == nullptr) {
      return fe::failed_precondition_error("restore without source state");
    }
    restored_next_ = u64_of(*next);
    const std::scoped_lock lock(probe_->mutex);
    probe_->restored.emplace_back(restored_next_, position->position.offset);
    return {};
  }
  fe::Status start(fe::LifecycleContext&) override {
    next_ = restored_next_;
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    std::this_thread::sleep_for(std::chrono::microseconds(300));
    const std::uint64_t n = next_;
    if (n >= kCount) {
      ctx.source_done();
      return {};
    }
    std::int64_t key = static_cast<std::int64_t>(n);
    if (right_) {
      key = n + 5 < kCount ? static_cast<std::int64_t>(n + 5)
                           : static_cast<std::int64_t>(n + 5 - kCount);
    }
    fe::Packet packet;
    packet.header().sequence = n;
    (void)packet.metadata().set_int("key", key);
    (void)packet.metadata().set_int("value", right_ ? key * 7 : key);
    const fe::Status status = ctx.emit(0, std::move(packet));
    if (!status.ok()) {
      return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
    }
    next_ = n + 1;
    fe::SourcePosition position;
    position.offset = next_;
    position.total = kCount;
    FE_RETURN_IF_ERROR(ctx.report_position(position));
    if (next_ >= kCount) {
      ctx.source_done();
    }
    return {};
  }
  fe::Status snapshot(fe::SnapshotContext& ctx) override {
    return ctx.write_state("next", u64_blob(next_));
  }

 private:
  StateProbe* probe_;
  bool right_;
  std::uint64_t restored_next_ = 0;
  std::uint64_t next_ = 0;
};

// "s.join": ExactKey on "key"; emits value = left * 1000 + right. Matcher state only.
class JoinNode final : public fe::Node {
 public:
  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d = fe_test::describe("s.join", {"left", "right"}, {"out"});
    fe::InputGroupDescriptor group;
    group.id = "by_key";
    group.ports = {"left", "right"};
    group.defaults = fe::InputGroupConfig::exact_key({fe::PacketField::metadata("key")});
    // Data from before and after a config change must still join.
    group.defaults.epoch_rule = fe::EpochRule::Ignore;
    // Room for the skew between the two sources (left keys 0..4 wait until the end).
    group.defaults.max_packets = 4096;
    d.input_groups = {group};
    d.recovery = fe::RecoveryCapability::TransactionalIdempotent;
    return d;
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    const std::int64_t left = *ctx.input(0)->metadata().get<std::int64_t>("value");
    const std::int64_t right = *ctx.input(1)->metadata().get<std::int64_t>("value");
    fe::Packet out;
    (void)out.metadata().set_int("value", left * 1000 + right);
    const fe::Status status = ctx.emit(0, std::move(out));
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  }
};

// "s.sum": running sum of value * scale (Hot parameter), forwarded unchanged.
class SumNode final : public fe::Node {
 public:
  explicit SumNode(StateProbe* probe) : probe_(probe) {}
  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d = fe_test::describe("s.sum", {"in"}, {"out"});
    d.state = fe::StateKind::Checkpointable;
    d.recovery = fe::RecoveryCapability::TransactionalIdempotent;
    fe::ParamSpec scale;
    scale.id = "scale";
    scale.type = fe::ParamType::Int;
    scale.default_value = std::int64_t{1};
    scale.update_mode = fe::UpdateMode::Hot;
    d.params = {scale};
    return d;
  }
  fe::Status initialize_state(fe::InitializeStateContext& ctx) override {
    if (const fe::StateBlob* sum = ctx.record("sum")) {
      sum_ = static_cast<std::int64_t>(u64_of(*sum));
    }
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    sum_ += *ctx.input(0)->metadata().get<std::int64_t>("value") *
            *ctx.config().values.get<std::int64_t>("scale");
    const fe::Status status = ctx.emit(0, ctx.input_ref(0));
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  }
  fe::Status flush(fe::ProcessContext&) override {
    const std::scoped_lock lock(probe_->mutex);
    probe_->sums.push_back(sum_);
    return {};
  }
  fe::Status snapshot(fe::SnapshotContext& ctx) override {
    return ctx.write_state("sum", u64_blob(static_cast<std::uint64_t>(sum_)));
  }

 private:
  StateProbe* probe_;
  std::int64_t sum_ = 0;
};

// "s.sink": keeps every value (Checkpointable sink state).
class ValueSink final : public fe::Node {
 public:
  explicit ValueSink(StateProbe* probe) : probe_(probe) {}
  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d = fe_test::describe("s.sink", {"in"}, {});
    d.state = fe::StateKind::Checkpointable;
    d.recovery = fe::RecoveryCapability::TransactionalIdempotent;
    return d;
  }
  fe::Status initialize_state(fe::InitializeStateContext& ctx) override {
    if (const fe::StateBlob* data = ctx.record("values")) {
      values_.resize(data->size() / sizeof(std::int64_t));
      std::memcpy(values_.data(), data->data(), data->size());
    }
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    values_.push_back(*ctx.input(0)->metadata().get<std::int64_t>("value"));
    probe_->sunk.fetch_add(1);
    return {};
  }
  fe::Status flush(fe::ProcessContext&) override {
    std::vector<std::int64_t> sorted = values_;
    std::sort(sorted.begin(), sorted.end());
    const std::scoped_lock lock(probe_->mutex);
    probe_->finals.push_back(std::move(sorted));
    return {};
  }
  fe::Status snapshot(fe::SnapshotContext& ctx) override {
    if (probe_->fail_snapshot.load()) {
      return fe::internal_error("disk full");
    }
    fe::StateBlob data(values_.size() * sizeof(std::int64_t));
    if (!data.empty()) {
      std::memcpy(data.data(), values_.data(), data.size());
    }
    return ctx.write_state("values", std::move(data));
  }

 private:
  StateProbe* probe_;
  std::vector<std::int64_t> values_;
};

void register_state_types(fe::NodeRegistry& registry, StateProbe& probe) {
  StateProbe* p = &probe;
  REQUIRE(registry
              .register_node(KeyedSource::descriptor("s.left"),
                             [p] { return std::unique_ptr<fe::Node>(new KeyedSource(p, false)); })
              .ok());
  REQUIRE(registry
              .register_node(KeyedSource::descriptor("s.right"),
                             [p] { return std::unique_ptr<fe::Node>(new KeyedSource(p, true)); })
              .ok());
  REQUIRE(registry
              .register_node(JoinNode::descriptor(),
                             [] { return std::unique_ptr<fe::Node>(new JoinNode()); })
              .ok());
  REQUIRE(registry
              .register_node(SumNode::descriptor(),
                             [p] { return std::unique_ptr<fe::Node>(new SumNode(p)); })
              .ok());
  REQUIRE(registry
              .register_node(ValueSink::descriptor(),
                             [p] { return std::unique_ptr<fe::Node>(new ValueSink(p)); })
              .ok());
}

fe::GraphRevision restore_graph(const fe::NodeRegistry& registry) {
  fe::GraphBuilder builder("restore", registry);
  builder.add_node("left", "s.left")
      .add_node("right", "s.right")
      .add_node("join", "s.join")
      .add_node("sum", "s.sum")
      .add_node("sink", "s.sink")
      .connect({"left", "out"}, {"join", "left"})
      .connect({"right", "out"}, {"join", "right"})
      .connect({"join", "out"}, {"sum", "in"})
      .connect({"sum", "out"}, {"sink", "in"});
  return fe_test::build(builder);
}

fe::RunOptions batch() {
  return fe_test::stream_options(fe::RunMode::FiniteBatch);
}

// Runs the graph until about a third of the data reached the sink, takes a checkpoint
// (after a config transaction, so the epoch is 2), then aborts the run.
fe::CheckpointInfo interrupted_run(fe::Engine& engine, const fe::GraphRevision& graph,
                                   const std::shared_ptr<fe::StateStore>& store, StateProbe& probe,
                                   std::uint64_t membership_epoch = 0) {
  fe::InstanceOptions options;
  options.state_store = store;
  options.project = "acme";
  options.membership_epoch = membership_epoch;
  auto created = engine.instantiate(graph, options);
  REQUIRE(created.ok());
  std::unique_ptr<fe::GraphInstance> instance = std::move(created).value();
  CHECK(instance->checkpoint().status().code() == fe::StatusCode::FailedPrecondition);
  probe.sunk = 0;
  REQUIRE(instance->start(batch()).ok());
  REQUIRE(fe_test::eventually([&] { return probe.sunk.load() >= kCount / 6; }));
  fe::ConfigTransaction txn;
  txn.expected_epoch = 1;
  txn.set["sum"].set("scale", std::int64_t{1});
  const auto commit = instance->commit_config(txn);
  REQUIRE(commit.ok());
  REQUIRE(instance->wait_config(2, 30 * kSecond).ok());
  REQUIRE(fe_test::eventually([&] { return probe.sunk.load() >= kCount / 3; }));
  fe::CheckpointRequest request;
  request.name = "mid-run";
  request.timeout_ns = 30 * kSecond;
  const fe::Result<fe::CheckpointInfo> info = instance->checkpoint(request);
  INFO(info.status().to_string());
  REQUIRE(info.ok());
  (void)instance->stop(fe::StopRequest::abort());  // a "crash" after the checkpoint
  (void)fe_test::wait_result(*instance);
  return *info;
}

// Rewrites the checkpoint at `location` as a release before Membership Epochs wrote it:
// manifest format 1 (no epoch after the Config Epoch) and buffered Input Group packets that
// were never stamped with one.
void write_format1_manifest(fe::StateStore& store, const std::string& location) {
  fe::StateBlob manifest = store.read(location + "/manifest").value();
  const auto text_bytes = [&manifest](std::size_t at) {
    std::uint64_t size = 0;
    std::memcpy(&size, manifest.data() + at, sizeof size);
    return sizeof size + static_cast<std::size_t>(size);
  };
  std::size_t at = 4 + 4 + 8;  // magic, version, id
  at += text_bytes(at);        // name
  at += text_bytes(at);        // location
  at += text_bytes(at);        // graph
  at += 8 + 8 + 8;             // graph revision, run id, Config Epoch
  manifest.erase(manifest.begin() + static_cast<std::ptrdiff_t>(at),
                 manifest.begin() + static_cast<std::ptrdiff_t>(at + 8));
  const std::uint32_t version = 1;
  std::memcpy(manifest.data() + 4, &version, sizeof version);
  REQUIRE(store.write(location + "/manifest", manifest).ok());
}

std::size_t unstamp_group_packets(fe::StateStore& store, const std::string& location) {
  const auto manifest = fe::detail::read_manifest(store, location);
  REQUIRE(manifest.ok());
  const fe::BufferPool pool = fe_test::make_pool(4096, 64);
  std::size_t unstamped = 0;
  for (const fe::detail::ManifestNode& node : manifest->nodes) {
    if (node.groups_key.empty()) {
      continue;
    }
    auto groups = fe::detail::decode_groups(store.read(node.groups_key).value(), pool);
    REQUIRE(groups.ok());
    for (fe::detail::GroupSnapshot& group : *groups) {
      for (fe::detail::GroupSnapshot::Port& port : group.ports) {
        for (fe::PacketRef& packet : port.packets) {
          auto old = std::make_shared<fe::Packet>(*packet);
          old->header().membership_epoch = 0;
          packet = std::move(old);
          ++unstamped;
        }
      }
    }
    REQUIRE(store.write(node.groups_key, fe::detail::encode_groups(*groups)).ok());
  }
  return unstamped;
}

}  // namespace

TEST_CASE("Memory and file state stores round-trip records and keep them apart") {
  SUBCASE("memory") {
    const std::shared_ptr<fe::StateStore> store = fe::make_memory_state_store();
    check_store(*store);
  }
  SUBCASE("file") {
    fe_test::ScratchDir dir;
    {
      auto store = fe::make_file_state_store(dir.path());
      REQUIRE(store.ok());
      check_store(**store);
    }
    // Records survive the store object (another process would read them the same way),
    // and no temporary file is left behind by the atomic writes.
    auto reopened = fe::make_file_state_store(dir.path());
    REQUIRE(reopened.ok());
    CHECK(*(*reopened)->read("p/run-1/n/b") == blob("two"));
    for (const std::string& file : dir.files()) {
      CHECK(file.find(".tmp-") == std::string::npos);
    }
    CHECK(fe::make_file_state_store("").status().code() == fe::StatusCode::InvalidArgument);
  }
}

TEST_CASE("State namespaces separate projects, runs, phases, nodes, versions and keys") {
  fe::StateNamespace ns;
  ns.project = "acme";
  ns.run_plan_revision = 3;
  ns.graph = "scan graph";
  ns.graph_revision = 7;
  ns.deployment = "line-1";
  ns.run_id = 12;
  ns.phase = "main";
  ns.node = "fuse";
  ns.schema_version = 2;
  ns.stream_key = 5;
  const auto path = ns.path();
  REQUIRE(path.ok());
  CHECK(*path == "acme/plan-3/scan_graph@7/line-1/run-12/main/fuse/v2/key-5");
  CHECK(fe::validate_state_key(*path).ok());
  fe::StateNamespace other_run = ns;
  other_run.run_id = 13;
  fe::StateNamespace other_node = ns;
  other_node.node = "mesh";
  CHECK(*other_run.path() != *path);
  CHECK(*other_node.path() != *path);
  ns.node = "bad/node";
  CHECK(ns.path().status().code() == fe::StatusCode::InvalidArgument);
}

TEST_CASE(
    "A checkpoint records graph, epoch, barrier and source ranges, and restores a batch run") {
  StateProbe probe;
  fe::NodeRegistry registry;
  register_state_types(registry, probe);
  const fe::GraphRevision graph = restore_graph(registry);

  // Reference: an uninterrupted run.
  std::vector<std::int64_t> expected;
  std::int64_t expected_sum = 0;
  {
    auto engine = fe_test::make_engine();
    auto instance = fe_test::instantiate(*engine, graph);
    const auto result = instance->run_finite_batch(batch());
    REQUIRE(result.ok());
    INFO(result->status.to_string());
    REQUIRE(result->status.ok());
    const std::scoped_lock lock(probe.mutex);
    REQUIRE(probe.finals.size() == 1);
    expected = probe.finals.back();
    expected_sum = probe.sums.back();
    REQUIRE(expected.size() == kCount);
    probe.finals.clear();
    probe.sums.clear();
  }

  fe_test::ScratchDir dir;
  auto file_store = fe::make_file_state_store(dir.path());
  REQUIRE(file_store.ok());
  for (const bool use_file : {false, true}) {
    CAPTURE(use_file);
    const std::shared_ptr<fe::StateStore> store =
        use_file ? *file_store : fe::make_memory_state_store();
    fe::CheckpointInfo info;
    {
      auto engine = fe_test::make_engine();
      info = interrupted_run(*engine, graph, store, probe);
    }
    // Metadata (FR-STATE-003).
    CHECK(info.id == 1);
    CHECK(info.name == "mid-run");
    CHECK(info.graph == "restore");
    CHECK(info.graph_revision == graph.revision());
    CHECK(info.config_epoch == 2);
    CHECK(info.membership_epoch == 1);
    CHECK(info.barrier_id != 0);
    CHECK(info.barrier_name == "mid-run");
    CHECK(info.run_id != 0);
    CHECK(info.completed_ns > 0);
    CHECK(info.location.rfind("acme/plan-0/restore@", 0) == 0);
    REQUIRE(info.sources.size() == 2);
    for (const fe::SourceCheckpoint& source : info.sources) {
      CHECK(source.recovery == fe::SourceRecovery::Offset);
      CHECK(source.has_position);
      CHECK(source.position.offset > 0);
      CHECK(source.position.offset < kCount);
    }
    REQUIRE(info.nodes.size() == 5);
    CHECK(info.nodes[0].node == "left");
    CHECK(info.nodes[0].type_id == "s.left");
    CHECK(info.nodes[0].records == 1);
    CHECK(info.nodes[0].config_epoch == 2);
    CHECK(info.nodes[2].node == "join");
    CHECK(info.nodes[2].records == 0);
    CHECK(info.nodes[2].buffered_packets >= 5);  // unmatched keys are matcher state
    CHECK(info.nodes[4].records == 1);
    CHECK(info.guarantee == fe::RecoveryCapability::AtLeastOnce);
    CHECK_FALSE(info.exactly_once);
    const auto read = fe::read_checkpoint(*store, info.location);
    REQUIRE(read.ok());
    CHECK(read->barrier_id == info.barrier_id);
    CHECK(read->membership_epoch == 1);
    CHECK(read->sources.size() == 2);
    // Records live in the namespace of their node.
    const auto keys = store->list(info.location.substr(0, info.location.find("/fe.checkpoints")));
    REQUIRE(keys.ok());
    CHECK(std::any_of(keys->begin(), keys->end(), [](const std::string& key) {
      return key.find("/sink/v1/key-0/checkpoint-1-") != std::string::npos && key.size() > 7 &&
             key.compare(key.size() - 7, 7, "/values") == 0;
    }));
    // Keys carry a stamp besides the id: a restored process taking its own checkpoint 1
    // never overwrites the one it restored from.
    CHECK(info.location.find("/fe.checkpoints/1-") != std::string::npos);

    // Restore on a new engine: sources resume from their offsets, nodes and matchers
    // from their state, and the result equals the uninterrupted run.
    {
      const std::scoped_lock lock(probe.mutex);
      probe.finals.clear();
      probe.sums.clear();
      probe.restored.clear();
    }
    auto engine = fe_test::make_engine();
    fe::InstanceOptions options;
    options.state_store = store;
    options.project = "acme";
    options.restore_from = info.location;
    auto restored = engine->instantiate(graph, options);
    INFO(restored.status().to_string());
    REQUIRE(restored.ok());
    CHECK((*restored)->config_epoch() == 2);
    const auto provenance = (*restored)->config_provenance("sum");
    REQUIRE(provenance.ok());
    CHECK((*provenance)[0].runtime_epoch == 2);
    const auto result = (*restored)->run_finite_batch(batch());
    REQUIRE(result.ok());
    REQUIRE(result->status.ok());
    const std::scoped_lock lock(probe.mutex);
    REQUIRE(probe.restored.size() == 2);
    for (const auto& source : probe.restored) {
      CHECK(source.first == source.second);  // node record == checkpointed Source Offset
    }
    REQUIRE(probe.finals.size() == 1);
    CHECK(probe.finals.back() == expected);
    CHECK(probe.sums.back() == expected_sum);
  }

  // A location without a checkpoint is refused.
  auto engine = fe_test::make_engine();
  fe::InstanceOptions options;
  options.state_store = fe::make_memory_state_store();
  options.restore_from = "acme/nothing/here";
  CHECK(engine->instantiate(graph, options).status().code() == fe::StatusCode::NotFound);
}

TEST_CASE("The Membership Epoch is assigned at instantiation and kept by checkpoints") {
  StateProbe probe;
  fe::NodeRegistry registry;
  register_state_types(registry, probe);
  const fe::GraphRevision graph = restore_graph(registry);
  const std::shared_ptr<fe::StateStore> store = fe::make_memory_state_store();
  fe::CheckpointInfo info;
  {
    auto engine = fe_test::make_engine();
    info = interrupted_run(*engine, graph, store, probe, 4);
  }
  CHECK(info.membership_epoch == 4);
  const auto read = fe::read_checkpoint(*store, info.location);
  REQUIRE(read.ok());
  CHECK(read->membership_epoch == 4);

  auto engine = fe_test::make_engine();
  // A fresh instance is at 1, or at the epoch it is given.
  CHECK(fe_test::instantiate(*engine, graph)->membership_epoch() == 1);
  fe::InstanceOptions options;
  options.membership_epoch = 7;
  auto given = engine->instantiate(graph, options);
  REQUIRE(given.ok());
  CHECK((*given)->membership_epoch() == 7);
  CHECK((*given)->progress().membership_epoch == 7);
  // A restore continues the checkpoint's epoch unless it is given a new one (a membership
  // change).
  options.state_store = store;
  options.project = "acme";
  options.restore_from = info.location;
  options.membership_epoch = 0;
  auto restored = engine->instantiate(graph, options);
  REQUIRE(restored.ok());
  CHECK((*restored)->membership_epoch() == 4);
  restored->reset();
  options.membership_epoch = 5;
  auto changed = engine->instantiate(graph, options);
  REQUIRE(changed.ok());
  CHECK((*changed)->membership_epoch() == 5);
  changed->reset();

  // A manifest written before Membership Epochs (format 1: no epoch after the Config Epoch)
  // still reads, as epoch 0, and restores at epoch 1.
  write_format1_manifest(*store, info.location);
  const auto old = fe::read_checkpoint(*store, info.location);
  INFO(old.status().to_string());
  REQUIRE(old.ok());
  CHECK(old->membership_epoch == 0);
  CHECK(old->config_epoch == 2);
  CHECK(old->nodes.size() == 5);
  options.membership_epoch = 0;
  auto from_old = engine->instantiate(graph, options);
  INFO(from_old.status().to_string());
  REQUIRE(from_old.ok());
  CHECK((*from_old)->membership_epoch() == 1);
}

TEST_CASE("Input Group packets of a format-1 checkpoint join under the Membership Epoch rule") {
  StateProbe probe;
  fe::NodeRegistry registry;
  register_state_types(registry, probe);
  // The join of restore_graph(), matching only packets of one Config and Membership Epoch.
  fe::NodeDescriptor join = JoinNode::descriptor();
  join.type_id = "s.join_epoch";
  join.input_groups[0].defaults.epoch_rule = fe::EpochRule::SameConfigAndMembershipEpoch;
  REQUIRE(
      registry.register_node(join, [] { return std::unique_ptr<fe::Node>(new JoinNode()); }).ok());
  fe::GraphBuilder builder("restore", registry);
  builder.add_node("left", "s.left")
      .add_node("right", "s.right")
      .add_node("join", "s.join_epoch")
      .add_node("sum", "s.sum")
      .add_node("sink", "s.sink")
      .connect({"left", "out"}, {"join", "left"})
      .connect({"right", "out"}, {"join", "right"})
      .connect({"join", "out"}, {"sum", "in"})
      .connect({"sum", "out"}, {"sink", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);

  std::vector<std::int64_t> expected;
  {
    auto engine = fe_test::make_engine();
    auto instance = fe_test::instantiate(*engine, graph);
    const auto result = instance->run_finite_batch(batch());
    REQUIRE(result.ok());
    REQUIRE(result->status.ok());
    const std::scoped_lock lock(probe.mutex);
    REQUIRE(probe.finals.size() == 1);
    expected = probe.finals.back();
    REQUIRE(expected.size() == kCount);
    probe.finals.clear();
    probe.sums.clear();
  }

  // A checkpoint taken mid-run, with keys waiting in the join, as a release before Membership
  // Epochs wrote it.
  const std::shared_ptr<fe::StateStore> store = fe::make_memory_state_store();
  fe::CheckpointInfo info;
  {
    auto engine = fe_test::make_engine();
    fe::InstanceOptions options;
    options.state_store = store;
    options.project = "acme";
    auto instance = engine->instantiate(graph, options);
    REQUIRE(instance.ok());
    probe.sunk = 0;
    REQUIRE((*instance)->start(batch()).ok());
    REQUIRE(fe_test::eventually([&] { return probe.sunk.load() >= kCount / 3; }));
    fe::CheckpointRequest request;
    request.name = "old";
    request.timeout_ns = 30 * kSecond;
    const auto taken = (*instance)->checkpoint(request);
    REQUIRE(taken.ok());
    info = *taken;
    (void)(*instance)->stop(fe::StopRequest::abort());
    (void)fe_test::wait_result(**instance);
  }
  REQUIRE(info.nodes[2].buffered_packets > 0);
  CHECK(unstamp_group_packets(*store, info.location) == info.nodes[2].buffered_packets);
  write_format1_manifest(*store, info.location);
  {
    const std::scoped_lock lock(probe.mutex);
    probe.finals.clear();
  }

  // The restored packets take the instance's epoch: every waiting key still joins.
  auto engine = fe_test::make_engine();
  fe::InstanceOptions options;
  options.state_store = store;
  options.project = "acme";
  options.restore_from = info.location;
  auto restored = engine->instantiate(graph, options);
  INFO(restored.status().to_string());
  REQUIRE(restored.ok());
  CHECK((*restored)->membership_epoch() == 1);
  const auto result = (*restored)->run_finite_batch(batch());
  REQUIRE(result.ok());
  INFO(result->status.to_string());
  REQUIRE(result->status.ok());
  const std::scoped_lock lock(probe.mutex);
  REQUIRE(probe.finals.size() == 1);
  CHECK(probe.finals.back() == expected);
}

TEST_CASE("Packets buffered before a membership change never join packets of the next epoch") {
  StateProbe probe;
  fe::NodeRegistry registry;
  register_state_types(registry, probe);
  fe::NodeDescriptor join = JoinNode::descriptor();
  join.type_id = "s.join_epoch";
  join.input_groups[0].defaults.epoch_rule = fe::EpochRule::SameConfigAndMembershipEpoch;
  REQUIRE(
      registry.register_node(join, [] { return std::unique_ptr<fe::Node>(new JoinNode()); }).ok());
  fe::GraphBuilder builder("restore", registry);
  builder.add_node("left", "s.left")
      .add_node("right", "s.right")
      .add_node("join", "s.join_epoch")
      .add_node("sum", "s.sum")
      .add_node("sink", "s.sink")
      .connect({"left", "out"}, {"join", "left"})
      .connect({"right", "out"}, {"join", "right"})
      .connect({"join", "out"}, {"sum", "in"})
      .connect({"sum", "out"}, {"sink", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);

  // A checkpoint taken mid-run in Membership Epoch 1, with keys waiting in the join.
  const std::shared_ptr<fe::StateStore> store = fe::make_memory_state_store();
  fe::CheckpointInfo info;
  {
    auto engine = fe_test::make_engine();
    fe::InstanceOptions options;
    options.state_store = store;
    auto instance = engine->instantiate(graph, options);
    REQUIRE(instance.ok());
    probe.sunk = 0;
    REQUIRE((*instance)->start(batch()).ok());
    REQUIRE(fe_test::eventually([&] { return probe.sunk.load() >= kCount / 3; }));
    fe::CheckpointRequest request;
    request.timeout_ns = 30 * kSecond;
    const auto taken = (*instance)->checkpoint(request);
    REQUIRE(taken.ok());
    info = *taken;
    (void)(*instance)->stop(fe::StopRequest::abort());
    (void)fe_test::wait_result(**instance);
  }
  CHECK(info.membership_epoch == 1);
  const std::uint64_t waiting = info.nodes[2].buffered_packets;
  REQUIRE(waiting > 0);

  // Restored in Membership Epoch 2 (a membership change): the waiting packets keep epoch 1,
  // so their partners, emitted in epoch 2, never join them. Every other key joins once.
  auto engine = fe_test::make_engine();
  fe::InstanceOptions options;
  options.state_store = store;
  options.restore_from = info.location;
  options.membership_epoch = 2;
  auto restored = engine->instantiate(graph, options);
  INFO(restored.status().to_string());
  REQUIRE(restored.ok());
  const auto result = (*restored)->run_finite_batch(batch());
  REQUIRE(result.ok());
  INFO(result->status.to_string());
  REQUIRE(result->status.ok());
  const std::scoped_lock lock(probe.mutex);
  REQUIRE(probe.finals.size() == 1);
  const std::vector<std::int64_t>& joined = probe.finals.back();
  CHECK(joined.size() == kCount - waiting);
  for (std::size_t i = 1; i < joined.size(); ++i) {
    CHECK(joined[i] != joined[i - 1]);  // no key joined twice
  }
}

TEST_CASE("A failing snapshot fails the checkpoint and leaves no records") {
  StateProbe probe;
  fe::NodeRegistry registry;
  register_state_types(registry, probe);
  const fe::GraphRevision graph = restore_graph(registry);
  auto engine = fe_test::make_engine();
  fe::InstanceOptions options;
  options.state_store = fe::make_memory_state_store();
  auto instance = engine->instantiate(graph, options);
  REQUIRE(instance.ok());
  REQUIRE((*instance)->start(batch()).ok());
  REQUIRE(fe_test::eventually([&] { return probe.sunk.load() >= 20; }));
  const auto good = (*instance)->checkpoint({"good", 30 * kSecond});
  REQUIRE(good.ok());
  const std::size_t records = options.state_store->list("")->size();
  probe.fail_snapshot = true;
  const auto failed = (*instance)->checkpoint({"broken", 30 * kSecond});
  CHECK(failed.status().code() == fe::StatusCode::Internal);
  CHECK(failed.status().message().find("disk full") != std::string::npos);
  // Only the failed checkpoint's records were removed.
  CHECK(options.state_store->list("")->size() == records);
  CHECK(fe::read_checkpoint(*options.state_store, good->location).ok());
  probe.fail_snapshot = false;
  // The run itself is unaffected.
  REQUIRE((*instance)->checkpoint({"retry", 30 * kSecond}).ok());
  const auto result = (*instance)->wait(60 * kSecond);
  REQUIRE(result.ok());
  INFO(result->status.to_string());
  CHECK(result->status.ok());
  CHECK((*instance)->checkpoint().status().code() == fe::StatusCode::FailedPrecondition);
}

namespace {

// "m.src" of a given state schema version: counts emitted packets.
struct MigrationProbe {
  std::atomic<std::uint64_t> emitted{0};
  std::mutex mutex;
  std::string restored;
};

class VersionedSource final : public fe::Node {
 public:
  VersionedSource(MigrationProbe* probe, std::uint32_t version)
      : probe_(probe), version_(version) {}
  fe::Status initialize_state(fe::InitializeStateContext& ctx) override {
    if (!ctx.restoring()) {
      return {};
    }
    const std::scoped_lock lock(probe_->mutex);
    if (version_ == 1) {
      probe_->restored = std::to_string(u64_of(*ctx.record("count")));
    } else {
      const fe::StateBlob* text = ctx.record("count_text");
      probe_->restored = text != nullptr ? std::string(text->begin(), text->end()) : "?";
    }
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    std::this_thread::sleep_for(std::chrono::microseconds(200));
    ++count_;
    probe_->emitted.fetch_add(1);
    const fe::Status status = ctx.emit(0, fe_test::seq_packet(count_));
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  }
  fe::Status snapshot(fe::SnapshotContext& ctx) override {
    return ctx.write_state("count", u64_blob(count_));
  }

 private:
  MigrationProbe* probe_;
  std::uint32_t version_;
  std::uint64_t count_ = 0;
};

fe::GraphRevision migration_graph(fe::NodeRegistry& registry, MigrationProbe& probe,
                                  std::uint32_t version, std::vector<fe::StateMigrator> migrators) {
  fe::NodeDescriptor d = fe_test::describe("m.src", {}, {"out"});
  d.state = fe::StateKind::Checkpointable;
  d.state_schema_version = version;
  d.state_migrators = std::move(migrators);
  MigrationProbe* p = &probe;
  REQUIRE(registry
              .register_node(d,
                             [p, version] {
                               return std::unique_ptr<fe::Node>(new VersionedSource(p, version));
                             })
              .ok());
  fe_test::add_type(registry, fe_test::describe("m.sink", {"in"}, {}), fe_test::NodeHooks{});
  fe::GraphBuilder builder("mig", registry);
  builder.add_node("src", "m.src")
      .add_node("sink", "m.sink")
      .connect({"src", "out"}, {"sink", "in"});
  return fe_test::build(builder);
}

}  // namespace

TEST_CASE("A restore whose Input Group payloads the spill pool cannot hold names the pool") {
  // Restored Input Group payloads are copied into EngineOptions::spill_pool all at once:
  // nothing can wait for one of them, so the restore fails saying which pool to grow.
  StateProbe probe;
  fe::NodeRegistry registry;
  register_state_types(registry, probe);
  const fe::GraphRevision graph = restore_graph(registry);
  const std::shared_ptr<fe::StateStore> store = fe::make_memory_state_store();
  fe::CheckpointInfo info;
  {
    auto engine = fe_test::make_engine();
    info = interrupted_run(*engine, graph, store, probe);
  }
  REQUIRE(info.nodes[2].node == "join");
  REQUIRE(info.nodes[2].buffered_packets >= 2);
  // Every buffered packet gets a payload, as a join of frames holds.
  const auto manifest = fe::detail::read_manifest(*store, info.location);
  REQUIRE(manifest.ok());
  const fe::BufferPool pool = fe_test::make_pool(64, 4096);
  for (const fe::detail::ManifestNode& node : manifest->nodes) {
    if (node.groups_key.empty()) {
      continue;
    }
    auto groups = fe::detail::decode_groups(store->read(node.groups_key).value(), pool);
    REQUIRE(groups.ok());
    for (fe::detail::GroupSnapshot& group : *groups) {
      for (fe::detail::GroupSnapshot::Port& port : group.ports) {
        for (fe::PacketRef& packet : port.packets) {
          auto framed = std::make_shared<fe::Packet>(*packet);
          REQUIRE(framed->add_payload(fe::BufferView(fe_test::make_filled(pool, 64))).ok());
          packet = std::move(framed);
        }
      }
    }
    REQUIRE(store->write(node.groups_key, fe::detail::encode_groups(*groups)).ok());
  }

  fe::BufferPoolOptions spill_options;
  spill_options.name = "small_spill";
  spill_options.size_classes.push_back({64, 1, 0});
  const fe::Result<fe::BufferPool> spill = fe::BufferPool::create(std::move(spill_options));
  REQUIRE(spill.ok());
  fe::EngineOptions engine_options;
  engine_options.spill_pool = *spill;
  auto engine = fe_test::make_engine(std::move(engine_options));
  fe::InstanceOptions options;
  options.state_store = store;
  options.project = "acme";
  options.restore_from = info.location;
  const auto restored = engine->instantiate(graph, options);
  REQUIRE_FALSE(restored.ok());
  INFO(restored.status().to_string());
  CHECK(restored.status().code() == fe::StatusCode::ResourceExhausted);
  const std::string& message = restored.status().message();
  CHECK(message.find("node 'join'") != std::string::npos);
  CHECK(message.find("pool 'small_spill'") != std::string::npos);
  CHECK(message.find("EngineOptions::spill_pool") != std::string::npos);
  CHECK(spill->stats().in_use_blocks == 0);
}

TEST_CASE("State migrators convert old checkpoints; a missing path blocks the restore") {
  MigrationProbe probe;
  const std::shared_ptr<fe::StateStore> store = fe::make_memory_state_store();
  auto engine = fe_test::make_engine();
  std::string location;
  std::uint64_t offset = 0;
  {
    fe::NodeRegistry v1;
    const fe::GraphRevision graph = migration_graph(v1, probe, 1, {});
    fe::InstanceOptions options;
    options.state_store = store;
    auto instance = engine->instantiate(graph, options);
    REQUIRE(instance.ok());
    probe.emitted = 0;
    REQUIRE((*instance)->start(fe_test::stream_options()).ok());
    REQUIRE(fe_test::eventually([&] { return probe.emitted.load() >= 10; }));
    const auto info = (*instance)->checkpoint({"v1", 30 * kSecond});
    REQUIRE(info.ok());
    CHECK(info->nodes[0].state_schema_version == 1);
    location = info->location;
    REQUIRE((*instance)->stop(fe::StopRequest::immediate()).ok());
    (void)fe_test::wait_result(**instance);
    const auto record = store->list(location.substr(0, location.find("/fe.checkpoints")));
    REQUIRE(record.ok());
    for (const std::string& key : *record) {
      if (key.find("/src/v1/key-0/checkpoint-1-") != std::string::npos &&
          key.find("/count") != std::string::npos) {
        offset = u64_of(*store->read(key));
      }
    }
    REQUIRE(offset >= 10);
  }
  fe::InstanceOptions options;
  options.state_store = store;
  options.restore_from = location;

  SUBCASE("1 -> 2 through a migrator") {
    fe::StateMigrator to_text;
    to_text.from_version = 1;
    to_text.to_version = 2;
    to_text.migrate = [](fe::StateRecords& records) {
      for (fe::StateRecord& record : records) {
        if (record.name == "count") {
          const std::string text = std::to_string(u64_of(record.data));
          record.name = "count_text";
          record.data.assign(text.begin(), text.end());
        }
      }
      return fe::Status();
    };
    fe::NodeRegistry v2;
    const fe::GraphRevision graph = migration_graph(v2, probe, 2, {to_text});
    auto restored = engine->instantiate(graph, options);
    INFO(restored.status().to_string());
    REQUIRE(restored.ok());
    const std::scoped_lock lock(probe.mutex);
    CHECK(probe.restored == std::to_string(offset));
  }
  SUBCASE("no path from 1 to 3") {
    fe::StateMigrator two_to_three;
    two_to_three.from_version = 2;
    two_to_three.to_version = 3;
    two_to_three.migrate = [](fe::StateRecords&) { return fe::Status(); };
    fe::NodeRegistry v3;
    const fe::GraphRevision graph = migration_graph(v3, probe, 3, {two_to_three});
    const fe::Status status = engine->instantiate(graph, options).status();
    CHECK(status.code() == fe::StatusCode::FailedPrecondition);
    CHECK(status.message().find("no state migration path from schema version 1 to 3") !=
          std::string::npos);
    const std::scoped_lock lock(probe.mutex);
    CHECK(probe.restored.empty());  // no node code ran
  }
  SUBCASE("a path that needs backtracking: 1 -> 2 -> 4, not the dead end 1 -> 3") {
    fe::StateMigrator dead_end;
    dead_end.from_version = 1;
    dead_end.to_version = 3;
    dead_end.migrate = [](fe::StateRecords&) { return fe::Status(); };
    fe::StateMigrator to_text;
    to_text.from_version = 1;
    to_text.to_version = 2;
    to_text.migrate = [](fe::StateRecords& records) {
      for (fe::StateRecord& record : records) {
        const std::string text = std::to_string(u64_of(record.data));
        record.name = "count_text";
        record.data.assign(text.begin(), text.end());
      }
      return fe::Status();
    };
    fe::StateMigrator two_to_four;
    two_to_four.from_version = 2;
    two_to_four.to_version = 4;
    two_to_four.migrate = [](fe::StateRecords&) { return fe::Status(); };
    fe::NodeRegistry v4;
    const fe::GraphRevision graph = migration_graph(v4, probe, 4, {dead_end, to_text, two_to_four});
    auto restored = engine->instantiate(graph, options);
    INFO(restored.status().to_string());
    REQUIRE(restored.ok());
    const std::scoped_lock lock(probe.mutex);
    CHECK(probe.restored == std::to_string(offset));
  }
  SUBCASE("migrators must step forward") {
    fe::NodeRegistry bad;
    fe::NodeDescriptor d = fe_test::describe("m.bad", {}, {"out"});
    d.state_schema_version = 2;
    fe::StateMigrator backwards;
    backwards.from_version = 2;
    backwards.to_version = 1;
    backwards.migrate = [](fe::StateRecords&) { return fe::Status(); };
    d.state_migrators = {backwards};
    CHECK(bad.register_node(d, [] { return std::unique_ptr<fe::Node>(); }).code() ==
          fe::StatusCode::InvalidArgument);
  }
}
