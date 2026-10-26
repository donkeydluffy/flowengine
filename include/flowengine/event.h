// Unified event stream (PRD §17.2, FR-OBS-012/013, NFR-STAB-003).
//
// One channel per engine publishes what monitoring, recording and control front ends
// follow: graph run state changes, the Run Plan audit trail (phase states, retries,
// Prepare commit, rollback, Finalize freeze), alerts, config transaction commits and
// rejections (Epoch Conflict included), Operations, CPU placement degradations,
// checkpoints, disk pressure, recording state, plugin host processes, debug sessions,
// revision cutovers and execution domain updates. Each occurrence
// is published once, as its typed kind when it has one; Warn/Error log records without one
// are published as Alerts. Every event is still written to the log sink as before.
//
// Delivery is pull-based: Engine::subscribe() returns an EventSubscription with its own
// bounded queue, and the consumer takes events with poll() on its own thread. Publishing
// never waits for a consumer: it filters, samples and rate-limits per subscription, then
// appends to the queue; a full queue drops (oldest or newest, per subscription) and
// counts the loss, and the consumer receives a Gap event at the place events are missing,
// so it knows to resynchronize from snapshots (progress(), metrics, Run::events(),
// operation_audit()). With no subscriber interested in a kind, publishing it costs one
// atomic load.
//
// The engine also keeps the last EngineOptions::event_history events, so a subscriber can
// replay what happened before it subscribed (including degradations reported while the
// engine was created) or resume after a reconnect from the last sequence it saw.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <optional>
#include <string>
#include <string_view>

#include "flowengine/artifact.h"
#include "flowengine/config.h"
#include "flowengine/debug.h"
#include "flowengine/engine.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/operation.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"

namespace fe {

enum class EventKind : std::uint8_t {
  // Marker inserted by a subscription where it lost events (Event::dropped of them).
  Gap = 0,
  // A graph run changed state (Event::run_state, Event::run_mode; Event::error for Failed,
  // Cancelled and Aborted).
  RunStateChanged = 1,
  // A Run Plan audit record (Event::run_event; flowengine/run_plan.h RunEventKind),
  // including FreezePrepared / FreezeCommitted / FreezeAborted.
  RunPlan = 2,
  // A Warn or Error log record of the engine or a node that has no typed kind (activation
  // and lifecycle timeouts, node warnings, ...). Event::component and Event::message hold
  // the record.
  Alert = 3,
  // A config transaction committed (Event::config).
  ConfigCommitted = 4,
  // A config transaction failed (Event::error; EpochConflict for a stale expected epoch).
  ConfigRejected = 5,
  // An Operation was invoked (state Running) or ended (Event::operation).
  Operation = 6,
  // An execution domain's CPU placement or QoS could not be honoured, at engine creation or
  // when the OS revoked a binding (Event::domain; DomainMetrics::cpu has the details).
  CpuDegraded = 7,
  // A checkpoint whose barrier was injected committed (Event::checkpoint) or failed
  // (Event::error). A request refused before that (no run active, bad name) is only
  // returned to the caller.
  Checkpoint = 8,
  // A spill file or state store write failed (Event::error; Event::component is "spill"
  // or "state_store").
  DiskPressure = 9,
  // A recording (flowengine/recording/) changed state: started, triggered, degraded its
  // level or dropped records because its writer fell behind, stopped (Event::component is
  // "recording"; Event::error says why for a degradation or stop). Disk-full and write
  // failures of a recording are DiskPressure events with component "recording".
  Recording = 10,
  // A plugin host process (flowengine/process_plugin.h) started, exited, crashed, missed
  // its heartbeats, broke the protocol, was restarted or refused to start (Event::component
  // is "plugin-host:<plugin>"; Event::error says why it ended or failed).
  PluginProcess = 11,
  // A debug session acted (flowengine/debug.h; Event::debug): opened or closed, a breakpoint
  // added or removed, a stop opened (a breakpoint hit or a step completed) or resumed, or a
  // graph run / Run became debug-tainted (severity Warn).
  Debug = 12,
  // A revision cutover (Engine::cutover()) was downgraded to StopStart (severity Warn),
  // succeeded, or failed and left the old run going (severity Warn, Event::error). Event::graph
  // is the graph; Event::message names the revisions, the steps and the switch gap.
  Cutover = 13,
  // An execution domain's workers, CPU placement or QoS were updated (Engine::update_domain()),
  // or the update failed (severity Warn, Event::error). Event::domain names it; Event::message
  // has the Effective CPU Set.
  DomainUpdated = 14,
  // A node reported its warmup estimate or progress, or its warmup() ended after it reported
  // (Event::warmup; Event::node and Event::graph name it; Event::error is the failure when
  // the state is Failed). Published at most every 250 ms per node while warmup() runs, with
  // the last report always published when it ends; recordings do not store them.
  WarmupProgress = 15,
};

inline constexpr std::size_t kEventKindCount = 16;

std::string_view event_kind_name(EventKind kind) noexcept;

// Bit sets of kinds for SubscribeOptions.
using EventKindMask = std::uint32_t;
constexpr EventKindMask event_kind_bit(EventKind kind) noexcept {
  return EventKindMask{1} << static_cast<unsigned>(kind);
}
inline constexpr EventKindMask kAllEventKinds = (EventKindMask{1} << kEventKindCount) - 1;

// One event. Context fields are zero / empty when they do not apply.
struct Event {
  // Engine-wide, from 1, increasing in publish order (0 for Gap markers).
  std::uint64_t sequence = 0;
  EventKind kind = EventKind::Alert;
  LogLevel severity = LogLevel::Info;
  // Monotonic clock and wall clock (system_clock since the epoch), nanoseconds.
  std::int64_t time_ns = 0;
  std::int64_t wall_time_ns = 0;

  // Context (as in LogRecord): graph run, Run Plan Run and phase, graph, node, execution
  // domain, Config Epoch, and the packet being processed.
  std::uint64_t run_id = 0;
  std::uint64_t plan_run_id = 0;
  std::optional<PhaseKind> phase;
  std::string graph;
  std::string node;
  std::string domain;
  std::uint64_t config_epoch = 0;
  bool has_packet = false;
  std::uint64_t packet_id = 0;
  std::uint64_t packet_sequence = 0;
  std::uint64_t trace_id_high = 0;
  std::uint64_t trace_id_low = 0;

  // Emitting subsystem and a human-readable description (the log line's message).
  std::string component;
  std::string message;
  // The error concerned (OK otherwise).
  Status error;

  // Kind-specific payloads.
  RunState run_state = RunState::Idle;
  RunMode run_mode = RunMode::SingleShot;
  std::optional<RunEvent> run_event;
  std::optional<ConfigCommit> config;
  std::optional<OperationRecord> operation;
  std::optional<CheckpointInfo> checkpoint;
  std::optional<DebugEvent> debug;
  std::optional<WarmupInfo> warmup;
  // Gap: events this subscription lost here. For the Gap leading a replay it is an upper
  // bound: the sequences after SubscribeOptions::replay_after that are not retained
  // (evicted, Alerts, which are never retained, or all of them without a history),
  // including events the filters would have removed.
  std::uint64_t dropped = 0;
};

// What a full subscription queue discards.
enum class EventOverflow : std::uint8_t {
  // The oldest queued event (the consumer sees the most recent ones).
  DropOldest = 0,
  // The arriving event (the consumer sees the earliest ones).
  DropNewest = 1,
};

struct SubscribeOptions {
  // Kinds delivered (Gap markers always are).
  EventKindMask kinds = kAllEventKinds;
  // Only events of this graph run or Run Plan Run (Event::run_id or plan_run_id); 0 = any.
  std::uint64_t run_id = 0;
  // Only events of this graph / node (exact match); empty = any.
  std::string graph;
  std::string node;
  // Only events at or above this severity.
  LogLevel min_severity = LogLevel::Trace;

  // Queued events not yet polled (>= 1), and what a full queue discards.
  std::size_t capacity = 1024;
  EventOverflow overflow = EventOverflow::DropOldest;

  // Sampling and rate limiting (FR-OBS-013) of the high-frequency kinds in
  // `sampled_kinds` (by default Alerts, which a node may emit per packet). Of the
  // matching events, one in `sample_every` (>= 1) is kept; then at most `max_rate` per
  // second pass (0 = no limit), with bursts of up to `burst` (>= 1). The other kinds are
  // never sampled. Events removed here are counted (SubscriptionStats), without a Gap.
  EventKindMask sampled_kinds = event_kind_bit(EventKind::Alert);
  std::uint32_t sample_every = 1;
  double max_rate = 0.0;
  std::uint32_t burst = 100;

  // First deliver the retained events (EngineOptions::event_history) whose sequence is
  // greater than `replay_after` (0 = all of them), through the same filters; a Gap leads
  // when sequences after `replay_after` are no longer retained (see Event::dropped).
  bool replay = false;
  std::uint64_t replay_after = 0;
};

struct SubscriptionStats {
  // Events handed out by poll() (Gap markers included).
  std::uint64_t delivered = 0;
  // Lost to queue overflow (reported by Gap markers; a replay's leading Gap is not
  // counted here).
  std::uint64_t dropped = 0;
  // Removed by sampling and by the rate limit.
  std::uint64_t sampled_out = 0;
  std::uint64_t rate_limited = 0;
  // Events waiting in the queue now.
  std::size_t queued = 0;
};

namespace detail {
class EventSubscriber;
}  // namespace detail

// A subscription to an engine's event stream (Engine::subscribe). Thread-safe. Destroying
// it (or close()) unsubscribes; that is safe while events are being published. A
// subscription may outlive its engine: it then reports the engine's end once drained.
class EventSubscription {
 public:
  EventSubscription(const EventSubscription&) = delete;
  EventSubscription& operator=(const EventSubscription&) = delete;
  EventSubscription(EventSubscription&&) = delete;
  EventSubscription& operator=(EventSubscription&&) = delete;
  ~EventSubscription();

  // The next event, waiting up to `timeout_ns` (0 = do not wait; kWaitForever). Queued
  // events are delivered in publish order, with a Gap event where some were lost.
  // DeadlineExceeded on timeout; Cancelled once the subscription is closed (close(), or
  // the engine was destroyed) and its queue is empty.
  Result<Event> poll(std::int64_t timeout_ns = kWaitForever);
  // Stops receiving events; queued ones can still be polled. Wakes waiting poll() calls.
  void close() noexcept;
  SubscriptionStats stats() const;

 private:
  friend class Engine;
  explicit EventSubscription(std::shared_ptr<detail::EventSubscriber> core) noexcept;

  std::shared_ptr<detail::EventSubscriber> core_;
};

}  // namespace fe
