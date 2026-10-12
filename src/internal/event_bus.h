// The engine's event stream (flowengine/event.h): publisher side and subscriber queues.
//
// Lock order: whatever lock a publisher holds (an instance's scheduling lock, a domain's
// lock is never held) -> bus lock -> subscriber lock. The bus and subscribers never call
// out while holding their locks, so publishing under an instance lock is safe; a consumer
// only takes its subscriber's lock, briefly, and never blocks a publisher for longer than
// a queue operation.
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <memory>
#include <mutex>
#include <vector>

#include "flowengine/event.h"
#include "flowengine/log.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "internal/log_context.h"

namespace fe::detail {

class EventBus;

// One subscription: filters, sampling, rate limit and the bounded queue.
class EventSubscriber {
 public:
  EventSubscriber(SubscribeOptions options, std::weak_ptr<EventBus> bus);

  // Publisher side (bus lock held): filters `event` and queues it.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): event, then time.
  void offer(const std::shared_ptr<const Event>& event, std::int64_t now_ns);
  // Publisher side (bus lock held): `count` events a replay can no longer deliver (a Gap
  // marker; not counted as overflow).
  void add_gap(std::uint64_t count);
  // The engine is gone: no more events.
  void end() noexcept;

  // Consumer side.
  Result<Event> poll(std::int64_t timeout_ns);
  void close() noexcept;
  SubscriptionStats stats() const;
  EventKindMask kinds() const noexcept { return options_.kinds; }

 private:
  struct Slot {
    std::shared_ptr<const Event> event;
    // Events lost right before this one.
    std::uint64_t gap_before = 0;
  };

  bool matches(const Event& event) const noexcept;
  // Waits per poll() and takes the next event or Gap marker into `taken`; the poll() status
  // otherwise.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): lock, timeout, then output.
  Status take_locked(std::unique_lock<std::mutex>& lock, std::int64_t timeout_ns,
                     std::shared_ptr<const Event>& taken);
  // Sampling and rate limit; false when the event is removed (counted).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): event, then time.
  bool admit_locked(const Event& event, std::int64_t now_ns);
  void push_locked(const std::shared_ptr<const Event>& event);

  const SubscribeOptions options_;
  const std::weak_ptr<EventBus> bus_;
  mutable std::mutex mutex_;
  std::condition_variable ready_;
  std::deque<Slot> queue_;
  // Events lost after the last queued one (DropNewest, or with an empty queue).
  std::uint64_t tail_gap_ = 0;
  // Sampling counter and token bucket.
  std::uint64_t sampled_seen_ = 0;
  double tokens_ = 0.0;
  std::int64_t refilled_ns_ = 0;
  bool closed_ = false;
  bool engine_gone_ = false;
  SubscriptionStats stats_;
};

class EventBus : public std::enable_shared_from_this<EventBus> {
 public:
  // Keeps the last `history` events other than Alerts for replay.
  explicit EventBus(std::size_t history);

  // Whether publishing `kind` reaches anyone (a subscriber or the history); one atomic
  // load, so callers can skip building events nobody wants.
  bool wants(EventKind kind) const noexcept {
    return (interest_.load(std::memory_order_acquire) & event_kind_bit(kind)) != 0;
  }
  // Assigns the sequence (and the times, when unset) and delivers the event. Never waits
  // for a consumer.
  void publish(Event event);

  Result<std::shared_ptr<EventSubscriber>> subscribe(SubscribeOptions options);
  void unsubscribe(const EventSubscriber* subscriber) noexcept;
  // The engine is being destroyed: ends every subscription; later events are discarded.
  void close() noexcept;
  // Sequence of the last published event (0 = none yet).
  std::uint64_t last_sequence() const;

 private:
  void update_interest_locked() noexcept;

  const std::size_t history_limit_;
  mutable std::mutex mutex_;
  std::vector<std::shared_ptr<EventSubscriber>> subscribers_;
  std::deque<std::shared_ptr<const Event>> history_;
  // Highest sequence evicted from the history (0 = none).
  std::uint64_t evicted_through_ = 0;
  std::uint64_t next_sequence_ = 1;
  bool closed_ = false;
  std::atomic<EventKindMask> interest_{0};
};

// Copies `context` into the context fields of `event`.
void apply_context(const LogContext& context, Event& event);

// Writes `record` with `context` to `sink` and publishes it: as `typed` when given (its
// severity, component, message, error and context taken from the record where unset),
// otherwise as an Alert when it is Warn or above. `bus` may be null (log only).
void report(LogSink& sink, EventBus* bus, LogRecord record, const LogContext& context,
            Event* typed = nullptr) noexcept;

// A state store that publishes DiskPressure events when a write or remove fails.
std::shared_ptr<StateStore> report_store_errors(std::shared_ptr<StateStore> store,
                                                std::shared_ptr<EventBus> bus, std::string graph);

}  // namespace fe::detail
