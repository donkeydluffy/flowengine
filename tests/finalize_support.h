// Helpers for Finalize freeze tests (PRD §7.4, §24.1 #5): a frame source, stateful
// participants that freeze and export one artifact each, a stateless tap, and a Finalize
// node that fuses the exports into a file artifact.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "run_support.h"
#include "test_support.h"

namespace fe_test {

// Completes deferred activations of ExternalAsync participants on its own thread.
class Completer {
 public:
  Completer() : worker_([this] { run(); }) {}
  Completer(const Completer&) = delete;
  Completer& operator=(const Completer&) = delete;
  Completer(Completer&&) = delete;
  Completer& operator=(Completer&&) = delete;
  ~Completer() {
    {
      const std::scoped_lock lock(mutex_);
      stopping_ = true;
    }
    cv_.notify_all();
    worker_.join();
  }

  // `work` runs before the completion completes.
  void submit(fe::AsyncCompletion completion, std::function<void()> work) {
    {
      const std::scoped_lock lock(mutex_);
      jobs_.push_back(Job{std::move(completion), std::move(work)});
    }
    cv_.notify_one();
  }

 private:
  struct Job {
    fe::AsyncCompletion completion;
    std::function<void()> work;
  };

  void run() {
    for (;;) {
      Job job;
      {
        std::unique_lock lock(mutex_);
        cv_.wait(lock, [this] { return stopping_ || !jobs_.empty(); });
        if (jobs_.empty()) {
          return;
        }
        job = std::move(jobs_.front());
        jobs_.pop_front();
      }
      std::this_thread::yield();  // let cancellation race the completion
      job.work();
      job.completion.complete();
    }
  }

  std::mutex mutex_;
  std::condition_variable cv_;
  std::deque<Job> jobs_;
  bool stopping_ = false;
  std::thread worker_;
};

// Shared script and observations of the nodes of one test.
struct FreezeScript {
  explicit FreezeScript(fe::BufferPool buffer_pool) : pool(std::move(buffer_pool)) {}

  fe::BufferPool pool;
  // Frames the source emits (0 = until the phase is stopped).
  std::uint64_t frames = 8;
  // Participants complete their activations on `completer` (ExternalAsync) when set.
  Completer* completer = nullptr;
  // Node whose prepare_freeze / snapshot / export_artifact fails.
  std::string fail_prepare;
  fe::StatusCode fail_code = fe::StatusCode::Unavailable;
  std::string fail_export;
  // Node whose prepare_freeze opens `blocked` and waits until the phase is canceled:
  // polling PhaseContext::cancelled(), or (wait_on_cancel) until its on_cancel() opens
  // `cancel_signal`.
  std::string block_prepare;
  bool wait_on_cancel = false;
  Gate blocked;
  Gate cancel_signal;
  // The Finalize node publishes its result, then fails.
  bool fail_finalize = false;

  std::atomic<std::uint64_t> emitted{0};
  std::atomic<int> aborts{0};
  std::atomic<int> exports{0};

  void record(std::string call) {
    const std::scoped_lock lock(mutex);
    calls.push_back(std::move(call));
  }
  std::vector<std::string> log() {
    const std::scoped_lock lock(mutex);
    return calls;
  }
  std::vector<fe::FreezePoint> seen() {
    const std::scoped_lock lock(mutex);
    return points;
  }

  std::mutex mutex;
  std::vector<std::string> calls;
  // The points the participants saw in prepare_freeze().
  std::vector<fe::FreezePoint> points;
  // What the Finalize node read from its bound artifacts.
  std::vector<std::string> fused;
};

inline fe::BufferView text_view(const fe::BufferPool& pool, const std::string& text) {
  fe::Result<fe::WritableLease> lease = pool.acquire(text.size());
  REQUIRE(lease.ok());
  std::memcpy(lease->data(), text.data(), text.size());
  fe::Result<fe::BufferView> view =
      fe::BufferView::create(std::move(lease).value().publish(), 0, text.size());
  REQUIRE(view.ok());
  return std::move(view).value();
}

inline std::string view_text(const fe::BufferView& view) {
  return {reinterpret_cast<const char*>(view.data()), view.length()};
}

// "t.frames": a FrameRange source emitting one packet per activation.
class FrameSource final : public fe::Node {
 public:
  explicit FrameSource(std::shared_ptr<FreezeScript> script) : script_(std::move(script)) {}

  fe::Status process(fe::ProcessContext& ctx) override {
    if (script_->frames != 0 && next_ >= script_->frames) {
      ctx.source_done();
      return {};
    }
    FE_RETURN_IF_ERROR(ctx.emit(0, seq_packet(next_)));
    ++next_;
    script_->emitted.fetch_add(1);
    fe::SourcePosition position;
    position.range_end = next_;
    position.total = script_->frames;
    FE_RETURN_IF_ERROR(ctx.report_position(position));
    if (script_->frames == 0) {
      std::this_thread::sleep_for(std::chrono::microseconds(200));
    }
    return {};
  }

 private:
  std::shared_ptr<FreezeScript> script_;
  std::uint64_t next_ = 0;
};

// "t.frozen": accumulates the sequence numbers it receives; a Finalize participant that
// exports "<id>=<frames>/<sum>" as the Main artifact named after its node ID.
class FrozenNode final : public fe::Node {
 public:
  explicit FrozenNode(std::shared_ptr<FreezeScript> script) : script_(std::move(script)) {}

  fe::Status configure(const fe::NodeConfig& config) override {
    id_ = config.instance_id;
    return {};
  }
  fe::Status initialize_state(fe::InitializeStateContext& ctx) override {
    if (const fe::StateBlob* sum = ctx.record("sum")) {
      std::uint64_t value = 0;
      REQUIRE(sum->size() == sizeof(value));
      std::memcpy(&value, sum->data(), sizeof(value));
      script_->record(id_ + ":restored=" + std::to_string(value));
    }
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    const std::uint64_t sequence = ctx.input(0)->header().sequence;
    if (script_->completer == nullptr) {
      add(sequence);
      return {};
    }
    script_->completer->submit(ctx.defer(), [this, sequence] { add(sequence); });
    return {};
  }
  fe::Status prepare_freeze(fe::FreezeContext& ctx) override {
    {
      const std::scoped_lock lock(script_->mutex);
      script_->calls.push_back(id_ + ":prepare_freeze");
      script_->points.push_back(ctx.point());
    }
    if (id_ == script_->block_prepare) {
      script_->blocked.open();
      if (script_->wait_on_cancel) {
        script_->cancel_signal.wait();
      }
      while (!ctx.phase().cancelled()) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
      }
    }
    if (id_ == script_->fail_prepare) {
      return {script_->fail_code, "device lost"};
    }
    return {};
  }
  fe::Status snapshot(fe::SnapshotContext& ctx) override {
    script_->record(id_ + ":snapshot");
    const std::uint64_t sum = sum_.load();
    fe::StateBlob data(sizeof(sum));
    std::memcpy(data.data(), &sum, sizeof(sum));
    return ctx.write_state("sum", data);
  }
  fe::Status export_artifact(fe::ArtifactContext& ctx) override {
    script_->record(id_ + ":export_artifact");
    if (id_ == script_->fail_export) {
      return {fe::StatusCode::DataLoss, "export failed"};
    }
    script_->exports.fetch_add(1);
    const std::string text =
        id_ + "=" + std::to_string(frames_.load()) + "/" + std::to_string(sum_.load());
    return ctx.phase().publish_artifact(id_, text_view(script_->pool, text));
  }
  void abort_freeze(fe::FreezeContext& /*ctx*/) noexcept override {
    script_->aborts.fetch_add(1);
    script_->record(id_ + ":abort_freeze");
  }
  void on_cancel() noexcept override {
    if (id_ == script_->block_prepare) {
      script_->cancel_signal.open();
    }
  }
  fe::Status stop(fe::LifecycleContext& /*ctx*/, fe::StopMode /*mode*/) override {
    script_->record(id_ + ":stop");
    return {};
  }

 private:
  void add(std::uint64_t sequence) {
    sum_.fetch_add(sequence);
    frames_.fetch_add(1);
  }

  std::shared_ptr<FreezeScript> script_;
  std::string id_;
  std::atomic<std::uint64_t> sum_{0};
  std::atomic<std::uint64_t> frames_{0};
};

// "t.fuse": Finalize source node; reads the bound artifacts "keyframes", "poses" and
// "map" and publishes their contents, joined, as file artifact "model".
class FuseNode final : public fe::Node {
 public:
  explicit FuseNode(std::shared_ptr<FreezeScript> script) : script_(std::move(script)) {}

  fe::Status process(fe::ProcessContext& ctx) override {
    ctx.source_done();
    fe::PhaseContext phase = ctx.phase();
    std::string model;
    std::vector<std::string> parts;
    for (const char* name : {"keyframes", "poses", "map"}) {
      const fe::Artifact artifact = phase.input_artifact(name);
      if (!artifact.valid()) {
        return fe::not_found_error(std::string("no artifact bound as ") + name);
      }
      parts.push_back(view_text(artifact.data()));
      model += parts.back() + ";";
    }
    {
      const std::scoped_lock lock(script_->mutex);
      script_->fused = parts;
    }
    FE_ASSIGN_OR_RETURN(const std::string path, phase.create_file_artifact("model"));
    write_file(path, model);
    FE_RETURN_IF_ERROR(phase.publish_file_artifact("model"));
    if (script_->fail_finalize) {
      return {fe::StatusCode::Internal, "fusion diverged"};
    }
    return {};
  }

 private:
  std::shared_ptr<FreezeScript> script_;
};

inline const std::vector<std::string>& participant_ids() {
  static const std::vector<std::string> kIds = {"keyframes", "poses", "map"};
  return kIds;
}

// Registers t.frames, t.frozen (state `kind` per participant node, see main_graph),
// t.tap (stateless) and t.fuse.
inline void register_freeze_types(fe::NodeRegistry& registry,
                                  const std::shared_ptr<FreezeScript>& script, bool async) {
  REQUIRE(registry
              .register_node(describe("t.frames", {}, {"out"}),
                             [script] { return std::make_unique<FrameSource>(script); })
              .ok());
  const std::vector<std::pair<std::string, fe::StateKind>> kinds = {
      {"t.frozen.checkpointable", fe::StateKind::Checkpointable},
      {"t.frozen.keyed", fe::StateKind::Keyed},
      {"t.frozen.cache", fe::StateKind::FinalizeCache}};
  for (const auto& kind : kinds) {
    fe::NodeDescriptor descriptor =
        describe(kind.first, {"in"}, {},
                 async ? fe::Concurrency::external_async(1) : fe::Concurrency::instance_serial());
    descriptor.state = kind.second;
    REQUIRE(
        registry
            .register_node(descriptor, [script] { return std::make_unique<FrozenNode>(script); })
            .ok());
  }
  NodeHooks tap;
  tap.process = [](fe::ProcessContext& /*ctx*/) { return fe::Status(); };
  tap.stop = [script](fe::LifecycleContext& /*ctx*/, fe::StopMode /*mode*/) {
    script->record("tap:stop");
    return fe::Status();
  };
  add_type(registry, describe("t.tap", {"in"}, {}), tap);
  REQUIRE(registry
              .register_node(describe("t.fuse", {}, {}),
                             [script] { return std::make_unique<FuseNode>(script); })
              .ok());
}

// frames -> keyframes (Checkpointable), poses (Keyed), map (FinalizeCache), tap (stateless).
inline fe::GraphRevision main_graph(const fe::NodeRegistry& registry) {
  fe::GraphBuilder builder("scan", registry);
  builder.add_node("frames", "t.frames")
      .add_node("keyframes", "t.frozen.checkpointable")
      .add_node("poses", "t.frozen.keyed")
      .add_node("map", "t.frozen.cache")
      .add_node("tap", "t.tap");
  for (const char* sink : {"keyframes", "poses", "map", "tap"}) {
    builder.connect({"frames", "out"}, {sink, "in"});
  }
  return build(builder);
}

inline fe::ArtifactDecl memory_decl(std::string name) {
  fe::ArtifactDecl decl;
  decl.name = std::move(name);
  decl.type = "test.scan-part";
  return decl;
}

// Main (freeze, exporting the three participants' artifacts) -> Finalize (fuse), bound by
// explicit artifact bindings; optionally a Cleanup phase running `cleanup_type`.
inline fe::RunPlanBuilder freeze_plan(const fe::NodeRegistry& registry, fe::RunMode mode,
                                      const std::string& cleanup_type = {},
                                      std::int64_t main_timeout_ns = 0) {
  fe::PhaseOptions main;
  main.mode = mode;
  main.timeout_ns = main_timeout_ns;
  main.freeze = true;
  for (const std::string& id : participant_ids()) {
    main.artifacts.push_back(memory_decl(id));
  }
  fe::PhaseOptions finalize;
  fe::ArtifactDecl model;
  model.name = "model";
  model.type = "test.model";
  model.storage = fe::StorageDomain::File;
  finalize.artifacts.push_back(model);
  fe::RunPlanBuilder builder("scan-plan");
  builder.set_phase(fe::PhaseKind::Main, main_graph(registry), main)
      .set_phase(fe::PhaseKind::Finalize, step_graph(registry, "fuse", "t.fuse"), finalize);
  for (const std::string& id : participant_ids()) {
    builder.add_binding(fe::PhaseBinding::artifact(fe::PhaseKind::Main, id, fe::PhaseKind::Finalize,
                                                   id, memory_decl(id)));
  }
  if (!cleanup_type.empty()) {
    builder.set_phase(fe::PhaseKind::Cleanup, step_graph(registry, "cleanup", cleanup_type));
  }
  return builder;
}

// Committed artifacts of Run `run_id` in the catalog.
inline std::vector<fe::ArtifactInfo> run_artifacts(fe::Engine& engine, std::uint64_t run_id) {
  std::vector<fe::ArtifactInfo> result;
  for (const fe::ArtifactInfo& info : engine.artifacts().list()) {
    if (info.run_id == run_id) {
      result.push_back(info);
    }
  }
  return result;
}

inline bool same_point(const fe::FreezePoint& a, const fe::FreezePoint& b) {
  if (a.run_id != b.run_id || a.barrier_id != b.barrier_id || a.graph != b.graph ||
      a.graph_revision != b.graph_revision || a.config_epoch != b.config_epoch ||
      a.membership_epoch != b.membership_epoch || a.participants != b.participants ||
      a.sources.size() != b.sources.size()) {
    return false;
  }
  for (std::size_t i = 0; i < a.sources.size(); ++i) {
    if (a.sources[i].node != b.sources[i].node ||
        a.sources[i].has_position != b.sources[i].has_position ||
        a.sources[i].position.range_end != b.sources[i].position.range_end) {
      return false;
    }
  }
  return true;
}

}  // namespace fe_test
