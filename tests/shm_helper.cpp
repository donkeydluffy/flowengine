// A process for the shared memory tests (tests/shm_ipc_test.cpp, FE_WITH_SHM_IPC) to kill:
//   pool                    creates a SharedMemory pool, prints "segment <name>" per segment
//                           and "ready", then waits to be killed (a crashing owner)
//   leak                    the same, then exits normally without destroying the pool
//   engine <host> <plugin>  an engine with the test plugin out of process: sends shared
//                           payloads, leaves one held by fe.test.slow in the host, prints
//                           "host <pid>", "segment <name>" and "ready", then waits to be killed
//                           (an engine that crashes while its plugin host holds payloads)
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <utility>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/process_plugin.h"
#include "flowengine/status.h"

#include "internal/shared_memory.h"
#include "process_plugin/shm_link.h"

namespace {

constexpr std::size_t kFrame = std::size_t{1} << 20U;

int fail(const fe::Status& status) {
  std::fprintf(stderr, "shm_helper: %s\n", status.to_string().c_str());
  return 1;
}

[[noreturn]] void wait_to_be_killed() {
  std::fflush(stdout);
  for (;;) {
    std::this_thread::sleep_for(std::chrono::seconds(1));
  }
}

void print_segments() {
  for (std::uint32_t id = 1; id < 64; ++id) {
    fe::detail::SharedSegmentInfo info;
    if (fe::detail::shared_segment(id, info)) {
      std::printf("segment %s\n", info.name.c_str());
    }
  }
}

fe::Result<fe::BufferPool> shared_pool() {
  fe::BufferPoolOptions options;
  options.name = "shm_helper";
  options.memory_domain = fe::MemoryDomain::SharedMemory;
  options.size_classes = {{kFrame, 4, 0}, {std::size_t{4} << 10U, 4, 0}};
  return fe::BufferPool::create(std::move(options));
}

fe::Packet frame(const fe::BufferPool& pool, std::uint64_t sequence) {
  fe::Packet packet;
  packet.header().sequence = sequence;
  fe::Result<fe::WritableLease> lease = pool.acquire(kFrame);
  if (lease.ok()) {
    static_cast<void>(packet.add_payload(fe::BufferView(std::move(lease).value().publish())));
  }
  return packet;
}

fe::Result<std::unique_ptr<fe::GraphInstance>> one_node(fe::Engine& engine,
                                                        fe::NodeRegistry& registry,
                                                        const char* type, fe::NodeOptions options) {
  fe::GraphBuilder builder("helper", registry);
  builder.add_node("node", type, std::move(options))
      .add_input("in", {"node", "in"})
      .add_output("out", {"node", "out"});
  FE_ASSIGN_OR_RETURN(fe::GraphRevision graph, builder.build());
  return engine.instantiate(graph);
}

int run_pool() {
  fe::Result<fe::BufferPool> pool = shared_pool();
  if (!pool.ok()) {
    return fail(pool.status());
  }
  print_segments();
  std::printf("ready\n");
  wait_to_be_killed();
}

int run_leak() {
  fe::Result<fe::BufferPool> pool = shared_pool();
  if (!pool.ok()) {
    return fail(pool.status());
  }
  // Never destroyed: the exit removes the segments.
  static_cast<void>(new fe::BufferPool(std::move(pool).value()));
  print_segments();
  std::printf("ready\n");
  std::fflush(stdout);
  std::exit(0);  // NOLINT(concurrency-mt-unsafe): the only thread.
}

int run_engine(const std::string& host, const std::string& plugin) {
  fe::Result<fe::BufferPool> pool = shared_pool();
  if (!pool.ok()) {
    return fail(pool.status());
  }
  auto engine = fe::Engine::create({});
  if (!engine.ok()) {
    return fail(engine.status());
  }
  fe::NodeRegistry registry;
  fe::ProcessPluginLoader loader(registry);
  fe::ProcessPluginOptions options;
  options.host_executable = host;
  // As fe_test::kHostStartTimeoutNs (tests/process_support.h): a freshly built host can wait
  // for the system's first-launch check.
  options.start_timeout_ns = 60'000'000'000;
  auto loaded = loader.load(plugin, options);
  if (!loaded.ok()) {
    return fail(loaded.status());
  }
  auto forward = one_node(**engine, registry, "fe.test.forward", {});
  if (!forward.ok()) {
    return fail(forward.status());
  }
  // The first payload offers the segment to the host; the second travels shared.
  for (std::uint64_t sequence = 0; sequence < 2; ++sequence) {
    fe::SingleShotRequest request;
    request.inputs["in"].push_back(frame(*pool, sequence));
    const auto done = (*forward)->run_single_shot(std::move(request));
    if (!done.ok()) {
      return fail(done.status());
    }
  }
  fe::NodeOptions slow_options;
  slow_options.config.set("delay_ms", std::int64_t{600000});
  auto slow = one_node(**engine, registry, "fe.test.slow", slow_options);
  if (!slow.ok()) {
    return fail(slow.status());
  }
  const std::uint64_t sent = fe::process_plugin::shared_payload_counters().shared_sent;
  std::thread held([&] {
    fe::SingleShotRequest request;
    request.inputs["in"].push_back(frame(*pool, 2));
    static_cast<void>((*slow)->run_single_shot(std::move(request)));
  });
  held.detach();
  while (fe::process_plugin::shared_payload_counters().shared_sent == sent) {
    std::this_thread::yield();
  }
  std::printf("host %lld\n", static_cast<long long>(loader.info("fe.test")->pid));
  print_segments();
  std::printf("ready\n");
  wait_to_be_killed();
}

}  // namespace

int main(int argc, char** argv) {
  const std::string_view mode = argc > 1 ? argv[1] : "";  // NOLINT(*-pointer-arithmetic)
  if (mode == "pool") {
    return run_pool();
  }
  if (mode == "leak") {
    return run_leak();
  }
  if (mode == "engine" && argc == 4) {
    return run_engine(argv[2], argv[3]);  // NOLINT(*-pointer-arithmetic)
  }
  std::fprintf(stderr, "usage: shm_helper pool | leak | engine <plugin host> <plugin>\n");
  return 2;
}
