// The process plugin protocol over its byte-stream transports (C1): a Channel over TCP
// carries frames and chunked payloads like the local transports, and shutdown() wakes a
// blocked reader and writer.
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
#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/hooks.h"
#include "flowengine/node_registry.h"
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
#include "process_plugin/protocol.h"
#include "process_support.h"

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

}  // namespace

TEST_CASE("A Channel over TCP carries frames and chunked payloads") {
  fe::CopyStats sent;
  TcpPair pair = tcp_pair(4096, &sent);
  CHECK(pair.client->transport_kind() == platform::TransportKind::Tcp);
  const fe::BufferPool pool = make_pool("tcp_transport_test");
  constexpr std::size_t kLarge = (std::size_t{1} << 20U) + 123;

  // Larger than the socket buffers: the write completes only while the other end reads.
  std::thread writer([&] {
    pp::Outgoing request;
    request.type = pp::MessageType::Request;
    request.call = 7;
    request.head.put(std::uint64_t{42});
    request.payloads = {pattern(pool, kLarge, 1), pattern(pool, 0, 2), pattern(pool, 10, 3)};
    CHECK(pair.client->send(request).ok());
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
    REQUIRE(lease.ok());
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
