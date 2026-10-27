// GPU device memory (MemoryDomain::GpuDevice): the emulated backend, registration, device
// pools and buffers, GpuQueueBound queues, and Source(HostHeap) -> GPU node -> Sink(HostHeap)
// with the upload and download transfers GraphBuilder inserts.
#include "flowengine/device_backend.h"

#include <algorithm>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/copy_stats.h"
#include "flowengine/debug.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/memory_transfer.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "test_support.h"

namespace {

constexpr std::size_t kPayload = 4096;
constexpr std::uint64_t kPackets = 5;

// Registers an emulated backend for the lifetime of a test.
class ScopedBackend {
 public:
  ScopedBackend() : backend_(fe::emulated_device_backend()) {
    REQUIRE(fe::register_device_backend(backend_).ok());
  }
  ScopedBackend(const ScopedBackend&) = delete;
  ScopedBackend& operator=(const ScopedBackend&) = delete;
  ScopedBackend(ScopedBackend&&) = delete;
  ScopedBackend& operator=(ScopedBackend&&) = delete;
  ~ScopedBackend() { (void)fe::unregister_device_backend(); }

  fe::EmulatedDeviceBackend& operator*() const noexcept { return *backend_; }
  fe::EmulatedDeviceBackend* operator->() const noexcept { return backend_.get(); }
  const std::shared_ptr<fe::EmulatedDeviceBackend>& get() const noexcept { return backend_; }

 private:
  std::shared_ptr<fe::EmulatedDeviceBackend> backend_;
};

fe::Result<fe::BufferPool> device_pool(std::size_t block_size, std::uint32_t max_blocks) {
  fe::BufferPoolOptions options;
  options.name = "device_pool";
  options.memory_domain = fe::MemoryDomain::GpuDevice;
  options.size_classes.push_back({block_size, max_blocks, 0});
  return fe::BufferPool::create(std::move(options));
}

// A device buffer holding `bytes`.
fe::BufferHandle upload(const fe::BufferPool& pool, const std::vector<std::byte>& bytes) {
  fe::Result<fe::WritableLease> lease = pool.acquire(bytes.size());
  REQUIRE(lease.ok());
  fe::DeviceBackend* backend = lease->device_backend();
  REQUIRE(backend != nullptr);
  const fe::Result<fe::DeviceFence> fence =
      backend->copy_to_device({}, bytes.data(), lease->device_memory(), 0, bytes.size());
  REQUIRE(fence.ok());
  REQUIRE(backend->wait(*fence).ok());
  return std::move(lease).value().publish();
}

std::vector<std::byte> download(const fe::BufferHandle& buffer, std::size_t offset,
                                std::size_t length) {
  std::vector<std::byte> bytes(length);
  fe::DeviceBackend* backend = buffer.device_backend();
  REQUIRE(backend != nullptr);
  const fe::Result<fe::DeviceFence> fence =
      backend->copy_to_host({}, buffer.device_memory(), offset, bytes.data(), length);
  REQUIRE(fence.ok());
  REQUIRE(backend->wait(*fence).ok());
  return bytes;
}

std::vector<std::byte> pattern(std::size_t size, std::uint64_t seed) {
  std::vector<std::byte> bytes(size);
  for (std::size_t i = 0; i < size; ++i) {
    bytes[i] = static_cast<std::byte>((seed + i) % 251);
  }
  return bytes;
}

const fe::NodeMetrics* find_metrics(const std::vector<fe::NodeMetrics>& metrics,
                                    const std::string& id) {
  for (const fe::NodeMetrics& m : metrics) {
    if (m.id == id) {
      return &m;
    }
  }
  return nullptr;
}

}  // namespace

TEST_CASE("The emulated device backend allocates, copies, imports and counts") {
  fe::EmulatedDeviceBackend backend(fe::EmulatedDeviceBackend::Options{1024});
  const fe::DeviceInfo info = backend.info();
  CHECK(info.name == "emulated (host memory, not a GPU)");
  CHECK(info.device_count == 1);
  CHECK(info.max_allocation == 1024);

  fe::Result<fe::DeviceMemory> memory = backend.allocate(0, 512);
  REQUIRE(memory.ok());
  CHECK(memory->valid());
  CHECK(memory->size == 512);
  CHECK(backend.allocate(0, 600).status().code() == fe::StatusCode::ResourceExhausted);
  CHECK(backend.allocate(1, 8).status().code() == fe::StatusCode::InvalidArgument);

  const fe::Result<fe::DeviceQueue> queue = backend.create_queue(0);
  REQUIRE(queue.ok());
  CHECK(queue->valid());
  const std::vector<std::byte> in = pattern(256, 7);
  fe::Result<fe::DeviceFence> fence = backend.copy_to_device(*queue, in.data(), *memory, 100, 256);
  REQUIRE(fence.ok());
  CHECK(backend.wait(*fence).ok());
  std::vector<std::byte> out(256);
  fence = backend.copy_to_host(*queue, *memory, 100, out.data(), 256);
  REQUIRE(fence.ok());
  CHECK(backend.wait(*fence).ok());
  CHECK(out == in);
  fence = backend.signal(*queue);
  REQUIRE(fence.ok());
  CHECK(backend.wait(*fence).ok());
  CHECK(backend.copy_to_host(*queue, *memory, 300, out.data(), 256).status().code() ==
        fe::StatusCode::OutOfRange);
  backend.destroy_queue(*queue);
  CHECK(backend.signal(*queue).status().code() == fe::StatusCode::InvalidArgument);

  std::vector<std::byte> host = pattern(64, 3);
  fe::ExternalDeviceMemory external;
  external.handle = reinterpret_cast<std::uintptr_t>(host.data());  // NOLINT(*-reinterpret-cast)
  external.size = host.size();
  const fe::Result<fe::DeviceMemory> imported = backend.import_external(external);
  REQUIRE(imported.ok());
  std::vector<std::byte> read(64);
  fence = backend.copy_to_host({}, *imported, 0, read.data(), 64);
  REQUIRE(fence.ok());
  CHECK(backend.wait(*fence).ok());
  CHECK(read == host);
  backend.deallocate(*imported);
  backend.deallocate(*memory);

  const fe::EmulatedDeviceStats stats = backend.stats();
  CHECK(stats.allocations == 1);
  CHECK(stats.deallocations == 1);
  CHECK(stats.allocated_bytes == 0);
  CHECK(stats.imports == 1);
  CHECK(stats.uploads == 1);
  CHECK(stats.upload_bytes == 256);
  CHECK(stats.downloads == 2);
  CHECK(stats.download_bytes == 256 + 64);
  CHECK(stats.queues_created == 1);
  CHECK(stats.queues_destroyed == 1);
  CHECK(stats.fences == 4);
  CHECK(stats.waits == 4);
}

TEST_CASE("A registered device backend enables GpuDevice pools and its converters") {
  CHECK(fe::registered_device_backend() == nullptr);
  const fe::Result<fe::BufferPool> refused = device_pool(kPayload, 2);
  REQUIRE_FALSE(refused.ok());
  CHECK(refused.status().code() == fe::StatusCode::Unimplemented);
  CHECK(refused.status().message() ==
        "buffer pool 'device_pool': memory domain 'GpuDevice' needs a registered DeviceBackend "
        "(none is registered)");
  CHECK(fe::register_device_backend(nullptr).code() == fe::StatusCode::InvalidArgument);
  CHECK(fe::unregister_device_backend().code() == fe::StatusCode::NotFound);

  fe::MemoryDomainConverterRegistry& converters = fe::MemoryDomainConverterRegistry::global();
  {
    const ScopedBackend backend;
    CHECK(fe::registered_device_backend() == backend.get());
    const fe::Status again = fe::register_device_backend(fe::emulated_device_backend());
    CHECK(again.code() == fe::StatusCode::AlreadyExists);
    CHECK(converters.find(fe::MemoryDomain::HostHeap, fe::MemoryDomain::GpuDevice) != nullptr);
    CHECK(converters.find(fe::MemoryDomain::GpuDevice, fe::MemoryDomain::HostHeap) != nullptr);

    fe::Result<fe::BufferPool> pool = device_pool(kPayload, 2);
    REQUIRE(pool.ok());
    CHECK(pool->memory_domain() == fe::MemoryDomain::GpuDevice);
    fe::BufferPoolOptions wrong_device;
    wrong_device.memory_domain = fe::MemoryDomain::GpuDevice;
    wrong_device.device = 1;
    wrong_device.size_classes.push_back({kPayload, 1, 0});
    CHECK(fe::BufferPool::create(wrong_device).status().code() == fe::StatusCode::InvalidArgument);

    const fe::BufferHandle buffer = upload(*pool, pattern(kPayload, 1));
    CHECK(backend->stats().allocations == 1);
    CHECK(pool->stats().allocated_bytes == kPayload);
  }
  // The backend is gone, the converters with it.
  CHECK(fe::registered_device_backend() == nullptr);
  CHECK(converters.find(fe::MemoryDomain::HostHeap, fe::MemoryDomain::GpuDevice) == nullptr);
  CHECK(converters.find(fe::MemoryDomain::GpuDevice, fe::MemoryDomain::HostHeap) == nullptr);
  CHECK(device_pool(kPayload, 2).status().code() == fe::StatusCode::Unimplemented);
}

TEST_CASE("Device buffers keep handle semantics and are never read on the host") {
  const ScopedBackend backend;
  fe::Result<fe::BufferPool> pool = device_pool(kPayload, 4);
  REQUIRE(pool.ok());
  const std::vector<std::byte> bytes = pattern(kPayload, 5);
  fe::BufferHandle buffer = upload(*pool, bytes);
  CHECK(buffer.memory_domain() == fe::MemoryDomain::GpuDevice);
  CHECK(buffer.data() == nullptr);
  CHECK(buffer.size() == kPayload);
  CHECK(buffer.device_memory().valid());
  CHECK(buffer.device_memory().size == kPayload);
  CHECK(buffer.device_backend() == backend.get().get());
  CHECK(buffer.numa_node() == -1);
  CHECK_FALSE(fe::host_accessible(fe::MemoryDomain::GpuDevice));
  CHECK(fe::memory_domain_name(fe::MemoryDomain::GpuDevice) == "GpuDevice");

  // Fan-out shares the device memory; copy-on-write does not copy it.
  fe::BufferHandle shared = buffer;
  CHECK(shared.device_memory().handle == buffer.device_memory().handle);
  const fe::Result<fe::WritableLease> cow =
      fe::WritableLease::acquire(shared, fe::WritePolicy::CopyOnWrite);
  CHECK(cow.status().code() == fe::StatusCode::FailedPrecondition);
  CHECK(shared.valid());
  shared.reset();
  fe::Result<fe::WritableLease> exclusive =
      fe::WritableLease::acquire(buffer, fe::WritePolicy::RequireExclusive);
  REQUIRE(exclusive.ok());
  CHECK(exclusive->data() == nullptr);
  CHECK(exclusive->device_memory().valid());
  buffer = std::move(exclusive).value().publish();
  CHECK(download(buffer, 0, kPayload) == bytes);

  // A view into a device buffer has no host bytes either, whatever its offset.
  fe::Result<fe::BufferView> part = fe::BufferView::create(buffer, 16, 32);
  REQUIRE(part.ok());
  CHECK(part->data() == nullptr);
  CHECK(part->slice(4, 4)->data() == nullptr);

  // Re-importing memory the backend already holds is refused.
  fe::ExternalDeviceMemory alias;
  alias.handle = buffer.device_memory().handle + 8;
  alias.size = 16;
  CHECK(pool->import_device_memory(alias).status().code() == fe::StatusCode::InvalidArgument);

  // Host copies refuse device views.
  const fe::BufferPool host = fe_test::make_pool(kPayload, 2);
  const fe::Status copy = fe::copy_payload(fe::BufferView(buffer), host).status();
  CHECK(copy.code() == fe::StatusCode::FailedPrecondition);
  CHECK(fe::copy_payload(fe::BufferView(fe_test::make_filled(host, 16)), *pool).status().code() ==
        fe::StatusCode::FailedPrecondition);

  // Previews do not read device memory.
  fe::Packet packet;
  REQUIRE(packet.add_payload(fe::BufferView(buffer)).ok());
#ifdef FE_HAVE_DEBUG  // the preview is part of the debugger
  const fe::PacketView view = fe::inspect_packet(packet, {}, {});
  REQUIRE(view.payloads.size() == 1);
  CHECK(view.payloads[0].domain == fe::MemoryDomain::GpuDevice);
  CHECK_FALSE(view.payloads[0].readable);
  CHECK(view.payloads[0].bytes.empty());
#endif
}

TEST_CASE("Imported device memory is a buffer released through its deleter") {
  const ScopedBackend backend;
  fe::Result<fe::BufferPool> pool = device_pool(kPayload, 1);
  REQUIRE(pool.ok());
  std::vector<std::byte> owned = pattern(100, 9);
  std::atomic<int> released{0};
  fe::ExternalDeviceMemory external;
  external.handle = reinterpret_cast<std::uintptr_t>(owned.data());  // NOLINT(*-reinterpret-cast)
  external.size = owned.size();
  external.deleter = [&released] { released.fetch_add(1); };
  fe::Result<fe::BufferHandle> imported = pool->import_device_memory(std::move(external));
  REQUIRE(imported.ok());
  CHECK(imported->memory_domain() == fe::MemoryDomain::GpuDevice);
  CHECK(imported->size() == 100);
  CHECK(download(*imported, 0, 100) == owned);
  CHECK(pool->stats().allocated_blocks == 0);
  fe::BufferHandle copy = *imported;
  imported->reset();
  CHECK(released.load() == 0);
  copy.reset();
  CHECK(released.load() == 1);
  CHECK(backend->stats().imports == 1);

  const fe::BufferPool host = fe_test::make_pool(kPayload, 1);
  fe::ExternalDeviceMemory other;
  other.handle = 1;
  CHECK(host.import_device_memory(other).status().code() == fe::StatusCode::FailedPrecondition);
}

TEST_CASE("Without a device backend a GpuDevice port fails to build") {
  fe::NodeRegistry registry;
  fe::NodeDescriptor gpu = fe_test::describe("t.gpu", {"in"}, {"out"});
  gpu.inputs[0].memory_domain = fe::MemoryDomain::GpuDevice;
  gpu.outputs[0].memory_domain = fe::MemoryDomain::GpuDevice;
  fe_test::add_type(registry, gpu, {});
  fe_test::add_type(registry, fe_test::describe("t.source", {}, {"out"}), {});
  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.source")
      .add_node("gpu", "t.gpu")
      .connect({"src", "out"}, {"gpu", "in"});
  const fe::Status status = builder.build().status();
  CHECK(status.code() == fe::StatusCode::FailedPrecondition);
  CHECK(status.message() ==
        "graph 'g': node 'gpu': input port 'in' is in memory domain GpuDevice, which needs a "
        "registered DeviceBackend (none is registered)");
  const std::vector<fe::GraphIssue> issues = builder.check();
  REQUIRE(issues.size() == 1);
  CHECK(issues[0].element == fe::GraphElement::Node);
  CHECK(issues[0].check == fe::GraphCheck::PortType);
  // With a backend the same graph builds (the edge gets an upload).
  const ScopedBackend backend;
  CHECK(fe_test::build(builder).transfers().size() == 1);

  // Graph inputs and outputs carry host packets: they cannot bind a GpuDevice port.
  fe::GraphBuilder bound("g", registry);
  bound.add_node("gpu", "t.gpu").add_input("in", {"gpu", "in"}).add_output("out", {"gpu", "out"});
  const std::vector<fe::GraphIssue> bindings = bound.check();
  REQUIRE(bindings.size() == 2);
  CHECK(bindings[0].element == fe::GraphElement::Input);
  CHECK(bindings[0].check == fe::GraphCheck::PortType);
  CHECK(bindings[1].element == fe::GraphElement::Output);
  CHECK(bindings[1].status.message() ==
        "graph 'g': graph output 'out': port 'out' is in memory domain GpuDevice; graph inputs "
        "and outputs carry host payloads (bind a port on the host side of a transfer)");
}

TEST_CASE("Host source -> GPU node -> host sink runs on the emulated backend") {
  const ScopedBackend backend;
  fe::CopyStats stats;
  const fe::BufferPool host = fe_test::make_pool(kPayload, 8);
  fe::NodeRegistry registry;

  auto next = std::make_shared<std::atomic<std::uint64_t>>(0);
  fe_test::NodeHooks source;
  source.process = [&host, next](fe::ProcessContext& ctx) {
    const std::uint64_t seq = next->fetch_add(1);
    const std::vector<std::byte> bytes = pattern(kPayload, seq);
    FE_ASSIGN_OR_RETURN(fe::WritableLease lease, host.acquire(kPayload));
    std::copy(bytes.begin(), bytes.end(), lease.data());
    fe::Packet packet;
    packet.header().sequence = seq;
    FE_RETURN_IF_ERROR(packet.add_payload(fe::BufferView(std::move(lease).publish())));
    if (seq + 1 == kPackets) {
      ctx.source_done();
    }
    return ctx.emit(0, std::move(packet));
  };
  fe_test::add_type(registry, fe_test::describe("t.source", {}, {"out"}), source);

  // The GPU node adds 1 to every byte "on the device": download, add, upload on its queue.
  struct Gpu {
    fe::BufferPool pool;
    std::atomic<std::uint64_t> prepare_queue{0};
    std::atomic<int> wrong_queue{0};
    std::atomic<int> host_bytes{0};
  };
  auto gpu_state = std::make_shared<Gpu>();
  fe_test::NodeHooks gpu;
  gpu.prepare = [gpu_state](fe::LifecycleContext& ctx) {
    gpu_state->prepare_queue = ctx.device_queue().handle;
    if (ctx.device_backend() == nullptr || !ctx.device_queue().valid()) {
      return fe::failed_precondition_error("no device queue");
    }
    fe::BufferPoolOptions options;
    options.name = "gpu.out";
    options.memory_domain = fe::MemoryDomain::GpuDevice;
    // A block per packet: a source running ahead can have every packet in flight at once.
    options.size_classes.push_back({kPayload, static_cast<std::uint32_t>(kPackets), 0});
    FE_ASSIGN_OR_RETURN(gpu_state->pool, fe::BufferPool::create(std::move(options)));
    return fe::Status();
  };
  gpu.process = [gpu_state](fe::ProcessContext& ctx) {
    const fe::DeviceQueue queue = ctx.device_queue();
    fe::DeviceBackend* device = ctx.device_backend();
    if (queue.handle != gpu_state->prepare_queue) {
      gpu_state->wrong_queue.fetch_add(1);
    }
    const fe::Packet* input = ctx.input(0);
    const fe::BufferView& view = input->payload(0);
    if (view.data() != nullptr) {
      gpu_state->host_bytes.fetch_add(1);
    }
    std::vector<std::byte> bytes(view.length());
    FE_ASSIGN_OR_RETURN(fe::DeviceFence in,
                        device->copy_to_host(queue, view.buffer().device_memory(), view.offset(),
                                             bytes.data(), bytes.size()));
    FE_RETURN_IF_ERROR(device->wait(in));
    for (std::byte& b : bytes) {
      b = static_cast<std::byte>(std::to_integer<unsigned>(b) + 1);
    }
    FE_ASSIGN_OR_RETURN(fe::WritableLease lease, gpu_state->pool.acquire(bytes.size()));
    FE_ASSIGN_OR_RETURN(
        fe::DeviceFence out,
        device->copy_to_device(queue, bytes.data(), lease.device_memory(), 0, bytes.size()));
    FE_RETURN_IF_ERROR(device->wait(out));
    fe::Packet packet = *input;
    packet.clear_payloads();
    FE_RETURN_IF_ERROR(packet.add_payload(fe::BufferView(std::move(lease).publish())));
    return ctx.emit(0, std::move(packet));
  };
  fe::NodeDescriptor gpu_type =
      fe_test::describe("t.gpu", {"in"}, {"out"}, fe::Concurrency::gpu_queue_bound());
  gpu_type.inputs[0].memory_domain = fe::MemoryDomain::GpuDevice;
  gpu_type.outputs[0].memory_domain = fe::MemoryDomain::GpuDevice;
  fe_test::add_type(registry, gpu_type, gpu);

  std::atomic<int> seen{0};
  std::atomic<int> wrong{0};
  fe_test::NodeHooks sink;
  sink.process = [&seen, &wrong](fe::ProcessContext& ctx) {
    const fe::Packet* packet = ctx.input(0);
    const fe::BufferView& view = packet->payload(0);
    const std::uint64_t seq = packet->header().sequence;
    bool same = view.memory_domain() == fe::MemoryDomain::HostHeap && view.length() == kPayload;
    for (std::size_t i = 0; same && i < kPayload; ++i) {
      same = view.data()[i] == static_cast<std::byte>((seq + i) % 251 + 1);
    }
    wrong.fetch_add(same ? 0 : 1);
    seen.fetch_add(1);
    return fe::Status();
  };
  fe_test::add_type(registry, fe_test::describe("t.sink", {"in"}, {}), sink);

  fe::GraphBuilder builder("g", registry);
  builder.add_node("src", "t.source")
      .add_node("gpu", "t.gpu")
      .add_node("sink", "t.sink")
      .connect({"src", "out"}, {"gpu", "in"})
      .connect({"gpu", "out"}, {"sink", "in"});
  const fe::GraphRevision graph = fe_test::build(builder);
  REQUIRE(graph.transfers().size() == 2);
  CHECK(graph.transfers()[0].node == "fe-transfer-src-out-gpu-in");
  CHECK(graph.transfers()[0].from_domain == fe::MemoryDomain::HostHeap);
  CHECK(graph.transfers()[0].to_domain == fe::MemoryDomain::GpuDevice);
  CHECK(graph.transfers()[1].node == "fe-transfer-gpu-out-sink-in");
  CHECK(graph.transfers()[1].from_domain == fe::MemoryDomain::GpuDevice);
  CHECK(graph.transfers()[1].to_domain == fe::MemoryDomain::HostHeap);

  fe::EngineOptions options;
  options.hooks.copy_stats = &stats;
  const auto engine = fe_test::make_engine(std::move(options));
  {
    auto instance = engine->instantiate(graph);
    REQUIRE(instance.ok());
    CHECK(backend->stats().queues_created == 1);
    const fe::Status run = (*instance)->run_single_shot({}).status();
    INFO(run.to_string());
    REQUIRE(run.ok());

    CHECK(seen.load() == static_cast<int>(kPackets));
    CHECK(wrong.load() == 0);
    CHECK(gpu_state->prepare_queue.load() != 0);
    CHECK(gpu_state->wrong_queue.load() == 0);
    CHECK(gpu_state->host_bytes.load() == 0);
    const fe::CopyStatsSnapshot copies = stats.snapshot();
    CHECK(copies.transfer_copies == 2 * kPackets);
    CHECK(copies.transfer_bytes == 2 * kPackets * kPayload);
    const std::vector<fe::NodeMetrics> metrics = (*instance)->node_metrics();
    for (const char* id : {"fe-transfer-src-out-gpu-in", "fe-transfer-gpu-out-sink-in"}) {
      const fe::NodeMetrics* transfer = find_metrics(metrics, id);
      REQUIRE(transfer != nullptr);
      CHECK(transfer->conversions == kPackets);
      CHECK(transfer->conversion_bytes == kPackets * kPayload);
    }
    // Upload transfer + GPU node, download GPU node + download transfer.
    const fe::EmulatedDeviceStats device = backend->stats();
    CHECK(device.uploads == 2 * kPackets);
    CHECK(device.downloads == 2 * kPackets);
    CHECK(device.fences == device.waits);
  }
  // The queue is destroyed with the node; the GPU node's pool is still referenced by its state.
  CHECK(backend->stats().queues_destroyed == 1);
  gpu_state->pool = fe::BufferPool();
  CHECK(backend->stats().allocated_bytes == 0);
}

TEST_CASE("A GpuQueueBound node without a backend runs without a queue") {
  fe::NodeRegistry registry;
  std::atomic<int> empty{0};
  fe_test::NodeHooks hooks;
  hooks.process = [&empty](fe::ProcessContext& ctx) {
    empty.fetch_add(ctx.device_backend() == nullptr && !ctx.device_queue().valid() ? 1 : 0);
    ctx.source_done();
    return fe::Status();
  };
  fe_test::add_type(
      registry, fe_test::describe("t.gpu", {}, {"out"}, fe::Concurrency::gpu_queue_bound()), hooks);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("gpu", "t.gpu");
  const auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  REQUIRE((*instance)->run_single_shot({}).ok());
  CHECK(empty.load() == 1);
}

TEST_CASE("A transfer converts distinct device payloads apart and shared ones once") {
  const ScopedBackend backend;
  fe::Result<fe::BufferPool> pool = device_pool(kPayload, 4);
  REQUIRE(pool.ok());
  fe::NodeRegistry registry;
  fe_test::NodeHooks source;
  source.process = [&pool](fe::ProcessContext& ctx) {
    const fe::BufferHandle first = upload(*pool, pattern(kPayload, 1));
    const fe::BufferHandle second = upload(*pool, pattern(kPayload, 2));
    fe::Packet packet;
    FE_RETURN_IF_ERROR(packet.add_payload(fe::BufferView(first)));
    FE_RETURN_IF_ERROR(packet.add_payload(fe::BufferView(second)));
    FE_ASSIGN_OR_RETURN(fe::BufferView half, fe::BufferView::create(first, 16, 32));
    FE_RETURN_IF_ERROR(packet.add_payload(half));
    ctx.source_done();
    return ctx.emit(0, std::move(packet));
  };
  fe::NodeDescriptor gpu = fe_test::describe("t.gpu", {}, {"out"});
  gpu.outputs[0].memory_domain = fe::MemoryDomain::GpuDevice;
  fe_test::add_type(registry, gpu, source);
  std::atomic<int> right{0};
  fe_test::NodeHooks sink;
  sink.process = [&right](fe::ProcessContext& ctx) {
    const fe::Packet& packet = *ctx.input(0);
    const auto host = [&](std::size_t i) {
      const fe::BufferView& v = packet.payload(i);
      return std::vector<std::byte>(v.data(), v.data() + v.length());
    };
    const std::vector<std::byte> first = pattern(kPayload, 1);
    const bool ok =
        packet.payload_count() == 3 && host(0) == first && host(1) == pattern(kPayload, 2) &&
        host(2) == std::vector<std::byte>(first.begin() + 16, first.begin() + 48) &&
        packet.payload(0).buffer().buffer_id() == packet.payload(2).buffer().buffer_id();
    right.fetch_add(ok ? 1 : 0);
    return fe::Status();
  };
  fe_test::add_type(registry, fe_test::describe("t.sink", {"in"}, {}), sink);
  fe::GraphBuilder builder("g", registry);
  builder.add_node("gpu", "t.gpu")
      .add_node("sink", "t.sink")
      .connect({"gpu", "out"}, {"sink", "in"});
  const auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  REQUIRE((*instance)->run_single_shot({}).ok());
  CHECK(right.load() == 1);
  CHECK(backend->stats().downloads == 2);
}
