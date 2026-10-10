#include "flowengine/reference_nodes.h"

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <locale>
#include <memory>
#include <mutex>
#include <sstream>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

namespace fe::reference_nodes {
namespace {

constexpr std::string_view kCounterType = "fe.ref.counter";
constexpr std::int64_t kNsPerMs = 1'000'000;
constexpr std::int64_t kMaxPayloadBytes = std::int64_t{1} << 20;
// Payload buffers alive at once: every packet of a run may be held downstream (queued or
// collected as a graph output, up to SingleShotRequest/RunOptions max_output_packets 4096).
constexpr std::uint64_t kMaxPayloadBlocks = 4096;

NodeDescriptor base_descriptor(std::string_view type_id, std::string display_name) {
  NodeDescriptor descriptor;
  descriptor.type_id = std::string(type_id);
  descriptor.display_name = std::move(display_name);
  descriptor.version = {1, 0, 0};
  descriptor.implementation_version = "reference";
  descriptor.concurrency = Concurrency::instance_serial();
  return descriptor;
}

struct IntRange {
  double min = 0;
  double max = 0;
};

ParamSpec int_param(std::string id, std::int64_t default_value, IntRange range,
                    ParamCategory category, std::string help) {
  ParamSpec spec;
  spec.id = std::move(id);
  spec.type = ParamType::Int;
  spec.default_value = default_value;
  spec.min = range.min;
  spec.max = range.max;
  spec.update_mode = UpdateMode::Cold;
  spec.category = category;
  spec.help = std::move(help);
  return spec;
}

std::int64_t int_value(const NodeConfig& config, std::string_view id) {
  const auto* value = config.values.get<std::int64_t>(id);
  return value != nullptr ? *value : 0;
}

// ---- fe.ref.counter_source ----

class CounterSource final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d = base_descriptor(kCounterSource, "Counter source");
    d.outputs.push_back(PortDescriptor::of("out", std::string(kCounterType)));
    d.params.push_back(int_param("count", 10, {0, 1e12}, ParamCategory::Run, "Packets to emit."));
    d.params.push_back(int_param("start", 0, {-1e15, 1e15}, ParamCategory::Run, "First value."));
    d.params.push_back(int_param("step", 1, {-1e9, 1e9}, ParamCategory::Run, "Value increment."));
    d.params.push_back(int_param("payload_bytes", 0, {0, static_cast<double>(kMaxPayloadBytes)},
                                 ParamCategory::Initialization,
                                 "Size of the payload attached to every packet (0 = none)."));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    count_ = static_cast<std::uint64_t>(int_value(config, "count"));
    start_ = int_value(config, "start");
    step_ = int_value(config, "step");
    payload_bytes_ = static_cast<std::size_t>(int_value(config, "payload_bytes"));
    return {};
  }

  Status prepare(LifecycleContext& ctx) override {
    if (payload_bytes_ == 0) {
      return {};
    }
    BufferPoolOptions options;
    options.name = std::string(ctx.instance_id()) + ".payloads";
    const auto blocks =
        static_cast<std::uint32_t>(std::clamp<std::uint64_t>(count_, 1, kMaxPayloadBlocks));
    options.size_classes.push_back(SizeClassOptions{payload_bytes_, blocks, 0});
    options.hooks = ctx.hooks();
    FE_ASSIGN_OR_RETURN(pool_, BufferPool::create(std::move(options)));
    return {};
  }

  Status start(LifecycleContext& /*ctx*/) override {
    next_ = 0;
    return {};
  }

  Status process(ProcessContext& ctx) override {
    if (next_ >= count_) {
      ctx.source_done();
      return {};
    }
    Packet packet;
    packet.header().sequence = next_;
    packet.header().event_time_ns = static_cast<std::int64_t>(next_) * kNsPerMs;
    const std::int64_t value = start_ + (static_cast<std::int64_t>(next_) * step_);
    FE_RETURN_IF_ERROR(packet.metadata().set_int(kValueKey, value));
    if (pool_.valid()) {
      FE_ASSIGN_OR_RETURN(WritableLease lease, pool_.acquire(payload_bytes_));
      std::byte* data = lease.data();
      for (std::size_t i = 0; i < payload_bytes_; ++i) {
        data[i] = static_cast<std::byte>((static_cast<std::uint64_t>(value) + i) & 0xFFU);
      }
      FE_RETURN_IF_ERROR(packet.add_payload(BufferView(std::move(lease).publish())));
    }
    FE_RETURN_IF_ERROR(ctx.emit(0, std::move(packet)));
    ++next_;
    SourcePosition position;
    position.offset = next_;
    position.total = count_;
    FE_RETURN_IF_ERROR(ctx.report_position(position));
    if (next_ >= count_) {
      ctx.source_done();
    }
    return {};
  }

 private:
  std::uint64_t count_ = 0;
  std::int64_t start_ = 0;
  std::int64_t step_ = 1;
  std::size_t payload_bytes_ = 0;
  BufferPool pool_;
  std::uint64_t next_ = 0;
};

// ---- fe.ref.passthrough ----

class Passthrough final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d = base_descriptor(kPassthrough, "Passthrough");
    d.inputs.push_back(PortDescriptor::of("in"));
    d.outputs.push_back(PortDescriptor::of("out"));
    return d;
  }

  Status process(ProcessContext& ctx) override {
    const PacketRef packet = ctx.input_ref(0);
    return packet ? ctx.emit(0, packet) : Status();
  }
};

// ---- fe.ref.fanout ----

class Fanout final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d = base_descriptor(kFanout, "Fan-out");
    d.inputs.push_back(PortDescriptor::of("in"));
    d.outputs.push_back(PortDescriptor::of("a"));
    d.outputs.push_back(PortDescriptor::of("b"));
    return d;
  }

  Status process(ProcessContext& ctx) override {
    const PacketRef packet = ctx.input_ref(0);
    if (!packet) {
      return {};
    }
    FE_RETURN_IF_ERROR(ctx.emit(0, packet));
    return ctx.emit(1, packet);
  }
};

// ---- fe.ref.merge ----

class Merge final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d = base_descriptor(kMerge, "Merge");
    PortDescriptor a = PortDescriptor::of("a");
    PortDescriptor b = PortDescriptor::of("b");
    a.required = false;
    b.required = false;
    d.inputs.push_back(a);
    d.inputs.push_back(b);
    d.outputs.push_back(PortDescriptor::of("out"));
    InputGroupDescriptor group;
    group.id = "inputs";
    group.ports = {"a", "b"};
    group.matchers = {MatcherKind::AnyInput};
    group.defaults = InputGroupConfig::any_input();
    group.defaults.roles = {PortRoleBinding{"a", PortRole::Optional},
                            PortRoleBinding{"b", PortRole::Optional}};
    d.input_groups.push_back(std::move(group));
    return d;
  }

  Status process(ProcessContext& ctx) override {
    for (std::size_t port = 0; port < 2; ++port) {
      for (std::size_t i = 0; i < ctx.input_count(port); ++i) {
        FE_RETURN_IF_ERROR(ctx.emit(0, ctx.input_ref(port, i)));
      }
    }
    return {};
  }
};

// ---- fe.ref.add ----

class Add final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d = base_descriptor(kAdd, "Add");
    d.inputs.push_back(PortDescriptor::of("a", std::string(kCounterType)));
    d.inputs.push_back(PortDescriptor::of("b", std::string(kCounterType)));
    d.outputs.push_back(PortDescriptor::of("out", std::string(kCounterType)));
    return d;
  }

  Status process(ProcessContext& ctx) override {
    const Packet* a = ctx.input(0);
    const Packet* b = ctx.input(1);
    if (a == nullptr || b == nullptr) {
      return {};
    }
    const auto* va = a->metadata().get<std::int64_t>(kValueKey);
    const auto* vb = b->metadata().get<std::int64_t>(kValueKey);
    if (va == nullptr || vb == nullptr) {
      return invalid_argument_error("input packets lack an integer \"value\"");
    }
    Packet out;
    out.header().sequence = a->header().sequence;
    out.header().event_time_ns = a->header().event_time_ns;
    FE_RETURN_IF_ERROR(out.metadata().set_int(kValueKey, *va + *vb));
    return ctx.emit(0, std::move(out));
  }
};

// ---- fe.ref.null_sink ----

class NullSink final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d = base_descriptor(kNullSink, "Null sink");
    PortDescriptor in = PortDescriptor::of("in");
    in.fan_in = FanIn::Merge;
    d.inputs.push_back(in);
    return d;
  }

  Status process(ProcessContext& /*ctx*/) override { return {}; }
};

// ---- fe.ref.file_sink ----

void append_json_string(std::string& out, std::string_view text) {
  out += '"';
  for (const char c : text) {
    switch (c) {
      case '"':
        out += "\\\"";
        break;
      case '\\':
        out += "\\\\";
        break;
      case '\n':
        out += "\\n";
        break;
      case '\r':
        out += "\\r";
        break;
      case '\t':
        out += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20U) {
          constexpr std::string_view kHex = "0123456789abcdef";
          const auto byte = static_cast<unsigned char>(c);
          out += "\\u00";
          out += kHex[byte >> 4U];
          out += kHex[byte & 0xFU];
        } else {
          out += c;
        }
    }
  }
  out += '"';
}

std::string describe_packet(const Packet& packet) {
  std::string line = "{\"sequence\":" + std::to_string(packet.header().sequence) +
                     ",\"eventTimeNs\":" + std::to_string(packet.header().event_time_ns) +
                     ",\"metadata\":{";
  bool first = true;
  for (const auto& [key, value] : packet.metadata().entries()) {
    if (!first) {
      line += ',';
    }
    first = false;
    append_json_string(line, key);
    line += ':';
    if (const auto* b = std::get_if<bool>(&value)) {
      line += *b ? "true" : "false";
    } else if (const auto* i = std::get_if<std::int64_t>(&value)) {
      line += std::to_string(*i);
    } else if (const auto* d = std::get_if<double>(&value)) {
      std::ostringstream text;
      text.imbue(std::locale::classic());
      text.precision(17);
      text << *d;
      line += text.str();
    } else {
      append_json_string(line, std::get<std::string>(value));
    }
  }
  std::size_t payload_bytes = 0;
  for (std::size_t i = 0; i < packet.payload_count(); ++i) {
    payload_bytes += packet.payload(i).length();
  }
  line += "},\"payloadBytes\":" + std::to_string(payload_bytes) + "}\n";
  return line;
}

struct FileCloser {
  void operator()(std::FILE* file) const noexcept {
    if (file != nullptr) {
      std::fclose(file);  // NOLINT(cppcoreguidelines-owning-memory)
    }
  }
};

class FileSink final : public Node {
 public:
  static NodeDescriptor descriptor() {
    NodeDescriptor d = base_descriptor(kFileSink, "File sink");
    PortDescriptor in = PortDescriptor::of("in");
    in.fan_in = FanIn::Merge;
    d.inputs.push_back(in);
    d.may_block = true;
    d.side_effect = SideEffect::ProductionSink;  // replay stubs it unless allowed
    ParamSpec path;
    path.id = "path";
    path.type = ParamType::String;
    path.update_mode = UpdateMode::Cold;
    path.category = ParamCategory::Deployment;
    path.help = "File that receives one JSON line per packet (truncated at run start).";
    d.params.push_back(std::move(path));
    return d;
  }

  Status configure(const NodeConfig& config) override {
    const auto* path = config.values.get<std::string>("path");
    if (path == nullptr || path->empty()) {
      return invalid_argument_error("parameter 'path' must name a file");
    }
    path_ = *path;
    return {};
  }

  Status start(LifecycleContext& /*ctx*/) override {
    const std::scoped_lock lock(mutex_);
    file_.reset(std::fopen(path_.c_str(), "wb"));  // NOLINT(cppcoreguidelines-owning-memory)
    if (!file_) {
      return {StatusCode::Unavailable, "cannot open '" + path_ + "' for writing"};
    }
    return {};
  }

  Status process(ProcessContext& ctx) override {
    const Packet* packet = ctx.input(0);
    if (packet == nullptr) {
      return {};
    }
    const std::string line = describe_packet(*packet);
    const std::scoped_lock lock(mutex_);
    if (!file_ || std::fwrite(line.data(), 1, line.size(), file_.get()) != line.size()) {
      return {StatusCode::Unavailable, "cannot write to '" + path_ + "'"};
    }
    return {};
  }

  Status stop(LifecycleContext& /*ctx*/, StopMode /*mode*/) override {
    const std::scoped_lock lock(mutex_);
    if (file_ && std::fflush(file_.get()) != 0) {
      file_.reset();
      return {StatusCode::Unavailable, "cannot flush '" + path_ + "'"};
    }
    file_.reset();
    return {};
  }

 private:
  std::string path_;
  std::mutex mutex_;
  std::unique_ptr<std::FILE, FileCloser> file_;
};

}  // namespace

Status register_all(NodeRegistry& registry) {
  FE_RETURN_IF_ERROR(registry.register_node<CounterSource>());
  FE_RETURN_IF_ERROR(registry.register_node<Passthrough>());
  FE_RETURN_IF_ERROR(registry.register_node<Fanout>());
  FE_RETURN_IF_ERROR(registry.register_node<Merge>());
  FE_RETURN_IF_ERROR(registry.register_node<Add>());
  FE_RETURN_IF_ERROR(registry.register_node<NullSink>());
  return registry.register_node<FileSink>();
}

}  // namespace fe::reference_nodes
