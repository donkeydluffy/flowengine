// POSIX: dlopen / dlsym / dlclose.
#include <string>
#include <utility>

#include "flowengine/status.h"

#include "platform/dynamic_library.h"
#include <dlfcn.h>

// AddressSanitizer on Apple platforms leaves the global redzones of an unloaded image in
// its shadow memory, so a different library later mapped at the same address reports false
// global-buffer-overflows on its own globals. In such builds libraries stay mapped after
// close() (everything else about unloading is unchanged).
#if defined(__APPLE__) && defined(__has_feature)
#if __has_feature(address_sanitizer)
#define FE_DETAIL_KEEP_LIBRARIES_MAPPED 1
#endif
#endif

namespace fe::platform {

DynamicLibrary::DynamicLibrary(DynamicLibrary&& other) noexcept
    : handle_(std::exchange(other.handle_, nullptr)) {}

DynamicLibrary& DynamicLibrary::operator=(DynamicLibrary&& other) noexcept {
  if (this != &other) {
    close();
    handle_ = std::exchange(other.handle_, nullptr);
  }
  return *this;
}

DynamicLibrary::~DynamicLibrary() {
  close();
}

Result<DynamicLibrary> DynamicLibrary::open(const std::string& path) {
  // RTLD_LOCAL: a plugin's symbols never satisfy another library's references.
  void* handle = dlopen(path.c_str(), RTLD_NOW | RTLD_LOCAL);
  if (handle == nullptr) {
    // dlerror() reports this thread's last error (thread-local in glibc, musl and Bionic).
    const char* message = dlerror();  // NOLINT(concurrency-mt-unsafe)
    return failed_precondition_error("cannot load '" + path +
                                     "': " + (message != nullptr ? message : "unknown error"));
  }
  return DynamicLibrary(handle);
}

Result<DynamicLibrary> DynamicLibrary::open_system(const std::string& name) {
  // A name without a slash is looked up on the dynamic linker's search path.
  return open(name);
}

void* DynamicLibrary::symbol(const char* name) const noexcept {
  return handle_ != nullptr ? dlsym(handle_, name) : nullptr;
}

void DynamicLibrary::close() noexcept {
  if (handle_ != nullptr) {
#ifdef FE_DETAIL_KEEP_LIBRARIES_MAPPED
    handle_ = nullptr;
#else
    dlclose(std::exchange(handle_, nullptr));
#endif
  }
}

}  // namespace fe::platform
