// Windows: LoadLibraryExW / GetProcAddress / FreeLibrary.
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <cstddef>
#include <string>
#include <utility>

#include "flowengine/status.h"

#include "platform/dynamic_library.h"
#include <windows.h>

namespace fe::platform {
namespace {

std::wstring widen(const std::string& text) {
  if (text.empty()) {
    return {};
  }
  const int size =
      MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0);
  std::wstring wide(static_cast<std::size_t>(size > 0 ? size : 0), L'\0');
  if (size > 0) {
    MultiByteToWideChar(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), wide.data(), size);
  }
  return wide;
}

std::string last_error_text() {
  const DWORD code = GetLastError();
  char buffer[512] = {};
  const DWORD length =
      FormatMessageA(FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS, nullptr, code, 0,
                     buffer, static_cast<DWORD>(sizeof(buffer)), nullptr);
  std::string text(buffer, length);
  while (!text.empty() && (text.back() == '\n' || text.back() == '\r' || text.back() == ' ')) {
    text.pop_back();
  }
  return "error " + std::to_string(code) + (text.empty() ? "" : " (" + text + ")");
}

}  // namespace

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
  // The library's own directory and the system directories are searched for its
  // dependencies; the current directory and PATH are not.
  HMODULE module =
      LoadLibraryExW(widen(path).c_str(), nullptr,
                     LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_DEFAULT_DIRS);
  if (module == nullptr) {
    return failed_precondition_error("cannot load '" + path + "': " + last_error_text());
  }
  return DynamicLibrary(static_cast<void*>(module));
}

Result<DynamicLibrary> DynamicLibrary::open_system(const std::string& name) {
  HMODULE module = LoadLibraryExW(widen(name).c_str(), nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  if (module == nullptr) {
    return failed_precondition_error("cannot load '" + name + "': " + last_error_text());
  }
  return DynamicLibrary(static_cast<void*>(module));
}

void* DynamicLibrary::symbol(const char* name) const noexcept {
  if (handle_ == nullptr) {
    return nullptr;
  }
  // GetProcAddress returns a generic function pointer; the caller casts it back to the
  // exported function's type.
  return reinterpret_cast<void*>(  // NOLINT(cppcoreguidelines-pro-type-reinterpret-cast)
      GetProcAddress(static_cast<HMODULE>(handle_), name));
}

void DynamicLibrary::close() noexcept {
  if (handle_ != nullptr) {
    FreeLibrary(static_cast<HMODULE>(std::exchange(handle_, nullptr)));
  }
}

}  // namespace fe::platform
