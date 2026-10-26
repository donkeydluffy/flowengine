// Payload sequence numbers and chunk checksums of the process plugin protocol (E3,
// FR-DATA-021; version 6): a Channel writes inline payloads as chunks with a header
// (payload sequence, chunk index, length, CRC32C) and refuses a corrupted, repeated, skipped or
// reordered chunk or payload as a protocol violation. The wire bytes are captured from one
// Channel, changed, and replayed into another, so no process or socket is involved except in
// the last test. Version 5 peers (no chunk headers) keep their layout byte for byte.
#include <algorithm>
#include <cstddef>
#include <cstdint>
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
#include "flowengine/hooks.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "internal/clock.h"
#include "internal/engine_access.h"
#include "platform/socket.h"
#include "platform/transport.h"
#include "process_plugin/protocol.h"

namespace pp = fe::process_plugin;
namespace platform = fe::platform;

namespace {

constexpr std::int64_t kSecond = 1'000'000'000;
constexpr std::size_t kChunk = 4096;
constexpr std::size_t kHeader = pp::kChunkHeaderSize;

// Keeps every byte written; nothing can be read.
class RecordingTransport final : public platform::Transport {
 public:
  platform::TransportKind kind() const noexcept override {
    return platform::TransportKind::UnixSocket;
  }
  fe::Status write_all(const void* data, std::size_t size) const override {
    const auto* bytes = static_cast<const std::uint8_t*>(data);
    written_.insert(written_.end(), bytes, bytes + size);
    return {};
  }
  fe::Status read_exact(void*, std::size_t) const override {
    return {fe::StatusCode::Unavailable, "recording only"};
  }
  void shutdown() noexcept override {}
  const std::vector<std::uint8_t>& written() const noexcept { return written_; }

 private:
  mutable std::vector<std::uint8_t> written_;
};

// Serves a byte string; reading past its end is the end of the stream.
class ReplayTransport final : public platform::Transport {
 public:
  explicit ReplayTransport(std::vector<std::uint8_t> bytes) : bytes_(std::move(bytes)) {}
  platform::TransportKind kind() const noexcept override {
    return platform::TransportKind::UnixSocket;
  }
  fe::Status write_all(const void*, std::size_t) const override {
    return {fe::StatusCode::Unavailable, "replay only"};
  }
  fe::Status read_exact(void* data, std::size_t size) const override {
    if (bytes_.size() - at_ < size) {
      return {fe::StatusCode::Unavailable, "end of stream"};
    }
    std::memcpy(data, bytes_.data() + at_, size);
    at_ += size;
    return {};
  }
  void shutdown() noexcept override {}

 private:
  std::vector<std::uint8_t> bytes_;
  mutable std::size_t at_ = 0;
};

fe::BufferPool make_pool() {
  auto pool = fe::detail::restore_pool("chunk_checksum_test", fe::RuntimeHooks{});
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

pp::FrameLimits limits() {
  pp::FrameLimits out;
  out.max_head = std::size_t{1} << 20U;
  out.max_payload = std::uint64_t{64} << 20U;
  return out;
}

// What a sender wrote for frames with the payload sizes in `frames`.
struct Wire {
  std::vector<std::uint8_t> bytes;
  // Where each frame ended.
  std::vector<std::size_t> ends;
};

Wire write_frames(bool checksums, const std::vector<std::vector<std::size_t>>& frames) {
  auto recording = std::make_unique<RecordingTransport>();
  const RecordingTransport* wire = recording.get();
  pp::Channel sender(std::move(recording), kChunk, nullptr);
  sender.set_chunk_checksums(checksums);
  const fe::BufferPool pool = make_pool();
  Wire out;
  std::uint8_t seed = 1;
  for (const std::vector<std::size_t>& sizes : frames) {
    pp::Outgoing message;
    message.type = pp::MessageType::Log;
    message.call = 9;
    for (const std::size_t size : sizes) {
      message.payloads.push_back(pattern(pool, size, seed++));
    }
    REQUIRE(sender.send(message).ok());
    out.ends.push_back(wire->written().size());
  }
  out.bytes = wire->written();
  return out;
}

fe::Result<pp::Incoming> read_frame(pp::Channel& receiver, const fe::BufferPool& pool) {
  return receiver.receive(limits(), pool);
}

// Reads one frame from `bytes` with checksums on (or off).
fe::Result<pp::Incoming> replay(std::vector<std::uint8_t> bytes, bool checksums = true) {
  pp::Channel receiver(std::make_unique<ReplayTransport>(std::move(bytes)), kChunk, nullptr);
  receiver.set_chunk_checksums(checksums);
  const fe::BufferPool pool = make_pool();
  return read_frame(receiver, pool);
}

// The wire of one frame with payloads of 10000, 0 and 100 bytes: the 32-byte frame header, the
// three length entries, then chunks of 4096, 4096 and 1808 bytes, and one of 100.
const std::vector<std::size_t> kSizes = {10000, 0, 100};
constexpr std::size_t kPrefix = pp::kFrameHeaderSize + (3 * sizeof(std::uint64_t));
constexpr std::size_t kChunkRecord = kHeader + kChunk;

void check_violation(const fe::Result<pp::Incoming>& result, const std::string& text) {
  REQUIRE_FALSE(result.ok());
  INFO(result.status().to_string());
  CHECK(result.status().code() == fe::StatusCode::DataLoss);
  CHECK(result.status().message().find(text) != std::string::npos);
}

}  // namespace

TEST_CASE("Chunks carry a header and the payloads arrive intact") {
  const Wire wire = write_frames(true, {kSizes});
  // Frame header and lengths, three chunk headers for the first payload, one for the third.
  CHECK(wire.bytes.size() == kPrefix + 10000 + 100 + (4 * kHeader));
  auto received = replay(wire.bytes);
  REQUIRE(received.ok());
  REQUIRE(received->payloads.size() == 3);
  CHECK(has_pattern(received->payloads[0], 10000, 1));
  CHECK(received->payloads[1].size() == 0);
  CHECK(has_pattern(received->payloads[2], 100, 3));
  CHECK(received->payload_bytes == 10100);
}

TEST_CASE("Without checksums the payload bytes follow back to back, as in version 5") {
  const Wire wire = write_frames(false, {kSizes});
  CHECK(wire.bytes.size() == kPrefix + 10000 + 100);
  // The first payload starts right behind the frame prefix, unmodified.
  const fe::BufferPool pool = make_pool();
  const fe::BufferView first = pattern(pool, 10000, 1);
  CHECK(std::memcmp(wire.bytes.data() + kPrefix, first.data(), 10000) == 0);
  auto received = replay(wire.bytes, false);
  REQUIRE(received.ok());
  CHECK(has_pattern(received->payloads[0], 10000, 1));
  CHECK(has_pattern(received->payloads[2], 100, 3));
}

TEST_CASE("A corrupted chunk is a protocol violation") {
  SUBCASE("a flipped payload byte of the second chunk") {
    Wire wire = write_frames(true, {kSizes});
    wire.bytes[kPrefix + kChunkRecord + kHeader + 100] ^= 0x01U;
    check_violation(replay(wire.bytes), "chunk 1 of payload 0 fails its checksum");
  }
  SUBCASE("a flipped bit of the last chunk of the last payload") {
    Wire wire = write_frames(true, {kSizes});
    wire.bytes.back() ^= 0x80U;
    check_violation(replay(wire.bytes), "chunk 0 of payload 2 fails its checksum");
  }
  SUBCASE("a flipped checksum") {
    Wire wire = write_frames(true, {kSizes});
    wire.bytes[kPrefix + 16] ^= 0x01U;
    check_violation(replay(wire.bytes), "chunk 0 of payload 0 fails its checksum");
  }
  SUBCASE("a changed chunk length that still fits the payload") {
    Wire wire = write_frames(true, {kSizes});
    wire.bytes[kPrefix + 12] = 0xFF;  // 4096 -> 4351: 255 bytes of the next header are read.
    check_violation(replay(wire.bytes), "fails its checksum");
  }
  SUBCASE("a chunk length beyond the payload") {
    Wire wire = write_frames(true, {kSizes});
    wire.bytes[kPrefix + 14] = 0x01;  // 4096 + 65536 bytes of 10000.
    check_violation(replay(wire.bytes), "with 10000 bytes to go");
  }
  SUBCASE("a chunk of no bytes") {
    Wire wire = write_frames(true, {kSizes});
    std::fill(wire.bytes.begin() + kPrefix + 12, wire.bytes.begin() + kPrefix + 16, 0);
    check_violation(replay(wire.bytes), "of 0 bytes");
  }
}

TEST_CASE("A repeated, skipped or reordered chunk is a protocol violation") {
  const auto chunk = [](const Wire& wire, std::size_t index) {
    const auto begin =
        wire.bytes.begin() + static_cast<std::ptrdiff_t>(kPrefix + (index * kChunkRecord));
    return std::vector<std::uint8_t>(begin, begin + static_cast<std::ptrdiff_t>(kChunkRecord));
  };
  SUBCASE("two chunks swapped") {
    Wire wire = write_frames(true, {kSizes});
    const std::vector<std::uint8_t> first = chunk(wire, 0);
    const std::vector<std::uint8_t> second = chunk(wire, 1);
    std::copy(second.begin(), second.end(),
              wire.bytes.begin() + static_cast<std::ptrdiff_t>(kPrefix));
    std::copy(first.begin(), first.end(),
              wire.bytes.begin() + static_cast<std::ptrdiff_t>(kPrefix + kChunkRecord));
    check_violation(replay(wire.bytes), "chunk 1 of payload 0 where chunk 0 was expected");
  }
  SUBCASE("a chunk sent twice") {
    Wire wire = write_frames(true, {kSizes});
    const std::vector<std::uint8_t> first = chunk(wire, 0);
    std::copy(first.begin(), first.end(),
              wire.bytes.begin() + static_cast<std::ptrdiff_t>(kPrefix + kChunkRecord));
    check_violation(replay(wire.bytes), "chunk 0 of payload 0 where chunk 1 was expected");
  }
  SUBCASE("a chunk missing") {
    Wire wire = write_frames(true, {kSizes});
    const auto at = wire.bytes.begin() + static_cast<std::ptrdiff_t>(kPrefix);
    wire.bytes.erase(at, at + static_cast<std::ptrdiff_t>(kChunkRecord));
    check_violation(replay(wire.bytes), "chunk 1 of payload 0 where chunk 0 was expected");
  }
}

TEST_CASE("A payload out of sequence is a protocol violation") {
  const Wire wire = write_frames(true, {{5000}, {5000, 200}});
  SUBCASE("the first frame lost") {
    const std::vector<std::uint8_t> rest(
        wire.bytes.begin() + static_cast<std::ptrdiff_t>(wire.ends[0]), wire.bytes.end());
    check_violation(replay(rest), "payload chunk of sequence 1 where payload 0 was expected");
  }
  SUBCASE("two frames swapped") {
    std::vector<std::uint8_t> swapped(
        wire.bytes.begin() + static_cast<std::ptrdiff_t>(wire.ends[0]), wire.bytes.end());
    swapped.insert(swapped.end(), wire.bytes.begin(),
                   wire.bytes.begin() + static_cast<std::ptrdiff_t>(wire.ends[0]));
    check_violation(replay(swapped), "payload chunk of sequence 1 where payload 0 was expected");
  }
  SUBCASE("the sequence runs on across frames") {
    pp::Channel receiver(std::make_unique<ReplayTransport>(wire.bytes), kChunk, nullptr);
    receiver.set_chunk_checksums(true);
    const fe::BufferPool pool = make_pool();
    auto first = read_frame(receiver, pool);
    REQUIRE(first.ok());
    CHECK(has_pattern(first->payloads[0], 5000, 1));
    auto second = read_frame(receiver, pool);
    REQUIRE(second.ok());
    REQUIRE(second->payloads.size() == 2);
    CHECK(has_pattern(second->payloads[0], 5000, 2));
    CHECK(has_pattern(second->payloads[1], 200, 3));
  }
}

TEST_CASE(
    "A payload that ends in the middle of a chunk is not a protocol violation, but a lost stream") {
  Wire wire = write_frames(true, {kSizes});
  wire.bytes.resize(kPrefix + kChunkRecord + 1000);
  auto received = replay(wire.bytes);
  REQUIRE_FALSE(received.ok());
  CHECK(received.status().code() == fe::StatusCode::Unavailable);
}

TEST_CASE("Checksummed chunks cross a TCP connection in both directions") {
  auto listener = platform::TcpListener::listen("127.0.0.1", 0, 1);
  REQUIRE(listener.ok());
  auto connected = platform::TcpStream::connect("127.0.0.1", listener->port(), 5 * kSecond);
  REQUIRE(connected.ok());
  auto accepted = listener->accept(5 * kSecond);
  REQUIRE(accepted.ok());
  fe::CopyStats stats;
  pp::Channel client(std::make_unique<platform::TcpTransport>(std::move(connected).value()),
                     std::size_t{16} << 10U, &stats);
  pp::Channel server(std::make_unique<platform::TcpTransport>(std::move(accepted).value()),
                     std::size_t{16} << 10U, nullptr);
  client.set_chunk_checksums(true);
  server.set_chunk_checksums(true);
  CHECK(client.chunk_checksums());
  const fe::BufferPool pool = make_pool();
  constexpr std::size_t kBig = (std::size_t{1} << 20U) + 5;

  std::thread peer([&] {
    // Echoes each frame's payloads back.
    const fe::BufferPool theirs = make_pool();
    for (int i = 0; i < 3; ++i) {
      auto message = server.receive(limits(), theirs);
      if (!message.ok()) {
        CHECK(message.status().ok());
        return;
      }
      pp::Outgoing back;
      back.type = pp::MessageType::Log;
      for (const fe::BufferHandle& payload : message->payloads) {
        back.payloads.emplace_back(payload);
      }
      CHECK(server.send(back).ok());
    }
  });
  for (int i = 0; i < 3; ++i) {
    pp::Outgoing message;
    message.type = pp::MessageType::Log;
    message.payloads.push_back(pattern(pool, kBig, static_cast<std::uint8_t>(i)));
    message.payloads.push_back(pattern(pool, 0, 0));
    message.payloads.push_back(pattern(pool, 77, static_cast<std::uint8_t>(i + 10)));
    REQUIRE(client.send(message).ok());
    auto echoed = client.receive(limits(), pool);
    REQUIRE(echoed.ok());
    REQUIRE(echoed->payloads.size() == 3);
    CHECK(has_pattern(echoed->payloads[0], kBig, static_cast<std::uint8_t>(i)));
    CHECK(echoed->payloads[1].size() == 0);
    CHECK(has_pattern(echoed->payloads[2], 77, static_cast<std::uint8_t>(i + 10)));
  }
  peer.join();
  // The chunk headers are protocol overhead, not copies of payload bytes.
  CHECK(stats.snapshot().bytes_copied == 3 * (kBig + 77));
}
