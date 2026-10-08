// Storage for process-wide defaults that must outlive static destruction.
#pragma once

#include <array>
#include <cstddef>
#include <new>

namespace fe::detail {

// Constructs T in static storage on first use and never destroys it, so objects released
// during static destruction can still reach it. No heap allocation.
template <typename T>
class Immortal {
 public:
  Immortal() noexcept { new (storage_.data()) T(); }
  Immortal(const Immortal&) = delete;
  Immortal& operator=(const Immortal&) = delete;
  Immortal(Immortal&&) = delete;
  Immortal& operator=(Immortal&&) = delete;
  ~Immortal() = default;

  T& get() noexcept {
    // The storage holds a live T constructed in place, which is what launder requires.
    return *std::launder(reinterpret_cast<T*>(storage_.data()));  // NOLINT(*-reinterpret-cast)
  }

 private:
  alignas(T) std::array<std::byte, sizeof(T)> storage_{};
};

}  // namespace fe::detail
