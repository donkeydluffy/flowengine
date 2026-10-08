// White-box tests of the Input Group runtime and the built-in matchers (PRD §10): each
// group is driven directly with explicit times, so every boundary is deterministic.
#include "flowengine/input_group.h"

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <limits>
#include <memory>
#include <optional>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "internal/input_group.h"
#include "internal/input_group_config.h"

namespace {

using fe::InputGroupConfig;
using fe::MatchReason;
using fe::MissingPolicy;
using fe::PacketField;
using fe::PortRole;
using fe::detail::InputGroupRuntime;
using fe::detail::MatchBundle;
using fe::detail::PollResult;

constexpr std::int64_t kMs = 1'000'000;

fe::NodeDescriptor node_with(const std::vector<std::string>& inputs,
                             const std::vector<std::string>& outputs = {}) {
  fe::NodeDescriptor descriptor;
  descriptor.type_id = "t.matcher";
  for (const std::string& id : inputs) {
    descriptor.inputs.push_back(fe::PortDescriptor::of(id));
  }
  for (const std::string& id : outputs) {
    descriptor.outputs.push_back(fe::PortDescriptor::of(id));
  }
  return descriptor;
}

// A packet identified by packet_id, with optional event time.
fe::Packet packet(std::uint64_t id, std::int64_t time = 0) {
  fe::Packet result;
  result.header().packet_id = id;
  result.header().event_time_ns = time;
  return result;
}

fe::Packet keyed(std::uint64_t id, std::int64_t key, std::int64_t time = 0) {
  fe::Packet result = packet(id, time);
  REQUIRE(result.metadata().set_int("frame_id", key).ok());
  return result;
}

fe::Packet with_epoch(fe::Packet result, std::uint64_t epoch) {
  result.header().config_epoch = epoch;
  return result;
}

fe::Packet barrier(std::uint64_t id, std::uint64_t barrier_id) {
  fe::Packet result = packet(id);
  result.header().flags = fe::PacketFlags::Barrier;
  result.header().sequence = barrier_id;
  return result;
}

fe::Packet sized(std::uint64_t id, const fe::BufferPool& pool, std::size_t bytes) {
  fe::Packet result = packet(id);
  fe::Result<fe::WritableLease> lease = pool.acquire(bytes);
  REQUIRE(lease.ok());
  REQUIRE(result.add_payload(fe::BufferView(std::move(lease).value().publish())).ok());
  return result;
}

fe::BufferPool make_pool() {
  fe::BufferPoolOptions options;
  options.name = "matcher_test";
  options.size_classes.push_back({1024, 64, 0});
  fe::Result<fe::BufferPool> pool = fe::BufferPool::create(std::move(options));
  REQUIRE(pool.ok());
  return std::move(pool).value();
}

// One group over `ports` of a node with those inputs (and `outputs`).
class Harness {
 public:
  Harness(std::vector<std::string> ports, InputGroupConfig config,
          const std::vector<std::string>& outputs = {})
      : ports_(std::move(ports)), descriptor_(node_with(ports_, outputs)) {
    const fe::Status valid =
        fe::detail::validate_group_config(descriptor_, nullptr, ports_, config);
    INFO(valid.to_string());
    REQUIRE(valid.ok());
    fe::Result<std::unique_ptr<InputGroupRuntime>> group = InputGroupRuntime::create(
        descriptor_, 0, fe::InputGroupSpec{"g", ports_, std::move(config)});
    REQUIRE(group.ok());
    group_ = std::move(group).value();
  }

  InputGroupRuntime& group() { return *group_; }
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

  bool wants(const std::string& port) const { return group_->wants(local(port)); }

  bool must_wait(const std::string& port, const fe::Packet& data) const {
    return group_->must_wait(local(port), data, bytes(data));
  }

  // Admits `data` as the ingestion step would (the port must want packets).
  fe::Status feed(const std::string& port, fe::Packet data) {
    REQUIRE(wants(port));
    const std::size_t size = bytes(data);
    return group_->admit(local(port), std::make_shared<const fe::Packet>(std::move(data)), size,
                         now, side);
  }
  void push(const std::string& port, fe::Packet data) {
    const fe::Status status = feed(port, std::move(data));
    INFO(status.to_string());
    REQUIRE(status.ok());
  }

  // Polls until a bundle forms or nothing changes.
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
  // The error of a poll that must fail.
  fe::Status poll_error() {
    for (;;) {
      MatchBundle out;
      fe::Result<PollResult> result = group_->poll(now, out);
      if (!result.ok()) {
        return result.status();
      }
      if (*result != PollResult::Progress) {
        return fe::Status();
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
  static std::size_t bytes(const fe::Packet& data) {
    std::size_t total = 0;
    for (std::size_t i = 0; i < data.payload_count(); ++i) {
      total += data.payload(i).length();
    }
    return total;
  }

  std::vector<std::string> ports_;
  fe::NodeDescriptor descriptor_;
  std::unique_ptr<InputGroupRuntime> group_;
};

// Packet IDs delivered on node input `port`.
std::vector<std::uint64_t> ids(const MatchBundle& bundle, std::size_t port) {
  std::vector<std::uint64_t> result;
  for (const fe::PacketRef& data : bundle.inputs[port]) {
    result.push_back(data->header().packet_id);
  }
  return result;
}

using Ids = std::vector<std::uint64_t>;

InputGroupConfig with_roles(InputGroupConfig config,
                            const std::vector<std::pair<std::string, PortRole>>& roles) {
  for (const auto& [port, role] : roles) {
    config.roles.push_back(fe::PortRoleBinding{port, role});
  }
  return config;
}

}  // namespace

// ---- ZipByOrder / implicit group ----

TEST_CASE("ZipByOrder pairs ports in arrival order and waits for Required ports") {
  Harness h({"a", "b", "o"},
            with_roles(InputGroupConfig::zip_by_order(), {{"o", PortRole::Optional}}));
  h.push("a", packet(1));
  CHECK_FALSE(h.wants("a"));  // one head per port
  CHECK_FALSE(h.poll().has_value());
  h.push("o", packet(3));
  h.push("b", packet(2));
  const std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(ids(*bundle, 0) == Ids{1});
  CHECK(ids(*bundle, 1) == Ids{2});
  CHECK(ids(*bundle, 2) == Ids{3});
  CHECK(bundle->info.reason == MatchReason::Complete);
  CHECK(bundle->info.trigger_port == 1);  // b completed the bundle
  CHECK(bundle->info.group_id == "g");

  SUBCASE("an optional port contributes only when it has a packet") {
    h.push("a", packet(4));
    h.push("b", packet(5));
    const std::optional<MatchBundle> next = h.poll();
    REQUIRE(next.has_value());
    CHECK(next->inputs[2].empty());
    CHECK_FALSE(next->info.partial);
  }
}

TEST_CASE("the implicit group reproduces the A2 input rule") {
  fe::NodeDescriptor descriptor = node_with({"r", "o"});
  descriptor.inputs[1].required = false;
  const fe::InputGroupSpec spec = fe::detail::implicit_input_group(descriptor);
  CHECK(spec.id == fe::kDefaultInputGroup);
  CHECK(spec.config.matcher == fe::MatcherKind::ZipByOrder);
  CHECK(spec.config.role_of("r") == PortRole::Required);
  CHECK(spec.config.role_of("o") == PortRole::Optional);
  CHECK(spec.config.max_bytes == 0);
  CHECK(fe::detail::validate_group_config(descriptor, nullptr, spec.ports, spec.config).ok());

  fe::NodeDescriptor all_optional = node_with({"x", "y"});
  all_optional.inputs[0].required = false;
  all_optional.inputs[1].required = false;
  const fe::InputGroupSpec optional_spec = fe::detail::implicit_input_group(all_optional);
  Harness h({"x", "y"}, optional_spec.config);
  h.push("y", packet(1));
  const std::optional<MatchBundle> bundle = h.poll();  // fires on any port
  REQUIRE(bundle.has_value());
  CHECK(ids(*bundle, 1) == Ids{1});
  CHECK(bundle->inputs[0].empty());
}

TEST_CASE("ZipByOrder resolves incomplete heads by timeout, epoch change and end of input") {
  SUBCASE("timeout with EmitPartial") {
    InputGroupConfig config = InputGroupConfig::zip_by_order();
    config.missing = MissingPolicy::EmitPartial;
    config.timeout_ns = 10 * kMs;
    Harness h({"a", "b"}, config);
    h.push("a", packet(1));
    CHECK(h.group().next_deadline() == 10 * kMs);
    h.now = 10 * kMs - 1;
    CHECK_FALSE(h.poll().has_value());
    h.now = 10 * kMs;  // the boundary itself times out
    const std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(bundle->info.reason == MatchReason::Timeout);
    CHECK(bundle->info.partial);
    CHECK(ids(*bundle, 0) == Ids{1});
    CHECK(h.metrics().timeouts == 1);
    CHECK(h.metrics().partial == 1);
  }
  SUBCASE("heads of an older epoch are dropped when the other port moved on") {
    InputGroupConfig config = InputGroupConfig::zip_by_order();
    config.missing = MissingPolicy::DropIncomplete;
    Harness h({"a", "b"}, config);
    h.push("a", with_epoch(packet(1), 1));
    h.push("b", with_epoch(packet(2), 2));
    CHECK_FALSE(h.poll().has_value());  // a's epoch-1 head is dropped
    CHECK(h.metrics().incomplete == 1);
    CHECK(h.metrics().dropped == 1);
    h.push("a", with_epoch(packet(3), 2));
    const std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(ids(*bundle, 0) == Ids{3});
    CHECK(ids(*bundle, 1) == Ids{2});
  }
  SUBCASE("end of input: Wait leaves the packets, EmitPartial delivers them") {
    Harness wait({"a", "b"}, InputGroupConfig::zip_by_order());
    wait.push("a", packet(1));
    wait.group().close();
    CHECK_FALSE(wait.poll().has_value());
    CHECK(wait.group().buffered_packets() == 1);
    CHECK(wait.group().clear() == 1);

    InputGroupConfig config = InputGroupConfig::zip_by_order();
    config.missing = MissingPolicy::EmitPartial;
    Harness partial({"a", "b"}, config);
    partial.push("a", packet(1));
    partial.group().close();
    const std::optional<MatchBundle> bundle = partial.poll();
    REQUIRE(bundle.has_value());
    CHECK(bundle->info.reason == MatchReason::EndOfInput);
    CHECK(bundle->info.partial);
  }
}

// ---- AnyInput ----

TEST_CASE("AnyInput fires per packet in arrival order and reports the trigger port") {
  Harness h({"a", "b"}, InputGroupConfig::any_input());
  h.push("b", packet(1));
  h.push("a", packet(2));
  const std::vector<MatchBundle> bundles = h.drain();
  REQUIRE(bundles.size() == 2);
  CHECK(bundles[0].info.trigger_port == 1);
  CHECK(ids(bundles[0], 1) == Ids{1});
  CHECK(bundles[0].inputs[0].empty());
  CHECK_FALSE(bundles[0].info.partial);
  CHECK(bundles[1].info.trigger_port == 0);
}

TEST_CASE("a capacity-1 group buffer still makes progress") {
  InputGroupConfig config = InputGroupConfig::any_input();
  config.max_packets = 1;
  Harness h({"a"}, config);
  for (std::uint64_t i = 0; i < 5; ++i) {
    h.push("a", packet(i));
    const std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(ids(*bundle, 0) == Ids{i});
  }
  CHECK(h.metrics().peak_packets == 1);
}

// ---- ExactKey ----

TEST_CASE("ExactKey matches out-of-order keys by exact typed value") {
  Harness h({"left", "right"}, InputGroupConfig::exact_key({PacketField::metadata("frame_id")}));
  for (std::int64_t key = 0; key < 4; ++key) {
    h.push("left", keyed(static_cast<std::uint64_t>(10 + key), key));
  }
  CHECK_FALSE(h.poll().has_value());
  h.push("right", keyed(23, 3));
  h.push("right", keyed(21, 1));
  std::vector<MatchBundle> bundles = h.drain();
  REQUIRE(bundles.size() == 2);
  // Keys are matched in the order of their oldest packet: key 1 (left 11) before key 3.
  CHECK(ids(bundles[0], 0) == Ids{11});
  CHECK(ids(bundles[0], 1) == Ids{21});
  CHECK(ids(bundles[1], 0) == Ids{13});
  CHECK(bundles[1].info.trigger_port == 1);
  CHECK(bundles[0].info.key != bundles[1].info.key);

  SUBCASE("values of different types never match") {
    fe::Packet text = packet(30);
    REQUIRE(text.metadata().set_string("frame_id", "0").ok());
    h.push("right", std::move(text));
    CHECK_FALSE(h.poll().has_value());
    h.push("right", keyed(31, 0));
    const std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(ids(*bundle, 1) == Ids{31});
  }
}

TEST_CASE("ExactKey with several key fields") {
  Harness h({"a", "b"}, InputGroupConfig::exact_key(
                            {PacketField::metadata("frame_id"), PacketField::stream_key()}));
  fe::Packet a = keyed(1, 7);
  a.header().stream_key = 1;
  fe::Packet b_other = keyed(2, 7);
  b_other.header().stream_key = 2;
  fe::Packet b_same = keyed(3, 7);
  b_same.header().stream_key = 1;
  h.push("a", std::move(a));
  h.push("b", std::move(b_other));
  CHECK_FALSE(h.poll().has_value());
  h.push("b", std::move(b_same));
  const std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(ids(*bundle, 1) == Ids{3});
}

TEST_CASE("ExactKey duplicate policies") {
  const auto make = [](fe::DuplicatePolicy policy) {
    InputGroupConfig config = InputGroupConfig::exact_key({PacketField::metadata("frame_id")});
    config.duplicate = policy;
    return config;
  };
  SUBCASE("KeepAll matches duplicates in arrival order") {
    Harness h({"a", "b"}, make(fe::DuplicatePolicy::KeepAll));
    h.push("a", keyed(1, 5));
    h.push("a", keyed(2, 5));
    h.push("b", keyed(3, 5));
    h.push("b", keyed(4, 5));
    const std::vector<MatchBundle> bundles = h.drain();
    REQUIRE(bundles.size() == 2);
    CHECK(ids(bundles[0], 0) == Ids{1});
    CHECK(ids(bundles[1], 0) == Ids{2});
    CHECK(h.metrics().duplicates == 2);
  }
  SUBCASE("KeepFirst drops the arriving duplicate") {
    Harness h({"a", "b"}, make(fe::DuplicatePolicy::KeepFirst));
    h.push("a", keyed(1, 5));
    h.push("a", keyed(2, 5));
    h.push("b", keyed(3, 5));
    const std::vector<MatchBundle> bundles = h.drain();
    REQUIRE(bundles.size() == 1);
    CHECK(ids(bundles[0], 0) == Ids{1});
    CHECK(h.metrics().dropped == 1);
  }
  SUBCASE("KeepLast replaces the buffered duplicate") {
    Harness h({"a", "b"}, make(fe::DuplicatePolicy::KeepLast));
    h.push("a", keyed(1, 5));
    h.push("a", keyed(2, 5));
    h.push("b", keyed(3, 5));
    const std::vector<MatchBundle> bundles = h.drain();
    REQUIRE(bundles.size() == 1);
    CHECK(ids(bundles[0], 0) == Ids{2});
  }
  SUBCASE("Fail fails with AlreadyExists") {
    Harness h({"a", "b"}, make(fe::DuplicatePolicy::Fail));
    h.push("a", keyed(1, 5));
    const fe::Status status = h.feed("a", keyed(2, 5));
    CHECK(status.code() == fe::StatusCode::AlreadyExists);
    CHECK(status.message().find("duplicate packet on port 'a'") != std::string::npos);
  }
}

TEST_CASE("ExactKey isolates epochs") {
  InputGroupConfig config = InputGroupConfig::exact_key({PacketField::metadata("frame_id")});
  config.missing = MissingPolicy::DropIncomplete;
  Harness h({"a", "b"}, config);
  h.push("a", with_epoch(keyed(1, 5), 1));
  h.push("b", with_epoch(keyed(2, 5), 2));
  // Same key, different Config Epoch: no match; b has moved on to epoch 2, so a's epoch-1
  // key can never complete and is dropped.
  CHECK_FALSE(h.poll().has_value());
  CHECK(h.metrics().incomplete == 1);
  h.push("a", with_epoch(keyed(3, 5), 2));
  const std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(ids(*bundle, 0) == Ids{3});

  SUBCASE("EpochRule::Ignore matches across epochs") {
    InputGroupConfig ignore = InputGroupConfig::exact_key({PacketField::metadata("frame_id")});
    ignore.epoch_rule = fe::EpochRule::Ignore;
    Harness g({"a", "b"}, ignore);
    g.push("a", with_epoch(keyed(1, 5), 1));
    g.push("b", with_epoch(keyed(2, 5), 2));
    CHECK(g.poll().has_value());
  }
}

TEST_CASE("ExactKey resolves incomplete keys") {
  SUBCASE("timeout with FailRun fails with DeadlineExceeded") {
    InputGroupConfig config = InputGroupConfig::exact_key({PacketField::metadata("frame_id")});
    config.missing = MissingPolicy::FailRun;
    config.timeout_ns = 5 * kMs;
    Harness h({"left", "right"}, config);
    h.push("left", keyed(1, 9));
    CHECK(h.poll_error().ok());
    h.now = 5 * kMs;
    const fe::Status status = h.poll_error();
    CHECK(status.code() == fe::StatusCode::DeadlineExceeded);
    CHECK(status.message() ==
          "input group 'g' (ExactKey): incomplete match (missing Required port(s) 'right') "
          "resolved by Timeout; missing policy FailRun");
  }
  SUBCASE("watermark with UseDefault fills the missing port") {
    InputGroupConfig config = InputGroupConfig::exact_key({PacketField::metadata("frame_id")});
    config.watermark = fe::WatermarkSource::EventTime;
    config.missing = MissingPolicy::UseDefault;
    config.defaults.push_back(fe::DefaultInput{"left", packet(100)});
    config.defaults.push_back(fe::DefaultInput{"right", packet(200)});
    Harness h({"left", "right"}, config);
    h.push("left", keyed(1, 1, 10));
    h.push("right", keyed(2, 2, 10));  // right's watermark is 10, not past key 1 yet
    CHECK_FALSE(h.poll().has_value());
    h.push("right", keyed(3, 3, 11));  // now right is past t=10: key 1 can no longer complete
    std::vector<MatchBundle> bundles = h.drain();
    REQUIRE(bundles.size() >= 1);
    CHECK(bundles[0].info.reason == MatchReason::Watermark);
    CHECK(bundles[0].info.defaulted);
    CHECK(ids(bundles[0], 0) == Ids{1});
    CHECK(ids(bundles[0], 1) == Ids{200});
    CHECK(h.metrics().defaulted >= 1);
  }
  SUBCASE("a packet without the key field fails with InvalidArgument") {
    Harness h({"a", "b"}, InputGroupConfig::exact_key({PacketField::metadata("frame_id")}));
    const fe::Status status = h.feed("a", packet(1));
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
    CHECK(status.message().find("metadata 'frame_id' is missing") != std::string::npos);
  }
}

// ---- Late packets ----

TEST_CASE("late packets: out-of-order tolerance and late policies") {
  InputGroupConfig config = InputGroupConfig::exact_key({PacketField::metadata("frame_id")});
  config.watermark = fe::WatermarkSource::EventTime;
  config.max_out_of_order_ns = 5;
  SUBCASE("within max_out_of_order, and exactly at the watermark, is not late") {
    Harness h({"a", "b"}, config);
    h.push("a", keyed(1, 1, 100));
    h.push("a", keyed(2, 2, 96));
    h.push("a", keyed(3, 3, 95));  // watermark 95: not late (late means time < watermark)
    CHECK(h.metrics().late == 0);
    h.push("a", keyed(4, 4, 94));
    CHECK(h.metrics().late == 1);
    CHECK(h.metrics().dropped == 1);
  }
  SUBCASE("SideOutput forwards the packet to the late output port") {
    config.late = fe::LatePolicy::SideOutput;
    config.late_output_port = "late";
    Harness h({"a", "b"}, config, {"out", "late"});
    h.push("a", keyed(1, 1, 100));
    h.push("a", keyed(2, 2, 10));
    REQUIRE(h.side.size() == 1);
    CHECK(h.side[0].port == 1);
    CHECK(h.side[0].packet->header().packet_id == 2);
    CHECK(h.metrics().dropped == 0);
  }
  SUBCASE("Fail fails with OutOfRange") {
    config.late = fe::LatePolicy::Fail;
    Harness h({"a", "b"}, config);
    h.push("a", keyed(1, 1, 100));
    const fe::Status status = h.feed("a", keyed(2, 2, 10));
    CHECK(status.code() == fe::StatusCode::OutOfRange);
    CHECK(status.message().find("late packet on port 'a' (time 10, watermark 95)") !=
          std::string::npos);
  }
}

// ---- NearestTimestamp ----

TEST_CASE("NearestTimestamp picks the nearest candidate within an inclusive tolerance") {
  Harness h({"cam", "imu"}, InputGroupConfig::nearest_timestamp("cam", 5));
  h.push("cam", packet(1, 100));
  h.push("imu", packet(10, 90));
  h.push("imu", packet(11, 98));
  CHECK_FALSE(h.poll().has_value());  // a nearer packet may still come (watermark 98 < 102)
  h.push("imu", packet(12, 103));
  std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(ids(*bundle, 0) == Ids{1});
  CHECK(ids(*bundle, 1) == Ids{11});
  CHECK(bundle->info.trigger_port == 0);
  CHECK(bundle->info.time_ns == 100);
  // imu@90 can never match a later camera frame (>= 100 - 5): dropped as unmatched.
  CHECK(h.metrics().dropped == 1);

  SUBCASE("distance equal to the tolerance matches; one more does not") {
    h.push("cam", packet(2, 108));  // imu@103 is exactly 5 away
    h.push("imu", packet(13, 120));
    bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(ids(*bundle, 1) == Ids{12});

    h.push("cam", packet(3, 126));  // imu@120 is 6 away: decided, nothing in tolerance
    h.push("imu", packet(14, 140));
    CHECK_FALSE(h.poll().has_value());  // Wait: impossible match is dropped
    CHECK(h.metrics().incomplete == 1);
  }
  SUBCASE("ties go to the earlier candidate") {
    h.push("cam", packet(2, 200));
    h.push("imu", packet(20, 197));
    h.push("imu", packet(21, 203));
    bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(ids(*bundle, 1) == Ids{20});
  }
}

TEST_CASE("NearestTimestamp reuse, optional ports and timeouts") {
  SUBCASE("allow_reuse lets one candidate serve several primary packets") {
    InputGroupConfig config = InputGroupConfig::nearest_timestamp("cam", 10);
    config.allow_reuse = true;
    Harness h({"cam", "imu"}, config);
    h.push("imu", packet(10, 100));
    h.push("imu", packet(11, 150));
    h.push("cam", packet(1, 101));
    std::optional<MatchBundle> first = h.poll();
    REQUIRE(first.has_value());
    h.push("cam", packet(2, 104));
    std::optional<MatchBundle> second = h.poll();
    REQUIRE(second.has_value());
    CHECK(ids(*first, 1) == Ids{10});
    CHECK(ids(*second, 1) == Ids{10});
  }
  SUBCASE("without reuse a candidate is consumed") {
    Harness h({"cam", "imu"}, InputGroupConfig::nearest_timestamp("cam", 10));
    h.push("imu", packet(10, 100));
    h.push("imu", packet(11, 150));
    h.push("cam", packet(1, 101));
    REQUIRE(h.poll().has_value());
    h.push("cam", packet(2, 104));
    CHECK_FALSE(h.poll().has_value());  // nothing left within tolerance: dropped (Wait)
  }
  SUBCASE("an Optional port is not waited for") {
    InputGroupConfig config = InputGroupConfig::nearest_timestamp("cam", 10);
    config.roles.push_back(fe::PortRoleBinding{"aux", PortRole::Optional});
    Harness h({"cam", "imu", "aux"}, config);
    h.push("cam", packet(1, 100));
    h.push("imu", packet(10, 100));
    h.push("imu", packet(11, 200));
    const std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(bundle->inputs[2].empty());
  }
  SUBCASE("a timeout decides with the candidates at hand") {
    InputGroupConfig config = InputGroupConfig::nearest_timestamp("cam", 10);
    config.timeout_ns = kMs;
    config.missing = MissingPolicy::DropIncomplete;
    Harness h({"cam", "imu"}, config);
    h.push("cam", packet(1, 100));
    h.push("imu", packet(10, 97));
    CHECK_FALSE(h.poll().has_value());
    h.now = kMs;
    const std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(bundle->info.reason == MatchReason::Timeout);
    CHECK_FALSE(bundle->info.partial);
    CHECK(ids(*bundle, 1) == Ids{10});
    CHECK(h.metrics().timeouts == 1);  // forced by the timeout, though complete
    CHECK(h.metrics().incomplete == 0);
  }
  SUBCASE("an explicit watermark (A4 hook) decides without more data") {
    Harness h({"cam", "imu"}, InputGroupConfig::nearest_timestamp("cam", 10));
    h.push("cam", packet(1, 100));
    h.push("imu", packet(10, 97));
    CHECK_FALSE(h.poll().has_value());
    h.group().advance_watermark(h.local("imu"), 103);
    const std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(ids(*bundle, 1) == Ids{10});
  }
  SUBCASE("closing a port (A4 End-of-Stream hook) decides as well") {
    InputGroupConfig config = InputGroupConfig::nearest_timestamp("cam", 10);
    config.missing = MissingPolicy::EmitPartial;
    Harness h({"cam", "imu"}, config);
    h.push("cam", packet(1, 100));
    CHECK_FALSE(h.poll().has_value());
    h.group().close_port(h.local("imu"));
    const std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(bundle->info.reason == MatchReason::EndOfInput);
    CHECK(bundle->info.partial);
  }
}

// ---- LatestValue / LatestBefore ----

TEST_CASE("LatestValue reuses the latest value") {
  Harness h({"frame", "state"}, InputGroupConfig::latest_value("frame"));
  h.push("frame", packet(1));
  CHECK_FALSE(h.poll().has_value());  // Wait for a first value
  h.push("state", packet(10));
  h.push("state", packet(11));
  std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(ids(*bundle, 1) == Ids{11});
  h.push("frame", packet(2));
  bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(ids(*bundle, 1) == Ids{11});  // reused
  CHECK(h.metrics().dropped == 1);    // state 10 was superseded before any use

  SUBCASE("a value of another epoch is not used") {
    h.push("frame", with_epoch(packet(3), 1));
    CHECK_FALSE(h.poll().has_value());
  }
}

TEST_CASE("LatestValue with EmitPartial and no timeout resolves at once") {
  InputGroupConfig config = InputGroupConfig::latest_value("frame");
  config.missing = MissingPolicy::EmitPartial;
  Harness h({"frame", "state"}, config);
  h.push("frame", packet(1));
  const std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(bundle->info.partial);
  CHECK(bundle->info.reason == MatchReason::Timeout);
}

TEST_CASE("LatestBefore picks the latest value at or before the primary time") {
  Harness h({"frame", "calib"}, InputGroupConfig::latest_before("frame"));
  h.push("calib", packet(10, 0));
  h.push("calib", packet(11, 50));
  h.push("frame", packet(1, 40));
  std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(ids(*bundle, 1) == Ids{10});

  h.push("frame", packet(2, 50));     // inclusive: calib@50 qualifies
  CHECK_FALSE(h.poll().has_value());  // but calib's watermark (50) is not past 50 yet
  h.push("calib", packet(12, 60));
  bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(ids(*bundle, 1) == Ids{11});

  SUBCASE("end of input decides with the values at hand") {
    h.push("frame", packet(3, 70));
    CHECK_FALSE(h.poll().has_value());
    h.group().close();
    bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(ids(*bundle, 1) == Ids{12});
  }
}

TEST_CASE("Side inputs attach the latest value and may cross epochs") {
  InputGroupConfig config = InputGroupConfig::any_input();
  config.epoch_rule = fe::EpochRule::SameConfigEpoch;
  config.roles.push_back(fe::PortRoleBinding{"calib", PortRole::Side});
  Harness h({"data", "calib"}, config);
  h.push("data", with_epoch(packet(1), 2));
  std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(bundle->inputs[1].empty());  // side inputs are never waited for
  h.push("calib", with_epoch(packet(10), 1));
  h.push("data", with_epoch(packet(2), 2));
  bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(ids(*bundle, 1) == Ids{10});  // an older epoch is allowed for a side input
  h.push("calib", with_epoch(packet(11), 3));
  h.push("data", with_epoch(packet(3), 2));
  bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(bundle->inputs[1].empty());  // never a newer epoch (10 was superseded)

  SUBCASE("without crossing, only the same epoch") {
    InputGroupConfig strict = config;
    strict.side_inputs_cross_epoch = false;
    Harness g({"data", "calib"}, strict);
    g.push("calib", with_epoch(packet(10), 1));
    g.push("data", with_epoch(packet(1), 2));
    bundle = g.poll();
    REQUIRE(bundle.has_value());
    CHECK(bundle->inputs[1].empty());
  }
}

TEST_CASE("Event ports fire their own activation") {
  InputGroupConfig config = InputGroupConfig::exact_key({PacketField::metadata("frame_id")});
  config.roles.push_back(fe::PortRoleBinding{"cmd", PortRole::Event});
  Harness h({"a", "b", "cmd"}, config);
  h.push("a", keyed(1, 1));
  h.push("cmd", packet(9));
  const std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(bundle->info.reason == MatchReason::Event);
  CHECK(bundle->info.trigger_port == 2);
  CHECK(ids(*bundle, 2) == Ids{9});
  CHECK(bundle->inputs[0].empty());
  CHECK_FALSE(bundle->info.partial);
}

// ---- WindowJoin ----

TEST_CASE("WindowJoin tumbling windows are half-open and close on the watermark") {
  fe::WindowSpec window;
  window.size_ns = 10;
  Harness h({"a", "b"}, InputGroupConfig::window_join(window));
  h.push("a", packet(1, 0));
  h.push("b", packet(2, 5));
  h.push("a", packet(3, 9));
  h.push("a", packet(4, 10));         // belongs to [10, 20)
  CHECK_FALSE(h.poll().has_value());  // b's watermark is 5
  h.push("b", packet(5, 12));
  std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(ids(*bundle, 0) == Ids{1, 3});
  CHECK(ids(*bundle, 1) == Ids{2});
  CHECK(bundle->info.window_start_ns == 0);
  CHECK(bundle->info.window_end_ns == 10);
  CHECK(bundle->info.trigger_port == fe::NodeDescriptor::kNoPort);
  CHECK(bundle->info.reason == MatchReason::Complete);

  SUBCASE("a window missing a Required port follows the missing policy") {
    h.push("a", packet(6, 25));
    h.push("b", packet(7, 31));
    h.push("a", packet(8, 36));  // group watermark 31 closes [10, 20) and [20, 30)
    std::vector<MatchBundle> bundles = h.drain();
    REQUIRE(bundles.size() == 2);
    CHECK(ids(bundles[0], 0) == Ids{4});
    CHECK(ids(bundles[0], 1) == Ids{5});
    CHECK(bundles[1].info.window_start_ns == 20);
    CHECK(bundles[1].info.partial);  // window_join defaults to EmitPartial
    CHECK(bundles[1].info.reason == MatchReason::Watermark);
    CHECK(bundles[1].inputs[1].empty());
  }
  SUBCASE("a packet of a fired window is late") {
    InputGroupConfig optional = InputGroupConfig::window_join(window);
    optional.roles.push_back(fe::PortRoleBinding{"o", PortRole::Optional});
    Harness g({"a", "o"}, optional);
    g.push("a", packet(1, 3));
    g.push("a", packet(2, 15));  // a's watermark 15 closes [0, 10)
    REQUIRE(g.poll().has_value());
    g.push("o", packet(3, 8));  // o has no watermark, but [0, 10) already fired
    CHECK(g.metrics().late == 1);
  }
}

TEST_CASE("WindowJoin sliding windows share packets") {
  fe::WindowSpec window;
  window.kind = fe::WindowKind::Sliding;
  window.size_ns = 10;
  window.slide_ns = 5;
  Harness h({"a"}, InputGroupConfig::window_join(window));
  h.push("a", packet(1, 7));
  h.push("a", packet(2, 30));
  const std::vector<MatchBundle> bundles = h.drain();
  // t=7 is in [0, 10) and [5, 15).
  REQUIRE(bundles.size() == 2);
  CHECK(bundles[0].info.window_start_ns == 0);
  CHECK(bundles[1].info.window_start_ns == 5);
  CHECK(ids(bundles[0], 0) == Ids{1});
  CHECK(ids(bundles[1], 0) == Ids{1});
  CHECK(h.group().buffered_packets() == 1);  // only t=30 is left
}

TEST_CASE("WindowJoin session windows split at a gap of at least gap_ns") {
  fe::WindowSpec window;
  window.kind = fe::WindowKind::Session;
  window.gap_ns = 10;
  Harness h({"a"}, InputGroupConfig::window_join(window));
  h.push("a", packet(1, 0));
  h.push("a", packet(2, 5));
  h.push("a", packet(3, 14));  // gap 9: same session
  h.push("a", packet(4, 24));  // gap 10: new session
  h.push("a", packet(5, 40));
  const std::vector<MatchBundle> bundles = h.drain();
  REQUIRE(bundles.size() == 2);
  CHECK(ids(bundles[0], 0) == Ids{1, 2, 3});
  CHECK(bundles[0].info.window_start_ns == 0);
  CHECK(bundles[0].info.window_end_ns == 24);
  CHECK(ids(bundles[1], 0) == Ids{4});
}

TEST_CASE("WindowJoin count trigger and timeout") {
  SUBCASE("OnCount fires every trigger_count packets") {
    fe::WindowSpec window;
    window.size_ns = 100;
    window.trigger = fe::WindowTrigger::OnCount;
    window.trigger_count = 2;
    Harness h({"a"}, InputGroupConfig::window_join(window));
    h.push("a", packet(1, 1));
    CHECK_FALSE(h.poll().has_value());
    h.push("a", packet(2, 2));
    h.push("a", packet(3, 3));
    std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(ids(*bundle, 0) == Ids{1, 2});
    h.group().close();
    bundle = h.poll();  // the remainder fires when the window closes
    REQUIRE(bundle.has_value());
    CHECK(ids(*bundle, 0) == Ids{3});
  }
  SUBCASE("a timeout fires a window before the watermark reaches it") {
    fe::WindowSpec window;
    window.size_ns = 100;
    InputGroupConfig config = InputGroupConfig::window_join(window);
    config.timeout_ns = kMs;
    Harness h({"a"}, config);
    h.push("a", packet(1, 1));
    CHECK(h.group().next_deadline() == kMs);
    h.now = kMs;
    const std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(bundle->info.reason == MatchReason::Timeout);
  }
}

TEST_CASE("WindowJoin ReopenWindow is restricted to the allowed lateness") {
  fe::WindowSpec window;
  window.size_ns = 10;
  window.allowed_lateness_ns = 5;
  InputGroupConfig config = InputGroupConfig::window_join(window);
  config.late = fe::LatePolicy::ReopenWindow;
  Harness h({"a"}, config);
  h.push("a", packet(1, 2));
  h.push("a", packet(2, 10));
  REQUIRE(h.poll().has_value());  // [0, 10) fired
  h.push("a", packet(3, 7));      // late, within 5 of the watermark 10: reopens [0, 10)
  const std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(bundle->info.reason == MatchReason::Late);
  CHECK(bundle->info.window_start_ns == 0);
  CHECK(bundle->info.window_end_ns == 10);
  CHECK(ids(*bundle, 0) == Ids{3});
  h.push("a", packet(4, 4));  // more than 5 behind: dropped
  CHECK_FALSE(h.poll().has_value());
  CHECK(h.metrics().late == 2);
  CHECK(h.metrics().dropped == 1);
}

// ---- BarrierAll ----

TEST_CASE("BarrierAll aligns barriers and passes data through") {
  Harness h({"a", "b"}, InputGroupConfig::barrier_all());
  h.push("a", packet(1));
  std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(bundle->info.reason == MatchReason::Passthrough);
  CHECK(bundle->info.trigger_port == 0);

  h.push("a", barrier(2, 7));
  CHECK_FALSE(h.poll().has_value());
  CHECK_FALSE(h.wants("a"));  // a is blocked until the barrier is aligned
  h.push("b", packet(3));
  bundle = h.poll();  // b's data before its barrier still flows
  REQUIRE(bundle.has_value());
  CHECK(ids(*bundle, 1) == Ids{3});
  h.push("b", barrier(4, 7));
  bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(bundle->info.reason == MatchReason::Complete);
  CHECK(bundle->info.barrier_id == 7);
  CHECK(ids(*bundle, 0) == Ids{2});
  CHECK(ids(*bundle, 1) == Ids{4});
  CHECK(h.wants("a"));

  SUBCASE("a barrier id at or below the last aligned one is late") {
    h.push("a", barrier(5, 7));
    CHECK(h.metrics().late == 1);
  }
  SUBCASE("a higher id while aligning makes the alignment incomplete") {
    h.push("a", barrier(5, 8));
    CHECK_FALSE(h.poll().has_value());
    h.push("b", barrier(6, 9));         // b skipped 8
    CHECK_FALSE(h.poll().has_value());  // Wait: the impossible alignment is dropped
    CHECK(h.metrics().incomplete == 1);
    CHECK(h.wants("a"));        // a's barrier 8 was dropped
    CHECK_FALSE(h.wants("b"));  // b holds barrier 9 and aligns on it
  }
}

TEST_CASE("BarrierAll timeout") {
  InputGroupConfig config = InputGroupConfig::barrier_all();
  config.timeout_ns = kMs;
  config.missing = MissingPolicy::EmitPartial;
  Harness h({"a", "b"}, config);
  h.push("a", barrier(1, 3));
  CHECK_FALSE(h.poll().has_value());
  h.now = kMs;
  const std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(bundle->info.reason == MatchReason::Timeout);
  CHECK(bundle->info.partial);
  CHECK(bundle->info.barrier_id == 3);
  CHECK(h.wants("a"));
}

// ---- Budgets and overflow ----

TEST_CASE("group buffer budgets and overflow policies") {
  InputGroupConfig config = InputGroupConfig::exact_key({PacketField::metadata("frame_id")});
  config.max_packets = 3;
  SUBCASE("Block keeps the packet in its edge and reserves room for every port") {
    Harness h({"a", "b"}, config);
    h.push("a", keyed(1, 1));
    h.push("a", keyed(2, 2));
    CHECK(h.must_wait("a", keyed(3, 3)));  // the last slot is b's
    CHECK_FALSE(h.must_wait("b", keyed(4, 4)));
  }
  SUBCASE("DropOldest evicts the oldest buffered packet") {
    config.overflow = fe::OverflowPolicy::DropOldest;
    Harness h({"a", "b"}, config);
    h.push("a", keyed(1, 1));
    h.push("a", keyed(2, 2));
    h.push("a", keyed(3, 3));
    h.push("b", keyed(4, 2));
    const std::vector<MatchBundle> bundles = h.drain();
    REQUIRE(bundles.size() == 1);
    CHECK(ids(bundles[0], 0) == Ids{2});
    CHECK(h.metrics().overflows >= 1);
    CHECK(h.metrics().peak_packets <= 3);
  }
  SUBCASE("DropNewest drops the arriving packet") {
    config.overflow = fe::OverflowPolicy::DropNewest;
    Harness h({"a", "b"}, config);
    h.push("a", keyed(1, 1));
    h.push("a", keyed(2, 2));
    h.push("a", keyed(3, 3));
    CHECK(h.group().buffered_packets() == 2);
    CHECK(h.metrics().dropped == 1);
  }
  SUBCASE("Fail fails with ResourceExhausted") {
    config.overflow = fe::OverflowPolicy::Fail;
    Harness h({"a", "b"}, config);
    h.push("a", keyed(1, 1));
    h.push("a", keyed(2, 2));
    const fe::Status status = h.feed("a", keyed(3, 3));
    CHECK(status.code() == fe::StatusCode::ResourceExhausted);
    CHECK(status.message().find("is full") != std::string::npos);
  }
  SUBCASE("bytes: a packet larger than max_bytes can never fit") {
    const fe::BufferPool pool = make_pool();
    InputGroupConfig bytes = InputGroupConfig::any_input();
    bytes.max_bytes = 600;
    Harness h({"a"}, bytes);
    CHECK_FALSE(h.must_wait("a", sized(1, pool, 700)));
    const fe::Status status = h.feed("a", sized(1, pool, 700));
    CHECK(status.code() == fe::StatusCode::ResourceExhausted);
    CHECK(status.message().find("exceeds max_bytes 600") != std::string::npos);
    h.push("a", sized(2, pool, 400));
    CHECK(h.must_wait("a", sized(3, pool, 400)));  // 800 bytes would exceed 600: Block
    CHECK(h.metrics().buffered_bytes == 400);
  }
  SUBCASE("time span") {
    InputGroupConfig span = InputGroupConfig::nearest_timestamp("cam", 1000);
    span.max_time_span_ns = 50;
    Harness h({"cam", "imu"}, span);
    h.push("imu", packet(1, 0));
    h.push("imu", packet(2, 40));
    CHECK(h.must_wait("imu", packet(3, 60)));
    CHECK_FALSE(h.must_wait("imu", packet(4, 50)));
  }
}

// ---- Snapshot / restore (FR-MATCH-025) ----

TEST_CASE("group state snapshot and restore") {
  InputGroupConfig config = InputGroupConfig::exact_key({PacketField::metadata("frame_id")});
  Harness h({"a", "b"}, config);
  h.push("a", keyed(1, 5));
  h.push("a", keyed(2, 6));
  const fe::detail::GroupSnapshot snapshot = h.group().snapshot(0);
  CHECK(snapshot.ports[0].packets.size() == 2);

  Harness restored({"a", "b"}, config);
  REQUIRE(restored.group().restore(snapshot, 0).ok());
  CHECK(restored.group().buffered_packets() == 2);
  restored.push("b", keyed(3, 6));
  const std::optional<MatchBundle> bundle = restored.poll();
  REQUIRE(bundle.has_value());
  CHECK(ids(*bundle, 0) == Ids{2});
  // Shared, not copied: the restored bundle carries the same packet object.
  CHECK(bundle->inputs[0][0].get() == snapshot.ports[0].packets[1].get());

  SUBCASE("barrier alignment state survives") {
    Harness barriers({"a", "b"}, InputGroupConfig::barrier_all());
    barriers.push("a", barrier(1, 4));
    CHECK_FALSE(barriers.poll().has_value());
    const fe::detail::GroupSnapshot aligned = barriers.group().snapshot(0);
    CHECK(aligned.aligning);
    Harness copy({"a", "b"}, InputGroupConfig::barrier_all());
    REQUIRE(copy.group().restore(aligned, 0).ok());
    CHECK_FALSE(copy.wants("a"));
    copy.push("b", barrier(2, 4));
    const std::optional<MatchBundle> done = copy.poll();
    REQUIRE(done.has_value());
    CHECK(done->info.barrier_id == 4);
  }
  SUBCASE("a snapshot of another group is rejected") {
    Harness other({"a", "b"}, InputGroupConfig::any_input());
    CHECK(other.group().restore(snapshot, 0).code() == fe::StatusCode::InvalidArgument);
  }
}

// ---- Configuration validation ----

TEST_CASE("group configuration validation") {
  const fe::NodeDescriptor descriptor = node_with({"a", "b"}, {"out"});
  const std::vector<std::string> ports = {"a", "b"};
  const auto check = [&](const InputGroupConfig& config, const std::string& expected) {
    const fe::Status status = fe::detail::validate_group_config(descriptor, nullptr, ports, config);
    INFO(status.to_string());
    CHECK(status.code() == fe::StatusCode::InvalidArgument);
    CHECK(status.message().find(expected) != std::string::npos);
  };
  InputGroupConfig config = InputGroupConfig::exact_key({PacketField::metadata("k")});
  config.timeout_ns = 1;
  check(config, "timeout_ns needs a missing policy other than Wait");

  check(InputGroupConfig::exact_key({}), "ExactKey needs at least one key field");
  check(InputGroupConfig::nearest_timestamp("", 1), "needs a primary_port");
  check(InputGroupConfig::nearest_timestamp("zzz", 1), "primary_port 'zzz' is not in the group");
  check(InputGroupConfig::nearest_timestamp("a", -1), "tolerance_ns must be >= 0");

  InputGroupConfig optional_primary = InputGroupConfig::latest_value("a");
  optional_primary.roles.push_back(fe::PortRoleBinding{"a", PortRole::Optional});
  check(optional_primary, "primary_port 'a' must be Required");

  InputGroupConfig reopen = InputGroupConfig::any_input();
  reopen.late = fe::LatePolicy::ReopenWindow;
  check(reopen, "ReopenWindow applies to WindowJoin only");

  InputGroupConfig side_output = InputGroupConfig::any_input();
  side_output.late = fe::LatePolicy::SideOutput;
  side_output.late_output_port = "nope";
  check(side_output, "needs late_output_port to name an output port");

  InputGroupConfig reuse = InputGroupConfig::any_input();
  reuse.allow_reuse = true;
  check(reuse, "allow_reuse applies to NearestTimestamp only");

  InputGroupConfig small = InputGroupConfig::any_input();
  small.max_packets = 1;
  check(small, "max_packets 1 must be >= the number of ports in the group (2)");

  InputGroupConfig unbounded = InputGroupConfig::exact_key({PacketField::metadata("k")});
  unbounded.max_bytes = 0;
  check(unbounded, "max_bytes must be >= 1");

  InputGroupConfig defaults = InputGroupConfig::exact_key({PacketField::metadata("k")});
  defaults.missing = MissingPolicy::UseDefault;
  defaults.defaults.push_back(fe::DefaultInput{"a", fe::Packet()});
  check(defaults, "UseDefault needs a default for Required port 'b'");

  fe::WindowSpec sliding;
  sliding.kind = fe::WindowKind::Sliding;
  sliding.size_ns = 10;
  sliding.slide_ns = 20;
  check(InputGroupConfig::window_join(sliding), "window.slide_ns must be in (0, size_ns]");
  sliding.slide_ns = 5;
  sliding.trigger = fe::WindowTrigger::OnCount;
  sliding.trigger_count = 2;
  check(InputGroupConfig::window_join(sliding), "OnCount needs a tumbling window");

  InputGroupConfig only_side = InputGroupConfig::any_input();
  only_side.roles = {{"a", PortRole::Side}, {"b", PortRole::Side}};
  check(only_side, "only Side ports");

  InputGroupConfig bad_field = InputGroupConfig::exact_key({PacketField::metadata("")});
  check(bad_field, "metadata field needs a key");

  // Declared limits (FR-MATCH-002).
  fe::InputGroupDescriptor declared;
  declared.id = "g";
  declared.ports = ports;
  declared.defaults = InputGroupConfig::nearest_timestamp("a", 5);
  declared.matchers = {fe::MatcherKind::NearestTimestamp};
  declared.limits.max_tolerance_ns = 10;
  InputGroupConfig wide = declared.defaults;
  wide.tolerance_ns = 11;
  fe::Status status = fe::detail::validate_group_config(descriptor, &declared, ports, wide);
  CHECK(status.message() == "tolerance_ns 11 ns exceeds the type's limit of 10 ns");
  status = fe::detail::validate_group_config(descriptor, &declared, ports,
                                             InputGroupConfig::any_input());
  CHECK(status.message() == "matcher AnyInput is not supported by the node type for this group");
}

// ---- Regressions found in review ----

TEST_CASE("DropOldest never evicts the barrier a blocked port holds") {
  const fe::BufferPool pool = make_pool();
  InputGroupConfig config = InputGroupConfig::barrier_all();
  config.max_bytes = 10;
  config.overflow = fe::OverflowPolicy::DropOldest;
  Harness h({"a", "b"}, config);
  fe::Packet held = sized(1, pool, 6);
  held.header().flags = fe::PacketFlags::Barrier;
  held.header().sequence = 5;
  h.push("a", std::move(held));
  CHECK_FALSE(h.poll().has_value());
  CHECK_FALSE(h.wants("a"));
  h.push("b", sized(2, pool, 6));  // does not fit; only a's held barrier could be evicted
  CHECK(h.metrics().dropped == 1);
  h.push("b", barrier(3, 5));
  const std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(bundle->info.barrier_id == 5);
  CHECK(ids(*bundle, 0) == Ids{1});
  CHECK(ids(*bundle, 1) == Ids{3});
}

TEST_CASE("without a watermark, values stay bounded as primary packets advance") {
  InputGroupConfig config = InputGroupConfig::latest_before("frame");
  config.watermark = fe::WatermarkSource::None;
  config.missing = MissingPolicy::EmitPartial;
  config.timeout_ns = kMs;
  config.max_packets = 8;
  Harness h({"frame", "calib"}, config);
  for (std::int64_t t = 0; t < 100; ++t) {
    REQUIRE(h.wants("calib"));  // pruning keeps room under Block
    h.push("calib", packet(static_cast<std::uint64_t>(1000 + t), t * 10));
    h.push("frame", packet(static_cast<std::uint64_t>(t), (t * 10) + 5));
    h.now += kMs;  // no watermark: the frame is decided by its timeout
    const std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(ids(*bundle, 1) == Ids{static_cast<std::uint64_t>(1000 + t)});
  }
  CHECK(h.metrics().peak_packets <= 3);
}

TEST_CASE("a reopened late window is not held to the time span of the live buffer") {
  fe::WindowSpec window;
  window.size_ns = 10;
  window.allowed_lateness_ns = 1'000'000;
  InputGroupConfig config = InputGroupConfig::window_join(window);
  config.late = fe::LatePolicy::ReopenWindow;
  config.overflow = fe::OverflowPolicy::Fail;
  config.max_time_span_ns = 50;
  Harness h({"a"}, config);
  h.push("a", packet(1, 1000));
  CHECK_FALSE(h.must_wait("a", packet(2, 5)));
  h.push("a", packet(2, 5));  // late by 995 ns: reopens [0, 10) without failing the span
  const std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(bundle->info.reason == MatchReason::Late);
}

TEST_CASE("WindowJoin keeps the side value at or before a window's start") {
  fe::WindowSpec window;
  window.size_ns = 10;
  InputGroupConfig config = InputGroupConfig::window_join(window);
  config.roles.push_back(fe::PortRoleBinding{"s", PortRole::Side});
  Harness h({"a", "s"}, config);
  h.push("s", packet(8, 8));
  h.push("s", packet(12, 12));
  h.push("a", packet(17, 17));
  CHECK_FALSE(h.poll().has_value());
  h.push("a", packet(25, 25));
  const std::optional<MatchBundle> bundle = h.poll();
  REQUIRE(bundle.has_value());
  CHECK(bundle->info.window_start_ns == 10);
  CHECK(ids(*bundle, 1) == Ids{8});
}

TEST_CASE("extreme timestamps do not overflow") {
  constexpr std::int64_t kMax = std::numeric_limits<std::int64_t>::max();
  constexpr std::int64_t kMin = std::numeric_limits<std::int64_t>::min();
  SUBCASE("tumbling window at the end of time") {
    fe::WindowSpec window;
    window.size_ns = 10;
    Harness h({"a"}, InputGroupConfig::window_join(window));
    h.push("a", packet(1, kMax - 3));
    h.group().close();
    CHECK(h.poll().has_value());
  }
  SUBCASE("sliding window and origin at the limits") {
    fe::WindowSpec window;
    window.kind = fe::WindowKind::Sliding;
    window.size_ns = 10;
    window.slide_ns = 5;
    window.origin_ns = -(std::int64_t{1} << 62U);
    Harness h({"a"}, InputGroupConfig::window_join(window));
    h.push("a", packet(1, kMax));
    h.group().close();
    CHECK(h.poll().has_value());
    window.origin_ns = kMin;
    CHECK(fe::detail::validate_group_config(node_with({"a"}), nullptr, {"a"},
                                            InputGroupConfig::window_join(window))
              .message() == "window.origin_ns must be within +-2^62 ns");
  }
  SUBCASE("session gap across the whole range") {
    fe::WindowSpec window;
    window.kind = fe::WindowKind::Session;
    window.gap_ns = 10;
    Harness h({"a"}, InputGroupConfig::window_join(window));
    h.push("a", packet(1, kMax));
    h.group().close();
    const std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(ids(*bundle, 0) == Ids{1});
  }
  SUBCASE("time span across the whole range") {
    InputGroupConfig config = InputGroupConfig::nearest_timestamp("cam", 0);
    config.watermark = fe::WatermarkSource::None;
    config.max_time_span_ns = 10;
    Harness h({"cam", "imu"}, config);
    h.push("cam", packet(1, kMax));
    CHECK(h.must_wait("imu", packet(2, kMin)));
  }
  SUBCASE("LatestBefore decides a primary at the largest time at the end of input") {
    InputGroupConfig config = InputGroupConfig::latest_before("cam");
    config.missing = MissingPolicy::EmitPartial;
    Harness h({"cam", "imu"}, config);
    h.push("cam", packet(1, kMax));
    h.push("imu", packet(2, 5));
    h.group().close();
    const std::optional<MatchBundle> bundle = h.poll();
    REQUIRE(bundle.has_value());
    CHECK(ids(*bundle, 1) == Ids{2});
  }
}

TEST_CASE("reopened windows stay within the group bounds") {
  fe::WindowSpec window;
  window.size_ns = 10;
  window.allowed_lateness_ns = 1'000'000;
  InputGroupConfig config = InputGroupConfig::window_join(window);
  config.late = fe::LatePolicy::ReopenWindow;
  config.overflow = fe::OverflowPolicy::DropNewest;
  config.max_packets = 4;
  Harness h({"a", "b"}, config);
  h.push("a", packet(1, 100));
  h.push("b", packet(2, 100));
  for (std::uint64_t i = 0; i < 50; ++i) {
    h.push("a", packet(10 + i, 5));
  }
  CHECK(h.group().buffered_packets() <= 4);
  CHECK(h.metrics().peak_packets <= 4);
  CHECK(h.metrics().late == 50);
  CHECK(h.metrics().dropped >= 48);
}

TEST_CASE("OnCount fires only complete batches and honours Wait") {
  fe::WindowSpec window;
  window.size_ns = 100;
  window.trigger = fe::WindowTrigger::OnCount;
  window.trigger_count = 2;
  InputGroupConfig config = InputGroupConfig::window_join(window);
  config.missing = MissingPolicy::Wait;
  Harness h({"a", "b"}, config);
  h.push("a", packet(1, 1));
  h.push("a", packet(2, 2));
  CHECK_FALSE(h.poll().has_value());
  CHECK(h.group().buffered_packets() == 2);
  CHECK(h.metrics().dropped == 0);
  h.push("b", packet(3, 3));
  CHECK_FALSE(h.poll().has_value());  // the 2 earliest (a@1, a@2) still lack b
  h.group().close();
  const std::optional<MatchBundle> bundle = h.poll();  // the window closes complete
  REQUIRE(bundle.has_value());
  CHECK(ids(*bundle, 0) == Ids{1, 2});
  CHECK(ids(*bundle, 1) == Ids{3});

  window.trigger_count = 1;
  const fe::Status status = fe::detail::validate_group_config(
      node_with({"a", "b"}), nullptr, {"a", "b"}, InputGroupConfig::window_join(window));
  CHECK(status.message() == "window.trigger_count must be >= the number of Required ports (2)");
}

TEST_CASE("restore keeps the arrival order across ports") {
  Harness h({"a", "b"}, InputGroupConfig::any_input());
  h.push("b", packet(1));
  h.push("a", packet(2));
  const fe::detail::GroupSnapshot snapshot = h.group().snapshot(0);
  Harness restored({"a", "b"}, InputGroupConfig::any_input());
  REQUIRE(restored.group().restore(snapshot, 0).ok());
  const std::vector<MatchBundle> bundles = restored.drain();
  REQUIRE(bundles.size() == 2);
  CHECK(ids(bundles[0], 1) == Ids{1});
  CHECK(ids(bundles[1], 0) == Ids{2});
}

TEST_CASE("an unchanged ExactKey buffer is not rematched, and large buffers stay fast") {
  InputGroupConfig config = InputGroupConfig::exact_key({PacketField::metadata("frame_id")});
  config.max_packets = 8192;
  Harness h({"a", "b"}, config);
  for (std::int64_t key = 0; key < 4000; ++key) {
    h.push("a", keyed(static_cast<std::uint64_t>(key), key));
  }
  const auto started = std::chrono::steady_clock::now();
  for (int i = 0; i < 100; ++i) {
    CHECK_FALSE(h.poll().has_value());
  }
  h.push("b", keyed(9999, 3999));
  REQUIRE(h.poll().has_value());
  CHECK(std::chrono::steady_clock::now() - started < std::chrono::seconds(5));
}
