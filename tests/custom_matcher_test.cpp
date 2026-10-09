// White-box tests of custom matchers (FR-MATCH-017, 023..025; §24.1 #7): a Custom group is
// driven directly with explicit times, so the engine's checks, bounds, policies and the
// snapshot/restore contract are exercised deterministically.
#include "flowengine/custom_matcher.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "custom_matcher_support.h"
#include "doctest/doctest.h"
#include "internal/input_group.h"
#include "internal/input_group_config.h"

namespace {

using fe::InputGroupConfig;
using fe::MatchReason;
using fe::MissingPolicy;
using fe::PortRole;
using fe::detail::InputGroupRuntime;
using fe::detail::MatchBundle;
using fe::detail::PollResult;
using fe_test::MatcherControl;
using fe_test::MatcherFault;
using Ids = std::vector<std::uint64_t>;

constexpr std::int64_t kMs = 1'000'000;

fe::Packet keyed(std::uint64_t id, std::int64_t key, std::int64_t time = 0) {
  fe::Packet result;
  result.header().packet_id = id;
  result.header().event_time_ns = time;
  REQUIRE(result.metadata().set_int("frame_id", key).ok());
  return result;
}

fe::Packet with_epoch(fe::Packet result, std::uint64_t epoch) {
  result.header().config_epoch = epoch;
  return result;
}

InputGroupConfig pair_config() {
  return InputGroupConfig::custom("pair");
}

// A node with inputs `ports` and one declared group "g" over them that offers PairMatcher.
fe::NodeDescriptor pair_node(const std::vector<std::string>& ports,
                             const std::shared_ptr<MatcherControl>& control,
                             const InputGroupConfig& config) {
  fe::NodeDescriptor descriptor;
  descriptor.type_id = "t.custom";
  for (const std::string& id : ports) {
    descriptor.inputs.push_back(fe::PortDescriptor::of(id));
  }
  descriptor.input_groups = {fe_test::pair_group("g", ports, config, control)};
  return descriptor;
}

class Harness {
 public:
  explicit Harness(InputGroupConfig config, std::vector<std::string> ports = {"left", "right"},
                   std::shared_ptr<MatcherControl> control = std::make_shared<MatcherControl>())
      : control_(std::move(control)),
        ports_(std::move(ports)),
        descriptor_(pair_node(ports_, control_, config)) {
    const fe::Status valid = fe::detail::validate_input_group_declarations(descriptor_);
    INFO(valid.to_string());
    REQUIRE(valid.ok());
    fe::Result<std::unique_ptr<InputGroupRuntime>> group = InputGroupRuntime::create(
        descriptor_, 0, fe::InputGroupSpec{"g", ports_, std::move(config)});
    INFO(group.status().to_string());
    REQUIRE(group.ok());
    group_ = std::move(group).value();
  }

  InputGroupRuntime& group() { return *group_; }
  MatcherControl& control() { return *control_; }
  std::int64_t now = 0;
  std::vector<fe::detail::SideOutput> side;

  std::size_t local(const std::string& port) const {
    for (std::size_t i = 0; i < ports_.size(); ++i) {
      if (ports_[i] == port) {
        return i;
      }
    }
    FAIL("unknown port " << port);
    return 0;
  }

  fe::Status feed(const std::string& port, fe::Packet data, std::size_t bytes = 0) {
    REQUIRE(group_->wants(local(port)));
    return group_->admit(local(port), std::make_shared<const fe::Packet>(std::move(data)), bytes,
                         now, side);
  }
  void push(const std::string& port, fe::Packet data, std::size_t bytes = 0) {
    const fe::Status status = feed(port, std::move(data), bytes);
    INFO(status.to_string());
    REQUIRE(status.ok());
  }
  bool must_wait(const std::string& port, std::size_t bytes = 0) {
    return group_->must_wait(local(port), keyed(0, 0), bytes);
  }

  std::optional<MatchBundle> poll() {
    for (;;) {
      MatchBundle out;
      fe::Result<PollResult> result = group_->poll(now, out);
      INFO(result.status().to_string());
      REQUIRE(result.ok());
      if (*result == PollResult::Bundle) {
        return out;
      }
      if (*result == PollResult::Idle) {
        return std::nullopt;
      }
    }
  }
  fe::Status poll_error() {
    for (;;) {
      MatchBundle out;
      fe::Result<PollResult> result = group_->poll(now, out);
      if (!result.ok()) {
        return result.status();
      }
      if (*result == PollResult::Idle) {
        return {};
      }
    }
  }
  std::vector<MatchBundle> drain() {
    std::vector<MatchBundle> bundles;
    while (std::optional<MatchBundle> bundle = poll()) {
      bundles.push_back(std::move(*bundle));
    }
    return bundles;
  }

  fe::InputGroupMetrics metrics() const { return group_->metrics(); }

 private:
  std::shared_ptr<MatcherControl> control_;
  std::vector<std::string> ports_;
  fe::NodeDescriptor descriptor_;
  std::unique_ptr<InputGroupRuntime> group_;
};

Ids ids(const MatchBundle& bundle, std::size_t port) {
  Ids result;
  for (const fe::PacketRef& data : bundle.inputs[port]) {
    result.push_back(data->header().packet_id);
  }
  return result;
}

// Packet IDs of every bundle, port by port.
std::vector<Ids> flatten(const std::vector<MatchBundle>& bundles) {
  std::vector<Ids> result;
  for (const MatchBundle& bundle : bundles) {
    Ids entry;
    for (std::size_t port = 0; port < bundle.inputs.size(); ++port) {
      const Ids part = ids(bundle, port);
      entry.insert(entry.end(), part.begin(), part.end());
    }
    result.push_back(entry);
  }
  return result;
}

}  // namespace

TEST_CASE("a custom matcher pairs by its own rule while the engine forms the bundles") {
  InputGroupConfig config = pair_config();
  config.roles = {fe::PortRoleBinding{"calib", PortRole::Side}};
  Harness h(config, {"left", "right", "calib"});
  CHECK(h.control().created == 1);
  h.push("calib", keyed(90, 0));
  h.push("left", keyed(1, 10));
  h.push("left", keyed(2, 20));
  CHECK_FALSE(h.poll().has_value());  // no pair yet
  h.push("right", keyed(3, 20));
  h.push("right", keyed(4, 10));
  const std::vector<MatchBundle> bundles = h.drain();
  REQUIRE(bundles.size() == 2);
  // The first left candidate with a partner pairs first.
  CHECK(ids(bundles[0], 0) == Ids{1});
  CHECK(ids(bundles[0], 1) == Ids{4});
  CHECK(ids(bundles[1], 0) == Ids{2});
  CHECK(ids(bundles[1], 1) == Ids{3});
  for (const MatchBundle& bundle : bundles) {
    CHECK(bundle.info.matcher == fe::MatcherKind::Custom);
    CHECK(bundle.info.reason == MatchReason::Complete);
    CHECK(bundle.info.group_id == "g");
    CHECK(ids(bundle, 2) == Ids{90});  // the engine attaches the Side value
    CHECK(bundle.consumed == 2);
  }
  CHECK(bundles[0].info.key == 10);  // the matcher's concurrency key
  CHECK(bundles[0].info.trigger_port == 1);

  // The matcher's state drops a key it already paired.
  h.push("left", keyed(5, 10));
  CHECK_FALSE(h.poll().has_value());
  const fe::InputGroupMetrics metrics = h.metrics();
  CHECK(metrics.matcher == fe::MatcherKind::Custom);
  CHECK(metrics.candidates == 6);
  CHECK(metrics.bundles == 2);
  CHECK(metrics.complete == 2);
  CHECK(metrics.delivered == 5);  // two pairs and the side value
  CHECK(metrics.dropped == 1);
  CHECK(metrics.buffered_packets == 1);  // the side value
}

TEST_CASE("the engine bounds a custom group's buffer by its overflow policy") {
  InputGroupConfig config = pair_config();
  config.max_packets = 4;
  config.max_bytes = 100;
  SUBCASE("Block keeps packets in their edges") {
    Harness h(config);
    h.control().set(MatcherFault::Never);
    h.push("left", keyed(1, 1));
    h.push("left", keyed(2, 2));
    h.push("left", keyed(3, 3));
    CHECK(h.must_wait("left"));  // the last slot is reserved for "right"
    CHECK_FALSE(h.must_wait("right"));
    CHECK_FALSE(h.must_wait("right", 101));  // can never fit: admit() fails the run
    CHECK(h.feed("right", keyed(4, 4), 101).code() == fe::StatusCode::ResourceExhausted);
  }
  SUBCASE("DropOldest evicts the oldest candidate") {
    config.overflow = fe::OverflowPolicy::DropOldest;
    Harness h(config);
    h.control().set(MatcherFault::Never);
    for (std::uint64_t id = 1; id <= 5; ++id) {
      h.push("left", keyed(id, static_cast<std::int64_t>(id)));
      CHECK_FALSE(h.poll().has_value());
    }
    const fe::InputGroupMetrics metrics = h.metrics();
    CHECK(metrics.buffered_packets == 3);
    CHECK(metrics.peak_packets <= 4);
    CHECK(metrics.overflows == 2);
    CHECK(metrics.dropped == 2);
    // The matcher never saw the evicted candidates again; the engine owns the buffer.
    h.control().set(MatcherFault::None);
    h.push("right", keyed(9, 1));  // key 1 was evicted
    CHECK_FALSE(h.poll().has_value());
    h.push("right", keyed(10, 5));
    const std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(ids(*bundle, 0) == Ids{5});
  }
  SUBCASE("DropNewest drops the arriving candidate") {
    config.overflow = fe::OverflowPolicy::DropNewest;
    Harness h(config);
    h.control().set(MatcherFault::Never);
    for (std::uint64_t id = 1; id <= 4; ++id) {
      h.push("left", keyed(id, static_cast<std::int64_t>(id)));
    }
    CHECK_FALSE(h.poll().has_value());
    CHECK(h.metrics().buffered_packets == 3);
    CHECK(h.metrics().overflows == 1);
    const std::scoped_lock lock(h.control().mutex);
    CHECK(h.control().seen == std::set<std::uint64_t>{0, 1, 2});  // 3 never entered
  }
  SUBCASE("Fail fails the run") {
    config.overflow = fe::OverflowPolicy::Fail;
    Harness h(config);
    h.control().set(MatcherFault::Never);
    h.push("left", keyed(1, 1));
    h.push("left", keyed(2, 2));
    h.push("left", keyed(3, 3));
    const fe::Status status = h.feed("left", keyed(4, 4));
    CHECK(status.code() == fe::StatusCode::ResourceExhausted);
    CHECK(status.message().find("input group 'g' (Custom) is full") != std::string::npos);
  }
}

TEST_CASE("timeouts and the end of input are decided by the engine when the matcher waits") {
  SUBCASE("timeout_ns resolves the oldest candidate under the missing policy") {
    InputGroupConfig config = pair_config();
    config.timeout_ns = 10 * kMs;
    config.missing = MissingPolicy::DropIncomplete;
    Harness h(config);
    h.control().set(MatcherFault::Never);
    h.push("left", keyed(1, 1));
    h.now = 5 * kMs;
    h.push("left", keyed(2, 2));
    CHECK_FALSE(h.poll().has_value());
    CHECK(h.group().next_deadline() == 10 * kMs);
    h.now = 10 * kMs;
    CHECK_FALSE(h.poll().has_value());
    CHECK(h.metrics().buffered_packets == 1);  // only the expired one
    CHECK(h.metrics().timeouts == 1);
    CHECK(h.metrics().incomplete == 1);
    h.now = 15 * kMs;
    CHECK_FALSE(h.poll().has_value());
    CHECK(h.metrics().buffered_packets == 0);
  }
  SUBCASE("the matcher sees expired candidates and may decide on them first") {
    InputGroupConfig config = pair_config();
    config.timeout_ns = 10 * kMs;
    config.missing = MissingPolicy::EmitPartial;
    Harness h(config);
    h.control().set(MatcherFault::Partial);
    h.push("left", keyed(1, 1));
    h.now = 20 * kMs;
    const std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(bundle->info.reason == MatchReason::Watermark);  // the matcher's reason
    CHECK(bundle->info.partial);
  }
  SUBCASE("EmitPartial delivers what is left at the end of input") {
    InputGroupConfig config = pair_config();
    config.missing = MissingPolicy::EmitPartial;
    Harness h(config);
    h.push("left", keyed(1, 1));
    h.push("right", keyed(2, 2));
    CHECK_FALSE(h.poll().has_value());
    h.group().close_port(h.local("left"));
    CHECK_FALSE(h.poll().has_value());  // "right" may still bring a partner
    h.group().close_port(h.local("right"));
    const std::vector<MatchBundle> bundles = h.drain();
    REQUIRE(bundles.size() == 2);
    CHECK(bundles[0].info.reason == MatchReason::EndOfInput);
    CHECK(bundles[0].info.partial);
    CHECK(ids(bundles[0], 0) == Ids{1});
    CHECK(ids(bundles[1], 1) == Ids{2});
    const std::scoped_lock lock(h.control().mutex);
    CHECK(h.control().input_ended);
    CHECK(h.control().closed == std::vector<bool>{true, true});
  }
  SUBCASE("Wait leaves the candidates unconsumed") {
    Harness h(pair_config());
    h.push("left", keyed(1, 1));
    h.group().close();
    CHECK_FALSE(h.poll().has_value());
    CHECK(h.metrics().buffered_packets == 1);
  }
}

TEST_CASE("watermarks and late packets of a custom group are the engine's") {
  InputGroupConfig config = pair_config();
  config.watermark = fe::WatermarkSource::EventTime;
  Harness h(config);
  h.push("left", keyed(1, 1, 100));
  h.push("right", keyed(2, 2, 50));
  CHECK_FALSE(h.poll().has_value());
  {
    const std::scoped_lock lock(h.control().mutex);
    CHECK(h.control().watermarks == std::vector<std::int64_t>{100, 50});
    CHECK(h.control().group_watermark == 50);
  }
  h.group().advance_watermark(h.local("right"), 200);
  CHECK_FALSE(h.poll().has_value());
  {
    const std::scoped_lock lock(h.control().mutex);
    CHECK(h.control().watermarks[1] == 200);
    CHECK(h.control().group_watermark == 100);
  }
  // Late on "right": the late policy (Drop) applies before the matcher sees it.
  h.push("right", keyed(3, 1, 150));
  CHECK_FALSE(h.poll().has_value());
  CHECK(h.metrics().late == 1);
  const std::scoped_lock lock(h.control().mutex);
  CHECK(h.control().seen.count(2) == 0);  // admission order 2 (packet 3) was never shown
}

TEST_CASE("a misbehaving custom matcher fails with a clear status") {
  struct Case {
    MatcherFault fault;
    fe::StatusCode code;
    std::string message;
  };
  const std::vector<Case> cases = {
      {MatcherFault::Error, fe::StatusCode::DataLoss,
       "input group 'g' (Custom): custom matcher 'pair': failed: pairing table corrupt"},
      {MatcherFault::UnknownCandidate, fe::StatusCode::InvalidArgument,
       "input group 'g' (Custom): custom matcher 'pair': invalid decision: candidate 9999 is "
       "not buffered"},
      {MatcherFault::Repeat, fe::StatusCode::InvalidArgument,
       "invalid decision: candidate 0 is named more than once"},
      {MatcherFault::CompleteMissing, fe::StatusCode::InvalidArgument,
       "invalid decision: a Complete bundle misses Required port 'right'"},
      {MatcherFault::BadReason, fe::StatusCode::InvalidArgument,
       "invalid decision: reason Event is not a matcher decision"},
      {MatcherFault::BadTrigger, fe::StatusCode::InvalidArgument,
       "invalid decision: trigger port 7 is out of range"},
  };
  for (const Case& c : cases) {
    CAPTURE(static_cast<int>(c.fault));
    Harness h(pair_config());
    h.control().set(c.fault);
    h.push("left", keyed(1, 1));
    h.push("right", keyed(2, 1));
    const fe::Status status = h.poll_error();
    CHECK(status.code() == c.code);
    CHECK(status.message().find(c.message) != std::string::npos);
    CHECK(h.metrics().buffered_packets == 2);  // nothing applied
  }
  SUBCASE("a reference time before the taken packets is rejected in time-based groups") {
    InputGroupConfig timed = pair_config();
    timed.watermark = fe::WatermarkSource::EventTime;
    Harness h(timed);
    h.control().set(MatcherFault::EarlyTime);
    h.push("left", keyed(1, 1, 10));
    h.push("right", keyed(2, 1, 20));
    const fe::Status status = h.poll_error();
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
    CHECK(status.message().find("invalid decision: time_ns -1 is before the earliest taken "
                                "packet") != std::string::npos);
    // Without event time the reference time is informational.
    Harness untimed(pair_config());
    untimed.control().set(MatcherFault::EarlyTime);
    untimed.push("left", keyed(1, 1));
    untimed.push("right", keyed(2, 1));
    const std::optional<MatchBundle> bundle = untimed.poll();
    REQUIRE(bundle.has_value());
    CHECK(bundle->info.time_ns == -1);
  }
  SUBCASE("a bundle mixing epochs is rejected unless the epoch rule ignores them") {
    Harness h(pair_config());
    h.control().set(MatcherFault::AnyPair);
    h.push("left", with_epoch(keyed(1, 1), 1));
    h.push("right", with_epoch(keyed(2, 1), 2));
    const fe::Status status = h.poll_error();
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
    CHECK(status.message().find("the bundle mixes epochs") != std::string::npos);

    InputGroupConfig ignore = pair_config();
    ignore.epoch_rule = fe::EpochRule::Ignore;
    Harness relaxed(ignore);
    relaxed.control().set(MatcherFault::AnyPair);
    relaxed.push("left", with_epoch(keyed(1, 1), 1));
    relaxed.push("right", with_epoch(keyed(2, 1), 2));
    CHECK(relaxed.poll().has_value());
  }
}

TEST_CASE("an incomplete bundle from the matcher follows the missing policy") {
  for (const MissingPolicy policy : {MissingPolicy::DropIncomplete, MissingPolicy::EmitPartial,
                                     MissingPolicy::FailRun, MissingPolicy::Wait}) {
    CAPTURE(fe::missing_policy_name(policy));
    InputGroupConfig config = pair_config();
    config.missing = policy;
    Harness h(config);
    h.control().set(MatcherFault::Partial);
    h.push("left", keyed(1, 1));
    if (policy == MissingPolicy::FailRun) {
      const fe::Status status = h.poll_error();
      CHECK(status.code() == fe::StatusCode::FailedPrecondition);
      CHECK(status.message().find("missing Required port(s) 'right') resolved by Watermark") !=
            std::string::npos);
      continue;
    }
    const std::optional<MatchBundle> bundle = h.poll();
    CHECK(bundle.has_value() == (policy == MissingPolicy::EmitPartial));
    CHECK(h.metrics().buffered_packets == 0);
    CHECK(h.metrics().incomplete == 1);
  }
}

TEST_CASE("snapshot and restore of a custom group reproduce the same decisions") {
  const auto feed_first = [](Harness& h) {
    h.push("left", keyed(1, 1));
    h.push("right", keyed(2, 1));
    h.push("left", keyed(3, 2));
    h.push("left", keyed(4, 3));
    h.drain();
  };
  const auto feed_rest = [](Harness& h) {
    std::vector<MatchBundle> bundles;
    h.push("right", keyed(5, 3));
    h.push("left", keyed(6, 1));  // paired before the snapshot: dropped
    h.push("right", keyed(7, 1));
    h.push("right", keyed(8, 2));
    for (MatchBundle& bundle : h.drain()) {
      bundles.push_back(std::move(bundle));
    }
    return flatten(bundles);
  };

  Harness original(pair_config());
  feed_first(original);
  const fe::detail::GroupSnapshot snapshot = original.group().snapshot(original.now);
  REQUIRE(snapshot.error.ok());
  CHECK(snapshot.ports[0].packets.size() == 2);  // candidates 3 and 4 wait
  CHECK_FALSE(snapshot.matcher_state.empty());

  Harness restored(pair_config());
  REQUIRE(restored.group().restore(snapshot, 0).ok());
  const std::vector<Ids> expected = feed_rest(original);
  CHECK(expected == std::vector<Ids>{{3, 8}, {4, 5}});
  CHECK(feed_rest(restored) == expected);
  CHECK(restored.metrics().dropped == 2);  // packets 6 and 7: key 1 was paired before

  SUBCASE("without the matcher's state the decisions differ") {
    fe::detail::GroupSnapshot stateless = snapshot;
    Harness fresh(pair_config());
    stateless.matcher_state = fresh.group().snapshot(0).matcher_state;
    Harness forgetful(pair_config());
    REQUIRE(forgetful.group().restore(stateless, 0).ok());
    CHECK(feed_rest(forgetful) != expected);
  }
  SUBCASE("a failing snapshot is reported") {
    original.control().set(MatcherFault::SnapshotError);
    const fe::detail::GroupSnapshot failed = original.group().snapshot(0);
    CHECK(failed.error.code() == fe::StatusCode::Internal);
    CHECK(failed.error.message() ==
          "input group 'g' (Custom): custom matcher 'pair': snapshot failed: pairing table "
          "locked");
  }
  SUBCASE("a failing restore is reported") {
    Harness broken(pair_config());
    broken.control().set(MatcherFault::RestoreError);
    const fe::Status status = broken.group().restore(snapshot, 0);
    CHECK(status.code() == fe::StatusCode::DataLoss);
    CHECK(status.message().find("restore failed: pairing table unreadable") != std::string::npos);
  }
  SUBCASE("the state of another custom matcher is rejected before anything changes") {
    fe::detail::GroupSnapshot other = snapshot;
    other.matcher_state[4] = 'q';  // the ID "pair" becomes "qair"
    Harness target(pair_config());
    target.push("left", keyed(9, 9));
    const fe::Status status = target.group().restore(other, 0);
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
    CHECK(status.message().find("cannot restore the state of custom matcher 'qair'") !=
          std::string::npos);
    CHECK(target.group().buffered_packets() == 1);
    other.matcher_state.resize(2);
    CHECK(target.group().restore(other, 0).code() == fe::StatusCode::InvalidArgument);
  }
  SUBCASE("a snapshot with a broken admission order is rejected") {
    fe::detail::GroupSnapshot unordered = snapshot;
    std::swap(unordered.ports[0].seq[0], unordered.ports[0].seq[1]);
    Harness target(pair_config());
    CHECK(target.group().restore(unordered, 0).code() == fe::StatusCode::InvalidArgument);
    fe::detail::GroupSnapshot repeated = snapshot;
    repeated.ports[1].packets.push_back(repeated.ports[0].packets[0]);
    repeated.ports[1].used.push_back(false);
    repeated.ports[1].seq.push_back(repeated.ports[0].seq[0]);
    repeated.ports[1].age_ns.push_back(0);
    const fe::Status status = target.group().restore(repeated, 0);
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
    CHECK(status.message().find("admission order is not unique") != std::string::npos);
  }
  SUBCASE("clearing the run state resets the matcher") {
    (void)original.group().clear();
    original.push("left", keyed(10, 1));
    original.push("right", keyed(11, 1));
    CHECK(original.poll().has_value());  // key 1 pairs again in a new run
  }
}

TEST_CASE("custom matcher declarations and selections are validated") {
  const auto control = std::make_shared<MatcherControl>();
  fe::NodeDescriptor descriptor = pair_node({"a", "b"}, control, pair_config());
  CHECK(fe::detail::validate_input_group_declarations(descriptor).ok());

  const auto declaration_error = [](const fe::NodeDescriptor& d) {
    return fe::detail::validate_input_group_declarations(d).message();
  };
  SUBCASE("declarations") {
    fe::NodeDescriptor bad = descriptor;
    bad.input_groups[0].custom_matchers[0].factory = nullptr;
    CHECK(declaration_error(bad).find("custom matcher 'pair' has no factory") != std::string::npos);
    bad = descriptor;
    bad.input_groups[0].custom_matchers.push_back(bad.input_groups[0].custom_matchers[0]);
    CHECK(declaration_error(bad).find("custom matcher id 'pair' is not unique") !=
          std::string::npos);
    bad = descriptor;
    bad.input_groups[0].custom_matchers[0].id = "no good";
    CHECK(declaration_error(bad).find("has invalid id 'no good'") != std::string::npos);
    bad = descriptor;
    bad.input_groups[0].custom_matchers.clear();
    CHECK(declaration_error(bad).find("supports matcher Custom but declares no custom matcher") !=
          std::string::npos);
  }
  SUBCASE("selections") {
    const fe::InputGroupDescriptor* declared = &descriptor.input_groups[0];
    const std::vector<std::string> ports = {"a", "b"};
    const auto check = [&](const fe::InputGroupDescriptor* group, const InputGroupConfig& config) {
      return fe::detail::validate_group_config(descriptor, group, ports, config);
    };
    CHECK(check(declared, pair_config()).ok());
    CHECK(check(nullptr, pair_config()).message() ==
          "matcher Custom needs a declared Input Group that provides custom matchers");
    CHECK(check(declared, InputGroupConfig::custom("")).message() ==
          "matcher Custom needs custom_matcher");
    CHECK(check(declared, InputGroupConfig::custom("other")).message() ==
          "custom matcher 'other' is not provided by the node type for this group");
    InputGroupConfig stray = InputGroupConfig::zip_by_order();
    stray.custom_matcher = "pair";
    CHECK(check(nullptr, stray).message() ==
          "custom_matcher and custom_params apply to Custom only");
    InputGroupConfig zero = pair_config();
    zero.max_bytes = 0;
    CHECK(check(declared, zero).code() == fe::StatusCode::InvalidArgument);
    InputGroupConfig reopen = pair_config();
    reopen.late = fe::LatePolicy::ReopenWindow;
    CHECK(check(declared, reopen).code() == fe::StatusCode::InvalidArgument);
  }
  SUBCASE("the factory's errors fail the group's creation") {
    InputGroupConfig config = pair_config();
    REQUIRE(config.custom_params.set_int("field", 3).ok());
    fe::Result<std::unique_ptr<InputGroupRuntime>> group =
        InputGroupRuntime::create(descriptor, 0, fe::InputGroupSpec{"g", {"a", "b"}, config});
    CHECK(group.status().code() == fe::StatusCode::InvalidArgument);
    CHECK(group.status().message() ==
          "input group 'g': custom matcher 'pair': custom_params 'field' must be a string");

    fe::NodeDescriptor empty = descriptor;
    empty.input_groups[0].custom_matchers[0].factory = [](const InputGroupConfig&) {
      return fe::Result<std::unique_ptr<fe::CustomMatcher>>(std::unique_ptr<fe::CustomMatcher>());
    };
    group = InputGroupRuntime::create(empty, 0, fe::InputGroupSpec{"g", {"a", "b"}, pair_config()});
    CHECK(group.status().message() ==
          "input group 'g': custom matcher 'pair': the factory returned no matcher");
  }
}
