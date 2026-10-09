// Example dynamic plugin "example.checksum" (see docs/plugin-sdk.md).
//
// Node type example.checksum reads every payload of its input in place, computes a 64-bit
// FNV-1a checksum and forwards a new packet that shares the input's payloads (no byte is
// copied) with the checksum and an optional label as metadata. Operation "stats" reports
// how many packets the instance checked.
//
// Built as a shared library against the C ABI (flowengine/plugin/abi.h) and the header-only
// C++ helper (flowengine/plugin_sdk.h) only; it links nothing from FlowEngine. Load it with
// fe::PluginLoader, or with the CLI:
//   flowengine run examples/plugin/checksum_plan.json --plugin <path to the library>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include "flowengine/plugin/abi.h"
#include "flowengine/plugin_sdk.h"

namespace {

namespace sdk = fe::plugin;

constexpr std::uint64_t kFnvOffset = 14695981039346656037ULL;
constexpr std::uint64_t kFnvPrime = 1099511628211ULL;
constexpr std::uint32_t kParamString = 3;

class Checksum : public sdk::Node {
 public:
  static constexpr unsigned kExtensions = sdk::kOperations;

  static sdk::Status describe(const fe_host_api& api, fe_descriptor_builder* builder) {
    fe_error error{};
    fe_node_info info = sdk::node_info("example.checksum", 1, 0, 0);
    info.display_name = "Payload checksum";
    info.implementation_version = "example";
    info.concurrency_model = 0;  // Reentrant: activations share no mutable state
    sdk::Status s = sdk::check(api.desc_set_info(builder, &info, &error), error);
    if (s.ok()) {
      const fe_port_desc in = sdk::port("in");
      s = sdk::check(api.desc_add_port(builder, FE_PORT_INPUT, &in, &error), error);
    }
    if (s.ok()) {
      const fe_port_desc out = sdk::port("out");
      s = sdk::check(api.desc_add_port(builder, FE_PORT_OUTPUT, &out, &error), error);
    }
    if (s.ok()) {
      fe_param_desc label = sdk::param("label", kParamString);
      const fe_value none = sdk::string_value("");
      label.default_value = &none;
      label.help = "Copied into the example.label metadata of every output packet";
      s = sdk::check(api.desc_add_param(builder, &label, &error), error);
    }
    if (s.ok()) {
      fe_operation_desc stats{};
      stats.struct_size = sizeof(stats);
      stats.id = "stats";
      stats.idempotent = 1;
      stats.result_type = "packet-count";
      s = sdk::check(api.desc_add_operation(builder, &stats, &error), error);
    }
    return s;
  }

  sdk::Status configure(const char* /*instance_id*/, const fe_params* values,
                        std::uint64_t /*config_epoch*/) override {
    label_ = sdk::get_string(values, "label", "");
    return {};
  }

  sdk::Status process(fe_process_ctx* ctx) override {
    const fe_host_api& api = sdk::api();
    const fe_packet* in = api.proc_input(ctx, 0, 0);
    if (in == nullptr) {
      return {};
    }
    std::uint64_t hash = kFnvOffset;
    for (std::size_t i = 0; i < api.packet_payload_count(in); ++i) {
      fe_payload_view view{};
      if (api.packet_payload(in, i, &view) != FE_STATUS_OK) {
        continue;
      }
      for (std::size_t b = 0; b < view.length; ++b) {
        hash = (hash ^ view.data[b]) * kFnvPrime;
      }
    }
    // A new packet with the input's header, metadata and payloads (shared, zero copy).
    sdk::OwnedBuilder builder(api.builder_from_packet(in));
    fe_error error{};
    const fe_value checksum = sdk::int_value(static_cast<std::int64_t>(hash >> 1U));
    sdk::Status s = sdk::check(
        api.builder_set_metadata(builder.get(), "example.checksum", &checksum, &error), error);
    if (s.ok() && !label_.empty()) {
      const fe_value label = sdk::string_value(label_.c_str());
      s = sdk::check(api.builder_set_metadata(builder.get(), "example.label", &label, &error),
                     error);
    }
    if (!s.ok()) {
      return s;
    }
    const sdk::OwnedPacket out(api.builder_finish(builder.release()));
    checked_.fetch_add(1);
    const std::uint32_t code = api.proc_emit(ctx, 0, out.get(), &error);
    return code == FE_STATUS_CANCELLED ? sdk::Status{} : sdk::check(code, error);
  }

  sdk::Status invoke(fe_operation_ctx* ctx) override {
    fe_error error{};
    const fe_value count = sdk::int_value(static_cast<std::int64_t>(checked_.load()));
    return sdk::check(sdk::api().op_set_result(ctx, "packets", &count, &error), error);
  }

 private:
  std::string label_;
  std::atomic<std::uint64_t> checked_{0};
};

}  // namespace

FE_PLUGIN_ENTRY {
  return fe::plugin::manifest<Checksum>("example.checksum", "1.0.0", "FlowEngine examples");
}
