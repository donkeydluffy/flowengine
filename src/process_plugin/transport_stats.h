// The counters behind TransportMetrics (E5, FR-OBS-006): what the engine side of one
// connection (a Channel) counts, and the heartbeat's round-trip and bandwidth bookkeeping.
// One TransportCounters per connection role of a Plugin (control, and data for a remote
// peer); it outlives the connections, so the counters keep counting across a host restart or
// a remote reconnection while new_link() starts the round-trip and bandwidth windows over.
//
// The data path (Channel) only adds to relaxed atomics, once per write or read call, never
// per byte, and reads the clock twice per frame and per payload chunk (serialization time).
// Everything else (Ping/Pong bookkeeping, the bandwidth ring) runs once per heartbeat under
// a mutex no data path touches.
#pragma once

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>

#include "flowengine/transport_metrics.h"

namespace fe::process_plugin {

class TransportCounters {
 public:
  // The span the bandwidth is measured over, and the least time between two samples of it.
  static constexpr std::int64_t kBandwidthWindowNs = 5'000'000'000;
  static constexpr std::int64_t kSampleSpacingNs = 100'000'000;
  // Round trips the minimum, mean and maximum are taken over.
  static constexpr std::size_t kRttWindow = 16;

  TransportCounters() = default;
  TransportCounters(const TransportCounters&) = delete;
  TransportCounters& operator=(const TransportCounters&) = delete;
  TransportCounters(TransportCounters&&) = delete;
  TransportCounters& operator=(TransportCounters&&) = delete;
  ~TransportCounters() = default;

  // ---- Data path (any thread) ----
  void add_sent(std::uint64_t bytes) noexcept { sent_bytes_.fetch_add(bytes, kRelaxed); }
  void add_received(std::uint64_t bytes) noexcept { received_bytes_.fetch_add(bytes, kRelaxed); }
  void frame_sent() noexcept { sent_frames_.fetch_add(1, kRelaxed); }
  void frame_received() noexcept { received_frames_.fetch_add(1, kRelaxed); }
  void add_serialize(std::int64_t ns) noexcept {
    if (ns > 0) {
      serialize_ns_.fetch_add(static_cast<std::uint64_t>(ns), kRelaxed);
    }
  }
  void add_deserialize(std::int64_t ns) noexcept {
    if (ns > 0) {
      deserialize_ns_.fetch_add(static_cast<std::uint64_t>(ns), kRelaxed);
    }
  }

  // ---- Heartbeat ----
  // A new connection uses the counters: forgets the round trips and the bandwidth samples
  // (and takes the first one).
  void new_link(std::int64_t now_ns) noexcept;
  // A Ping is about to be written at `now_ns`: its sequence number (>= 1), for the Ping's
  // call field. Only the latest Ping is awaited.
  std::uint64_t ping_begin(std::int64_t now_ns) noexcept;
  // The Ping `sequence` was not written after all.
  void ping_aborted(std::uint64_t sequence) noexcept;
  // A Pong with call field `call` was read at `now_ns`: a round trip when it answers the
  // awaited Ping (a Pong that echoes something else, or answers a Ping twice, is ignored).
  void pong(std::uint64_t call, std::int64_t now_ns) noexcept;
  // Takes a bandwidth sample unless the last is less than kSampleSpacingNs old.
  void sample(std::int64_t now_ns) noexcept;

  TransportChannelMetrics snapshot(std::int64_t now_ns) const noexcept;

 private:
  static constexpr std::memory_order kRelaxed = std::memory_order_relaxed;
  static constexpr std::size_t kSamples = 64;
  static_assert(kSamples * kSampleSpacingNs > kBandwidthWindowNs);

  struct Sample {
    std::int64_t at_ns = 0;
    std::uint64_t sent = 0;
    std::uint64_t received = 0;
  };

  void sample_locked(std::int64_t now_ns) noexcept;

  // The writer's counters and the reader's sit on different cache lines: the send path and
  // the reader thread must not contend for one.
  alignas(64) std::atomic<std::uint64_t> sent_bytes_{0};
  std::atomic<std::uint64_t> sent_frames_{0};
  std::atomic<std::uint64_t> serialize_ns_{0};
  alignas(64) std::atomic<std::uint64_t> received_bytes_{0};
  std::atomic<std::uint64_t> received_frames_{0};
  std::atomic<std::uint64_t> deserialize_ns_{0};

  mutable std::mutex mutex_;
  // Round trips.
  std::uint64_t ping_sequence_ = 0;
  std::int64_t ping_sent_ns_ = 0;
  bool ping_open_ = false;
  std::uint64_t rtt_samples_ = 0;
  std::array<std::int64_t, kRttWindow> rtt_{};
  // Bandwidth samples, oldest overwritten first.
  std::array<Sample, kSamples> ring_{};
  std::size_t ring_count_ = 0;
  std::size_t ring_next_ = 0;
};

// Charges the time from construction to destruction to a counter of `counters` (none when
// null): the serialization or deserialization cost of a scope.
class ScopedTransportTimer {
 public:
  enum class Kind : std::uint8_t { Serialize, Deserialize };

  ScopedTransportTimer(TransportCounters* counters, Kind kind) noexcept;
  ScopedTransportTimer(const ScopedTransportTimer&) = delete;
  ScopedTransportTimer& operator=(const ScopedTransportTimer&) = delete;
  ScopedTransportTimer(ScopedTransportTimer&&) = delete;
  ScopedTransportTimer& operator=(ScopedTransportTimer&&) = delete;
  ~ScopedTransportTimer();

  // Charges the time so far and stops counting (the destructor then charges nothing) until
  // restart(): for a scope with a stretch that must not count (waiting for the socket).
  void stop() noexcept;
  void restart() noexcept;

 private:
  TransportCounters* counters_;
  Kind kind_;
  // 0: stopped.
  std::int64_t start_ns_;
};

}  // namespace fe::process_plugin
