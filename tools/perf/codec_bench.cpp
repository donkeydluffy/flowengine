// flowengine-codec-bench: ratio and speed of the built-in "fe.lz" codec (flowengine/codec.h)
// on representative payloads, for docs/benchmarking.md "Payload compression (fe.lz, E10)".
//
// Every payload is generated deterministically (no input files): a lidar-like point cloud
// (float32 x, y, z, intensity), a grey and an RGB camera image with sensor noise, a 16-bit depth
// image, JSON log text, zeros and random bytes. Each is encoded and decoded `--rounds` times;
// the best round is reported (MB/s of raw bytes), and every decode is checked against the
// input. Exit codes: 0, 1 when a round trip does not match, 2 for a usage error.
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <functional>
#include <iomanip>
#include <iostream>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/codec.h"
#include "flowengine/status.h"

#include "args.h"

namespace {

using Bytes = std::vector<std::uint8_t>;

constexpr int kPass = 0;
constexpr int kFail = 1;
constexpr int kUsage = 2;

constexpr std::string_view kUsageText = R"(usage: flowengine-codec-bench [--rounds N] [--scale F]

Ratio and encode/decode speed of fe.lz on generated payloads (docs/benchmarking.md).
  --rounds N   rounds per payload; the best is reported (default 5)
  --scale F    payload size factor, 0.01..16 (default 1: 4..16 MiB payloads)
)";

// xorshift32, deterministic.
class Noise {
 public:
  std::uint32_t next() noexcept {
    state_ ^= state_ << 13U;
    state_ ^= state_ >> 17U;
    state_ ^= state_ << 5U;
    return state_;
  }
  // Uniform in [0, 1).
  double unit() noexcept { return static_cast<double>(next() >> 8U) / 16777216.0; }

 private:
  std::uint32_t state_ = 2463534242U;
};

template <typename T>
void append(Bytes& out, T value) {
  const std::size_t at = out.size();
  out.resize(at + sizeof(T));
  std::memcpy(out.data() + at, &value, sizeof(T));
}

// A spinning lidar: `rings` rings of `columns` points; range follows walls and a floor with
// centimetre noise, intensity in 0..255 as float.
Bytes point_cloud(std::size_t points) {
  Noise noise;
  Bytes out;
  out.reserve(points * 16);
  const std::size_t rings = 64;
  const std::size_t columns = std::max<std::size_t>(points / rings, 1);
  for (std::size_t i = 0; i < points; ++i) {
    const double azimuth =
        6.283185307 * static_cast<double>(i % columns) / static_cast<double>(columns);
    const double elevation = -0.4 + (0.6 * static_cast<double>((i / columns) % rings) / rings);
    const double range = 8.0 + (4.0 * std::abs(std::sin(azimuth * 2.0))) + (noise.unit() * 0.02);
    append(out, static_cast<float>(range * std::cos(elevation) * std::cos(azimuth)));
    append(out, static_cast<float>(range * std::cos(elevation) * std::sin(azimuth)));
    append(out, static_cast<float>(range * std::sin(elevation)));
    append(out, static_cast<float>(noise.next() % 256));
  }
  return out;
}

// `channels` bytes per pixel: gradients and flat areas plus 1-2 levels of sensor noise.
Bytes camera(std::size_t width, std::size_t height, std::size_t channels) {
  Noise noise;
  Bytes out(width * height * channels);
  for (std::size_t y = 0; y < height; ++y) {
    for (std::size_t x = 0; x < width; ++x) {
      for (std::size_t c = 0; c < channels; ++c) {
        std::size_t base = 200;
        if (x < width / 3) {
          base = 40;
        } else if (x < 2 * width / 3) {
          base = (x + y) / 16;
        }
        const std::size_t value = base + (c * 20) + (noise.next() % 3);
        out[(((y * width) + x) * channels) + c] = static_cast<std::uint8_t>(value & 0xFFU);
      }
    }
  }
  return out;
}

// 16-bit depth in millimetres: planes and a sphere, 1-2 mm noise, holes as 0.
Bytes depth(std::size_t width, std::size_t height) {
  Noise noise;
  Bytes out;
  out.reserve(width * height * 2);
  for (std::size_t y = 0; y < height; ++y) {
    for (std::size_t x = 0; x < width; ++x) {
      const double dx = static_cast<double>(x) - (static_cast<double>(width) / 2.0);
      const double dy = static_cast<double>(y) - (static_cast<double>(height) / 2.0);
      const double r = std::sqrt((dx * dx) + (dy * dy));
      double mm = 1500.0 + (static_cast<double>(y) * 2.0);
      if (r < static_cast<double>(height) / 4.0) {
        const double radius = static_cast<double>(height) / 4.0;
        mm = 900.0 - std::sqrt((radius * radius) - (r * r));
      }
      const bool hole = noise.next() % 97 == 0;
      append(out, static_cast<std::uint16_t>(hole ? 0.0 : mm + (noise.next() % 3)));
    }
  }
  return out;
}

Bytes log_text(std::size_t size) {
  Noise noise;
  static constexpr std::array<std::string_view, 3> kLevels = {"INFO", "DEBUG", "WARN"};
  static constexpr std::array<std::string_view, 5> kComponents = {
      "scheduler", "recording", "remote", "plugin-host", "camera.left"};
  std::string text;
  text.reserve(size + 256);
  std::uint64_t t = 1793069720044848000ULL;
  while (text.size() < size) {
    t += 1000 + (noise.next() % 100000);
    text += R"({"timeNs": )" + std::to_string(t) + R"(, "level": ")" +
            std::string(kLevels[noise.next() % 3]) + R"(", "component": ")" +
            std::string(kComponents[noise.next() % 5]) + R"(", "frame": )" +
            std::to_string(noise.next() % 100000) + R"(, "message": "processed frame in )" +
            std::to_string(noise.next() % 5000) + " us\"}\n";
  }
  text.resize(size);
  return {text.begin(), text.end()};
}

Bytes random_bytes(std::size_t size) {
  Noise noise;
  Bytes out(size);
  for (std::uint8_t& b : out) {
    b = static_cast<std::uint8_t>(noise.next() >> 24U);
  }
  return out;
}

double best_seconds(int rounds, const std::function<bool()>& run) {
  double best = 1e300;
  for (int i = 0; i < rounds; ++i) {
    const auto start = std::chrono::steady_clock::now();
    if (!run()) {
      return -1.0;
    }
    best = std::min(
        best, std::chrono::duration<double>(std::chrono::steady_clock::now() - start).count());
  }
  return best;
}

}  // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): an allocation failure may terminate the tool.
int main(int argc, char** argv) {
  const fe::Result<fe::perf::Args> parsed =
      fe::perf::Args::parse(argc, argv, {"--rounds", "--scale"}, {"--help"});
  if (!parsed.ok() || parsed->flag("--help")) {
    std::cerr << (parsed.ok() ? "" : parsed.status().message() + "\n") << kUsageText;
    return parsed.ok() ? kPass : kUsage;
  }
  const fe::Result<std::uint64_t> rounds_option = parsed->count("--rounds", 5, 1, 1000);
  const fe::Result<double> scale_option = parsed->number("--scale", 1.0, 0.01, 16.0);
  if (!rounds_option.ok() || !scale_option.ok()) {
    std::cerr << (rounds_option.ok() ? scale_option.status() : rounds_option.status()).message()
              << "\n"
              << kUsageText;
    return kUsage;
  }
  const auto rounds = static_cast<int>(*rounds_option);
  const double scale = *scale_option;
  const auto scaled = [&](std::size_t n) {
    return std::max<std::size_t>(static_cast<std::size_t>(static_cast<double>(n) * scale), 1);
  };
  struct Payload {
    std::string name;
    Bytes bytes;
  };
  const std::size_t mib = std::size_t{1} << 20U;
  const std::vector<Payload> payloads = {
      {"point cloud (float32 xyzi)", point_cloud(scaled(1U << 20U))},
      {"camera grey 8-bit", camera(scaled(1920), 1080, 1)},
      {"camera RGB 8-bit", camera(scaled(1920), 1080, 3)},
      {"depth 16-bit", depth(scaled(1280), 720)},
      {"JSON log text", log_text(scaled(4 * mib))},
      {"zeros", Bytes(scaled(4 * mib), 0)},
      {"random", random_bytes(scaled(4 * mib))},
  };
  const std::shared_ptr<const fe::Codec> codec = fe::lz_codec();
  std::cout << "fe.lz v" << codec->version() << ", best of " << rounds << " rounds\n"
            << std::left << std::setw(28) << "payload" << std::right << std::setw(11) << "raw"
            << std::setw(11) << "encoded" << std::setw(8) << "ratio" << std::setw(13)
            << "encode MB/s" << std::setw(13) << "decode MB/s" << "\n";
  int exit_code = kPass;
  for (const Payload& payload : payloads) {
    Bytes encoded;
    Bytes decoded;
    const double encode_s = best_seconds(rounds, [&] {
      return codec->encode(payload.bytes.data(), payload.bytes.size(), encoded).ok();
    });
    const double decode_s = best_seconds(rounds, [&] {
      return codec->decode(encoded.data(), encoded.size(), payload.bytes.size(), decoded).ok();
    });
    if (encode_s < 0 || decode_s < 0 || decoded != payload.bytes) {
      std::cout << std::left << std::setw(28) << payload.name << " round trip FAILED\n";
      exit_code = kFail;
      continue;
    }
    const auto raw = static_cast<double>(payload.bytes.size());
    std::cout << std::left << std::setw(28) << payload.name << std::right << std::setw(11)
              << payload.bytes.size() << std::setw(11) << encoded.size() << std::fixed
              << std::setprecision(2) << std::setw(7) << raw / static_cast<double>(encoded.size())
              << "x" << std::setprecision(0) << std::setw(13) << raw / encode_s / 1e6
              << std::setw(13) << raw / decode_s / 1e6 << "\n";
  }
  return exit_code;
}
