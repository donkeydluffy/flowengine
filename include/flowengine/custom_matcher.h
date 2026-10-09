// Custom matchers (PRD §10.2, FR-MATCH-003/004, 017, 023..025).
//
// A node type can bring its own matching rule to an Input Group it declares: it lists the
// rule in InputGroupDescriptor::custom_matchers (allowing MatcherKind::Custom in
// `matchers`), and an instance selects it with InputGroupConfig::custom(id). The rule only
// decides; the engine keeps everything else, exactly as for the built-in matchers:
//   - the group buffer: packets move into it from the edges under max_packets, max_bytes,
//     max_time_span_ns and the overflow policy, and count against the node, graph and
//     engine matcher budgets. The matcher never owns a packet or a queue: it reads the
//     buffered packets through a CandidateView during decide() only;
//   - watermarks and lateness (late packets go to the late policy and are never shown),
//     Side ports (their value is attached to every bundle) and Event ports (each packet
//     fires its own activation), metrics, and checkpoints.
//
// Decisions. The engine calls CustomMatcher::decide() when the buffer, a watermark or a
// closed port changed, or a timeout fell due, with the candidates of the group's Required
// and Optional ports. The matcher answers with a MatchDecision: candidates that form one
// bundle (`take`), candidates to discard (`drop`), or neither (wait). The engine checks
// every decision before applying it and fails the run with InvalidArgument when it names
// an unknown candidate or one candidate twice, mixes epochs in a bundle (unless the epoch
// rule is Ignore), names a trigger port out of range, sets time_ns before the earliest
// taken packet (time-based groups), uses a reason other than Complete, Timeout,
// Watermark, EndOfInput or EpochChange, or calls a bundle Complete that misses a
// Required port. An error returned by decide() fails the run with its code. A bundle that
// misses a Required port (with another reason) is an incomplete match and the missing
// policy applies: DropIncomplete and Wait drop its packets (the matcher declared it cannot
// complete), EmitPartial and UseDefault deliver it, FailRun fails the run. Taken packets
// leave the buffer; dropped ones count as dropped in the metrics.
//
// Engine decision points. A matcher cannot pin the buffer: while it waits, the engine
// resolves the oldest candidate itself under the missing policy when timeout_ns applies
// and that candidate waited timeout_ns (MatchReason::Timeout), and at the end of input
// when every normal port is closed (MatchReason::EndOfInput; with MissingPolicy::Wait the
// candidates stay, as for the built-in matchers). One candidate is resolved per step, and
// the matcher is asked again in between. Overflow follows the overflow policy before the
// matcher sees the packet.
//
// Checkpoints (FR-MATCH-025, mandatory). A checkpoint saves the buffered candidates (with
// their ids) and the matcher's own decision state from snapshot(); a restore puts both
// back before the first decide() of the restored instance, so the restored instance makes
// the same decisions as the original. Candidate ids survive the restore, so the state may
// refer to candidates by id. An empty state means the initial state: restore() also gets
// it when a run ends and the engine discards the run's matcher state. A checkpoint of one
// custom matcher does not restore into another (InvalidArgument).
//
// Threading. The owning graph instance serializes every call to a matcher under its
// scheduling lock: decide() must be quick, must not block and must not call into the
// engine. Different instances (and groups) have their own matcher objects.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>
#include <vector>

#include "flowengine/input_group.h"
#include "flowengine/packet.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

namespace fe {

// MatchDecision::trigger_port when the engine picks the trigger port.
inline constexpr std::size_t kNoCandidatePort = static_cast<std::size_t>(-1);

// A buffered packet of a Required or Optional port, as a custom matcher sees it.
struct MatchCandidate {
  // Unique within the group and increasing in admission order across its ports; kept
  // by checkpoint restore.
  std::uint64_t id = 0;
  // Read-only and valid during decide() only; never null.
  const Packet* packet = nullptr;
  // Payload bytes counted against max_bytes.
  std::size_t bytes = 0;
  // The packet's InputGroupConfig::timestamp_field with WatermarkSource::EventTime, else 0.
  std::int64_t time_ns = 0;
  // The epoch fields the epoch rule compares (0 when it ignores them).
  std::uint64_t config_epoch = 0;
  std::uint64_t membership_epoch = 0;
  // Wall-clock time in the group buffer.
  std::int64_t waited_ns = 0;
  // The candidate waited timeout_ns and a timeout applies: unless the decision takes or
  // drops it, the engine resolves it.
  bool expired = false;
};

// A Required or Optional port of the group.
struct CandidatePort {
  std::string_view id;
  PortRole role = PortRole::Required;
  // Node input port index.
  std::size_t node_port = 0;
  // In admission order.
  std::vector<MatchCandidate> candidates;
  // Event-time progress: no later packet has a smaller time (kNoWatermark if unknown).
  std::int64_t watermark_ns = kNoWatermark;
  // Every edge of the port delivered End-of-Stream (or the node's input ended).
  bool closed = false;
};

// What decide() sees; valid during the call only.
struct CandidateView {
  // The group's Required and Optional ports, in group order.
  std::vector<CandidatePort> ports;
  // Minimum port watermark over the Required ports (closed ports count as the end of
  // time); kNoWatermark if any is unknown.
  std::int64_t group_watermark_ns = kNoWatermark;
  // Every port is closed: no candidate will arrive any more.
  bool input_ended = false;
  // Monotonic clock of the decision.
  std::int64_t now_ns = 0;
};

// A custom matcher's answer. Leaving `take` and `drop` empty waits.
struct MatchDecision {
  // Candidates (MatchCandidate::id) forming one bundle, delivered per port in admission
  // order.
  std::vector<std::uint64_t> take;
  // Candidates to discard.
  std::vector<std::uint64_t> drop;
  // MatchInfo of the bundle.
  MatchReason reason = MatchReason::Complete;
  // Index into CandidateView::ports; kNoCandidatePort: the port of the latest taken packet.
  std::size_t trigger_port = kNoCandidatePort;
  // Reference time (MatchInfo::time_ns; Side values at or before it are attached in
  // time-based groups); default: the earliest taken time, which is also its lower bound
  // in time-based groups.
  std::optional<std::int64_t> time_ns;
  // Concurrency key (MatchInfo::key); default: the stream_key of the first packet.
  std::optional<std::uint64_t> key;
};

class CustomMatcher {
 public:
  CustomMatcher() = default;
  virtual ~CustomMatcher() = default;
  CustomMatcher(const CustomMatcher&) = delete;
  CustomMatcher& operator=(const CustomMatcher&) = delete;
  CustomMatcher(CustomMatcher&&) = delete;
  CustomMatcher& operator=(CustomMatcher&&) = delete;

  // Decides on the candidates; `decision` arrives empty. An error fails the run.
  virtual Status decide(const CandidateView& view, MatchDecision& decision) = 0;
  // Writes the decision state into `state` (arrives empty). An error fails the checkpoint.
  virtual Status snapshot(StateBlob& state) const = 0;
  // Replaces the decision state with one snapshot() wrote, or with the initial state when
  // `state` is empty. An error fails the restore.
  virtual Status restore(const StateBlob& state) = 0;
};

}  // namespace fe
