// FE_WITH_DEBUG=OFF (NFR-LIGHT-002): the debugger is not built into fe_core. The public
// entry points stay and say so (Unimplemented), the capability query reports it, and a run
// is not affected. Built only when the debugger is off (tests/CMakeLists.txt).
#include <memory>
#include <string>

#include "flowengine/debug.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "stream_support.h"
#include "test_support.h"

#ifdef FE_HAVE_DEBUG
#error "debug_disabled_test is for FE_WITH_DEBUG=OFF builds"
#endif

namespace {

using fe::StatusCode;

TEST_CASE("FE_WITH_DEBUG=OFF reports the debugger unavailable") {
  CHECK_FALSE(fe::engine_capabilities().debugger);
  const auto engine = fe_test::make_engine();
  CHECK_FALSE(engine->capabilities().debugger);
}

TEST_CASE("FE_WITH_DEBUG=OFF: opening a debug session is Unimplemented, with the option named") {
  const auto engine = fe_test::make_engine();
  fe::NodeRegistry registry;
  fe_test::NodeHooks forward;
  forward.process = [](fe::ProcessContext& ctx) { return ctx.emit(0, ctx.input_ref(0)); };
  fe_test::add_type(registry, fe_test::describe("d.forward", {"in"}, {"out"}), forward);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("fwd", "d.forward").add_input("in", {"fwd", "in"});
  const auto instance = fe_test::instantiate(*engine, fe_test::build(builder));

  const fe::Result<std::unique_ptr<fe::DebugSession>> opened = instance->open_debug_session();
  REQUIRE_FALSE(opened.ok());
  CHECK(opened.status().code() == StatusCode::Unimplemented);
  CHECK(opened.status().message().find("FE_WITH_DEBUG=OFF") != std::string::npos);
}

TEST_CASE("FE_WITH_DEBUG=OFF: the condition checker and the packet view stay honest") {
  const fe::Status condition = fe::check_debug_condition("sequence == 1");
  CHECK(condition.code() == StatusCode::Unimplemented);

  fe::Packet packet = fe_test::seq_packet(3);
  REQUIRE(packet.metadata().set_string("token", "secret").ok());
  const fe::PacketView view = fe::inspect_packet(packet, {}, {});
  CHECK(view.header.sequence == 3);
  CHECK(view.metadata.empty());  // nothing is previewed, redacted or not
  CHECK(view.payloads.empty());
}

}  // namespace
