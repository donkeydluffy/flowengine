// Bounded queue of one edge with its queue-full policy (FR-QUEUE-001..004, 006).
// Not thread-safe: the owning graph instance serializes access with its scheduling lock.
//
// Control packets (FR-QUEUE-003/005) keep their position among the data packets but are
// exempt from the policy: they never count against max_packets/max_bytes, are never
// dropped, sampled, coalesced or evicted, and are never subject to max_staged_packets.
// A watermark directly behind another (queued or staged) watermark replaces it with the
// later time, so their number stays bounded by the data packets between them.
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <string>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/status.h"

#include "internal/spill_store.h"

namespace fe::detail {

class EventBus;

struct QueuedPacket {
  PacketRef packet;
  std::size_t bytes = 0;
  std::int64_t enqueued_ns = 0;
  // Order of entry into the consumer's input queues (used to merge fan-in edges).
  std::uint64_t arrival = 0;
  bool control = false;
};

enum class PushOutcome : std::uint8_t {
  Queued = 0,
  Spilled = 1,
  // Held on the producer side by Block backpressure.
  Staged = 2,
  // The arriving packet was discarded by the policy.
  Dropped = 3,
};

struct SpillEnvironment {
  // Path prefix of this edge's spill files.
  std::string file_prefix;
  BufferPool restore_pool;
  // Receives DiskPressure events for spill write / restore failures (may be null), and
  // the graph they name.
  std::shared_ptr<EventBus> events;
  std::string graph;
};

// Sum of the payload view lengths of `packet`.
std::size_t payload_bytes(const Packet& packet) noexcept;

class EdgeQueue {
 public:
  // `arrival_counter` is the consumer node's counter; it must outlive the queue.
  EdgeQueue(std::string id, EdgeOptions options, SpillEnvironment spill,
            std::uint64_t& arrival_counter);

  const std::string& id() const noexcept { return id_; }
  const EdgeOptions& options() const noexcept { return options_; }

  // Producer side. An error (Fail policy, staged overflow, spill I/O, coalesce failure)
  // must fail the run.
  Result<PushOutcome> push(PacketRef packet, std::int64_t now_ns);
  // False while the producer must be held back (Block / full spill store, or packets are
  // staged). Admission control calls this before creating a producer activation.
  bool accepts_activation() const noexcept;
  // Records that a producer was held back by this edge (starts a backpressure period).
  void note_blocked(std::int64_t now_ns) noexcept;

  // Consumer side. An empty queue may still have packets spilled behind it while their
  // restore waits for the pool (restore_waiting()); End-of-Stream stays behind them.
  bool empty() const noexcept { return queue_.empty(); }
  // Data packets in the queue (control packets excluded).
  std::size_t data_size() const noexcept { return data_count_; }
  // Payload bytes of the queued data packets.
  std::size_t bytes() const noexcept { return bytes_; }
  std::size_t size() const noexcept { return queue_.size(); }
  const QueuedPacket& at(std::size_t position) const noexcept { return queue_[position]; }
  // Removes the packet at `position`, then refills the queue from the spill store and the
  // staged packets. An error (spill restore) must fail the run.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): position then time, as everywhere.
  Result<PacketRef> take(std::size_t position, std::int64_t now_ns);
  // SpillToDisk: a spilled packet waits for a free buffer of the restore pool (restored
  // payloads stay alive while consumers hold them), so the queue may be empty while packets
  // remain spilled. retry_restore() refills the queue once a buffer of the pool was
  // released: true when the queue changed or the restore no longer waits. An error (spill
  // restore) must fail the run.
  bool restore_waiting() const noexcept;
  Result<bool> retry_restore(std::int64_t now_ns);
  // The restore pool's name (for errors).
  const std::string& restore_pool_name() const noexcept { return spill_env_.restore_pool.name(); }

#ifdef FE_HAVE_DEBUG
  // Debug interventions (flowengine/debug.h DebugSession::inject, replace, drop, duplicate):
  // they bypass the queue-full policy and act on data packets only.
  // Queue position of `packet` (by identity), or size() when it is not queued.
  std::size_t debug_find(const Packet* packet) const noexcept;
  // Inserts `packet` at `position` (size() = the tail, ahead of a queued End-of-Stream;
  // inside the queue it takes the arrival of the packet before it). ResourceExhausted when
  // the queue has no room for it, or at the tail while older packets wait staged or spilled.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): position then time, as in take().
  Status debug_insert(std::size_t position, PacketRef packet, std::int64_t now_ns);
  // Replaces the packet at `position`; ResourceExhausted when it would exceed max_bytes.
  Status debug_replace(std::size_t position, PacketRef packet);
  // Drops the packet at `position` (counted as dropped), then refills the queue as take()
  // does. An error (spill restore) must fail the run.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): position then time, as in take().
  Status debug_remove(std::size_t position, std::int64_t now_ns);
#endif

  std::size_t staged() const noexcept { return staged_.size(); }
  // Discards everything (queue, staged, spilled); returns the number of data packets
  // dropped (control packets are not counted).
  std::size_t clear(std::int64_t now_ns) noexcept;

  EdgeMetrics metrics(std::int64_t now_ns) const;

 private:
  // Publishes a spill failure as DiskPressure and returns it.
  Status spill_failed(Status status) const;

  struct StagedPacket {
    PacketRef packet;
    std::size_t bytes = 0;
    bool control = false;
  };

  bool fits(std::size_t bytes) const noexcept;
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): packet, size, time, kind.
  void enqueue(PacketRef packet, std::size_t bytes, std::int64_t now_ns, bool control);
  // Drops the oldest data packets until `bytes` fits (or no data packet is left).
  void drop_until_fits(std::size_t bytes) noexcept;
  void drop_data_at(std::size_t position) noexcept;
  Result<PushOutcome> push_control(PacketRef packet, std::size_t bytes, std::int64_t now_ns);
  Result<PushOutcome> stage(std::int64_t now_ns, PacketRef packet, std::size_t bytes);
  Result<PushOutcome> spill_or_stage(std::int64_t now_ns, PacketRef packet, std::size_t bytes);
  Result<PushOutcome> coalesce(PacketRef packet, std::size_t bytes, std::int64_t now_ns);
  bool spill_full() const noexcept;
  Status refill(std::int64_t now_ns);
  // Moves staged packets into the queue/spill store while there is room.
  Status unstage(std::int64_t now_ns);
  void end_backpressure(std::int64_t now_ns) noexcept;

  std::string id_;
  EdgeOptions options_;
  SpillEnvironment spill_env_;
  std::uint64_t* arrival_counter_;

  std::deque<QueuedPacket> queue_;
  std::size_t bytes_ = 0;
  std::size_t data_count_ = 0;
  std::deque<StagedPacket> staged_;
  std::unique_ptr<SpillStore> spill_;
  std::uint64_t sample_counter_ = 0;

  bool backpressure_active_ = false;
  std::int64_t backpressure_since_ns_ = 0;

  // Metrics.
  std::size_t peak_depth_ = 0;
  std::size_t peak_bytes_ = 0;
  std::size_t peak_staged_ = 0;
  std::uint64_t pushed_ = 0;
  std::uint64_t popped_ = 0;
  std::uint64_t overflows_ = 0;
  std::uint64_t dropped_ = 0;
  std::uint64_t coalesced_ = 0;
  std::uint64_t spilled_ = 0;
  std::uint64_t restored_ = 0;
  std::uint64_t total_wait_ns_ = 0;
  std::uint64_t max_wait_ns_ = 0;
  std::uint64_t backpressure_ns_ = 0;
  std::uint64_t backpressure_events_ = 0;
};

}  // namespace fe::detail
