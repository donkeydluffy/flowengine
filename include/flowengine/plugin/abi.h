/* FlowEngine dynamic plugin ABI (PRD §15.2, FR-PLUGIN-001/002/010..013, NFR-COMP-002).
 *
 * Pure C (C99 and later, C++ through extern "C"): no C++ or standard-library types, no
 * exceptions, no third-party types. Only fixed-width integers, pointers, NUL-terminated
 * UTF-8 strings and function pointers cross the boundary.
 *
 * Versioning. FE_PLUGIN_ABI_VERSION is independent of the SDK version (flowengine/version.h).
 * Appending functions or fields to a table that carries a struct_size field is not an ABI
 * change: the reader checks struct_size before touching a later member. Any other change
 * (removing, reordering or retyping a member, changing a documented contract) increments
 * FE_PLUGIN_ABI_VERSION. The loader accepts the current and the previous ABI version and
 * rejects anything else before calling into the plugin (see docs/plugin-sdk.md).
 *
 * Loading (modelled on GStreamer's plugin description and CLAP's entry/extension query).
 * A plugin library exports one function, fe_plugin_entry (FE_PLUGIN_ENTRY), that returns
 * a static fe_plugin_manifest without side effects. The first two members of the manifest
 * (struct_size, abi_version) are frozen for every ABI version. The loader checks the
 * manifest (ABI version, platform, architecture, pointer size, build mode, host table size,
 * required host extensions) and only then calls init(). Node types are enumerated after
 * init(); optional capabilities are negotiated by querying extensions by ID on both sides
 * (fe_host_api::get_extension, fe_plugin_node_type::get_extension).
 *
 * Ownership (FR-PLUGIN-011). Memory is freed by the module that allocated it:
 *   borrowed  a handle or pointer received as a parameter or returned by a ctx_ / proc_ /
 *             op_ / params_ / packet_ query is valid until the plugin callback that
 *             received it returns (packet queries: as long as the packet handle). Never
 *             release it.
 *   owned     a handle returned by a *_retain, *_create, *_acquire, *_publish, *_finish or
 *             packet_payload_buffer function belongs to the plugin, which must give it back
 *             exactly once with the matching *_release / *_destroy function (or a consuming
 *             function). The host counts owned handles per plugin and refuses to unload
 *             the plugin while any is outstanding (FR-PLUGIN-013).
 *   consumed  lease_publish and builder_finish take the handle they receive; it must not
 *             be used again.
 * Payload bytes are never copied by these functions: packets and buffers are shared
 * references to host-owned, reference-counted storage (zero copy in-process).
 *
 * Errors. Every fallible function returns a status code (FE_STATUS_*, the values of
 * fe::StatusCode) and fills an optional fe_error message buffer. C++ exceptions must
 * never cross the boundary: plugin code catches them in its callbacks (the C++ helper
 * flowengine/plugin_sdk.h does) and host functions never throw.
 *
 * Threads. Host functions may be called from any thread. Context (ctx_, proc_, op_)
 * functions only with the context passed to the running callback, on that callback's
 * thread. Plugin callbacks follow the node's declared concurrency model, exactly as
 * fe::Node does (flowengine/node.h).
 */
/* C header: the C++ modernization and style checks of clang-tidy do not apply. */
/* NOLINTBEGIN */
#ifndef FLOWENGINE_PLUGIN_ABI_H_
#define FLOWENGINE_PLUGIN_ABI_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ---- Versions, export, platform identification ---- */

#define FE_PLUGIN_ABI_VERSION 1u

#if defined(_WIN32)
#define FE_PLUGIN_EXPORT __declspec(dllexport)
#elif defined(__GNUC__) || defined(__clang__)
#define FE_PLUGIN_EXPORT __attribute__((visibility("default")))
#else
#define FE_PLUGIN_EXPORT
#endif

#ifdef __cplusplus
#define FE_PLUGIN_EXTERN_C extern "C"
#else
#define FE_PLUGIN_EXTERN_C
#endif

/* Name of the exported entry function, and its declaration for plugin sources:
 *   FE_PLUGIN_ENTRY { return &my_manifest; }                                         */
#define FE_PLUGIN_ENTRY_SYMBOL "fe_plugin_entry"
#define FE_PLUGIN_ENTRY \
  FE_PLUGIN_EXTERN_C FE_PLUGIN_EXPORT const struct fe_plugin_manifest* fe_plugin_entry(void)

#define FE_PLUGIN_OS_UNKNOWN 0u
#define FE_PLUGIN_OS_WINDOWS 1u
#define FE_PLUGIN_OS_MACOS 2u
#define FE_PLUGIN_OS_LINUX 3u
#define FE_PLUGIN_OS_ANDROID 4u
#define FE_PLUGIN_OS_IOS 5u

#if defined(_WIN32)
#define FE_PLUGIN_OS_CURRENT FE_PLUGIN_OS_WINDOWS
#elif defined(__APPLE__) && defined(__ENVIRONMENT_IPHONE_OS_VERSION_MIN_REQUIRED__)
#define FE_PLUGIN_OS_CURRENT FE_PLUGIN_OS_IOS
#elif defined(__APPLE__)
#define FE_PLUGIN_OS_CURRENT FE_PLUGIN_OS_MACOS
#elif defined(__ANDROID__)
#define FE_PLUGIN_OS_CURRENT FE_PLUGIN_OS_ANDROID
#elif defined(__linux__)
#define FE_PLUGIN_OS_CURRENT FE_PLUGIN_OS_LINUX
#else
#define FE_PLUGIN_OS_CURRENT FE_PLUGIN_OS_UNKNOWN
#endif

#define FE_PLUGIN_ARCH_UNKNOWN 0u
#define FE_PLUGIN_ARCH_X86_64 1u
#define FE_PLUGIN_ARCH_ARM64 2u
#define FE_PLUGIN_ARCH_X86 3u
#define FE_PLUGIN_ARCH_ARM 4u
#define FE_PLUGIN_ARCH_RISCV64 5u

#if defined(__x86_64__) || defined(_M_X64) || defined(_M_AMD64)
#define FE_PLUGIN_ARCH_CURRENT FE_PLUGIN_ARCH_X86_64
#elif defined(__aarch64__) || defined(_M_ARM64)
#define FE_PLUGIN_ARCH_CURRENT FE_PLUGIN_ARCH_ARM64
#elif defined(__i386__) || defined(_M_IX86)
#define FE_PLUGIN_ARCH_CURRENT FE_PLUGIN_ARCH_X86
#elif defined(__arm__) || defined(_M_ARM)
#define FE_PLUGIN_ARCH_CURRENT FE_PLUGIN_ARCH_ARM
#elif defined(__riscv) && (__riscv_xlen == 64)
#define FE_PLUGIN_ARCH_CURRENT FE_PLUGIN_ARCH_RISCV64
#else
#define FE_PLUGIN_ARCH_CURRENT FE_PLUGIN_ARCH_UNKNOWN
#endif

/* Build mode: the C runtime flavour on MSVC (_DEBUG selects the debug CRT), NDEBUG
 * elsewhere. The loader rejects a plugin whose mode differs from the host's unless the
 * host disables that check explicitly. */
#define FE_PLUGIN_BUILD_RELEASE 1u
#define FE_PLUGIN_BUILD_DEBUG 2u

#if defined(_MSC_VER)
#if defined(_DEBUG)
#define FE_PLUGIN_BUILD_CURRENT FE_PLUGIN_BUILD_DEBUG
#else
#define FE_PLUGIN_BUILD_CURRENT FE_PLUGIN_BUILD_RELEASE
#endif
#elif defined(NDEBUG)
#define FE_PLUGIN_BUILD_CURRENT FE_PLUGIN_BUILD_RELEASE
#else
#define FE_PLUGIN_BUILD_CURRENT FE_PLUGIN_BUILD_DEBUG
#endif

/* ---- Status codes (values of fe::StatusCode) and error messages ---- */

#define FE_STATUS_OK 0u
#define FE_STATUS_CANCELLED 1u
#define FE_STATUS_UNKNOWN 2u
#define FE_STATUS_INVALID_ARGUMENT 3u
#define FE_STATUS_DEADLINE_EXCEEDED 4u
#define FE_STATUS_NOT_FOUND 5u
#define FE_STATUS_ALREADY_EXISTS 6u
#define FE_STATUS_PERMISSION_DENIED 7u
#define FE_STATUS_RESOURCE_EXHAUSTED 8u
#define FE_STATUS_FAILED_PRECONDITION 9u
#define FE_STATUS_ABORTED 10u
#define FE_STATUS_OUT_OF_RANGE 11u
#define FE_STATUS_UNIMPLEMENTED 12u
#define FE_STATUS_INTERNAL 13u
#define FE_STATUS_UNAVAILABLE 14u
#define FE_STATUS_DATA_LOSS 15u

#define FE_ERROR_MESSAGE_SIZE 512u

/* Message buffer owned by the caller and zero-initialized; the callee writes a
 * NUL-terminated message (truncated to fit) when it fails. May be NULL where documented. */
typedef struct fe_error {
  char message[FE_ERROR_MESSAGE_SIZE];
} fe_error;

/* ---- Opaque handles (host objects; see "Ownership" above) ---- */

typedef struct fe_host fe_host;                     /* one per loaded plugin library */
typedef struct fe_packet fe_packet;                 /* shared, immutable packet */
typedef struct fe_packet_builder fe_packet_builder; /* packet under construction */
typedef struct fe_buffer fe_buffer;                 /* shared, immutable payload buffer */
typedef struct fe_pool fe_pool;                     /* bounded buffer pool */
typedef struct fe_lease fe_lease;                   /* exclusive, writable buffer */
typedef struct fe_params fe_params;                 /* parameter values by ID */
typedef struct fe_lifecycle_ctx fe_lifecycle_ctx;   /* lifecycle call context */
typedef struct fe_process_ctx fe_process_ctx;       /* one activation (process/flush) */
typedef struct fe_operation_ctx fe_operation_ctx;   /* one operation invocation */
typedef struct fe_descriptor_builder fe_descriptor_builder;

/* ---- Values (parameters, metadata, operation results) ---- */

#define FE_VALUE_BOOL 0u
#define FE_VALUE_INT 1u
#define FE_VALUE_DOUBLE 2u
#define FE_VALUE_STRING 3u
#define FE_VALUE_INT_ARRAY 4u
#define FE_VALUE_DOUBLE_ARRAY 5u
#define FE_VALUE_STRING_ARRAY 6u

/* A tagged value. Only the members of `type` are meaningful: BOOL and INT use
 * int_value, DOUBLE double_value, STRING string (NUL-terminated, string_size bytes before
 * the NUL), the arrays `count` elements at ints / doubles / strings. Values the host
 * returns are borrowed. */
typedef struct fe_value {
  uint32_t type;
  uint32_t reserved;
  int64_t int_value;
  double double_value;
  const char* string;
  size_t string_size;
  const int64_t* ints;
  const double* doubles;
  const char* const* strings;
  size_t count;
} fe_value;

/* ---- Packets ---- */

/* Packet flags (fe::PacketFlags). */
#define FE_PACKET_FLAG_BARRIER 1u
#define FE_PACKET_FLAG_END_OF_STREAM 2u
#define FE_PACKET_FLAG_PARTIAL 4u
#define FE_PACKET_FLAG_REPLAY 8u
#define FE_PACKET_FLAG_WATERMARK 16u

/* fe::PacketHeader. Fixed layout for this ABI version. */
typedef struct fe_packet_header {
  uint64_t packet_id;
  uint64_t run_id;
  uint64_t graph_revision;
  uint32_t phase_id;
  uint32_t flags;
  uint64_t config_epoch;
  uint64_t membership_epoch;
  uint64_t stream_key;
  uint64_t sequence;
  int64_t event_time_ns;
  int64_t ingest_time_ns;
  uint32_t schema_id;
  uint32_t schema_version;
  uint64_t trace_id_high;
  uint64_t trace_id_low;
  uint64_t span_id;
  uint32_t trace_flags;
  uint32_t reserved;
} fe_packet_header;

#define FE_MAX_VIEW_RANK 4u

/* fe::ViewLayout: rank 0 = plain byte range. */
typedef struct fe_view_layout {
  uint32_t rank;
  uint32_t reserved;
  size_t element_size;
  size_t dims[FE_MAX_VIEW_RANK];
  size_t strides[FE_MAX_VIEW_RANK];
} fe_view_layout;

/* Memory domains (fe::MemoryDomain). */
#define FE_MEMORY_HOST_HEAP 0u

/* A payload of a packet (fe::BufferView); `data` is read-only and borrowed, and NULL for memory
   that is not host memory (fe::MemoryDomain::GpuDevice, which plugin ports cannot declare). */
typedef struct fe_payload_view {
  const uint8_t* data;
  size_t offset;
  size_t length;
  uint32_t plane;
  uint32_t memory_domain;
  uint64_t buffer_id;
  fe_view_layout layout;
} fe_payload_view;

typedef struct fe_buffer_info {
  const uint8_t* data;
  size_t size;
  size_t capacity;
  uint64_t buffer_id;
  uint32_t memory_domain;
  uint32_t use_count;
} fe_buffer_info;

typedef struct fe_pool_size_class {
  size_t block_size;
  uint32_t max_blocks;
  uint32_t preallocate;
} fe_pool_size_class;

typedef struct fe_pool_options {
  uint32_t struct_size;
  uint32_t reserved;
  const char* name;
  const fe_pool_size_class* classes;
  size_t class_count;
  /* Payload alignment, a power of two >= sizeof(void*); 0 = 64. */
  size_t alignment;
} fe_pool_options;

/* ---- Activations ---- */

/* fe::MatchInfo; group is FE_NO_INPUT_GROUP for source and flush activations, trigger_port
 * FE_NO_PORT when no port triggered. matcher and reason are fe::MatcherKind and
 * fe::MatchReason values. */
#define FE_NO_INPUT_GROUP ((size_t)-1)
#define FE_NO_PORT ((size_t)-1)

typedef struct fe_match_info {
  size_t group;
  const char* group_id;
  uint32_t matcher;
  uint32_t reason;
  size_t trigger_port;
  uint32_t partial;
  uint32_t defaulted;
  uint64_t key;
  int64_t time_ns;
  int64_t window_start_ns;
  int64_t window_end_ns;
  uint64_t barrier_id;
} fe_match_info;

/* fe::SourcePosition. */
typedef struct fe_source_position {
  uint64_t offset;
  uint64_t range_begin;
  uint64_t range_end;
  uint64_t total;
} fe_source_position;

/* Log levels (fe::LogLevel). */
#define FE_LOG_TRACE 0u
#define FE_LOG_DEBUG 1u
#define FE_LOG_INFO 2u
#define FE_LOG_WARN 3u
#define FE_LOG_ERROR 4u

/* fe::ConfigUpdate (prepare_update / abort_update / apply_update). mode is fe::UpdateMode,
 * boundary fe::EffectBoundary. */
typedef struct fe_config_update {
  uint32_t struct_size;
  uint32_t mode;
  uint64_t epoch;
  uint32_t boundary;
  uint32_t reserved;
  const fe_params* values;
  const char* const* changed;
  size_t changed_count;
} fe_config_update;

/* ---- Node descriptors (fe::NodeDescriptor, FR-PLUGIN-001) ----
 * Enumerated members take the values of the matching fe:: enum (flowengine/node.h,
 * config.h, input_group.h, state.h, source.h). Strings are copied by the host. */

#define FE_PORT_INPUT 0u
#define FE_PORT_OUTPUT 1u

typedef struct fe_node_info {
  uint32_t struct_size;
  uint32_t reserved;
  const char* type_id;
  const char* display_name;
  uint32_t version_major;
  uint32_t version_minor;
  uint32_t version_patch;
  uint32_t concurrency_model; /* fe::ConcurrencyModel */
  const char* implementation_version;
  uint32_t concurrency_limit;
  uint32_t thread_model;         /* fe::ThreadModel */
  uint32_t state_kind;           /* fe::StateKind */
  uint32_t state_schema_version; /* >= 1 */
  uint32_t may_block;
  uint32_t repeatable;
  uint32_t recovery;        /* fe::RecoveryCapability */
  uint32_t source_recovery; /* fe::SourceRecovery */
  /* Appended after ABI version 1 was fixed (NFR-DET-002); read only when struct_size covers
   * them, so a plugin built against the older header is deterministic. Zero-initialized
   * fields declare a deterministic node. */
  uint32_t determinism; /* fe::Determinism: 0 deterministic, 1 order only, 2 numeric, 3 arbitrary */
  uint32_t reserved2;
  double abs_tolerance; /* determinism 2 only: finite, >= 0 (fe::ComparisonTolerance) */
  double rel_tolerance;
  /* Appended for the Deadline Hint (FR-QOS-003, fe::DeadlineHint); read only when struct_size
   * covers them, so a plugin built against an older header declares no deadline. Zero-
   * initialized fields declare none. */
  int64_t deadline_budget_ns;    /* >= 0; 0 = none */
  uint32_t deadline_miss_policy; /* fe::DeadlineMissPolicy: 0 continue, 1 drop, 2 degrade, 3 fail */
  uint32_t reserved3;
} fe_node_info;

typedef struct fe_port_desc {
  uint32_t struct_size;
  uint32_t reserved;
  const char* id;
  const char* display_name;
  const char* data_type; /* NULL = any ("*") */
  uint32_t schema_id;
  uint32_t schema_version;
  uint32_t memory_domain; /* fe::MemoryDomain */
  uint32_t traffic_class; /* fe::TrafficClass */
  uint32_t required;      /* inputs */
  uint32_t fan_in;        /* inputs: fe::FanIn */
} fe_port_desc;

typedef struct fe_param_desc {
  uint32_t struct_size;
  uint32_t type; /* fe::ParamType */
  const char* id;
  const char* display_name;
  const fe_value* default_value; /* NULL = none */
  uint32_t has_min;
  uint32_t has_max;
  double min;
  double max;
  size_t max_items;
  const char* unit;
  const char* const* enum_values;
  size_t enum_count;
  const char* help;
  uint32_t sensitive;
  uint32_t update_mode; /* fe::UpdateMode */
  uint32_t category;    /* fe::ParamCategory */
  uint32_t immediate_safe;
} fe_param_desc;

typedef struct fe_operation_desc {
  uint32_t struct_size;
  uint32_t mode; /* fe::OperationMode */
  const char* id;
  const char* display_name;
  const char* help;
  const fe_param_desc* params;
  size_t param_count;
  const char* permission;
  const char* result_type;
  uint32_t idempotent;
  uint32_t reserved;
} fe_operation_desc;

/* A packet field read by a matcher (fe::PacketField): source is fe::PacketField::Source,
 * key the metadata key for FE_FIELD_METADATA. */
#define FE_FIELD_METADATA 0u
typedef struct fe_packet_field {
  uint32_t source;
  uint32_t reserved;
  const char* key;
} fe_packet_field;

/* Port roles (fe::PortRole) of the group's default configuration, by port. */
typedef struct fe_port_role {
  const char* port;
  uint32_t role;
  uint32_t reserved;
} fe_port_role;

/* An Input Group declared by the node type (fe::InputGroupDescriptor). The default
 * configuration covers the built-in matchers; a graph selects the instance's
 * configuration (NodeOptions::input_groups) within `matchers` and the limits as for local
 * node types. Custom matchers are not available to plugins in ABI version 1. Zero limits
 * keep the defaults of fe::InputGroupLimits. */
typedef struct fe_input_group_desc {
  uint32_t struct_size;
  uint32_t matcher; /* fe::MatcherKind of the default configuration */
  const char* id;
  const char* const* ports;
  size_t port_count;
  const uint32_t* matchers; /* allowed fe::MatcherKind values; count 0 = the default only */
  size_t matcher_count;
  const fe_port_role* roles;
  size_t role_count;
  const fe_packet_field* key_fields;
  size_t key_field_count;
  fe_packet_field timestamp_field; /* source FE_FIELD_METADATA with a NULL key = event time */
  const char* primary_port;
  int64_t tolerance_ns;
  int64_t timeout_ns;
  int64_t max_out_of_order_ns;
  uint32_t missing;   /* fe::MissingPolicy */
  uint32_t duplicate; /* fe::DuplicatePolicy */
  uint32_t late;      /* fe::LatePolicy */
  uint32_t overflow;  /* fe::OverflowPolicy */
  uint32_t epoch_rule;
  uint32_t watermark; /* fe::WatermarkSource */
  size_t max_packets; /* 0 = fe::InputGroupConfig default */
  size_t max_bytes;   /* 0 = fe::InputGroupConfig default */
  uint32_t allow_reuse;
  uint32_t reserved;
  size_t limit_max_packets;
  size_t limit_max_bytes;
} fe_input_group_desc;

/* ---- Host function table ----
 * Passed to fe_plugin_manifest::init. Functions are never NULL up to struct_size. */

typedef struct fe_host_api {
  uint32_t struct_size;
  uint32_t abi_version;

  /* Host extensions by ID (FR-PLUGIN-002); NULL when the host does not offer one. */
  const void* (*get_extension)(const fe_host* host, const char* id);
  /* Writes to the host's log sink (component = the plugin name). */
  void (*log)(const fe_host* host, uint32_t level, const char* message);

  /* Packets. */
  void (*packet_header)(const fe_packet* packet, fe_packet_header* out);
  size_t (*packet_payload_count)(const fe_packet* packet);
  uint32_t (*packet_payload)(const fe_packet* packet, size_t index, fe_payload_view* out);
  /* Owned handle to the buffer of payload `index`; NULL when out of range. */
  fe_buffer* (*packet_payload_buffer)(const fe_packet* packet, size_t index);
  size_t (*packet_metadata_count)(const fe_packet* packet);
  uint32_t (*packet_metadata_at)(const fe_packet* packet, size_t index, const char** key,
                                 fe_value* out);
  /* NOT_FOUND when absent. */
  uint32_t (*packet_metadata_get)(const fe_packet* packet, const char* key, fe_value* out);
  /* Owned handle to the same packet (shares it, copies nothing). */
  fe_packet* (*packet_retain)(const fe_packet* packet);
  void (*packet_release)(fe_packet* packet);

  /* Packet builders. A new builder has a zero header, no metadata and no payload. */
  fe_packet_builder* (*builder_create)(const fe_host* host);
  /* Starts from `packet`: header, metadata and payload views (shared, zero copy). */
  fe_packet_builder* (*builder_from_packet)(const fe_packet* packet);
  void (*builder_set_header)(fe_packet_builder* builder, const fe_packet_header* header);
  /* Appends [offset, offset + length) of `buffer` (shared, zero copy) with an optional
   * layout (NULL = byte range) and plane index. */
  uint32_t (*builder_add_payload)(fe_packet_builder* builder, const fe_buffer* buffer,
                                  size_t offset, size_t length, const fe_view_layout* layout,
                                  uint32_t plane, fe_error* error);
  /* Appends payload `index` of `packet` unchanged (shared, zero copy). */
  uint32_t (*builder_add_payload_of)(fe_packet_builder* builder, const fe_packet* packet,
                                     size_t index, fe_error* error);
  void (*builder_clear_payloads)(fe_packet_builder* builder);
  /* BOOL, INT, DOUBLE and STRING values. */
  uint32_t (*builder_set_metadata)(fe_packet_builder* builder, const char* key,
                                   const fe_value* value, fe_error* error);
  void (*builder_erase_metadata)(fe_packet_builder* builder, const char* key);
  /* Consumes the builder; returns an owned packet. */
  fe_packet* (*builder_finish)(fe_packet_builder* builder);
  void (*builder_destroy)(fe_packet_builder* builder);

  /* Buffers. */
  fe_buffer* (*buffer_retain)(const fe_buffer* buffer);
  void (*buffer_release)(fe_buffer* buffer);
  void (*buffer_info)(const fe_buffer* buffer, fe_buffer_info* out);

  /* Pools, created with the engine services (allocator, copy statistics) of the lifecycle
   * call; the pool must be released before the node instance is destroyed. Buffers it
   * handed out stay valid after the release. */
  fe_pool* (*pool_create)(fe_lifecycle_ctx* ctx, const fe_pool_options* options, fe_error* error);
  void (*pool_release)(fe_pool* pool);
  fe_lease* (*pool_acquire)(fe_pool* pool, size_t size, fe_error* error);
  uint8_t* (*lease_data)(fe_lease* lease);
  size_t (*lease_size)(const fe_lease* lease);
  size_t (*lease_capacity)(const fe_lease* lease);
  uint32_t (*lease_resize)(fe_lease* lease, size_t size, fe_error* error);
  /* Consumes the lease; returns an owned, immutable buffer. */
  fe_buffer* (*lease_publish)(fe_lease* lease);
  void (*lease_release)(fe_lease* lease);

  /* Parameter values (borrowed). */
  size_t (*params_count)(const fe_params* params);
  uint32_t (*params_at)(const fe_params* params, size_t index, const char** id, fe_value* out);
  uint32_t (*params_get)(const fe_params* params, const char* id, fe_value* out);

  /* Lifecycle contexts (configure excluded). */
  const char* (*ctx_instance_id)(const fe_lifecycle_ctx* ctx);
  void (*ctx_log)(const fe_lifecycle_ctx* ctx, uint32_t level, const char* message);
  const fe_params* (*ctx_config)(const fe_lifecycle_ctx* ctx, uint64_t* epoch);
  /* initialize_state: whether a checkpoint is restored, and its records. */
  uint32_t (*ctx_restoring)(const fe_lifecycle_ctx* ctx);
  uint64_t (*ctx_checkpoint_id)(const fe_lifecycle_ctx* ctx);
  size_t (*ctx_record_count)(const fe_lifecycle_ctx* ctx);
  uint32_t (*ctx_record_at)(const fe_lifecycle_ctx* ctx, size_t index, const char** name,
                            uint64_t* stream_key, const uint8_t** data, size_t* size);
  /* NOT_FOUND when absent. */
  uint32_t (*ctx_record_get)(const fe_lifecycle_ctx* ctx, const char* name, uint64_t stream_key,
                             const uint8_t** data, size_t* size);
  /* snapshot: writes a state record (copied); FAILED_PRECONDITION outside of snapshot. */
  uint32_t (*ctx_write_state)(fe_lifecycle_ctx* ctx, const char* name, uint64_t stream_key,
                              const uint8_t* data, size_t size, fe_error* error);

  /* Activations (process/flush). */
  const char* (*proc_instance_id)(const fe_process_ctx* ctx);
  void (*proc_log)(const fe_process_ctx* ctx, uint32_t level, const char* message);
  uint64_t (*proc_run_id)(const fe_process_ctx* ctx);
  const fe_params* (*proc_config)(const fe_process_ctx* ctx, uint64_t* epoch);
  uint32_t (*proc_is_flush)(const fe_process_ctx* ctx);
  void (*proc_match)(const fe_process_ctx* ctx, fe_match_info* out);
  size_t (*proc_input_count)(const fe_process_ctx* ctx, size_t port);
  /* Borrowed; NULL when absent. */
  const fe_packet* (*proc_input)(const fe_process_ctx* ctx, size_t port, size_t index);
  /* Sends `packet` (shared, zero copy; the caller keeps its handle) to output `port`, with
   * the semantics of fe::ProcessContext::emit. */
  uint32_t (*proc_emit)(fe_process_ctx* ctx, size_t port, const fe_packet* packet, fe_error* error);
  /* Emits a watermark for event time `time_ns`. */
  uint32_t (*proc_emit_watermark)(fe_process_ctx* ctx, size_t port, int64_t time_ns,
                                  fe_error* error);
  uint32_t (*proc_cancelled)(const fe_process_ctx* ctx);
  void (*proc_source_done)(fe_process_ctx* ctx);
  uint32_t (*proc_report_position)(fe_process_ctx* ctx, const fe_source_position* position,
                                   fe_error* error);

  /* Operation invocations. */
  const char* (*op_id)(const fe_operation_ctx* ctx);
  const fe_params* (*op_args)(const fe_operation_ctx* ctx);
  void (*op_log)(const fe_operation_ctx* ctx, uint32_t level, const char* message);
  uint32_t (*op_set_result)(fe_operation_ctx* ctx, const char* id, const fe_value* value,
                            fe_error* error);

  /* Descriptor builder (fe_plugin_node_type::describe). Each call checks its input and
   * returns INVALID_ARGUMENT with a message; the complete descriptor is validated as for
   * local node types when it is registered. */
  uint32_t (*desc_set_info)(fe_descriptor_builder* builder, const fe_node_info* info,
                            fe_error* error);
  uint32_t (*desc_add_port)(fe_descriptor_builder* builder, uint32_t direction,
                            const fe_port_desc* port, fe_error* error);
  uint32_t (*desc_add_param)(fe_descriptor_builder* builder, const fe_param_desc* param,
                             fe_error* error);
  uint32_t (*desc_add_operation)(fe_descriptor_builder* builder, const fe_operation_desc* operation,
                                 fe_error* error);
  uint32_t (*desc_add_input_group)(fe_descriptor_builder* builder, const fe_input_group_desc* group,
                                   fe_error* error);
} fe_host_api;

/* ---- Host extension: artifacts (FR-ART-005) ----
 * Reads a committed artifact by its handle, "artifact://<engine>/<id>" (flowengine/
 * artifact.h), during process() or flush(). Every host of this version offers the
 * extension; open() returns UNIMPLEMENTED where the activation cannot read artifacts: a
 * plugin loaded into the engine process, or a plugin host whose engine did not negotiate
 * artifact reads. The engine decides what may be read: the artifact's policy must allow
 * remote reads (remote_readable), and it must belong to the activation's Run or be
 * shareable across Runs (otherwise PERMISSION_DENIED); NOT_FOUND for an unknown artifact
 * or one of another engine, FAILED_PRECONDITION for a missing or damaged file.
 * A reader is an owned handle: close() it exactly once. It reads only while the activation
 * that opened it runs (later reads fail with FAILED_PRECONDITION). */
#define FE_HOST_EXT_ARTIFACTS "fe.host.artifacts.v1"

typedef struct fe_artifact_reader fe_artifact_reader;

#define FE_ARTIFACT_STORAGE_MEMORY 0u
#define FE_ARTIFACT_STORAGE_FILE 1u

/* Set struct_size to sizeof(fe_artifact_info) before info() fills it. Strings are borrowed
 * from the reader (valid until close()). */
typedef struct fe_artifact_info {
  uint32_t struct_size;
  uint32_t storage; /* FE_ARTIFACT_STORAGE_* */
  uint64_t id;
  uint64_t size;
  uint64_t checksum; /* 64-bit FNV-1a of the content */
  const char* name;
  const char* type;
  const char* sha256; /* 64 lowercase hex digits; "" when the engine has none */
} fe_artifact_info;

typedef struct fe_host_artifacts_ext {
  uint32_t struct_size;
  uint32_t reserved;
  /* Opens the artifact `handle` names for the activation of `ctx`. */
  uint32_t (*open)(fe_process_ctx* ctx, const char* handle, fe_artifact_reader** reader,
                   fe_error* error);
  void (*info)(const fe_artifact_reader* reader, fe_artifact_info* out);
  /* Reads the next bytes of the content, in order, into `data` (at most `capacity`);
   * `*size` receives how many, 0 at the end. Reaching the end verifies the content against
   * the artifact's checksums (SHA-256 where both sides have it): DATA_LOSS when it
   * differs. UNAVAILABLE when the activation was stopped or the engine went away,
   * DEADLINE_EXCEEDED when the engine did not answer in time. */
  uint32_t (*read)(fe_artifact_reader* reader, uint8_t* data, size_t capacity, size_t* size,
                   fe_error* error);
  void (*close)(fe_artifact_reader* reader);
} fe_host_artifacts_ext;

/* ---- Host extension: warmup reports (FR-NODE-014) ----
 * A node reports its estimated warmup duration and progress from warmup() (or, with a copy
 * of the ctx pointer, from a thread it started while warmup() runs; the ctx is valid only
 * until warmup() returns). The engine publishes the latest report as a WarmupProgress event
 * (at most one per node every 250 ms) and in the node's metrics; a node that never reports
 * stays Unknown. FAILED_PRECONDITION outside warmup(), and in a plugin host process (the
 * report does not cross the process boundary: such nodes stay Unknown). NULL from
 * get_extension on a host that predates it. */
#define FE_HOST_EXT_WARMUP "fe.host.warmup.v1"

typedef struct fe_host_warmup_ext {
  uint32_t struct_size;
  uint32_t reserved;
  /* The estimate of the whole warmup() call in nanoseconds (>= 0; INVALID_ARGUMENT when
   * negative). */
  uint32_t (*report_estimate)(fe_lifecycle_ctx* ctx, int64_t estimated_ns, fe_error* error);
  /* `done` of `total` work units finished; total 0 = unknown, INVALID_ARGUMENT when done >
   * a known total. */
  uint32_t (*report_progress)(fe_lifecycle_ctx* ctx, uint64_t done, uint64_t total,
                              fe_error* error);
} fe_host_warmup_ext;

/* ---- Host extension: activation deadlines (FR-QOS-003) ----
 * The Deadline Hint of the activation of `ctx`, during process(): whether it has a deadline,
 * how late it started (nanoseconds, 0 when on time) and whether it runs degraded (it missed
 * its deadline under the Degrade policy: take the cheaper path). In a plugin host process the
 * activation crosses the process boundary without them: no deadline, never degraded. NULL from
 * get_extension on a host that predates it. */
#define FE_HOST_EXT_DEADLINE "fe.host.deadline.v1"

typedef struct fe_host_deadline_ext {
  uint32_t struct_size;
  uint32_t reserved;
  /* Each output pointer may be NULL. */
  void (*activation)(const fe_process_ctx* ctx, uint32_t* has_deadline, int64_t* lateness_ns,
                     uint32_t* degraded);
} fe_host_deadline_ext;

/* ---- Node types provided by the plugin ----
 * `instance` is the plugin's object created by create(). Every function returning a status
 * may be NULL (OK without doing anything), except create, destroy and process. */

#define FE_STOP_GRACEFUL 0u
#define FE_STOP_IMMEDIATE 1u
#define FE_STOP_ABORT 2u

typedef struct fe_plugin_node_type {
  uint32_t struct_size;
  uint32_t reserved;
  /* Fills the descriptor through the host's desc_* functions. */
  uint32_t (*describe)(const fe_host_api* api, fe_descriptor_builder* builder, fe_error* error);
  /* Lifecycle step Create (called before configure, for every graph instance). */
  uint32_t (*create)(fe_host* host, void** instance, fe_error* error);
  /* Lifecycle step Destroy. */
  void (*destroy)(void* instance);
  uint32_t (*configure)(void* instance, const char* instance_id, const fe_params* values,
                        uint64_t config_epoch, fe_error* error);
  uint32_t (*prepare)(void* instance, fe_lifecycle_ctx* ctx, fe_error* error);
  uint32_t (*warmup)(void* instance, fe_lifecycle_ctx* ctx, fe_error* error);
  uint32_t (*start)(void* instance, fe_lifecycle_ctx* ctx, fe_error* error);
  uint32_t (*process)(void* instance, fe_process_ctx* ctx, fe_error* error);
  uint32_t (*flush)(void* instance, fe_process_ctx* ctx, fe_error* error);
  /* stop_mode: FE_STOP_*. */
  uint32_t (*stop)(void* instance, fe_lifecycle_ctx* ctx, uint32_t stop_mode, fe_error* error);
  /* May run concurrently with any other call of the instance; must not fail. */
  void (*on_cancel)(void* instance);
  /* Optional capabilities of the node type, by extension ID (FE_NODE_EXT_*). */
  const void* (*get_extension)(const char* id);
} fe_plugin_node_type;

/* Stateful node types (Checkpointable, Persistent, Keyed, FinalizeCache) must provide it. */
#define FE_NODE_EXT_STATE "fe.node.state.v1"
typedef struct fe_node_state_ext {
  uint32_t struct_size;
  uint32_t reserved;
  uint32_t (*initialize_state)(void* instance, fe_lifecycle_ctx* ctx, fe_error* error);
  uint32_t (*snapshot)(void* instance, fe_lifecycle_ctx* ctx, fe_error* error);
} fe_node_state_ext;

/* Finalize freeze participation (phase 1 and abort; artifacts are not exported by plugin
 * nodes in ABI version 1). */
#define FE_NODE_EXT_FREEZE "fe.node.freeze.v1"
typedef struct fe_node_freeze_ext {
  uint32_t struct_size;
  uint32_t reserved;
  uint32_t (*prepare_freeze)(void* instance, fe_lifecycle_ctx* ctx, fe_error* error);
  void (*abort_freeze)(void* instance, fe_lifecycle_ctx* ctx);
} fe_node_freeze_ext;

/* Runtime config transactions (fe::Node::prepare_update / abort_update / apply_update). */
#define FE_NODE_EXT_CONFIG_UPDATE "fe.node.config-update.v1"
typedef struct fe_node_config_update_ext {
  uint32_t struct_size;
  uint32_t reserved;
  uint32_t (*prepare_update)(void* instance, const fe_config_update* update, fe_error* error);
  void (*abort_update)(void* instance, const fe_config_update* update);
  uint32_t (*apply_update)(void* instance, fe_lifecycle_ctx* ctx, const fe_config_update* update,
                           fe_error* error);
} fe_node_config_update_ext;

/* Operations; required when the descriptor declares any. */
#define FE_NODE_EXT_OPERATIONS "fe.node.operations.v1"
typedef struct fe_node_operations_ext {
  uint32_t struct_size;
  uint32_t reserved;
  uint32_t (*invoke)(void* instance, fe_operation_ctx* ctx, fe_error* error);
} fe_node_operations_ext;

/* Semantic validation of a complete parameter set (fe::NodeDescriptor::validate_params). */
#define FE_NODE_EXT_PARAM_VALIDATOR "fe.node.param-validator.v1"
typedef struct fe_node_param_validator_ext {
  uint32_t struct_size;
  uint32_t reserved;
  uint32_t (*validate)(const fe_params* values, fe_error* error);
} fe_node_param_validator_ext;

/* ---- The plugin manifest ---- */

typedef struct fe_plugin_manifest {
  /* Frozen for every ABI version. */
  uint32_t struct_size;
  uint32_t abi_version; /* FE_PLUGIN_ABI_VERSION the plugin was built with */

  /* Compatibility (FR-PLUGIN-012): FE_PLUGIN_OS_CURRENT, FE_PLUGIN_ARCH_CURRENT,
   * sizeof(void*), FE_PLUGIN_BUILD_CURRENT and sizeof(fe_host_api) of the plugin's build. */
  uint32_t os;
  uint32_t arch;
  uint32_t pointer_size;
  uint32_t build_mode;
  uint32_t host_api_size;
  uint32_t reserved;
  /* Host extensions the plugin cannot work without; loading fails when one is missing. */
  const char* const* required_host_extensions;
  size_t required_host_extension_count;

  /* Identification: name (letters, digits, '.', '_', '-'), version and vendor. */
  const char* name;
  const char* version;
  const char* vendor;

  /* Called once after the checks; `api` and `host` stay valid until deinit returns. */
  uint32_t (*init)(const fe_host_api* api, fe_host* host, fe_error* error);
  /* Called once before the library is closed (never while node instances or owned
   * handles exist). */
  void (*deinit)(void);
  size_t (*node_type_count)(void);
  const fe_plugin_node_type* (*node_type)(size_t index);
  /* Plugin-level extensions by ID; may be NULL. */
  const void* (*get_extension)(const char* id);
} fe_plugin_manifest;

typedef const fe_plugin_manifest* (*fe_plugin_entry_fn)(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* FLOWENGINE_PLUGIN_ABI_H_ */
/* NOLINTEND */
