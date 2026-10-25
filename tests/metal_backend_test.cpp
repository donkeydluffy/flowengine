// The Metal device backend (D15, FE_WITH_GPU_METAL): the DeviceBackend contract on the system's
// Metal device (the emulated backend's cases, without its counters), device pools and buffers,
// Source(HostHeap) -> GPU node on its Metal queue -> Sink(HostHeap) with the transfers
// GraphBuilder inserts, concurrent use, and repeated create/destroy cycles (run under `leaks`
// for the admission report). Every case returns early, with a message, when the system has
// no Metal device (CI virtual machines).
#include "flowengine/gpu/metal_backend.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/copy_stats.h"
#include "flowengine/device_backend.h"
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

// A Metal backend, or nullptr (with the reason printed once) when the system has no device.
std::shared_ptr<fe::DeviceBackend> metal_or_skip() {
  fe::Result<std::shared_ptr<fe::DeviceBackend>> backend = fe::metal_device_backend();
  if (!backend.ok()) {
    static std::atomic<bool> printed{false};
    if (!printed.exchange(true)) {
      std::printf("metal_backend_test: skipped: %s\n", backend.status().to_string().c_str());
    }
    REQUIRE(backend.status().code() == fe::StatusCode::Unavailable);
    return nullptr;
  }
  return *backend;
}

// Registers a backend for the lifetime of a test.
class ScopedRegistration {
 public:
  explicit ScopedRegistration(std::shared_ptr<fe::DeviceBackend> backend) {
    REQUIRE(fe::register_device_backend(std::move(backend)).ok());
  }
  ScopedRegistration(const ScopedRegistration&) = delete;
  ScopedRegistration& operator=(const ScopedRegistration&) = delete;
  ScopedRegistration(ScopedRegistration&&) = delete;
  ScopedRegistration& operator=(ScopedRegistration&&) = delete;
  ~ScopedRegistration() { (void)fe::unregister_device_backend(); }
};

std::vector<std::byte> pattern(std::size_t size, std::uint64_t seed) {
  std::vector<std::byte> bytes(size);
  for (std::size_t i = 0; i < size; ++i) {
    bytes[i] = static_cast<std::byte>((seed + i) % 251);
  }
  return bytes;
}

fe::Result<fe::BufferPool> device_pool(std::size_t block_size, std::uint32_t max_blocks) {
  fe::BufferPoolOptions options;
  options.name = "metal_pool";
  options.memory_domain = fe::MemoryDomain::GpuDevice;
  options.size_classes.push_back({block_size, max_blocks, 0});
  return fe::BufferPool::create(std::move(options));
}

// NOLINTBEGIN(bugprone-easily-swappable-parameters): offset, then size, as the backend.
void put(fe::DeviceBackend& backend, const fe::DeviceQueue& queue, const fe::DeviceMemory& memory,
         std::size_t offset, const std::vector<std::byte>& bytes) {
  const fe::Result<fe::DeviceFence> fence =
      backend.copy_to_device(queue, bytes.data(), memory, offset, bytes.size());
  REQUIRE(fence.ok());
  REQUIRE(backend.wait(*fence).ok());
}

std::vector<std::byte> get(fe::DeviceBackend& backend, const fe::DeviceQueue& queue,
                           const fe::DeviceMemory& memory, std::size_t offset, std::size_t size) {
  std::vector<std::byte> bytes(size);
  const fe::Result<fe::DeviceFence> fence =
      backend.copy_to_host(queue, memory, offset, bytes.data(), size);
  REQUIRE(fence.ok());
  REQUIRE(backend.wait(*fence).ok());
  return bytes;
}
// NOLINTEND(bugprone-easily-swappable-parameters)

}  // namespace

TEST_CASE("The Metal backend allocates, copies, orders, imports and validates") {
  const std::shared_ptr<fe::DeviceBackend> metal = metal_or_skip();
  if (metal == nullptr) {
    return;
  }
  fe::DeviceBackend& backend = *metal;
  const fe::DeviceInfo info = backend.info();
  MESSAGE("device: " << info.name << ", unified memory " << info.unified_memory
                     << ", largest buffer " << info.max_allocation);
  CHECK(info.name.rfind("Metal (", 0) == 0);
  CHECK(info.device_count == 1);
  CHECK(info.max_allocation > 0);

  fe::Result<fe::DeviceMemory> memory = backend.allocate(0, 512);
  REQUIRE(memory.ok());
  CHECK(memory->valid());
  CHECK(memory->size == 512);
  CHECK(backend.allocate(1, 8).status().code() == fe::StatusCode::InvalidArgument);
  CHECK(backend.allocate(0, info.max_allocation + 1).status().code() ==
        fe::StatusCode::ResourceExhausted);

  const fe::Result<fe::DeviceQueue> queue = backend.create_queue(0);
  REQUIRE(queue.ok());
  CHECK(queue->valid());
  CHECK(backend.create_queue(1).status().code() == fe::StatusCode::InvalidArgument);
  // On a queue of its own and on the backend's queue, at an unaligned offset.
  for (const fe::DeviceQueue& q : {*queue, fe::DeviceQueue{}}) {
    const std::vector<std::byte> in = pattern(255, q.handle % 7);
    put(backend, q, *memory, 101, in);
    CHECK(get(backend, q, *memory, 101, 255) == in);
  }
  fe::Result<fe::DeviceFence> fence = backend.signal(*queue);
  REQUIRE(fence.ok());
  CHECK(backend.wait(*fence).ok());
  // A fence is waited for once.
  CHECK(backend.wait(*fence).code() == fe::StatusCode::InvalidArgument);
  CHECK(backend.wait(fe::DeviceFence{}).code() == fe::StatusCode::InvalidArgument);

  // Copies of no bytes complete; ranges outside the memory and unknown memory are refused.
  std::vector<std::byte> out(256);
  fence = backend.copy_to_host(*queue, *memory, 512, out.data(), 0);
  REQUIRE(fence.ok());
  CHECK(backend.wait(*fence).ok());
  CHECK(backend.copy_to_host(*queue, *memory, 300, out.data(), 256).status().code() ==
        fe::StatusCode::OutOfRange);
  CHECK(backend.copy_to_device(*queue, out.data(), *memory, 513, 0).status().code() ==
        fe::StatusCode::OutOfRange);
  fe::DeviceMemory unknown = *memory;
  unknown.handle += 8;
  CHECK(backend.copy_to_host({}, unknown, 0, out.data(), 8).status().code() ==
        fe::StatusCode::InvalidArgument);

  // Work on one queue runs in submission order: a download enqueued after uploads, without
  // waiting in between, reads what they wrote; the fences may be waited for in any order.
  {
    const std::vector<std::byte> first = pattern(512, 1);
    const std::vector<std::byte> second = pattern(256, 2);
    const fe::Result<fe::DeviceFence> up1 =
        backend.copy_to_device(*queue, first.data(), *memory, 0, first.size());
    const fe::Result<fe::DeviceFence> up2 =
        backend.copy_to_device(*queue, second.data(), *memory, 128, second.size());
    std::vector<std::byte> read(512);
    const fe::Result<fe::DeviceFence> down =
        backend.copy_to_host(*queue, *memory, 0, read.data(), read.size());
    const fe::Result<fe::DeviceFence> after = backend.signal(*queue);
    REQUIRE((up1.ok() && up2.ok() && down.ok() && after.ok()));
    CHECK(backend.wait(*after).ok());
    CHECK(backend.wait(*down).ok());
    CHECK(backend.wait(*up2).ok());
    CHECK(backend.wait(*up1).ok());
    std::vector<std::byte> expected = first;
    std::copy(second.begin(), second.end(), expected.begin() + 128);
    CHECK(read == expected);
  }

  // A later fence on the queue covers an earlier download: its bytes are in host memory once
  // that fence was waited for, before the download's own fence is.
  {
    const std::vector<std::byte> bytes = pattern(512, 4);
    put(backend, *queue, *memory, 0, bytes);
    std::vector<std::byte> read(512);
    const fe::Result<fe::DeviceFence> down =
        backend.copy_to_host(*queue, *memory, 0, read.data(), read.size());
    const fe::Result<fe::DeviceFence> after = backend.signal(*queue);
    REQUIRE((down.ok() && after.ok()));
    CHECK(backend.wait(*after).ok());
    CHECK(read == bytes);
    CHECK(backend.wait(*down).ok());
    CHECK(read == bytes);
  }

  backend.destroy_queue(*queue);
  CHECK(backend.signal(*queue).status().code() == fe::StatusCode::InvalidArgument);

  // Imports: an MTLBuffer of the same device (here one a second backend owns) is wrapped;
  // memory this backend already holds, a non-buffer object and a short buffer are refused.
  const std::shared_ptr<fe::DeviceBackend> owner = metal_or_skip();
  REQUIRE(owner != nullptr);
  const fe::Result<fe::DeviceMemory> owned = owner->allocate(0, 64);
  REQUIRE(owned.ok());
  const std::vector<std::byte> host = pattern(64, 3);
  put(*owner, {}, *owned, 0, host);
  fe::ExternalDeviceMemory external;
  external.handle = owned->handle;
  external.size = 64;
  const fe::Result<fe::DeviceMemory> imported = backend.import_external(external);
  REQUIRE(imported.ok());
  CHECK(imported->handle == owned->handle);
  CHECK(get(backend, {}, *imported, 0, 64) == host);
  CHECK(backend.import_external(external).status().code() == fe::StatusCode::InvalidArgument);
  fe::ExternalDeviceMemory held;
  held.handle = memory->handle;
  held.size = 8;
  CHECK(backend.import_external(held).status().code() == fe::StatusCode::InvalidArgument);
  const fe::Result<fe::DeviceQueue> not_a_buffer = owner->create_queue(0);
  REQUIRE(not_a_buffer.ok());
  fe::ExternalDeviceMemory queue_handle;
  queue_handle.handle = not_a_buffer->handle;
  queue_handle.size = 8;
  CHECK(backend.import_external(queue_handle).status().code() == fe::StatusCode::InvalidArgument);
  owner->destroy_queue(*not_a_buffer);
  fe::ExternalDeviceMemory short_buffer = external;
  short_buffer.size = 65;
  // The second import of the same handle is refused before its size is looked at, so release
  // the first one to see the size check.
  backend.deallocate(*imported);
  CHECK(backend.import_external(short_buffer).status().code() == fe::StatusCode::InvalidArgument);
  CHECK(backend.import_external(fe::ExternalDeviceMemory{}).status().code() ==
        fe::StatusCode::InvalidArgument);
  // Released, the import no longer names memory; the owner still has its buffer.
  CHECK(backend.copy_to_host({}, *imported, 0, out.data(), 8).status().code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(get(*owner, {}, *owned, 0, 64) == host);
  owner->deallocate(*owned);
  backend.deallocate(*memory);
  // Released memory is unknown memory; releasing it again does nothing.
  CHECK(backend.copy_to_host({}, *memory, 0, out.data(), 8).status().code() ==
        fe::StatusCode::InvalidArgument);
  backend.deallocate(*memory);
}

TEST_CASE("Metal device buffers keep handle semantics and are never read on the host") {
  const std::shared_ptr<fe::DeviceBackend> metal = metal_or_skip();
  if (metal == nullptr) {
    return;
  }
  const ScopedRegistration registration(metal);
  CHECK(fe::MemoryDomainConverterRegistry::global().find(fe::MemoryDomain::HostHeap,
                                                         fe::MemoryDomain::GpuDevice) != nullptr);
  fe::Result<fe::BufferPool> pool = device_pool(kPayload, 4);
  REQUIRE(pool.ok());
  const std::vector<std::byte> bytes = pattern(kPayload, 5);
  fe::Result<fe::WritableLease> lease = pool->acquire(kPayload);
  REQUIRE(lease.ok());
  CHECK(lease->data() == nullptr);
  REQUIRE(lease->device_backend() == metal.get());
  put(*metal, {}, lease->device_memory(), 0, bytes);
  fe::BufferHandle buffer = std::move(lease).value().publish();
  CHECK(buffer.memory_domain() == fe::MemoryDomain::GpuDevice);
  CHECK(buffer.data() == nullptr);
  CHECK(buffer.device_memory().size == kPayload);

  fe::BufferHandle shared = buffer;
  CHECK(shared.device_memory().handle == buffer.device_memory().handle);
  CHECK(fe::WritableLease::acquire(shared, fe::WritePolicy::CopyOnWrite).status().code() ==
        fe::StatusCode::FailedPrecondition);
  shared.reset();
  fe::Result<fe::WritableLease> exclusive =
      fe::WritableLease::acquire(buffer, fe::WritePolicy::RequireExclusive);
  REQUIRE(exclusive.ok());
  buffer = std::move(exclusive).value().publish();
  CHECK(get(*metal, {}, buffer.device_memory(), 0, kPayload) == bytes);
  const fe::Result<fe::BufferView> part = fe::BufferView::create(buffer, 16, 32);
  REQUIRE(part.ok());
  CHECK(part->data() == nullptr);
  CHECK(get(*metal, {}, part->buffer().device_memory(), part->offset(), 32) ==
        std::vector<std::byte>(bytes.begin() + 16, bytes.begin() + 48));

  // A buffer another Metal user owns, imported into the pool, is released through its deleter.
  const std::shared_ptr<fe::DeviceBackend> owner = metal_or_skip();
  REQUIRE(owner != nullptr);
  const fe::Result<fe::DeviceMemory> owned = owner->allocate(0, 100);
  REQUIRE(owned.ok());
  put(*owner, {}, *owned, 0, pattern(100, 9));
  std::atomic<int> released{0};
  fe::ExternalDeviceMemory external;
  external.handle = owned->handle;
  external.size = 100;
  external.deleter = [&released] { released.fetch_add(1); };
  fe::Result<fe::BufferHandle> imported = pool->import_device_memory(std::move(external));
  REQUIRE(imported.ok());
  CHECK(get(*metal, {}, imported->device_memory(), 0, 100) == pattern(100, 9));
  imported->reset();
  CHECK(released.load() == 1);
  owner->deallocate(*owned);
}

TEST_CASE("Host source -> GPU node on its Metal queue -> host sink") {
  const std::shared_ptr<fe::DeviceBackend> metal = metal_or_skip();
  if (metal == nullptr) {
    return;
  }
  const ScopedRegistration registration(metal);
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

  // The GPU node adds 1 to every byte between a download and an upload on its own queue (the
  // backend has no kernels; a node's own Metal code would encode them on the same queue).
  struct Gpu {
    fe::BufferPool pool;
    std::atomic<std::uint64_t> queue{0};
    std::atomic<int> wrong_queue{0};
  };
  auto gpu_state = std::make_shared<Gpu>();
  fe_test::NodeHooks gpu;
  gpu.prepare = [gpu_state](fe::LifecycleContext& ctx) {
    gpu_state->queue = ctx.device_queue().handle;
    if (ctx.device_backend() == nullptr || !ctx.device_queue().valid()) {
      return fe::failed_precondition_error("no device queue");
    }
    fe::BufferPoolOptions options;
    options.name = "gpu.out";
    options.memory_domain = fe::MemoryDomain::GpuDevice;
    options.size_classes.push_back({kPayload, static_cast<std::uint32_t>(kPackets), 0});
    FE_ASSIGN_OR_RETURN(gpu_state->pool, fe::BufferPool::create(std::move(options)));
    return fe::Status();
  };
  gpu.process = [gpu_state](fe::ProcessContext& ctx) {
    const fe::DeviceQueue queue = ctx.device_queue();
    fe::DeviceBackend* device = ctx.device_backend();
    if (queue.handle != gpu_state->queue) {
      gpu_state->wrong_queue.fetch_add(1);
    }
    const fe::Packet* input = ctx.input(0);
    const fe::BufferView& view = input->payload(0);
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
    FE_ASSIGN_OR_RETURN(fe::DeviceFence done, device->signal(queue));
    FE_RETURN_IF_ERROR(device->wait(done));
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
  CHECK(graph.transfers()[0].to_domain == fe::MemoryDomain::GpuDevice);
  CHECK(graph.transfers()[1].from_domain == fe::MemoryDomain::GpuDevice);

  fe::EngineOptions options;
  options.hooks.copy_stats = &stats;
  const auto engine = fe_test::make_engine(std::move(options));
  {
    auto instance = engine->instantiate(graph);
    REQUIRE(instance.ok());
    const fe::Status run = (*instance)->run_single_shot({}).status();
    INFO(run.to_string());
    REQUIRE(run.ok());
    CHECK(seen.load() == static_cast<int>(kPackets));
    CHECK(wrong.load() == 0);
    CHECK(gpu_state->queue.load() != 0);
    CHECK(gpu_state->wrong_queue.load() == 0);
    const fe::CopyStatsSnapshot copies = stats.snapshot();
    CHECK(copies.transfer_copies == 2 * kPackets);
    CHECK(copies.transfer_bytes == 2 * kPackets * kPayload);
  }
  // The node's queue is gone with the instance.
  CHECK(metal->signal(fe::DeviceQueue{gpu_state->queue.load(), 0}).status().code() ==
        fe::StatusCode::InvalidArgument);
  gpu_state->pool = fe::BufferPool();
}

TEST_CASE("The Metal backend is used from several threads at once") {
  const std::shared_ptr<fe::DeviceBackend> metal = metal_or_skip();
  if (metal == nullptr) {
    return;
  }
  constexpr int kThreads = 4;
  constexpr int kRounds = 50;
  std::atomic<int> wrong{0};
  std::vector<std::thread> threads;
  threads.reserve(kThreads);
  for (int t = 0; t < kThreads; ++t) {
    threads.emplace_back([&metal, &wrong, t] {
      // Even threads on a queue of their own, odd ones on the backend's queue.
      fe::DeviceQueue queue;
      if (t % 2 == 0) {
        const fe::Result<fe::DeviceQueue> own = metal->create_queue(0);
        if (!own.ok()) {
          wrong.fetch_add(1);
          return;
        }
        queue = *own;
      }
      for (int round = 0; round < kRounds; ++round) {
        const std::size_t size = 1024 + static_cast<std::size_t>(round) * 16;
        const fe::Result<fe::DeviceMemory> memory = metal->allocate(0, size);
        if (!memory.ok()) {
          wrong.fetch_add(1);
          continue;
        }
        const std::vector<std::byte> in =
            pattern(size, static_cast<std::uint64_t>(t * 1000 + round));
        std::vector<std::byte> out(size);
        const fe::Result<fe::DeviceFence> up =
            metal->copy_to_device(queue, in.data(), *memory, 0, size);
        const fe::Result<fe::DeviceFence> down =
            metal->copy_to_host(queue, *memory, 0, out.data(), size);
        const bool done = up.ok() && down.ok() && metal->wait(*up).ok() && metal->wait(*down).ok();
        wrong.fetch_add(done && out == in ? 0 : 1);
        metal->deallocate(*memory);
      }
      if (queue.valid()) {
        metal->destroy_queue(queue);
      }
    });
  }
  for (std::thread& thread : threads) {
    thread.join();
  }
  CHECK(wrong.load() == 0);
}

TEST_CASE("Metal backends are created and destroyed repeatedly") {
  // Run under `leaks --atExit` for the admission report: every cycle creates a backend, a
  // queue, buffers, copies and fences, and leaves some of them for the destructor to release.
  const int cycles = fe_test::kSanitized ? 20 : 200;
  for (int cycle = 0; cycle < cycles; ++cycle) {
    const std::shared_ptr<fe::DeviceBackend> metal = metal_or_skip();
    if (metal == nullptr) {
      return;
    }
    const fe::Result<fe::DeviceQueue> queue = metal->create_queue(0);
    REQUIRE(queue.ok());
    const fe::Result<fe::DeviceMemory> kept = metal->allocate(0, 1U << 20U);
    const fe::Result<fe::DeviceMemory> freed = metal->allocate(0, 4096);
    REQUIRE((kept.ok() && freed.ok()));
    const std::vector<std::byte> in = pattern(4096, static_cast<std::uint64_t>(cycle));
    put(*metal, *queue, *freed, 0, in);
    CHECK(get(*metal, *queue, *freed, 0, 4096) == in);
    metal->deallocate(*freed);
    // Not waited for and not released: the destructor releases the fence, the buffer and the
    // queue.
    const fe::Result<fe::DeviceFence> pending =
        metal->copy_to_device(*queue, in.data(), *kept, 0, in.size());
    REQUIRE(pending.ok());
    if (cycle % 2 == 0) {
      CHECK(metal->wait(*pending).ok());
    }
  }
}

TEST_CASE("Benchmark: Metal transfers against the host copy baseline" * doctest::skip()) {
  // Run with: metal_backend_test --no-skip -tc='Benchmark*'. Upload and download through the
  // DeviceBackend API, each waited for, on Metal and on the emulated backend (memcpy into host
  // memory: the host copy baseline). Median of the rounds.
  const std::shared_ptr<fe::DeviceBackend> metal = metal_or_skip();
  if (metal == nullptr) {
    return;
  }
  const std::shared_ptr<fe::DeviceBackend> emulated = fe::emulated_device_backend();
  constexpr int kRounds = 21;
  std::printf("%-10s %8s %14s %14s\n", "backend", "MiB", "upload GiB/s", "download GiB/s");
  for (const std::size_t mib : {1U, 16U, 64U, 256U}) {
    const std::size_t size = mib << 20U;
    const std::vector<std::byte> in = pattern(size, mib);
    std::vector<std::byte> out(size);
    for (const auto& [name, backend] :
         {std::pair{"emulated", emulated.get()}, std::pair{"metal", metal.get()}}) {
      const fe::Result<fe::DeviceMemory> memory = backend->allocate(0, size);
      REQUIRE(memory.ok());
      std::vector<double> up;
      std::vector<double> down;
      for (int round = 0; round < kRounds; ++round) {
        const auto start = std::chrono::steady_clock::now();
        const fe::Result<fe::DeviceFence> upload =
            backend->copy_to_device({}, in.data(), *memory, 0, size);
        REQUIRE((upload.ok() && backend->wait(*upload).ok()));
        const auto middle = std::chrono::steady_clock::now();
        const fe::Result<fe::DeviceFence> download =
            backend->copy_to_host({}, *memory, 0, out.data(), size);
        REQUIRE((download.ok() && backend->wait(*download).ok()));
        const auto end = std::chrono::steady_clock::now();
        up.push_back(std::chrono::duration<double>(middle - start).count());
        down.push_back(std::chrono::duration<double>(end - middle).count());
      }
      CHECK(out == in);
      backend->deallocate(*memory);
      std::sort(up.begin(), up.end());
      std::sort(down.begin(), down.end());
      const double gib = static_cast<double>(size) / (1U << 30U);
      std::printf("%-10s %8zu %14.2f %14.2f\n", name, mib, gib / up[kRounds / 2],
                  gib / down[kRounds / 2]);
    }
  }
}
