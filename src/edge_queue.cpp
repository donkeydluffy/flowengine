#include "internal/edge_queue.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "internal/event_bus.h"
#include "internal/spill_store.h"

namespace fe::detail {

std::size_t payload_bytes(const Packet& packet) noexcept {
  std::size_t total = 0;
  for (std::size_t i = 0; i < packet.payload_count(); ++i) {
    total += packet.payload(i).length();
  }
  return total;
}

EdgeQueue::EdgeQueue(std::string id, EdgeOptions options, SpillEnvironment spill,
                     std::uint64_t& arrival_counter)
    : id_(std::move(id)),
      options_(std::move(options)),
      spill_env_(std::move(spill)),
      arrival_counter_(&arrival_counter) {}

Status EdgeQueue::spill_failed(Status status) const {
  if (!status.ok() && spill_env_.events != nullptr &&
      spill_env_.events->wants(EventKind::DiskPressure)) {
    Event event;
    event.kind = EventKind::DiskPressure;
    event.severity = LogLevel::Error;
    event.graph = spill_env_.graph;
    event.component = "spill";
    event.message =
        "edge '" + id_ + "': spill to '" + spill_env_.file_prefix + "' failed: " + status.message();
    event.error = status;
    spill_env_.events->publish(std::move(event));
  }
  return status;
}

namespace {

bool is_watermark(const PacketRef& packet) noexcept {
  return control_kind(*packet) == ControlKind::Watermark;
}

// Replaces watermark `held` with `incoming` when it is later.
void merge_watermark(PacketRef& held, PacketRef incoming) noexcept {
  if (incoming->header().event_time_ns > held->header().event_time_ns) {
    held = std::move(incoming);
  }
}

}  // namespace

bool EdgeQueue::fits(std::size_t bytes) const noexcept {
  return data_count_ < options_.max_packets &&
         (data_count_ == 0 || bytes_ + bytes <= options_.max_bytes);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): see the declaration.
void EdgeQueue::enqueue(PacketRef packet, std::size_t bytes, std::int64_t now_ns, bool control) {
  queue_.push_back(QueuedPacket{std::move(packet), bytes, now_ns, (*arrival_counter_)++, control});
  bytes_ += bytes;
  data_count_ += control ? 0 : 1;
  peak_depth_ = std::max(peak_depth_, data_count_);
  peak_bytes_ = std::max(peak_bytes_, bytes_);
}

void EdgeQueue::drop_data_at(std::size_t position) noexcept {
  const auto it = queue_.begin() + static_cast<std::ptrdiff_t>(position);
  bytes_ -= it->bytes;
  --data_count_;
  queue_.erase(it);
  ++dropped_;
  // Watermarks that become adjacent merge into the later one, so dropping data never lets
  // watermarks pile up (their number stays bounded by the data packets between them).
  if (position > 0 && position < queue_.size() && queue_[position - 1].control &&
      queue_[position].control && is_watermark(queue_[position - 1].packet) &&
      is_watermark(queue_[position].packet)) {
    merge_watermark(queue_[position - 1].packet, std::move(queue_[position].packet));
    queue_.erase(queue_.begin() + static_cast<std::ptrdiff_t>(position));
  }
}

void EdgeQueue::drop_until_fits(std::size_t bytes) noexcept {
  // Control packets are never evicted; the oldest data packet goes first.
  for (std::size_t position = 0; position < queue_.size() && !fits(bytes);) {
    if (queue_[position].control) {
      ++position;
    } else {
      drop_data_at(position);
    }
  }
}

Result<PushOutcome> EdgeQueue::push_control(PacketRef packet, std::size_t bytes,
                                            std::int64_t now_ns) {
  const bool watermark = is_watermark(packet);
  if (!staged_.empty()) {
    // Behind staged packets, keeping FIFO order; not bounded by max_staged_packets.
    if (watermark && staged_.back().control && is_watermark(staged_.back().packet)) {
      merge_watermark(staged_.back().packet, std::move(packet));
    } else {
      staged_.push_back(StagedPacket{std::move(packet), bytes, true});
      peak_staged_ = std::max(peak_staged_, staged_.size());
    }
    return PushOutcome::Staged;
  }
  if (spill_ != nullptr && !spill_->empty()) {
    if (spill_->has_room(bytes)) {
      // Spilled/restored count data only.
      FE_RETURN_IF_ERROR(spill_failed(spill_->push(*packet, bytes)));
      return PushOutcome::Spilled;
    }
    staged_.push_back(StagedPacket{std::move(packet), bytes, true});
    peak_staged_ = std::max(peak_staged_, staged_.size());
    return PushOutcome::Staged;
  }
  if (watermark && !queue_.empty() && queue_.back().control && is_watermark(queue_.back().packet)) {
    merge_watermark(queue_.back().packet, std::move(packet));
    return PushOutcome::Queued;
  }
  enqueue(std::move(packet), bytes, now_ns, true);
  return PushOutcome::Queued;
}

Result<PushOutcome> EdgeQueue::push(PacketRef packet, std::int64_t now_ns) {
  ++pushed_;
  const std::size_t bytes = payload_bytes(*packet);
  if (is_control(*packet)) {
    return push_control(std::move(packet), bytes, now_ns);
  }
  if (!staged_.empty()) {
    ++overflows_;
    return stage(now_ns, std::move(packet), bytes);  // keep FIFO behind staged packets
  }
  if (options_.policy == QueueFullPolicy::SpillToDisk && spill_ != nullptr && !spill_->empty()) {
    ++overflows_;
    return spill_or_stage(now_ns, std::move(packet), bytes);  // keep FIFO behind spilled ones
  }
  if (fits(bytes)) {
    enqueue(std::move(packet), bytes, now_ns, false);
    return PushOutcome::Queued;
  }
  ++overflows_;
  switch (options_.policy) {
    case QueueFullPolicy::Block:
      return stage(now_ns, std::move(packet), bytes);
    case QueueFullPolicy::DropOldest:
      drop_until_fits(bytes);
      enqueue(std::move(packet), bytes, now_ns, false);
      return PushOutcome::Queued;
    case QueueFullPolicy::DropNewest:
      ++dropped_;
      return PushOutcome::Dropped;
    case QueueFullPolicy::LatestOnly:
      for (std::size_t position = queue_.size(); position-- > 0;) {
        if (!queue_[position].control) {
          drop_data_at(position);
        }
      }
      enqueue(std::move(packet), bytes, now_ns, false);
      return PushOutcome::Queued;
    case QueueFullPolicy::Sample:
      if (++sample_counter_ % options_.sample_every == 0) {
        drop_until_fits(bytes);
        enqueue(std::move(packet), bytes, now_ns, false);
        return PushOutcome::Queued;
      }
      ++dropped_;
      return PushOutcome::Dropped;
    case QueueFullPolicy::Coalesce:
      return coalesce(std::move(packet), bytes, now_ns);
    case QueueFullPolicy::SpillToDisk:
      return spill_or_stage(now_ns, std::move(packet), bytes);
    case QueueFullPolicy::Fail:
      break;
  }
  return resource_exhausted_error("edge '" + id_ + "' is full (policy Fail, max_packets " +
                                  std::to_string(options_.max_packets) + ", max_bytes " +
                                  std::to_string(options_.max_bytes) + ")");
}

Result<PushOutcome> EdgeQueue::stage(std::int64_t now_ns, PacketRef packet, std::size_t bytes) {
  std::size_t staged_data = 0;
  for (const StagedPacket& staged : staged_) {
    staged_data += staged.control ? 0 : 1;
  }
  if (staged_data >= options_.max_staged_packets) {
    return resource_exhausted_error(
        "edge '" + id_ + "': producer emitted more than max_staged_packets (" +
        std::to_string(options_.max_staged_packets) + ") packets while the queue was full");
  }
  staged_.push_back(StagedPacket{std::move(packet), bytes, false});
  peak_staged_ = std::max(peak_staged_, staged_.size());
  note_blocked(now_ns);
  return PushOutcome::Staged;
}

Result<PushOutcome> EdgeQueue::spill_or_stage(std::int64_t now_ns, PacketRef packet,
                                              std::size_t bytes) {
  if (spill_ == nullptr) {
    spill_ = std::make_unique<SpillStore>(spill_env_.file_prefix, options_.spill,
                                          spill_env_.restore_pool);
  }
  if (!spill_->has_room(bytes)) {
    return stage(now_ns, std::move(packet), bytes);
  }
  FE_RETURN_IF_ERROR(spill_failed(spill_->push(*packet, bytes)));
  ++spilled_;
  return PushOutcome::Spilled;
}

Result<PushOutcome> EdgeQueue::coalesce(PacketRef packet, std::size_t bytes, std::int64_t now_ns) {
  if (queue_.back().control) {
    // Merging into an older data packet would move data ahead of the control packet.
    drop_until_fits(bytes);
    enqueue(std::move(packet), bytes, now_ns, false);
    return PushOutcome::Queued;
  }
  QueuedPacket& newest = queue_.back();
  if (options_.coalesce) {
    Result<Packet> merged = options_.coalesce(*newest.packet, *packet);
    if (!merged.ok()) {
      return Status(merged.status().code(),
                    "edge '" + id_ + "': coalesce failed: " + merged.status().message());
    }
    packet = std::make_shared<const Packet>(std::move(merged).value());
    bytes = payload_bytes(*packet);
  }
  bytes_ = bytes_ - newest.bytes + bytes;
  newest.packet = std::move(packet);
  newest.bytes = bytes;
  ++coalesced_;
  // Trim the oldest data packets (never the merged one, never control packets).
  for (std::size_t position = 0;
       bytes_ > options_.max_bytes && data_count_ > 1 && position + 1 < queue_.size();) {
    if (queue_[position].control) {
      ++position;
    } else {
      drop_data_at(position);
    }
  }
  peak_bytes_ = std::max(peak_bytes_, bytes_);
  return PushOutcome::Queued;
}

bool EdgeQueue::spill_full() const noexcept {
  return spill_ != nullptr && (spill_->size() >= options_.spill.max_packets ||
                               spill_->bytes() >= options_.spill.max_bytes);
}

bool EdgeQueue::accepts_activation() const noexcept {
  if (!staged_.empty()) {
    return false;
  }
  switch (options_.policy) {
    case QueueFullPolicy::Block:
      return data_count_ < options_.max_packets && bytes_ < options_.max_bytes;
    case QueueFullPolicy::SpillToDisk:
      return !spill_full();
    case QueueFullPolicy::DropOldest:
    case QueueFullPolicy::DropNewest:
    case QueueFullPolicy::LatestOnly:
    case QueueFullPolicy::Sample:
    case QueueFullPolicy::Coalesce:
    case QueueFullPolicy::Fail:
      break;
  }
  return true;
}

void EdgeQueue::note_blocked(std::int64_t now_ns) noexcept {
  if (!backpressure_active_) {
    backpressure_active_ = true;
    backpressure_since_ns_ = now_ns;
    ++backpressure_events_;
  }
}

void EdgeQueue::end_backpressure(std::int64_t now_ns) noexcept {
  if (backpressure_active_) {
    backpressure_active_ = false;
    backpressure_ns_ +=
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, now_ns - backpressure_since_ns_));
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): see the declaration.
Result<PacketRef> EdgeQueue::take(std::size_t position, std::int64_t now_ns) {
  const auto it = queue_.begin() + static_cast<std::ptrdiff_t>(position);
  QueuedPacket entry = std::move(*it);
  queue_.erase(it);
  bytes_ -= entry.bytes;
  data_count_ -= entry.control ? 0 : 1;
  ++popped_;
  const auto waited =
      static_cast<std::uint64_t>(std::max<std::int64_t>(0, now_ns - entry.enqueued_ns));
  total_wait_ns_ += waited;
  max_wait_ns_ = std::max(max_wait_ns_, waited);
  FE_RETURN_IF_ERROR(refill(now_ns));
  return std::move(entry.packet);
}

bool EdgeQueue::restore_waiting() const noexcept {
  return spill_ != nullptr && !spill_->empty() && spill_->restore_waiting();
}

Result<bool> EdgeQueue::retry_restore(std::int64_t now_ns) {
  if (!restore_waiting()) {
    return false;
  }
  const std::size_t before = queue_.size();
  FE_RETURN_IF_ERROR(refill(now_ns));
  return queue_.size() != before || !restore_waiting();
}

Status EdgeQueue::refill(std::int64_t now_ns) {
  // Spilled packets are older than staged ones, so they enter the queue first.
  while (spill_ != nullptr && !spill_->empty() &&
         (spill_->front_control() || fits(spill_->front_bytes()))) {
    const std::size_t bytes = spill_->front_bytes();
    const bool control = spill_->front_control();
    if (!control && !spill_->may_restore()) {
      break;  // the restore pool is still full: no failed acquire per take
    }
    Result<PacketRef> restored = spill_->pop();
    if (!restored.ok()) {
      return spill_failed({restored.status().code(), "edge '" + id_ + "': spill restore failed: " +
                                                         restored.status().message()});
    }
    if (*restored == nullptr) {
      break;  // the restore pool is full; the instance retries when a buffer returns
    }
    PacketRef packet = std::move(restored).value();
    restored_ += control ? 0 : 1;
    enqueue(std::move(packet), bytes, now_ns, control);
  }
  FE_RETURN_IF_ERROR(unstage(now_ns));
  if (accepts_activation()) {
    end_backpressure(now_ns);
  }
  return {};
}

Status EdgeQueue::unstage(std::int64_t now_ns) {
  const bool spill_policy = options_.policy == QueueFullPolicy::SpillToDisk;
  while (!staged_.empty()) {
    StagedPacket& front = staged_.front();
    const bool behind_spill = spill_ != nullptr && !spill_->empty();
    if (!behind_spill && (front.control || fits(front.bytes))) {
      enqueue(std::move(front.packet), front.bytes, now_ns, front.control);
    } else if (behind_spill && front.control && spill_->has_room(front.bytes)) {
      FE_RETURN_IF_ERROR(spill_->push(*front.packet, front.bytes));
    } else if (spill_policy && !front.control &&
               (spill_ == nullptr || spill_->has_room(front.bytes))) {
      FE_ASSIGN_OR_RETURN(const PushOutcome outcome,
                          spill_or_stage(now_ns, std::move(front.packet), front.bytes));
      (void)outcome;  // has_room() was checked, so the packet was spilled
    } else {
      break;
    }
    staged_.pop_front();
  }
  return {};
}

#ifdef FE_HAVE_DEBUG
std::size_t EdgeQueue::debug_find(const Packet* packet) const noexcept {
  for (std::size_t position = 0; position < queue_.size(); ++position) {
    if (queue_[position].packet.get() == packet) {
      return position;
    }
  }
  return queue_.size();
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): see the declaration.
Status EdgeQueue::debug_insert(std::size_t position, PacketRef packet, std::int64_t now_ns) {
  const std::size_t bytes = payload_bytes(*packet);
  if (position >= queue_.size()) {
    if (!staged_.empty() || (spill_ != nullptr && !spill_->empty())) {
      return resource_exhausted_error("edge '" + id_ +
                                      "': older packets wait staged or spilled behind its queue");
    }
    // The tail of the stream: before a queued End-of-Stream, which stays last.
    position = queue_.size();
    while (position > 0 && queue_[position - 1].control &&
           control_kind(*queue_[position - 1].packet) == ControlKind::EndOfStream) {
      --position;
    }
  }
  if (!fits(bytes)) {
    return resource_exhausted_error("edge '" + id_ + "' has no room (" +
                                    std::to_string(data_count_) + " packets, " +
                                    std::to_string(bytes_) + " bytes queued; max_packets " +
                                    std::to_string(options_.max_packets) + ", max_bytes " +
                                    std::to_string(options_.max_bytes) + ")");
  }
  ++pushed_;
  if (position == queue_.size()) {
    enqueue(std::move(packet), bytes, now_ns, false);
    return {};
  }
  const QueuedPacket& before = queue_[position == 0 ? 0 : position - 1];
  QueuedPacket entry{std::move(packet), bytes, before.enqueued_ns, before.arrival, false};
  queue_.insert(queue_.begin() + static_cast<std::ptrdiff_t>(position), std::move(entry));
  bytes_ += bytes;
  ++data_count_;
  peak_depth_ = std::max(peak_depth_, data_count_);
  peak_bytes_ = std::max(peak_bytes_, bytes_);
  return {};
}

Status EdgeQueue::debug_replace(std::size_t position, PacketRef packet) {
  QueuedPacket& entry = queue_[position];
  const std::size_t bytes = payload_bytes(*packet);
  const std::size_t total = bytes_ - entry.bytes + bytes;
  if (data_count_ > 1 && total > options_.max_bytes) {
    return resource_exhausted_error("edge '" + id_ + "': the replacement (" +
                                    std::to_string(bytes) + " bytes) exceeds max_bytes " +
                                    std::to_string(options_.max_bytes));
  }
  entry.packet = std::move(packet);
  entry.bytes = bytes;
  bytes_ = total;
  peak_bytes_ = std::max(peak_bytes_, bytes_);
  return {};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): see the declaration.
Status EdgeQueue::debug_remove(std::size_t position, std::int64_t now_ns) {
  drop_data_at(position);
  return refill(now_ns);
}
#endif

std::size_t EdgeQueue::clear(std::int64_t now_ns) noexcept {
  sample_counter_ = 0;  // Sample counts overflows per run
  std::size_t discarded = data_count_;
  for (const StagedPacket& staged : staged_) {
    discarded += staged.control ? 0 : 1;
  }
  queue_.clear();
  staged_.clear();
  bytes_ = 0;
  data_count_ = 0;
  if (spill_ != nullptr) {
    discarded += spill_->size() - spill_->control_count();
    spill_->clear();
  }
  end_backpressure(now_ns);
  return discarded;
}

EdgeMetrics EdgeQueue::metrics(std::int64_t now_ns) const {
  EdgeMetrics m;
  m.id = id_;
  m.policy = options_.policy;
  m.max_packets = options_.max_packets;
  m.max_bytes = options_.max_bytes;
  m.depth = data_count_;
  m.bytes = bytes_;
  m.peak_depth = peak_depth_;
  m.peak_bytes = peak_bytes_;
  m.staged = staged_.size();
  m.peak_staged = peak_staged_;
  m.pushed = pushed_;
  m.popped = popped_;
  m.overflows = overflows_;
  m.dropped = dropped_;
  m.coalesced = coalesced_;
  m.spilled = spilled_;
  m.restored = restored_;
  m.spill_depth = spill_ != nullptr ? spill_->size() : 0;
  m.spill_bytes = spill_ != nullptr ? spill_->bytes() : 0;
  m.total_wait_ns = total_wait_ns_;
  m.max_wait_ns = max_wait_ns_;
  m.backpressure_ns = backpressure_ns_;
  if (backpressure_active_) {
    m.backpressure_ns +=
        static_cast<std::uint64_t>(std::max<std::int64_t>(0, now_ns - backpressure_since_ns_));
  }
  m.backpressure_events = backpressure_events_;
  return m;
}

}  // namespace fe::detail
