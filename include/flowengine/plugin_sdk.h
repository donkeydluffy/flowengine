// C++ helper for writing dynamic plugins against the C ABI (flowengine/plugin/abi.h).
//
// Header-only and compiled into the plugin: it never links fe_core and nothing it declares
// crosses the plugin boundary (only the C types of abi.h do). It provides
//   - fe::plugin::Node, a base class whose virtual methods are turned into the C function
//     table of a node type by fe::plugin::node_type<T>();
//   - exception containment: every callback runs inside guard(), which turns a C++
//     exception into FE_STATUS_INTERNAL with the exception's message, so no exception ever
//     unwinds into the host (FR-PLUGIN-010);
//   - fe::plugin::manifest<Types...>(), the manifest with the compatibility fields filled
//     from the plugin's own build (platform, architecture, build mode, host table size);
//   - Owned<...> handles that release what the plugin owns exactly once.
//
// Usage (see examples/plugin):
//   class Gain : public fe::plugin::Node {
//    public:
//     static constexpr unsigned kExtensions = fe::plugin::kOperations;
//     static fe::plugin::Status describe(const fe_host_api& api, fe_descriptor_builder* b);
//     fe::plugin::Status process(fe_process_ctx* ctx) override;
//     fe::plugin::Status invoke(fe_operation_ctx* ctx) override;
//   };
//   FE_PLUGIN_ENTRY { return fe::plugin::manifest<Gain>("acme.gain", "1.0.0", "Acme"); }
//
// Build plugins with hidden symbol visibility (CMake: CXX_VISIBILITY_PRESET hidden); the
// helper hides its own symbols on GCC and Clang so two plugins never share its state.
#pragma once

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <exception>
#include <initializer_list>
#include <string>
#include <type_traits>
#include <utility>

#include "flowengine/plugin/abi.h"

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC visibility push(hidden)
#endif

namespace fe::plugin {

// Outcome of a plugin callback: an FE_STATUS_* code and a message.
struct Status {
  std::uint32_t code = FE_STATUS_OK;
  std::string message;

  bool ok() const noexcept { return code == FE_STATUS_OK; }
};

inline Status error(std::uint32_t code, std::string message) {
  return Status{code, std::move(message)};
}

// Copies `prefix` then `message` into `out` (truncated, always NUL-terminated) without
// allocating; `out` may be null.
inline void set_error(fe_error* out, const char* message, const char* prefix = "") noexcept {
  if (out == nullptr || message == nullptr || prefix == nullptr) {
    return;
  }
  std::size_t used = 0;
  for (const char* part : {prefix, message}) {
    const std::size_t length = std::strlen(part);
    const std::size_t room = FE_ERROR_MESSAGE_SIZE - 1 - used;
    const std::size_t n = length < room ? length : room;
    std::memcpy(&out->message[used], part, n);
    used += n;
  }
  out->message[used] = '\0';
}

// The host table and handle received by init(), for this plugin library.
struct HostRef {
  const fe_host_api* api = nullptr;
  fe_host* host = nullptr;
};

inline HostRef& host_ref() noexcept {
  static HostRef ref;
  return ref;
}

// The host function table (valid between init and deinit).
inline const fe_host_api& api() noexcept {
  return *host_ref().api;
}
inline fe_host* host() noexcept {
  return host_ref().host;
}

// Runs `body` (returning Status) and reports its outcome through `out`. Exceptions are
// caught here: they never propagate into the host.
template <typename Body>
std::uint32_t guard(fe_error* out, Body&& body) noexcept {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
  try {
#endif
    const Status status = std::forward<Body>(body)();
    if (!status.ok()) {
      set_error(out, status.message.c_str());
      return status.code == FE_STATUS_OK ? FE_STATUS_UNKNOWN : status.code;
    }
    return FE_STATUS_OK;
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
  } catch (const std::exception& e) {
    set_error(out, e.what(), "exception: ");
    return FE_STATUS_INTERNAL;
  } catch (...) {
    set_error(out, "exception: unknown exception type");
    return FE_STATUS_INTERNAL;
  }
#endif
}

// Same for callbacks that cannot report a status (abort_*, on_cancel): exceptions are
// swallowed.
template <typename Body>
void guard_void(Body&& body) noexcept {
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
  try {
#endif
    std::forward<Body>(body)();
#if defined(__cpp_exceptions) || defined(_CPPUNWIND)
  } catch (...) {  // NOLINT(bugprone-empty-catch): nothing may cross the C boundary.
  }
#endif
}

// ---- Owned handles ----

struct PacketRelease {
  void operator()(fe_packet* p) const noexcept { api().packet_release(p); }
};
struct BufferRelease {
  void operator()(fe_buffer* b) const noexcept { api().buffer_release(b); }
};
struct PoolRelease {
  void operator()(fe_pool* p) const noexcept { api().pool_release(p); }
};
struct LeaseRelease {
  void operator()(fe_lease* l) const noexcept { api().lease_release(l); }
};
struct BuilderRelease {
  void operator()(fe_packet_builder* b) const noexcept { api().builder_destroy(b); }
};

// Move-only owner of a host handle; releases it once.
template <typename Handle, typename Release>
class Owned {
 public:
  Owned() noexcept = default;
  explicit Owned(Handle* handle) noexcept : handle_(handle) {}
  Owned(const Owned&) = delete;
  Owned& operator=(const Owned&) = delete;
  Owned(Owned&& other) noexcept : handle_(std::exchange(other.handle_, nullptr)) {}
  Owned& operator=(Owned&& other) noexcept {
    if (this != &other) {
      reset(std::exchange(other.handle_, nullptr));
    }
    return *this;
  }
  ~Owned() { reset(); }

  Handle* get() const noexcept { return handle_; }
  explicit operator bool() const noexcept { return handle_ != nullptr; }
  // Gives up ownership (e.g. to a consuming function such as lease_publish).
  Handle* release() noexcept { return std::exchange(handle_, nullptr); }
  void reset(Handle* handle = nullptr) noexcept {
    Handle* old = std::exchange(handle_, handle);
    if (old != nullptr) {
      Release()(old);
    }
  }

 private:
  Handle* handle_ = nullptr;
};

using OwnedPacket = Owned<fe_packet, PacketRelease>;
using OwnedBuffer = Owned<fe_buffer, BufferRelease>;
using OwnedPool = Owned<fe_pool, PoolRelease>;
using OwnedLease = Owned<fe_lease, LeaseRelease>;
using OwnedBuilder = Owned<fe_packet_builder, BuilderRelease>;

// ---- Values and descriptor helpers ----

inline fe_value int_value(std::int64_t v) noexcept {
  fe_value value{};
  value.type = FE_VALUE_INT;
  value.int_value = v;
  return value;
}
inline fe_value double_value(double v) noexcept {
  fe_value value{};
  value.type = FE_VALUE_DOUBLE;
  value.double_value = v;
  return value;
}
inline fe_value bool_value(bool v) noexcept {
  fe_value value{};
  value.type = FE_VALUE_BOOL;
  value.int_value = v ? 1 : 0;
  return value;
}
// `v` must stay valid while the value is used.
inline fe_value string_value(const char* v) noexcept {
  fe_value value{};
  value.type = FE_VALUE_STRING;
  value.string = v;
  value.string_size = std::strlen(v);
  return value;
}

// Parameter `id` as an integer (an absent or differently typed value gives `fallback`).
inline std::int64_t get_int(const fe_params* params, const char* id, std::int64_t fallback) {
  fe_value value{};
  if (params == nullptr || api().params_get(params, id, &value) != FE_STATUS_OK ||
      value.type != FE_VALUE_INT) {
    return fallback;
  }
  return value.int_value;
}
inline double get_double(const fe_params* params, const char* id, double fallback) {
  fe_value value{};
  if (params == nullptr || api().params_get(params, id, &value) != FE_STATUS_OK) {
    return fallback;
  }
  if (value.type == FE_VALUE_DOUBLE) {
    return value.double_value;
  }
  return value.type == FE_VALUE_INT ? static_cast<double>(value.int_value) : fallback;
}
inline std::string get_string(const fe_params* params, const char* id, std::string fallback) {
  fe_value value{};
  if (params == nullptr || api().params_get(params, id, &value) != FE_STATUS_OK ||
      value.type != FE_VALUE_STRING) {
    return fallback;
  }
  return {value.string, value.string_size};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): semantic version order.
inline fe_node_info node_info(const char* type_id, std::uint32_t major, std::uint32_t minor,
                              std::uint32_t patch) noexcept {
  fe_node_info info{};
  info.struct_size = sizeof(fe_node_info);
  info.type_id = type_id;
  info.version_major = major;
  info.version_minor = minor;
  info.version_patch = patch;
  info.concurrency_model = 1;  // InstanceSerial
  info.concurrency_limit = 1;
  info.state_schema_version = 1;
  info.repeatable = 1;
  return info;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): order of fe::PortDescriptor::of.
inline fe_port_desc port(const char* id, const char* data_type = nullptr) noexcept {
  fe_port_desc desc{};
  desc.struct_size = sizeof(fe_port_desc);
  desc.id = id;
  desc.data_type = data_type;
  desc.required = 1;
  return desc;
}

inline fe_param_desc param(const char* id, std::uint32_t type) noexcept {
  fe_param_desc desc{};
  desc.struct_size = sizeof(fe_param_desc);
  desc.id = id;
  desc.type = type;
  desc.category = 5;     // Runtime
  desc.update_mode = 2;  // Cold
  return desc;
}

// Converts a host call's status and message into a Status.
inline Status check(std::uint32_t code, const fe_error& message) {
  if (code == FE_STATUS_OK) {
    return {};
  }
  return {code, &message.message[0]};
}

// Warmup reports (FE_HOST_EXT_WARMUP), for warmup(). Unimplemented when the host predates the
// extension; a node can ignore any non-OK result.
inline Status report_warmup_estimate(fe_lifecycle_ctx* ctx, std::int64_t estimated_ns) {
  const auto* ext =
      static_cast<const fe_host_warmup_ext*>(api().get_extension(host(), FE_HOST_EXT_WARMUP));
  if (ext == nullptr || ext->struct_size < sizeof(fe_host_warmup_ext)) {
    return {FE_STATUS_UNIMPLEMENTED, "the host does not report warmup"};
  }
  fe_error error{};
  return check(ext->report_estimate(ctx, estimated_ns, &error), error);
}
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): done, then total.
inline Status report_warmup_progress(fe_lifecycle_ctx* ctx, std::uint64_t done,
                                     std::uint64_t total) {
  const auto* ext =
      static_cast<const fe_host_warmup_ext*>(api().get_extension(host(), FE_HOST_EXT_WARMUP));
  if (ext == nullptr || ext->struct_size < sizeof(fe_host_warmup_ext)) {
    return {FE_STATUS_UNIMPLEMENTED, "the host does not report warmup"};
  }
  fe_error error{};
  return check(ext->report_progress(ctx, done, total, &error), error);
}

// The Deadline Hint of the activation (FE_HOST_EXT_DEADLINE), for process(): no deadline when
// the host predates the extension or runs the plugin in a plugin host process.
struct ActivationDeadline {
  bool has_deadline = false;
  std::int64_t lateness_ns = 0;
  // Late under DeadlineMissPolicy::Degrade: take the cheaper path.
  bool degraded = false;
};
inline ActivationDeadline activation_deadline(const fe_process_ctx* ctx) {
  const auto* ext =
      static_cast<const fe_host_deadline_ext*>(api().get_extension(host(), FE_HOST_EXT_DEADLINE));
  ActivationDeadline out;
  if (ext == nullptr || ext->struct_size < sizeof(fe_host_deadline_ext)) {
    return out;
  }
  std::uint32_t has_deadline = 0;
  std::uint32_t degraded = 0;
  ext->activation(ctx, &has_deadline, &out.lateness_ns, &degraded);
  out.has_deadline = has_deadline != 0;
  out.degraded = degraded != 0;
  return out;
}

// ---- Node base class ----

// Extensions a node type provides (Node::kExtensions bit set).
inline constexpr unsigned kState = 1U << 0U;
inline constexpr unsigned kFreeze = 1U << 1U;
inline constexpr unsigned kConfigUpdate = 1U << 2U;
inline constexpr unsigned kOperations = 1U << 3U;
inline constexpr unsigned kParamValidator = 1U << 4U;

// Base class of plugin node implementations; mirrors fe::Node (flowengine/node.h). The
// host never calls two lifecycle methods of one instance concurrently; process() follows
// the declared concurrency model; on_cancel() may run concurrently with anything.
class Node {
 public:
  Node() = default;
  virtual ~Node() = default;
  Node(const Node&) = delete;
  Node& operator=(const Node&) = delete;
  Node(Node&&) = delete;
  Node& operator=(Node&&) = delete;

  // A node type T with kParamValidator defines
  //   static Status validate_params(const fe_params* values);

  virtual Status configure(const char* /*instance_id*/, const fe_params* /*values*/,
                           std::uint64_t /*config_epoch*/) {
    return {};
  }
  virtual Status prepare(fe_lifecycle_ctx* /*ctx*/) { return {}; }
  virtual Status warmup(fe_lifecycle_ctx* /*ctx*/) { return {}; }
  virtual Status start(fe_lifecycle_ctx* /*ctx*/) { return {}; }
  virtual Status process(fe_process_ctx* ctx) = 0;
  virtual Status flush(fe_process_ctx* /*ctx*/) { return {}; }
  virtual Status stop(fe_lifecycle_ctx* /*ctx*/, std::uint32_t /*stop_mode*/) { return {}; }
  virtual void on_cancel() noexcept {}
  // kState.
  virtual Status initialize_state(fe_lifecycle_ctx* /*ctx*/) { return {}; }
  virtual Status snapshot(fe_lifecycle_ctx* /*ctx*/) { return {}; }
  // kFreeze.
  virtual Status prepare_freeze(fe_lifecycle_ctx* /*ctx*/) { return {}; }
  virtual void abort_freeze(fe_lifecycle_ctx* /*ctx*/) {}
  // kConfigUpdate.
  virtual Status prepare_update(const fe_config_update* /*update*/) { return {}; }
  virtual void abort_update(const fe_config_update* /*update*/) {}
  virtual Status apply_update(fe_lifecycle_ctx* /*ctx*/, const fe_config_update* /*update*/) {
    return {};
  }
  // kOperations.
  virtual Status invoke(fe_operation_ctx* /*ctx*/) {
    return error(FE_STATUS_UNIMPLEMENTED, "no operations");
  }
};

namespace detail {

template <typename T, typename = void>
struct Extensions : std::integral_constant<unsigned, 0U> {};
template <typename T>
struct Extensions<T, std::void_t<decltype(T::kExtensions)>>
    : std::integral_constant<unsigned, T::kExtensions> {};

inline Node* self(void* instance) noexcept {
  return static_cast<Node*>(instance);
}

template <typename T>
struct Thunks {
  static std::uint32_t describe(const fe_host_api* api, fe_descriptor_builder* builder,
                                fe_error* out) noexcept {
    return guard(out, [&] { return T::describe(*api, builder); });
  }
  static std::uint32_t create(fe_host* /*host*/, void** instance, fe_error* out) noexcept {
    return guard(out, [&] {
      // guard() turns an allocation failure into a status.
      *instance = static_cast<Node*>(new T());  // NOLINT(bugprone-unhandled-exception-at-new)
      return Status{};
    });
  }
  static void destroy(void* instance) noexcept {
    guard_void([&] { delete static_cast<T*>(self(instance)); });
  }
  static std::uint32_t configure(void* instance, const char* id, const fe_params* values,
                                 std::uint64_t epoch, fe_error* out) noexcept {
    return guard(out, [&] { return self(instance)->configure(id, values, epoch); });
  }
  static std::uint32_t prepare(void* instance, fe_lifecycle_ctx* ctx, fe_error* out) noexcept {
    return guard(out, [&] { return self(instance)->prepare(ctx); });
  }
  static std::uint32_t warmup(void* instance, fe_lifecycle_ctx* ctx, fe_error* out) noexcept {
    return guard(out, [&] { return self(instance)->warmup(ctx); });
  }
  static std::uint32_t start(void* instance, fe_lifecycle_ctx* ctx, fe_error* out) noexcept {
    return guard(out, [&] { return self(instance)->start(ctx); });
  }
  static std::uint32_t process(void* instance, fe_process_ctx* ctx, fe_error* out) noexcept {
    return guard(out, [&] { return self(instance)->process(ctx); });
  }
  static std::uint32_t flush(void* instance, fe_process_ctx* ctx, fe_error* out) noexcept {
    return guard(out, [&] { return self(instance)->flush(ctx); });
  }
  static std::uint32_t stop(void* instance, fe_lifecycle_ctx* ctx, std::uint32_t mode,
                            fe_error* out) noexcept {
    return guard(out, [&] { return self(instance)->stop(ctx, mode); });
  }
  static void on_cancel(void* instance) noexcept {
    guard_void([&] { self(instance)->on_cancel(); });
  }
  static std::uint32_t initialize_state(void* instance, fe_lifecycle_ctx* ctx,
                                        fe_error* out) noexcept {
    return guard(out, [&] { return self(instance)->initialize_state(ctx); });
  }
  static std::uint32_t snapshot(void* instance, fe_lifecycle_ctx* ctx, fe_error* out) noexcept {
    return guard(out, [&] { return self(instance)->snapshot(ctx); });
  }
  static std::uint32_t prepare_freeze(void* instance, fe_lifecycle_ctx* ctx,
                                      fe_error* out) noexcept {
    return guard(out, [&] { return self(instance)->prepare_freeze(ctx); });
  }
  static void abort_freeze(void* instance, fe_lifecycle_ctx* ctx) noexcept {
    guard_void([&] { self(instance)->abort_freeze(ctx); });
  }
  static std::uint32_t prepare_update(void* instance, const fe_config_update* update,
                                      fe_error* out) noexcept {
    return guard(out, [&] { return self(instance)->prepare_update(update); });
  }
  static void abort_update(void* instance, const fe_config_update* update) noexcept {
    guard_void([&] { self(instance)->abort_update(update); });
  }
  static std::uint32_t apply_update(void* instance, fe_lifecycle_ctx* ctx,
                                    const fe_config_update* update, fe_error* out) noexcept {
    return guard(out, [&] { return self(instance)->apply_update(ctx, update); });
  }
  static std::uint32_t invoke(void* instance, fe_operation_ctx* ctx, fe_error* out) noexcept {
    return guard(out, [&] { return self(instance)->invoke(ctx); });
  }
  static std::uint32_t validate(const fe_params* values, fe_error* out) noexcept {
    if constexpr ((Extensions<T>::value & kParamValidator) != 0U) {
      return guard(out, [&] { return T::validate_params(values); });
    } else {
      (void)values;
      (void)out;
      return FE_STATUS_OK;
    }
  }

  static const void* get_extension(const char* id) noexcept {
    constexpr unsigned kExt = Extensions<T>::value;
    static const fe_node_state_ext kStateExt = {sizeof(fe_node_state_ext), 0, &initialize_state,
                                                &snapshot};
    static const fe_node_freeze_ext kFreezeExt = {sizeof(fe_node_freeze_ext), 0, &prepare_freeze,
                                                  &abort_freeze};
    static const fe_node_config_update_ext kUpdateExt = {
        sizeof(fe_node_config_update_ext), 0, &prepare_update, &abort_update, &apply_update};
    static const fe_node_operations_ext kOperationsExt = {sizeof(fe_node_operations_ext), 0,
                                                          &invoke};
    static const fe_node_param_validator_ext kValidatorExt = {sizeof(fe_node_param_validator_ext),
                                                              0, &validate};
    if (id == nullptr) {
      return nullptr;
    }
    if ((kExt & kState) != 0U && std::strcmp(id, FE_NODE_EXT_STATE) == 0) {
      return &kStateExt;
    }
    if ((kExt & kFreeze) != 0U && std::strcmp(id, FE_NODE_EXT_FREEZE) == 0) {
      return &kFreezeExt;
    }
    if ((kExt & kConfigUpdate) != 0U && std::strcmp(id, FE_NODE_EXT_CONFIG_UPDATE) == 0) {
      return &kUpdateExt;
    }
    if ((kExt & kOperations) != 0U && std::strcmp(id, FE_NODE_EXT_OPERATIONS) == 0) {
      return &kOperationsExt;
    }
    if ((kExt & kParamValidator) != 0U && std::strcmp(id, FE_NODE_EXT_PARAM_VALIDATOR) == 0) {
      return &kValidatorExt;
    }
    return nullptr;
  }
};

template <typename... Types>
struct TypeList {
  static const fe_plugin_node_type* at(std::size_t index) noexcept;
};

}  // namespace detail

// The C function table of node type T (a Node subclass with a default constructor and a
// static describe()).
template <typename T>
const fe_plugin_node_type* node_type() noexcept {
  static_assert(std::is_base_of_v<Node, T>, "T must derive from fe::plugin::Node");
  using Th = detail::Thunks<T>;
  static const fe_plugin_node_type kType = {sizeof(fe_plugin_node_type),
                                            0,
                                            &Th::describe,
                                            &Th::create,
                                            &Th::destroy,
                                            &Th::configure,
                                            &Th::prepare,
                                            &Th::warmup,
                                            &Th::start,
                                            &Th::process,
                                            &Th::flush,
                                            &Th::stop,
                                            &Th::on_cancel,
                                            &Th::get_extension};
  return &kType;
}

namespace detail {

template <typename... Types>
const fe_plugin_node_type* TypeList<Types...>::at(std::size_t index) noexcept {
  static const std::array<const fe_plugin_node_type*, sizeof...(Types)> kTypes = {
      node_type<Types>()...};
  return index < kTypes.size() ? kTypes[index] : nullptr;
}

template <typename... Types>
struct ManifestFunctions {
  static std::uint32_t init(const fe_host_api* api, fe_host* host, fe_error* out) noexcept {
    if (api == nullptr || api->struct_size < sizeof(fe_host_api)) {
      set_error(out, "the host function table is older than this plugin's");
      return FE_STATUS_FAILED_PRECONDITION;
    }
    host_ref() = HostRef{api, host};
    return FE_STATUS_OK;
  }
  static void deinit() noexcept { host_ref() = HostRef{}; }
  static std::size_t count() noexcept { return sizeof...(Types); }
  static const fe_plugin_node_type* at(std::size_t index) noexcept {
    return TypeList<Types...>::at(index);
  }
};

}  // namespace detail

// The plugin's manifest with the compatibility fields of this build. `name`, `version` and
// `vendor` must be string literals (or otherwise outlive the library).
template <typename... Types>
const fe_plugin_manifest* manifest(const char* name, const char* version,
                                   const char* vendor) noexcept {
  using F = detail::ManifestFunctions<Types...>;
  static const fe_plugin_manifest kManifest = {sizeof(fe_plugin_manifest),
                                               FE_PLUGIN_ABI_VERSION,
                                               FE_PLUGIN_OS_CURRENT,
                                               FE_PLUGIN_ARCH_CURRENT,
                                               static_cast<std::uint32_t>(sizeof(void*)),
                                               FE_PLUGIN_BUILD_CURRENT,
                                               static_cast<std::uint32_t>(sizeof(fe_host_api)),
                                               0,
                                               nullptr,
                                               0,
                                               name,
                                               version,
                                               vendor,
                                               &F::init,
                                               &F::deinit,
                                               &F::count,
                                               &F::at,
                                               nullptr};
  return &kManifest;
}

}  // namespace fe::plugin

#if defined(__GNUC__) || defined(__clang__)
#pragma GCC visibility pop
#endif
