// Reference nodes (fe_reference_nodes): registration and behaviour used by the examples and CLI.
#include "flowengine/reference_nodes.h"

#include <cstdint>
#include <string>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"

TEST_CASE("every reference node type registers once") {
  fe::NodeRegistry registry;
  REQUIRE(fe::reference_nodes::register_all(registry).ok());
  CHECK(registry.type_ids().size() == 7);
  CHECK(registry.contains(fe::reference_nodes::kFileSink));
  CHECK(fe::reference_nodes::register_all(registry).code() == fe::StatusCode::AlreadyExists);
}

TEST_CASE("counter_source payloads may all be held downstream at once") {
  fe::NodeRegistry registry;
  REQUIRE(fe::reference_nodes::register_all(registry).ok());
  // Every packet (with its payload) is collected as a graph output before any is released.
  constexpr std::int64_t kCount = 300;
  fe::NodeOptions source;
  source.config.set("count", fe::ParamValue{kCount})
      .set("payload_bytes", fe::ParamValue{std::int64_t{16}});
  fe::GraphBuilder builder("payloads", registry);
  builder.add_node("s", std::string(fe::reference_nodes::kCounterSource), source)
      .add_output("o", {"s", "out"});
  const fe::Result<fe::GraphRevision> graph = builder.build();
  REQUIRE(graph.ok());
  auto engine = fe::Engine::create();
  REQUIRE(engine.ok());
  const fe::Result<fe::SingleShotResult> result = (*engine)->run_single_shot(*graph, {});
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  const std::vector<fe::PacketRef>& packets = result->outputs.at("o");
  REQUIRE(packets.size() == static_cast<std::size_t>(kCount));
  CHECK(packets.back()->payload(0).length() == 16);
  CHECK(*packets.back()->metadata().get<std::int64_t>(fe::reference_nodes::kValueKey) ==
        kCount - 1);
}
