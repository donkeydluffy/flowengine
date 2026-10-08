// Embedded public API version (semantic versioning). Versioned separately from the future
// plugin ABI (PRD §19).
#pragma once

#include <cstdint>

namespace fe {

inline constexpr std::uint32_t kApiVersionMajor = 0;
inline constexpr std::uint32_t kApiVersionMinor = 1;
inline constexpr std::uint32_t kApiVersionPatch = 0;

}  // namespace fe
