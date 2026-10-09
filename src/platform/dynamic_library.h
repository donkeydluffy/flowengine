// Platform dynamic library loading (dlopen / LoadLibrary). The only place that calls the OS
// loader; used by the plugin loader (src/plugin/).
#pragma once

#include <string>

#include "flowengine/status.h"

namespace fe::platform {

// An open shared library. Move-only; closing is explicit (close()) or by the destructor.
class DynamicLibrary {
 public:
  DynamicLibrary() noexcept = default;
  DynamicLibrary(const DynamicLibrary&) = delete;
  DynamicLibrary& operator=(const DynamicLibrary&) = delete;
  DynamicLibrary(DynamicLibrary&& other) noexcept;
  DynamicLibrary& operator=(DynamicLibrary&& other) noexcept;
  ~DynamicLibrary();

  // Opens `path` (an absolute UTF-8 path) with symbols bound immediately and kept local to
  // the library. FailedPrecondition with the OS loader's message when it cannot be loaded.
  static Result<DynamicLibrary> open(const std::string& path);

  bool valid() const noexcept { return handle_ != nullptr; }
  // Address of exported symbol `name`; nullptr when absent.
  void* symbol(const char* name) const noexcept;
  // Unloads the library; its code and data must no longer be referenced.
  void close() noexcept;
  // Keeps the library loaded for the rest of the process (used when references may still
  // exist).
  void leak() noexcept { handle_ = nullptr; }

 private:
  explicit DynamicLibrary(void* handle) noexcept : handle_(handle) {}

  void* handle_ = nullptr;
};

}  // namespace fe::platform
