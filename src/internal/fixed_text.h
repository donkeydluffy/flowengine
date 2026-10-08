// Allocation-free text builder for diagnostics emitted from noexcept paths (destructors,
// the default log sink). Output that does not fit is truncated.
#pragma once

#include <algorithm>
#include <array>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <string_view>

namespace fe::detail {

template <std::size_t Capacity>
class FixedText {
 public:
  FixedText& append(std::string_view text) noexcept {
    const std::size_t room = Capacity - size_;
    const std::size_t count = text.size() < room ? text.size() : room;
    std::copy_n(text.begin(), count, buffer_.begin() + static_cast<std::ptrdiff_t>(size_));
    size_ += count;
    return *this;
  }

  FixedText& append(std::uint64_t value) noexcept {
    std::array<char, 24> digits{};
    const std::to_chars_result result =
        std::to_chars(digits.data(), digits.data() + digits.size(), value);
    return append(
        std::string_view(digits.data(), static_cast<std::size_t>(result.ptr - digits.data())));
  }

  std::string_view view() const noexcept { return {buffer_.data(), size_}; }

 private:
  std::array<char, Capacity> buffer_{};
  std::size_t size_ = 0;
};

}  // namespace fe::detail
