// Packet taps (flowengine/packet_tap.h): which edges are offered, what reaches the tap and
// that observing a fan-out copies nothing.
#include "flowengine/packet_tap.h"

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/hooks.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "test_support.h"

namespace {

struct Seen {
  std::string edge;
  fe::PacketRef packet;
};

class ListTap final : public fe::PacketTap {
 public:
  explicit ListTap(std::string skip_edge = {}) : skip_(std::move(skip_edge)) {}

  fe::TapToken wants(const fe::TapPoint& point) override {
    const std::scoped_lock lock(mutex_);
    REQUIRE(point.graph != nullptr);
    points_.push_back({std::string(point.edge), std::string(point.from_node),
                       std::string(point.from_port), point.from_port_edge,
                       std::string(point.to_node), std::string(point.to_port),
                       point.membership_epoch});
    if (point.edge == skip_) {
      return fe::kNoTap;
    }
    edges_.emplace_back(point.edge);
    return static_cast<fe::TapToken>(edges_.size());
  }
  void on_packet(fe::TapToken token, const fe::PacketRef& packet) noexcept override {
    const std::scoped_lock lock(mutex_);
    seen_.push_back({edges_[token - 1], packet});
  }

  struct Point {
    std::string edge, from_node, from_port;
    std::size_t from_port_edge;
    std::string to_node, to_port;
    std::uint64_t membership_epoch;
  };
  std::vector<Point> points() const {
    const std::scoped_lock lock(mutex_);
    return points_;
  }
  std::vector<Seen> seen() const {
    const std::scoped_lock lock(mutex_);
    return seen_;
  }

 private:
  std::string skip_;
  mutable std::mutex mutex_;
  std::vector<std::string> edges_;
  std::vector<Point> points_;
  std::vector<Seen> seen_;
};

fe::GraphRevision fanout_graph(fe::NodeRegistry& registry) {
  fe_test::NodeHooks pass;
  pass.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
  fe_test::add_type(registry, fe_test::describe("t.pass", {"in"}, {"out"}), pass);
  fe_test::add_type(registry, fe_test::describe("t.sink", {"in"}, {}), {});
  fe::GraphBuilder builder("tapped", registry);
  builder.add_node("pass", "t.pass")
      .add_node("a", "t.sink")
      .add_node("b", "t.sink")
      .connect({"pass", "out"}, {"a", "in"})
      .connect({"pass", "out"}, {"b", "in"})
      .add_input("in", {"pass", "in"});
  return fe_test::build(builder);
}

}  // namespace

TEST_CASE("a packet tap sees every edge push of a fan-out without copies") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = fanout_graph(registry);
  ListTap tap;
  fe::CopyStats stats;
  fe::EngineOptions options;
  options.hooks.packet_tap = &tap;
  options.hooks.copy_stats = &stats;
  const auto engine = fe_test::make_engine(std::move(options));

  const fe::BufferPool pool = fe_test::make_pool(4096, 8, &stats);
  fe::SingleShotRequest request;
  for (std::uint64_t i = 0; i < 3; ++i) {
    fe::Packet packet = fe_test::seq_packet(i);
    REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, 1024))).ok());
    request.inputs["in"].push_back(std::move(packet));
  }
  REQUIRE(engine->run_single_shot(graph, std::move(request)).ok());

  const std::vector<ListTap::Point> points = tap.points();
  REQUIRE(points.size() == 3);
  std::map<std::string, ListTap::Point> by_edge;
  for (const ListTap::Point& point : points) {
    by_edge.emplace(point.edge, point);
  }
  REQUIRE(by_edge.count("pass.out->a.in") == 1);
  REQUIRE(by_edge.count("pass.out->b.in") == 1);
  REQUIRE(by_edge.count("input:in->pass.in") == 1);
  CHECK(by_edge.at("pass.out->a.in").from_port_edge == 0);
  CHECK(by_edge.at("pass.out->b.in").from_port_edge == 1);
  CHECK(by_edge.at("pass.out->b.in").from_port == "out");
  CHECK(by_edge.at("pass.out->b.in").to_port == "in");
  CHECK(by_edge.at("input:in->pass.in").from_node == "input:in");

  std::map<std::string, std::vector<fe::PacketRef>> data;
  std::map<std::string, int> end_of_stream;
  for (const Seen& seen : tap.seen()) {
    if (fe::control_kind(*seen.packet) == fe::ControlKind::EndOfStream) {
      ++end_of_stream[seen.edge];
    } else {
      data[seen.edge].push_back(seen.packet);
    }
  }
  for (const auto& edge : {"input:in->pass.in", "pass.out->a.in", "pass.out->b.in"}) {
    REQUIRE(data[edge].size() == 3);
    CHECK(end_of_stream[edge] == 1);
  }
  for (std::size_t i = 0; i < 3; ++i) {
    // The same shared packet reaches both edges of the fan-out (and the tap).
    CHECK(data["pass.out->a.in"][i].get() == data["pass.out->b.in"][i].get());
    CHECK(data["pass.out->a.in"][i]->header().sequence == i);
  }
  CHECK(stats.snapshot().copies == 0);
}

TEST_CASE("a packet tap may decline edges") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = fanout_graph(registry);
  ListTap tap("pass.out->a.in");
  fe::EngineOptions options;
  options.hooks.packet_tap = &tap;
  const auto engine = fe_test::make_engine(std::move(options));
  fe::SingleShotRequest request;
  request.inputs["in"] = fe_test::seq_packets(2);
  REQUIRE(engine->run_single_shot(graph, std::move(request)).ok());
  for (const Seen& seen : tap.seen()) {
    CHECK(seen.edge != "pass.out->a.in");
  }
  CHECK(tap.seen().size() == 6);  // two edges x (2 packets + End-of-Stream)
}

TEST_CASE("an instance's Membership Epoch reaches its tap points and stamps its packets") {
  fe::NodeRegistry registry;
  const fe::GraphRevision graph = fanout_graph(registry);
  ListTap tap;
  fe::EngineOptions options;
  options.hooks.packet_tap = &tap;
  const auto engine = fe_test::make_engine(std::move(options));
  fe::InstanceOptions instance_options;
  instance_options.membership_epoch = 3;
  auto instance = engine->instantiate(graph, instance_options);
  REQUIRE(instance.ok());
  CHECK((*instance)->membership_epoch() == 3);
  fe::SingleShotRequest request;
  fe::Packet stale = fe_test::seq_packet(0);
  stale.header().membership_epoch = 9;  // a graph input belongs to this instance's epoch
  request.inputs["in"].push_back(std::move(stale));
  request.inputs["in"].push_back(fe_test::seq_packet(1));
  const auto result = (*instance)->run_single_shot(std::move(request));
  REQUIRE(result.ok());
  for (const ListTap::Point& point : tap.points()) {
    CHECK(point.membership_epoch == 3);
  }
  std::size_t data = 0;
  for (const Seen& seen : tap.seen()) {
    if (!fe::is_control(*seen.packet)) {
      ++data;
      CHECK(seen.packet->header().membership_epoch == 3);
    }
  }
  CHECK(data == 6);
}
