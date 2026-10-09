#include "platform/build_info.h"

#include <string>

#ifdef __APPLE__
#include <TargetConditionals.h>
#endif

namespace fe::platform {

const char* os_name() noexcept {
#ifdef _WIN32
  return "Windows";
#elif defined(__ANDROID__)
  return "Android";
#elif defined(__APPLE__) && TARGET_OS_SIMULATOR
  return "iOS Simulator";
#elif defined(__APPLE__) && TARGET_OS_IPHONE
  return "iOS";
#elif defined(__APPLE__)
  return "macOS";
#elif defined(__linux__)
  return "Linux";
#else
  return "unknown";
#endif
}

const char* arch_name() noexcept {
#if defined(__x86_64__) || defined(_M_X64)
  return "x86_64";
#elif defined(__aarch64__) || defined(_M_ARM64)
  return "arm64";
#elif defined(__i386__) || defined(_M_IX86)
  return "x86";
#elif defined(__arm__) || defined(_M_ARM)
  return "arm";
#else
  return "unknown";
#endif
}

std::string compiler_name() {
#ifdef __clang__
  return "clang " __clang_version__;
#elif defined(__GNUC__)
  return "gcc " __VERSION__;
#elif defined(_MSC_VER)
  return "msvc " + std::to_string(_MSC_FULL_VER);
#else
  return "unknown";
#endif
}

}  // namespace fe::platform
