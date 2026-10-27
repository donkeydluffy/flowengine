// The process plugin protocol over its byte-stream transports (C1): a Channel over TCP
// carries frames and chunked payloads like the local transports, shutdown() wakes a blocked
// reader and writer, and the Hello handshake stays compatible with protocol version 1 peers
// in both directions (old host with this engine, this host with an old engine).
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/codec.h"
#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/hooks.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/process_plugin.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "engine_support.h"
#include "internal/clock.h"
#include "internal/engine_access.h"
#include "internal/packet_codec.h"
#include "platform/ipc.h"
#include "platform/process.h"
#include "platform/socket.h"
#include "platform/transport.h"
#include "plugins/flip_transport.h"
#include "process_plugin/protocol.h"
#include "process_support.h"

#ifndef _WIN32
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

namespace pp = fe::process_plugin;
namespace platform = fe::platform;

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;

fe::BufferPool make_pool(const char* name) {
  auto pool = fe::detail::restore_pool(name, fe::RuntimeHooks{});
  REQUIRE(pool.ok());
  return std::move(pool).value();
}

// A payload of `size` bytes, byte i = (i * 7 + seed) mod 256.
fe::BufferView pattern(const fe::BufferPool& pool, std::size_t size, std::uint8_t seed) {
  auto lease = pool.acquire(size);
  REQUIRE(lease.ok());
  for (std::size_t i = 0; i < size; ++i) {
    lease->data()[i] = static_cast<std::byte>((i * 7U + seed) & 0xFFU);
  }
  return fe::BufferView(std::move(lease).value().publish());
}

bool has_pattern(const fe::BufferHandle& buffer, std::size_t size, std::uint8_t seed) {
  if (buffer.size() != size) {
    return false;
  }
  for (std::size_t i = 0; i < size; ++i) {
    if (buffer.data()[i] != static_cast<std::byte>((i * 7U + seed) & 0xFFU)) {
      return false;
    }
  }
  return true;
}

// Both ends of a loopback TCP connection, each as a Channel.
struct TcpPair {
  std::unique_ptr<pp::Channel> client;
  std::unique_ptr<pp::Channel> server;
};

TcpPair tcp_pair(std::size_t chunk_bytes, fe::CopyStats* client_stats) {
  auto listener = platform::TcpListener::listen("127.0.0.1", 0, 1);
  REQUIRE(listener.ok());
  auto connected = platform::TcpStream::connect("127.0.0.1", listener->port(), 5 * kSecond);
  REQUIRE(connected.ok());
  auto accepted = listener->accept(5 * kSecond);
  REQUIRE(accepted.ok());
  TcpPair pair;
  pair.client = std::make_unique<pp::Channel>(
      std::make_unique<platform::TcpTransport>(std::move(connected).value()), chunk_bytes,
      client_stats);
  pair.server = std::make_unique<pp::Channel>(
      std::make_unique<platform::TcpTransport>(std::move(accepted).value()), chunk_bytes, nullptr);
  return pair;
}

pp::FrameLimits big_limits() {
  pp::FrameLimits limits;
  limits.max_head = std::size_t{1} << 20U;
  limits.max_payload = std::uint64_t{64} << 20U;
  return limits;
}

// A Hello as the engine sends it, speaking up to `max_version`.
pp::Hello engine_hello(std::uint32_t max_version) {
  pp::Hello hello;
  hello.min_version = pp::kOldestProtocolVersion;
  hello.max_version = max_version;
  hello.library = FE_TEST_PLUGIN_PATH;
  hello.max_message_bytes = std::uint64_t{64} << 20U;
  hello.chunk_bytes = std::uint64_t{1} << 16U;
  hello.emit_window = std::uint64_t{1} << 20U;
  hello.transport = platform::TransportKind::UnixSocket;
  hello.transport_capabilities = pp::kTransportSharedMemory;
  return hello;
}

std::vector<std::uint8_t> hello_bytes(const pp::Hello& hello) {
  fe::detail::ByteWriter out;
  pp::put_hello(out, hello);
  return out.bytes();
}

std::vector<std::uint8_t> reply_bytes(const pp::HelloReply& reply) {
  fe::detail::ByteWriter out;
  pp::put_hello_reply(out, reply);
  return out.bytes();
}

void bad_host_mode(const char* mode) {
#ifdef _WIN32
  _putenv_s("FE_BAD_HOST_MODE", mode);
#else
  setenv("FE_BAD_HOST_MODE", mode, 1);  // NOLINT(concurrency-mt-unsafe): tests are serial.
#endif
}

}  // namespace

TEST_CASE("A Channel over TCP carries frames and chunked payloads") {
  fe::CopyStats sent;
  TcpPair pair = tcp_pair(4096, &sent);
  CHECK(pair.client->transport_kind() == platform::TransportKind::Tcp);
  const fe::BufferPool pool = make_pool("tcp_transport_test");
  constexpr std::size_t kLarge = (std::size_t{1} << 20U) + 123;

  // Typically larger than the socket buffers: the write completes while the other end reads.
  pp::Outgoing sent_request;
  sent_request.type = pp::MessageType::Request;
  sent_request.call = 7;
  sent_request.head.put(std::uint64_t{42});
  sent_request.payloads = {pattern(pool, kLarge, 1), pattern(pool, 0, 2), pattern(pool, 10, 3)};
  std::thread writer([&] {
    CHECK(pair.client->send(sent_request).ok());
    pp::Outgoing ping;
    ping.type = pp::MessageType::Ping;
    ping.call = 8;
    fe::Status status;
    // Nothing else is being written: try_send() writes at once.
    CHECK(pair.client->try_send(ping, status));
    CHECK(status.ok());
  });

  auto request = pair.server->receive(big_limits(), pool);
  REQUIRE(request.ok());
  CHECK(request->type == pp::MessageType::Request);
  CHECK(request->call == 7);
  fe::detail::ByteReader in = request->reader();
  std::uint64_t field = 0;
  CHECK(in.get(field));
  CHECK(field == 42);
  CHECK(in.at_end());
  REQUIRE(request->payloads.size() == 3);
  CHECK(has_pattern(request->payloads[0], kLarge, 1));
  CHECK(has_pattern(request->payloads[1], 0, 2));
  CHECK(has_pattern(request->payloads[2], 10, 3));
  CHECK(request->payload_bytes == kLarge + 10);
  CHECK(request->cost() == pp::frame_cost(request->head.size(), kLarge + 10, 3));

  auto ping = pair.server->receive(big_limits(), pool);
  REQUIRE(ping.ok());
  CHECK(ping->type == pp::MessageType::Ping);
  CHECK(ping->call == 8);
  writer.join();
  // One copy per non-empty payload on each side.
  CHECK(sent.snapshot().copies == 2);
  CHECK(sent.snapshot().bytes_copied == kLarge + 10);

  // The other direction.
  pp::Outgoing pong;
  pong.type = pp::MessageType::Pong;
  pong.payloads = {pattern(pool, 5000, 9)};
  REQUIRE(pair.server->send(pong).ok());
  auto answer = pair.client->receive(big_limits(), pool);
  REQUIRE(answer.ok());
  CHECK(answer->type == pp::MessageType::Pong);
  REQUIRE(answer->payloads.size() == 1);
  CHECK(has_pattern(answer->payloads[0], 5000, 9));

  // Limits are checked before anything is read for the frame (the client's stream is
  // unusable afterwards).
  pp::FrameLimits small;
  small.max_head = 64;
  small.max_payload = 100;
  REQUIRE(pair.server->send(pong).ok());
  CHECK(pair.client->receive(small, pool).status().code() == fe::StatusCode::DataLoss);

  // The peer going away ends the stream.
  pair.client.reset();
  CHECK(pair.server->receive(big_limits(), pool).status().code() == fe::StatusCode::Unavailable);
}

TEST_CASE("shutdown() wakes a TCP Channel's blocked reader and writer") {
  TcpPair pair = tcp_pair(1U << 16U, nullptr);
  const fe::BufferPool pool = make_pool("tcp_transport_test");

  std::atomic<bool> read_done{false};
  fe::Status read_status;
  std::thread reader([&] {
    read_status = pair.client->receive(big_limits(), pool).status();
    read_done.store(true);
  });
  // The server never reads: a 16 MiB frame fills the socket buffers and blocks.
  std::atomic<bool> write_done{false};
  fe::Status write_status;
  std::thread writer([&] {
    auto lease = pool.acquire(std::size_t{16} << 20U);
    CHECK(lease.ok());  // REQUIRE would throw outside the test thread.
    if (!lease.ok()) {
      write_done.store(true);
      return;
    }
    std::memset(lease->data(), 0, lease->size());
    pp::Outgoing big;
    big.type = pp::MessageType::Emit;
    big.payloads = {fe::BufferView(std::move(lease).value().publish())};
    write_status = pair.client->send(big);
    write_done.store(true);
  });
  const std::int64_t deadline = fe::detail::monotonic_ns() + 5 * kSecond;
  while (pair.client->writing_since() == 0 && fe::detail::monotonic_ns() < deadline) {
    std::this_thread::sleep_for(std::chrono::milliseconds(1));
  }
  std::this_thread::sleep_for(std::chrono::milliseconds(200));
  CHECK_FALSE(read_done.load());
  CHECK_FALSE(write_done.load());
  CHECK(pair.client->writing_since() != 0);
  // A heartbeat does not wait behind the blocked frame.
  pp::Outgoing ping;
  ping.type = pp::MessageType::Ping;
  fe::Status ping_status;
  CHECK_FALSE(pair.client->try_send(ping, ping_status));

  const std::int64_t shut_at = fe::detail::monotonic_ns();
  pair.client->shutdown();
  reader.join();
  writer.join();
  CHECK(fe::detail::monotonic_ns() - shut_at < 2 * kSecond);
  CHECK(read_status.code() == fe::StatusCode::Unavailable);
  CHECK(write_status.code() == fe::StatusCode::Unavailable);
  CHECK(pair.client->writing_since() == 0);
  CHECK_FALSE(pair.client->send(ping).ok());
}

TEST_CASE("Version 2 appends the transport fields to Hello and HelloReply") {
  SUBCASE("Hello") {
    const pp::Hello hello = engine_hello(2);
    const std::vector<std::uint8_t> v2 = hello_bytes(hello);
    pp::Hello decoded;
    fe::detail::ByteReader in(v2.data(), v2.size());
    REQUIRE(pp::get_hello(in, decoded));
    CHECK(in.at_end());
    CHECK(decoded.transport == platform::TransportKind::UnixSocket);
    CHECK(decoded.transport_capabilities == pp::kTransportSharedMemory);

    // A version 1 engine's Hello: no transport fields; this build reads it with defaults.
    const std::vector<std::uint8_t> v1 = hello_bytes(engine_hello(1));
    REQUIRE(v1.size() == v2.size() - 5);
    pp::Hello old;
    fe::detail::ByteReader old_in(v1.data(), v1.size());
    REQUIRE(pp::get_hello(old_in, old));
    CHECK(old_in.at_end());
    CHECK(old.max_version == 1);
    CHECK(old.library == hello.library);
    CHECK(old.max_message_bytes == hello.max_message_bytes);
    CHECK(old.transport == platform::TransportKind::Unknown);
    CHECK(old.transport_capabilities == 0);
    // Apart from max_version (bytes 4..7), version 1 bytes are a prefix of version 2 ones,
    // so a version 1 host reads every field it knows and ignores the rest.
    for (std::size_t i = 8; i < v1.size(); ++i) {
      REQUIRE(v1[i] == v2[i]);
    }

    // A transport kind added after this version reads as Unknown.
    std::vector<std::uint8_t> newer = v2;
    newer[newer.size() - 5] = 9;
    pp::Hello later;
    fe::detail::ByteReader newer_in(newer.data(), newer.size());
    REQUIRE(pp::get_hello(newer_in, later));
    CHECK(later.transport == platform::TransportKind::Unknown);
    CHECK(later.transport_capabilities == pp::kTransportSharedMemory);
  }
  SUBCASE("HelloReply") {
    pp::HelloReply reply;
    reply.version = 2;
    reply.pid = 1234;
    reply.capabilities = {"cancel"};
    reply.name = "fe.test";
    reply.transport = platform::TransportKind::Tcp;
    reply.transport_capabilities = pp::kTransportSharedMemory;
    reply.max_message_bytes = 1U << 20U;
    const std::vector<std::uint8_t> v2 = reply_bytes(reply);
    pp::HelloReply decoded;
    fe::detail::ByteReader in(v2.data(), v2.size());
    REQUIRE(pp::get_hello_reply(in, decoded));
    CHECK(in.at_end());
    CHECK(decoded.version == 2);
    CHECK(decoded.transport == platform::TransportKind::Tcp);
    CHECK(decoded.transport_capabilities == pp::kTransportSharedMemory);
    CHECK(decoded.max_message_bytes == reply.max_message_bytes);

    reply.version = 1;
    const std::vector<std::uint8_t> v1 = reply_bytes(reply);
    REQUIRE(v1.size() == v2.size() - 13);
    pp::HelloReply old;
    fe::detail::ByteReader old_in(v1.data(), v1.size());
    REQUIRE(pp::get_hello_reply(old_in, old));
    CHECK(old_in.at_end());
    CHECK(old.version == 1);
    CHECK(old.name == "fe.test");
    CHECK(old.transport == platform::TransportKind::Unknown);
    CHECK(old.transport_capabilities == 0);
    CHECK(old.max_message_bytes == 0);
  }
}

TEST_CASE(
    "A descriptor's determinism travels from protocol version 7 and reads as deterministic "
    "before") {
  pp::HelloReply reply;
  reply.pid = 1;
  reply.name = "fe.test";
  reply.transport = platform::TransportKind::Tcp;
  reply.max_message_bytes = 1U << 20U;
  fe::NodeDescriptor type;
  type.type_id = "fe.test.numeric";
  type.determinism = fe::Determinism::Numeric;
  type.tolerance = {1e-3, 1e-6};
  reply.types.push_back(pp::RemoteType{type, false});

  reply.version = pp::kDeterminismFieldsVersion;
  const std::vector<std::uint8_t> v7 = reply_bytes(reply);
  pp::HelloReply decoded;
  fe::detail::ByteReader in(v7.data(), v7.size());
  REQUIRE(pp::get_hello_reply(in, decoded));
  CHECK(in.at_end());
  REQUIRE(decoded.types.size() == 1);
  CHECK(decoded.types[0].descriptor.determinism == fe::Determinism::Numeric);
  CHECK(decoded.types[0].descriptor.tolerance.abs == 1e-3);
  CHECK(decoded.types[0].descriptor.tolerance.rel == 1e-6);

  // Version 6 appends nothing (one byte and two doubles fewer) and decodes as before.
  reply.version = pp::kDeterminismFieldsVersion - 1;
  const std::vector<std::uint8_t> v6 = reply_bytes(reply);
  REQUIRE(v6.size() + 1 + (2 * sizeof(double)) == v7.size());
  pp::HelloReply old;
  fe::detail::ByteReader old_in(v6.data(), v6.size());
  REQUIRE(pp::get_hello_reply(old_in, old));
  CHECK(old_in.at_end());
  REQUIRE(old.types.size() == 1);
  CHECK(old.types[0].descriptor.type_id == "fe.test.numeric");
  CHECK(old.types[0].descriptor.determinism == fe::Determinism::Deterministic);
  CHECK(old.types[0].descriptor.tolerance.abs == 0.0);
}

TEST_CASE("This engine loads a plugin from a protocol version 1 host") {
  bad_host_mode("old");
  fe::ProcessPluginOptions options = fe_test::process_options();
  options.host_executable = FE_BAD_HOST_PATH;
  // A sandbox build would sandbox the untrusted plugin, which this host cannot (D13).
  options.sandbox.on_unsupported = fe::SandboxFailurePolicy::Degrade;
  fe::NodeRegistry registry;
  fe::ProcessPluginLoader loader(registry);
  auto loaded = loader.load(FE_TEST_PLUGIN_PATH, options);
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  CHECK(loaded->protocol_version == 1);

  fe::GraphBuilder builder("old", registry);
  builder.add_node("forward", "fe.bad.forward")
      .add_input("in", {"forward", "in"})
      .add_output("out", {"forward", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  fe::SingleShotRequest request;
  request.inputs["in"].push_back(fe_test::seq_packet(1));
  const auto result = (*instance)->run_single_shot(std::move(request));
  INFO(result.status().to_string());
  CHECK(result.ok());
}

TEST_CASE("The plugin host answers each engine protocol version it speaks") {
  for (const std::uint32_t version :
       {std::uint32_t{1}, pp::kChunkChecksumVersion - 1, pp::kChunkChecksumVersion}) {
    CAPTURE(version);
    auto listener = platform::IpcListener::create();
    REQUIRE(listener.ok());
    platform::SpawnOptions spawn;
    spawn.executable = FE_PLUGIN_HOST_PATH;
    spawn.args = {"--connect", listener->name()};
    auto child = platform::ChildProcess::spawn(spawn);
    REQUIRE(child.ok());
    auto stream = listener->accept(fe_test::kHostStartTimeoutNs, child->pid());
    REQUIRE(stream.ok());
    const platform::TransportKind kind = stream->kind();
    pp::Channel channel(std::make_unique<platform::IpcStream>(std::move(stream).value()),
                        std::size_t{1} << 16U, nullptr);
    const fe::BufferPool pool = make_pool("old_engine_test");

    // A version 1 engine sends no transport fields.
    const pp::Hello hello = engine_hello(version);
    pp::Outgoing message;
    message.type = pp::MessageType::Hello;
    pp::put_hello(message.head, hello);
    REQUIRE(channel.send(message).ok());
    auto answer = channel.receive(big_limits(), pool);
    REQUIRE(answer.ok());
    REQUIRE(answer->type == pp::MessageType::HelloReply);
    pp::HelloReply reply;
    fe::detail::ByteReader in = answer->reader();
    REQUIRE(pp::get_hello_reply(in, reply));
    INFO(reply.status.to_string());
    REQUIRE(reply.status.ok());
    CHECK(reply.version == version);
    CHECK(reply.name == "fe.test");
    // Exactly the fields of that version: nothing a version 1 engine would not expect.
    CHECK(in.at_end());
    if (version == 1) {
      CHECK(reply.transport == platform::TransportKind::Unknown);
      CHECK(reply.max_message_bytes == 0);
    } else {
      CHECK(reply.transport == kind);
      CHECK(reply.max_message_bytes == hello.max_message_bytes);
    }
#ifdef FE_WITH_SHM_IPC
    // Shared memory (C13) from version 2 over a local transport; a version 1 reply has no
    // transport fields.
    CHECK(reply.transport_capabilities == (version == 1 ? 0 : pp::kTransportSharedMemory));
#else
    // No transport capability is offered without shared memory (C13).
    CHECK(reply.transport_capabilities == 0);
#endif

    // Payloads: with checksums (E3) from version 6, back to back before. The host reads
    // them as the version it answered says, then refuses the call: no such node instance.
    channel.set_chunk_checksums(version >= pp::kChunkChecksumVersion);
    pp::Outgoing request;
    request.type = pp::MessageType::Request;
    request.call = 5;
    request.head.put(static_cast<std::uint16_t>(pp::CallKind::Process));
    request.head.put(std::uint64_t{99});
    request.payloads = {pattern(pool, (std::size_t{1} << 16U) + 1000, 4), pattern(pool, 0, 5),
                        pattern(pool, 9, 6)};
    REQUIRE(channel.send(request).ok());
    auto refused = channel.receive(big_limits(), pool);
    REQUIRE(refused.ok());
    CHECK(refused->type == pp::MessageType::Reply);
    CHECK(refused->call == 5);
    fe::Status status;
    fe::detail::ByteReader refusal = refused->reader();
    REQUIRE(pp::get_status(refusal, status));
    CHECK(status.code() == fe::StatusCode::NotFound);

    pp::Outgoing shutdown;
    shutdown.type = pp::MessageType::Shutdown;
    REQUIRE(channel.send(shutdown).ok());
    auto exited = child->wait(10 * kSecond);
    REQUIRE(exited.ok());
    CHECK(exited->code == 0);
    CHECK(exited->signal == 0);
  }
}

TEST_CASE("The plugin host ends the connection on a corrupted payload chunk") {
  auto listener = platform::IpcListener::create();
  REQUIRE(listener.ok());
  platform::SpawnOptions spawn;
  spawn.executable = FE_PLUGIN_HOST_PATH;
  spawn.args = {"--connect", listener->name()};
  auto child = platform::ChildProcess::spawn(spawn);
  REQUIRE(child.ok());
  auto stream = listener->accept(fe_test::kHostStartTimeoutNs, child->pid());
  REQUIRE(stream.ok());
  auto flipping = std::make_unique<fe_test::FlippingTransport>(
      std::make_unique<platform::IpcStream>(std::move(stream).value()));
  fe_test::FlippingTransport* damage = flipping.get();
  pp::Channel channel(std::move(flipping), std::size_t{1} << 16U, nullptr);
  const fe::BufferPool pool = make_pool("corrupt_chunk_test");
  pp::Outgoing hello;
  hello.type = pp::MessageType::Hello;
  pp::put_hello(hello.head, engine_hello(pp::kProtocolVersion));
  REQUIRE(channel.send(hello).ok());
  auto answer = channel.receive(big_limits(), pool);
  REQUIRE(answer.ok());
  pp::HelloReply reply;
  fe::detail::ByteReader in = answer->reader();
  REQUIRE(pp::get_hello_reply(in, reply));
  REQUIRE(reply.status.ok());
  CHECK(reply.version == pp::kProtocolVersion);

  // The engine's end of the wire: the frame's single chunk, with a byte flipped on the way.
  // A host that took it would go on; this one ends with the protocol exit code.
  channel.set_chunk_checksums(true);
  damage->arm();
  pp::Outgoing request;
  request.type = pp::MessageType::Request;
  request.call = 5;
  request.head.put(static_cast<std::uint16_t>(pp::CallKind::Process));
  request.head.put(std::uint64_t{99});
  request.payloads = {pattern(pool, 5000, 4)};
  static_cast<void>(channel.send(request));
  auto exited = child->wait(10 * kSecond);
  REQUIRE(exited.ok());
  CHECK(exited->code == 2);  // process_plugin::kExitProtocol
}

TEST_CASE("This engine and plugin host negotiate the current protocol version") {
  fe_test::ProcessPlugins plugins;
  CHECK(plugins.info.protocol_version == pp::kProtocolVersion);
}

#ifndef _WIN32
// A full non-blocking stream fails send() with EAGAIN; write_all() waits for the reader
// instead of reporting the peer gone ("write: Resource temporarily unavailable"). The ENOBUFS
// retry in the same loop cannot be forced from a test.
TEST_CASE("IpcStream::write_all() waits on a full non-blocking stream") {
  int fds[2] = {-1, -1};
  REQUIRE(socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
  const int small = 16 * 1024;
  setsockopt(fds[0], SOL_SOCKET, SO_SNDBUF, &small, sizeof(small));
#ifdef SO_NOSIGPIPE
  const int one = 1;
  setsockopt(fds[0], SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, *-signed-bitwise): the fcntl API.
  REQUIRE(fcntl(fds[0], F_SETFL, fcntl(fds[0], F_GETFL) | O_NONBLOCK) == 0);
  const platform::IpcStream stream = platform::IpcStream::adopt(fds[0], true);

  std::vector<std::uint8_t> sent(std::size_t{4} << 20U);
  for (std::size_t i = 0; i < sent.size(); ++i) {
    sent[i] = static_cast<std::uint8_t>((i * 7U + 3U) & 0xFFU);
  }
  std::vector<std::uint8_t> got;
  std::atomic<bool> written{false};
  std::thread reader([&] {
    // Start late so the writer fills the stream first; stop once the writer has returned and
    // nothing more arrives (without the fix it returns early, short of the payload).
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
    std::vector<std::uint8_t> chunk(std::size_t{1} << 16U);
    while (got.size() < sent.size()) {
      pollfd waiting{fds[1], POLLIN, 0};
      if (poll(&waiting, 1, 100) <= 0) {
        if (written.load()) {
          break;
        }
        continue;
      }
      const ssize_t n = read(fds[1], chunk.data(), chunk.size());
      if (n <= 0) {
        break;
      }
      got.insert(got.end(), chunk.begin(), chunk.begin() + n);
    }
  });
  const fe::Status status = stream.write_all(sent.data(), sent.size());
  written.store(true);
  reader.join();
  CHECK(status.ok());
  CHECK(got.size() == sent.size());
  CHECK((got == sent));  // parenthesized: no 4 MiB dump on failure

  // A peer that is gone still fails the write instead of waiting.
  close(fds[1]);
  CHECK(stream.write_all(sent.data(), sent.size()).code() == fe::StatusCode::Unavailable);
}
#endif

TEST_CASE("Codecs travel in Hello and HelloReply from protocol version 8 only") {
  pp::Hello hello = engine_hello(pp::kCodecFieldsVersion);
  hello.codecs = {{"fe.lz", 1}};
  hello.codec_bindings = {{7, "fe.lz"}};
  const std::vector<std::uint8_t> v8 = hello_bytes(hello);
  pp::Hello decoded;
  fe::detail::ByteReader in(v8.data(), v8.size());
  REQUIRE(pp::get_hello(in, decoded));
  CHECK(in.at_end());
  REQUIRE(decoded.codecs.size() == 1);
  CHECK(decoded.codecs[0].name == "fe.lz");
  CHECK(decoded.codecs[0].version == 1);
  REQUIRE(decoded.codec_bindings.size() == 1);
  CHECK(decoded.codec_bindings[0].schema_id == 7);
  CHECK(decoded.codec_bindings[0].codec == "fe.lz");
  // Version 7: no codec fields (2 counts, 1 offer, 1 binding fewer); an engine of version 7
  // offers none.
  hello.max_version = pp::kCodecFieldsVersion - 1;
  const std::vector<std::uint8_t> v7 = hello_bytes(hello);
  CHECK(v7.size() + (4 + 13 + 4) + (4 + 4 + 13) == v8.size());
  pp::Hello old;
  fe::detail::ByteReader old_in(v7.data(), v7.size());
  REQUIRE(pp::get_hello(old_in, old));
  CHECK(old_in.at_end());
  CHECK(old.codecs.empty());
  CHECK(old.codec_bindings.empty());

  pp::HelloReply reply;
  reply.name = "fe.test";
  reply.version = pp::kCodecFieldsVersion;
  reply.codecs = {{"fe.lz", 1}};
  const std::vector<std::uint8_t> reply8 = reply_bytes(reply);
  pp::HelloReply got;
  fe::detail::ByteReader reply_in(reply8.data(), reply8.size());
  REQUIRE(pp::get_hello_reply(reply_in, got));
  CHECK(reply_in.at_end());
  REQUIRE(got.codecs.size() == 1);
  CHECK(got.codecs[0].name == "fe.lz");
  reply.version = pp::kCodecFieldsVersion - 1;
  const std::vector<std::uint8_t> reply7 = reply_bytes(reply);
  CHECK(reply7.size() + 4 + 13 + 4 == reply8.size());
  pp::HelloReply got7;
  fe::detail::ByteReader reply7_in(reply7.data(), reply7.size());
  REQUIRE(pp::get_hello_reply(reply7_in, got7));
  CHECK(got7.codecs.empty());

  // More offers than kMaxCodecs are a malformed handshake.
  fe::detail::ByteWriter many;
  many.put(static_cast<std::uint32_t>(pp::kMaxCodecs + 1));
  std::vector<pp::CodecOffer> offers;
  fe::detail::ByteReader many_in(many.bytes());
  CHECK_FALSE(pp::get_codec_offers(many_in, offers));
}

TEST_CASE("A connection's coding shares only offered codecs and binds data types to them") {
  const std::vector<std::shared_ptr<const fe::Codec>> offered = {fe::lz_codec()};
  const std::vector<fe::CodecBinding> bindings = {{7, "fe.lz"}, {9, "acme.other"}, {0, "fe.lz"}};
  auto coding = pp::negotiate_coding(pp::kCodecFieldsVersion, offered, {{"fe.lz", 1}}, bindings,
                                     true, 1U << 20U, "coding_test");
  REQUIRE(coding.ok());
  CHECK(coding->fields);
  CHECK(coding->encode);
  CHECK(coding->names() == std::vector<std::string>{"fe.lz/1"});
  REQUIRE(coding->bindings.size() == 1);  // schema 0 and the unshared codec are not bound
  CHECK(coding->bindings.at(7) == 1);
  // A peer that names a codec, or a version, that was not offered, or one twice, broke the
  // handshake.
  CHECK(pp::negotiate_coding(pp::kCodecFieldsVersion, offered, {{"fe.lz", 2}}, {}, true, 1, "x")
            .status()
            .code() == fe::StatusCode::InvalidArgument);
  CHECK(pp::negotiate_coding(pp::kCodecFieldsVersion, offered, {{"zstd", 1}}, {}, true, 1, "x")
            .status()
            .code() == fe::StatusCode::InvalidArgument);
  CHECK(pp::negotiate_coding(pp::kCodecFieldsVersion, offered, {{"fe.lz", 1}, {"fe.lz", 1}}, {},
                             true, 1, "x")
            .status()
            .code() == fe::StatusCode::InvalidArgument);
  // Before version 8: no codec byte, nothing shared, whatever the reply says.
  auto old = pp::negotiate_coding(pp::kCodecFieldsVersion - 1, offered, {{"fe.lz", 1}}, bindings,
                                  true, 1U << 20U, "x");
  REQUIRE(old.ok());
  CHECK_FALSE(old->fields);
  CHECK(old->codecs.empty());
  // Shared memory: nothing is encoded (the codec byte stays).
  auto shared = pp::negotiate_coding(pp::kCodecFieldsVersion, offered, {{"fe.lz", 1}}, bindings,
                                     false, 1U << 20U, "x");
  REQUIRE(shared.ok());
  CHECK(shared->fields);
  CHECK_FALSE(shared->encode);
}

TEST_CASE("Payloads of bound data types cross a Channel encoded and arrive intact") {
  TcpPair pair = tcp_pair(4096, nullptr);
  const fe::BufferPool pool = make_pool("codec_transport_test");
  auto sender = pp::negotiate_coding(pp::kCodecFieldsVersion, {fe::lz_codec()}, {{"fe.lz", 1}},
                                     {{7, "fe.lz"}}, true, 64U << 20U, "codec_sender");
  REQUIRE(sender.ok());
  // The receiver encodes nothing of its own here (no binding) but decodes.
  auto receiver = pp::negotiate_coding(pp::kCodecFieldsVersion, {fe::lz_codec()}, {{"fe.lz", 1}},
                                       {}, true, 64U << 20U, "codec_receiver");
  REQUIRE(receiver.ok());
  const std::size_t size = std::size_t{256} << 10U;
  const auto packet = [&](std::uint32_t schema, const fe::BufferView& payload) {
    fe::Packet p;
    p.header().schema_id = schema;
    p.header().sequence = schema;
    REQUIRE(p.add_payload(payload).ok());
    return p;
  };
  auto noise = pool.acquire(4096);
  REQUIRE(noise.ok());
  std::uint32_t state = 12345;
  for (std::size_t i = 0; i < 4096; ++i) {
    state = (state * 1103515245U) + 12345U;
    noise->data()[i] = static_cast<std::byte>(state >> 24U);
  }
  const fe::BufferView random(std::move(noise).value().publish());
  // Bound and compressible; not bound; bound but incompressible; bound and empty.
  const std::vector<fe::Packet> packets = {packet(7, pattern(pool, size, 1)),
                                           packet(9, pattern(pool, size, 2)), packet(7, random),
                                           packet(7, pattern(pool, 0, 3))};
  pp::Outgoing message;
  message.type = pp::MessageType::Emit;
  for (const fe::Packet& p : packets) {
    pp::put_packet(message, p, &*sender);
  }
  REQUIRE(message.payloads.size() == 4);
  CHECK(message.payloads[0].length() < size / 10);  // encoded
  CHECK(message.payloads[1].length() == size);      // not bound
  CHECK(message.payloads[2].length() == 4096);      // larger encoded: sent as it is
  CHECK(message.payloads[3].length() == 0);
  // Each payload carries one codec byte more than before version 8.
  pp::Outgoing old;
  for (const fe::Packet& p : packets) {
    pp::put_packet(old, p);
  }
  CHECK(old.head.bytes().size() + 4 == message.head.bytes().size());
  REQUIRE(pair.client->send(message).ok());
  auto received = pair.server->receive(big_limits(), pool);
  REQUIRE(received.ok());
  // The link carried the encoded bytes.
  CHECK(received->payload_bytes < size + 4096 + (size / 10));
  fe::detail::ByteReader in = received->reader();
  for (const fe::Packet& expected : packets) {
    fe::PacketRef got;
    REQUIRE(pp::get_packet(in, *received, got, &*receiver, &pool));
    CHECK(got->header().schema_id == expected.header().schema_id);
    REQUIRE(got->payload_count() == 1);
    const fe::BufferView& view = got->payload(0);
    const fe::BufferView& want = expected.payload(0);
    REQUIRE(view.length() == want.length());
    CHECK(std::memcmp(view.data(), want.data(), want.length()) == 0);
  }
  CHECK(in.at_end());

  // A receiver that knows no such codec, has a lower bound, or gets bytes that do not decode
  // refuses the packet (a protocol violation).
  const auto refused = [&](const pp::PacketCoding& coding, const pp::Outgoing& frame) {
    REQUIRE(pair.client->send(frame).ok());
    auto incoming = pair.server->receive(big_limits(), pool);
    REQUIRE(incoming.ok());
    fe::detail::ByteReader fields = incoming->reader();
    fe::PacketRef got;
    return !pp::get_packet(fields, *incoming, got, &coding, &pool);
  };
  pp::Outgoing coded;
  coded.type = pp::MessageType::Emit;
  pp::put_packet(coded, packets[0], &*sender);
  pp::PacketCoding unknown = *receiver;
  unknown.codecs.clear();
  CHECK(refused(unknown, coded));
  pp::PacketCoding low = *receiver;
  low.max_decoded = size - 1;
  CHECK(refused(low, coded));
  pp::Outgoing garbage = coded;
  garbage.payloads[0] = pattern(pool, coded.payloads[0].length(), 77);
  CHECK(refused(*receiver, garbage));
  CHECK_FALSE(refused(*receiver, coded));

  // The message limit bounds a frame's decoded bytes: the sender encodes no more than it per
  // frame (the rest travels as it is) and the receiver refuses a frame that decodes to more.
  pp::PacketCoding tight = *sender;
  tight.max_payload = size + (size / 2);
  pp::Outgoing two;
  two.type = pp::MessageType::Emit;
  pp::put_packet(two, packets[0], &tight);
  pp::put_packet(two, packets[0], &tight);
  CHECK(two.payloads[0].length() < size / 10);
  CHECK(two.payloads[1].length() == size);
  pp::Outgoing over;
  over.type = pp::MessageType::Emit;
  pp::put_packet(over, packets[0], &*sender);
  pp::put_packet(over, packets[0], &*sender);
  REQUIRE(over.payloads[1].length() < size / 10);
  pp::PacketCoding small = *receiver;
  small.max_decoded = size + (size / 2);
  REQUIRE(pair.client->send(over).ok());
  auto frame = pair.server->receive(big_limits(), pool);
  REQUIRE(frame.ok());
  fe::detail::ByteReader frame_in = frame->reader();
  fe::PacketRef first;
  fe::PacketRef second;
  CHECK(pp::get_packet(frame_in, *frame, first, &small, &pool));
  CHECK_FALSE(pp::get_packet(frame_in, *frame, second, &small, &pool));
}

TEST_CASE("The plugin host refuses a Hello whose message limit passes 256 MiB") {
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
  const fe::BufferPool pool = make_pool("huge_limit_test");
  pp::Hello hello = engine_hello(pp::kProtocolVersion);
  hello.max_message_bytes = pp::kMaxMessageBytes + 1;
  pp::Outgoing message;
  message.type = pp::MessageType::Hello;
  pp::put_hello(message.head, hello);
  REQUIRE(channel.send(message).ok());
  auto answer = channel.receive(big_limits(), pool);
  REQUIRE(answer.ok());
  pp::HelloReply reply;
  fe::detail::ByteReader in = answer->reader();
  REQUIRE(pp::get_hello_reply(in, reply));
  CHECK(reply.status.code() == fe::StatusCode::InvalidArgument);
}

TEST_CASE("A process plugin shares fe.lz from version 8 and bound payloads arrive intact") {
  fe::NodeRegistry registry;
  REQUIRE(registry.codecs().bind(7, fe::kLzCodecName).ok());
  fe::ProcessPluginLoader loader(registry);
  auto loaded = loader.load(FE_TEST_PLUGIN_PATH, fe_test::process_options());
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  CHECK(loaded->protocol_version == pp::kProtocolVersion);
  CHECK(loaded->codecs == std::vector<std::string>{"fe.lz/1"});
  const bool shared = std::find(loaded->capabilities.begin(), loaded->capabilities.end(),
                                "shared-memory") != loaded->capabilities.end();

  fe::GraphBuilder builder("coded", registry);
  builder.add_node("forward", "fe.test.forward")
      .add_input("in", {"forward", "in"})
      .add_output("out", {"forward", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  const fe::BufferPool pool = make_pool("plugin_codec_inputs");
  const std::size_t big = std::size_t{2} << 20U;
  fe::SingleShotRequest request;
  fe::Packet packet;
  packet.header().schema_id = 7;
  REQUIRE(packet.add_payload(pattern(pool, big, 7)).ok());
  request.inputs["in"].push_back(std::move(packet));
  auto result = (*instance)->run_single_shot(std::move(request));
  INFO(result.status().to_string());
  REQUIRE(result.ok());
  const auto& out = result->outputs.at("out");
  REQUIRE(out.size() == 1);
  REQUIRE(out[0]->payload_count() == 1);
  const fe::BufferView& view = out[0]->payload(0);
  REQUIRE(view.length() == big);
  for (std::size_t i = 0; i < big; i += 4093) {
    REQUIRE(view.data()[i] == static_cast<std::byte>((i * 7U + 7U) & 0xFFU));
  }
  // Copied through the channel: compressed. Through shared memory (C13): never encoded, and
  // the bytes do not travel through the channel at all.
  const fe::ProcessPluginInfo info = *loader.info(loaded->plugin.name);
  if (!shared) {
    CHECK(info.transport.control.bytes_sent < big / 10);
    CHECK(info.transport.control.bytes_received < big / 10);
  }
}

TEST_CASE("A plugin host of protocol version 1 shares no codec") {
  bad_host_mode("old");
  fe::ProcessPluginOptions options = fe_test::process_options();
  options.host_executable = FE_BAD_HOST_PATH;
  options.sandbox.on_unsupported = fe::SandboxFailurePolicy::Degrade;
  fe::NodeRegistry registry;
  REQUIRE(registry.codecs().bind(7, fe::kLzCodecName).ok());
  fe::ProcessPluginLoader loader(registry);
  auto loaded = loader.load(FE_TEST_PLUGIN_PATH, options);
  INFO(loaded.status().to_string());
  REQUIRE(loaded.ok());
  CHECK(loaded->protocol_version == 1);
  CHECK(loaded->codecs.empty());
  // A packet of the bound type is accepted by the old host (this host takes no payload bytes:
  // the remote host test at version 7 carries real payloads).
  fe::GraphBuilder builder("old_coded", registry);
  builder.add_node("forward", "fe.bad.forward")
      .add_input("in", {"forward", "in"})
      .add_output("out", {"forward", "out"});
  auto engine = fe_test::make_engine();
  auto instance = engine->instantiate(fe_test::build(builder));
  REQUIRE(instance.ok());
  fe::SingleShotRequest request;
  fe::Packet packet = fe_test::seq_packet(1);
  packet.header().schema_id = 7;
  request.inputs["in"].push_back(std::move(packet));
  const auto result = (*instance)->run_single_shot(std::move(request));
  INFO(result.status().to_string());
  CHECK(result.ok());
}
