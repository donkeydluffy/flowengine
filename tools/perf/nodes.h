// Node types shared by flowengine-soak and flowengine-bench: a paced camera-like source that
// fills pooled payloads in place, a zero-copy forwarder and a read-only sink. Each instance
// reports into a statistics object the tool owns (captured by the factory), so the tool can
// read counters, pool usage and latency while the graph runs.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>

#include "flowengine/buffer.h"
#include "flowengine/metrics.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

namespace fe::perf {

// How a source writes and a sink reads each payload.
enum class Touch : std::uint8_t {
  // Only the first 8 bytes (a frame stamp).
  Stamp = 0,
  // One 8-byte word per 4 KiB page: every page is written / read, at little CPU cost.
  Pages = 1,
  // Every byte (memset-like fill, byte-wise checksum read).
  Full = 2,
};

// Parses "stamp", "pages" or "full".
Result<Touch> parse_touch(std::string_view name);
std::string_view touch_name(Touch touch) noexcept;

struct SourceOptions {
  // Frames per second; 0 = as fast as the graph accepts them (backpressure and the pool
  // bound the rate).
  double rate_hz = 30.0;
  // Frames to emit before the source ends; 0 = until the run is stopped.
  std::uint64_t frames = 0;
  // Payload per frame (0 = no payload) and the pool blocks bounding the frames alive at once.
  std::size_t payload_bytes = 0;
  std::uint32_t pool_blocks = 8;
  // The pool's memory: SharedMemory (FE_WITH_SHM_IPC builds) lets process plugin nodes read
  // the payloads without a copy (flowengine-ipc-bench).
  MemoryDomain memory_domain = MemoryDomain::HostHeap;
  Touch touch = Touch::Pages;
  std::uint64_t stream_key = 0;
};

// A pool handle shared between a node (which creates the pool in prepare()) and the tool
// (which reads its statistics while the graph runs).
class PoolSlot {
 public:
  // Invalid before prepare() or without payloads.
  BufferPool get() const;
  void set(BufferPool pool);

 private:
  mutable std::mutex mutex_;
  BufferPool pool_;
};

// Thread-safe latency histogram.
class LatencyRecorder {
 public:
  void record(std::uint64_t ns);
  LatencySummary summary() const;

 private:
  mutable std::mutex mutex_;
  LatencyHistogram histogram_;
};

// Counters of one source instance. Paced sources drop a frame (like a camera that has no
// free buffer or missed its slot) when no pool block is free, or skip the slots it missed
// when it was activated late (backpressure); unpaced ones wait for a block instead.
struct SourceStats {
  std::atomic<std::uint64_t> emitted{0};
  std::atomic<std::uint64_t> payload_bytes{0};
  std::atomic<std::uint64_t> late_drops{0};
  std::atomic<std::uint64_t> pool_drops{0};
  std::atomic<std::uint64_t> pool_waits{0};
  // Monotonic clock of the first and last emitted frame, nanoseconds (0 = none yet).
  std::atomic<std::int64_t> first_emit_ns{0};
  std::atomic<std::int64_t> last_emit_ns{0};
  PoolSlot pool;
};

struct SinkStats {
  std::atomic<std::uint64_t> packets{0};
  std::atomic<std::uint64_t> payload_bytes{0};
  std::atomic<std::int64_t> last_receive_ns{0};
  // Hop latency (PacketHeader::ingest_time_ns stamped by the source -> start of the sink's
  // process()) of packets ingested at or after `record_after_ns` (monotonic clock).
  std::atomic<std::int64_t> record_after_ns{0};
  LatencyRecorder latency;
};

// Monotonic clock (std::chrono::steady_clock, as the engine's), nanoseconds.
std::int64_t now_ns() noexcept;

// Registers a source type ("out", DedicatedThread: pacing sleeps on the source's own thread)
// whose instances share `options` and report into `stats`.
Status register_source(NodeRegistry& registry, std::string type_id, SourceOptions options,
                       std::shared_ptr<SourceStats> stats);
// Zero-copy forwarder ("in" -> "out"), Reentrant.
Status register_forward(NodeRegistry& registry, std::string type_id);
// Reads every payload per `touch` ("in", fan-in Merge), InstanceSerial; instances share
// `stats`.
Status register_sink(NodeRegistry& registry, std::string type_id, Touch touch,
                     std::shared_ptr<SinkStats> stats);

}  // namespace fe::perf
