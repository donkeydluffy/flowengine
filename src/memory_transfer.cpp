#include "flowengine/memory_transfer.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/config.h"
#include "flowengine/copy_stats.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "internal/immortal.h"
#include "internal/memory_transfer.h"
#include "internal/pool_core.h"

namespace fe {
namespace {

constexpr std::array<MemoryDomain, 7> kDomains = {
    MemoryDomain::HostHeap,   MemoryDomain::HostPinned,     MemoryDomain::SharedMemory,
    MemoryDomain::MappedFile, MemoryDomain::ExternalDevice, MemoryDomain::RemoteBlob,
    MemoryDomain::GpuDevice,
};
constexpr std::int64_t kDefaultBlockSize = std::int64_t{1} << 20U;
constexpr std::int64_t kDefaultMaxBlocks = 16;
constexpr double kMaxBlockSize = static_cast<double>(std::int64_t{1} << 32U);
constexpr double kMaxBlocks = 65536;

std::string domain_text(MemoryDomain domain) {
  return std::string(memory_domain_name(domain));
}

std::string pair_text(MemoryDomain from, MemoryDomain to) {
  return domain_text(from) + " -> " + domain_text(to);
}

#ifdef FE_WITH_SHM_IPC
// Copies the bytes of a host-addressable buffer into the target pool.
class HostCopyConverter final : public MemoryDomainConverter {
 public:
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): from, then to.
  HostCopyConverter(MemoryDomain from, MemoryDomain to) noexcept : from_(from), to_(to) {}

  MemoryDomain from() const noexcept override { return from_; }
  MemoryDomain to() const noexcept override { return to_; }

  Result<BufferHandle> convert(const BufferHandle& source,
                               const BufferPool& target) const override {
    FE_ASSIGN_OR_RETURN(WritableLease lease, target.acquire(source.size()));
    if (source.size() != 0) {
      std::memcpy(lease.data(), source.data(), source.size());
    }
    return std::move(lease).publish();
  }

 private:
  MemoryDomain from_;
  MemoryDomain to_;
};

void register_builtin(MemoryDomainConverterRegistry& registry, MemoryDomain from, MemoryDomain to) {
  // Cannot fail: the registry is new and the pairs distinct.
  (void)registry.register_converter(std::make_shared<HostCopyConverter>(from, to));
}
#endif

ParamSpec domain_param(std::string id, std::string help) {
  ParamSpec spec;
  spec.id = std::move(id);
  spec.type = ParamType::Enum;
  for (const MemoryDomain domain : kDomains) {
    spec.enum_values.push_back(domain_text(domain));
  }
  spec.category = ParamCategory::NodeConstruction;
  spec.help = std::move(help);
  return spec;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): private, two call sites.
ParamSpec int_param(std::string id, std::int64_t default_value, double max, std::string help) {
  ParamSpec spec;
  spec.id = std::move(id);
  spec.type = ParamType::Int;
  spec.default_value = default_value;
  spec.min = 1;
  spec.max = max;
  spec.category = ParamCategory::Initialization;
  spec.help = std::move(help);
  return spec;
}

// fe.transfer: one packet in, the same packet with its payloads converted out.
class TransferNode final : public Node {
 public:
  explicit TransferNode(std::shared_ptr<const MemoryDomainConverter> converter) noexcept
      : converter_(std::move(converter)) {}

  Status configure(const NodeConfig& config) override {
    const auto* from = config.values.get<std::string>("from");
    const auto* to = config.values.get<std::string>("to");
    if (from == nullptr || to == nullptr || *from != memory_domain_name(converter_->from()) ||
        *to != memory_domain_name(converter_->to())) {
      return invalid_argument_error("transfer node '" + config.instance_id +
                                    "': from and to must stay " +
                                    pair_text(converter_->from(), converter_->to()) +
                                    " (they set the port domains; only the graph can change them)");
    }
    const auto* block_size = config.values.get<std::int64_t>("block_size");
    const auto* max_blocks = config.values.get<std::int64_t>("max_blocks");
    block_size_ = static_cast<std::size_t>(block_size != nullptr ? *block_size : kDefaultBlockSize);
    max_blocks_ =
        static_cast<std::uint32_t>(max_blocks != nullptr ? *max_blocks : kDefaultMaxBlocks);
    return {};
  }

  Status prepare(LifecycleContext& ctx) override {
    BufferPoolOptions options;
    options.name = std::string(ctx.instance_id()) + ".transfer";
    options.memory_domain = converter_->to();
    options.size_classes.push_back(SizeClassOptions{block_size_, max_blocks_, 0});
    options.hooks = ctx.hooks();
    // HostHeap targets follow the domain's memory hint; other domains cannot be placed.
    if (options.memory_domain == MemoryDomain::HostHeap) {
      options.numa = ctx.numa_placement();
    }
    FE_ASSIGN_OR_RETURN(pool_, BufferPool::create(std::move(options)));
    known_free_.store(0, std::memory_order_relaxed);
    return {};
  }

  Status process(ProcessContext& ctx) override {
    const PacketRef input = ctx.input_ref(0);
    if (input == nullptr) {
      return {};
    }
    if (input->payload_count() == 0) {
      return ctx.emit(0, input);
    }
    Packet out = *input;
    out.clear_payloads();
    // Views of one buffer (planes, slices) share one converted buffer.
    std::vector<std::pair<const void*, BufferHandle>> converted;
    for (std::size_t i = 0; i < input->payload_count(); ++i) {
      const BufferView& view = input->payload(i);
      FE_ASSIGN_OR_RETURN(BufferHandle buffer, converted_buffer(view.buffer(), converted));
      FE_ASSIGN_OR_RETURN(BufferView moved,
                          BufferView::create(std::move(buffer), view.offset(), view.length()));
      if (view.layout().rank != 0) {
        FE_ASSIGN_OR_RETURN(moved, moved.with_layout(view.layout()));
      }
      FE_RETURN_IF_ERROR(out.add_payload(moved.with_plane(view.plane())));
    }
    return ctx.emit(0, std::move(out));
  }

  detail::TransferCounts counts() const noexcept {
    return {conversions_.load(std::memory_order_relaxed), bytes_.load(std::memory_order_relaxed)};
  }

  // Whether the pool has a free buffer for every payload buffer of `packet` (views of one
  // buffer share one), so that process() cannot exhaust it. Called by the scheduler while no
  // activation runs: nothing else acquires from the pool, and releases only add room.
  Result<bool> has_room(const Packet& packet) {
    std::uint64_t needed = 0;
    for (std::size_t i = 0; i < packet.payload_count(); ++i) {
      const void* key = storage(packet.payload(i).buffer());
      bool shared = false;
      for (std::size_t j = 0; j < i && !shared; ++j) {
        shared = storage(packet.payload(j).buffer()) == key;
      }
      needed += shared ? 0 : 1;
    }
    if (needed <= known_free_.load(std::memory_order_relaxed)) {
      return true;  // free at the last look, less what process() took since
    }
    const BufferPoolStats stats = pool_.stats();
    if (needed > stats.capacity_blocks) {
      return resource_exhausted_error("pool '" + pool_.name() + "' cannot hold the " +
                                      std::to_string(needed) +
                                      " converted buffers of one packet (max_blocks " +
                                      std::to_string(stats.capacity_blocks) + ")");
    }
    known_free_.store(stats.capacity_blocks - stats.in_use_blocks, std::memory_order_relaxed);
    return needed <= stats.capacity_blocks - stats.in_use_blocks;
  }

  std::string pool_text() const {
    return "pool '" + pool_.name() + "' (max_blocks " +
           std::to_string(pool_.stats().capacity_blocks) + ")";
  }

 private:
  // The storage `source` refers to: its bytes, or its device memory (GpuDevice buffers have
  // no host bytes).
  static const void* storage(const BufferHandle& source) noexcept {
    if (source.data() != nullptr) {
      return source.data();
    }
    // NOLINTNEXTLINE(performance-no-int-to-ptr): an identity, never dereferenced.
    return reinterpret_cast<const void*>(  // NOLINT(*-reinterpret-cast)
        static_cast<std::uintptr_t>(source.device_memory().handle));
  }

  Result<BufferHandle> converted_buffer(const BufferHandle& source,
                                        std::vector<std::pair<const void*, BufferHandle>>& done) {
    const void* key = storage(source);
    for (const auto& entry : done) {
      if (entry.first == key) {
        return entry.second;
      }
    }
    FE_ASSIGN_OR_RETURN(BufferHandle buffer, converter_->convert(source, pool_));
    if (buffer.memory_domain() != converter_->to() || buffer.size() != source.size()) {
      return internal_error("memory domain converter " +
                            pair_text(converter_->from(), converter_->to()) +
                            " returned a buffer of another domain or size");
    }
    const std::uint64_t free = known_free_.load(std::memory_order_relaxed);
    known_free_.store(free != 0 ? free - 1 : 0, std::memory_order_relaxed);
    pool_.copy_stats().record(CopyReason::Transfer, source.size());
    conversions_.fetch_add(1, std::memory_order_relaxed);
    bytes_.fetch_add(source.size(), std::memory_order_relaxed);
    done.emplace_back(key, buffer);
    return buffer;
  }

  std::shared_ptr<const MemoryDomainConverter> converter_;
  std::size_t block_size_ = static_cast<std::size_t>(kDefaultBlockSize);
  std::uint32_t max_blocks_ = static_cast<std::uint32_t>(kDefaultMaxBlocks);
  BufferPool pool_;
  std::atomic<std::uint64_t> conversions_{0};
  std::atomic<std::uint64_t> bytes_{0};
  // A lower bound of the pool's free buffers (has_room() refreshes it from the pool).
  std::atomic<std::uint64_t> known_free_{0};
};

}  // namespace

// ---- MemoryDomainConverterRegistry ----

MemoryDomainConverterRegistry& MemoryDomainConverterRegistry::global() {
  // Never destroyed: revisions built late in shutdown may still look converters up.
  struct Builtin {
    detail::Immortal<MemoryDomainConverterRegistry> registry;
    Builtin() {
#ifdef FE_WITH_SHM_IPC
      register_builtin(registry.get(), MemoryDomain::HostHeap, MemoryDomain::SharedMemory);
      register_builtin(registry.get(), MemoryDomain::SharedMemory, MemoryDomain::HostHeap);
#endif
    }
  };
  static Builtin instance;
  return instance.registry.get();
}

Status MemoryDomainConverterRegistry::register_converter(
    std::shared_ptr<const MemoryDomainConverter> converter) {
  if (converter == nullptr) {
    return invalid_argument_error("memory domain converter is null");
  }
  const MemoryDomain from = converter->from();
  const MemoryDomain to = converter->to();
  if (from == to) {
    return invalid_argument_error("memory domain converter " + pair_text(from, to) +
                                  " does not change the domain");
  }
  if (!detail::pool_domain_supported(to)) {
    // A transfer node acquires the converted buffers from a pool of the target domain.
    return invalid_argument_error("memory domain converter " + pair_text(from, to) +
                                  ": no buffer pool allocates " + domain_text(to) +
                                  " in this build");
  }
  const std::scoped_lock lock(mutex_);
  for (const auto& existing : converters_) {
    if (existing->from() == from && existing->to() == to) {
      return {StatusCode::AlreadyExists,
              "memory domain converter " + pair_text(from, to) + " is already registered"};
    }
  }
  converters_.push_back(std::move(converter));
  return {};
}

Status MemoryDomainConverterRegistry::unregister_converter(MemoryDomain from, MemoryDomain to) {
  const std::scoped_lock lock(mutex_);
  const auto it = std::find_if(converters_.begin(), converters_.end(),
                               [&](const auto& c) { return c->from() == from && c->to() == to; });
  if (it == converters_.end()) {
    return not_found_error("no memory domain converter " + pair_text(from, to));
  }
  converters_.erase(it);
  return {};
}

std::shared_ptr<const MemoryDomainConverter> MemoryDomainConverterRegistry::find(
    MemoryDomain from, MemoryDomain to) const {
  const std::scoped_lock lock(mutex_);
  for (const auto& converter : converters_) {
    if (converter->from() == from && converter->to() == to) {
      return converter;
    }
  }
  return nullptr;
}

std::vector<std::pair<MemoryDomain, MemoryDomain>> MemoryDomainConverterRegistry::pairs() const {
  const std::scoped_lock lock(mutex_);
  std::vector<std::pair<MemoryDomain, MemoryDomain>> out;
  out.reserve(converters_.size());
  for (const auto& converter : converters_) {
    out.emplace_back(converter->from(), converter->to());
  }
  return out;
}

// ---- detail ----

namespace detail {

Result<MemoryDomain> memory_domain_from_name(std::string_view name) {
  for (const MemoryDomain domain : kDomains) {
    if (memory_domain_name(domain) == name) {
      return domain;
    }
  }
  return invalid_argument_error("unknown memory domain '" + std::string(name) + "'");
}

NodeDescriptor transfer_descriptor(const PortDescriptor& in, const PortDescriptor& out) {
  NodeDescriptor d;
  d.type_id = std::string(kTransferNodeType);
  d.display_name = "Memory domain transfer";
  d.version = {1, 0, 0};
  d.implementation_version = "builtin";
  d.concurrency = Concurrency::instance_serial();
  PortDescriptor input = PortDescriptor::of("in", in.data_type);
  input.schema_id = in.schema_id;
  input.schema_version = in.schema_version;
  input.memory_domain = in.memory_domain;
  input.traffic_class = in.traffic_class;
  PortDescriptor output = PortDescriptor::of("out", out.data_type);
  output.schema_id = out.schema_id;
  output.schema_version = out.schema_version;
  output.memory_domain = out.memory_domain;
  output.traffic_class = out.traffic_class;
  d.inputs.push_back(std::move(input));
  d.outputs.push_back(std::move(output));
  d.params.push_back(domain_param("from", "Memory domain of the input."));
  d.params.push_back(domain_param("to", "Memory domain of the output."));
  d.params.push_back(int_param("block_size", kDefaultBlockSize, kMaxBlockSize,
                               "Largest payload buffer converted, in bytes."));
  d.params.push_back(
      int_param("max_blocks", kDefaultMaxBlocks, kMaxBlocks, "Converted buffers alive at once."));
  return d;
}

Result<NodeDescriptor> transfer_descriptor(const ParamSet& graph_values) {
  const auto* from_name = graph_values.get<std::string>("from");
  const auto* to_name = graph_values.get<std::string>("to");
  if (from_name == nullptr || to_name == nullptr) {
    return invalid_argument_error(
        "a transfer node needs the memory domains 'from' and 'to' in its graph config");
  }
  FE_ASSIGN_OR_RETURN(const MemoryDomain from, memory_domain_from_name(*from_name));
  FE_ASSIGN_OR_RETURN(const MemoryDomain to, memory_domain_from_name(*to_name));
  if (from == to) {
    return invalid_argument_error("a transfer node's 'from' and 'to' must differ (both " +
                                  domain_text(from) + ")");
  }
  PortDescriptor in = PortDescriptor::of("in");
  in.memory_domain = from;
  PortDescriptor out = PortDescriptor::of("out");
  out.memory_domain = to;
  return transfer_descriptor(in, out);
}

NodeFactory transfer_factory(std::shared_ptr<const MemoryDomainConverter> converter) {
  return [converter = std::move(converter)] {
    return std::unique_ptr<Node>(new TransferNode(converter));
  };
}

Result<std::shared_ptr<const MemoryDomainConverter>> find_converter(MemoryDomain from,
                                                                    MemoryDomain to) {
  std::shared_ptr<const MemoryDomainConverter> converter =
      MemoryDomainConverterRegistry::global().find(from, to);
  if (converter == nullptr) {
    return not_found_error("no memory domain converter " + pair_text(from, to) + " is registered");
  }
  return converter;
}

TransferCounts transfer_counts(const Node* node) noexcept {
  const auto* transfer = dynamic_cast<const TransferNode*>(node);
  return transfer != nullptr ? transfer->counts() : TransferCounts{};
}

Result<bool> transfer_has_room(Node* node, const Packet& packet) {
  auto* transfer = dynamic_cast<TransferNode*>(node);
  return transfer != nullptr ? transfer->has_room(packet) : Result<bool>(true);
}

std::string transfer_pool_text(const Node* node) {
  const auto* transfer = dynamic_cast<const TransferNode*>(node);
  return transfer != nullptr ? transfer->pool_text() : std::string();
}

}  // namespace detail
}  // namespace fe
