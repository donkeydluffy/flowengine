// Payload codecs (flowengine/codec.h): the "fe.lz" codec round-trips every kind of data and
// size, and its decoder survives hostile input (random, truncated and corrupted encodings,
// crafted lengths and offsets) with DataLoss, never reading or writing out of bounds and never
// allocating past its bound; the registry's rules.
//
// FE_CODEC_FUZZ_ITERATIONS sets the number of fuzz iterations (default 3000), e.g. 300000
// under -DFE_SANITIZE=address or undefined.
#include "flowengine/codec.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr std::size_t kHeader = 9;

// xorshift64*: deterministic, seeded per test.
class Random {
 public:
  explicit Random(std::uint64_t seed) noexcept : state_(seed | 1U) {}
  std::uint64_t next() noexcept {
    state_ ^= state_ >> 12U;
    state_ ^= state_ << 25U;
    state_ ^= state_ >> 27U;
    return state_ * 2685821657736338717ULL;
  }
  // 0..bound-1 (bound > 0).
  std::size_t below(std::size_t bound) noexcept { return static_cast<std::size_t>(next() % bound); }
  std::uint8_t byte() noexcept { return static_cast<std::uint8_t>(next() >> 56U); }

 private:
  std::uint64_t state_;
};

Bytes random_bytes(std::size_t size, std::uint64_t seed) {
  Random random(seed);
  Bytes out(size);
  for (std::uint8_t& b : out) {
    b = random.byte();
  }
  return out;
}

Bytes text_bytes(std::size_t size) {
  static constexpr std::string_view kWords[] = {
      "the ",   "engine ", "records ", "packets ", "of ",       "every ", "graph ",
      "node ",  "and ",    "replays ", "them; ",   "frames ",   "carry ", "metadata, ",
      "time, ", "a ",      "stream ",  "key.\n",   "{\"id\": ", "42, ",   "\"ok\": true}\n"};
  Random random(7);
  Bytes out;
  out.reserve(size);
  while (out.size() < size) {
    const std::string_view word = kWords[random.below(std::size(kWords))];
    out.insert(out.end(), word.begin(), word.end());
  }
  out.resize(size);
  return out;
}

// x, y, z, intensity as float32 along a scan line with noise: point-cloud-like.
Bytes point_cloud_bytes(std::size_t points) {
  Random random(11);
  Bytes out(points * 4 * sizeof(float));
  for (std::size_t i = 0; i < points; ++i) {
    const auto t = static_cast<float>(i) * 0.001F;
    const float noise = static_cast<float>(random.below(1000)) * 1e-6F;
    const float values[4] = {std::cos(t) * 10.0F + noise, std::sin(t) * 10.0F, 1.5F,
                             static_cast<float>(random.below(256))};
    std::memcpy(out.data() + (i * sizeof(values)), values, sizeof(values));
  }
  return out;
}

// An 8-bit grey image: smooth gradients, a few edges, sensor noise in the low bit.
Bytes image_bytes(std::size_t width, std::size_t height) {
  Random random(13);
  Bytes out(width * height);
  for (std::size_t y = 0; y < height; ++y) {
    for (std::size_t x = 0; x < width; ++x) {
      std::size_t value = (x / 4) + (y / 8) + ((x > width / 2) ? 64 : 0);
      value ^= random.below(2);
      out[(y * width) + x] = static_cast<std::uint8_t>(value & 0xFFU);
    }
  }
  return out;
}

Bytes repetitive_bytes(std::size_t size, std::size_t period) {
  Bytes out(size);
  for (std::size_t i = 0; i < size; ++i) {
    out[i] = static_cast<std::uint8_t>((i % period) * 37U);
  }
  return out;
}

Bytes encode(const Bytes& raw) {
  Bytes out;
  REQUIRE(fe::lz_codec()->encode(raw.data(), raw.size(), out).ok());
  return out;
}

fe::Status decode(const Bytes& encoded, std::size_t max_output, Bytes& out) {
  return fe::lz_codec()->decode(encoded.data(), encoded.size(), max_output, out);
}

void check_round_trip(const Bytes& raw) {
  const Bytes encoded = encode(raw);
  // Never more than the header over the raw size (incompressible input is stored).
  CHECK(encoded.size() <= raw.size() + kHeader);
  Bytes decoded = {1, 2, 3};
  const fe::Status status = decode(encoded, raw.size(), decoded);
  INFO(status.to_string());
  REQUIRE(status.ok());
  CHECK(decoded == raw);
  // One byte less of room is refused before anything is written.
  if (!raw.empty()) {
    Bytes small;
    const fe::Status refused = decode(encoded, raw.size() - 1, small);
    CHECK(refused.code() == fe::StatusCode::DataLoss);
    CHECK(small.empty());
  }
}

std::size_t fuzz_iterations() {
  const char* text = std::getenv("FE_CODEC_FUZZ_ITERATIONS");
  if (text == nullptr || *text == '\0') {
    return 3000;
  }
  return static_cast<std::size_t>(std::strtoull(text, nullptr, 10));
}

// The decoder's contract on any input: OK with at most `max_output` bytes, or DataLoss with
// nothing.
void check_contract(const Bytes& input, std::size_t max_output) {
  Bytes out(5, 0xAB);
  const fe::Status status = decode(input, max_output, out);
  if (status.ok()) {
    CHECK(out.size() <= max_output);
  } else {
    CHECK(status.code() == fe::StatusCode::DataLoss);
    CHECK(out.empty());
  }
}

Bytes header(std::uint8_t mode, std::uint64_t raw) {
  Bytes out = {mode};
  for (std::size_t i = 0; i < 8; ++i) {
    out.push_back(static_cast<std::uint8_t>(raw >> (8U * i)));
  }
  return out;
}

}  // namespace

TEST_CASE("fe.lz round-trips every kind of data at every size boundary") {
  std::vector<std::size_t> sizes = {0,     1,     2,     3,      4,      5,     8,    15,   16,
                                    17,    18,    19,    31,     32,     33,    254,  255,  256,
                                    269,   270,   271,   524,    525,    4095,  4096, 4097, 65534,
                                    65535, 65536, 65537, 131071, 131072, 200003};
  for (const std::size_t size : sizes) {
    CAPTURE(size);
    check_round_trip(Bytes(size, 0));
    check_round_trip(random_bytes(size, size + 1));
    check_round_trip(text_bytes(size));
    check_round_trip(repetitive_bytes(size, 3));
    check_round_trip(repetitive_bytes(size, 250));
  }
}

TEST_CASE("fe.lz round-trips multi-MiB payloads and compresses what repeats") {
  const std::size_t mib = std::size_t{1} << 20U;
  const Bytes zeros(4 * mib, 0);
  check_round_trip(zeros);
  // A run of zeros: one literal, then matches of offset 1.
  CHECK(encode(zeros).size() < zeros.size() / 200);
  check_round_trip(random_bytes(3 * mib + 7, 99));
  check_round_trip(text_bytes(2 * mib));
  CHECK(encode(text_bytes(2 * mib)).size() < mib);
  check_round_trip(point_cloud_bytes(mib / 16));
  check_round_trip(image_bytes(1920, 1080));
  // Random data is stored: exactly the header more.
  const Bytes noise = random_bytes(mib, 5);
  CHECK(encode(noise).size() == noise.size() + kHeader);
}

TEST_CASE("fe.lz handles matches at the window edge and lengths at every extension step") {
  // A block repeated exactly 65535 bytes later (the largest offset) and 65536 later (out of
  // the window: it must still round-trip, as literals).
  for (const std::size_t gap : {std::size_t{65535 - 300}, std::size_t{65536 - 300}}) {
    Bytes data = random_bytes(300, 3);
    const Bytes filler = random_bytes(gap, 4);
    const Bytes block(data.begin(), data.end());
    data.insert(data.end(), filler.begin(), filler.end());
    data.insert(data.end(), block.begin(), block.end());
    check_round_trip(data);
  }
  // Match lengths 4 + 15 + 255 k (extension boundaries), and literal runs of 15 + 255 k.
  for (const std::size_t extra :
       {std::size_t{0}, std::size_t{14}, std::size_t{15}, std::size_t{16}, std::size_t{269},
        std::size_t{270}, std::size_t{271}, std::size_t{524}, std::size_t{525}}) {
    CAPTURE(extra);
    Bytes data = random_bytes(20 + extra, 21);
    Bytes repeat(data.begin(), data.begin() + 4 + static_cast<std::ptrdiff_t>(extra));
    data.insert(data.end(), repeat.begin(), repeat.end());
    check_round_trip(data);
  }
}

TEST_CASE("fe.lz encodes the documented bytes") {
  // 20 x 'a': stored would be 29 bytes. Token 0x1F: 1 literal, match nibble 15; the literal
  // 'a'; offset 1; extension 0 (match length 4 + 15 + 0 = 19).
  const Bytes raw(20, 'a');
  const Bytes encoded = encode(raw);
  Bytes expected = header(1, 20);
  for (const int b : {0x1F, int{'a'}, 0x01, 0x00, 0x00}) {
    expected.push_back(static_cast<std::uint8_t>(b));
  }
  CHECK(encoded == expected);
  // Short inputs are stored.
  const Bytes tiny = {'x', 'y'};
  Bytes stored = header(0, 2);
  stored.push_back('x');
  stored.push_back('y');
  CHECK(encode(tiny) == stored);
}

TEST_CASE("fe.lz refuses crafted hostile encodings with DataLoss") {
  Bytes out;
  const auto refused = [&](const Bytes& input, std::size_t max_output) {
    out.assign(3, 1);
    const fe::Status status = decode(input, max_output, out);
    CHECK(status.code() == fe::StatusCode::DataLoss);
    CHECK(out.empty());
    return status.message();
  };
  // No header, a cut header, an unknown mode.
  refused({}, 10);
  CHECK(fe::lz_codec()->decode(nullptr, 0, 10, out).code() == fe::StatusCode::DataLoss);
  refused(Bytes(8, 0), 10);
  refused(header(2, 0), 10);
  // A raw length beyond the bound, or one the body could never produce, is refused before
  // anything is allocated.
  CHECK(refused(header(1, std::uint64_t{1} << 62U), 1U << 20U).find("more than") !=
        std::string::npos);
  Bytes tiny = header(1, std::uint64_t{1} << 40U);
  tiny.push_back(0x1F);
  CHECK(refused(tiny, std::numeric_limits<std::size_t>::max()).find("cannot decode") !=
        std::string::npos);
  // Stored: length mismatch either way.
  Bytes stored = header(0, 3);
  stored.push_back(1);
  refused(stored, 10);
  stored.insert(stored.end(), {2, 3, 4});
  refused(stored, 10);
  // Offset 0, an offset before the start, a match past the end.
  const auto sequence = [](std::uint64_t raw, const Bytes& body) {
    Bytes in = header(1, raw);
    in.insert(in.end(), body.begin(), body.end());
    return in;
  };
  refused(sequence(5, {0x10, 'a', 0x00, 0x00}), 5);
  refused(sequence(5, {0x10, 'a', 0x02, 0x00}), 5);
  refused(sequence(5, {0x11, 'a', 0x01, 0x00}), 5);  // 1 + 5 > 5
  // Literals beyond the input, or beyond the output.
  refused(sequence(5, {0x50, 'a', 'b'}), 5);
  refused(sequence(2, {0x30, 'a', 'b', 'c'}), 2);
  // A literal length extension that runs on (255s) or ends with the input.
  Bytes runaway = {0xF0};
  runaway.insert(runaway.end(), 4096, 0xFF);
  refused(sequence(1000, runaway), 1000);
  refused(sequence(100, {0xF0}), 100);
  // A match length extension that runs past the output.
  refused(sequence(40, {0x1F, 'a', 0x01, 0x00, 0xFF, 0xFF}), 40);
  // The last literals carry a match nibble; bytes after the end; the input ends early.
  refused(sequence(1, {0x11, 'a'}), 1);
  refused(sequence(1, {0x10, 'a', 0x00}), 1);
  refused(sequence(30, {0x1F, 'a', 0x01, 0x00, 0x00}), 30);
  refused(sequence(30, {0x10, 'a', 0x01}), 30);
  // Valid: 'a' then a 5-byte match of offset 1 ("aaaaaa"), and the empty output.
  Bytes ok;
  REQUIRE(decode(sequence(6, {0x11, 'a', 0x01, 0x00}), 6, ok).ok());
  CHECK(ok == Bytes(6, 'a'));
  REQUIRE(decode(sequence(0, {}), 0, ok).ok());
  CHECK(ok.empty());
}

TEST_CASE("fe.lz decoding never reads, writes or allocates out of bounds on fuzzed input") {
  const std::size_t iterations = fuzz_iterations();
  MESSAGE("fuzz iterations: " << iterations);
  // Valid encodings of every shape to mutate.
  std::vector<Bytes> raws = {text_bytes(5000),    repetitive_bytes(3000, 7),
                             Bytes(2000, 0),      point_cloud_bytes(400),
                             image_bytes(64, 48), random_bytes(600, 1),
                             text_bytes(70000),   repetitive_bytes(66000, 4093)};
  std::vector<Bytes> encodings;
  for (const Bytes& raw : raws) {
    encodings.push_back(encode(raw));
  }
  // Every strict prefix of a sequence encoding is refused.
  for (std::size_t e = 0; e < 4; ++e) {
    const Bytes& full = encodings[e];
    for (std::size_t cut = 0; cut < full.size(); ++cut) {
      const Bytes prefix(full.begin(), full.begin() + static_cast<std::ptrdiff_t>(cut));
      Bytes out;
      CHECK(decode(prefix, raws[e].size(), out).code() == fe::StatusCode::DataLoss);
    }
  }
  Random random(0x5EED);
  std::size_t accepted = 0;
  for (std::size_t i = 0; i < iterations; ++i) {
    const std::size_t pick = random.below(encodings.size());
    Bytes input = encodings[pick];
    std::size_t max_output = raws[pick].size();
    switch (random.below(7)) {
      case 0:  // bit flips
        for (std::size_t n = 1 + random.below(8); n > 0; --n) {
          input[random.below(input.size())] ^= static_cast<std::uint8_t>(1U << random.below(8));
        }
        break;
      case 1:  // byte overwrites in the body
        for (std::size_t n = 1 + random.below(4); n > 0 && input.size() > kHeader; --n) {
          input[kHeader + random.below(input.size() - kHeader)] = random.byte();
        }
        break;
      case 2:  // truncation
        input.resize(random.below(input.size() + 1));
        break;
      case 3: {  // insertion or deletion of a run
        const std::size_t at = random.below(input.size());
        const std::size_t n = 1 + random.below(16);
        if (random.below(2) == 0) {
          const Bytes noise = random_bytes(n, random.next());
          input.insert(input.begin() + static_cast<std::ptrdiff_t>(at), noise.begin(), noise.end());
        } else {
          input.erase(input.begin() + static_cast<std::ptrdiff_t>(at),
                      input.begin() + static_cast<std::ptrdiff_t>(std::min(input.size(), at + n)));
        }
        break;
      }
      case 4: {  // a valid header over a random body, with a random bound
        const std::size_t body = random.below(512);
        input = header(1, random.below(1U << 16U));
        const Bytes noise = random_bytes(body, random.next());
        input.insert(input.end(), noise.begin(), noise.end());
        max_output = random.below(1U << 17U);
        break;
      }
      case 5:  // the raw length rewritten
        for (std::size_t b = 1; b < kHeader && b < input.size(); ++b) {
          if (random.below(3) == 0) {
            input[b] = random.byte();
          }
        }
        max_output = random.below(2) == 0 ? max_output : std::numeric_limits<std::size_t>::max();
        break;
      default: {  // a round trip of fresh random-shaped data
        const std::size_t size = random.below(3000);
        Bytes raw = random.below(2) == 0 ? random_bytes(size, random.next())
                                         : repetitive_bytes(size, 1 + random.below(40));
        const Bytes encoded = encode(raw);
        Bytes back;
        REQUIRE(decode(encoded, raw.size(), back).ok());
        REQUIRE(back == raw);
        continue;
      }
    }
    Bytes out(7, 0xCD);
    const fe::Status status = decode(input, max_output, out);
    if (status.ok()) {
      ++accepted;
      REQUIRE(out.size() <= max_output);
    } else {
      REQUIRE(status.code() == fe::StatusCode::DataLoss);
      REQUIRE(out.empty());
    }
  }
  MESSAGE("mutated inputs that still decoded: " << accepted);
  check_contract(Bytes(kHeader, 0xFF), std::numeric_limits<std::size_t>::max());
}

TEST_CASE(
    "The codec registry holds fe.lz, refuses reserved and malformed names and binds "
    "schemas") {
  fe::CodecRegistry registry;
  REQUIRE(registry.find("fe.lz") != nullptr);
  CHECK(registry.find("fe.lz")->version() == 1);
  CHECK(registry.find("nope") == nullptr);
  REQUIRE(registry.codecs().size() == 1);

  class Identity final : public fe::Codec {
   public:
    explicit Identity(std::string name, std::uint32_t version = 1)
        : name_(std::move(name)), version_(version) {}
    std::string_view name() const noexcept override { return name_; }
    std::uint32_t version() const noexcept override { return version_; }
    fe::Status encode(const std::uint8_t* data, std::size_t size, Bytes& output) const override {
      output.assign(data, data + size);
      return {};
    }
    fe::Status decode(const std::uint8_t* data, std::size_t size, std::size_t max_output,
                      Bytes& output) const override {
      if (size > max_output) {
        return {fe::StatusCode::DataLoss, "too long"};
      }
      output.assign(data, data + size);
      return {};
    }

   private:
    std::string name_;
    std::uint32_t version_;
  };

  const auto mine = std::make_shared<Identity>("acme.identity");
  REQUIRE(registry.register_codec(mine).ok());
  CHECK(registry.register_codec(mine).ok());  // the same object again
  CHECK(registry.register_codec(std::make_shared<Identity>("acme.identity")).code() ==
        fe::StatusCode::AlreadyExists);
  CHECK(registry.register_codec(std::make_shared<Identity>("fe.mine")).code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(registry.register_codec(std::make_shared<Identity>("")).code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(registry.register_codec(std::make_shared<Identity>("has space")).code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(registry.register_codec(std::make_shared<Identity>("v0", 0)).code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(registry.register_codec(nullptr).code() == fe::StatusCode::InvalidArgument);
  REQUIRE(registry.codecs().size() == 2);
  CHECK(registry.codecs()[0]->name() == "acme.identity");

  CHECK(registry.bind(0, "fe.lz").code() == fe::StatusCode::InvalidArgument);
  CHECK(registry.bind(7, "missing").code() == fe::StatusCode::NotFound);
  REQUIRE(registry.bind(9, "acme.identity").ok());
  REQUIRE(registry.bind(7, "fe.lz").ok());
  REQUIRE(registry.bind(9, "fe.lz").ok());  // replaces
  const std::vector<fe::CodecBinding> bindings = registry.bindings();
  REQUIRE(bindings.size() == 2);
  CHECK(bindings[0].schema_id == 7);
  CHECK(bindings[1].schema_id == 9);
  CHECK(bindings[1].codec == "fe.lz");
  REQUIRE(registry.unbind(7).ok());
  CHECK(registry.unbind(7).code() == fe::StatusCode::NotFound);

  // Every NodeRegistry has one.
  fe::NodeRegistry nodes;
  CHECK(nodes.codecs().find(fe::kLzCodecName) != nullptr);
  CHECK(nodes.codecs().bindings().empty());
}
