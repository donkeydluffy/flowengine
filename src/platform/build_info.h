// What this binary was built for (recording consistency metadata, FR-REC-006).
#pragma once

#include <string>

namespace fe::platform {

// "Linux", "Android", "macOS", "iOS", "iOS Simulator", "Windows" or "unknown".
const char* os_name() noexcept;
// "x86_64", "arm64", "x86", "arm" or "unknown".
const char* arch_name() noexcept;
// Compiler and version, e.g. "clang 17.0.0".
std::string compiler_name();

}  // namespace fe::platform
