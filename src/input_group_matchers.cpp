// Built-in matchers (FR-MATCH-010..016). Semantics are documented in
// flowengine/input_group.h; shared machinery lives in input_group_runtime.cpp and custom
// matchers in input_group_custom.cpp.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <map>
#include <memory>
#include <string>
#include <tuple>
#include <utility>
#include <vector>

#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/status.h"

#include "internal/input_group.h"

namespace fe::detail {
namespace {

constexpr std::size_t kUnbounded = std::numeric_limits<std::size_t>::max();

// a + b for b >= 0, saturating at kForever.
std::int64_t plus(std::int64_t a, std::int64_t b) noexcept {
  return a > kForever - b ? kForever : a + b;
}

// a - b for b >= 0, saturating at the smallest time.
std::int64_t less_by(std::int64_t a, std::int64_t b) noexcept {
  constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
  return a < kMin + b ? kMin : a - b;
}

// |a - b| without overflow.
std::uint64_t distance(std::int64_t a, std::int64_t b) noexcept {
  return a >= b ? static_cast<std::uint64_t>(a) - static_cast<std::uint64_t>(b)
                : static_cast<std::uint64_t>(b) - static_cast<std::uint64_t>(a);
}

// Floor division for a positive divisor.
std::int64_t floor_div(std::int64_t a, std::int64_t b) noexcept {
  const std::int64_t q = a / b;
  return (a % b != 0 && a < 0) ? q - 1 : q;
}

constexpr std::int64_t kMaxTime = std::numeric_limits<std::int64_t>::max();
constexpr std::int64_t kMinTime = std::numeric_limits<std::int64_t>::min();

// Saturating arithmetic for window bounds (packet times may be anywhere in int64).
std::int64_t sat_add(std::int64_t a, std::int64_t b) noexcept {
  if (b > 0 && a > kMaxTime - b) {
    return kMaxTime;
  }
  if (b < 0 && a < kMinTime - b) {
    return kMinTime;
  }
  return a + b;
}

std::int64_t sat_sub(std::int64_t a, std::int64_t b) noexcept {
  if (b < 0 && a > kMaxTime + b) {
    return kMaxTime;
  }
  if (b > 0 && a < kMinTime + b) {
    return kMinTime;
  }
  return a - b;
}

// q * step for step > 0.
std::int64_t sat_mul(std::int64_t q, std::int64_t step) noexcept {
  if (q > kMaxTime / step) {
    return kMaxTime;
  }
  if (q < kMinTime / step) {
    return kMinTime;
  }
  return q * step;
}

// Index k of the grid cell [origin + k * step, origin + (k + 1) * step) containing `time`.
std::int64_t grid_index(std::int64_t time, std::int64_t origin, std::int64_t step) noexcept {
  return floor_div(sat_sub(time, origin), step);
}

std::int64_t grid_start(std::int64_t k, std::int64_t origin, std::int64_t step) noexcept {
  return sat_add(origin, sat_mul(k, step));
}

// The oldest (lowest admission order) packet at the head of `locals`.
template <typename Ports>
std::size_t oldest_head(const Ports& ports, const std::vector<std::size_t>& locals) {
  std::size_t best = kNoIndex;
  for (const std::size_t local : locals) {
    const auto& packets = ports[local].packets;
    if (!packets.empty() &&
        (best == kNoIndex || packets.front().seq < ports[best].packets.front().seq)) {
      best = local;
    }
  }
  return best;
}

// ---- ZipByOrder ----

class ZipByOrderGroup final : public InputGroupRuntime {
 public:
  ZipByOrderGroup(const NodeDescriptor& descriptor, std::size_t index, const InputGroupSpec& spec)
      : InputGroupRuntime(descriptor, index, spec) {}

 protected:
  std::size_t normal_demand(std::size_t local) const override {
    return ports()[local].packets.empty() ? 1 : 0;
  }
  bool uses_time() const override { return false; }
  bool duplicates(const GroupPacket& /*a*/, const GroupPacket& /*b*/) const override {
    return false;
  }

  Result<PollResult> match(std::int64_t now, MatchBundle& out) override {
    Picks picks = heads();
    if (last_arrival_port(picks) == kNoIndex) {
      return PollResult::Idle;
    }
    const std::vector<std::size_t> missing = missing_required(picks);
    if (!missing.empty()) {
      if (all_closed(missing)) {
        if (!may_resolve(MatchReason::EndOfInput)) {
          return PollResult::Idle;
        }
        return resolve_incomplete(picks, MatchReason::EndOfInput, last_arrival_port(picks), 0, now,
                                  out);
      }
      if (timeout_applies() && timed_out(oldest_ingest(picks), now)) {
        return resolve_incomplete(picks, MatchReason::Timeout, last_arrival_port(picks), 0, now,
                                  out);
      }
      return PollResult::Idle;
    }
    if (config().epoch_rule != EpochRule::Ignore) {
      if (keep_oldest_epoch(picks)) {
        // Required heads of an older epoch than another head can never be paired: ports
        // are FIFO, so the other port has moved on.
        return resolve_incomplete(picks, MatchReason::EpochChange, last_arrival_port(picks), 0, now,
                                  out);
      }
    }
    fill_bundle(picks, MatchReason::Complete, last_arrival_port(picks), 0, now, out);
    return PollResult::Bundle;
  }

  std::int64_t match_deadline() const override {
    const Picks picks = heads();
    if (last_arrival_port(picks) == kNoIndex || missing_required(picks).empty()) {
      return kNever;
    }
    return plus(oldest_ingest(picks), config().timeout_ns);
  }

 private:
  // Keeps only the heads of the oldest epoch present (the anchor's epoch when the required
  // heads agree, so an optional head of another epoch waits). True when the required heads
  // disagree.
  bool keep_oldest_epoch(Picks& picks) const {
    const GroupPacket* oldest = nullptr;
    for (const std::size_t local : normal()) {
      if (!picks[local].empty()) {
        const GroupPacket& head = ports()[local].packets.front();
        if (oldest == nullptr || epoch_before(head, *oldest)) {
          oldest = &head;
        }
      }
    }
    const bool mixed = std::any_of(required().begin(), required().end(), [&](std::size_t local) {
      return !same_epoch(ports()[local].packets.front(), *oldest);
    });
    const GroupPacket* reference = oldest;
    if (!mixed && !required().empty()) {
      reference = &ports()[required().front()].packets.front();
    }
    for (const std::size_t local : normal()) {
      if (!picks[local].empty() && !same_epoch(ports()[local].packets.front(), *reference)) {
        picks[local].clear();
      }
    }
    return mixed;
  }

  Picks heads() const {
    Picks picks = empty_picks();
    for (const std::size_t local : normal()) {
      if (!ports()[local].packets.empty()) {
        picks[local].push_back(0);
      }
    }
    return picks;
  }
};

// ---- AnyInput ----

class AnyInputGroup final : public InputGroupRuntime {
 public:
  AnyInputGroup(const NodeDescriptor& descriptor, std::size_t index, const InputGroupSpec& spec)
      : InputGroupRuntime(descriptor, index, spec) {}

 protected:
  std::size_t normal_demand(std::size_t local) const override {
    return ports()[local].packets.empty() ? 1 : 0;
  }
  bool uses_time() const override { return false; }
  bool duplicates(const GroupPacket& /*a*/, const GroupPacket& /*b*/) const override {
    return false;
  }

  bool evaluates_missing(MatchReason /*reason*/) const override { return false; }

  Result<PollResult> match(std::int64_t now, MatchBundle& out) override {
    const std::size_t local = oldest_head(ports(), normal());
    if (local == kNoIndex) {
      return PollResult::Idle;
    }
    Picks picks = empty_picks();
    picks[local].push_back(0);
    fill_bundle(picks, MatchReason::Complete, local, 0, now, out);
    return PollResult::Bundle;
  }

  std::int64_t match_deadline() const override { return kNever; }
};

// ---- ExactKey ----

class ExactKeyGroup final : public InputGroupRuntime {
 public:
  ExactKeyGroup(const NodeDescriptor& descriptor, std::size_t index, const InputGroupSpec& spec)
      : InputGroupRuntime(descriptor, index, spec) {}

 protected:
  std::size_t normal_demand(std::size_t /*local*/) const override { return kUnbounded; }
  bool uses_time() const override { return config().watermark == WatermarkSource::EventTime; }
  bool duplicates(const GroupPacket& a, const GroupPacket& b) const override {
    return a.key == b.key;
  }

  Status extract_matcher(std::size_t local, GroupPacket& packet) const override {
    if (!is_normal(local)) {
      return {};
    }
    for (const PacketField& field : config().key_fields) {
      FE_RETURN_IF_ERROR(append_key(*packet.packet, field, packet.key));
    }
    packet.key_hash = hash_key(packet.key);
    return {};
  }

  std::uint64_t bundle_key(const GroupPacket* reference, const MatchBundle& out) const override {
    return reference != nullptr ? reference->key_hash
                                : InputGroupRuntime::bundle_key(reference, out);
  }

  Result<PollResult> match(std::int64_t now, MatchBundle& out) override {
    std::vector<Key> keys = index_keys();
    for (Key& key : keys) {
      if (missing_required(key.picks).empty()) {
        fill_bundle(key.picks, MatchReason::Complete, last_arrival_port(key.picks),
                    min_time(key.picks), now, out);
        return PollResult::Bundle;
      }
    }
    const std::vector<const GroupPacket*> newest = newest_epochs();
    for (Key& key : keys) {
      MatchReason reason = MatchReason::Complete;
      if (expired(key.picks, newest, now, reason)) {
        return resolve_incomplete(key.picks, reason, last_arrival_port(key.picks),
                                  min_time(key.picks), now, out);
      }
    }
    return PollResult::Idle;
  }

  std::int64_t match_deadline() const override {
    std::int64_t oldest = kForever;
    for (const std::size_t local : normal()) {
      for (const GroupPacket& packet : ports()[local].packets) {
        oldest = std::min(oldest, packet.ingest_ns);
      }
    }
    return oldest == kForever ? kNever : plus(oldest, config().timeout_ns);
  }

 private:
  // One distinct (key, epoch): the oldest packet with it on every normal port.
  struct Key {
    std::uint64_t first_seq = 0;
    Picks picks;
  };

  // Every distinct (key, epoch), ordered by the admission of its oldest packet; one pass
  // over the buffer plus a sort (the instance lock is held while matching).
  std::vector<Key> index_keys() const {
    std::map<std::tuple<const std::string*, std::uint64_t, std::uint64_t>, std::size_t, KeyLess>
        index;
    std::vector<Key> keys;
    for (const std::size_t local : normal()) {
      const auto& packets = ports()[local].packets;
      for (std::size_t i = 0; i < packets.size(); ++i) {
        const GroupPacket& packet = packets[i];
        const auto [it, inserted] = index.emplace(
            std::make_tuple(&packet.key, packet.config_epoch, packet.membership_epoch),
            keys.size());
        if (inserted) {
          keys.push_back(Key{packet.seq, empty_picks()});
        }
        Key& key = keys[it->second];
        key.first_seq = std::min(key.first_seq, packet.seq);
        if (key.picks[local].empty()) {
          key.picks[local].push_back(i);  // packets are in admission order per port
        }
      }
    }
    std::sort(keys.begin(), keys.end(),
              [](const Key& a, const Key& b) { return a.first_seq < b.first_seq; });
    return keys;
  }

  struct KeyLess {
    bool operator()(const std::tuple<const std::string*, std::uint64_t, std::uint64_t>& a,
                    const std::tuple<const std::string*, std::uint64_t, std::uint64_t>& b) const {
      const int order = std::get<0>(a)->compare(*std::get<0>(b));
      if (order != 0) {
        return order < 0;
      }
      return std::make_pair(std::get<1>(a), std::get<2>(a)) <
             std::make_pair(std::get<1>(b), std::get<2>(b));
    }
  };

  // Per port, a packet of its newest epoch (nullptr when empty).
  std::vector<const GroupPacket*> newest_epochs() const {
    std::vector<const GroupPacket*> newest(port_count(), nullptr);
    for (const std::size_t local : normal()) {
      for (const GroupPacket& packet : ports()[local].packets) {
        if (newest[local] == nullptr || epoch_before(*newest[local], packet)) {
          newest[local] = &packet;
        }
      }
    }
    return newest;
  }

  std::int64_t min_time(const Picks& picks) const {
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

  bool expired(const Picks& picks, const std::vector<const GroupPacket*>& newest, std::int64_t now,
               MatchReason& reason) const {
    const std::vector<std::size_t> missing = missing_required(picks);
    if (all_closed(missing)) {
      reason = MatchReason::EndOfInput;
      return may_resolve(reason);
    }
    if (timeout_applies() && timed_out(oldest_ingest(picks), now)) {
      reason = MatchReason::Timeout;
      return true;
    }
    if (uses_time()) {
      const std::int64_t time = min_time(picks);
      const bool passed = std::all_of(missing.begin(), missing.end(), [&](std::size_t local) {
        const std::int64_t watermark = port_watermark(local);
        return watermark != kNoWatermark && watermark > time;
      });
      if (passed) {
        reason = MatchReason::Watermark;
        return true;
      }
    }
    if (config().epoch_rule != EpochRule::Ignore) {
      const GroupPacket* reference = nullptr;
      for (std::size_t local = 0; local < picks.size() && reference == nullptr; ++local) {
        if (!picks[local].empty()) {
          reference = &ports()[local].packets[picks[local].front()];
        }
      }
      const bool moved_on = std::all_of(missing.begin(), missing.end(), [&](std::size_t local) {
        return newest[local] != nullptr && epoch_before(*reference, *newest[local]);
      });
      if (moved_on) {
        reason = MatchReason::EpochChange;
        return true;
      }
    }
    return false;
  }
};

// ---- Primary-port matchers (NearestTimestamp, LatestValue, LatestBefore) ----

class PrimaryGroup : public InputGroupRuntime {
 public:
  PrimaryGroup(const NodeDescriptor& descriptor, std::size_t index, const InputGroupSpec& spec)
      : InputGroupRuntime(descriptor, index, spec) {
    for (const std::size_t local : normal()) {
      if (local != primary()) {
        values_.push_back(local);
      }
    }
  }

 protected:
  std::size_t normal_demand(std::size_t local) const override {
    if (local == primary()) {
      return ports()[local].packets.empty() ? 1 : 0;
    }
    return kUnbounded;
  }

  std::int64_t match_deadline() const override {
    const auto& packets = ports()[primary()].packets;
    return packets.empty() ? kNever : plus(packets.front().ingest_ns, config().timeout_ns);
  }

  const GroupPacket* head() const {
    const auto& packets = ports()[primary()].packets;
    return packets.empty() ? nullptr : &packets.front();
  }

  // Decision for the head once every value port is decided (or timed out).
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): decided flag, then time.
  Result<PollResult> decide(Picks& picks, bool decided, std::int64_t now, MatchBundle& out) {
    const std::int64_t time = head()->time;
    const std::vector<std::size_t> missing = missing_required(picks);
    if (decided) {
      if (missing.empty()) {
        fill_bundle(picks, MatchReason::Complete, primary(), time, now, out);
        return PollResult::Bundle;
      }
      const MatchReason reason =
          all_closed(missing) ? MatchReason::EndOfInput : MatchReason::Watermark;
      if (!may_resolve(reason)) {
        return PollResult::Idle;
      }
      return resolve_incomplete(picks, reason, primary(), time, now, out);
    }
    if (timeout_applies() && timed_out(head()->ingest_ns, now)) {
      if (missing.empty()) {
        fill_bundle(picks, MatchReason::Timeout, primary(), time, now, out);
        return PollResult::Bundle;
      }
      return resolve_incomplete(picks, MatchReason::Timeout, primary(), time, now, out);
    }
    return PollResult::Idle;
  }

  // Removes value packets of epochs before the head's.
  void prune_old_epochs() {
    const GroupPacket* first = head();
    if (first == nullptr || config().epoch_rule == EpochRule::Ignore) {
      return;
    }
    const GroupPacket reference = *first;
    for (const std::size_t local : values_) {
      auto& packets = ports()[local].packets;
      for (std::size_t i = packets.size(); i-- > 0;) {
        if (epoch_before(packets[i], reference)) {
          discard(local, i);
        }
      }
    }
  }

  const std::vector<std::size_t>& values() const noexcept { return values_; }

 private:
  std::vector<std::size_t> values_;
};

class NearestTimestampGroup final : public PrimaryGroup {
 public:
  NearestTimestampGroup(const NodeDescriptor& descriptor, std::size_t index,
                        const InputGroupSpec& spec)
      : PrimaryGroup(descriptor, index, spec) {}

 protected:
  bool uses_time() const override { return true; }
  bool consumes(std::size_t local) const override {
    const PortRole role = ports()[local].role;
    return role == PortRole::Event || local == primary() ||
           (role != PortRole::Side && !config().allow_reuse);
  }

  Result<PollResult> match(std::int64_t now, MatchBundle& out) override {
    prune();
    const GroupPacket* first = head();
    if (first == nullptr) {
      return PollResult::Idle;
    }
    Picks picks = empty_picks();
    picks[primary()].push_back(0);
    bool decided = true;
    const auto tolerance = static_cast<std::uint64_t>(config().tolerance_ns);
    for (const std::size_t local : values()) {
      std::size_t best = kNoIndex;
      const auto& packets = ports()[local].packets;
      for (std::size_t i = 0; i < packets.size(); ++i) {
        if (!same_epoch(packets[i], *first) || distance(packets[i].time, first->time) > tolerance) {
          continue;
        }
        if (best == kNoIndex || closer(packets[i], packets[best], first->time)) {
          best = i;
        }
      }
      std::int64_t reach = config().tolerance_ns;
      if (best != kNoIndex) {
        picks[local].push_back(best);
        reach = static_cast<std::int64_t>(distance(packets[best].time, first->time));
      }
      const std::int64_t watermark = port_watermark(local);
      if (is_required(local) &&
          (watermark == kNoWatermark || watermark < plus(first->time, reach))) {
        decided = false;  // a nearer packet may still arrive (Optional ports are not waited for)
      }
    }
    return decide(picks, decided, now, out);
  }

 private:
  static bool closer(const GroupPacket& a, const GroupPacket& b, std::int64_t time) {
    const std::uint64_t da = distance(a.time, time);
    const std::uint64_t db = distance(b.time, time);
    if (da != db) {
      return da < db;
    }
    if (a.time != b.time) {
      return a.time < b.time;  // ties go to the earlier time
    }
    return a.seq < b.seq;
  }

  // Candidates that no present or future primary packet can reach.
  void prune() {
    prune_old_epochs();
    std::int64_t horizon = progress(primary());
    if (ports()[primary()].closed && ports()[primary()].packets.empty()) {
      horizon = kForever;
    }
    if (const GroupPacket* first = head()) {
      // Without a watermark, primary packets are assumed to arrive in time order.
      horizon = horizon == kNoWatermark ? first->time : std::min(horizon, first->time);
    }
    if (horizon == kNoWatermark) {
      return;
    }
    const std::int64_t limit =
        horizon == kForever ? kForever : less_by(horizon, config().tolerance_ns);
    for (const std::size_t local : values()) {
      auto& packets = ports()[local].packets;
      for (std::size_t i = packets.size(); i-- > 0;) {
        if (packets[i].time < limit) {
          discard(local, i);
        }
      }
    }
  }
};

class LatestValueGroup final : public PrimaryGroup {
 public:
  LatestValueGroup(const NodeDescriptor& descriptor, std::size_t index, const InputGroupSpec& spec)
      : PrimaryGroup(descriptor, index, spec) {}

 protected:
  bool uses_time() const override { return false; }
  bool duplicates(const GroupPacket& /*a*/, const GroupPacket& /*b*/) const override {
    return false;
  }
  bool consumes(std::size_t local) const override {
    return ports()[local].role == PortRole::Event || local == primary();
  }

  Result<PollResult> match(std::int64_t now, MatchBundle& out) override {
    prune_old_epochs();
    keep_latest_per_epoch();
    const GroupPacket* first = head();
    if (first == nullptr) {
      return PollResult::Idle;
    }
    Picks picks = empty_picks();
    picks[primary()].push_back(0);
    for (const std::size_t local : values()) {
      const auto& packets = ports()[local].packets;
      for (std::size_t i = packets.size(); i-- > 0;) {
        if (same_epoch(packets[i], *first)) {
          picks[local].push_back(i);
          break;
        }
      }
    }
    const std::vector<std::size_t> missing = missing_required(picks);
    if (missing.empty()) {
      fill_bundle(picks, MatchReason::Complete, primary(), 0, now, out);
      return PollResult::Bundle;
    }
    if (all_closed(missing)) {
      if (!may_resolve(MatchReason::EndOfInput)) {
        return PollResult::Idle;
      }
      return resolve_incomplete(picks, MatchReason::EndOfInput, primary(), 0, now, out);
    }
    if (config().epoch_rule != EpochRule::Ignore && moved_on(missing, *first)) {
      return resolve_incomplete(picks, MatchReason::EpochChange, primary(), 0, now, out);
    }
    // No value yet: Wait keeps the primary packet; other policies resolve once the timeout
    // (immediately when it is 0) has expired.
    if (config().missing != MissingPolicy::Wait &&
        (config().timeout_ns == 0 || timed_out(first->ingest_ns, now))) {
      return resolve_incomplete(picks, MatchReason::Timeout, primary(), 0, now, out);
    }
    return PollResult::Idle;
  }

 private:
  bool moved_on(const std::vector<std::size_t>& missing, const GroupPacket& reference) const {
    return std::all_of(missing.begin(), missing.end(), [&](std::size_t local) {
      const auto& packets = ports()[local].packets;
      return std::any_of(packets.begin(), packets.end(), [&](const GroupPacket& packet) {
        return epoch_before(reference, packet);
      });
    });
  }

  // Values are reused, so only the latest value of each epoch is ever matched again.
  void keep_latest_per_epoch() {
    for (const std::size_t local : values()) {
      auto& packets = ports()[local].packets;
      for (std::size_t i = packets.size(); i-- > 0;) {
        bool superseded = false;
        for (std::size_t j = i + 1; j < packets.size() && !superseded; ++j) {
          superseded = same_epoch(packets[i], packets[j]);
        }
        if (superseded) {
          discard(local, i);
        }
      }
    }
  }
};

class LatestBeforeGroup final : public PrimaryGroup {
 public:
  LatestBeforeGroup(const NodeDescriptor& descriptor, std::size_t index, const InputGroupSpec& spec)
      : PrimaryGroup(descriptor, index, spec) {}

 protected:
  bool uses_time() const override { return true; }
  bool consumes(std::size_t local) const override {
    return ports()[local].role == PortRole::Event || local == primary();
  }

  Result<PollResult> match(std::int64_t now, MatchBundle& out) override {
    prune_old_epochs();
    prune();
    const GroupPacket* first = head();
    if (first == nullptr) {
      return PollResult::Idle;
    }
    Picks picks = empty_picks();
    picks[primary()].push_back(0);
    bool decided = true;
    for (const std::size_t local : values()) {
      const std::size_t best = latest_at_or_before(local, *first);
      if (best != kNoIndex) {
        picks[local].push_back(best);
      }
      const std::int64_t watermark = port_watermark(local);
      const bool past =
          ports()[local].closed || (watermark != kNoWatermark && watermark > first->time);
      if (is_required(local) && !past) {
        // A later value at or before the primary time may still arrive (Optional ports are
        // not waited for).
        decided = false;
      }
    }
    return decide(picks, decided, now, out);
  }

 private:
  std::size_t latest_at_or_before(std::size_t local, const GroupPacket& reference) const {
    const auto& packets = ports()[local].packets;
    std::size_t best = kNoIndex;
    for (std::size_t i = 0; i < packets.size(); ++i) {
      if (same_epoch(packets[i], reference) && packets[i].time <= reference.time &&
          (best == kNoIndex || packets[i].time >= packets[best].time)) {
        best = i;
      }
    }
    return best;
  }

  // Values older than the latest value at or before every present or future primary time.
  void prune() {
    std::int64_t horizon = progress(primary());
    const GroupPacket* first = head();
    if (first != nullptr) {
      // Without a watermark, primary packets are assumed to arrive in time order.
      horizon = horizon == kNoWatermark ? first->time : std::min(horizon, first->time);
    }
    if (horizon == kNoWatermark) {
      return;
    }
    for (const std::size_t local : values()) {
      auto& packets = ports()[local].packets;
      std::int64_t keep_from = kNoWatermark;
      for (const GroupPacket& packet : packets) {
        const bool current_epoch = first == nullptr || same_epoch(packet, *first);
        if (current_epoch && packet.time <= horizon) {
          keep_from = std::max(keep_from, packet.time);
        }
      }
      for (std::size_t i = packets.size(); i-- > 0;) {
        const bool current_epoch = first == nullptr || same_epoch(packets[i], *first);
        if (current_epoch && packets[i].time < keep_from) {
          discard(local, i);
        }
      }
    }
  }
};

// ---- WindowJoin ----

class WindowJoinGroup final : public InputGroupRuntime {
 public:
  WindowJoinGroup(const NodeDescriptor& descriptor, std::size_t index, const InputGroupSpec& spec)
      : InputGroupRuntime(descriptor, index, spec) {}

 protected:
  std::size_t normal_demand(std::size_t /*local*/) const override { return kUnbounded; }
  bool uses_time() const override { return true; }
  bool consumes(std::size_t local) const override {
    return ports()[local].role == PortRole::Event;  // windows remove their packets themselves
  }

  bool matcher_late(std::size_t /*local*/, const GroupPacket& packet) const override {
    const std::int64_t fired = fired_end(packet);
    return fired != kNoWatermark && last_window_end(packet.time) <= fired;
  }

  bool reopen(std::size_t local, const GroupPacket& packet, ReopenedWindow& window) const override {
    const std::int64_t boundary = std::max(progress(local), fired_end(packet));
    if (packet.time < less_by(boundary, config().window.allowed_lateness_ns)) {
      return false;
    }
    const WindowSpec& spec = config().window;
    if (spec.kind == WindowKind::Session) {
      window.start_ns = packet.time;
      window.end_ns = plus(packet.time, spec.gap_ns);
    } else {
      window.end_ns = last_window_end(packet.time);
      window.start_ns = sat_sub(window.end_ns, spec.size_ns);
    }
    return true;
  }

  Result<PollResult> match(std::int64_t now, MatchBundle& out) override {
    Window window;
    if (!earliest_window(window)) {
      return PollResult::Idle;
    }
    Picks picks = window_picks(window);
    const WindowSpec& spec = config().window;
    if (spec.trigger == WindowTrigger::OnCount && count(picks) >= spec.trigger_count) {
      // Fires early only with a complete batch; otherwise the window waits to close.
      Picks batch = count_batch(picks);
      if (missing_required(batch).empty()) {
        Picks fired = batch;
        fill_bundle(batch, MatchReason::Complete, last_arrival_port(batch), window.start, now, out);
        out.info.window_start_ns = window.start;
        out.info.window_end_ns = window.end;
        remove_picks(fired, true);
        return PollResult::Bundle;
      }
    }
    const std::int64_t watermark = group_watermark();
    const bool closed = watermark != kNoWatermark && watermark >= window.end;
    const bool timed = timeout_applies() && timed_out(oldest_ingest(picks), now);
    if (!closed && !timed) {
      return PollResult::Idle;
    }
    const std::vector<std::size_t> missing = missing_required(picks);
    const std::vector<std::size_t>& inputs = required().empty() ? normal() : required();
    MatchReason reason = MatchReason::Complete;
    if (!closed) {
      reason = MatchReason::Timeout;
    } else if (!missing.empty()) {
      reason = all_closed(inputs) ? MatchReason::EndOfInput : MatchReason::Watermark;
    }
    PollResult result = PollResult::Progress;
    if (missing.empty()) {
      fill_bundle(picks, reason, kNoIndex, window.start, now, out);
      result = PollResult::Bundle;
    } else {
      if (!may_resolve(reason)) {
        return PollResult::Idle;
      }
      FE_ASSIGN_OR_RETURN(result,
                          resolve_incomplete(picks, reason, kNoIndex, window.start, now, out));
    }
    if (result == PollResult::Bundle) {
      out.info.window_start_ns = window.start;
      out.info.window_end_ns = window.end;
    }
    mark_fired(window);
    return result == PollResult::Bundle ? PollResult::Bundle : PollResult::Progress;
  }

  std::int64_t match_deadline() const override {
    Window window;
    if (!earliest_window(window)) {
      return kNever;
    }
    return plus(oldest_ingest(window_picks(window)), config().timeout_ns);
  }

  std::int64_t earliest_bundle_time(std::int64_t time) const override {
    return first_window_start(time);
  }

  // Window packets leave the buffer when their last window fired.
  std::size_t consumed_count(const Picks& picks) const override {
    std::size_t count = 0;
    for (const auto& positions : picks) {
      count += positions.size();
    }
    return count;
  }

  void reset_matcher() override { fired_.clear(); }
  void snapshot_matcher(GroupSnapshot& snapshot) const override { snapshot.fired_end = fired_; }
  Status restore_matcher(const GroupSnapshot& snapshot) override {
    fired_ = snapshot.fired_end;
    return {};
  }

 private:
  using EpochKey = std::pair<std::uint64_t, std::uint64_t>;

  struct Window {
    std::int64_t start = 0;
    std::int64_t end = 0;
    EpochKey epoch;
  };

  static EpochKey epoch_of(const GroupPacket& packet) {
    return {packet.config_epoch, packet.membership_epoch};
  }

  std::int64_t fired_end(const GroupPacket& packet) const {
    const EpochKey epoch = epoch_of(packet);
    for (const auto& entry : fired_) {
      if (entry.first == epoch) {
        return entry.second;
      }
    }
    return kNoWatermark;
  }

  // End of the last tumbling/sliding window containing `time` (session: time itself, so a
  // packet is late once a session reaching past it fired).
  std::int64_t last_window_end(std::int64_t time) const {
    const WindowSpec& spec = config().window;
    switch (spec.kind) {
      case WindowKind::Tumbling:
        return grid_start(sat_add(grid_index(time, spec.origin_ns, spec.size_ns), 1),
                          spec.origin_ns, spec.size_ns);
      case WindowKind::Sliding:
        return sat_add(grid_start(grid_index(time, spec.origin_ns, spec.slide_ns), spec.origin_ns,
                                  spec.slide_ns),
                       spec.size_ns);
      case WindowKind::Session:
        break;
    }
    return plus(time, 1);
  }

  // Start of the first window (sliding: of every window) that can contain `time`.
  std::int64_t first_window_start(std::int64_t time) const {
    const WindowSpec& spec = config().window;
    switch (spec.kind) {
      case WindowKind::Tumbling:
        return grid_start(grid_index(time, spec.origin_ns, spec.size_ns), spec.origin_ns,
                          spec.size_ns);
      case WindowKind::Sliding:
        return grid_start(
            sat_add(grid_index(sat_sub(time, spec.size_ns), spec.origin_ns, spec.slide_ns), 1),
            spec.origin_ns, spec.slide_ns);
      case WindowKind::Session:
        break;
    }
    return time;
  }

  // The first unfired window containing `packet`.
  Window first_window(const GroupPacket& packet) const {
    const WindowSpec& spec = config().window;
    Window window;
    window.epoch = epoch_of(packet);
    window.start = first_window_start(packet.time);
    if (spec.kind == WindowKind::Sliding) {
      const std::int64_t fired = fired_end(packet);
      const std::int64_t last = grid_start(grid_index(packet.time, spec.origin_ns, spec.slide_ns),
                                           spec.origin_ns, spec.slide_ns);
      while (window.start < last && fired != kNoWatermark &&
             sat_add(window.start, spec.size_ns) <= fired) {
        window.start = sat_add(window.start, spec.slide_ns);
      }
    }
    window.end = sat_add(window.start, spec.size_ns);
    return window;
  }

  // Sessions of the epoch of `packet`: the session containing it.
  Window session_of(const GroupPacket& packet) const {
    std::vector<std::int64_t> times;
    for (const std::size_t local : normal()) {
      for (const GroupPacket& other : ports()[local].packets) {
        if (same_epoch(other, packet)) {
          times.push_back(other.time);
        }
      }
    }
    std::sort(times.begin(), times.end());
    const std::int64_t gap = config().window.gap_ns;
    Window window;
    window.epoch = epoch_of(packet);
    std::size_t begin = 0;
    for (std::size_t i = 1; i <= times.size(); ++i) {
      if (i == times.size() ||
          distance(times[i], times[i - 1]) >= static_cast<std::uint64_t>(gap)) {
        if (times[begin] <= packet.time && packet.time <= times[i - 1]) {
          window.start = times[begin];
          window.end = plus(times[i - 1], gap);
          return window;
        }
        begin = i;
      }
    }
    window.start = packet.time;
    window.end = plus(packet.time, gap);
    return window;
  }

  bool earliest_window(Window& best) const {
    bool found = false;
    for (const std::size_t local : normal()) {
      for (const GroupPacket& packet : ports()[local].packets) {
        const Window window =
            config().window.kind == WindowKind::Session ? session_of(packet) : first_window(packet);
        const bool earlier =
            !found || window.end < best.end ||
            (window.end == best.end && window.start < best.start) ||
            (window.end == best.end && window.start == best.start && window.epoch < best.epoch);
        if (earlier) {
          best = window;
          found = true;
        }
      }
    }
    return found;
  }

  // Packets of `window`, per port in time order (then arrival order).
  Picks window_picks(const Window& window) const {
    Picks picks = empty_picks();
    for (const std::size_t local : normal()) {
      const auto& packets = ports()[local].packets;
      for (std::size_t i = 0; i < packets.size(); ++i) {
        const GroupPacket& packet = packets[i];
        // A window end saturated at the largest time includes that time.
        const bool before_end =
            packet.time < window.end || (window.end == kMaxTime && packet.time == kMaxTime);
        if (epoch_of(packet) == window.epoch && packet.time >= window.start && before_end) {
          picks[local].push_back(i);
        }
      }
      std::sort(picks[local].begin(), picks[local].end(), [&](std::size_t a, std::size_t b) {
        return packets[a].time != packets[b].time ? packets[a].time < packets[b].time
                                                  : packets[a].seq < packets[b].seq;
      });
    }
    return picks;
  }

  static std::size_t count(const Picks& picks) {
    std::size_t total = 0;
    for (const auto& positions : picks) {
      total += positions.size();
    }
    return total;
  }

  // OnCount: the trigger_count earliest packets of the window (by time, then arrival).
  Picks count_batch(const Picks& picks) const {
    struct Ref {
      std::int64_t time;
      std::uint64_t seq;
      std::size_t local;
      std::size_t position;
    };
    std::vector<Ref> refs;
    for (std::size_t local = 0; local < picks.size(); ++local) {
      for (const std::size_t position : picks[local]) {
        const GroupPacket& packet = ports()[local].packets[position];
        refs.push_back(Ref{packet.time, packet.seq, local, position});
      }
    }
    std::sort(refs.begin(), refs.end(), [](const Ref& a, const Ref& b) {
      return a.time != b.time ? a.time < b.time : a.seq < b.seq;
    });
    Picks batch = empty_picks();
    for (std::size_t i = 0; i < config().window.trigger_count; ++i) {
      batch[refs[i].local].push_back(refs[i].position);
    }
    return batch;
  }

  // Records that `window` fired and removes packets that belong to no later window.
  void mark_fired(const Window& window) {
    bool updated = false;
    for (auto& entry : fired_) {
      if (entry.first == window.epoch) {
        entry.second = std::max(entry.second, window.end);
        updated = true;
      }
    }
    if (!updated) {
      fired_.emplace_back(window.epoch, window.end);
    }
    for (const std::size_t local : normal()) {
      auto& packets = ports()[local].packets;
      for (std::size_t i = packets.size(); i-- > 0;) {
        if (epoch_of(packets[i]) == window.epoch && matcher_late(local, packets[i])) {
          discard(local, i);
        }
      }
    }
  }

  std::vector<std::pair<EpochKey, std::int64_t>> fired_;
};

// ---- BarrierAll ----

class BarrierAllGroup final : public InputGroupRuntime {
 public:
  BarrierAllGroup(const NodeDescriptor& descriptor, std::size_t index, const InputGroupSpec& spec)
      : InputGroupRuntime(descriptor, index, spec) {}

 protected:
  std::size_t normal_demand(std::size_t local) const override {
    const Port& port = ports()[local];
    return port.blocked || !port.packets.empty() ? 0 : 1;
  }
  bool uses_time() const override { return false; }
  bool duplicates(const GroupPacket& /*a*/, const GroupPacket& /*b*/) const override {
    return false;
  }

  Status extract_matcher(std::size_t /*local*/, GroupPacket& packet) const override {
    if (packet.packet->has_flag(PacketFlags::Barrier)) {
      FE_ASSIGN_OR_RETURN(const std::int64_t id,
                          read_integer(*packet.packet, config().barrier_field));
      packet.barrier = true;
      packet.barrier_id = static_cast<std::uint64_t>(id);
    }
    return {};
  }

  bool matcher_late(std::size_t /*local*/, const GroupPacket& packet) const override {
    if (!packet.barrier) {
      return false;
    }
    return (has_completed_ && packet.barrier_id <= last_completed_) ||
           (aligning_ && packet.barrier_id < aligning_id_);
  }

  Result<PollResult> match(std::int64_t now, MatchBundle& out) override {
    for (;;) {
      const std::size_t local = oldest_unblocked_head();
      if (local == kNoIndex) {
        break;
      }
      const GroupPacket& head = ports()[local].packets.front();
      if (!head.barrier) {
        Picks picks = empty_picks();
        picks[local].push_back(0);
        fill_bundle(picks, MatchReason::Passthrough, local, 0, now, out);
        return PollResult::Bundle;
      }
      if (!aligning_) {
        aligning_ = true;
        aligning_id_ = head.barrier_id;
        aligning_since_ns_ = head.ingest_ns;
      } else if (head.barrier_id < aligning_id_) {
        drop_late(local, 0);  // an older barrier admitted before this alignment started
        continue;
      } else if (head.barrier_id != aligning_id_) {
        // A port skipped the barrier being aligned: that alignment can never complete.
        return resolve_alignment(MatchReason::Watermark, now, out);
      }
      ports()[local].blocked = true;
    }
    if (!aligning_) {
      return PollResult::Idle;
    }
    const std::vector<std::size_t>& needed = required().empty() ? normal() : required();
    const bool aligned = std::all_of(needed.begin(), needed.end(),
                                     [this](std::size_t local) { return ports()[local].blocked; });
    if (aligned) {
      Picks picks = blocked_heads();
      fill_bundle(picks, MatchReason::Complete, last_arrival_port(picks), 0, now, out);
      out.info.barrier_id = aligning_id_;
      end_alignment();
      return PollResult::Bundle;
    }
    std::vector<std::size_t> missing;
    for (const std::size_t local : needed) {
      if (!ports()[local].blocked) {
        missing.push_back(local);
      }
    }
    if (all_closed(missing) && may_resolve(MatchReason::EndOfInput)) {
      return resolve_alignment(MatchReason::EndOfInput, now, out);
    }
    if (timeout_applies() && timed_out(aligning_since_ns_, now)) {
      return resolve_alignment(MatchReason::Timeout, now, out);
    }
    return PollResult::Idle;
  }

  std::int64_t match_deadline() const override {
    return aligning_ ? plus(aligning_since_ns_, config().timeout_ns) : kNever;
  }

  void reset_matcher() override {
    aligning_ = false;
    aligning_id_ = 0;
    aligning_since_ns_ = 0;
    has_completed_ = false;
    last_completed_ = 0;
  }
  void snapshot_matcher(GroupSnapshot& snapshot) const override {
    snapshot.aligning = aligning_;
    snapshot.aligning_id = aligning_id_;
    snapshot.aligning_since_ns = aligning_since_ns_;
    snapshot.has_completed = has_completed_;
    snapshot.last_completed_id = last_completed_;
  }
  Status restore_matcher(const GroupSnapshot& snapshot) override {
    aligning_ = snapshot.aligning;
    aligning_id_ = snapshot.aligning_id;
    aligning_since_ns_ = snapshot.aligning_since_ns;
    has_completed_ = snapshot.has_completed;
    last_completed_ = snapshot.last_completed_id;
    return {};
  }

 private:
  std::size_t oldest_unblocked_head() const {
    std::size_t best = kNoIndex;
    for (const std::size_t local : normal()) {
      const Port& port = ports()[local];
      if (!port.blocked && !port.packets.empty() &&
          (best == kNoIndex || port.packets.front().seq < ports()[best].packets.front().seq)) {
        best = local;
      }
    }
    return best;
  }

  Picks blocked_heads() const {
    Picks picks = empty_picks();
    for (const std::size_t local : normal()) {
      if (ports()[local].blocked && !ports()[local].packets.empty()) {
        picks[local].push_back(0);
      }
    }
    return picks;
  }

  Result<PollResult> resolve_alignment(MatchReason reason, std::int64_t now, MatchBundle& out) {
    Picks picks = blocked_heads();
    const std::uint64_t id = aligning_id_;
    end_alignment();
    FE_ASSIGN_OR_RETURN(const PollResult result,
                        resolve_incomplete(picks, reason, last_arrival_port(picks), 0, now, out));
    if (result == PollResult::Bundle) {
      out.info.barrier_id = id;
    }
    return result;
  }

  void end_alignment() {
    for (Port& port : ports()) {
      port.blocked = false;
    }
    has_completed_ = true;
    last_completed_ = aligning_id_;
    aligning_ = false;
  }

  bool aligning_ = false;
  std::uint64_t aligning_id_ = 0;
  std::int64_t aligning_since_ns_ = 0;
  bool has_completed_ = false;
  std::uint64_t last_completed_ = 0;
};

}  // namespace

Result<std::unique_ptr<InputGroupRuntime>> InputGroupRuntime::create(
    const NodeDescriptor& descriptor, std::size_t index, const InputGroupSpec& spec) {
  std::unique_ptr<InputGroupRuntime> group;
  switch (spec.config.matcher) {
    case MatcherKind::ZipByOrder:
      group = std::make_unique<ZipByOrderGroup>(descriptor, index, spec);
      break;
    case MatcherKind::ExactKey:
      group = std::make_unique<ExactKeyGroup>(descriptor, index, spec);
      break;
    case MatcherKind::NearestTimestamp:
      group = std::make_unique<NearestTimestampGroup>(descriptor, index, spec);
      break;
    case MatcherKind::LatestValue:
      group = std::make_unique<LatestValueGroup>(descriptor, index, spec);
      break;
    case MatcherKind::LatestBefore:
      group = std::make_unique<LatestBeforeGroup>(descriptor, index, spec);
      break;
    case MatcherKind::WindowJoin:
      group = std::make_unique<WindowJoinGroup>(descriptor, index, spec);
      break;
    case MatcherKind::AnyInput:
      group = std::make_unique<AnyInputGroup>(descriptor, index, spec);
      break;
    case MatcherKind::BarrierAll:
      group = std::make_unique<BarrierAllGroup>(descriptor, index, spec);
      break;
    case MatcherKind::Custom:
      return create_custom_group(descriptor, index, spec);
  }
  if (group == nullptr) {
    return internal_error("unknown matcher");
  }
  return group;
}

}  // namespace fe::detail
