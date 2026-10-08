// Helpers for configuration, operation and state tests: parameterized node types that
// record the configuration and epoch every packet was processed with, and a log sink that
// captures every message.
#pragma once

#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"

namespace fe_test {

// Keeps every log message.
class CaptureSink final : public fe::LogSink {
 public:
  void write(const fe::LogRecord& record) noexcept override {
    const std::scoped_lock lock(mutex_);
    messages_.emplace_back(std::string(record.component) + ": " + std::string(record.message));
  }
  std::vector<std::string> messages() const {
    const std::scoped_lock lock(mutex_);
    return messages_;
  }
  bool contains(const std::string& text) const {
    const std::scoped_lock lock(mutex_);
    for (const std::string& message : messages_) {
      if (message.find(text) != std::string::npos) {
        return true;
      }
    }
    return false;
  }

 private:
  mutable std::mutex mutex_;
  std::vector<std::string> messages_;
};

// One packet seen by a recording sink.
struct Seen {
  std::uint64_t sequence = 0;
  // Stamped epoch of the packet the sink received.
  std::uint64_t epoch = 0;
  // Per gain node: the gain and epoch it processed the packet with, and the epoch of the
  // packet it received ("<id>.gain", "<id>.epoch", "<id>.in").
  fe::Metadata metadata;
};

struct ConfigProbe {
  std::mutex mutex;
  std::vector<Seen> seen;
  std::vector<std::uint64_t> source_epochs;
  // prepare_update() of this instance refuses.
  std::string reject;
  std::atomic<int> prepares{0};
  std::atomic<int> aborts{0};
  std::atomic<int> applies{0};
  std::atomic<int> warmups{0};
  std::atomic<int> in_process{0};
  std::atomic<bool> overlap{false};
  // Data packets the sources emitted, and whether every one of them had reached the sink
  // when apply_update() ran (Warm drains the graph first).
  std::atomic<std::uint64_t> emitted{0};
  std::atomic<bool> drained_at_apply{false};
  std::vector<fe::NodeConfig> configs;
  std::vector<std::string> applied_modes;

  std::vector<Seen> snapshot() {
    const std::scoped_lock lock(mutex);
    return seen;
  }
  std::size_t count() {
    const std::scoped_lock lock(mutex);
    return seen.size();
  }
};

inline double meta_double(const fe::Metadata& metadata, const std::string& key) {
  const double* value = metadata.get<double>(key);
  return value != nullptr ? *value : -1.0;
}

inline std::int64_t meta_int(const fe::Metadata& metadata, const std::string& key) {
  const std::int64_t* value = metadata.get<std::int64_t>(key);
  return value != nullptr ? *value : -1;
}

// "c.source": emits sequence = event time = n (unbounded when count is 0), with an
// optional watermark after every `watermark_every` packets.
class CountingSource final : public fe::Node {
 public:
  CountingSource(ConfigProbe* probe, std::uint64_t count, std::uint64_t watermark_every,
                 std::chrono::microseconds pause)
      : probe_(probe), count_(count), watermark_every_(watermark_every), pause_(pause) {}

  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d = describe("c.source", {}, {"out"});
    d.source_recovery = fe::SourceRecovery::Offset;
    return d;
  }

  fe::Status start(fe::LifecycleContext&) override {
    next_ = 0;
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    if (pause_.count() > 0) {
      std::this_thread::sleep_for(pause_);
    }
    const std::uint64_t n = next_++;
    if (count_ != 0 && n >= count_) {
      ctx.source_done();
      return {};
    }
    fe::Packet packet;
    packet.header().sequence = n;
    packet.header().event_time_ns = static_cast<std::int64_t>(n);
    fe::Status status = ctx.emit(0, std::move(packet));
    if (!status.ok()) {
      return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
    }
    probe_->emitted.fetch_add(1);
    if (watermark_every_ != 0 && (n + 1) % watermark_every_ == 0) {
      status = ctx.emit(0, fe::make_watermark(static_cast<std::int64_t>(n + 1)));
      if (!status.ok() && status.code() != fe::StatusCode::Cancelled) {
        return status;
      }
    }
    if (count_ != 0 && n + 1 >= count_) {
      ctx.source_done();
    }
    return {};
  }

 private:
  ConfigProbe* probe_;
  std::uint64_t count_;
  std::uint64_t watermark_every_;
  std::chrono::microseconds pause_;
  std::uint64_t next_ = 0;
};

// "c.gain": forwards a fresh packet recording the gain and epoch it used. Parameters:
//   gain      Double [0, 1000], default 1, Hot, immediate_safe
//   label     String, default "x", Hot
//   mode      Enum {fast, precise}, default "fast", Warm
//   arch      String, default "cpu", Cold (NodeConstruction)
class GainNode final : public fe::Node {
 public:
  explicit GainNode(ConfigProbe* probe) : probe_(probe) {}

  static std::vector<fe::ParamSpec> params() {
    std::vector<fe::ParamSpec> specs(4);
    specs[0].id = "gain";
    specs[0].type = fe::ParamType::Double;
    specs[0].default_value = 1.0;
    specs[0].min = 0.0;
    specs[0].max = 1000.0;
    specs[0].unit = "x";
    specs[0].update_mode = fe::UpdateMode::Hot;
    specs[0].immediate_safe = true;
    specs[1].id = "label";
    specs[1].type = fe::ParamType::String;
    specs[1].default_value = std::string("x");
    specs[1].update_mode = fe::UpdateMode::Hot;
    specs[2].id = "mode";
    specs[2].type = fe::ParamType::Enum;
    specs[2].enum_values = {"fast", "precise"};
    specs[2].default_value = std::string("fast");
    specs[2].update_mode = fe::UpdateMode::Warm;
    specs[3].id = "arch";
    specs[3].type = fe::ParamType::String;
    specs[3].default_value = std::string("cpu");
    specs[3].category = fe::ParamCategory::NodeConstruction;
    specs[3].update_mode = fe::UpdateMode::Cold;
    return specs;
  }

  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d = describe("c.gain", {"in"}, {"out"});
    d.params = params();
    // Semantic check: a precise mode needs a gain of at most 100.
    d.validate_params = [](const fe::ParamSet& values) {
      const std::string* mode = values.get<std::string>("mode");
      const double* gain = values.get<double>("gain");
      if (mode != nullptr && gain != nullptr && *mode == "precise" && *gain > 100.0) {
        return fe::invalid_argument_error("precise mode supports a gain of at most 100");
      }
      return fe::Status();
    };
    return d;
  }

  fe::Status configure(const fe::NodeConfig& config) override {
    id_ = config.instance_id;
    const std::scoped_lock lock(probe_->mutex);
    probe_->configs.push_back(config);
    return {};
  }
  fe::Status warmup(fe::LifecycleContext&) override {
    probe_->warmups.fetch_add(1);
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    probe_->in_process.fetch_add(1);
    const fe::Packet& in = *ctx.input(0);
    fe::Packet out;
    out.header() = in.header();
    out.header().config_epoch = 0;  // a new packet: the engine stamps it
    out.metadata() = in.metadata();
    const double* gain = ctx.config().values.get<double>("gain");
    (void)out.metadata().set_double(id_ + ".gain", gain != nullptr ? *gain : -1.0);
    (void)out.metadata().set_int(id_ + ".epoch", static_cast<std::int64_t>(ctx.config_epoch()));
    (void)out.metadata().set_int(id_ + ".in", static_cast<std::int64_t>(in.header().config_epoch));
    const fe::Status status = ctx.emit(0, std::move(out));
    probe_->in_process.fetch_sub(1);
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  }
  fe::Status prepare_update(const fe::ConfigUpdate& update) override {
    probe_->prepares.fetch_add(1);
    const std::scoped_lock lock(probe_->mutex);
    if (probe_->reject == id_) {
      return fe::failed_precondition_error("not enough device memory for epoch " +
                                           std::to_string(update.epoch));
    }
    return {};
  }
  void abort_update(const fe::ConfigUpdate&) noexcept override { probe_->aborts.fetch_add(1); }
  fe::Status apply_update(fe::LifecycleContext& ctx, const fe::ConfigUpdate& update) override {
    if (probe_->in_process.load() != 0) {
      probe_->overlap = true;
    }
    probe_->applies.fetch_add(1);
    const std::string* mode = update.values.get<std::string>("mode");
    const std::scoped_lock lock(probe_->mutex);
    // Two gain nodes per chain: each emitted packet reaches the sink once.
    probe_->drained_at_apply = probe_->seen.size() == probe_->emitted.load();
    probe_->applied_modes.push_back(mode != nullptr ? *mode : "?");
    (void)ctx;
    return {};
  }

 private:
  ConfigProbe* probe_;
  std::string id_;
};

// "c.sink": records every packet.
class RecordingSink final : public fe::Node {
 public:
  explicit RecordingSink(ConfigProbe* probe) : probe_(probe) {}
  static fe::NodeDescriptor descriptor() { return describe("c.sink", {"in"}, {}); }
  fe::Status process(fe::ProcessContext& ctx) override {
    const fe::Packet& in = *ctx.input(0);
    Seen seen;
    seen.sequence = in.header().sequence;
    seen.epoch = in.header().config_epoch;
    seen.metadata = in.metadata();
    const std::scoped_lock lock(probe_->mutex);
    probe_->seen.push_back(std::move(seen));
    return {};
  }

 private:
  ConfigProbe* probe_;
};

inline void register_config_types(
    fe::NodeRegistry& registry, ConfigProbe& probe, std::uint64_t count = 0,
    std::uint64_t watermark_every = 0,
    std::chrono::microseconds pause = std::chrono::microseconds(200)) {
  ConfigProbe* p = &probe;
  REQUIRE(registry
              .register_node(CountingSource::descriptor(),
                             [p, count, watermark_every, pause] {
                               return std::unique_ptr<fe::Node>(
                                   new CountingSource(p, count, watermark_every, pause));
                             })
              .ok());
  REQUIRE(registry
              .register_node(GainNode::descriptor(),
                             [p] { return std::unique_ptr<fe::Node>(new GainNode(p)); })
              .ok());
  REQUIRE(registry
              .register_node(RecordingSink::descriptor(),
                             [p] { return std::unique_ptr<fe::Node>(new RecordingSink(p)); })
              .ok());
}

// src -> a -> b -> sink.
inline fe::GraphRevision chain_graph(const fe::NodeRegistry& registry, fe::NodeOptions a = {},
                                     fe::NodeOptions b = {}) {
  fe::GraphBuilder builder("chain", registry);
  builder.add_node("src", "c.source")
      .add_node("a", "c.gain", std::move(a))
      .add_node("b", "c.gain", std::move(b))
      .add_node("sink", "c.sink")
      .connect({"src", "out"}, {"a", "in"})
      .connect({"a", "out"}, {"b", "in"})
      .connect({"b", "out"}, {"sink", "in"});
  return build(builder);
}

inline fe::ConfigTransaction gains(std::uint64_t expected, double a, double b,
                                   fe::EffectBoundary boundary) {
  fe::ConfigTransaction txn;
  txn.expected_epoch = expected;
  txn.set["a"].set("gain", a);
  txn.set["b"].set("gain", b);
  txn.boundary = boundary;
  return txn;
}

inline bool wait_count(ConfigProbe& probe, std::size_t count) {
  return eventually([&] { return probe.count() >= count; });
}

}  // namespace fe_test
