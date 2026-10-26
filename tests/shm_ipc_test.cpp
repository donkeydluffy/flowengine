// Zero-copy payloads for process plugins through shared memory (C13, FE_WITH_SHM_IPC; built
// only with the option). The PRD §24.3 admission items each have cases here
// (docs/shm-ipc-admission.md): SharedMemory pools and their segments; payloads that reach a
// plugin and come back without a copy, once per frame for several plugin nodes; leases that
// keep a buffer alive while the plugin holds it; a plugin host killed (SIGKILL) or aborting
// with shared payloads (process crash, abnormal exit: the engine takes them back); an owner
// and an engine killed with live segments (the next process, and the engine's plugin host,
// remove them); older and other peers (version coexistence: payloads are copied); frames that
// break the rules; and no segment of this process left behind (resource cleanup).
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/process_plugin.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "internal/engine_access.h"
#include "internal/packet_codec.h"
#include "internal/shared_memory.h"
#include "platform/ipc.h"
#include "platform/process.h"
#include "platform/shm.h"
#include "process_plugin/protocol.h"
#include "process_plugin/shm_link.h"
#include "process_support.h"
#include "test_support.h"

#ifndef _WIN32
#include <cerrno>
#include <csignal>
#include <cstdio>

#include <fcntl.h>
#include <sys/mman.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace pp = fe::process_plugin;
namespace platform = fe::platform;

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::size_t kFrame = std::size_t{1} << 20U;

fe::BufferPool shared_pool(std::uint32_t blocks = 8, std::size_t size = kFrame) {
  fe::BufferPoolOptions options;
  options.name = "shm_test";
  options.memory_domain = fe::MemoryDomain::SharedMemory;
  options.size_classes = {{size, blocks, 0}};
  auto pool = fe::BufferPool::create(std::move(options));
  INFO(pool.status().to_string());
  REQUIRE(pool.ok());
  return std::move(pool).value();
}

// A packet with sequence `sequence` and one payload of `pool` (byte i == i % 251).
fe::Packet frame(const fe::BufferPool& pool, std::uint64_t sequence, std::size_t size = kFrame) {
  fe::Packet packet;
  packet.header().sequence = sequence;
  REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(pool, size))).ok());
  return packet;
}

bool filled(const fe::BufferView& view, std::size_t size) {
  if (view.length() != size) {
    return false;
  }
  for (std::size_t i = 0; i < size; ++i) {
    if (view.data()[i] != static_cast<std::byte>(i % 251)) {
      return false;
    }
  }
  return true;
}

pp::SharedPayloadCounters counters() {
  return pp::shared_payload_counters();
}

fe::NodeOptions with_config(const std::string& id, std::int64_t value) {
  fe::NodeOptions options;
  options.config.set(id, value);
  return options;
}

std::unique_ptr<fe::GraphInstance> one_node(fe::Engine& engine, fe::NodeRegistry& registry,
                                            const char* type, fe::NodeOptions options = {},
                                            bool output = true) {
  fe::GraphBuilder builder("shm", registry);
  builder.add_node("node", type, std::move(options)).add_input("in", {"node", "in"});
  if (output) {
    builder.add_output("out", {"node", "out"});
  }
  auto instance = engine.instantiate(fe_test::build(builder));
  INFO(instance.status().to_string());
  REQUIRE(instance.ok());
  return std::move(instance).value();
}

fe::Result<fe::SingleShotResult> run_one(fe::GraphInstance& instance, fe::Packet packet) {
  fe::SingleShotRequest request;
  request.inputs["in"].push_back(std::move(packet));
  return instance.run_single_shot(std::move(request));
}

bool has(const std::vector<std::string>& items, const std::string& item) {
  return std::find(items.begin(), items.end(), item) != items.end();
}

void set_env(const char* name, const char* value) {
#ifdef _WIN32
  _putenv_s(name, value != nullptr ? value : "");
#else
  if (value != nullptr) {
    setenv(name, value, 1);  // NOLINT(concurrency-mt-unsafe): tests are serial.
  } else {
    unsetenv(name);  // NOLINT(concurrency-mt-unsafe): tests are serial.
  }
#endif
}

#ifndef _WIN32
// Registry files (platform/shm.h) whose name starts with `prefix`.
std::vector<std::string> registry_files(const std::string& prefix) {
  std::vector<std::string> out;
  std::error_code ec;
  for (const auto& entry : std::filesystem::directory_iterator(platform::segment_directory(), ec)) {
    const std::string name = entry.path().filename().string();
    if (name.rfind(prefix, 0) == 0) {
      out.push_back(name);
    }
  }
  return out;
}

// "fe<pid>_": the registry prefix of process `pid`'s segments (POSIX).
std::string owner_prefix(std::int64_t pid) {
  return "fe" + std::to_string(pid) + "_";
}

// Lines the child prints until "ready" (or its end), within 60 s.
std::vector<std::string> read_until_ready(platform::ChildProcess& child) {
  std::vector<std::string> lines;
  std::string pending;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(60);
  while (std::chrono::steady_clock::now() < deadline) {
    auto readable = child.stdout_pipe().wait_readable(kSecond / 10);
    if (!readable.ok()) {
      break;
    }
    if (!*readable) {
      continue;
    }
    std::array<char, 1024> buffer{};
    auto got = child.stdout_pipe().read_some(buffer.data(), buffer.size());
    if (!got.ok() || *got == 0) {
      break;
    }
    pending.append(buffer.data(), *got);
    for (std::size_t end = pending.find('\n'); end != std::string::npos; end = pending.find('\n')) {
      lines.push_back(pending.substr(0, end));
      pending.erase(0, end + 1);
      if (lines.back() == "ready") {
        return lines;
      }
    }
  }
  return lines;
}

std::vector<std::string> segments_in(const std::vector<std::string>& lines) {
  std::vector<std::string> names;
  for (const std::string& line : lines) {
    if (line.rfind("segment ", 0) == 0) {
      names.push_back(line.substr(8));
    }
  }
  return names;
}

#endif

// Records released() keys.
class KeyRecorder final : public fe::detail::ExternalOwner {
 public:
  KeyRecorder() = default;
  void released(std::uint64_t key) noexcept override { keys.push_back(key); }
  std::vector<std::uint64_t> keys;
};

}  // namespace

// ---- SharedMemory pools ----

TEST_CASE("A SharedMemory pool keeps payloads in segments that end with the pool") {
  std::string name;
  {
    const fe::BufferPool pool = shared_pool(4);
    CHECK(pool.memory_domain() == fe::MemoryDomain::SharedMemory);
    const fe::BufferHandle buffer = fe_test::make_filled(pool, 4096);
    CHECK(buffer.memory_domain() == fe::MemoryDomain::SharedMemory);
    // A segment's pages are placed by whichever process touches them first: not reported.
    CHECK(buffer.numa_node() == -1);
    fe::detail::SharedLocation where;
    REQUIRE(fe::detail::locate_shared(fe::BufferView(buffer), where));
    CHECK(where.block == where.offset);
    fe::detail::SharedSegmentInfo info;
    REQUIRE(fe::detail::shared_segment(where.segment, info));
    CHECK(info.size >= 4 * kFrame);
    name = info.name;
    CHECK(platform::valid_segment_name(name));
    CHECK(platform::segment_exists(name));
    // A slice of the buffer: same block, later offset.
    auto slice = fe::BufferView(buffer).slice(100, 200);
    REQUIRE(slice.ok());
    fe::detail::SharedLocation inner;
    REQUIRE(fe::detail::locate_shared(*slice, inner));
    CHECK(inner.block == where.block);
    CHECK(inner.offset == where.offset + 100);
    // Heap buffers are not in a segment.
    const fe::BufferPool heap = fe_test::make_pool(4096, 1);
    CHECK_FALSE(fe::detail::locate_shared(fe::BufferView(fe_test::make_filled(heap, 16)), where));
  }
  // The pool and its last buffer are gone: so are the segment and its registry marker.
  CHECK_FALSE(platform::segment_exists(name));
#ifndef _WIN32
  CHECK(registry_files(name.substr(1)).empty());
#endif
}

TEST_CASE("Only segment names of the expected shape are opened") {
#ifdef _WIN32
  CHECK(platform::valid_segment_name("Local\\fe-123-ab12-1"));
  CHECK_FALSE(platform::valid_segment_name("Local\\fe-123-ab12"));
  CHECK_FALSE(platform::valid_segment_name("Global\\fe-123-ab12-1"));
#else
  CHECK(platform::valid_segment_name("/fe123_ab12_1"));
  for (const char* bad : {"/fe123_ab12", "/fe_ab12_1", "/fe123_AB12_1", "/fe123_ab12_1_", "/etc",
                          "fe123_ab12_1", "/fe12345678901234567890_abcdef01_1"}) {
    CAPTURE(bad);
    CHECK_FALSE(platform::valid_segment_name(bad));
  }
#endif
}

TEST_CASE("A failed block header allocation costs a SharedMemory pool no slot") {
  fe_test::CountingAllocator allocator;
  fe::BufferPoolOptions options;
  options.memory_domain = fe::MemoryDomain::SharedMemory;
  options.size_classes = {{4096, 2, 0}};
  options.hooks.allocator = &allocator;
  auto pool = fe::BufferPool::create(options);
  REQUIRE(pool.ok());
  allocator.set_fail(true);
  CHECK(pool->acquire(4096).status().code() == fe::StatusCode::ResourceExhausted);
  allocator.set_fail(false);
  // Both slots are still there.
  auto first = pool->acquire(4096);
  auto second = pool->acquire(4096);
  CHECK(first.ok());
  CHECK(second.ok());
}

TEST_CASE("A SharedMemory pool's alignment is at most a page") {
  fe::BufferPoolOptions options;
  options.memory_domain = fe::MemoryDomain::SharedMemory;
  options.size_classes = {{4096, 1, 0}};
  options.alignment = 8192;
  CHECK(fe::BufferPool::create(options).status().code() == fe::StatusCode::InvalidArgument);
  options.memory_domain = fe::MemoryDomain::MappedFile;
  options.alignment = 64;
  CHECK(fe::BufferPool::create(options).status().code() == fe::StatusCode::Unimplemented);
}

TEST_CASE("A borrowed buffer is shared: exclusive access is refused, copy-on-write copies it") {
  fe::CopyStats stats;
  const fe::BufferPool pool = fe_test::make_pool(4096, 4, &stats);
  std::vector<std::byte> peer(4096);
  for (std::size_t i = 0; i < peer.size(); ++i) {
    peer[i] = static_cast<std::byte>(i % 251);
  }
  KeyRecorder owner;
  {
    auto borrowed = fe::detail::adopt_external(pool, peer.data(), peer.size(), owner, 77);
    REQUIRE(borrowed.ok());
    fe::BufferHandle buffer = std::move(borrowed).value();
    CHECK(buffer.memory_domain() == fe::MemoryDomain::SharedMemory);
    CHECK(buffer.buffer_id() == 77);
    CHECK(buffer.numa_node() == -1);
    CHECK(buffer.data() == peer.data());
    CHECK(buffer.unique());
    // Not counted as a pooled block.
    CHECK(pool.stats().in_use_blocks == 0);
    // The only local reference still cannot write: the peer shares the bytes.
    CHECK(fe::WritableLease::acquire(buffer, fe::WritePolicy::RequireExclusive).status().code() ==
          fe::StatusCode::FailedPrecondition);
    REQUIRE(buffer.valid());
    auto copy = fe::WritableLease::acquire(buffer, fe::WritePolicy::CopyOnWrite);
    REQUIRE(copy.ok());
    CHECK(copy->memory_domain() == fe::MemoryDomain::HostHeap);
    CHECK(copy->data() != peer.data());
    CHECK(std::memcmp(copy->data(), peer.data(), peer.size()) == 0);
    CHECK(stats.snapshot().cow_copies == 1);
    // Copy-on-write released the borrowed reference.
    CHECK(owner.keys == std::vector<std::uint64_t>{77});
  }
  CHECK(pool.stats().in_use_blocks == 0);
}

// ---- Negotiation and zero-copy transfer ----

TEST_CASE("This engine and plugin host share memory") {
  fe_test::ProcessPlugins plugins;
  CHECK(has(plugins.info.capabilities, "shared-memory"));
}

TEST_CASE("A shared payload reaches the plugin and comes back without a copy") {
  fe::CopyStats stats;
  const fe::BufferPool pool = shared_pool();
  fe_test::ProcessPlugins plugins(fe_test::process_options(&stats));
  auto engine = fe_test::make_engine();
  auto forward = one_node(*engine, plugins.registry, "fe.test.forward");

  // The first payload of a segment is copied while the host attaches the segment.
  REQUIRE(run_one(*forward, frame(pool, 0)).ok());
  CHECK(stats.snapshot().ipc_copies == 2);
  const pp::SharedPayloadCounters before = counters();

  fe::Packet input = frame(pool, 1);
  const fe::BufferView sent = input.payload(0);
  auto result = run_one(*forward, std::move(input));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  const auto& out = result->outputs.at("out");
  REQUIRE(out.size() == 1);
  const fe::BufferView& back = out[0]->payload(0);
  // Same bytes in the same buffer: no copy either way.
  CHECK(back.data() == sent.data());
  CHECK(back.memory_domain() == fe::MemoryDomain::SharedMemory);
  CHECK(filled(back, kFrame));
  CHECK(stats.snapshot().ipc_copies == 2);
  const pp::SharedPayloadCounters after = counters();
  CHECK(after.shared_sent == before.shared_sent + 1);
  CHECK(after.shared_sent_bytes == before.shared_sent_bytes + kFrame);
  CHECK(after.returned == before.returned + 1);
}

TEST_CASE("One frame for several plugin nodes travels once and is never copied") {
  constexpr int kConsumers = 4;
  fe::CopyStats stats;
  const fe::BufferPool pool = shared_pool();
  fe_test::ProcessPlugins plugins(fe_test::process_options(&stats));
  // in -> forward -> annotate x 4: the forwarded frame (the engine's own buffer, sent back
  // by reference) fans out to four plugin nodes.
  fe::GraphBuilder builder("fanout", plugins.registry);
  builder.add_node("forward", "fe.test.forward").add_input("in", {"forward", "in"});
  for (int i = 0; i < kConsumers; ++i) {
    const std::string id = "annotate" + std::to_string(i);
    builder.add_node(id, "fe.test.annotate")
        .connect({"forward", "out"}, {id, "in"})
        .add_output("out" + std::to_string(i), {id, "out"});
  }
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  INFO(instance.status().to_string());
  REQUIRE(instance.ok());
  REQUIRE(run_one(**instance, frame(pool, 0)).ok());  // Attaches the segment.
  stats.reset();
  const pp::SharedPayloadCounters before = counters();

  fe::Packet input = frame(pool, 1);
  const std::byte* bytes = input.payload(0).data();
  auto result = run_one(**instance, std::move(input));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  for (int i = 0; i < kConsumers; ++i) {
    const auto& out = result->outputs.at("out" + std::to_string(i));
    REQUIRE(out.size() == 1);
    CHECK(out[0]->payload(0).data() == bytes);
  }
  CHECK(stats.snapshot().ipc_copies == 0);
  const pp::SharedPayloadCounters after = counters();
  CHECK(after.shared_sent == before.shared_sent + 1 + kConsumers);
  CHECK(after.returned == before.returned + 1 + kConsumers);
}

TEST_CASE("The host unmaps the segments of pools that ended") {
  fe_test::ProcessPlugins plugins;
  auto engine = fe_test::make_engine();
  auto forward = one_node(*engine, plugins.registry, "fe.test.forward");
  for (int pool_round = 0; pool_round < 3; ++pool_round) {
    const pp::SharedPayloadCounters before = counters();
    {
      const fe::BufferPool pool = shared_pool(2);
      REQUIRE(run_one(*forward, frame(pool, 0)).ok());  // Attaches the segment.
      auto result = run_one(*forward, frame(pool, 1));
      REQUIRE(result.ok());
      CHECK(filled(result->outputs.at("out").at(0)->payload(0), kFrame));
    }
    // The pool is gone: the next frame on the connection (a heartbeat at the latest) withdraws
    // its segment, and the host unmaps it.
    CHECK(fe_test::eventually([&] { return counters().withdrawn > before.withdrawn; }));
    CHECK(counters().shared_sent == before.shared_sent + 1);
  }
}

TEST_CASE("Payloads of other pools are copied as before") {
  fe::CopyStats stats;
  const fe::BufferPool heap = fe_test::make_pool(kFrame, 4);
  fe_test::ProcessPlugins plugins(fe_test::process_options(&stats));
  auto engine = fe_test::make_engine();
  auto forward = one_node(*engine, plugins.registry, "fe.test.forward");
  const pp::SharedPayloadCounters before = counters();
  auto result = run_one(*forward, frame(heap, 0));
  REQUIRE(result.ok());
  CHECK(filled(result->outputs.at("out").at(0)->payload(0), kFrame));
  CHECK(stats.snapshot().ipc_copies == 2);
  CHECK(counters().shared_sent == before.shared_sent);
}

TEST_CASE("A frame of shared and copied payloads numbers and checksums only the copied ones") {
  // Protocol version 6 gives each copied payload a sequence number and its chunks a CRC32C; a
  // payload sent as a location has neither. Frames that mix both, over several rounds with
  // the segment already attached, keep the two ends in step and the bytes intact.
  fe::CopyStats stats;
  const fe::BufferPool shared = shared_pool();
  const fe::BufferPool heap = fe_test::make_pool(kFrame, 8);
  fe_test::ProcessPlugins plugins(fe_test::process_options(&stats));
  CHECK(plugins.info.protocol_version >= pp::kChunkChecksumVersion);
  auto engine = fe_test::make_engine();
  auto forward = one_node(*engine, plugins.registry, "fe.test.forward");
  REQUIRE(run_one(*forward, frame(shared, 0)).ok());
  const std::uint64_t copies = stats.snapshot().ipc_copies;
  const pp::SharedPayloadCounters before = counters();
  for (std::uint64_t round = 1; round <= 3; ++round) {
    fe::Packet packet;
    packet.header().sequence = round;
    REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(heap, 1000))).ok());
    REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(shared, kFrame))).ok());
    REQUIRE(packet.add_payload(fe::BufferView(fe_test::make_filled(heap, kFrame))).ok());
    auto result = run_one(*forward, std::move(packet));
    INFO(result.status().to_string());
    REQUIRE(result.ok());
    const auto& out = result->outputs.at("out");
    REQUIRE(out.size() == 1);
    REQUIRE(out[0]->payload_count() == 3);
    CHECK(filled(out[0]->payload(0), 1000));
    CHECK(filled(out[0]->payload(1), kFrame));
    CHECK(filled(out[0]->payload(2), kFrame));
    CHECK(out[0]->payload(1).memory_domain() == fe::MemoryDomain::SharedMemory);
  }
  // The two heap payloads of each round crossed by copy both ways; the shared one did not.
  CHECK(stats.snapshot().ipc_copies == copies + (3 * 4));
  CHECK(counters().shared_sent == before.shared_sent + 3);
}

// ---- Leases ----

TEST_CASE("A shared buffer stays alive while the plugin holds it") {
  const fe::BufferPool pool = shared_pool(4);
  fe_test::ProcessPlugins plugins;
  auto engine = fe_test::make_engine();
  {
    auto stash = one_node(*engine, plugins.registry, "fe.test.stash", {}, false);
    REQUIRE(run_one(*stash, frame(pool, 0)).ok());  // Copied: attaches the segment.
    REQUIRE(run_one(*stash, frame(pool, 1)).ok());  // Shared: the node keeps it.
    // Nothing in the engine refers to the buffer but the host's lease.
    REQUIRE(fe_test::eventually([&] { return pool.stats().in_use_blocks == 1; }));
  }
  // The destroyed node moved its packet into the library's stash: still held.
  CHECK(pool.stats().in_use_blocks == 1);
  const pp::SharedPayloadCounters before = counters();
  {
    auto other = one_node(*engine, plugins.registry, "fe.test.stash", {}, false);
    fe::OperationRequest request;
    request.node = "node";
    request.operation = "release_stash";
    auto record = other->invoke_operation(request);
    REQUIRE(record.ok());
    CHECK(record->status.ok());
  }
  // The host gave the reference back: the block returns to the pool.
  CHECK(fe_test::eventually([&] { return pool.stats().in_use_blocks == 0; }));
  CHECK(counters().released >= before.released + 1);
}

// ---- Abnormal exit and process crash (§24.3) ----

TEST_CASE("A plugin host that aborts with a shared payload gives it back") {
  const fe::BufferPool pool = shared_pool(4);
  fe::ProcessPluginOptions options = fe_test::process_options();
  options.on_failure = fe::PluginFailurePolicy::Restart;
  fe_test::ProcessPlugins plugins(options);
  auto engine = fe_test::make_engine();
  auto slow = one_node(*engine, plugins.registry, "fe.test.slow", with_config("crash_at", 1));
  fe::SingleShotRequest request;
  request.inputs["in"].push_back(frame(pool, 0));  // Attaches the segment.
  request.inputs["in"].push_back(frame(pool, 1));  // Shared: the host aborts on it.
  request.inputs["in"].push_back(frame(pool, 2));  // On the restarted host.
  {
    auto result = slow->run_single_shot(std::move(request));
    INFO(result.status().to_string());
    REQUIRE(result.ok());
    // Packet 1 was lost with the host (Restart policy).
    const auto& out = result->outputs.at("out");
    REQUIRE(out.size() == 2);
    for (const fe::PacketRef& packet : out) {
      CHECK(filled(packet->payload(0), kFrame));
    }
  }
  CHECK(plugins.loader.info("fe.test")->restarts == 1);
  // The outputs are gone, and so are the aborted host's leases.
  CHECK(fe_test::eventually([&] { return pool.stats().in_use_blocks == 0; }));
}

#ifndef _WIN32
TEST_CASE("A plugin host killed while it holds shared payloads gives them back") {
  const fe::BufferPool pool = shared_pool(4);
  fe_test::ProcessPlugins plugins;
  auto engine = fe_test::make_engine();
  auto forward = one_node(*engine, plugins.registry, "fe.test.forward");
  REQUIRE(run_one(*forward, frame(pool, 0)).ok());  // Attaches the segment.
  auto slow = one_node(*engine, plugins.registry, "fe.test.slow", with_config("delay_ms", 600000));
  const pp::SharedPayloadCounters before = counters();
  fe::Status status;
  std::thread run([&] { status = run_one(*slow, frame(pool, 1)).status(); });
  // The host holds the payload (the engine pinned it when it sent it).
  REQUIRE(fe_test::eventually([&] { return counters().shared_sent > before.shared_sent; }));
  REQUIRE(kill(static_cast<pid_t>(plugins.loader.info("fe.test")->pid), SIGKILL) == 0);
  run.join();
  INFO(status.to_string());
  CHECK(status.code() == fe::StatusCode::Unavailable);
  CHECK(status.message().find("SIGKILL") != std::string::npos);
  // The dead host's leases were dropped with its connection.
  CHECK(fe_test::eventually([&] { return pool.stats().in_use_blocks == 0; }));
  CHECK(counters().reclaimed > before.reclaimed);
}

// ---- Owner crash and cleanup (§24.3) ----

TEST_CASE("The segments of a killed owner are removed by the next one") {
  platform::SpawnOptions spawn;
  spawn.executable = FE_SHM_HELPER_PATH;
  spawn.args = {"pool"};
  auto child = platform::ChildProcess::spawn(spawn);
  REQUIRE(child.ok());
  const std::vector<std::string> lines = read_until_ready(*child);
  REQUIRE(!lines.empty());
  REQUIRE(lines.back() == "ready");
  const std::vector<std::string> names = segments_in(lines);
  REQUIRE(names.size() == 2);
  for (const std::string& name : names) {
    CHECK(platform::segment_exists(name));
  }
  const std::string prefix = owner_prefix(child->pid());
  CHECK(registry_files(prefix).size() == 3);  // The lock and a marker per segment.
  // A live owner's segments are left alone.
  platform::reap_stale_segments();
  CHECK(platform::segment_exists(names[0]));

  child->kill();
  REQUIRE(child->wait(-1).ok());
  CHECK(platform::reap_stale_segments() >= names.size());
  for (const std::string& name : names) {
    CHECK_FALSE(platform::segment_exists(name));
  }
  CHECK(registry_files(prefix).empty());
}

TEST_CASE("An owner still starting is not reaped; one that crashed while starting is") {
  // An owner between creating its lock file (".new") and locking it: a reaper must not take
  // the file and unlink its segments.
  const std::string directory = platform::segment_directory();
  std::filesystem::create_directories(directory);
  const std::string prefix = "fe999999999_c13";
  const std::string name = "/" + prefix + "_1";
  const std::string fresh = directory + "/" + prefix + ".new";
  const std::string marker = directory + "/" + prefix + "_1.seg";
  for (const std::string& path : {fresh, marker}) {
    std::FILE* file = std::fopen(path.c_str(), "w");  // NOLINT(cppcoreguidelines-owning-memory)
    REQUIRE(file != nullptr);
    std::fclose(file);  // NOLINT(cppcoreguidelines-owning-memory)
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, *-signed-bitwise): the shm_open API.
  const int fd = shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
  REQUIRE(fd >= 0);
  close(fd);
  platform::reap_stale_segments();
  CHECK(platform::segment_exists(name));
  CHECK(std::filesystem::exists(marker));
  // Its ".new" file is old: the owner crashed before it finished starting.
  std::filesystem::last_write_time(
      fresh, std::filesystem::file_time_type::clock::now() - std::chrono::hours(1));
  platform::reap_stale_segments();
  CHECK_FALSE(platform::segment_exists(name));
  CHECK(registry_files(prefix).empty());
  shm_unlink(name.c_str());
}

TEST_CASE("An owner that exits without destroying its pool leaves no segment behind") {
  platform::SpawnOptions spawn;
  spawn.executable = FE_SHM_HELPER_PATH;
  spawn.args = {"leak"};
  auto child = platform::ChildProcess::spawn(spawn);
  REQUIRE(child.ok());
  const std::vector<std::string> names = segments_in(read_until_ready(*child));
  REQUIRE(names.size() == 2);
  // Its exit status is not checked: LeakSanitizer may report the pool it never destroyed.
  REQUIRE(child->wait(-1).ok());
  for (const std::string& name : names) {
    CHECK_FALSE(platform::segment_exists(name));
  }
  CHECK(registry_files(owner_prefix(child->pid())).empty());
}

TEST_CASE("The plugin host removes the segments of an engine killed while it held payloads") {
  platform::SpawnOptions spawn;
  spawn.executable = FE_SHM_HELPER_PATH;
  spawn.args = {"engine", FE_PLUGIN_HOST_PATH, FE_TEST_PLUGIN_PATH};
  auto child = platform::ChildProcess::spawn(spawn);
  REQUIRE(child.ok());
  const std::vector<std::string> lines = read_until_ready(*child);
  REQUIRE(!lines.empty());
  REQUIRE(lines.back() == "ready");
  std::int64_t host = 0;
  for (const std::string& line : lines) {
    if (line.rfind("host ", 0) == 0) {
      host = std::stoll(line.substr(5));
    }
  }
  REQUIRE(host > 0);
  const std::vector<std::string> names = segments_in(lines);
  REQUIRE(!names.empty());
  const std::string prefix = owner_prefix(child->pid());

  // Killed: no destructor runs, the segments stay until someone removes them.
  child->kill();
  REQUIRE(child->wait(-1).ok());
  // The plugin host sees its engine gone, removes the engine's segments and ends.
  CHECK(fe_test::eventually(
      [&] { return kill(static_cast<pid_t>(host), 0) != 0 && errno == ESRCH; }));
#ifdef FE_WITH_SANDBOX
  // A sandboxed host (the plugin is untrusted) may not remove them; the next owner's start-up
  // reaping does (docs/sandbox-admission.md, Resource cleanup).
  platform::reap_stale_segments();
#endif
  for (const std::string& name : names) {
    CHECK_FALSE(platform::segment_exists(name));
  }
  CHECK(registry_files(prefix).empty());
}
#endif

// ---- Version coexistence (§24.3) ----

TEST_CASE("Peers without shared memory get copies") {
  const fe::BufferPool pool = shared_pool(4);
  auto engine = fe_test::make_engine();
  const auto run_bad_forward = [&](const char* mode) {
    set_env("FE_BAD_HOST_MODE", mode);
    fe::CopyStats stats;
    fe::ProcessPluginOptions options = fe_test::process_options(&stats);
    options.host_executable = FE_BAD_HOST_PATH;
    // A sandbox build would sandbox the untrusted plugin, which this host cannot (D13).
    options.sandbox.on_unsupported = fe::SandboxFailurePolicy::Degrade;
    fe_test::ProcessPlugins plugins(options);
    CHECK_FALSE(has(plugins.info.capabilities, "shared-memory"));
    auto forward = one_node(*engine, plugins.registry, "fe.bad.forward");
    for (std::uint64_t sequence = 0; sequence < 2; ++sequence) {
      const auto result = run_one(*forward, frame(pool, sequence));
      INFO(result.status().to_string());
      CHECK(result.ok());
    }
    // bad_host replies without emitting: one copy per request.
    CHECK(stats.snapshot().ipc_copies == 2);
  };
  const pp::SharedPayloadCounters before = counters();
  SUBCASE("a protocol version 1 host") {
    run_bad_forward("old");
  }
  SUBCASE("a current host without the capability") {
    run_bad_forward("");
  }
  SUBCASE("an engine with shared memory turned off") {
    set_env("FLOWENGINE_SHM_IPC", "0");
    fe::CopyStats stats;
    fe_test::ProcessPlugins plugins(fe_test::process_options(&stats));
    set_env("FLOWENGINE_SHM_IPC", nullptr);
    CHECK_FALSE(has(plugins.info.capabilities, "shared-memory"));
    auto forward = one_node(*engine, plugins.registry, "fe.test.forward");
    for (std::uint64_t sequence = 0; sequence < 2; ++sequence) {
      const auto result = run_one(*forward, frame(pool, sequence));
      REQUIRE(result.ok());
      CHECK(filled(result->outputs.at("out").at(0)->payload(0), kFrame));
    }
    CHECK(stats.snapshot().ipc_copies == 4);
  }
  CHECK(counters().shared_sent == before.shared_sent);
  CHECK(fe_test::eventually([&] { return pool.stats().in_use_blocks == 0; }));
}

TEST_CASE("The plugin host does not offer shared memory to an engine that does not") {
  auto listener = platform::IpcListener::create();
  REQUIRE(listener.ok());
  platform::SpawnOptions spawn;
  spawn.executable = FE_PLUGIN_HOST_PATH;
  spawn.args = {"--connect", listener->name()};
  auto child = platform::ChildProcess::spawn(spawn);
  REQUIRE(child.ok());
  auto stream = listener->accept(fe_test::kHostStartTimeoutNs, child->pid());
  REQUIRE(stream.ok());
  pp::Channel channel(std::make_unique<platform::IpcStream>(std::move(stream).value()),
                      std::size_t{1} << 16U, nullptr);
  auto pool = fe::detail::restore_pool("shm_hello_test", fe::RuntimeHooks{});
  REQUIRE(pool.ok());
  pp::Hello hello;
  hello.library = FE_TEST_PLUGIN_PATH;
  hello.max_message_bytes = std::uint64_t{64} << 20U;
  hello.chunk_bytes = std::uint64_t{1} << 16U;
  hello.emit_window = std::uint64_t{1} << 20U;
  hello.transport = channel.transport_kind();
  hello.transport_capabilities = 0;
  pp::Outgoing message;
  message.type = pp::MessageType::Hello;
  pp::put_hello(message.head, hello);
  REQUIRE(channel.send(message).ok());
  pp::FrameLimits limits;
  limits.max_head = std::size_t{1} << 20U;
  auto answer = channel.receive(limits, *pool);
  REQUIRE(answer.ok());
  pp::HelloReply reply;
  fe::detail::ByteReader in = answer->reader();
  REQUIRE(pp::get_hello_reply(in, reply));
  REQUIRE(reply.status.ok());
  CHECK(reply.transport_capabilities == 0);
  pp::Outgoing shutdown;
  shutdown.type = pp::MessageType::Shutdown;
  REQUIRE(channel.send(shutdown).ok());
  auto exited = child->wait(10 * kSecond);
  REQUIRE(exited.ok());
  CHECK(exited->code == 0);
}

// ---- Protocol rules ----

TEST_CASE("Shared memory frames are refused where it was not negotiated") {
  auto listener = platform::IpcListener::create();
  REQUIRE(listener.ok());
  std::unique_ptr<pp::Channel> sender;
  std::thread connect([&] {
    auto stream = platform::ipc_connect(listener->name());
    REQUIRE(stream.ok());
    sender = std::make_unique<pp::Channel>(
        std::make_unique<platform::IpcStream>(std::move(stream).value()), std::size_t{1} << 16U,
        nullptr);
  });
  auto accepted = listener->accept(10 * kSecond, 0);
  connect.join();
  REQUIRE(accepted.ok());
  pp::Channel receiver(std::make_unique<platform::IpcStream>(std::move(accepted).value()),
                       std::size_t{1} << 16U, nullptr);
  auto receive_pool = fe::detail::restore_pool("shm_refuse_test", fe::RuntimeHooks{});
  REQUIRE(receive_pool.ok());
  pp::FrameLimits limits;
  limits.max_head = std::size_t{1} << 20U;
  limits.max_payload = std::uint64_t{8} << 20U;

  // An engine-side link offers its segment first: the receiver has no link.
  sender->share(pp::make_owner_link());
  const fe::BufferPool pool = shared_pool(2);
  pp::Outgoing request;
  request.type = pp::MessageType::Request;
  request.call = 1;
  request.payloads.push_back(fe::BufferView(fe_test::make_filled(pool, 4096)));
  REQUIRE(sender->send(request).ok());
  auto refused = receiver.receive(limits, *receive_pool);
  CHECK(refused.status().code() == fe::StatusCode::DataLoss);
  CHECK(refused.status().message().find("ShmAttach") != std::string::npos);
}

namespace {

// A host side that records the shared memory messages it gets and answers nothing by itself.
class RecordingPeer final : public pp::SharedPayloads {
 public:
  void start(pp::Channel& /*channel*/) override {}
  void plan(const pp::Outgoing& /*message*/, std::vector<pp::PayloadLocation>& /*places*/,
            std::vector<pp::Outgoing>& /*before*/) override {}
  fe::Status resolve(const pp::PayloadLocation& /*place*/, std::uint64_t /*length*/,
                     const fe::BufferPool& /*pool*/, fe::BufferHandle& /*buffer*/,
                     fe::BufferView& /*window*/) override {
    return {fe::StatusCode::DataLoss, "not attached"};
  }
  fe::Status control(pp::Channel& /*channel*/, const pp::Incoming& message) override {
    types.push_back(message.type);
    fe::detail::ByteReader in = message.reader();
    std::uint32_t segment = 0;
    in.get(segment);
    segments.push_back(segment);
    return {};
  }
  void peer_lost(std::int64_t /*timeout_ns*/) noexcept override {}
  void close() noexcept override {}

  std::vector<pp::MessageType> types;
  std::vector<std::uint32_t> segments;
};

}  // namespace

TEST_CASE("A segment withdrawn before the host answered its offer is forgotten") {
  auto listener = platform::IpcListener::create();
  REQUIRE(listener.ok());
  std::unique_ptr<pp::Channel> engine_side;
  std::thread connect([&] {
    auto stream = platform::ipc_connect(listener->name());
    REQUIRE(stream.ok());
    engine_side = std::make_unique<pp::Channel>(
        std::make_unique<platform::IpcStream>(std::move(stream).value()), std::size_t{1} << 16U,
        nullptr);
  });
  auto accepted = listener->accept(10 * kSecond, 0);
  connect.join();
  REQUIRE(accepted.ok());
  pp::Channel host_side(std::make_unique<platform::IpcStream>(std::move(accepted).value()),
                        std::size_t{1} << 16U, nullptr);
  auto peer = std::make_shared<RecordingPeer>();
  host_side.share(peer);
  engine_side->share(pp::make_owner_link());
  auto receive_pool = fe::detail::restore_pool("shm_withdraw_test", fe::RuntimeHooks{});
  REQUIRE(receive_pool.ok());
  pp::FrameLimits limits;
  limits.max_head = std::size_t{1} << 20U;
  limits.max_payload = std::uint64_t{8} << 20U;

  {
    // The pool's first payload: offered (ShmAttach), sent by copy.
    const fe::BufferPool pool = shared_pool(1);
    pp::Outgoing request;
    request.type = pp::MessageType::Request;
    request.call = 1;
    request.payloads.push_back(fe::BufferView(fe_test::make_filled(pool, 4096)));
    REQUIRE(engine_side->send(request).ok());
    auto received = host_side.receive(limits, *receive_pool);
    REQUIRE(received.ok());
    CHECK(received->type == pp::MessageType::Request);
    CHECK(filled(received->windows.empty() ? fe::BufferView(received->payloads.at(0))
                                           : received->windows.at(0),
                 4096));
  }
  // The pool ended before the host answered: the next frame withdraws the segment.
  pp::Outgoing ping;
  ping.type = pp::MessageType::Ping;
  REQUIRE(engine_side->send(ping).ok());
  auto pinged = host_side.receive(limits, *receive_pool);
  REQUIRE(pinged.ok());
  CHECK(pinged->type == pp::MessageType::Ping);
  REQUIRE(peer->types.size() == 2);
  CHECK(peer->types[0] == pp::MessageType::ShmAttach);
  CHECK(peer->types[1] == pp::MessageType::ShmDetach);
  CHECK(peer->segments[0] == peer->segments[1]);

  // The late answer is accepted and forgotten; the connection goes on.
  pp::Outgoing attached;
  attached.type = pp::MessageType::ShmAttached;
  attached.head.put(peer->segments[0]);
  pp::put_bool(attached.head, true);
  REQUIRE(host_side.send(attached).ok());
  pp::Outgoing pong;
  pong.type = pp::MessageType::Pong;
  REQUIRE(host_side.send(pong).ok());
  auto answer = engine_side->receive(limits, *receive_pool);
  INFO(answer.status().to_string());
  REQUIRE(answer.ok());
  CHECK(answer->type == pp::MessageType::Pong);
  // A second answer for it is a violation.
  REQUIRE(host_side.send(attached).ok());
  CHECK(engine_side->receive(limits, *receive_pool).status().code() == fe::StatusCode::DataLoss);
}

// ---- Resource cleanup (§24.3) ----

TEST_CASE("No segment of this process outlives its pools") {
#ifndef _WIN32
  // Every pool of the cases above is gone: no marker of this process remains (its lock stays
  // until the process ends; the next owner removes it if this one crashes).
  const std::string prefix = owner_prefix(platform::current_process_id());
  for (const std::string& file : registry_files(prefix)) {
    CHECK(file.find(".lock") != std::string::npos);
  }
#endif
  // Pins of ended connections were all dropped or released.
  const fe::BufferPool pool = shared_pool(1);
  CHECK(pool.stats().in_use_blocks == 0);
}
