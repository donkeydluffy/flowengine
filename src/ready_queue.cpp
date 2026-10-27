#include "internal/ready_queue.h"

#include <algorithm>
#include <cstdint>
#include <utility>
#include <vector>

namespace fe::detail {

void ReadyQueue::push(ReadyItem item) {
  auto it = std::find_if(queues_.begin(), queues_.end(), [&](const NodeQueue& queue) {
    return queue.owner == item.owner && queue.node == item.node;
  });
  if (it == queues_.end()) {
    it = queues_.insert(queues_.end(), NodeQueue{item.owner, item.node, item.priority, {}});
  }
  due_items_ += item.due_ns != kNoDue ? 1 : 0;
  it->items.push_back(std::move(item));
  ++size_;
}

std::vector<ReadyItem> ReadyQueue::purge(const void* owner) {
  std::vector<ReadyItem> removed;
  for (auto it = queues_.begin(); it != queues_.end();) {
    if (it->owner != owner) {
      ++it;
      continue;
    }
    for (ReadyItem& item : it->items) {
      due_items_ -= item.due_ns != kNoDue ? 1 : 0;
      removed.push_back(std::move(item));
    }
    size_ -= it->items.size();
    it = queues_.erase(it);
  }
  return removed;
}

ReadyQueue::Iterator ReadyQueue::earliest_due(Iterator turn, std::int32_t priority) {
  Iterator best = turn;
  for (auto it = queues_.begin(); it != queues_.end(); ++it) {
    if (it->priority == priority && it->items.front().due_ns < best->items.front().due_ns) {
      best = it;
    }
  }
  return best;
}

bool ReadyQueue::pop(ReadyItem& out) {
  if (queues_.empty()) {
    return false;
  }
  std::int32_t best_priority = queues_.front().priority;
  for (const NodeQueue& queue : queues_) {
    best_priority = std::max(best_priority, queue.priority);
  }
  // Node queues form a rotating FIFO: serve the first one with the best priority, then
  // move it behind all others (or drop it once empty), so every node instance gets a turn
  // before any gets a second one, whatever the others enqueue meanwhile.
  const auto turn = std::find_if(
      queues_.begin(), queues_.end(),
      [best_priority](const NodeQueue& queue) { return queue.priority == best_priority; });
  auto it = turn;
  if (due_items_ > 0) {
    // Deadline Hint: an earlier deadline overtakes the turn, a bounded number of times in a
    // row. The overtaking queue moves behind all others too, so no queue's turn comes later.
    it = overtakes_ < kMaxDeadlineOvertakes ? earliest_due(turn, best_priority) : turn;
    overtakes_ = it == turn ? 0 : overtakes_ + 1;
  } else {
    overtakes_ = 0;
  }
  out = std::move(it->items.front());
  it->items.pop_front();
  --size_;
  due_items_ -= out.due_ns != kNoDue ? 1 : 0;
  if (it->items.empty()) {
    queues_.erase(it);
  } else {
    queues_.splice(queues_.end(), queues_, it);  // relinks, never allocates or throws
  }
  return true;
}

}  // namespace fe::detail
