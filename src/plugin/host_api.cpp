// The host function table of the plugin C ABI (flowengine/plugin/abi.h). Every function is
// noexcept: no exception may unwind into plugin code. Owned handles are counted on their
// plugin's fe_host so unload can refuse while any is alive (FR-PLUGIN-013); payload bytes
// are never copied (handles share the engine's reference-counted buffers and packets).
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <memory>
#include <new>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/plugin/abi.h"
#include "flowengine/status.h"

#include "plugin/host.h"

// Host functions are noexcept because they are called from C; the only exceptions their
// bodies can raise are allocation failures, which terminate (as in fe_core, which builds
// without exceptions).
// NOLINTBEGIN(bugprone-exception-escape)

namespace fe::plugin_host {
namespace {

// ---- Errors ----

std::uint32_t report(const Status& status, fe_error* error) noexcept {
  if (status.ok()) {
    return FE_STATUS_OK;
  }
  write_error(error, status.message());
  return static_cast<std::uint32_t>(status.code());
}

std::uint32_t invalid(fe_error* error, std::string_view message) noexcept {
  write_error(error, message);
  return FE_STATUS_INVALID_ARGUMENT;
}

const char* text_or_empty(const char* text) noexcept {
  return text != nullptr ? text : "";
}

LogLevel log_level(std::uint32_t level) noexcept {
  return level <= static_cast<std::uint32_t>(LogLevel::Error) ? static_cast<LogLevel>(level)
                                                              : LogLevel::Error;
}

// ---- General ----

const void* get_extension(const fe_host* /*host*/, const char* id) noexcept {
  return host_extension(id);
}

void host_log(const fe_host* host, std::uint32_t level, const char* message) noexcept {
  if (host == nullptr) {
    return;
  }
  LogRecord record;
  record.level = log_level(level);
  record.component = host->name;
  record.message = text_or_empty(message);
  default_log_sink().write(record);
}

// ---- Packets ----

void packet_header(const fe_packet* packet, fe_packet_header* out) noexcept {
  if (packet == nullptr || out == nullptr) {
    return;
  }
  const PacketHeader& h = packet->ref->header();
  *out = fe_packet_header{};
  out->packet_id = h.packet_id;
  out->run_id = h.run_id;
  out->graph_revision = h.graph_revision;
  out->phase_id = h.phase_id;
  out->flags = static_cast<std::uint32_t>(h.flags);
  out->config_epoch = h.config_epoch;
  out->membership_epoch = h.membership_epoch;
  out->stream_key = h.stream_key;
  out->sequence = h.sequence;
  out->event_time_ns = h.event_time_ns;
  out->ingest_time_ns = h.ingest_time_ns;
  out->schema_id = h.schema_id;
  out->schema_version = h.schema_version;
  out->trace_id_high = h.trace.trace_id_high;
  out->trace_id_low = h.trace.trace_id_low;
  out->span_id = h.trace.span_id;
  out->trace_flags = h.trace.trace_flags;
}

PacketHeader from_c_header(const fe_packet_header& c) noexcept {
  PacketHeader h;
  h.packet_id = c.packet_id;
  h.run_id = c.run_id;
  h.graph_revision = c.graph_revision;
  h.phase_id = c.phase_id;
  h.flags = static_cast<PacketFlags>(c.flags);
  h.config_epoch = c.config_epoch;
  h.membership_epoch = c.membership_epoch;
  h.stream_key = c.stream_key;
  h.sequence = c.sequence;
  h.event_time_ns = c.event_time_ns;
  h.ingest_time_ns = c.ingest_time_ns;
  h.schema_id = c.schema_id;
  h.schema_version = c.schema_version;
  h.trace.trace_id_high = c.trace_id_high;
  h.trace.trace_id_low = c.trace_id_low;
  h.trace.span_id = c.span_id;
  h.trace.trace_flags = static_cast<std::uint8_t>(c.trace_flags);
  return h;
}

std::size_t packet_payload_count(const fe_packet* packet) noexcept {
  return packet != nullptr ? packet->ref->payload_count() : 0;
}

std::uint32_t packet_payload(const fe_packet* packet, std::size_t index,
                             fe_payload_view* out) noexcept {
  if (packet == nullptr || out == nullptr) {
    return FE_STATUS_INVALID_ARGUMENT;
  }
  if (index >= packet->ref->payload_count()) {
    return FE_STATUS_OUT_OF_RANGE;
  }
  const BufferView& view = packet->ref->payload(index);
  *out = fe_payload_view{};
  out->data = reinterpret_cast<const std::uint8_t*>(view.data());  // NOLINT(*-reinterpret-cast)
  out->offset = view.offset();
  out->length = view.length();
  out->plane = view.plane();
  out->memory_domain = static_cast<std::uint32_t>(view.memory_domain());
  out->buffer_id = view.buffer().buffer_id();
  const ViewLayout& layout = view.layout();
  out->layout.rank = layout.rank;
  out->layout.element_size = layout.element_size;
  for (std::size_t i = 0; i < kMaxViewRank; ++i) {
    out->layout.dims[i] = layout.dims[i];
    out->layout.strides[i] = layout.strides[i];
  }
  return FE_STATUS_OK;
}

fe_buffer* new_buffer(BufferHandle handle, const fe_host* host) noexcept {
  auto* buffer = new (std::nothrow) fe_buffer{std::move(handle), host};
  if (buffer != nullptr) {
    host->buffers.fetch_add(1);
  }
  return buffer;
}

fe_buffer* packet_payload_buffer(const fe_packet* packet, std::size_t index) noexcept {
  if (packet == nullptr || index >= packet->ref->payload_count()) {
    return nullptr;
  }
  return new_buffer(packet->ref->payload(index).buffer(), packet->host);
}

std::size_t packet_metadata_count(const fe_packet* packet) noexcept {
  return packet != nullptr ? packet->ref->metadata().size() : 0;
}

std::uint32_t packet_metadata_at(const fe_packet* packet, std::size_t index, const char** key,
                                 fe_value* out) noexcept {
  if (packet == nullptr) {
    return FE_STATUS_INVALID_ARGUMENT;
  }
  const auto& entries = packet->ref->metadata().entries();
  if (index >= entries.size()) {
    return FE_STATUS_OUT_OF_RANGE;
  }
  if (key != nullptr) {
    *key = entries[index].first.c_str();
  }
  if (out != nullptr) {
    *out = to_c_value(entries[index].second);
  }
  return FE_STATUS_OK;
}

std::uint32_t packet_metadata_get(const fe_packet* packet, const char* key,
                                  fe_value* out) noexcept {
  if (packet == nullptr || key == nullptr) {
    return FE_STATUS_INVALID_ARGUMENT;
  }
  const MetadataValue* value = packet->ref->metadata().find(key);
  if (value == nullptr) {
    return FE_STATUS_NOT_FOUND;
  }
  if (out != nullptr) {
    *out = to_c_value(*value);
  }
  return FE_STATUS_OK;
}

fe_packet* new_packet(PacketRef ref, const fe_host* host) noexcept {
  auto* packet = new (std::nothrow) fe_packet{std::move(ref), host};
  if (packet != nullptr) {
    host->packets.fetch_add(1);
  }
  return packet;
}

fe_packet* packet_retain(const fe_packet* packet) noexcept {
  return packet != nullptr ? new_packet(packet->ref, packet->host) : nullptr;
}

void packet_release(fe_packet* packet) noexcept {
  if (packet != nullptr) {
    const fe_host* host = packet->host;
    delete packet;
    host->packets.fetch_sub(1);
  }
}

// ---- Builders ----

fe_packet_builder* new_builder(Packet packet, const fe_host* host) noexcept {
  auto* builder = new (std::nothrow) fe_packet_builder{std::move(packet), host};
  if (builder != nullptr) {
    host->builders.fetch_add(1);
  }
  return builder;
}

fe_packet_builder* builder_create(const fe_host* host) noexcept {
  return host != nullptr ? new_builder(Packet(), host) : nullptr;
}

fe_packet_builder* builder_from_packet(const fe_packet* packet) noexcept {
  return packet != nullptr ? new_builder(*packet->ref, packet->host) : nullptr;
}

void builder_set_header(fe_packet_builder* builder, const fe_packet_header* header) noexcept {
  if (builder != nullptr && header != nullptr) {
    builder->packet.header() = from_c_header(*header);
  }
}

std::uint32_t add_view(fe_packet_builder* builder, Result<BufferView> view,
                       fe_error* error) noexcept {
  if (!view.ok()) {
    return report(view.status(), error);
  }
  return report(builder->packet.add_payload(std::move(view).value()), error);
}

std::uint32_t builder_add_payload(fe_packet_builder* builder, const fe_buffer* buffer,
                                  std::size_t offset, std::size_t length,
                                  const fe_view_layout* layout, std::uint32_t plane,
                                  fe_error* error) noexcept {
  if (builder == nullptr || buffer == nullptr) {
    return invalid(error, "builder_add_payload: null builder or buffer");
  }
  Result<BufferView> view = BufferView::create(buffer->handle, offset, length);
  if (view.ok() && layout != nullptr && layout->rank != 0) {
    if (layout->rank > kMaxViewRank) {
      return invalid(error, "builder_add_payload: layout rank above FE_MAX_VIEW_RANK");
    }
    ViewLayout converted;
    converted.rank = layout->rank;
    converted.element_size = layout->element_size;
    for (std::size_t i = 0; i < kMaxViewRank; ++i) {
      converted.dims[i] = layout->dims[i];
      converted.strides[i] = layout->strides[i];
    }
    view = view->with_layout(converted);
  }
  if (view.ok()) {
    view = view->with_plane(plane);
  }
  return add_view(builder, std::move(view), error);
}

std::uint32_t builder_add_payload_of(fe_packet_builder* builder, const fe_packet* packet,
                                     std::size_t index, fe_error* error) noexcept {
  if (builder == nullptr || packet == nullptr) {
    return invalid(error, "builder_add_payload_of: null builder or packet");
  }
  if (index >= packet->ref->payload_count()) {
    write_error(error, "builder_add_payload_of: payload index out of range");
    return FE_STATUS_OUT_OF_RANGE;
  }
  return report(builder->packet.add_payload(packet->ref->payload(index)), error);
}

void builder_clear_payloads(fe_packet_builder* builder) noexcept {
  if (builder != nullptr) {
    builder->packet.clear_payloads();
  }
}

std::uint32_t builder_set_metadata(fe_packet_builder* builder, const char* key,
                                   const fe_value* value, fe_error* error) noexcept {
  if (builder == nullptr || key == nullptr || value == nullptr) {
    return invalid(error, "builder_set_metadata: null argument");
  }
  Metadata& metadata = builder->packet.metadata();
  switch (value->type) {
    case FE_VALUE_BOOL:
      return report(metadata.set_bool(key, value->int_value != 0), error);
    case FE_VALUE_INT:
      return report(metadata.set_int(key, value->int_value), error);
    case FE_VALUE_DOUBLE:
      return report(metadata.set_double(key, value->double_value), error);
    case FE_VALUE_STRING:
      if (value->string == nullptr && value->string_size != 0) {
        return invalid(error, "builder_set_metadata: null string");
      }
      return report(
          metadata.set_string(key, std::string(text_or_empty(value->string), value->string_size)),
          error);
    default:
      return invalid(error,
                     "builder_set_metadata: metadata values are bool, int, double or "
                     "string");
  }
}

void builder_erase_metadata(fe_packet_builder* builder, const char* key) noexcept {
  if (builder != nullptr && key != nullptr) {
    builder->packet.metadata().erase(key);
  }
}

void builder_destroy(fe_packet_builder* builder) noexcept {
  if (builder != nullptr) {
    const fe_host* host = builder->host;
    delete builder;
    host->builders.fetch_sub(1);
  }
}

fe_packet* builder_finish(fe_packet_builder* builder) noexcept {
  if (builder == nullptr) {
    return nullptr;
  }
  // The packet is counted before the builder is released, so the plugin's handle count
  // never reads zero in between (unload checks it from another thread).
  fe_packet* packet =
      new_packet(std::make_shared<const Packet>(std::move(builder->packet)), builder->host);
  builder_destroy(builder);
  return packet;
}

// ---- Buffers ----

fe_buffer* buffer_retain(const fe_buffer* buffer) noexcept {
  return buffer != nullptr ? new_buffer(buffer->handle, buffer->host) : nullptr;
}

void buffer_release(fe_buffer* buffer) noexcept {
  if (buffer != nullptr) {
    const fe_host* host = buffer->host;
    delete buffer;
    host->buffers.fetch_sub(1);
  }
}

void buffer_info(const fe_buffer* buffer, fe_buffer_info* out) noexcept {
  if (buffer == nullptr || out == nullptr) {
    return;
  }
  const BufferHandle& handle = buffer->handle;
  *out = fe_buffer_info{};
  out->data = reinterpret_cast<const std::uint8_t*>(handle.data());  // NOLINT(*-reinterpret-cast)
  out->size = handle.size();
  out->capacity = handle.capacity();
  out->buffer_id = handle.buffer_id();
  out->memory_domain = static_cast<std::uint32_t>(handle.memory_domain());
  out->use_count = handle.use_count();
}

// ---- Pools and leases ----

fe_pool* pool_create(fe_lifecycle_ctx* ctx, const fe_pool_options* options,
                     fe_error* error) noexcept {
  if (ctx == nullptr || ctx->base == nullptr || options == nullptr ||
      options->struct_size < kAbiV1Size<fe_pool_options> ||
      (options->classes == nullptr && options->class_count != 0)) {
    invalid(error, "pool_create: null context or malformed options");
    return nullptr;
  }
  BufferPoolOptions pool_options;
  pool_options.name = options->name != nullptr ? options->name : ctx->host->name;
  for (std::size_t i = 0; i < options->class_count; ++i) {
    const fe_pool_size_class& c = options->classes[i];
    pool_options.size_classes.push_back({c.block_size, c.max_blocks, c.preallocate});
  }
  if (options->alignment != 0) {
    pool_options.alignment = options->alignment;
  }
  pool_options.hooks = ctx->base->hooks();
  Result<BufferPool> pool = BufferPool::create(std::move(pool_options));
  if (!pool.ok()) {
    report(pool.status(), error);
    return nullptr;
  }
  auto* handle = new (std::nothrow) fe_pool{std::move(pool).value(), ctx->host};
  if (handle != nullptr) {
    ctx->host->pools.fetch_add(1);
  }
  return handle;
}

void pool_release(fe_pool* pool) noexcept {
  if (pool != nullptr) {
    const fe_host* host = pool->host;
    delete pool;
    host->pools.fetch_sub(1);
  }
}

fe_lease* pool_acquire(fe_pool* pool, std::size_t size, fe_error* error) noexcept {
  if (pool == nullptr) {
    invalid(error, "pool_acquire: null pool");
    return nullptr;
  }
  Result<WritableLease> lease = pool->pool.acquire(size);
  if (!lease.ok()) {
    report(lease.status(), error);
    return nullptr;
  }
  auto* handle = new (std::nothrow) fe_lease{std::move(lease).value(), pool->host};
  if (handle != nullptr) {
    pool->host->leases.fetch_add(1);
  }
  return handle;
}

std::uint8_t* lease_data(fe_lease* lease) noexcept {
  return lease != nullptr ? reinterpret_cast<std::uint8_t*>(  // NOLINT(*-reinterpret-cast)
                                lease->lease.data())
                          : nullptr;
}

std::size_t lease_size(const fe_lease* lease) noexcept {
  return lease != nullptr ? lease->lease.size() : 0;
}

std::size_t lease_capacity(const fe_lease* lease) noexcept {
  return lease != nullptr ? lease->lease.capacity() : 0;
}

std::uint32_t lease_resize(fe_lease* lease, std::size_t size, fe_error* error) noexcept {
  if (lease == nullptr) {
    return invalid(error, "lease_resize: null lease");
  }
  return report(lease->lease.resize(size), error);
}

void lease_release(fe_lease* lease) noexcept {
  if (lease != nullptr) {
    const fe_host* host = lease->host;
    delete lease;
    host->leases.fetch_sub(1);
  }
}

fe_buffer* lease_publish(fe_lease* lease) noexcept {
  if (lease == nullptr) {
    return nullptr;
  }
  // Counted before the lease is released, as in builder_finish.
  fe_buffer* buffer = new_buffer(std::move(lease->lease).publish(), lease->host);
  lease_release(lease);
  return buffer;
}

// ---- Parameters ----

std::size_t params_count(const fe_params* params) noexcept {
  return params != nullptr && params->set != nullptr ? params->set->size() : 0;
}

std::uint32_t convert_param(const fe_params& params, const ParamValue& value,
                            fe_value* out) noexcept {
  if (std::holds_alternative<SecretRef>(value)) {
    // Configurations reach nodes with secrets resolved; an unresolved reference is never
    // shown to a plugin.
    return FE_STATUS_FAILED_PRECONDITION;
  }
  if (out != nullptr) {
    *out = to_c_value(value, params);
  }
  return FE_STATUS_OK;
}

std::uint32_t params_at(const fe_params* params, std::size_t index, const char** id,
                        fe_value* out) noexcept {
  if (params == nullptr || params->set == nullptr) {
    return FE_STATUS_INVALID_ARGUMENT;
  }
  const auto& entries = params->set->entries();
  if (index >= entries.size()) {
    return FE_STATUS_OUT_OF_RANGE;
  }
  auto it = entries.begin();
  std::advance(it, static_cast<std::ptrdiff_t>(index));
  if (id != nullptr) {
    *id = it->first.c_str();
  }
  return convert_param(*params, it->second, out);
}

std::uint32_t params_get(const fe_params* params, const char* id, fe_value* out) noexcept {
  if (params == nullptr || params->set == nullptr || id == nullptr) {
    return FE_STATUS_INVALID_ARGUMENT;
  }
  const ParamValue* value = params->set->find(id);
  if (value == nullptr) {
    return FE_STATUS_NOT_FOUND;
  }
  return convert_param(*params, *value, out);
}

// ---- Lifecycle contexts ----

const char* ctx_instance_id(const fe_lifecycle_ctx* ctx) noexcept {
  return ctx != nullptr ? ctx->instance_id : "";
}

void ctx_log(const fe_lifecycle_ctx* ctx, std::uint32_t level, const char* message) noexcept {
  if (ctx != nullptr && ctx->base != nullptr) {
    ctx->base->log(log_level(level), text_or_empty(message));
  }
}

const fe_params* ctx_config(const fe_lifecycle_ctx* ctx, std::uint64_t* epoch) noexcept {
  if (ctx == nullptr || ctx->base == nullptr) {
    return nullptr;
  }
  if (epoch != nullptr) {
    *epoch = ctx->base->config().epoch;
  }
  return &ctx->config;
}

std::uint32_t ctx_restoring(const fe_lifecycle_ctx* ctx) noexcept {
  return ctx != nullptr && ctx->restore != nullptr && ctx->restore->restoring() ? 1 : 0;
}

std::uint64_t ctx_checkpoint_id(const fe_lifecycle_ctx* ctx) noexcept {
  if (ctx == nullptr) {
    return 0;
  }
  if (ctx->restore != nullptr) {
    return ctx->restore->checkpoint_id();
  }
  return ctx->snapshot != nullptr ? ctx->snapshot->checkpoint_id() : 0;
}

std::size_t ctx_record_count(const fe_lifecycle_ctx* ctx) noexcept {
  return ctx != nullptr && ctx->restore != nullptr ? ctx->restore->records().size() : 0;
}

void set_record_out(const StateBlob& data, const std::uint8_t** out_data,
                    std::size_t* out_size) noexcept {
  if (out_data != nullptr) {
    *out_data = data.data();
  }
  if (out_size != nullptr) {
    *out_size = data.size();
  }
}

std::uint32_t ctx_record_at(const fe_lifecycle_ctx* ctx, std::size_t index, const char** name,
                            std::uint64_t* stream_key, const std::uint8_t** data,
                            std::size_t* size) noexcept {
  if (ctx == nullptr || ctx->restore == nullptr) {
    return FE_STATUS_FAILED_PRECONDITION;
  }
  const StateRecords& records = ctx->restore->records();
  if (index >= records.size()) {
    return FE_STATUS_OUT_OF_RANGE;
  }
  const StateRecord& record = records[index];
  if (name != nullptr) {
    *name = record.name.c_str();
  }
  if (stream_key != nullptr) {
    *stream_key = record.stream_key;
  }
  set_record_out(record.data, data, size);
  return FE_STATUS_OK;
}

std::uint32_t ctx_record_get(const fe_lifecycle_ctx* ctx, const char* name,
                             std::uint64_t stream_key, const std::uint8_t** data,
                             std::size_t* size) noexcept {
  if (ctx == nullptr || ctx->restore == nullptr || name == nullptr) {
    return ctx == nullptr || name == nullptr ? FE_STATUS_INVALID_ARGUMENT
                                             : FE_STATUS_FAILED_PRECONDITION;
  }
  const StateBlob* blob = ctx->restore->record(name, stream_key);
  if (blob == nullptr) {
    return FE_STATUS_NOT_FOUND;
  }
  set_record_out(*blob, data, size);
  return FE_STATUS_OK;
}

std::uint32_t ctx_write_state(fe_lifecycle_ctx* ctx, const char* name, std::uint64_t stream_key,
                              const std::uint8_t* data, std::size_t size,
                              fe_error* error) noexcept {
  if (ctx == nullptr || name == nullptr || (data == nullptr && size != 0)) {
    return invalid(error, "ctx_write_state: null argument");
  }
  if (ctx->snapshot == nullptr) {
    write_error(error, "ctx_write_state: not in a snapshot call");
    return FE_STATUS_FAILED_PRECONDITION;
  }
  const StateBlob blob(data, data + size);
  return report(ctx->snapshot->write_state(name, blob, stream_key), error);
}

// ---- Warmup reports (FE_HOST_EXT_WARMUP) ----

std::uint32_t warmup_report_estimate(fe_lifecycle_ctx* ctx, std::int64_t estimated_ns,
                                     fe_error* error) noexcept {
  if (ctx == nullptr || ctx->base == nullptr) {
    return invalid(error, "report_estimate: null context");
  }
  return report(ctx->base->report_warmup_estimate(estimated_ns), error);
}

std::uint32_t warmup_report_progress(fe_lifecycle_ctx* ctx, std::uint64_t done, std::uint64_t total,
                                     fe_error* error) noexcept {
  if (ctx == nullptr || ctx->base == nullptr) {
    return invalid(error, "report_progress: null context");
  }
  return report(ctx->base->report_warmup_progress(done, total), error);
}

// ---- Activation deadlines (FE_HOST_EXT_DEADLINE) ----

void deadline_activation(const fe_process_ctx* ctx, std::uint32_t* has_deadline,
                         std::int64_t* lateness_ns, std::uint32_t* degraded) noexcept {
  const bool known = ctx != nullptr && ctx->sink != nullptr;
  if (has_deadline != nullptr) {
    *has_deadline = known && ctx->sink->has_deadline() ? 1U : 0U;
  }
  if (lateness_ns != nullptr) {
    *lateness_ns = known ? ctx->sink->lateness_ns() : 0;
  }
  if (degraded != nullptr) {
    *degraded = known && ctx->sink->degraded() ? 1U : 0U;
  }
}

// ---- Activations ----

const char* proc_instance_id(const fe_process_ctx* ctx) noexcept {
  return ctx != nullptr ? ctx->instance_id : "";
}

void proc_log(const fe_process_ctx* ctx, std::uint32_t level, const char* message) noexcept {
  if (ctx != nullptr) {
    ctx->sink->log(log_level(level), text_or_empty(message));
  }
}

std::uint64_t proc_run_id(const fe_process_ctx* ctx) noexcept {
  return ctx != nullptr ? ctx->sink->run_id() : 0;
}

const fe_params* proc_config(const fe_process_ctx* ctx, std::uint64_t* epoch) noexcept {
  if (ctx == nullptr) {
    return nullptr;
  }
  if (epoch != nullptr) {
    *epoch = ctx->sink->config_epoch();
  }
  return &ctx->config;
}

std::uint32_t proc_is_flush(const fe_process_ctx* ctx) noexcept {
  return ctx != nullptr && ctx->sink->is_flush() ? 1 : 0;
}

void proc_match(const fe_process_ctx* ctx, fe_match_info* out) noexcept {
  if (ctx == nullptr || out == nullptr) {
    return;
  }
  const MatchInfo& match = ctx->sink->match();
  *out = fe_match_info{};
  out->group = match.group;
  out->group_id = ctx->group_id.c_str();
  out->matcher = static_cast<std::uint32_t>(match.matcher);
  out->reason = static_cast<std::uint32_t>(match.reason);
  out->trigger_port = match.trigger_port;
  out->partial = match.partial ? 1 : 0;
  out->defaulted = match.defaulted ? 1 : 0;
  out->key = match.key;
  out->time_ns = match.time_ns;
  out->window_start_ns = match.window_start_ns;
  out->window_end_ns = match.window_end_ns;
  out->barrier_id = match.barrier_id;
}

std::size_t proc_input_count(const fe_process_ctx* ctx, std::size_t port) noexcept {
  if (ctx == nullptr || port + 1 >= ctx->first_input.size()) {
    return 0;
  }
  return ctx->first_input[port + 1] - ctx->first_input[port];
}

const fe_packet* proc_input(const fe_process_ctx* ctx, std::size_t port,
                            std::size_t index) noexcept {
  if (ctx == nullptr || port + 1 >= ctx->first_input.size()) {
    return nullptr;
  }
  const std::size_t position = ctx->first_input[port] + index;
  return position < ctx->first_input[port + 1] ? &ctx->inputs[position] : nullptr;
}

std::uint32_t proc_emit(fe_process_ctx* ctx, std::size_t port, const fe_packet* packet,
                        fe_error* error) noexcept {
  if (ctx == nullptr || packet == nullptr) {
    return invalid(error, "proc_emit: null context or packet");
  }
  return report(ctx->sink->emit(port, packet->ref), error);
}

std::uint32_t proc_emit_watermark(fe_process_ctx* ctx, std::size_t port, std::int64_t time_ns,
                                  fe_error* error) noexcept {
  if (ctx == nullptr) {
    return invalid(error, "proc_emit_watermark: null context");
  }
  return report(ctx->sink->emit(port, std::make_shared<const Packet>(make_watermark(time_ns))),
                error);
}

std::uint32_t proc_cancelled(const fe_process_ctx* ctx) noexcept {
  return ctx != nullptr && ctx->sink->cancelled() ? 1 : 0;
}

void proc_source_done(fe_process_ctx* ctx) noexcept {
  if (ctx != nullptr) {
    ctx->sink->source_done();
  }
}

std::uint32_t proc_report_position(fe_process_ctx* ctx, const fe_source_position* position,
                                   fe_error* error) noexcept {
  if (ctx == nullptr || position == nullptr) {
    return invalid(error, "proc_report_position: null argument");
  }
  SourcePosition converted;
  converted.offset = position->offset;
  converted.range_begin = position->range_begin;
  converted.range_end = position->range_end;
  converted.total = position->total;
  return report(ctx->sink->report_position(converted), error);
}

// ---- Operations ----

const char* op_id(const fe_operation_ctx* ctx) noexcept {
  return ctx != nullptr ? ctx->operation.c_str() : "";
}

const fe_params* op_args(const fe_operation_ctx* ctx) noexcept {
  return ctx != nullptr ? &ctx->args : nullptr;
}

void op_log(const fe_operation_ctx* ctx, std::uint32_t level, const char* message) noexcept {
  if (ctx != nullptr) {
    ctx->ctx->log(log_level(level), text_or_empty(message));
  }
}

std::uint32_t op_set_result(fe_operation_ctx* ctx, const char* id, const fe_value* value,
                            fe_error* error) noexcept {
  if (ctx == nullptr || id == nullptr || value == nullptr) {
    return invalid(error, "op_set_result: null argument");
  }
  Result<ParamValue> converted = from_c_value(*value);
  if (!converted.ok()) {
    return report(converted.status(), error);
  }
  ctx->ctx->set_result(id, std::move(converted).value());
  return FE_STATUS_OK;
}

// ---- Artifacts (FE_HOST_EXT_ARTIFACTS) ----

std::uint32_t artifact_open(fe_process_ctx* ctx, const char* handle, fe_artifact_reader** reader,
                            fe_error* error) noexcept {
  if (ctx == nullptr || handle == nullptr || reader == nullptr) {
    return invalid(error, "artifacts open: null argument");
  }
  *reader = nullptr;
  Result<std::unique_ptr<ArtifactReader>> opened = ctx->sink->open_artifact(handle);
  if (!opened.ok()) {
    return report(opened.status(), error);
  }
  *reader = new (std::nothrow) fe_artifact_reader{std::move(opened).value(), ctx->host};
  if (*reader == nullptr) {
    write_error(error, "artifacts open: out of memory");
    return FE_STATUS_RESOURCE_EXHAUSTED;
  }
  if (ctx->host != nullptr) {
    ctx->host->readers.fetch_add(1);
  }
  return FE_STATUS_OK;
}

void artifact_info(const fe_artifact_reader* reader, fe_artifact_info* out) noexcept {
  if (reader == nullptr || out == nullptr || out->struct_size < sizeof(fe_artifact_info)) {
    return;
  }
  const ArtifactMeta& meta = reader->reader->meta();
  out->storage = meta.storage;
  out->id = meta.id;
  out->size = meta.size;
  out->checksum = meta.checksum;
  out->name = meta.name.c_str();
  out->type = meta.type.c_str();
  out->sha256 = meta.sha256.c_str();
}

std::uint32_t artifact_read(fe_artifact_reader* reader, std::uint8_t* data, std::size_t capacity,
                            std::size_t* size, fe_error* error) noexcept {
  if (reader == nullptr || size == nullptr || (data == nullptr && capacity != 0)) {
    return invalid(error, "artifacts read: null argument");
  }
  *size = 0;
  Result<std::size_t> read = reader->reader->read(data, capacity);
  if (!read.ok()) {
    return report(read.status(), error);
  }
  *size = *read;
  return FE_STATUS_OK;
}

void artifact_close(fe_artifact_reader* reader) noexcept {
  if (reader != nullptr) {
    const fe_host* host = reader->host;
    delete reader;
    if (host != nullptr) {
      host->readers.fetch_sub(1);
    }
  }
}

}  // namespace

const fe_host_api& host_api() noexcept {
  static const fe_host_api kApi = {
      sizeof(fe_host_api),
      FE_PLUGIN_ABI_VERSION,
      &get_extension,
      &host_log,
      &packet_header,
      &packet_payload_count,
      &packet_payload,
      &packet_payload_buffer,
      &packet_metadata_count,
      &packet_metadata_at,
      &packet_metadata_get,
      &packet_retain,
      &packet_release,
      &builder_create,
      &builder_from_packet,
      &builder_set_header,
      &builder_add_payload,
      &builder_add_payload_of,
      &builder_clear_payloads,
      &builder_set_metadata,
      &builder_erase_metadata,
      &builder_finish,
      &builder_destroy,
      &buffer_retain,
      &buffer_release,
      &buffer_info,
      &pool_create,
      &pool_release,
      &pool_acquire,
      &lease_data,
      &lease_size,
      &lease_capacity,
      &lease_resize,
      &lease_publish,
      &lease_release,
      &params_count,
      &params_at,
      &params_get,
      &ctx_instance_id,
      &ctx_log,
      &ctx_config,
      &ctx_restoring,
      &ctx_checkpoint_id,
      &ctx_record_count,
      &ctx_record_at,
      &ctx_record_get,
      &ctx_write_state,
      &proc_instance_id,
      &proc_log,
      &proc_run_id,
      &proc_config,
      &proc_is_flush,
      &proc_match,
      &proc_input_count,
      &proc_input,
      &proc_emit,
      &proc_emit_watermark,
      &proc_cancelled,
      &proc_source_done,
      &proc_report_position,
      &op_id,
      &op_args,
      &op_log,
      &op_set_result,
      &desc_set_info,
      &desc_add_port,
      &desc_add_param,
      &desc_add_operation,
      &desc_add_input_group,
  };
  return kApi;
}

const void* host_extension(const char* id) noexcept {
  // Offered by every host: whether an activation can read artifacts is known only when it
  // runs (a plugin host's engine negotiates it per connection), so open() says.
  static const fe_host_artifacts_ext kArtifacts = {
      sizeof(fe_host_artifacts_ext),
      0,
      &artifact_open,
      &artifact_info,
      &artifact_read,
      &artifact_close,
  };
  static const fe_host_warmup_ext kWarmup = {
      sizeof(fe_host_warmup_ext),
      0,
      &warmup_report_estimate,
      &warmup_report_progress,
  };
  if (id != nullptr && std::strcmp(id, FE_HOST_EXT_ARTIFACTS) == 0) {
    return &kArtifacts;
  }
  static const fe_host_deadline_ext kDeadline = {
      sizeof(fe_host_deadline_ext),
      0,
      &deadline_activation,
  };
  if (id != nullptr && std::strcmp(id, FE_HOST_EXT_WARMUP) == 0) {
    return &kWarmup;
  }
  if (id != nullptr && std::strcmp(id, FE_HOST_EXT_DEADLINE) == 0) {
    return &kDeadline;
  }
  return nullptr;
}

Status plugin_status(std::uint32_t code, const fe_error& error, std::string_view what) {
  if (code == FE_STATUS_OK) {
    return {};
  }
  // The plugin's buffer may lack its terminator.
  const char* end = std::find(std::begin(error.message), std::end(error.message), '\0');
  const auto length = static_cast<std::size_t>(end - std::begin(error.message));
  std::string message(what);
  message += ": ";
  message += length != 0 ? std::string(&error.message[0], length) : std::string("no message");
  if (code > FE_STATUS_DATA_LOSS) {
    return internal_error(message + " (unknown status code " + std::to_string(code) + ")");
  }
  return {static_cast<StatusCode>(code), std::move(message)};
}

fe_value to_c_value(const ParamValue& value, const fe_params& params) {
  fe_value out{};
  std::visit(
      [&out, &params](const auto& v) {
        using T = std::decay_t<decltype(v)>;
        if constexpr (std::is_same_v<T, bool>) {
          out.type = FE_VALUE_BOOL;
          out.int_value = v ? 1 : 0;
        } else if constexpr (std::is_same_v<T, std::int64_t>) {
          out.type = FE_VALUE_INT;
          out.int_value = v;
        } else if constexpr (std::is_same_v<T, double>) {
          out.type = FE_VALUE_DOUBLE;
          out.double_value = v;
        } else if constexpr (std::is_same_v<T, std::string>) {
          out.type = FE_VALUE_STRING;
          out.string = v.c_str();
          out.string_size = v.size();
        } else if constexpr (std::is_same_v<T, std::vector<std::int64_t>>) {
          out.type = FE_VALUE_INT_ARRAY;
          out.ints = v.data();
          out.count = v.size();
        } else if constexpr (std::is_same_v<T, std::vector<double>>) {
          out.type = FE_VALUE_DOUBLE_ARRAY;
          out.doubles = v.data();
          out.count = v.size();
        } else if constexpr (std::is_same_v<T, std::vector<std::string>>) {
          // The pointer array lives as long as the parameter view.
          std::vector<const char*>& pointers = params.scratch.emplace_back();
          pointers.reserve(v.size());
          for (const std::string& item : v) {
            pointers.push_back(item.c_str());
          }
          out.type = FE_VALUE_STRING_ARRAY;
          out.strings = pointers.data();
          out.count = v.size();
        } else {
          // SecretRef: never shown (params_at/params_get refuse it before converting).
          out.type = FE_VALUE_STRING;
        }
      },
      value);
  return out;
}

fe_value to_c_value(const MetadataValue& value) {
  fe_value out{};
  if (const auto* b = std::get_if<bool>(&value)) {
    out.type = FE_VALUE_BOOL;
    out.int_value = *b ? 1 : 0;
  } else if (const auto* i = std::get_if<std::int64_t>(&value)) {
    out.type = FE_VALUE_INT;
    out.int_value = *i;
  } else if (const auto* d = std::get_if<double>(&value)) {
    out.type = FE_VALUE_DOUBLE;
    out.double_value = *d;
  } else if (const auto* s = std::get_if<std::string>(&value)) {
    out.type = FE_VALUE_STRING;
    out.string = s->c_str();
    out.string_size = s->size();
  }
  return out;
}

Result<ParamValue> from_c_value(const fe_value& value) {
  switch (value.type) {
    case FE_VALUE_BOOL:
      return ParamValue(value.int_value != 0);
    case FE_VALUE_INT:
      return ParamValue(value.int_value);
    case FE_VALUE_DOUBLE:
      return ParamValue(value.double_value);
    case FE_VALUE_STRING:
      if (value.string == nullptr && value.string_size != 0) {
        return invalid_argument_error("string value without characters");
      }
      return ParamValue(std::string(text_or_empty(value.string), value.string_size));
    case FE_VALUE_INT_ARRAY:
      if (value.ints == nullptr && value.count != 0) {
        return invalid_argument_error("integer array without elements");
      }
      return ParamValue(std::vector<std::int64_t>(value.ints, value.ints + value.count));
    case FE_VALUE_DOUBLE_ARRAY:
      if (value.doubles == nullptr && value.count != 0) {
        return invalid_argument_error("double array without elements");
      }
      return ParamValue(std::vector<double>(value.doubles, value.doubles + value.count));
    case FE_VALUE_STRING_ARRAY: {
      if (value.strings == nullptr && value.count != 0) {
        return invalid_argument_error("string array without elements");
      }
      std::vector<std::string> strings;
      strings.reserve(value.count);
      for (std::size_t i = 0; i < value.count; ++i) {
        if (value.strings[i] == nullptr) {
          return invalid_argument_error("null string in a string array");
        }
        strings.emplace_back(value.strings[i]);
      }
      return ParamValue(std::move(strings));
    }
    default:
      return invalid_argument_error("unknown value type " + std::to_string(value.type));
  }
}

}  // namespace fe::plugin_host

// NOLINTEND(bugprone-exception-escape)
