// Node Test Harness (FR-DEBUG-001): inputs, configuration, state and expected outputs of one
// node run in isolation.
#include "flowengine/node_test_harness.h"

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/config.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/state.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "test_support.h"

namespace {

// Scales the "value" metadata of every input by the "gain" parameter (Graph / Deployment /
// Run layers) and stamps the free-form param "label".
class ScaleNode final : public fe::Node {
 public:
  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d = fe_test::describe("t.scale", {"in"}, {"out"});
    fe::ParamSpec gain;
    gain.id = "gain";
    gain.type = fe::ParamType::Double;
    gain.default_value = 1.0;
    d.params.push_back(gain);
    return d;
  }
  fe::Status configure(const fe::NodeConfig& config) override {
    gain_ = *config.values.get<double>("gain");
    const std::string* label = config.params.get<std::string>("label");
    label_ = label != nullptr ? *label : "";
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    fe::Packet out = *ctx.input(0);
    const double* value = out.metadata().get<double>("value");
    if (value == nullptr) {
      return fe::invalid_argument_error("packet without value");
    }
    FE_RETURN_IF_ERROR(out.metadata().set_double("value", *value * gain_));
    if (!label_.empty()) {
      FE_RETURN_IF_ERROR(out.metadata().set_string("label", label_));
    }
    return ctx.emit(0, std::move(out));
  }

 private:
  double gain_ = 1.0;
  std::string label_;
};

// Counts packets across runs (Checkpointable state "count", schema version 2: an 8-byte
// little-endian count; version 1 stored one byte) and emits the running count on flush.
class CounterNode final : public fe::Node {
 public:
  static fe::NodeDescriptor descriptor() {
    fe::NodeDescriptor d = fe_test::describe("t.counter", {"in"}, {"total"});
    d.state = fe::StateKind::Checkpointable;
    d.state_schema_version = 2;
    d.state_migrators.push_back({1, 2, [](fe::StateRecords& records) {
                                   for (fe::StateRecord& record : records) {
                                     record.data.resize(8, 0);
                                   }
                                   return fe::Status();
                                 }});
    return d;
  }
  fe::Status initialize_state(fe::InitializeStateContext& ctx) override {
    restored_ = ctx.restoring();
    if (const fe::StateBlob* blob = ctx.record("count")) {
      for (std::size_t i = 0; i < blob->size() && i < 8; ++i) {
        count_ |= static_cast<std::uint64_t>((*blob)[i]) << (8U * i);
      }
    }
    return {};
  }
  fe::Status process(fe::ProcessContext& /*ctx*/) override {
    ++count_;
    return {};
  }
  fe::Status flush(fe::ProcessContext& ctx) override {
    fe::Packet total;
    total.header().sequence = count_;
    FE_RETURN_IF_ERROR(total.metadata().set_bool("restored", restored_));
    return ctx.emit(0, std::move(total));
  }

 private:
  std::uint64_t count_ = 0;
  bool restored_ = false;
};

fe::Packet value_packet(std::uint64_t sequence, double value) {
  fe::Packet packet = fe_test::seq_packet(sequence);
  REQUIRE(packet.metadata().set_double("value", value).ok());
  return packet;
}

template <typename T>
fe::NodeTestHarness harness_of() {
  return fe::NodeTestHarness(T::descriptor(), [] { return std::unique_ptr<fe::Node>(new T()); });
}

fe::NodeTestResult run_ok(const fe::NodeTestHarness& harness, const fe::NodeTestCase& test) {
  fe::Result<fe::NodeTestResult> result = harness.run(test);
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  return std::move(result).value();
}

}  // namespace

TEST_CASE("harness: constructed inputs and configuration layers, outputs asserted") {
  const fe::NodeTestHarness harness = harness_of<ScaleNode>();
  fe::NodeTestCase test;
  test.inputs["in"] = {value_packet(0, 1.0), value_packet(1, 2.5)};

  // Type default.
  fe::NodeTestResult result = run_ok(harness, test);
  CHECK(fe::expect_packets(result.output("out"), {value_packet(0, 1.0), value_packet(1, 2.5)})
            .ok());
  CHECK(result.metrics.id == "node");
  CHECK(result.metrics.inputs == 2);
  CHECK(result.metrics.outputs == 2);

  // Graph layer, then Run Config over Deployment, plus a free-form parameter.
  test.options.config.set("gain", 2.0);
  CHECK(fe::expect_packets(run_ok(harness, test).output("out"),
                           {value_packet(0, 2.0), value_packet(1, 5.0)})
            .ok());
  test.deployment.set("gain", 3.0);
  test.run_config.set("gain", 4.0);
  REQUIRE(test.options.params.set_string("label", "x").ok());
  fe::Packet first = value_packet(0, 4.0);
  REQUIRE(first.metadata().set_string("label", "x").ok());
  fe::Packet second = value_packet(1, 10.0);
  REQUIRE(second.metadata().set_string("label", "x").ok());
  result = run_ok(harness, test);
  CHECK(fe::expect_packets(result.output("out"), {first, second}).ok());

  // Mismatches name the first difference.
  const fe::Status count = fe::expect_packets(result.output("out"), {first});
  CHECK(count.code() == fe::StatusCode::FailedPrecondition);
  CHECK(count.message() == "2 packets, expected 1");
  const fe::Status value = fe::expect_packets(result.output("out"), {first, value_packet(1, 10.0)});
  CHECK(value.message().find("packet 1: unexpected metadata 'label'") != std::string::npos);
  const fe::Status sequence = fe::expect_packets(result.output("out"), {second, first});
  CHECK(sequence.message() == "packet 0: sequence 0, expected 1");
  CHECK(result.output("no_such_port").empty());
}

TEST_CASE("harness: state is restored into initialize_state, through the type's migrators") {
  const fe::NodeTestHarness harness = harness_of<CounterNode>();
  fe::NodeTestCase test;
  test.inputs["in"] = fe_test::seq_packets(3);

  // Fresh state.
  fe::NodeTestResult result = run_ok(harness, test);
  REQUIRE(result.output("total").size() == 1);
  CHECK(result.output("total")[0]->header().sequence == 3);
  CHECK(*result.output("total")[0]->metadata().get<bool>("restored") == false);

  // Current schema version: 40 + 3.
  test.restore_state = true;
  test.state = {fe::StateRecord{0, "count", fe::StateBlob{40, 0, 0, 0, 0, 0, 0, 0}}};
  result = run_ok(harness, test);
  CHECK(result.output("total")[0]->header().sequence == 43);
  CHECK(*result.output("total")[0]->metadata().get<bool>("restored") == true);

  // Version 1 (one byte) migrated to version 2.
  test.state = {fe::StateRecord{0, "count", fe::StateBlob{7}}};
  test.state_schema_version = 1;
  CHECK(run_ok(harness, test).output("total")[0]->header().sequence == 10);

  // Restoring empty state still reports a restore.
  test.state.clear();
  test.state_schema_version = 0;
  result = run_ok(harness, test);
  CHECK(result.output("total")[0]->header().sequence == 3);
  CHECK(*result.output("total")[0]->metadata().get<bool>("restored") == true);

  // A version without a migration path fails the restore.
  test.state_schema_version = 3;
  CHECK(harness.run(test).status().code() == fe::StatusCode::FailedPrecondition);
}

TEST_CASE("harness: bad test cases and node failures are reported") {
  fe::NodeRegistry registry;
  REQUIRE(registry.register_node<ScaleNode>().ok());
  CHECK(fe::NodeTestHarness::of(registry, "t.unknown").status().code() ==
        fe::StatusCode::NotFound);
  fe::Result<fe::NodeTestHarness> harness = fe::NodeTestHarness::of(registry, "t.scale");
  REQUIRE(harness.ok());
  CHECK(harness->descriptor().type_id == "t.scale");

  fe::NodeTestCase test;
  test.inputs["nope"] = {value_packet(0, 1.0)};
  CHECK(harness->run(test).status().code() == fe::StatusCode::NotFound);

  test.inputs.clear();
  test.options.config.set("gain", std::string("high"));  // schema rejects it
  CHECK(harness->run(test).status().code() == fe::StatusCode::InvalidArgument);

  test.options.config = {};
  test.inputs["in"] = {fe_test::seq_packet(0)};  // no "value": process() fails
  const fe::Status failed = harness->run(test).status();
  CHECK(failed.code() == fe::StatusCode::InvalidArgument);
  CHECK(failed.message().find("packet without value") != std::string::npos);

  test.inputs["in"] = {value_packet(0, 1.0), value_packet(1, 1.0)};
  test.max_output_packets = 1;
  CHECK(harness->run(test).status().code() == fe::StatusCode::ResourceExhausted);
  test.max_output_packets = 0;
  CHECK(harness->run(test).status().code() == fe::StatusCode::InvalidArgument);
}
