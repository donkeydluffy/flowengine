#include "internal/edge_queue.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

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

bool EdgeQueue::fits(std::size_t bytes) const noexcept {
  return queue_.size() < options_.max_packets &&
         (queue_.empty() || bytes_ + bytes <= options_.max_bytes);
}

void EdgeQueue::enqueue(PacketRef packet, std::size_t bytes, std::int64_t now_ns) {
  queue_.push_back(QueuedPacket{std::move(packet), bytes, now_ns, (*arrival_counter_)++});
  bytes_ += bytes;
  peak_depth_ = std::max(peak_depth_, queue_.size());
  peak_bytes_ = std::max(peak_bytes_, bytes_);
}

void EdgeQueue::drop_until_fits(std::size_t bytes) noexcept {
  while (!queue_.empty() && !fits(bytes)) {
    bytes_ -= queue_.front().bytes;
    queue_.pop_front();
    ++dropped_;
  }
}

Result<PushOutcome> EdgeQueue::push(PacketRef packet, std::int64_t now_ns) {
  ++pushed_;
  const std::size_t bytes = payload_bytes(*packet);
  if (!staged_.empty()) {
    ++overflows_;
    return stage(now_ns, std::move(packet), bytes);  // keep FIFO behind staged packets
  }
  if (options_.policy == QueueFullPolicy::SpillToDisk && spill_ != nullptr && !spill_->empty()) {
    ++overflows_;
    return spill_or_stage(now_ns, std::move(packet), bytes);  // keep FIFO behind spilled ones
  }
  if (fits(bytes)) {
    enqueue(std::move(packet), bytes, now_ns);
    return PushOutcome::Queued;
  }
  ++overflows_;
  switch (options_.policy) {
    case QueueFullPolicy::Block:
      return stage(now_ns, std::move(packet), bytes);
    case QueueFullPolicy::DropOldest:
      drop_until_fits(bytes);
      enqueue(std::move(packet), bytes, now_ns);
      return PushOutcome::Queued;
    case QueueFullPolicy::DropNewest:
      ++dropped_;
      return PushOutcome::Dropped;
    case QueueFullPolicy::LatestOnly:
      dropped_ += queue_.size();
      queue_.clear();
      bytes_ = 0;
      enqueue(std::move(packet), bytes, now_ns);
      return PushOutcome::Queued;
    case QueueFullPolicy::Sample:
      if (++sample_counter_ % options_.sample_every == 0) {
        drop_until_fits(bytes);
        enqueue(std::move(packet), bytes, now_ns);
        return PushOutcome::Queued;
      }
      ++dropped_;
      return PushOutcome::Dropped;
    case QueueFullPolicy::Coalesce:
      return coalesce(std::move(packet), bytes);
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
  if (staged_.size() >= options_.max_staged_packets) {
    return resource_exhausted_error(
        "edge '" + id_ + "': producer emitted more than max_staged_packets (" +
        std::to_string(options_.max_staged_packets) + ") packets while the queue was full");
  }
  staged_.emplace_back(std::move(packet), bytes);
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
  FE_RETURN_IF_ERROR(spill_->push(*packet, bytes));
  ++spilled_;
  return PushOutcome::Spilled;
}

Result<PushOutcome> EdgeQueue::coalesce(PacketRef packet, std::size_t bytes) {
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
  while (queue_.size() > 1 && bytes_ > options_.max_bytes) {
    bytes_ -= queue_.front().bytes;
    queue_.pop_front();
    ++dropped_;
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
      return queue_.size() < options_.max_packets && bytes_ < options_.max_bytes;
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
  ++popped_;
  const auto waited =
      static_cast<std::uint64_t>(std::max<std::int64_t>(0, now_ns - entry.enqueued_ns));
  total_wait_ns_ += waited;
  max_wait_ns_ = std::max(max_wait_ns_, waited);
  FE_RETURN_IF_ERROR(refill(now_ns));
  return std::move(entry.packet);
}

Status EdgeQueue::refill(std::int64_t now_ns) {
  // Spilled packets are older than staged ones, so they enter the queue first.
  while (spill_ != nullptr && !spill_->empty() && fits(spill_->front_bytes())) {
    const std::size_t bytes = spill_->front_bytes();
    Result<PacketRef> restored = spill_->pop();
    if (!restored.ok()) {
      return {restored.status().code(),
              "edge '" + id_ + "': spill restore failed: " + restored.status().message()};
    }
    PacketRef packet = std::move(restored).value();
    ++restored_;
    enqueue(std::move(packet), bytes, now_ns);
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
    auto& [packet, bytes] = staged_.front();
    const bool behind_spill = spill_ != nullptr && !spill_->empty();
    if (!behind_spill && fits(bytes)) {
      enqueue(std::move(packet), bytes, now_ns);
    } else if (spill_policy && (spill_ == nullptr || spill_->has_room(bytes))) {
      FE_ASSIGN_OR_RETURN(const PushOutcome outcome,
                          spill_or_stage(now_ns, std::move(packet), bytes));
      (void)outcome;  // has_room() was checked, so the packet was spilled
    } else {
      break;
    }
    staged_.pop_front();
  }
  return {};
}

std::size_t EdgeQueue::clear(std::int64_t now_ns) noexcept {
  sample_counter_ = 0;  // Sample counts overflows per run
  std::size_t discarded = queue_.size() + staged_.size();
  queue_.clear();
  staged_.clear();
  bytes_ = 0;
  if (spill_ != nullptr) {
    discarded += spill_->size();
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
  m.depth = queue_.size();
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
