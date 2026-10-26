// Deliberately incompatible or malformed plugins, one per build of this file (see
// tests/plugins/CMakeLists.txt). Each defines one node type "fe.bad.<variant>" and alters
// exactly one thing selected by a macro:
//   FE_BAD_ABI_VERSION=<n>      manifest ABI version
//   FE_BAD_OS=<n>, FE_BAD_ARCH=<n>, FE_BAD_POINTER_SIZE=<n>
//   FE_BAD_BUILD_MODE_FLIP      the other build mode than this build's
//   FE_BAD_HOST_API_GROWTH=<n>  claims a host table <n> bytes larger than this header's
//   FE_BAD_REQUIRED_EXTENSION   requires a host extension no host offers
//   FE_BAD_INIT                 init() fails
//   FE_BAD_STATEFUL             a Checkpointable node type without the state extension
//   FE_BAD_ASYNC                an ExternalAsync node type
//   FE_BAD_NO_ENTRY             exports no fe_plugin_entry
//   FE_BAD_NULL_VALIDATOR       offers the parameter-validator extension without a function
//   FE_BAD_GPU_PORT             its output port declares memory domain GpuDevice (6)
#include <cstddef>
#include <cstdint>
#include <cstring>

#include "flowengine/plugin/abi.h"
#include "flowengine/plugin_sdk.h"

#ifndef FE_BAD_VARIANT
#error "FE_BAD_VARIANT must name the variant"
#endif

namespace {

namespace sdk = fe::plugin;

class Trivial : public sdk::Node {
 public:
  static sdk::Status describe(const fe_host_api& api, fe_descriptor_builder* b) {
    fe_node_info info = sdk::node_info("fe.bad." FE_BAD_VARIANT, 1, 0, 0);
#ifdef FE_BAD_STATEFUL
    info.state_kind = 2;  // Checkpointable
#endif
#ifdef FE_BAD_ASYNC
    info.concurrency_model = 5;  // ExternalAsync
#endif
    fe_error error{};
    sdk::Status s = sdk::check(api.desc_set_info(b, &info, &error), error);
    if (s.ok()) {
      fe_port_desc out = sdk::port("out");
#ifdef FE_BAD_GPU_PORT
      out.memory_domain = 6;  // fe::MemoryDomain::GpuDevice
#endif
      s = sdk::check(api.desc_add_port(b, FE_PORT_OUTPUT, &out, &error), error);
    }
    return s;
  }

  sdk::Status process(fe_process_ctx* ctx) override {
    sdk::api().proc_source_done(ctx);
    return {};
  }
};

#ifdef FE_BAD_INIT
std::uint32_t failing_init(const fe_host_api* /*api*/, fe_host* /*host*/, fe_error* error) {
  sdk::set_error(error, "the device driver is missing");
  return FE_STATUS_UNAVAILABLE;
}
#endif

#ifdef FE_BAD_REQUIRED_EXTENSION
const char* const kRequired[] = {"fe.test.no-such-extension"};
#endif

#ifdef FE_BAD_NULL_VALIDATOR
const void* null_validator(const char* id) noexcept {
  static const fe_node_param_validator_ext kExt = {sizeof(fe_node_param_validator_ext), 0, nullptr};
  return std::strcmp(id, FE_NODE_EXT_PARAM_VALIDATOR) == 0 ? &kExt : nullptr;
}

const fe_plugin_node_type* patched_type(std::size_t index) noexcept {
  static const fe_plugin_node_type kType = [] {
    fe_plugin_node_type type = *sdk::node_type<Trivial>();
    type.get_extension = &null_validator;
    return type;
  }();
  return index == 0 ? &kType : nullptr;
}
#endif

const fe_plugin_manifest* bad_manifest() {
  static fe_plugin_manifest manifest = [] {
    fe_plugin_manifest m = *sdk::manifest<Trivial>("fe.bad." FE_BAD_VARIANT, "0.1.0", "tests");
#ifdef FE_BAD_ABI_VERSION
    m.abi_version = FE_BAD_ABI_VERSION;
#endif
#ifdef FE_BAD_OS
    m.os = FE_BAD_OS;
#endif
#ifdef FE_BAD_ARCH
    m.arch = FE_BAD_ARCH;
#endif
#ifdef FE_BAD_POINTER_SIZE
    m.pointer_size = FE_BAD_POINTER_SIZE;
#endif
#ifdef FE_BAD_BUILD_MODE_FLIP
    m.build_mode = FE_PLUGIN_BUILD_CURRENT == FE_PLUGIN_BUILD_DEBUG ? FE_PLUGIN_BUILD_RELEASE
                                                                    : FE_PLUGIN_BUILD_DEBUG;
#endif
#ifdef FE_BAD_HOST_API_GROWTH
    m.host_api_size += FE_BAD_HOST_API_GROWTH;
#endif
#ifdef FE_BAD_REQUIRED_EXTENSION
    m.required_host_extensions = kRequired;
    m.required_host_extension_count = 1;
#endif
#ifdef FE_BAD_INIT
    m.init = &failing_init;
#endif
#ifdef FE_BAD_NULL_VALIDATOR
    m.node_type = &patched_type;
#endif
    return m;
  }();
  return &manifest;
}

}  // namespace

#ifdef FE_BAD_NO_ENTRY
// Exported under another name: not a FlowEngine plugin.
FE_PLUGIN_EXTERN_C FE_PLUGIN_EXPORT const fe_plugin_manifest* not_a_plugin_entry(void) {
  return bad_manifest();
}
#else
FE_PLUGIN_ENTRY {
  return bad_manifest();
}
#endif
