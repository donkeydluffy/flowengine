// Host side of the plugin C ABI: the objects behind the opaque handles of
// flowengine/plugin/abi.h, the host function table and the plugin node adapter.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/config.h"
#include "flowengine/input_group.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/plugin/abi.h"
#include "flowengine/plugin_loader.h"
#include "flowengine/source.h"
#include "flowengine/status.h"

namespace fe::plugin_host {

// An artifact a plugin reads through the artifacts host extension (fe_host_artifacts_ext):
// its metadata, then its content in order.
struct ArtifactMeta {
  std::uint64_t id = 0;
  std::uint32_t storage = FE_ARTIFACT_STORAGE_MEMORY;
  std::uint64_t size = 0;
  std::uint64_t checksum = 0;
  std::string name;
  std::string type;
  std::string sha256;
};

class ArtifactReader {
 public:
  ArtifactReader() = default;
  ArtifactReader(const ArtifactReader&) = delete;
  ArtifactReader& operator=(const ArtifactReader&) = delete;
  ArtifactReader(ArtifactReader&&) = delete;
  ArtifactReader& operator=(ArtifactReader&&) = delete;
  virtual ~ArtifactReader() = default;

  virtual const ArtifactMeta& meta() const noexcept = 0;
  // The next bytes into `data` (at most `capacity`); 0 at the end, once the content was
  // verified (DataLoss when it differs from the checksums).
  virtual Result<std::size_t> read(std::uint8_t* data, std::size_t capacity) = 0;
};

// What an activation offers a plugin's process()/flush() besides its inputs: the engine's
// ProcessContext for a plugin loaded into the engine, or the IPC side of an activation
// forwarded to a plugin host process. Same semantics as the ProcessContext members.
class ActivationSink {
 public:
  ActivationSink() = default;
  ActivationSink(const ActivationSink&) = delete;
  ActivationSink& operator=(const ActivationSink&) = delete;
  ActivationSink(ActivationSink&&) = delete;
  ActivationSink& operator=(ActivationSink&&) = delete;
  virtual ~ActivationSink() = default;

  virtual void log(LogLevel level, std::string_view message) const noexcept = 0;
  virtual std::uint64_t run_id() const noexcept = 0;
  virtual std::uint64_t config_epoch() const noexcept = 0;
  virtual bool is_flush() const noexcept = 0;
  virtual const MatchInfo& match() const noexcept = 0;
  virtual Status emit(std::size_t port, const PacketRef& packet) = 0;
  virtual bool cancelled() const noexcept = 0;
  // The activation's Deadline Hint (FE_HOST_EXT_DEADLINE): none outside the engine process.
  virtual bool has_deadline() const noexcept { return false; }
  virtual std::int64_t lateness_ns() const noexcept { return 0; }
  virtual bool degraded() const noexcept { return false; }
  virtual void source_done() noexcept = 0;
  virtual Status report_position(const SourcePosition& position) = 0;
  // The artifact `handle` names (fe_host_artifacts_ext::open). Only an activation forwarded
  // to a plugin host process can read artifacts, through its engine.
  virtual Result<std::unique_ptr<ArtifactReader>> open_artifact(std::string_view /*handle*/) {
    return Status(StatusCode::Unimplemented,
                  "artifacts are read by plugins in a plugin host process or remote host only");
  }
};

}  // namespace fe::plugin_host

// ---- Handle objects (global namespace: they complete the C declarations) ----

// One per loaded library: its name for logs and the count of every owned handle and node
// instance the plugin holds (FR-PLUGIN-013). Lives as long as the library is loaded (and
// forever when the plugin leaked handles).
struct fe_host {
  std::string name;
  // Mutable: handles reach the record through the const fe_host* of the C API.
  mutable std::atomic<std::int64_t> instances{0};
  mutable std::atomic<std::int64_t> packets{0};
  mutable std::atomic<std::int64_t> buffers{0};
  mutable std::atomic<std::int64_t> builders{0};
  mutable std::atomic<std::int64_t> pools{0};
  mutable std::atomic<std::int64_t> leases{0};
  mutable std::atomic<std::int64_t> readers{0};

  std::int64_t handles() const noexcept {
    return packets.load() + buffers.load() + builders.load() + pools.load() + leases.load() +
           readers.load();
  }
};

// A packet: borrowed (an activation's input, owned by the host) or owned by the plugin.
struct fe_packet {
  fe::PacketRef ref;
  const fe_host* host = nullptr;
};

struct fe_buffer {
  fe::BufferHandle handle;
  const fe_host* host = nullptr;
};

struct fe_packet_builder {
  fe::Packet packet;
  const fe_host* host = nullptr;
};

struct fe_pool {
  fe::BufferPool pool;
  const fe_host* host = nullptr;
};

struct fe_lease {
  fe::WritableLease lease;
  const fe_host* host = nullptr;
};

struct fe_artifact_reader {
  std::unique_ptr<fe::plugin_host::ArtifactReader> reader;
  const fe_host* host = nullptr;
};

// A borrowed view of parameter values. String-array values need a pointer array that lives
// as long as the view: it is kept in `scratch`.
struct fe_params {
  const fe::ParamSet* set = nullptr;
  mutable std::deque<std::vector<const char*>> scratch;
};

// Every lifecycle call: the base context plus the parts of the specialized contexts the
// call has (null otherwise).
struct fe_lifecycle_ctx {
  fe::LifecycleContext* base = nullptr;
  fe::InitializeStateContext* restore = nullptr;
  fe::SnapshotContext* snapshot = nullptr;
  const char* instance_id = "";
  const fe_host* host = nullptr;
  fe_params config;
};

struct fe_process_ctx {
  // The activation: the engine's ProcessContext in the engine process, a remote activation
  // in a plugin host process (flowengine-plugin-host).
  fe::plugin_host::ActivationSink* sink = nullptr;
  const fe_host* host = nullptr;
  const char* instance_id = "";
  // Inputs as borrowed packets: port p's packets start at first_input[p].
  std::vector<fe_packet> inputs;
  std::vector<std::size_t> first_input;
  // MatchInfo::group_id, NUL-terminated.
  std::string group_id;
  fe_params config;
};

struct fe_operation_ctx {
  fe::OperationContext* ctx = nullptr;
  std::string operation;
  fe_params args;
};

struct fe_descriptor_builder {
  fe::NodeDescriptor descriptor;
  bool has_info = false;
};

namespace fe::plugin_host {

// Smallest struct_size accepted for each plugin-provided struct: its ABI version 1 layout.
// These never grow. Members appended in later versions are read only when struct_size
// covers them, so plugins built against an older header keep loading.
template <typename T>
inline constexpr std::size_t kAbiV1Size = sizeof(T);

// fe_node_info grew after version 1 (the determinism declaration): version 1 ends where the
// appended members begin. Both end on a pointer boundary, so a plugin built against the older
// header passes exactly this struct_size.
template <>
inline constexpr std::size_t kAbiV1Size<fe_node_info> = offsetof(fe_node_info, determinism);
static_assert(
    offsetof(fe_node_info, determinism) % alignof(fe_node_info) == 0,
    "a version 1 plugin's sizeof(fe_node_info) must equal where the appended members begin");

// struct_size of an fe_node_info that carries the determinism declaration (where the Deadline
// Hint members begin), and of one that carries the Deadline Hint too.
inline constexpr std::size_t kNodeInfoDeterminismSize = offsetof(fe_node_info, deadline_budget_ns);
inline constexpr std::size_t kNodeInfoDeadlineSize = sizeof(fe_node_info);
static_assert(offsetof(fe_node_info, deadline_budget_ns) % alignof(fe_node_info) == 0,
              "a determinism-era plugin's sizeof(fe_node_info) must equal where the Deadline "
              "Hint members begin");

// The host function table handed to every plugin.
const fe_host_api& host_api() noexcept;

// Writes `message` into a plugin's error buffer (truncated, NUL-terminated); `error` may be
// null.
inline void write_error(fe_error* error, std::string_view message) noexcept {
  if (error == nullptr) {
    return;
  }
  const std::size_t n =
      message.size() < FE_ERROR_MESSAGE_SIZE - 1 ? message.size() : FE_ERROR_MESSAGE_SIZE - 1;
  std::memcpy(&error->message[0], message.data(), n);
  error->message[n] = '\0';
}

// The descriptor builder functions of the host table (descriptor.cpp).
std::uint32_t desc_set_info(fe_descriptor_builder* builder, const fe_node_info* info,
                            fe_error* error) noexcept;
std::uint32_t desc_add_port(fe_descriptor_builder* builder, std::uint32_t direction,
                            const fe_port_desc* port, fe_error* error) noexcept;
std::uint32_t desc_add_param(fe_descriptor_builder* builder, const fe_param_desc* param,
                             fe_error* error) noexcept;
std::uint32_t desc_add_operation(fe_descriptor_builder* builder, const fe_operation_desc* operation,
                                 fe_error* error) noexcept;
std::uint32_t desc_add_input_group(fe_descriptor_builder* builder, const fe_input_group_desc* group,
                                   fe_error* error) noexcept;

// Host extension IDs this host offers: FE_HOST_EXT_ARTIFACTS and FE_HOST_EXT_WARMUP.
const void* host_extension(const char* id) noexcept;

// The Status a plugin call reported: OK, or its code with the message (codes the ABI does
// not define become Internal).
Status plugin_status(std::uint32_t code, const fe_error& error, std::string_view what);

// Converts a host value into its C form; arrays of strings use `params.scratch`.
fe_value to_c_value(const ParamValue& value, const fe_params& params);
fe_value to_c_value(const MetadataValue& value);
// Converts a C value; InvalidArgument for a malformed one.
Result<ParamValue> from_c_value(const fe_value& value);

// A plugin node type with its negotiated extensions.
struct NodeTypeEntry {
  const fe_plugin_node_type* type = nullptr;
  const fe_node_state_ext* state = nullptr;
  const fe_node_freeze_ext* freeze = nullptr;
  const fe_node_config_update_ext* update = nullptr;
  const fe_node_operations_ext* operations = nullptr;
  const fe_node_param_validator_ext* validator = nullptr;
  // The translated descriptor, without functions (validate_params is added per
  // registration).
  NodeDescriptor descriptor;
};

// Builds and checks the descriptor of `type` and negotiates its extensions.
Result<NodeTypeEntry> describe_node_type(const fe_plugin_node_type* type);

class Module;

// Runs process() of a plugin node created by a factory of make_factory() (flush() when
// `sink.is_flush()`) with `sink` as the activation and `inputs` per input port, outside of
// an engine activation: the plugin host process (flowengine-plugin-host) serves remote
// activations this way. InvalidArgument when `node` is not a plugin node.
Status run_plugin_activation(Node& node, ActivationSink& sink,
                             const std::vector<std::vector<PacketRef>>& inputs,
                             const ConfigSnapshot& config);

// Registry entry for `entry` of `module`: the factory and validator keep the module alive.
NodeFactory make_factory(const std::shared_ptr<Module>& module, const NodeTypeEntry* entry);
NodeDescriptor make_descriptor(const std::shared_ptr<Module>& module, const NodeTypeEntry* entry);

}  // namespace fe::plugin_host
