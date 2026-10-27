// Helpers for replay tests: a recorded "line" graph (gen -> scale -> tag -> output "out",
// scale also feeding a device sink with side effects) and its recording.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/recording/replay.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "recording_support.h"
#include "run_support.h"
#include "test_support.h"

namespace fe_test {

namespace rec = fe::recording;

// Packets the device sinks processed (all instances).
inline std::atomic<int>& device_writes() {
  static std::atomic<int> writes{0};
  return writes;
}

// Source "t.gen": param "count" packets (default 6); packet i has frame (sequence)
// i / "frame" (default 1), stream key i % frame, event time 1000 + 100 i, metadata "i" and a
// 16-byte payload. With a clock (param "clock" = the FakeClock's address), the clock is
// set to 1'000'000 + i x "step_ns" (default 20 ms) before packet i is emitted.
class GenNode final : public fe::Node {
 public:
  fe::Status configure(const fe::NodeConfig& config) override {
    const auto param = [&config](const char* key, std::int64_t fallback) {
      const std::int64_t* value = config.params.get<std::int64_t>(key);
      return value != nullptr ? *value : fallback;
    };
    count_ = param("count", 6);
    frame_ = param("frame", 1);
    step_ns_ = param("step_ns", 20'000'000);
    // NOLINTNEXTLINE(performance-no-int-to-ptr): a test-only clock handed over as a param.
    clock_ = reinterpret_cast<FakeClock*>(static_cast<std::intptr_t>(param("clock", 0)));
    return {};
  }
  fe::Status prepare(fe::LifecycleContext& /*ctx*/) override {
    pool_ = make_pool(64, 64);
    return {};
  }
  fe::Status start(fe::LifecycleContext& /*ctx*/) override {
    next_ = 0;
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    if (next_ >= count_) {
      ctx.source_done();
      return {};
    }
    const std::int64_t i = next_++;
    if (clock_ != nullptr) {
      clock_->set(1'000'000 + (i * step_ns_));
    }
    fe::Packet packet;
    packet.header().sequence = static_cast<std::uint64_t>(i / frame_);
    packet.header().stream_key = static_cast<std::uint64_t>(i % frame_);
    packet.header().event_time_ns = 1000 + (100 * i);
    FE_RETURN_IF_ERROR(packet.metadata().set_int("i", i));
    FE_RETURN_IF_ERROR(packet.add_payload(fe::BufferView(make_filled(pool_, 16))));
    return ctx.emit(0, std::move(packet));
  }

 private:
  std::int64_t count_ = 0;
  std::int64_t frame_ = 1;
  std::int64_t step_ns_ = 0;
  std::int64_t next_ = 0;
  FakeClock* clock_ = nullptr;
  fe::BufferPool pool_;
};

// "t.scale": forwards a copy with metadata "scaled" = i x param "factor" (default 2).
class ScaleNode final : public fe::Node {
 public:
  fe::Status configure(const fe::NodeConfig& config) override {
    const std::int64_t* factor = config.params.get<std::int64_t>("factor");
    factor_ = factor != nullptr ? *factor : 2;
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    fe::Packet out = *ctx.input(0);
    const std::int64_t* i = out.metadata().get<std::int64_t>("i");
    FE_RETURN_IF_ERROR(out.metadata().set_int("scaled", (i != nullptr ? *i : -1) * factor_));
    return ctx.emit(0, std::move(out));
  }

 private:
  std::int64_t factor_ = 2;
};

// "t.tag": forwards a copy with metadata "tag" = "t".
class TagNode final : public fe::Node {
 public:
  fe::Status process(fe::ProcessContext& ctx) override {
    fe::Packet out = *ctx.input(0);
    FE_RETURN_IF_ERROR(out.metadata().set_string("tag", "t"));
    return ctx.emit(0, std::move(out));
  }
};

// "t.device": a sink that writes to a device (SideEffect::DeviceWrite), operation "fire".
class DeviceNode final : public fe::Node {
 public:
  fe::Status process(fe::ProcessContext& /*ctx*/) override {
    device_writes().fetch_add(1);
    return {};
  }
  fe::Status invoke(fe::OperationContext& /*ctx*/) override { return {}; }
};

template <typename T>
void register_type(fe::NodeRegistry& registry, fe::NodeDescriptor descriptor) {
  REQUIRE(
      registry
          .register_node(std::move(descriptor), [] { return std::unique_ptr<fe::Node>(new T()); })
          .ok());
}

// With `schemas`, gen writes schema 7 at version 2 and scale reads it at version 3, a version
// range the registry declares (FR-DATA-030).
inline void register_line_types(fe::NodeRegistry& registry, bool schemas = false) {
  fe::NodeDescriptor gen = describe("t.gen", {}, {"out"});
  fe::NodeDescriptor scale = describe("t.scale", {"in"}, {"out"});
  if (schemas) {
    gen.outputs[0].schema_id = 7;
    gen.outputs[0].schema_version = 2;
    scale.inputs[0].schema_id = 7;
    scale.inputs[0].schema_version = 3;
    REQUIRE(registry.schemas().register_schema({7, "line-frame", 3, 2}).ok());
  }
  register_type<GenNode>(registry, gen);
  register_type<ScaleNode>(registry, scale);
  register_type<TagNode>(registry, describe("t.tag", {"in"}, {"out"}));
  fe::NodeDescriptor device = describe("t.device", {"in"}, {});
  device.side_effect = fe::SideEffect::DeviceWrite;
  fe::OperationDescriptor fire;
  fire.id = "fire";
  device.operations.push_back(fire);
  register_type<DeviceNode>(registry, device);
  // Same ports as t.tag, but another data type.
  fe::NodeDescriptor cloud = describe("t.cloud", {"in"}, {"out"});
  cloud.inputs[0].data_type = "test.cloud";
  cloud.outputs[0].data_type = "test.cloud";
  register_type<TagNode>(registry, cloud);
}

struct LineOptions {
  std::int64_t count = 6;
  std::int64_t frame = 1;
  std::int64_t factor = 2;
  FakeClock* clock = nullptr;
};

// gen -> scale -> tag -> output "out"; scale -> device.
inline fe::GraphRevision line_graph(const fe::NodeRegistry& registry,
                                    const LineOptions& line = {}) {
  fe::NodeOptions gen;
  REQUIRE(gen.params.set_int("count", line.count).ok());
  REQUIRE(gen.params.set_int("frame", line.frame).ok());
  // NOLINTNEXTLINE(*-reinterpret-cast)
  REQUIRE(gen.params.set_int("clock", reinterpret_cast<std::intptr_t>(line.clock)).ok());
  fe::NodeOptions scale;
  REQUIRE(scale.params.set_int("factor", line.factor).ok());
  fe::GraphBuilder builder("line", registry);
  builder.add_node("gen", "t.gen", gen)
      .add_node("scale", "t.scale", scale)
      .add_node("tag", "t.tag")
      .add_node("device", "t.device")
      .connect({"gen", "out"}, {"scale", "in"})
      .connect({"scale", "out"}, {"tag", "in"})
      .connect({"scale", "out"}, {"device", "in"})
      .add_output("out", {"tag", "out"});
  return build(builder);
}

// Records one SingleShot run of `graph` (every output port at `level`, a FakeClock as the
// recorder clock) into `directory`; returns the run's "out" packets.
inline std::vector<fe::PacketRef> record_line(
    const fe::GraphRevision& graph, const std::string& directory, FakeClock& clock,
    rec::RecordLevel level = rec::RecordLevel::FullPayload,
    std::size_t chunk_bytes = std::size_t{1} << 20U) {
  rec::RecordingPolicy policy;
  policy.limits.max_total_bytes = rec::kUnboundedCapacity;
  policy.directory = directory;
  policy.points = {point(rec::PointKind::Run, level)};
  policy.limits.chunk_bytes = chunk_bytes;
  rec::RecorderOptions options;
  options.clock = clock.function();
  auto recorder = make_recorder(policy, options);
  std::vector<fe::PacketRef> out;
  {
    fe::EngineOptions engine_options;
    engine_options.hooks.packet_tap = recorder->tap();
    const auto engine = make_engine(std::move(engine_options));
    fe::Result<fe::SingleShotResult> result = engine->run_single_shot(graph, {});
    INFO(result.status().to_string());
    REQUIRE(result.ok());
    out = result->outputs["out"];
  }
  REQUIRE(recorder->stop().ok());
  return out;
}

// The channel recording the packets emitted by `node`.`port`.
inline std::uint32_t producer_channel(const rec::RecordingInfo& info, const std::string& node,
                                      const std::string& port = "out") {
  for (const rec::RecordedChannel& channel : info.channels) {
    if (channel.from_node == node && channel.from_port == port) {
      return channel.id;
    }
  }
  return 0;
}

inline rec::PacketDigest digest_of(const std::vector<fe::PacketRef>& packets) {
  rec::PacketDigest digest;
  for (const fe::PacketRef& packet : packets) {
    digest.add(*packet);
  }
  return digest;
}

inline std::unique_ptr<rec::Replay> make_replay(const rec::RecordingReader& reader,
                                                fe::Engine& engine, const fe::GraphRevision& graph,
                                                rec::ReplayOptions options) {
  fe::Result<std::unique_ptr<rec::Replay>> replay =
      rec::Replay::create(reader, engine, graph, std::move(options));
  INFO(replay.status().to_string());
  REQUIRE(replay.ok());
  return std::move(replay).value();
}

inline rec::ReplayResult finish_replay(rec::Replay& replay) {
  fe::Result<rec::ReplayResult> result = replay.wait();
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  INFO(result->status.to_string());
  REQUIRE(result->status.ok());
  return std::move(result).value();
}

}  // namespace fe_test
