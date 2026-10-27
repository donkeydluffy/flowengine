// The ready queue of an execution domain (internal/ready_queue.h): round-robin over node
// instances within the highest priority (FR-SCHED-004), earliest deadline first with a bounded
// number of overtakes (Deadline Hint, FR-QOS-003).
#include "internal/ready_queue.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "doctest/doctest.h"

namespace {

using fe::detail::kMaxDeadlineOvertakes;
using fe::detail::kNoDue;
using fe::detail::ReadyItem;
using fe::detail::ReadyQueue;

// Graph instances only serve as fairness keys.
const int kOwnerA = 1;
const int kOwnerB = 2;

// An item of node `node` tagged by enqueued_ns (`tag`), with deadline `due`.
ReadyItem item(std::size_t node, std::int64_t tag, std::int64_t due = kNoDue,
               std::int32_t priority = 0, const void* owner = &kOwnerA) {
  ReadyItem out;
  out.owner = owner;
  out.node = node;
  out.priority = priority;
  out.enqueued_ns = tag;
  out.due_ns = due;
  return out;
}

std::vector<std::int64_t> drain(ReadyQueue& queue) {
  std::vector<std::int64_t> tags;
  ReadyItem out;
  while (queue.pop(out)) {
    tags.push_back(out.enqueued_ns);
  }
  return tags;
}

}  // namespace

TEST_CASE("without deadlines node instances are served round-robin, each in dispatch order") {
  ReadyQueue queue;
  // Node 0 queues three activations, nodes 1 and 2 one each, node 0 another one later.
  queue.push(item(0, 1));
  queue.push(item(0, 2));
  queue.push(item(1, 3));
  queue.push(item(0, 4));
  queue.push(item(2, 5));
  CHECK(queue.size() == 5);
  CHECK(drain(queue) == std::vector<std::int64_t>{1, 3, 5, 2, 4});
  CHECK(queue.empty());
}

TEST_CASE("the activation with the earliest deadline overtakes the round-robin turn") {
  ReadyQueue queue;
  queue.push(item(0, 1));       // no deadline: the round-robin turn
  queue.push(item(1, 2, 300));  // later deadline
  queue.push(item(2, 3, 100));  // earliest deadline
  queue.push(item(3, 4));       // no deadline
  // Deadlines first (earliest first), then the round-robin order of the others.
  CHECK(drain(queue) == std::vector<std::int64_t>{3, 2, 1, 4});
}

TEST_CASE("a node's own activations keep their dispatch order whatever their deadlines") {
  ReadyQueue queue;
  queue.push(item(0, 1, 500));
  queue.push(item(0, 2, 100));  // earlier, but behind its node's first activation
  queue.push(item(1, 3, 300));
  // Only queue heads compete: node 1's 300 beats node 0's head (500); node 0's second
  // activation still runs after its first.
  CHECK(drain(queue) == std::vector<std::int64_t>{3, 1, 2});
}

TEST_CASE("priority stays the first key; deadlines order within the highest priority") {
  ReadyQueue queue;
  queue.push(item(0, 1, 10, 0));  // urgent but low priority
  queue.push(item(1, 2, kNoDue, 5));
  queue.push(item(2, 3, 900, 5));
  CHECK(drain(queue) == std::vector<std::int64_t>{3, 2, 1});
}

TEST_CASE("equal deadlines keep the round-robin order") {
  ReadyQueue queue;
  queue.push(item(0, 1, 100));
  queue.push(item(1, 2, 100));
  queue.push(item(2, 3, 100));
  CHECK(drain(queue) == std::vector<std::int64_t>{1, 2, 3});
}

TEST_CASE("an activation without a deadline waits at most kMaxDeadlineOvertakes overtakes") {
  ReadyQueue queue;
  // Node 0 has no deadline; node 1 keeps a long queue of urgent activations.
  queue.push(item(0, 0));
  const std::int64_t urgent = 3 * kMaxDeadlineOvertakes;
  for (std::int64_t i = 1; i <= urgent; ++i) {
    queue.push(item(1, i, i));
  }
  const std::vector<std::int64_t> order = drain(queue);
  REQUIRE(order.size() == static_cast<std::size_t>(urgent + 1));
  // The overtakes run out after kMaxDeadlineOvertakes pops: node 0's turn comes next.
  CHECK(order[kMaxDeadlineOvertakes] == 0);
  for (std::size_t i = 0; i < kMaxDeadlineOvertakes; ++i) {
    CHECK(order[i] == static_cast<std::int64_t>(i + 1));
  }
}

TEST_CASE("the overtake bound holds while urgent activations keep arriving") {
  ReadyQueue queue;
  // Three nodes without deadlines in rotation, one node whose next activation is always the
  // most urgent: every non-deadline node is served within (position + 1) x (bound + 1) pops.
  for (std::size_t node = 0; node < 3; ++node) {
    queue.push(item(node, -static_cast<std::int64_t>(node) - 1));
  }
  std::int64_t next_due = 1;
  queue.push(item(9, next_due, next_due));
  std::vector<std::int64_t> served;
  ReadyItem out;
  for (int pops = 0; pops < 64 && served.size() < 3; ++pops) {
    REQUIRE(queue.pop(out));
    if (out.node == 9) {
      ++next_due;
      queue.push(item(9, next_due, next_due));  // a new urgent activation each time
    } else {
      served.push_back(out.enqueued_ns);
      CHECK(static_cast<std::uint32_t>(pops) < (served.size()) * (kMaxDeadlineOvertakes + 1));
    }
  }
  CHECK(served == std::vector<std::int64_t>{-1, -2, -3});
}

TEST_CASE("purge removes an owner's activations and their deadlines") {
  ReadyQueue queue;
  queue.push(item(0, 1, 100, 0, &kOwnerA));
  queue.push(item(0, 2, kNoDue, 0, &kOwnerB));
  queue.push(item(1, 3, 50, 0, &kOwnerA));
  const std::vector<ReadyItem> removed = queue.purge(&kOwnerA);
  CHECK(removed.size() == 2);
  CHECK(queue.size() == 1);
  // No deadline is left: the plain round-robin serves what remains.
  queue.push(item(2, 4));
  CHECK(drain(queue) == std::vector<std::int64_t>{2, 4});
}
