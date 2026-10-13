// Node types of the revision cutover tests (cutover_test, cutover_control_test): a
// checkpointable counting source, a stateful counter whose state schema version can change
// between revisions, stateless helpers and types that fail to start or to prepare.
#pragma once

#include <chrono>
#include <cstdint>
#include <cstring>
#include <memory>
#include <thread>

#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"

namespace fe_test {

// Holds the nodes that pass it (a test's node type calls pass(), e.g. in start()) until the
// test opens it, so that the test can act while a cutover is in progress.
class Hold {
 public:
  Hold() = default;
  Hold(const Hold&) = delete;
  Hold& operator=(const Hold&) = delete;
  Hold(Hold&&) = delete;
  Hold& operator=(Hold&&) = delete;
  ~Hold() { open(); }

  void pass() {
    entered_.open();
    released_.wait();
  }
  // Whether a node is held (false after a generous deadline).
  bool wait_entered() const {
    return eventually([this] { return entered_.is_open(); });
  }
  void open() { released_.open(); }

 private:
  Gate entered_;
  Gate released_;
};

inline fe::StateBlob u64_blob(std::uint64_t value) {
  fe::StateBlob out(sizeof(value));
  std::memcpy(out.data(), &value, sizeof(value));
  return out;
}

inline std::uint64_t u64_of(const fe::StateBlob& data) {
  std::uint64_t value = 0;
  if (data.size() == sizeof(value)) {
    std::memcpy(&value, data.data(), sizeof(value));
  }
  return value;
}

// "c.src": packets with sequence 0, 1, ... (rate-limited); checkpoints its next sequence and
// resumes from it (Offset recovery).
class CountingSource final : public fe::Node {
 public:
  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d = describe("c.src", {}, {"out"});
    d.state = fe::StateKind::Checkpointable;
    d.source_recovery = fe::SourceRecovery::Offset;
    d.recovery = fe::RecoveryCapability::AtLeastOnce;
    return d;
  }
  fe::Status initialize_state(fe::InitializeStateContext& ctx) override {
    if (const fe::StateBlob* next = ctx.record("next")) {
      next_ = u64_of(*next);
    }
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    std::this_thread::sleep_for(std::chrono::microseconds(200));  // rate, not synchronization
    fe::Packet packet;
    packet.header().sequence = next_;
    const fe::Status status = ctx.emit(0, std::move(packet));
    if (!status.ok()) {
      return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
    }
    ++next_;
    fe::SourcePosition position;
    position.offset = next_;
    return ctx.report_position(position);
  }
  fe::Status snapshot(fe::SnapshotContext& ctx) override {
    return ctx.write_state("next", u64_blob(next_));
  }

 private:
  std::uint64_t next_ = 0;
};

// "c.count": counts the packets it saw (state schema `version`: record "count" in v1,
// "total" in v2) and forwards each with metadata count = the running count.
class Counter final : public fe::Node {
 public:
  static fe::NodeDescriptor descriptor(std::uint32_t version, bool migrate) {
    fe::NodeDescriptor d = describe("c.count", {"in"}, {"out"});
    d.state = fe::StateKind::Checkpointable;
    d.recovery = fe::RecoveryCapability::TransactionalIdempotent;
    d.state_schema_version = version;
    if (migrate) {
      d.state_migrators.push_back({1, 2, [](fe::StateRecords& records) {
                                     for (fe::StateRecord& record : records) {
                                       if (record.name == "count") {
                                         record.name = "total";
                                       }
                                     }
                                     return fe::Status();
                                   }});
    }
    return d;
  }
  explicit Counter(std::uint32_t version) : version_(version) {}

  fe::Status initialize_state(fe::InitializeStateContext& ctx) override {
    if (const fe::StateBlob* saved = ctx.record(record_name())) {
      count_ = static_cast<std::int64_t>(u64_of(*saved));
    }
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    ++count_;
    fe::Packet out;
    out.header().sequence = ctx.input(0)->header().sequence;
    (void)out.metadata().set_int("count", count_);
    const fe::Status status = ctx.emit(0, std::move(out));
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  }
  fe::Status snapshot(fe::SnapshotContext& ctx) override {
    return ctx.write_state(record_name(), u64_blob(static_cast<std::uint64_t>(count_)));
  }

 private:
  const char* record_name() const { return version_ >= 2 ? "total" : "count"; }
  std::uint32_t version_;
  std::int64_t count_ = 0;
};

// c.src, c.count (state schema `counter_version`, with the v1 -> v2 migrator when
// `migrate`), c.pass (forwards), c.drop (consumes), c.badstart (start() fails) and
// c.badprepare (prepare() fails).
inline void register_cutover_types(fe::NodeRegistry& registry, std::uint32_t counter_version = 1,
                                   bool migrate = false) {
  REQUIRE(registry
              .register_node(CountingSource::descriptor(),
                             [] { return std::make_unique<CountingSource>(); })
              .ok());
  REQUIRE(
      registry
          .register_node(Counter::descriptor(counter_version, migrate),
                         [counter_version] { return std::make_unique<Counter>(counter_version); })
          .ok());
  NodeHooks pass;
  pass.process = [](fe::ProcessContext& ctx) {
    const fe::Status status = ctx.emit(0, ctx.input_ref(0));
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  };
  add_type(registry, describe("c.pass", {"in"}, {"out"}), pass);
  add_type(registry, describe("c.drop", {"in"}, {}), NodeHooks{});
  NodeHooks bad_start;
  bad_start.start = [](fe::LifecycleContext&) {
    return fe::Status(fe::StatusCode::Unavailable, "device missing");
  };
  add_type(registry, describe("c.badstart", {"in"}, {}), bad_start);
  NodeHooks bad_prepare;
  bad_prepare.prepare = [](fe::LifecycleContext&) {
    return fe::Status(fe::StatusCode::Internal, "model failed to load");
  };
  add_type(registry, describe("c.badprepare", {"in"}, {}), bad_prepare);
}

}  // namespace fe_test
