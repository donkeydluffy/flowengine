// A custom matcher for tests: pairs the first two normal ports by an integer metadata key
// (custom_params "field", default "frame_id"), and remembers the keys it paired so later
// packets with such a key are dropped (decision state that changes later decisions). A
// shared MatcherControl injects misbehaviour and records what the matcher saw.
#pragma once

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/custom_matcher.h"
#include "flowengine/input_group.h"
#include "flowengine/packet.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

namespace fe_test {

enum class MatcherFault : int {
  None = 0,
  // decide() returns DataLoss.
  Error,
  // Takes a candidate that does not exist.
  UnknownCandidate,
  // Names one candidate twice.
  Repeat,
  // Takes the first candidate of port 0 alone, reason Complete.
  CompleteMissing,
  // Takes the first candidate of each of the first two ports, whatever their keys.
  AnyPair,
  // Takes the first candidate of port 0 alone, reason Watermark (an incomplete match).
  Partial,
  // Pairs, but with reason Event.
  BadReason,
  // Pairs, but names trigger port 7.
  BadTrigger,
  // Pairs, but sets time_ns -1.
  EarlyTime,
  // Never decides anything.
  Never,
  // snapshot() / restore() fail.
  SnapshotError,
  RestoreError,
};

struct MatcherControl {
  std::atomic<int> fault{0};
  std::atomic<int> created{0};
  std::atomic<std::uint64_t> decisions{0};
  std::mutex mutex;
  // Every candidate id shown to the matcher, and the last view's watermarks / closed flags.
  std::set<std::uint64_t> seen;
  std::vector<std::int64_t> watermarks;
  std::vector<bool> closed;
  std::int64_t group_watermark = fe::kNoWatermark;
  bool input_ended = false;

  void set(MatcherFault value) { fault.store(static_cast<int>(value)); }
  MatcherFault get() const { return static_cast<MatcherFault>(fault.load()); }
};

class PairMatcher final : public fe::CustomMatcher {
 public:
  PairMatcher(std::shared_ptr<MatcherControl> control, std::string field)
      : control_(std::move(control)), field_(std::move(field)) {}

  fe::Status decide(const fe::CandidateView& view, fe::MatchDecision& decision) override {
    control_->decisions.fetch_add(1);
    record(view);
    const MatcherFault fault = control_->get();
    if (fault == MatcherFault::Error) {
      return {fe::StatusCode::DataLoss, "pairing table corrupt"};
    }
    if (fault == MatcherFault::Never || view.ports.size() < 2) {
      return {};
    }
    const auto& left = view.ports[0].candidates;
    const auto& right = view.ports[1].candidates;
    switch (fault) {
      case MatcherFault::UnknownCandidate:
        decision.take = {9999};
        return {};
      case MatcherFault::Repeat:
        if (!left.empty()) {
          decision.take = {left.front().id};
          decision.drop = {left.front().id};
        }
        return {};
      case MatcherFault::CompleteMissing:
      case MatcherFault::Partial:
        if (!left.empty()) {
          decision.take = {left.front().id};
          decision.reason = fault == MatcherFault::Partial ? fe::MatchReason::Watermark
                                                           : fe::MatchReason::Complete;
        }
        return {};
      case MatcherFault::AnyPair:
        if (!left.empty() && !right.empty()) {
          decision.take = {left.front().id, right.front().id};
        }
        return {};
      default:
        break;
    }
    // Packets with a key paired before are stale.
    for (const fe::CandidatePort& port : view.ports) {
      for (const fe::MatchCandidate& candidate : port.candidates) {
        FE_ASSIGN_OR_RETURN(const std::int64_t key, key_of(candidate));
        if (paired_.count(key) != 0) {
          decision.drop.push_back(candidate.id);
        }
      }
    }
    if (!decision.drop.empty()) {
      return {};
    }
    for (const fe::MatchCandidate& a : left) {
      FE_ASSIGN_OR_RETURN(const std::int64_t key, key_of(a));
      for (const fe::MatchCandidate& b : right) {
        FE_ASSIGN_OR_RETURN(const std::int64_t other, key_of(b));
        if (key == other) {
          decision.take = {a.id, b.id};
          decision.key = static_cast<std::uint64_t>(key);
          if (fault == MatcherFault::BadReason) {
            decision.reason = fe::MatchReason::Event;
          } else if (fault == MatcherFault::BadTrigger) {
            decision.trigger_port = 7;
          } else if (fault == MatcherFault::EarlyTime) {
            decision.time_ns = -1;
          } else {
            paired_.insert(key);
          }
          return {};
        }
      }
    }
    return {};
  }

  fe::Status snapshot(fe::StateBlob& state) const override {
    if (control_->get() == MatcherFault::SnapshotError) {
      return fe::internal_error("pairing table locked");
    }
    for (const std::int64_t key : paired_) {
      const std::size_t at = state.size();
      state.resize(at + sizeof key);
      std::memcpy(state.data() + at, &key, sizeof key);
    }
    return {};
  }

  fe::Status restore(const fe::StateBlob& state) override {
    if (control_->get() == MatcherFault::RestoreError) {
      return {fe::StatusCode::DataLoss, "pairing table unreadable"};
    }
    if (state.size() % sizeof(std::int64_t) != 0) {
      return fe::invalid_argument_error("bad pairing table");
    }
    paired_.clear();
    for (std::size_t at = 0; at < state.size(); at += sizeof(std::int64_t)) {
      std::int64_t key = 0;
      std::memcpy(&key, state.data() + at, sizeof key);
      paired_.insert(key);
    }
    return {};
  }

 private:
  fe::Result<std::int64_t> key_of(const fe::MatchCandidate& candidate) const {
    const auto* key = candidate.packet->metadata().get<std::int64_t>(field_);
    if (key == nullptr) {
      return fe::invalid_argument_error("packet without integer '" + field_ + "'");
    }
    return *key;
  }

  void record(const fe::CandidateView& view) {
    const std::scoped_lock lock(control_->mutex);
    control_->watermarks.clear();
    control_->closed.clear();
    for (const fe::CandidatePort& port : view.ports) {
      control_->watermarks.push_back(port.watermark_ns);
      control_->closed.push_back(port.closed);
      for (const fe::MatchCandidate& candidate : port.candidates) {
        control_->seen.insert(candidate.id);
      }
    }
    control_->group_watermark = view.group_watermark_ns;
    control_->input_ended = view.input_ended;
  }

  std::shared_ptr<MatcherControl> control_;
  std::string field_;
  std::set<std::int64_t> paired_;
};

// The declaration of PairMatcher ("pair") a node type lists for a group.
inline fe::CustomMatcherType pair_matcher(std::shared_ptr<MatcherControl> control) {
  fe::CustomMatcherType type;
  type.id = "pair";
  type.factory =
      [control](
          const fe::InputGroupConfig& config) -> fe::Result<std::unique_ptr<fe::CustomMatcher>> {
    const auto* field = config.custom_params.get<std::string>("field");
    if (config.custom_params.find("field") != nullptr && field == nullptr) {
      return fe::invalid_argument_error("custom_params 'field' must be a string");
    }
    control->created.fetch_add(1);
    return std::unique_ptr<fe::CustomMatcher>(
        new PairMatcher(control, field != nullptr ? *field : std::string("frame_id")));
  };
  return type;
}

// A group over `ports` that uses (and only allows) PairMatcher with `config`.
inline fe::InputGroupDescriptor pair_group(std::string id, std::vector<std::string> ports,
                                           fe::InputGroupConfig config,
                                           std::shared_ptr<MatcherControl> control) {
  fe::InputGroupDescriptor group;
  group.id = std::move(id);
  group.ports = std::move(ports);
  group.defaults = std::move(config);
  group.matchers = {fe::MatcherKind::Custom};
  group.custom_matchers = {pair_matcher(std::move(control))};
  return group;
}

}  // namespace fe_test
