// Event stream (flowengine/event.h): bus, subscriptions and the reporting helpers.
#include "internal/event_bus.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/log.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/log_context.h"

namespace fe {
namespace detail {
namespace {

std::int64_t wall_ns() noexcept {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

Event gap_event(std::uint64_t count) {
  Event event;
  event.kind = EventKind::Gap;
  event.severity = LogLevel::Warn;
  event.time_ns = monotonic_ns();
  event.wall_time_ns = wall_ns();
  event.dropped = count;
  event.message = std::to_string(count) + " event(s) lost";
  return event;
}

Status check_options(const SubscribeOptions& options) {
  if (options.capacity == 0) {
    return invalid_argument_error("subscribe: capacity must be >= 1");
  }
  if (options.sample_every == 0) {
    return invalid_argument_error("subscribe: sample_every must be >= 1");
  }
  if (options.burst == 0) {
    return invalid_argument_error("subscribe: burst must be >= 1");
  }
  if (!std::isfinite(options.max_rate) || options.max_rate < 0.0) {
    return invalid_argument_error("subscribe: max_rate must be a finite value >= 0");
  }
  if ((options.kinds & ~kAllEventKinds) != 0 || (options.sampled_kinds & ~kAllEventKinds) != 0) {
    return invalid_argument_error("subscribe: unknown event kinds in the mask");
  }
  return {};
}

// Publishes DiskPressure for failed writes and removes of the wrapped store.
class ReportingStateStore final : public StateStore {
 public:
  ReportingStateStore(std::shared_ptr<StateStore> store, std::shared_ptr<EventBus> bus,
                      std::string graph)
      : store_(std::move(store)), bus_(std::move(bus)), graph_(std::move(graph)) {}

  Status write(std::string_view key, const StateBlob& data) override {
    return checked(store_->write(key, data), "write", key);
  }
  Result<StateBlob> read(std::string_view key) const override { return store_->read(key); }
  Status remove(std::string_view key) override {
    return checked(store_->remove(key), "remove", key);
  }
  Result<std::vector<std::string>> list(std::string_view prefix) const override {
    return store_->list(prefix);
  }

 private:
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): status, operation, then key.
  Status checked(Status status, std::string_view what, std::string_view key) {
    if (!status.ok() && bus_->wants(EventKind::DiskPressure)) {
      Event event;
      event.kind = EventKind::DiskPressure;
      event.severity = LogLevel::Error;
      event.graph = graph_;
      event.component = "state_store";
      event.message = "state store " + std::string(what) + " of '" + std::string(key) +
                      "' failed: " + status.message();
      event.error = status;
      bus_->publish(std::move(event));
    }
    return status;
  }

  std::shared_ptr<StateStore> store_;
  std::shared_ptr<EventBus> bus_;
  std::string graph_;
};

}  // namespace

// ---- EventSubscriber ----

EventSubscriber::EventSubscriber(SubscribeOptions options, std::weak_ptr<EventBus> bus)
    : options_(std::move(options)),
      bus_(std::move(bus)),
      tokens_(static_cast<double>(options_.burst)),
      refilled_ns_(monotonic_ns()) {}

bool EventSubscriber::matches(const Event& event) const noexcept {
  if ((options_.kinds & event_kind_bit(event.kind)) == 0 ||
      event.severity < options_.min_severity) {
    return false;
  }
  if (options_.run_id != 0 && event.run_id != options_.run_id &&
      event.plan_run_id != options_.run_id) {
    return false;
  }
  return (options_.graph.empty() || event.graph == options_.graph) &&
         (options_.node.empty() || event.node == options_.node);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): event, then time.
bool EventSubscriber::admit_locked(const Event& event, std::int64_t now_ns) {
  if ((options_.sampled_kinds & event_kind_bit(event.kind)) == 0) {
    return true;
  }
  if (sampled_seen_++ % options_.sample_every != 0) {
    ++stats_.sampled_out;
    return false;
  }
  if (options_.max_rate <= 0.0) {
    return true;
  }
  const double elapsed_s =
      static_cast<double>(std::max<std::int64_t>(0, now_ns - refilled_ns_)) / 1e9;
  refilled_ns_ = now_ns;
  tokens_ =
      std::min(static_cast<double>(options_.burst), tokens_ + (elapsed_s * options_.max_rate));
  if (tokens_ < 1.0) {
    ++stats_.rate_limited;
    return false;
  }
  tokens_ -= 1.0;
  return true;
}

void EventSubscriber::push_locked(const std::shared_ptr<const Event>& event) {
  std::uint64_t carried = 0;
  if (queue_.size() >= options_.capacity) {
    ++stats_.dropped;
    if (options_.overflow == EventOverflow::DropNewest) {
      ++tail_gap_;
      return;
    }
    // DropOldest: the loss is reported before the next event, so the marker survives.
    carried = queue_.front().gap_before + 1;
    queue_.pop_front();
    if (!queue_.empty()) {
      queue_.front().gap_before += carried;
      carried = 0;
    }
  }
  queue_.push_back(Slot{event, tail_gap_ + carried});
  tail_gap_ = 0;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): event, then time.
void EventSubscriber::offer(const std::shared_ptr<const Event>& event, std::int64_t now_ns) {
  if (!matches(*event)) {
    return;
  }
  {
    const std::scoped_lock lock(mutex_);
    if (closed_ || !admit_locked(*event, now_ns)) {
      return;
    }
    push_locked(event);
  }
  ready_.notify_all();
}

void EventSubscriber::add_gap(std::uint64_t count) {
  const std::scoped_lock lock(mutex_);
  tail_gap_ += count;
}

void EventSubscriber::end() noexcept {
  {
    const std::scoped_lock lock(mutex_);
    closed_ = true;
    engine_gone_ = true;
  }
  ready_.notify_all();
}

Result<Event> EventSubscriber::poll(std::int64_t timeout_ns) {
  std::shared_ptr<const Event> taken;
  {
    std::unique_lock lock(mutex_);
    FE_RETURN_IF_ERROR(take_locked(lock, timeout_ns, taken));
  }
  // Copied without the lock, so publishers are not held up by the copy.
  return Event(*taken);
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): lock, timeout, then output.
Status EventSubscriber::take_locked(std::unique_lock<std::mutex>& lock, std::int64_t timeout_ns,
                                    std::shared_ptr<const Event>& taken) {
  const auto ready = [this] { return !queue_.empty() || tail_gap_ > 0 || closed_; };
  if (timeout_ns == kWaitForever) {
    ready_.wait(lock, ready);
  } else if (timeout_ns > 0) {
    ready_.wait_for(lock, std::chrono::nanoseconds(timeout_ns), ready);
  }
  if (!queue_.empty()) {
    Slot& front = queue_.front();
    ++stats_.delivered;
    if (front.gap_before > 0) {
      taken = std::make_shared<const Event>(gap_event(front.gap_before));
      front.gap_before = 0;
      return {};
    }
    taken = std::move(front.event);
    queue_.pop_front();
    return {};
  }
  if (tail_gap_ > 0) {
    taken = std::make_shared<const Event>(gap_event(tail_gap_));
    tail_gap_ = 0;
    ++stats_.delivered;
    return {};
  }
  if (closed_) {
    return {StatusCode::Cancelled, engine_gone_ ? "event subscription: the engine was destroyed"
                                                : "event subscription: closed"};
  }
  return {StatusCode::DeadlineExceeded, "event subscription: no event within the timeout"};
}

void EventSubscriber::close() noexcept {
  {
    const std::scoped_lock lock(mutex_);
    if (closed_) {
      return;
    }
    closed_ = true;
  }
  ready_.notify_all();
  if (const std::shared_ptr<EventBus> bus = bus_.lock()) {
    bus->unsubscribe(this);
  }
}

SubscriptionStats EventSubscriber::stats() const {
  const std::scoped_lock lock(mutex_);
  SubscriptionStats stats = stats_;
  stats.queued = queue_.size();
  return stats;
}

// ---- EventBus ----

EventBus::EventBus(std::size_t history) : history_limit_(history) {
  const std::scoped_lock lock(mutex_);
  update_interest_locked();
}

void EventBus::update_interest_locked() noexcept {
  EventKindMask interest = 0;
  if (!closed_) {
    if (history_limit_ > 0) {
      interest = kAllEventKinds & ~event_kind_bit(EventKind::Alert);
    }
    for (const auto& subscriber : subscribers_) {
      interest |= subscriber->kinds();
    }
  }
  interest_.store(interest, std::memory_order_release);
}

void EventBus::publish(Event event) {
  if (!wants(event.kind)) {
    return;
  }
  const std::int64_t now = monotonic_ns();
  if (event.time_ns == 0) {
    event.time_ns = now;
    event.wall_time_ns = wall_ns();
  }
  const bool retained = history_limit_ > 0 && event.kind != EventKind::Alert;
  auto shared = std::make_shared<Event>(std::move(event));
  const std::scoped_lock lock(mutex_);
  if (closed_) {
    return;
  }
  shared->sequence = next_sequence_++;
  std::shared_ptr<const Event> published = std::move(shared);
  if (retained) {
    if (history_.size() == history_limit_) {
      evicted_through_ = history_.front()->sequence;
      history_.pop_front();
    }
    history_.push_back(published);
  }
  for (const auto& subscriber : subscribers_) {
    subscriber->offer(published, now);
  }
}

std::uint64_t EventBus::last_sequence() const {
  const std::scoped_lock lock(mutex_);
  return next_sequence_ - 1;
}

Result<std::shared_ptr<EventSubscriber>> EventBus::subscribe(SubscribeOptions options) {
  FE_RETURN_IF_ERROR(check_options(options));
  const bool replay = options.replay;
  const std::uint64_t after = options.replay_after;
  auto subscriber = std::make_shared<EventSubscriber>(std::move(options), weak_from_this());
  const std::scoped_lock lock(mutex_);
  if (closed_) {
    return failed_precondition_error("subscribe: the engine is shutting down");
  }
  if (replay) {
    // Sequences after `after` that are not retained: evicted, Alerts (never retained), or
    // everything when there is no history.
    const std::uint64_t last = next_sequence_ - 1;
    const auto retained = static_cast<std::uint64_t>(
        std::count_if(history_.begin(), history_.end(),
                      [after](const auto& event) { return event->sequence > after; }));
    if (last > after && last - after > retained) {
      subscriber->add_gap(last - after - retained);
    }
    const std::int64_t now = monotonic_ns();
    for (const auto& event : history_) {
      if (event->sequence > after) {
        subscriber->offer(event, now);
      }
    }
  }
  subscribers_.push_back(subscriber);
  update_interest_locked();
  return subscriber;
}

void EventBus::unsubscribe(const EventSubscriber* subscriber) noexcept {
  const std::scoped_lock lock(mutex_);
  subscribers_.erase(std::remove_if(subscribers_.begin(), subscribers_.end(),
                                    [subscriber](const auto& s) { return s.get() == subscriber; }),
                     subscribers_.end());
  update_interest_locked();
}

void EventBus::close() noexcept {
  std::vector<std::shared_ptr<EventSubscriber>> subscribers;
  {
    const std::scoped_lock lock(mutex_);
    closed_ = true;
    subscribers.swap(subscribers_);
    history_.clear();
    update_interest_locked();
  }
  for (const auto& subscriber : subscribers) {
    subscriber->end();
  }
}

// ---- Reporting ----

void apply_context(const LogContext& context, Event& event) {
  event.run_id = context.run_id;
  event.plan_run_id = context.plan_run_id;
  event.phase = context.phase;
  event.graph = std::string(context.graph);
  event.node = std::string(context.node);
  event.config_epoch = context.config_epoch;
  if (context.packet != nullptr) {
    const PacketHeader& header = context.packet->header();
    event.has_packet = true;
    event.packet_id = header.packet_id;
    event.packet_sequence = header.sequence;
    event.trace_id_high = header.trace.trace_id_high;
    event.trace_id_low = header.trace.trace_id_low;
  }
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void report(LogSink& sink, EventBus* bus, LogRecord record, const LogContext& context,
            Event* typed) noexcept {
  context.apply(record);
  sink.write(record);
  if (bus == nullptr) {
    return;
  }
  Event alert;
  Event* event = typed;
  if (event == nullptr) {
    if (record.level < LogLevel::Warn || !bus->wants(EventKind::Alert)) {
      return;
    }
    alert.kind = EventKind::Alert;
    event = &alert;
  } else if (!bus->wants(event->kind)) {
    return;
  }
  apply_context(context, *event);
  event->severity = record.level;
  if (event->component.empty()) {
    event->component = std::string(record.component);
  }
  if (event->message.empty()) {
    event->message = std::string(record.message);
  }
  if (event->error.ok() && record.code != StatusCode::Ok) {
    event->error = Status(record.code, std::string(record.message));
  }
  bus->publish(std::move(*event));
}

std::shared_ptr<StateStore> report_store_errors(std::shared_ptr<StateStore> store,
                                                std::shared_ptr<EventBus> bus, std::string graph) {
  if (store == nullptr || bus == nullptr) {
    return store;
  }
  return std::make_shared<ReportingStateStore>(std::move(store), std::move(bus), std::move(graph));
}

}  // namespace detail

// ---- Public API ----

std::string_view event_kind_name(EventKind kind) noexcept {
  switch (kind) {
    case EventKind::Gap:
      return "Gap";
    case EventKind::RunStateChanged:
      return "RunStateChanged";
    case EventKind::RunPlan:
      return "RunPlan";
    case EventKind::Alert:
      return "Alert";
    case EventKind::ConfigCommitted:
      return "ConfigCommitted";
    case EventKind::ConfigRejected:
      return "ConfigRejected";
    case EventKind::Operation:
      return "Operation";
    case EventKind::CpuDegraded:
      return "CpuDegraded";
    case EventKind::Checkpoint:
      return "Checkpoint";
    case EventKind::DiskPressure:
      return "DiskPressure";
    case EventKind::Recording:
      return "Recording";
    case EventKind::PluginProcess:
      return "PluginProcess";
    case EventKind::Debug:
      return "Debug";
    case EventKind::Cutover:
      return "Cutover";
    case EventKind::DomainUpdated:
      return "DomainUpdated";
    case EventKind::WarmupProgress:
      return "WarmupProgress";
  }
  return "Unknown";
}

EventSubscription::EventSubscription(std::shared_ptr<detail::EventSubscriber> core) noexcept
    : core_(std::move(core)) {}

EventSubscription::~EventSubscription() {
  core_->close();
}

Result<Event> EventSubscription::poll(std::int64_t timeout_ns) {
  return core_->poll(timeout_ns);
}

void EventSubscription::close() noexcept {
  core_->close();
}

SubscriptionStats EventSubscription::stats() const {
  return core_->stats();
}

}  // namespace fe
