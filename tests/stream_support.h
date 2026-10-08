// Helpers for run-mode, control-packet and streaming tests: a counting source, a
// forwarding transform and a recording sink whose code never depends on the run mode.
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

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"

namespace fe_test {

// Shared observations of the nodes of one test.
struct Observed {
  std::atomic<std::uint64_t> emitted{0};
  std::atomic<std::uint64_t> forwarded{0};
  std::atomic<std::uint64_t> sunk{0};
  std::atomic<int> flushes{0};
  std::atomic<int> stops{0};
  std::atomic<int> cancels{0};
  std::mutex mutex;
  std::vector<fe::StopMode> stop_modes;
  std::vector<std::uint64_t> sunk_sequences;

  std::vector<std::uint64_t> sequences() {
    const std::scoped_lock lock(mutex);
    return sunk_sequences;
  }
};

struct SourceSpec {
  // Packets to emit; 0 = unbounded (until the run stops).
  std::uint64_t count = 0;
  // A watermark (event time = sequence) after every `watermark_every` packets; 0 = none.
  std::uint64_t watermark_every = 0;
  // Sleep per activation.
  std::chrono::microseconds pause{0};
  // Position reports (FR-MAIN-003).
  fe::SourceRecovery recovery = fe::SourceRecovery::Offset;
  // First sequence number (resume from an offset).
  std::uint64_t first = 0;
};

// "t.source": one packet per activation with sequence = event time = n, reporting
// offset = n + 1 of `count`.
inline void add_source_type(fe::NodeRegistry& registry, const std::string& type_id, SourceSpec spec,
                            Observed& observed) {
  NodeHooks hooks;
  auto next = std::make_shared<std::atomic<std::uint64_t>>(0);
  hooks.start = [next, spec](fe::LifecycleContext&) {
    next->store(spec.first);
    return fe::Status();
  };
  hooks.process = [next, spec, &observed](fe::ProcessContext& ctx) {
    if (spec.pause.count() > 0) {
      std::this_thread::sleep_for(spec.pause);
    }
    const std::uint64_t n = next->fetch_add(1);
    if (spec.count != 0 && n >= spec.count) {
      ctx.source_done();
      return fe::Status();
    }
    fe::Packet packet;
    packet.header().sequence = n;
    packet.header().event_time_ns = static_cast<std::int64_t>(n);
    const fe::Status status = ctx.emit(0, std::move(packet));
    if (!status.ok()) {
      return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
    }
    observed.emitted.fetch_add(1);
    fe::SourcePosition position;
    position.offset = n + 1;
    position.range_begin = spec.first;
    position.range_end = n + 1;
    position.total = spec.count;
    FE_RETURN_IF_ERROR(ctx.report_position(position));
    if (spec.watermark_every != 0 && (n + 1) % spec.watermark_every == 0) {
      const fe::Status mark = ctx.emit(0, fe::make_watermark(static_cast<std::int64_t>(n + 1)));
      if (!mark.ok() && mark.code() != fe::StatusCode::Cancelled) {
        return mark;
      }
    }
    if (spec.count != 0 && n + 1 >= spec.count) {
      ctx.source_done();
    }
    return fe::Status();
  };
  hooks.stop = [&observed](fe::LifecycleContext&, fe::StopMode mode) {
    observed.stops.fetch_add(1);
    const std::scoped_lock lock(observed.mutex);
    observed.stop_modes.push_back(mode);
    return fe::Status();
  };
  fe::NodeDescriptor descriptor = describe(type_id, {}, {"out"});
  descriptor.source_recovery = spec.recovery;
  add_type(registry, descriptor, hooks);
}

// "t.forward": forwards its input (zero copy), optionally sleeping.
inline void add_forward_type(fe::NodeRegistry& registry, const std::string& type_id,
                             Observed& observed,
                             fe::Concurrency concurrency = fe::Concurrency::instance_serial(),
                             std::chrono::microseconds pause = std::chrono::microseconds(0)) {
  NodeHooks hooks;
  hooks.process = [&observed, pause](fe::ProcessContext& ctx) {
    if (pause.count() > 0) {
      std::this_thread::sleep_for(pause);
    }
    observed.forwarded.fetch_add(1);
    const fe::Status status = ctx.emit(0, ctx.input_ref(0));
    return status.code() == fe::StatusCode::Cancelled ? fe::Status() : status;
  };
  add_type(registry, describe(type_id, {"in"}, {"out"}, concurrency), hooks);
}

// "t.sink": records the sequences it receives and its flush/stop calls.
inline void add_sink_type(fe::NodeRegistry& registry, const std::string& type_id,
                          Observed& observed,
                          std::chrono::microseconds pause = std::chrono::microseconds(0)) {
  NodeHooks hooks;
  hooks.process = [&observed, pause](fe::ProcessContext& ctx) {
    if (pause.count() > 0) {
      std::this_thread::sleep_for(pause);
    }
    observed.sunk.fetch_add(1);
    const std::scoped_lock lock(observed.mutex);
    observed.sunk_sequences.push_back(ctx.input(0)->header().sequence);
    return fe::Status();
  };
  hooks.flush = [&observed](fe::ProcessContext&) {
    observed.flushes.fetch_add(1);
    return fe::Status();
  };
  hooks.stop = [&observed](fe::LifecycleContext&, fe::StopMode mode) {
    observed.stops.fetch_add(1);
    const std::scoped_lock lock(observed.mutex);
    observed.stop_modes.push_back(mode);
    return fe::Status();
  };
  hooks.on_cancel = [&observed] { observed.cancels.fetch_add(1); };
  add_type(registry, describe(type_id, {"in"}, {}), hooks);
}

inline std::unique_ptr<fe::GraphInstance> instantiate(fe::Engine& engine,
                                                      const fe::GraphRevision& graph) {
  fe::Result<std::unique_ptr<fe::GraphInstance>> instance = engine.instantiate(graph);
  INFO(instance.status().to_string());
  REQUIRE(instance.ok());
  return std::move(instance).value();
}

inline fe::RunOptions stream_options(fe::RunMode mode = fe::RunMode::ContinuousStream) {
  fe::RunOptions options;
  options.mode = mode;
  return options;
}

inline void require_state(fe::GraphInstance& instance, fe::RunState state,
                          std::int64_t timeout_ns = 30'000'000'000) {
  const fe::Result<fe::RunState> reached = instance.wait_for_state(state, timeout_ns);
  INFO(reached.status().to_string());
  REQUIRE(reached.ok());
}

inline fe::RunResult wait_result(fe::GraphInstance& instance) {
  fe::Result<fe::RunResult> result = instance.wait(60'000'000'000);
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  return std::move(result).value();
}

}  // namespace fe_test
