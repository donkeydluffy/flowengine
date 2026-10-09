// Custom matchers (FR-MATCH-017, 025): the engine-side group that shows a node type's
// CustomMatcher a read-only view of the group buffer and applies its decisions after
// checking them. Semantics are documented in flowengine/custom_matcher.h; the buffer,
// bounds and policies are the shared machinery of input_group_runtime.cpp.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/custom_matcher.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "internal/input_group.h"

namespace fe::detail {
namespace {

constexpr std::size_t kUnbounded = std::numeric_limits<std::size_t>::max();

// GroupSnapshot::matcher_state of a custom group: the matcher ID (u32 length + bytes),
// then the matcher's own state.
std::vector<std::uint8_t> encode_state(const std::string& id, const StateBlob& state) {
  const auto length = static_cast<std::uint32_t>(id.size());
  std::vector<std::uint8_t> out(sizeof length + id.size());
  std::memcpy(out.data(), &length, sizeof length);
  std::memcpy(out.data() + sizeof length, id.data(), id.size());
  out.insert(out.end(), state.begin(), state.end());
  return out;
}

bool decode_state(const std::vector<std::uint8_t>& data, std::string& id, StateBlob& state) {
  std::uint32_t length = 0;
  if (data.size() < sizeof length) {
    return false;
  }
  std::memcpy(&length, data.data(), sizeof length);
  if (data.size() - sizeof length < length) {
    return false;
  }
  const auto text = data.begin() + static_cast<std::ptrdiff_t>(sizeof length);
  const auto end = text + static_cast<std::ptrdiff_t>(length);
  id.assign(text, end);
  state.assign(end, data.end());
  return true;
}

// Reasons a custom matcher may give a bundle (the others belong to engine mechanisms).
bool decision_reason(MatchReason reason) noexcept {
  return reason == MatchReason::Complete || reason == MatchReason::Timeout ||
         reason == MatchReason::Watermark || reason == MatchReason::EndOfInput ||
         reason == MatchReason::EpochChange;
}

class CustomGroup final : public InputGroupRuntime {
 public:
  CustomGroup(const NodeDescriptor& descriptor, std::size_t index, const InputGroupSpec& spec,
              std::unique_ptr<CustomMatcher> matcher)
      : InputGroupRuntime(descriptor, index, spec), matcher_(std::move(matcher)) {
    for (const std::size_t local : normal()) {
      CandidatePort port;
      port.id = ports()[local].id;
      port.role = ports()[local].role;
      port.node_port = ports()[local].node_port;
      view_.ports.push_back(std::move(port));
    }
  }

 protected:
  // The matcher may hold any number of candidates: the group bounds and the overflow
  // policy limit them.
  std::size_t normal_demand(std::size_t /*local*/) const override { return kUnbounded; }
  bool uses_time() const override { return config().watermark == WatermarkSource::EventTime; }
  bool duplicates(const GroupPacket& /*a*/, const GroupPacket& /*b*/) const override {
    return false;
  }

  Result<PollResult> match(std::int64_t now, MatchBundle& out) override {
    FE_RETURN_IF_ERROR(reset_error_);
    fill_view(now);
    MatchDecision decision;
    const Status decided = matcher_->decide(view_, decision);
    if (!decided.ok()) {
      return failure(decided, "failed");
    }
    if (decision.take.empty() && decision.drop.empty()) {
      return enforce(now, out);
    }
    FE_RETURN_IF_ERROR(check(decision));
    PollResult result = PollResult::Progress;
    if (!decision.take.empty()) {
      FE_ASSIGN_OR_RETURN(result, form(decision, now, out));
    }
    // Checked to be distinct from the taken ones, so still buffered.
    for (const std::uint64_t id : decision.drop) {
      const Location at = locate(id);
      discard(at.local, at.position);
    }
    // Every decision removed at least one packet.
    return result == PollResult::Bundle ? PollResult::Bundle : PollResult::Progress;
  }

  std::int64_t match_deadline() const override {
    std::int64_t oldest = kForever;
    for (const std::size_t local : normal()) {
      for (const GroupPacket& packet : ports()[local].packets) {
        oldest = std::min(oldest, packet.ingest_ns);
      }
    }
    if (oldest == kForever || oldest > kForever - config().timeout_ns) {
      return kNever;
    }
    return oldest + config().timeout_ns;
  }

  void reset_matcher() override { reset_error_ = restore_state({}, "reset"); }

  void snapshot_matcher(GroupSnapshot& snapshot) const override {
    StateBlob state;
    const Status saved = matcher_->snapshot(state);
    if (!saved.ok()) {
      snapshot.error = failure(saved, "snapshot failed");
    }
    snapshot.matcher_state = encode_state(config().custom_matcher, state);
  }

  Status check_matcher_state(const GroupSnapshot& snapshot) const override {
    std::string id;
    StateBlob state;
    if (!decode_state(snapshot.matcher_state, id, state)) {
      return invalid_argument_error(where() + "saved state is malformed");
    }
    if (id != config().custom_matcher) {
      return invalid_argument_error(where() + "cannot restore the state of custom matcher '" + id +
                                    "'");
    }
    return {};
  }

  Status restore_matcher(const GroupSnapshot& snapshot) override {
    std::string id;
    StateBlob state;
    (void)decode_state(snapshot.matcher_state, id, state);  // checked before
    reset_error_ = restore_state(state, "restore failed");
    return reset_error_;
  }

 private:
  struct Location {
    std::size_t local = kNoIndex;
    std::size_t position = 0;
  };

  std::string where() const {
    return describe() + ": custom matcher '" + config().custom_matcher + "': ";
  }

  Status failure(const Status& status, const std::string& what) const {
    return {status.code(), where() + what + ": " + status.message()};
  }

  Status restore_state(const StateBlob& state, const std::string& what) {
    const Status restored = matcher_->restore(state);
    return restored.ok() ? restored : failure(restored, what);
  }

  void fill_view(std::int64_t now) {
    for (std::size_t i = 0; i < normal().size(); ++i) {
      const Port& source = ports()[normal()[i]];
      CandidatePort& port = view_.ports[i];
      port.candidates.clear();
      for (const GroupPacket& packet : source.packets) {
        MatchCandidate candidate;
        candidate.id = packet.seq;
        candidate.packet = packet.packet.get();
        candidate.bytes = packet.bytes;
        candidate.time_ns = uses_time() ? packet.time : 0;
        candidate.config_epoch = packet.config_epoch;
        candidate.membership_epoch = packet.membership_epoch;
        candidate.waited_ns = std::max<std::int64_t>(0, now - packet.ingest_ns);
        candidate.expired = timeout_applies() && timed_out(packet.ingest_ns, now);
        port.candidates.push_back(candidate);
      }
      port.watermark_ns = progress(normal()[i]);
      port.closed = source.closed;
    }
    view_.group_watermark_ns = group_watermark();
    view_.input_ended = all_closed(normal());
    view_.now_ns = now;
  }

  // The buffered packet with admission order `id` (local kNoIndex when there is none).
  Location locate(std::uint64_t id) const {
    for (const std::size_t local : normal()) {
      const auto& packets = ports()[local].packets;
      // Admission order increases within a port.
      const auto it = std::lower_bound(
          packets.begin(), packets.end(), id,
          [](const GroupPacket& packet, std::uint64_t value) { return packet.seq < value; });
      if (it != packets.end() && it->seq == id) {
        return Location{local, static_cast<std::size_t>(it - packets.begin())};
      }
    }
    return {};
  }

  Status invalid(const std::string& what) const {
    return invalid_argument_error(where() + "invalid decision: " + what);
  }

  Status check(const MatchDecision& decision) const {
    std::vector<std::uint64_t> ids = decision.take;
    ids.insert(ids.end(), decision.drop.begin(), decision.drop.end());
    for (const std::uint64_t id : ids) {
      if (locate(id).local == kNoIndex) {
        return invalid("candidate " + std::to_string(id) + " is not buffered");
      }
    }
    std::sort(ids.begin(), ids.end());
    const auto repeated = std::adjacent_find(ids.begin(), ids.end());
    if (repeated != ids.end()) {
      return invalid("candidate " + std::to_string(*repeated) + " is named more than once");
    }
    if (decision.take.empty()) {
      return {};
    }
    if (!decision_reason(decision.reason)) {
      return invalid("reason " + std::string(match_reason_name(decision.reason)) +
                     " is not a matcher decision");
    }
    if (decision.trigger_port != kNoCandidatePort && decision.trigger_port >= normal().size()) {
      return invalid("trigger port " + std::to_string(decision.trigger_port) + " is out of range");
    }
    const Picks picks = to_picks(decision.take);
    if (config().epoch_rule != EpochRule::Ignore) {
      const GroupPacket* first = nullptr;
      for (std::size_t local = 0; local < picks.size(); ++local) {
        for (const std::size_t position : picks[local]) {
          const GroupPacket& packet = ports()[local].packets[position];
          if (first == nullptr) {
            first = &packet;
          } else if (!same_epoch(*first, packet)) {
            return invalid("the bundle mixes epochs");
          }
        }
      }
    }
    // Side values older than the earliest buffered time may already be pruned.
    if (uses_time() && decision.time_ns.has_value() && *decision.time_ns < earliest_time(picks)) {
      return invalid("time_ns " + std::to_string(*decision.time_ns) +
                     " is before the earliest taken packet");
    }
    if (decision.reason == MatchReason::Complete && !missing_required(picks).empty()) {
      return invalid("a Complete bundle misses Required port '" +
                     ports()[missing_required(picks).front()].id + "'");
    }
    return {};
  }

  Picks to_picks(const std::vector<std::uint64_t>& ids) const {
    Picks picks = empty_picks();
    for (const std::uint64_t id : ids) {
      const Location at = locate(id);
      picks[at.local].push_back(at.position);
    }
    for (std::vector<std::size_t>& positions : picks) {
      std::sort(positions.begin(), positions.end());
    }
    return picks;
  }

  std::int64_t earliest_time(const Picks& picks) const {
    if (!uses_time()) {
      return 0;
    }
    std::int64_t time = kForever;
    for (std::size_t local = 0; local < picks.size(); ++local) {
      for (const std::size_t position : picks[local]) {
        time = std::min(time, ports()[local].packets[position].time);
      }
    }
    return time;
  }

  // Forms the bundle of `picks`, or resolves it under the missing policy when a Required
  // port is missing.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): reason, port, time are distinct.
  Result<PollResult> resolve(Picks& picks, MatchReason reason, std::size_t trigger_local,
                             std::int64_t ref_time, std::int64_t now, MatchBundle& out) {
    if (!missing_required(picks).empty()) {
      return resolve_incomplete(picks, reason, trigger_local, ref_time, now, out);
    }
    fill_bundle(picks, reason, trigger_local, ref_time, now, out);
    return PollResult::Bundle;
  }

  Result<PollResult> form(const MatchDecision& decision, std::int64_t now, MatchBundle& out) {
    Picks picks = to_picks(decision.take);
    const std::size_t trigger = decision.trigger_port == kNoCandidatePort
                                    ? last_arrival_port(picks)
                                    : normal()[decision.trigger_port];
    const std::int64_t ref_time = decision.time_ns.value_or(earliest_time(picks));
    FE_ASSIGN_OR_RETURN(const PollResult result,
                        resolve(picks, decision.reason, trigger, ref_time, now, out));
    if (result == PollResult::Bundle && decision.key.has_value()) {
      out.info.key = *decision.key;
    }
    return result;
  }

  // The matcher waits: the engine's own decision points (custom_matcher.h).
  Result<PollResult> enforce(std::int64_t now, MatchBundle& out) {
    Location oldest;
    std::uint64_t oldest_seq = 0;
    std::int64_t oldest_ingest = kForever;
    MatchReason reason = MatchReason::Timeout;
    for (const std::size_t local : normal()) {
      const auto& packets = ports()[local].packets;
      for (std::size_t i = 0; i < packets.size(); ++i) {
        const GroupPacket& packet = packets[i];
        const bool earlier = packet.ingest_ns < oldest_ingest ||
                             (packet.ingest_ns == oldest_ingest && packet.seq < oldest_seq);
        if (earlier && timeout_applies() && timed_out(packet.ingest_ns, now)) {
          oldest = Location{local, i};
          oldest_seq = packet.seq;
          oldest_ingest = packet.ingest_ns;
        }
      }
    }
    if (oldest.local == kNoIndex && all_closed(normal()) && may_resolve(MatchReason::EndOfInput)) {
      reason = MatchReason::EndOfInput;
      const std::size_t local = oldest_head();
      if (local != kNoIndex) {
        oldest = Location{local, 0};
      }
    }
    if (oldest.local == kNoIndex) {
      return PollResult::Idle;
    }
    Picks picks = empty_picks();
    picks[oldest.local].push_back(oldest.position);
    return resolve(picks, reason, oldest.local, earliest_time(picks), now, out);
  }

  // The normal port whose head was admitted first (kNoIndex when all are empty).
  std::size_t oldest_head() const {
    std::size_t best = kNoIndex;
    for (const std::size_t local : normal()) {
      const auto& packets = ports()[local].packets;
      if (!packets.empty() &&
          (best == kNoIndex || packets.front().seq < ports()[best].packets.front().seq)) {
        best = local;
      }
    }
    return best;
  }

  std::unique_ptr<CustomMatcher> matcher_;
  // Rebuilt for every decision; keeps its allocations.
  CandidateView view_;
  // A failed reset or restore of the matcher state: matching fails with it.
  Status reset_error_;
};

}  // namespace

Result<std::unique_ptr<InputGroupRuntime>> create_custom_group(const NodeDescriptor& descriptor,
                                                               std::size_t index,
                                                               const InputGroupSpec& spec) {
  const std::string where =
      "input group '" + spec.id + "': custom matcher '" + spec.config.custom_matcher + "': ";
  const CustomMatcherType* type = nullptr;
  if (index < descriptor.input_groups.size()) {
    for (const CustomMatcherType& candidate : descriptor.input_groups[index].custom_matchers) {
      if (candidate.id == spec.config.custom_matcher) {
        type = &candidate;
      }
    }
  }
  if (type == nullptr || !type->factory) {
    return invalid_argument_error(where + "not provided by node type '" + descriptor.type_id + "'");
  }
  Result<std::unique_ptr<CustomMatcher>> matcher = type->factory(spec.config);
  if (!matcher.ok()) {
    return Status(matcher.status().code(), where + matcher.status().message());
  }
  if (*matcher == nullptr) {
    return invalid_argument_error(where + "the factory returned no matcher");
  }
  return std::unique_ptr<InputGroupRuntime>(
      std::make_unique<CustomGroup>(descriptor, index, spec, std::move(matcher).value()));
}

}  // namespace fe::detail
