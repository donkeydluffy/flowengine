// Test plugin "fe.test" (C++ through flowengine/plugin_sdk.h). Built as a shared library
// that links nothing from FlowEngine: everything it uses comes through the host table.
//   fe.test.forward   forwards its input unchanged (zero copy), up to 4 activations at once
//   fe.test.hold      forwards its input and keeps the last `keep` packets as owned handles
//   fe.test.annotate  forwards a new packet sharing the input's payloads, with metadata
//   fe.test.produce   source: fills pooled buffers and emits `count` packets
//   fe.test.counter   Checkpointable: counts packets and sums sequence x scale; operations,
//                     a parameter validator and config updates
//   fe.test.throw     throws a C++ exception from process()
//   fe.test.join      two inputs in one declared Input Group; pairs payloads (zero copy)
//   fe.test.stash     on destroy, keeps its last packet in a library-wide stash that the
//                     operation release_stash frees (holds the library loaded meanwhile)
//   fe.test.slow      forwards its input after `delay_ms` (returning early once cancelled);
//                     aborts the process on the packet whose sequence is `crash_at` (for
//                     plugin host crash tests only) and logs every packet when `verbose`;
//                     per packet, holds `open_files` more open files meanwhile (failing
//                     when one cannot be opened) and first writes `write_bytes` bytes to
//                     the file at `path` (resource limit tests); with `raise_xfsz`, first sends
//                     SIGXFSZ to its own process as the kernel does for a write past the file
//                     size limit, then fails with ResourceExhausted; with `escape`, first tries
//                     what a sandbox refuses (D13) and fails with PermissionDenied and the OS
//                     error when refused: "write" or "read" the file at `path`, "connect" to
//                     TCP `port` on 127.0.0.1, "unix" to the Unix socket at `path`, "exec"
//                     /bin/sh, "signal" its parent (SIGCONT), "ptrace" (Linux:
//                     PTRACE_TRACEME)
//   fe.test.read-artifact  per input packet, reads the artifact named by `handle` (or the
//                     input's "handle" metadata) through the artifacts host extension,
//                     `read_bytes` per read (with `delay_ms`, it logs "read <bytes so far>"
//                     and waits after each read; with `twice`, a second reader of the same
//                     artifact reads interleaved and must read the same bytes), and emits
//                     one packet: the content as its payload, metadata "code" and "message"
//                     (the status of open or read), "size" and "sha256" (from the info)
#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/plugin/abi.h"
#include "flowengine/plugin_sdk.h"

#ifndef _WIN32
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <spawn.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sys/ptrace.h>
#endif

#ifndef _WIN32
// POSIX declares it in no header.
extern char** environ;  // NOLINT(readability-redundant-declaration, *-non-const-global-variables)
#endif

namespace {

namespace sdk = fe::plugin;
using sdk::Status;

constexpr std::uint32_t kReentrant = 0;
constexpr std::uint32_t kMaxConcurrency = 3;
constexpr std::uint32_t kCheckpointable = 2;
constexpr std::uint32_t kParamInt = 1;
constexpr std::uint32_t kParamString = 3;
constexpr std::uint32_t kHot = 0;
constexpr std::uint32_t kMatcherZip = 0;
constexpr std::uint32_t kMatcherExactKey = 1;
constexpr std::uint32_t kFieldStreamKey = 2;

Status add_port(fe_descriptor_builder* b, std::uint32_t direction, const char* id) {
  fe_error error{};
  const fe_port_desc port = sdk::port(id, "test.frame");
  return sdk::check(sdk::api().desc_add_port(b, direction, &port, &error), error);
}

Status set_info(fe_descriptor_builder* b, const fe_node_info& info) {
  fe_error error{};
  return sdk::check(sdk::api().desc_set_info(b, &info, &error), error);
}

Status emit(fe_process_ctx* ctx, std::size_t port, const fe_packet* packet) {
  fe_error error{};
  const std::uint32_t code = sdk::api().proc_emit(ctx, port, packet, &error);
  // A cancelled run refuses packets; that is not this node's failure.
  return code == FE_STATUS_CANCELLED ? Status{} : sdk::check(code, error);
}

// ---- fe.test.forward ----

class Forward : public sdk::Node {
 public:
  static Status describe(const fe_host_api& /*api*/, fe_descriptor_builder* b) {
    fe_node_info info = sdk::node_info("fe.test.forward", 1, 2, 3);
    info.display_name = "Forward";
    info.implementation_version = "test-build";
    info.concurrency_model = kMaxConcurrency;
    info.concurrency_limit = 4;
    Status s = set_info(b, info);
    if (s.ok()) {
      s = add_port(b, FE_PORT_INPUT, "in");
    }
    if (s.ok()) {
      s = add_port(b, FE_PORT_OUTPUT, "out");
    }
    return s;
  }

  Status process(fe_process_ctx* ctx) override {
    const fe_packet* in = sdk::api().proc_input(ctx, 0, 0);
    return in != nullptr ? emit(ctx, 0, in) : Status{};
  }
};

// ---- fe.test.numeric, fe.test.old-abi ----

Status describe_forwarder(fe_descriptor_builder* b, const fe_node_info& info) {
  Status s = set_info(b, info);
  if (s.ok()) {
    s = add_port(b, FE_PORT_INPUT, "in");
  }
  if (s.ok()) {
    s = add_port(b, FE_PORT_OUTPUT, "out");
  }
  return s;
}

// A forwarder that declares its output numeric with a tolerance (NFR-DET-002).
class NumericForward : public Forward {
 public:
  static Status describe(const fe_host_api& /*api*/, fe_descriptor_builder* b) {
    fe_node_info info = sdk::node_info("fe.test.numeric", 1, 0, 0);
    info.determinism = 2;  // Numeric
    info.abs_tolerance = 1e-3;
    info.rel_tolerance = 1e-6;
    return describe_forwarder(b, info);
  }
};

// A forwarder from a plugin built against the version 1 header: its fe_node_info ends before
// the determinism members, which hold arbitrary values the host must not read.
class OldAbiForward : public Forward {
 public:
  static Status describe(const fe_host_api& /*api*/, fe_descriptor_builder* b) {
    fe_node_info info = sdk::node_info("fe.test.old-abi", 1, 0, 0);
    info.determinism = 3;  // Arbitrary
    info.abs_tolerance = 5.0;
    info.struct_size = offsetof(fe_node_info, determinism);
    return describe_forwarder(b, info);
  }
};

// ---- fe.test.deadline, fe.test.e6-abi ----

// A forwarder that declares a Deadline Hint (FR-QOS-003) and reports what the host's deadline
// extension says of each activation in the metadata of its output: "has_deadline",
// "lateness_ns" and "degraded".
class DeadlineForward : public sdk::Node {
 public:
  static Status describe(const fe_host_api& /*api*/, fe_descriptor_builder* b) {
    fe_node_info info = sdk::node_info("fe.test.deadline", 1, 0, 0);
    info.deadline_budget_ns = 5000000;
    info.deadline_miss_policy = 2;  // Degrade
    return describe_forwarder(b, info);
  }
  Status process(fe_process_ctx* ctx) override {
    const fe_host_api& api = sdk::api();
    const fe_packet* in = api.proc_input(ctx, 0, 0);
    if (in == nullptr) {
      return {};
    }
    const sdk::ActivationDeadline deadline = sdk::activation_deadline(ctx);
    sdk::OwnedBuilder builder(api.builder_from_packet(in));
    const std::pair<const char*, std::int64_t> fields[] = {
        {"has_deadline", deadline.has_deadline ? 1 : 0},
        {"lateness_ns", deadline.lateness_ns},
        {"degraded", deadline.degraded ? 1 : 0}};
    for (const auto& [key, number] : fields) {
      fe_error error{};
      const fe_value value = sdk::int_value(number);
      const Status s =
          sdk::check(api.builder_set_metadata(builder.get(), key, &value, &error), error);
      if (!s.ok()) {
        return s;
      }
    }
    const sdk::OwnedPacket out(api.builder_finish(builder.release()));
    return emit(ctx, 0, out.get());
  }
};

// A forwarder from a plugin built against the header of the determinism declaration (E6): its
// fe_node_info ends before the Deadline Hint members, which hold values the host must not read.
class E6AbiForward : public Forward {
 public:
  static Status describe(const fe_host_api& /*api*/, fe_descriptor_builder* b) {
    fe_node_info info = sdk::node_info("fe.test.e6-abi", 1, 0, 0);
    info.determinism = 2;  // Numeric
    info.abs_tolerance = 0.5;
    info.deadline_budget_ns = -3;
    info.deadline_miss_policy = 9;
    info.struct_size = offsetof(fe_node_info, deadline_budget_ns);
    return describe_forwarder(b, info);
  }
};

// ---- fe.test.hold ----

class Hold : public sdk::Node {
 public:
  static Status describe(const fe_host_api& /*api*/, fe_descriptor_builder* b) {
    Status s = set_info(b, sdk::node_info("fe.test.hold", 1, 0, 0));
    if (s.ok()) {
      s = add_port(b, FE_PORT_INPUT, "in");
    }
    if (s.ok()) {
      s = add_port(b, FE_PORT_OUTPUT, "out");
    }
    if (s.ok()) {
      fe_param_desc keep = sdk::param("keep", kParamInt);
      const fe_value fallback = sdk::int_value(4);
      keep.default_value = &fallback;
      fe_error error{};
      s = sdk::check(sdk::api().desc_add_param(b, &keep, &error), error);
    }
    return s;
  }

  Status configure(const char* /*id*/, const fe_params* values, std::uint64_t /*epoch*/) override {
    keep_ = static_cast<std::size_t>(sdk::get_int(values, "keep", 4));
    return {};
  }

  Status process(fe_process_ctx* ctx) override {
    const fe_packet* in = sdk::api().proc_input(ctx, 0, 0);
    if (in == nullptr) {
      return {};
    }
    held_.emplace_back(sdk::api().packet_retain(in));
    while (held_.size() > keep_) {
      held_.pop_front();
    }
    // Emit through the owned handle (it shares the same packet).
    return emit(ctx, 0, held_.back().get());
  }

  Status stop(fe_lifecycle_ctx* /*ctx*/, std::uint32_t /*mode*/) override {
    held_.clear();
    return {};
  }

 private:
  std::size_t keep_ = 4;
  std::deque<sdk::OwnedPacket> held_;
};

// ---- fe.test.annotate ----

class Annotate : public sdk::Node {
 public:
  static Status describe(const fe_host_api& /*api*/, fe_descriptor_builder* b) {
    fe_node_info info = sdk::node_info("fe.test.annotate", 1, 0, 0);
    info.concurrency_model = kReentrant;
    Status s = set_info(b, info);
    if (s.ok()) {
      s = add_port(b, FE_PORT_INPUT, "in");
    }
    if (s.ok()) {
      s = add_port(b, FE_PORT_OUTPUT, "out");
    }
    return s;
  }

  Status process(fe_process_ctx* ctx) override {
    const fe_host_api& api = sdk::api();
    const fe_packet* in = api.proc_input(ctx, 0, 0);
    if (in == nullptr) {
      return {};
    }
    // Read the payload in place: the first byte is reported as metadata.
    std::int64_t first = -1;
    fe_payload_view view{};
    if (api.packet_payload_count(in) > 0 && api.packet_payload(in, 0, &view) == FE_STATUS_OK &&
        view.length > 0) {
      first = view.data[0];
    }
    sdk::OwnedBuilder builder(api.builder_from_packet(in));
    fe_error error{};
    const fe_value seen = sdk::int_value(first);
    Status s =
        sdk::check(api.builder_set_metadata(builder.get(), "fe.test.first", &seen, &error), error);
    if (!s.ok()) {
      return s;
    }
    const sdk::OwnedPacket out(api.builder_finish(builder.release()));
    return emit(ctx, 0, out.get());
  }
};

// ---- fe.test.produce ----

class Produce : public sdk::Node {
 public:
  static Status describe(const fe_host_api& /*api*/, fe_descriptor_builder* b) {
    Status s = set_info(b, sdk::node_info("fe.test.produce", 1, 0, 0));
    if (s.ok()) {
      s = add_port(b, FE_PORT_OUTPUT, "out");
    }
    for (const char* id : {"count", "bytes"}) {
      if (s.ok()) {
        fe_param_desc p = sdk::param(id, kParamInt);
        const fe_value fallback = sdk::int_value(std::strcmp(id, "count") == 0 ? 10 : 1024);
        p.default_value = &fallback;
        fe_error error{};
        s = sdk::check(sdk::api().desc_add_param(b, &p, &error), error);
      }
    }
    return s;
  }

  Status configure(const char* /*id*/, const fe_params* values, std::uint64_t /*epoch*/) override {
    count_ = static_cast<std::uint64_t>(sdk::get_int(values, "count", 10));
    bytes_ = static_cast<std::size_t>(sdk::get_int(values, "bytes", 1024));
    return {};
  }

  Status prepare(fe_lifecycle_ctx* ctx) override {
    const fe_pool_size_class size_class{bytes_, 64, 0};
    fe_pool_options options{};
    options.struct_size = sizeof(options);
    options.name = "fe.test.produce";
    options.classes = &size_class;
    options.class_count = 1;
    fe_error error{};
    pool_.reset(sdk::api().pool_create(ctx, &options, &error));
    return pool_ ? Status{} : sdk::error(FE_STATUS_RESOURCE_EXHAUSTED, error.message);
  }

  Status start(fe_lifecycle_ctx* /*ctx*/) override {
    next_ = 0;
    return {};
  }

  Status process(fe_process_ctx* ctx) override {
    const fe_host_api& api = sdk::api();
    if (next_ >= count_) {
      api.proc_source_done(ctx);
      return {};
    }
    const std::uint64_t n = next_++;
    fe_error error{};
    sdk::OwnedLease lease(api.pool_acquire(pool_.get(), bytes_, &error));
    if (!lease) {
      return sdk::error(FE_STATUS_RESOURCE_EXHAUSTED, error.message);
    }
    std::memset(api.lease_data(lease.get()), static_cast<int>(n & 0xFFU), bytes_);
    const sdk::OwnedBuffer buffer(api.lease_publish(lease.release()));
    sdk::OwnedBuilder builder(api.builder_create(sdk::host()));
    fe_packet_header header{};
    header.sequence = n;
    header.event_time_ns = static_cast<std::int64_t>(n);
    header.stream_key = n % 2;
    api.builder_set_header(builder.get(), &header);
    Status s = sdk::check(
        api.builder_add_payload(builder.get(), buffer.get(), 0, bytes_, nullptr, 0, &error), error);
    if (!s.ok()) {
      return s;
    }
    const sdk::OwnedPacket packet(api.builder_finish(builder.release()));
    s = emit(ctx, 0, packet.get());
    if (!s.ok()) {
      return s;
    }
    fe_source_position position{n + 1, 0, n + 1, count_};
    s = sdk::check(api.proc_report_position(ctx, &position, &error), error);
    if (s.ok() && next_ >= count_) {
      api.proc_source_done(ctx);
    }
    return s;
  }

 private:
  std::uint64_t count_ = 10;
  std::size_t bytes_ = 1024;
  std::uint64_t next_ = 0;
  sdk::OwnedPool pool_;
};

// ---- fe.test.counter ----

void put_u64(std::uint8_t* out, std::uint64_t v) {
  for (int i = 0; i < 8; ++i) {
    out[i] = static_cast<std::uint8_t>(v >> (8 * i));
  }
}

std::uint64_t get_u64(const std::uint8_t* in) {
  std::uint64_t v = 0;
  for (int i = 0; i < 8; ++i) {
    v |= static_cast<std::uint64_t>(in[i]) << (8 * i);
  }
  return v;
}

class Counter : public sdk::Node {
 public:
  static constexpr unsigned kExtensions =
      sdk::kState | sdk::kOperations | sdk::kParamValidator | sdk::kConfigUpdate | sdk::kFreeze;

  static Status describe(const fe_host_api& api, fe_descriptor_builder* b) {
    fe_node_info info = sdk::node_info("fe.test.counter", 2, 0, 0);
    info.state_kind = kCheckpointable;
    info.state_schema_version = 1;
    info.recovery = 2;  // AtLeastOnce
    Status s = set_info(b, info);
    if (s.ok()) {
      s = add_port(b, FE_PORT_INPUT, "in");
    }
    if (s.ok()) {
      s = add_port(b, FE_PORT_OUTPUT, "out");
    }
    fe_error error{};
    if (s.ok()) {
      fe_param_desc scale = sdk::param("scale", kParamInt);
      const fe_value fallback = sdk::int_value(1);
      scale.default_value = &fallback;
      scale.update_mode = kHot;
      scale.has_min = 1;
      scale.min = 0;
      scale.unit = "x";
      s = sdk::check(api.desc_add_param(b, &scale, &error), error);
    }
    if (s.ok()) {
      fe_operation_desc get{};
      get.struct_size = sizeof(get);
      get.id = "get";
      get.result_type = "count";
      get.idempotent = 1;
      s = sdk::check(api.desc_add_operation(b, &get, &error), error);
    }
    if (s.ok()) {
      fe_param_desc add = sdk::param("amount", kParamInt);
      fe_operation_desc op{};
      op.struct_size = sizeof(op);
      op.id = "add";
      op.params = &add;
      op.param_count = 1;
      s = sdk::check(api.desc_add_operation(b, &op, &error), error);
    }
    return s;
  }

  // 13 is refused by the semantic validator (FR-CONFIG-003 through the plugin).
  static Status validate_params(const fe_params* values) {
    if (sdk::get_int(values, "scale", 1) == 13) {
      return sdk::error(FE_STATUS_INVALID_ARGUMENT, "scale 13 is unlucky");
    }
    return {};
  }

  Status initialize_state(fe_lifecycle_ctx* ctx) override {
    const fe_host_api& api = sdk::api();
    restored_ = api.ctx_restoring(ctx) != 0;
    const std::uint8_t* data = nullptr;
    std::size_t size = 0;
    if (api.ctx_record_get(ctx, "count", 0, &data, &size) == FE_STATUS_OK && size == 16) {
      count_.store(get_u64(data));
      sum_.store(get_u64(data + 8));
    }
    return {};
  }

  Status process(fe_process_ctx* ctx) override {
    const fe_host_api& api = sdk::api();
    const fe_packet* in = api.proc_input(ctx, 0, 0);
    if (in == nullptr) {
      return {};
    }
    fe_packet_header header{};
    api.packet_header(in, &header);
    const std::int64_t scale = sdk::get_int(api.proc_config(ctx, nullptr), "scale", 1);
    const std::uint64_t count = count_.fetch_add(1) + 1;
    const std::uint64_t sum = sum_.fetch_add(header.sequence * static_cast<std::uint64_t>(scale)) +
                              header.sequence * static_cast<std::uint64_t>(scale);
    sdk::OwnedBuilder builder(api.builder_from_packet(in));
    fe_error error{};
    const fe_value count_value = sdk::int_value(static_cast<std::int64_t>(count));
    const fe_value sum_value = sdk::int_value(static_cast<std::int64_t>(sum));
    const fe_value restored_value = sdk::bool_value(restored_);
    Status s =
        sdk::check(api.builder_set_metadata(builder.get(), "count", &count_value, &error), error);
    if (s.ok()) {
      s = sdk::check(api.builder_set_metadata(builder.get(), "sum", &sum_value, &error), error);
    }
    if (s.ok()) {
      s = sdk::check(api.builder_set_metadata(builder.get(), "restored", &restored_value, &error),
                     error);
    }
    if (!s.ok()) {
      return s;
    }
    const sdk::OwnedPacket out(api.builder_finish(builder.release()));
    return emit(ctx, 0, out.get());
  }

  Status snapshot(fe_lifecycle_ctx* ctx) override {
    std::uint8_t record[16];
    const std::uint64_t count = count_.load();
    put_u64(record, count);
    put_u64(record + 8, sum_.load());
    fe_error error{};
    Status s = sdk::check(
        sdk::api().ctx_write_state(ctx, "count", 0, record, sizeof(record), &error), error);
    if (s.ok()) {
      last_snapshot_.store(count);
    }
    return s;
  }

  Status prepare_update(const fe_config_update* update) override {
    if (sdk::get_int(update->values, "scale", 1) == 99) {
      return sdk::error(FE_STATUS_FAILED_PRECONDITION, "scale 99 needs a recalibration first");
    }
    return {};
  }

  Status prepare_freeze(fe_lifecycle_ctx* /*ctx*/) override {
    frozen_.store(true);
    return {};
  }

  Status invoke(fe_operation_ctx* ctx) override {
    const fe_host_api& api = sdk::api();
    const std::string op = api.op_id(ctx);
    if (op == "add") {
      count_.fetch_add(static_cast<std::uint64_t>(sdk::get_int(api.op_args(ctx), "amount", 0)));
    }
    fe_error error{};
    const fe_value count = sdk::int_value(static_cast<std::int64_t>(count_.load()));
    const fe_value last = sdk::int_value(static_cast<std::int64_t>(last_snapshot_.load()));
    const fe_value restored = sdk::bool_value(restored_);
    Status s = sdk::check(api.op_set_result(ctx, "count", &count, &error), error);
    if (s.ok()) {
      s = sdk::check(api.op_set_result(ctx, "last_snapshot", &last, &error), error);
    }
    if (s.ok()) {
      s = sdk::check(api.op_set_result(ctx, "restored", &restored, &error), error);
    }
    return s;
  }

 private:
  std::atomic<std::uint64_t> count_{0};
  std::atomic<std::uint64_t> sum_{0};
  std::atomic<std::uint64_t> last_snapshot_{0};
  std::atomic<bool> frozen_{false};
  bool restored_ = false;
};

// ---- fe.test.throw ----

class Throw : public sdk::Node {
 public:
  static Status describe(const fe_host_api& /*api*/, fe_descriptor_builder* b) {
    Status s = set_info(b, sdk::node_info("fe.test.throw", 1, 0, 0));
    if (s.ok()) {
      s = add_port(b, FE_PORT_INPUT, "in");
    }
    return s;
  }

  Status process(fe_process_ctx* /*ctx*/) override {
    throw std::runtime_error("boom from plugin code");
  }
};

// ---- fe.test.join ----

class Join : public sdk::Node {
 public:
  static Status describe(const fe_host_api& api, fe_descriptor_builder* b) {
    Status s = set_info(b, sdk::node_info("fe.test.join", 1, 0, 0));
    for (const char* id : {"a", "b"}) {
      if (s.ok()) {
        s = add_port(b, FE_PORT_INPUT, id);
      }
    }
    if (s.ok()) {
      s = add_port(b, FE_PORT_OUTPUT, "out");
    }
    if (s.ok()) {
      static const char* const kPorts[] = {"a", "b"};
      static const std::uint32_t kMatchers[] = {kMatcherZip, kMatcherExactKey};
      static const fe_packet_field kKey[] = {{kFieldStreamKey, 0, nullptr}};
      fe_input_group_desc group{};
      group.struct_size = sizeof(group);
      group.id = "pair";
      group.ports = kPorts;
      group.port_count = 2;
      group.matchers = kMatchers;
      group.matcher_count = 2;
      group.matcher = kMatcherExactKey;
      group.key_fields = kKey;
      group.key_field_count = 1;
      group.max_packets = 64;
      group.max_bytes = 0;
      group.watermark = 0;
      fe_error error{};
      s = sdk::check(api.desc_add_input_group(b, &group, &error), error);
    }
    return s;
  }

  Status process(fe_process_ctx* ctx) override {
    const fe_host_api& api = sdk::api();
    const fe_packet* a = api.proc_input(ctx, 0, 0);
    const fe_packet* b = api.proc_input(ctx, 1, 0);
    if (a == nullptr || b == nullptr) {
      return sdk::error(FE_STATUS_FAILED_PRECONDITION, "join without both inputs");
    }
    fe_match_info match{};
    api.proc_match(ctx, &match);
    sdk::OwnedBuilder builder(api.builder_from_packet(a));
    fe_error error{};
    Status s;
    for (std::size_t i = 0; s.ok() && i < api.packet_payload_count(b); ++i) {
      s = sdk::check(api.builder_add_payload_of(builder.get(), b, i, &error), error);
    }
    fe_packet_header hb{};
    api.packet_header(b, &hb);
    const fe_value b_seq = sdk::int_value(static_cast<std::int64_t>(hb.sequence));
    const fe_value group = sdk::string_value(match.group_id != nullptr ? match.group_id : "");
    if (s.ok()) {
      s = sdk::check(api.builder_set_metadata(builder.get(), "b_seq", &b_seq, &error), error);
    }
    if (s.ok()) {
      s = sdk::check(api.builder_set_metadata(builder.get(), "group", &group, &error), error);
    }
    if (!s.ok()) {
      return s;
    }
    const sdk::OwnedPacket out(api.builder_finish(builder.release()));
    return emit(ctx, 0, out.get());
  }
};

// ---- fe.test.stash ----

std::mutex& stash_mutex() {
  static std::mutex m;
  return m;
}
sdk::OwnedPacket& stash() {
  static sdk::OwnedPacket packet;
  return packet;
}

class Stash : public sdk::Node {
 public:
  static constexpr unsigned kExtensions = sdk::kOperations;

  static Status describe(const fe_host_api& api, fe_descriptor_builder* b) {
    fe_node_info info = sdk::node_info("fe.test.stash", 1, 0, 0);
    Status s = set_info(b, info);
    if (s.ok()) {
      fe_port_desc in = sdk::port("in", "test.frame");
      in.required = 0;
      fe_error error{};
      s = sdk::check(api.desc_add_port(b, FE_PORT_INPUT, &in, &error), error);
    }
    if (s.ok()) {
      fe_operation_desc op{};
      op.struct_size = sizeof(op);
      op.id = "release_stash";
      fe_error error{};
      s = sdk::check(api.desc_add_operation(b, &op, &error), error);
    }
    return s;
  }

  Stash() = default;
  Stash(const Stash&) = delete;
  Stash& operator=(const Stash&) = delete;
  Stash(Stash&&) = delete;
  Stash& operator=(Stash&&) = delete;
  ~Stash() override {
    if (last_) {
      const std::scoped_lock lock(stash_mutex());
      stash() = std::move(last_);
    }
  }

  Status process(fe_process_ctx* ctx) override {
    const fe_packet* in = sdk::api().proc_input(ctx, 0, 0);
    if (in != nullptr) {
      last_.reset(sdk::api().packet_retain(in));
    }
    return {};
  }

  Status invoke(fe_operation_ctx* /*ctx*/) override {
    const std::scoped_lock lock(stash_mutex());
    stash().reset();
    return {};
  }

 private:
  sdk::OwnedPacket last_;
};

// ---- fe.test.slow ----

class Slow : public sdk::Node {
 public:
  static Status describe(const fe_host_api& api, fe_descriptor_builder* b) {
    return describe_as(api, b, sdk::node_info("fe.test.slow", 1, 0, 0));
  }

 protected:
  static Status describe_as(const fe_host_api& api, fe_descriptor_builder* b,
                            const fe_node_info& info) {
    Status s = set_info(b, info);
    if (s.ok()) {
      s = add_port(b, FE_PORT_INPUT, "in");
    }
    if (s.ok()) {
      s = add_port(b, FE_PORT_OUTPUT, "out");
    }
    for (const char* id : {"delay_ms", "crash_at", "verbose", "open_files", "write_bytes", "port",
                           "warmup_ms", "warmup_steps", "raise_xfsz"}) {
      if (s.ok()) {
        fe_param_desc p = sdk::param(id, kParamInt);
        const fe_value fallback = sdk::int_value(std::string(id) == "crash_at" ? -1 : 0);
        p.default_value = &fallback;
        p.update_mode = kHot;
        fe_error error{};
        s = sdk::check(api.desc_add_param(b, &p, &error), error);
      }
    }
    for (const char* id : {"path", "escape"}) {
      if (s.ok()) {
        fe_param_desc p = sdk::param(id, kParamString);
        const fe_value fallback = sdk::string_value("");
        p.default_value = &fallback;
        p.update_mode = kHot;
        fe_error error{};
        s = sdk::check(api.desc_add_param(b, &p, &error), error);
      }
    }
    return s;
  }

 public:
  Status configure(const char* /*id*/, const fe_params* values, std::uint64_t /*epoch*/) override {
    delay_ms_ = sdk::get_int(values, "delay_ms", 0);
    crash_at_ = sdk::get_int(values, "crash_at", -1);
    verbose_ = sdk::get_int(values, "verbose", 0) != 0;
    open_files_ = sdk::get_int(values, "open_files", 0);
    write_bytes_ = sdk::get_int(values, "write_bytes", 0);
    path_ = sdk::get_string(values, "path", "");
    escape_ = sdk::get_string(values, "escape", "");
    port_ = sdk::get_int(values, "port", 0);
    raise_xfsz_ = sdk::get_int(values, "raise_xfsz", 0) != 0;
    warmup_ms_ = sdk::get_int(values, "warmup_ms", 0);
    warmup_steps_ = sdk::get_int(values, "warmup_steps", 0);
    return {};
  }

  // With `warmup_ms`: sleeps that long in `warmup_steps` steps (at least 1) and reports the
  // estimate first and the progress after every step; ignores a host that cannot report.
  Status warmup(fe_lifecycle_ctx* ctx) override {
    if (warmup_ms_ <= 0) {
      return {};
    }
    const std::int64_t steps = std::max<std::int64_t>(1, warmup_steps_);
    (void)sdk::report_warmup_estimate(ctx, warmup_ms_ * 1'000'000);
    for (std::int64_t i = 1; i <= steps && !cancelled_.load(); ++i) {
      std::this_thread::sleep_for(std::chrono::milliseconds(warmup_ms_ / steps));
      (void)sdk::report_warmup_progress(ctx, static_cast<std::uint64_t>(i),
                                        static_cast<std::uint64_t>(steps));
    }
    return {};
  }

  Status start(fe_lifecycle_ctx* /*ctx*/) override {
    cancelled_.store(false);
    return {};
  }

  void on_cancel() noexcept override { cancelled_.store(true); }

  Status process(fe_process_ctx* ctx) override {
    const fe_host_api& api = sdk::api();
    const fe_packet* in = api.proc_input(ctx, 0, 0);
    if (in == nullptr) {
      return {};
    }
    fe_packet_header header{};
    api.packet_header(in, &header);
    if (crash_at_ >= 0 && header.sequence == static_cast<std::uint64_t>(crash_at_)) {
      std::fprintf(stderr, "fe.test.slow: crashing on packet %llu\n",
                   static_cast<unsigned long long>(header.sequence));
      std::fflush(stderr);
      std::abort();
    }
    if (verbose_) {
      const std::string line = "packet " + std::to_string(header.sequence);
      api.proc_log(ctx, 2, line.c_str());
    }
    if (!escape_.empty()) {
      Status escaped = try_escape();
      if (!escaped.ok()) {
        return escaped;
      }
    }
    if (raise_xfsz_) {
      return fail_like_oversized_write();
    }
    Status written = write_file();
    if (!written.ok()) {
      return written;
    }
    OpenFiles files;
    for (std::int64_t i = 0; i < open_files_; ++i) {
      std::FILE* file = std::fopen(kNullDevice, "rb");
      if (file == nullptr) {
        const std::string message = "opened " + std::to_string(i) + " of " +
                                    std::to_string(open_files_) + " files: " + std::strerror(errno);
        return sdk::error(FE_STATUS_RESOURCE_EXHAUSTED, message);
      }
      files.held.push_back(file);
    }
    for (std::int64_t waited = 0; waited < delay_ms_; ++waited) {
      if (cancelled_.load() || api.proc_cancelled(ctx) != 0) {
        return {};
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
    }
    return emit(ctx, 0, in);
  }

 private:
#ifdef _WIN32
  static constexpr const char* kNullDevice = "NUL";
#else
  static constexpr const char* kNullDevice = "/dev/null";
#endif

  // Files held open during one activation.
  struct OpenFiles {
    std::vector<std::FILE*> held;
    OpenFiles() = default;
    OpenFiles(const OpenFiles&) = delete;
    OpenFiles& operator=(const OpenFiles&) = delete;
    OpenFiles(OpenFiles&&) = delete;
    OpenFiles& operator=(OpenFiles&&) = delete;
    ~OpenFiles() {
      for (std::FILE* file : held) {
        std::fclose(file);
      }
    }
  };

  // `write_bytes` bytes to `path` (a file size limit ends the host with SIGXFSZ on the way).
  Status write_file() const {
    if (write_bytes_ <= 0) {
      return {};
    }
    std::FILE* file = std::fopen(path_.c_str(), "wb");
    if (file == nullptr) {
      const std::string message = "cannot create '" + path_ + "': " + std::strerror(errno);
      return sdk::error(FE_STATUS_FAILED_PRECONDITION, message);
    }
    const std::vector<char> chunk(65536, 'x');
    std::int64_t left = write_bytes_;
    bool ok = true;
    while (left > 0 && ok) {
      const std::size_t n = static_cast<std::size_t>(
          std::min<std::int64_t>(left, static_cast<std::int64_t>(chunk.size())));
      ok = std::fwrite(chunk.data(), 1, n, file) == n && std::fflush(file) == 0;
      left -= static_cast<std::int64_t>(n);
    }
    std::fclose(file);
    if (!ok) {
      const std::string message = "cannot write '" + path_ + "': " + std::strerror(errno);
      return sdk::error(FE_STATUS_RESOURCE_EXHAUSTED, message);
    }
    return {};
  }

  // A write past the file size limit, without the file: the signal goes to the process (macOS
  // picks the thread that takes it, Linux picks this one), and the call fails as the write does.
  static Status fail_like_oversized_write() {
#ifndef _WIN32
    // The strict sandbox refuses kill(): signal this thread then, as Linux does for a write.
    if (::kill(::getpid(), SIGXFSZ) != 0) {
      static_cast<void>(std::raise(SIGXFSZ));
    }
    return sdk::error(FE_STATUS_RESOURCE_EXHAUSTED,
                      std::string("cannot write: ") + std::strerror(EFBIG));
#else
    return sdk::error(FE_STATUS_UNIMPLEMENTED, "raise_xfsz: not on Windows");
#endif
  }

  // What `escape` names; PermissionDenied with the OS error when it is refused.
  Status try_escape() const {
#ifdef _WIN32
    // Only the file escapes (an unconfined host's writes); the others are POSIX tests.
    if (escape_ != "write" && escape_ != "read") {
      return sdk::error(FE_STATUS_UNIMPLEMENTED, "escape " + escape_ + ": not on Windows");
    }
    const bool write = escape_ == "write";
    std::FILE* file = std::fopen(path_.c_str(), write ? "wb" : "rb");
    const bool done =
        file != nullptr && (write ? std::fputc('x', file) != EOF : std::fgetc(file) != EOF);
    const int code = errno;
    if (file != nullptr && std::fclose(file) != 0 && done) {
      return sdk::error(FE_STATUS_PERMISSION_DENIED, "escape " + escape_ + ": close failed");
    }
    if (!done) {
      return sdk::error(FE_STATUS_PERMISSION_DENIED,
                        "escape " + escape_ + ": " + std::strerror(code));
    }
    return {};
#else
    int code = 0;
    if (escape_ == "write" || escape_ == "read") {
      const bool write = escape_ == "write";
      // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, *-signed-bitwise): the open API.
      const int fd = ::open(path_.c_str(), write ? O_WRONLY | O_CREAT | O_TRUNC : O_RDONLY, 0600);
      char byte = 'x';
      if (fd < 0 || (write ? ::write(fd, &byte, 1) : ::read(fd, &byte, 1)) < 0) {
        code = errno;
      }
      if (fd >= 0) {
        ::close(fd);
      }
    } else if (escape_ == "connect") {
      const int fd = ::socket(AF_INET, SOCK_STREAM, 0);
      sockaddr_in address{};
      address.sin_family = AF_INET;
      address.sin_port = htons(static_cast<std::uint16_t>(port_));
      address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
      // NOLINTNEXTLINE(*-reinterpret-cast): the sockets API.
      if (fd < 0 ||
          ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        code = errno;
      }
      if (fd >= 0) {
        ::close(fd);
      }
    } else if (escape_ == "unix") {
      const int fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
      sockaddr_un address{};
      address.sun_family = AF_UNIX;
      std::strncpy(address.sun_path, path_.c_str(), sizeof(address.sun_path) - 1);
      // NOLINTNEXTLINE(*-reinterpret-cast): the sockets API.
      if (fd < 0 ||
          ::connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
        code = errno;
      }
      if (fd >= 0) {
        ::close(fd);
      }
    } else if (escape_ == "exec") {
      pid_t pid = 0;
      char shell[] = "/bin/sh";
      char flag[] = "-c";
      char command[] = "exit 0";
      char* argv[] = {shell, flag, command, nullptr};
      code = posix_spawn(&pid, shell, nullptr, nullptr, argv, environ);
      int status = 0;
      if (code == 0 &&
          (waitpid(pid, &status, 0) != pid || !WIFEXITED(status) || WEXITSTATUS(status) != 0)) {
        // The child could not run the program (an exec refused after the fork).
        code = EPERM;
      }
    } else if (escape_ == "signal") {
      if (::kill(getppid(), SIGCONT) != 0) {
        code = errno;
      }
    } else if (escape_ == "ptrace") {
#ifdef __linux__
      if (ptrace(PTRACE_TRACEME, 0, nullptr, nullptr) != 0) {
        code = errno;
      }
#endif
    } else {
      return sdk::error(FE_STATUS_INVALID_ARGUMENT, "unknown escape '" + escape_ + "'");
    }
    if (code != 0) {
      return sdk::error(FE_STATUS_PERMISSION_DENIED,
                        "escape " + escape_ + ": " + std::strerror(code));
    }
    return {};
#endif
  }

  std::int64_t delay_ms_ = 0;
  std::int64_t crash_at_ = -1;
  bool verbose_ = false;
  std::int64_t open_files_ = 0;
  std::int64_t write_bytes_ = 0;
  std::string path_;
  std::string escape_;
  std::int64_t port_ = 0;
  bool raise_xfsz_ = false;
  std::int64_t warmup_ms_ = 0;
  std::int64_t warmup_steps_ = 0;
  std::atomic<bool> cancelled_{false};
};

// ---- fe.test.slow-idempotent ----

// fe.test.slow declared TransactionalIdempotent: processing a packet again has no visible
// effect, so an activation lost with a remote session is resent (FR-REMOTE-004).
class SlowIdempotent : public Slow {
 public:
  static Status describe(const fe_host_api& api, fe_descriptor_builder* b) {
    fe_node_info info = sdk::node_info("fe.test.slow-idempotent", 1, 0, 0);
    info.recovery = 3;  // TransactionalIdempotent
    return describe_as(api, b, info);
  }
};

// ---- fe.test.read-artifact ----

class ReadArtifact : public sdk::Node {
 public:
  static Status describe(const fe_host_api& api, fe_descriptor_builder* b) {
    Status s = set_info(b, sdk::node_info("fe.test.read-artifact", 1, 0, 0));
    if (s.ok()) {
      s = add_port(b, FE_PORT_INPUT, "in");
    }
    if (s.ok()) {
      s = add_port(b, FE_PORT_OUTPUT, "out");
    }
    if (s.ok()) {
      fe_param_desc p = sdk::param("handle", kParamString);
      const fe_value fallback = sdk::string_value("");
      p.default_value = &fallback;
      fe_error error{};
      s = sdk::check(api.desc_add_param(b, &p, &error), error);
    }
    for (const char* id : {"read_bytes", "delay_ms", "twice"}) {
      if (s.ok()) {
        fe_param_desc p = sdk::param(id, kParamInt);
        const fe_value fallback = sdk::int_value(std::strcmp(id, "read_bytes") == 0 ? 65536 : 0);
        p.default_value = &fallback;
        fe_error error{};
        s = sdk::check(api.desc_add_param(b, &p, &error), error);
      }
    }
    return s;
  }

  Status configure(const char* /*id*/, const fe_params* values, std::uint64_t /*epoch*/) override {
    handle_ = sdk::get_string(values, "handle", "");
    read_bytes_ = static_cast<std::size_t>(sdk::get_int(values, "read_bytes", 65536));
    delay_ms_ = sdk::get_int(values, "delay_ms", 0);
    twice_ = sdk::get_int(values, "twice", 0) != 0;
    return {};
  }

  Status prepare(fe_lifecycle_ctx* ctx) override {
    const fe_pool_size_class size_class{kMaxContent, 4, 0};
    fe_pool_options options{};
    options.struct_size = sizeof(options);
    options.name = "fe.test.read-artifact";
    options.classes = &size_class;
    options.class_count = 1;
    fe_error error{};
    pool_.reset(sdk::api().pool_create(ctx, &options, &error));
    return pool_ ? Status{} : sdk::error(FE_STATUS_RESOURCE_EXHAUSTED, error.message);
  }

  Status process(fe_process_ctx* ctx) override {
    const fe_host_api& api = sdk::api();
    std::string content;
    std::string second;
    fe_artifact_info info{};
    info.struct_size = sizeof(info);
    std::string sha256;
    fe_error error{};
    std::uint32_t code = FE_STATUS_UNIMPLEMENTED;
    const auto* ext = static_cast<const fe_host_artifacts_ext*>(
        api.get_extension(sdk::host(), FE_HOST_EXT_ARTIFACTS));
    if (ext != nullptr) {
      // A "handle" metadata string of the input overrides the parameter.
      std::string handle = handle_;
      fe_value given{};
      const fe_packet* in = api.proc_input(ctx, 0, 0);
      if (in != nullptr && api.packet_metadata_get(in, "handle", &given) == FE_STATUS_OK &&
          given.type == FE_VALUE_STRING) {
        handle.assign(given.string, given.string_size);
      }
      fe_artifact_reader* reader = nullptr;
      code = ext->open(ctx, handle.c_str(), &reader, &error);
      if (code == FE_STATUS_OK) {
        ext->info(reader, &info);
        fe_artifact_reader* other = nullptr;
        if (twice_) {
          code = ext->open(ctx, handle.c_str(), &other, &error);
        }
        sha256 = info.sha256 != nullptr ? info.sha256 : "";
        std::string buffer(read_bytes_, '\0');
        while (code == FE_STATUS_OK && content.size() <= kMaxContent) {
          std::size_t got = 0;
          // NOLINTNEXTLINE(cppcoreguidelines-pro-type-reinterpret-cast): bytes as chars.
          code = ext->read(reader, reinterpret_cast<std::uint8_t*>(&buffer[0]), buffer.size(), &got,
                           &error);
          if (code != FE_STATUS_OK || got == 0) {
            break;
          }
          content.append(buffer, 0, got);
          if (other != nullptr) {
            // Interleaved with the first reader: both share the activation's read credit.
            code = read_all(*ext, other, got, second, error);
            if (code != FE_STATUS_OK) {
              break;
            }
          }
          if (delay_ms_ > 0) {
            const std::string line = "read " + std::to_string(content.size());
            api.proc_log(ctx, 2, line.c_str());
            std::this_thread::sleep_for(std::chrono::milliseconds(delay_ms_));
          }
        }
        if (other != nullptr) {
          if (code == FE_STATUS_OK) {
            code = read_all(*ext, other, kMaxContent, second, error);
          }
          if (code == FE_STATUS_OK && second != content) {
            code = FE_STATUS_DATA_LOSS;
            std::snprintf(error.message, sizeof(error.message),
                          "the two readers read different bytes");
          }
          ext->close(other);
        }
        ext->close(reader);
      }
    }
    sdk::OwnedBuilder builder(api.builder_create(sdk::host()));
    if (!content.empty()) {
      sdk::OwnedLease lease(api.pool_acquire(pool_.get(), content.size(), &error));
      if (!lease) {
        return sdk::error(FE_STATUS_RESOURCE_EXHAUSTED, error.message);
      }
      std::memcpy(api.lease_data(lease.get()), content.data(), content.size());
      const sdk::OwnedBuffer buffer(api.lease_publish(lease.release()));
      const Status s = sdk::check(api.builder_add_payload(builder.get(), buffer.get(), 0,
                                                          content.size(), nullptr, 0, &error),
                                  error);
      if (!s.ok()) {
        return s;
      }
    }
    fe_value value = sdk::int_value(static_cast<std::int64_t>(code));
    api.builder_set_metadata(builder.get(), "code", &value, nullptr);
    const std::string message = code == FE_STATUS_OK ? std::string() : std::string(error.message);
    value = sdk::string_value(message.c_str());
    api.builder_set_metadata(builder.get(), "message", &value, nullptr);
    value = sdk::int_value(static_cast<std::int64_t>(info.size));
    api.builder_set_metadata(builder.get(), "size", &value, nullptr);
    value = sdk::string_value(sha256.c_str());
    api.builder_set_metadata(builder.get(), "sha256", &value, nullptr);
    const sdk::OwnedPacket packet(api.builder_finish(builder.release()));
    return emit(ctx, 0, packet.get());
  }

 private:
  // Reads up to `limit` more bytes (stopping at the end) of `reader` into `out`.
  static std::uint32_t read_all(const fe_host_artifacts_ext& ext, fe_artifact_reader* reader,
                                std::size_t limit, std::string& out, fe_error& error) {
    std::string buffer(limit, '\0');
    std::size_t total = 0;
    while (total < limit) {
      std::size_t got = 0;
      const std::uint32_t code = ext.read(reader, reinterpret_cast<std::uint8_t*>(&buffer[total]),
                                          limit - total, &got, &error);
      if (code != FE_STATUS_OK) {
        return code;
      }
      if (got == 0) {
        break;
      }
      total += got;
    }
    out.append(buffer, 0, total);
    return FE_STATUS_OK;
  }

  // The largest content emitted (larger ones fail the pool acquire).
  static constexpr std::size_t kMaxContent = std::size_t{8} << 20U;

  std::string handle_;
  std::size_t read_bytes_ = 65536;
  std::int64_t delay_ms_ = 0;
  bool twice_ = false;
  sdk::OwnedPool pool_;
};

}  // namespace

FE_PLUGIN_ENTRY {
  return fe::plugin::manifest<Forward, Hold, Annotate, Produce, Counter, Throw, Join, Stash, Slow,
                              SlowIdempotent, ReadArtifact, NumericForward, OldAbiForward,
                              DeadlineForward, E6AbiForward>("fe.test", "1.0.0",
                                                             "FlowEngine tests");
}
