// Ready queue of an execution domain: the order in which its workers start dispatched
// activations (FR-SCHED-004, Deadline Hint FR-QOS-003). Not thread-safe: the domain serializes
// every call with its lock.
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <limits>
#include <list>
#include <memory>
#include <vector>

namespace fe::detail {

class ActivationState;

// ReadyItem::due_ns of an activation without a deadline.
inline constexpr std::int64_t kNoDue = std::numeric_limits<std::int64_t>::max();
// Consecutive activations served out of round-robin order for their deadlines before the
// round-robin turn is served again (the starvation bound documented in flowengine/node.h).
inline constexpr std::uint32_t kMaxDeadlineOvertakes = 8;

// One queued activation.
struct ReadyItem {
  std::shared_ptr<ActivationState> state;
  // Fairness key: (owner, node) identifies a node instance across graph instances.
  const void* owner = nullptr;
  std::size_t node = 0;
  std::int32_t priority = 0;
  std::int64_t enqueued_ns = 0;
  // Deadline on the monotonic clock (kNoDue = none).
  std::int64_t due_ns = kNoDue;
};

// Node instances form a rotating FIFO of per-node queues. pop() serves the highest pending
// priority; within it, the round-robin turn (the first node instance of that priority, which
// then moves behind all others, so every node instance gets a turn before any gets a second
// one), unless another node instance's next activation has an earlier deadline: that one is
// served instead, at most kMaxDeadlineOvertakes times in a row. Only the head of each node's
// queue is considered, so a node's activations keep their dispatch order. Without queued
// deadlines the order is the plain round-robin.
class ReadyQueue {
 public:
  void push(ReadyItem item);
  // False when empty.
  bool pop(ReadyItem& out);
  // Removes and returns the queued activations of `owner`.
  std::vector<ReadyItem> purge(const void* owner);

  std::size_t size() const noexcept { return size_; }
  bool empty() const noexcept { return size_ == 0; }

 private:
  struct NodeQueue {
    const void* owner = nullptr;
    std::size_t node = 0;
    std::int32_t priority = 0;
    std::deque<ReadyItem> items;
  };
  using Iterator = std::list<NodeQueue>::iterator;

  // The node queue of `priority` whose head has the earliest deadline (the first in rotation
  // order on a tie), or `turn` when none has an earlier one.
  Iterator earliest_due(Iterator turn, std::int32_t priority);

  std::list<NodeQueue> queues_;
  std::size_t size_ = 0;
  // Queued items with a deadline: while 0, pop() is the plain round-robin.
  std::size_t due_items_ = 0;
  // Consecutive pops served out of round-robin order.
  std::uint32_t overtakes_ = 0;
};

}  // namespace fe::detail
