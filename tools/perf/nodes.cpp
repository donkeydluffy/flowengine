#include "nodes.h"

#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/metrics.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

namespace fe::perf {
namespace {

constexpr std::size_t kPageBytes = 4096;
constexpr std::int64_t kNsPerSecond = 1'000'000'000;
constexpr std::int64_t kUnpacedPeriodNs = 1'000'000;
// Longest sleep between two cancellation checks of a paced source.
constexpr std::int64_t kSleepSliceNs = 20'000'000;
// Wait of an unpaced source whose pool has no free block.
constexpr std::chrono::microseconds kPoolRetry{50};

NodeDescriptor base(std::string type_id) {
  NodeDescriptor d;
  d.type_id = std::move(type_id);
  d.display_name = d.type_id;
  d.version = {1, 0, 0};
  d.implementation_version = "perf";
  return d;
}

void write_payload(std::byte* data, std::size_t size, std::uint64_t frame, Touch touch) {
  if (touch == Touch::Full) {
    std::memset(data, static_cast<int>(frame & 0xFFU), size);
  } else if (touch == Touch::Pages) {
    for (std::size_t offset = 0; offset < size; offset += kPageBytes) {
      std::memcpy(data + offset, &frame, std::min(sizeof(frame), size - offset));
    }
  }
  std::memcpy(data, &frame, std::min(sizeof(frame), size));
}

std::uint64_t read_payload(const std::byte* data, std::size_t size, Touch touch) {
  std::uint64_t sum = 0;
  std::uint64_t word = 0;
  const std::size_t step = touch == Touch::Full ? sizeof(word) : kPageBytes;
  const std::size_t end = touch == Touch::Stamp ? std::min(size, sizeof(word)) : size;
  for (std::size_t offset = 0; offset < end; offset += step) {
    word = 0;
    std::memcpy(&word, data + offset, std::min(sizeof(word), size - offset));
    sum ^= word + offset;
  }
  return sum;
}

class Source final : public Node {
 public:
  Source(SourceOptions options, std::shared_ptr<SourceStats> stats)
      : options_(options),
        stats_(std::move(stats)),
        period_ns_(options.rate_hz > 0.0 ? static_cast<std::int64_t>(
                                               static_cast<double>(kNsPerSecond) / options.rate_hz)
                                         : kUnpacedPeriodNs) {}

  Status prepare(LifecycleContext& ctx) override {
    if (options_.payload_bytes == 0) {
      return {};
    }
    BufferPoolOptions pool_options;
    pool_options.name = std::string(ctx.instance_id()) + ".frames";
    pool_options.size_classes.push_back(SizeClassOptions{
        options_.payload_bytes, std::max<std::uint32_t>(options_.pool_blocks, 1), 0});
    pool_options.memory_domain = options_.memory_domain;
    pool_options.hooks = ctx.hooks();
    FE_ASSIGN_OR_RETURN(pool_, BufferPool::create(std::move(pool_options)));
    stats_->pool.set(pool_);
    return {};
  }

  Status start(LifecycleContext& /*ctx*/) override {
    next_ = 0;
    start_ns_ = 0;
    return {};
  }

  Status process(ProcessContext& ctx) override {
    if (options_.frames != 0 && next_ >= options_.frames) {
      ctx.source_done();
      return {};
    }
    if (start_ns_ == 0) {
      start_ns_ = now_ns();
    }
    if (options_.rate_hz > 0.0 && !pace(ctx)) {
      return {};
    }
    Packet packet;
    packet.header().stream_key = options_.stream_key;
    packet.header().sequence = next_;
    packet.header().event_time_ns = static_cast<std::int64_t>(next_) * period_ns_;
    if (pool_.valid()) {
      Result<WritableLease> lease = pool_.acquire(options_.payload_bytes);
      if (!lease.ok()) {
        if (lease.status().code() != StatusCode::ResourceExhausted) {
          return lease.status();
        }
        if (options_.rate_hz > 0.0) {
          stats_->pool_drops.fetch_add(1, std::memory_order_relaxed);
          advance(ctx, 1);
        } else {
          stats_->pool_waits.fetch_add(1, std::memory_order_relaxed);
          std::this_thread::sleep_for(kPoolRetry);
        }
        return {};
      }
      write_payload(lease->data(), options_.payload_bytes, next_, options_.touch);
      FE_RETURN_IF_ERROR(packet.add_payload(BufferView(std::move(*lease).publish())));
    }
    const std::int64_t now = now_ns();
    packet.header().ingest_time_ns = now;
    const Status emitted = ctx.emit(0, std::move(packet));
    if (!emitted.ok()) {
      return emitted.code() == StatusCode::Cancelled ? Status() : emitted;
    }
    stats_->emitted.fetch_add(1, std::memory_order_relaxed);
    stats_->payload_bytes.fetch_add(options_.payload_bytes, std::memory_order_relaxed);
    std::int64_t expected = 0;
    stats_->first_emit_ns.compare_exchange_strong(expected, now);
    stats_->last_emit_ns.store(now, std::memory_order_relaxed);
    advance(ctx, 1);
    return {};
  }

 private:
  // Waits for the frame's slot; skips (and counts) the slots already missed. False when the
  // activation should end without emitting (cancelled, or the last frame was skipped).
  bool pace(ProcessContext& ctx) {
    const std::int64_t deadline = start_ns_ + (static_cast<std::int64_t>(next_) * period_ns_);
    for (std::int64_t now = now_ns(); now < deadline; now = now_ns()) {
      if (ctx.cancelled()) {
        return false;
      }
      std::this_thread::sleep_for(
          std::chrono::nanoseconds(std::min(deadline - now, kSleepSliceNs)));
    }
    const std::int64_t late = now_ns() - deadline;
    if (late >= period_ns_) {
      const auto missed = static_cast<std::uint64_t>(late / period_ns_);
      stats_->late_drops.fetch_add(missed, std::memory_order_relaxed);
      advance(ctx, missed);
      return options_.frames == 0 || next_ < options_.frames;
    }
    return true;
  }

  void advance(ProcessContext& ctx, std::uint64_t frames) {
    next_ += frames;
    if (options_.frames != 0 && next_ >= options_.frames) {
      ctx.source_done();
    }
  }

  SourceOptions options_;
  std::shared_ptr<SourceStats> stats_;
  std::int64_t period_ns_;
  BufferPool pool_;
  std::uint64_t next_ = 0;
  std::int64_t start_ns_ = 0;
};

class Forward final : public Node {
 public:
  Status process(ProcessContext& ctx) override {
    const PacketRef packet = ctx.input_ref(0);
    if (!packet) {
      return {};
    }
    const Status emitted = ctx.emit(0, packet);
    return emitted.code() == StatusCode::Cancelled ? Status() : emitted;
  }
};

class Sink final : public Node {
 public:
  Sink(Touch touch, std::shared_ptr<SinkStats> stats) : touch_(touch), stats_(std::move(stats)) {}

  Status process(ProcessContext& ctx) override {
    const std::int64_t now = now_ns();
    const Packet* packet = ctx.input(0);
    if (packet == nullptr) {
      return {};
    }
    const std::int64_t ingest = packet->header().ingest_time_ns;
    if (ingest != 0 && ingest >= stats_->record_after_ns.load(std::memory_order_relaxed) &&
        now >= ingest) {
      stats_->latency.record(static_cast<std::uint64_t>(now - ingest));
    }
    std::uint64_t bytes = 0;
    for (std::size_t i = 0; i < packet->payload_count(); ++i) {
      const BufferView& view = packet->payload(i);
      checksum_ ^= read_payload(view.data(), view.length(), touch_);
      bytes += view.length();
    }
    stats_->packets.fetch_add(1, std::memory_order_relaxed);
    stats_->payload_bytes.fetch_add(bytes, std::memory_order_relaxed);
    stats_->last_receive_ns.store(now_ns(), std::memory_order_relaxed);
    return {};
  }

 private:
  Touch touch_;
  std::shared_ptr<SinkStats> stats_;
  // Keeps the reads observable.
  std::uint64_t checksum_ = 0;
};

}  // namespace

Result<Touch> parse_touch(std::string_view name) {
  if (name == "stamp") {
    return Touch::Stamp;
  }
  if (name == "pages") {
    return Touch::Pages;
  }
  if (name == "full") {
    return Touch::Full;
  }
  return invalid_argument_error("payload touch must be stamp, pages or full");
}

std::string_view touch_name(Touch touch) noexcept {
  switch (touch) {
    case Touch::Stamp:
      return "stamp";
    case Touch::Pages:
      return "pages";
    case Touch::Full:
      return "full";
  }
  return "unknown";
}

BufferPool PoolSlot::get() const {
  const std::scoped_lock lock(mutex_);
  return pool_;
}

void PoolSlot::set(BufferPool pool) {
  const std::scoped_lock lock(mutex_);
  pool_ = std::move(pool);
}

void LatencyRecorder::record(std::uint64_t ns) {
  const std::scoped_lock lock(mutex_);
  histogram_.record(ns);
}

LatencySummary LatencyRecorder::summary() const {
  const std::scoped_lock lock(mutex_);
  return histogram_.summary();
}

std::int64_t now_ns() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::steady_clock::now().time_since_epoch())
      .count();
}

Status register_source(NodeRegistry& registry, std::string type_id, SourceOptions options,
                       std::shared_ptr<SourceStats> stats) {
  NodeDescriptor d = base(std::move(type_id));
  d.outputs.push_back(PortDescriptor::of("out"));
  // Pacing sleeps: the source owns its thread instead of holding a shared worker.
  d.concurrency = Concurrency::dedicated_thread();
  d.may_block = true;
  return registry.register_node(std::move(d), [options, stats = std::move(stats)] {
    return std::unique_ptr<Node>(new Source(options, stats));
  });
}

Status register_forward(NodeRegistry& registry, std::string type_id) {
  NodeDescriptor d = base(std::move(type_id));
  d.inputs.push_back(PortDescriptor::of("in"));
  d.outputs.push_back(PortDescriptor::of("out"));
  d.concurrency = Concurrency::reentrant();
  return registry.register_node(std::move(d), [] { return std::unique_ptr<Node>(new Forward()); });
}

Status register_sink(NodeRegistry& registry, std::string type_id, Touch touch,
                     std::shared_ptr<SinkStats> stats) {
  NodeDescriptor d = base(std::move(type_id));
  PortDescriptor in = PortDescriptor::of("in");
  in.fan_in = FanIn::Merge;
  d.inputs.push_back(in);
  d.concurrency = Concurrency::instance_serial();
  return registry.register_node(std::move(d), [touch, stats = std::move(stats)] {
    return std::unique_ptr<Node>(new Sink(touch, stats));
  });
}

}  // namespace fe::perf
