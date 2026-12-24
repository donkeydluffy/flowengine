// Deterministic pseudo-random numbers for the simulator: xoshiro256** seeded through
// SplitMix64, uniform doubles from the top 53 bits and normal deviates by Box-Muller. The
// standard library's distributions are not used: their output differs between standard
// libraries. The integer sequence is identical everywhere; the normal deviates also go
// through std::log / std::sqrt / std::cos, so their bit-identity across platforms rests on
// those functions being correctly rounded (they are on the tested toolchain).
#pragma once

#include <array>
#include <cmath>
#include <cstdint>

namespace fe::scanner {

// One SplitMix64 step: advances `state` and returns the next output.
inline std::uint64_t splitmix64(std::uint64_t& state) noexcept {
  state += 0x9E3779B97F4A7C15ULL;
  std::uint64_t z = state;
  z = (z ^ (z >> 30U)) * 0xBF58476D1CE4E5B9ULL;
  z = (z ^ (z >> 27U)) * 0x94D049BB133111EBULL;
  return z ^ (z >> 31U);
}

// Mixes several values into one seed (order matters).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
inline std::uint64_t mix_seed(std::uint64_t a, std::uint64_t b, std::uint64_t c = 0) noexcept {
  std::uint64_t state = a;
  std::uint64_t h = splitmix64(state);
  state ^= b + 0x632BE59BD9B4E019ULL;
  h ^= splitmix64(state);
  state ^= c + 0x8CB92BA72F3D8DD7ULL;
  return h ^ splitmix64(state);
}

class Rng {
 public:
  explicit Rng(std::uint64_t seed) noexcept {
    std::uint64_t state = seed;
    for (auto& word : s_) {
      word = splitmix64(state);
    }
  }

  std::uint64_t next_u64() noexcept {
    const std::uint64_t result = rotl(s_[1] * 5U, 7) * 9U;
    const std::uint64_t t = s_[1] << 17U;
    s_[2] ^= s_[0];
    s_[3] ^= s_[1];
    s_[1] ^= s_[2];
    s_[0] ^= s_[3];
    s_[2] ^= t;
    s_[3] = rotl(s_[3], 45);
    return result;
  }

  // Uniform in [0, 1).
  double uniform() noexcept {
    return static_cast<double>(next_u64() >> 11U) * (1.0 / 9007199254740992.0);
  }
  // Uniform in [lo, hi).
  double uniform(double lo, double hi) noexcept { return lo + ((hi - lo) * uniform()); }

  // Standard normal deviate (Box-Muller; the second value of each pair is kept for the next
  // call).
  double normal() noexcept {
    if (has_spare_) {
      has_spare_ = false;
      return spare_;
    }
    constexpr double kTwoPi = 6.283185307179586476925;
    const double u1 = 1.0 - uniform();  // (0, 1]
    const double u2 = uniform();
    const double r = std::sqrt(-2.0 * std::log(u1));
    spare_ = r * std::sin(kTwoPi * u2);
    has_spare_ = true;
    return r * std::cos(kTwoPi * u2);
  }

 private:
  static std::uint64_t rotl(std::uint64_t x, unsigned k) noexcept {
    return (x << k) | (x >> (64U - k));
  }

  std::array<std::uint64_t, 4> s_{};
  double spare_ = 0;
  bool has_spare_ = false;
};

}  // namespace fe::scanner
