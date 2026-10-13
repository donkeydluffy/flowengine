// Windows shared memory segments (platform/shm.h): pagefile-backed named file mappings in the
// session's Local\ namespace. A mapping object is destroyed with its last handle or view, so
// a crashed owner leaves nothing behind once its peers unmapped it: there is nothing to reap.
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <cwchar>
#include <mutex>
#include <random>
#include <string>
#include <string_view>
#include <utility>

#include "flowengine/status.h"

#include "internal/immortal.h"
#include "platform/shm.h"

#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <windows.h>

namespace fe::platform {
namespace {

// "Local\fe-<pid>-<random>-<sequence>".
constexpr std::string_view kNamePrefix = "Local\\fe-";
constexpr std::size_t kMaxNameLength = 64;

std::string os_error(const std::string& what, DWORD code) {
  return what + ": Windows error " + std::to_string(code);
}

std::string hex(std::uint64_t value) {
  constexpr std::string_view kDigits = "0123456789abcdef";
  std::string out;
  for (;;) {
    out.insert(out.begin(), kDigits[value & 0xFU]);
    value >>= 4U;
    if (value == 0) {
      return out;
    }
  }
}

// Names are ASCII (valid_segment_name()), so widening is a plain copy.
std::wstring widen(const std::string& text) {
  std::wstring wide;
  wide.reserve(text.size());
  for (const char c : text) {
    wide.push_back(static_cast<wchar_t>(static_cast<unsigned char>(c)));
  }
  return wide;
}

struct Owner {
  std::mutex mutex;
  std::string prefix;
  std::uint64_t next = 1;
};

Owner& owner() noexcept {
  static detail::Immortal<Owner> instance;
  return instance.get();
}

bool is_digit(char c) noexcept {
  return c >= '0' && c <= '9';
}

bool is_hex(char c) noexcept {
  return is_digit(c) || (c >= 'a' && c <= 'f');
}

// Whether `name` is `lead`, decimal digits, then two runs of hex digits, the three runs
// separated by `separator`.
bool name_shape(std::string_view name, std::string_view lead, char separator) noexcept {
  if (name.size() < lead.size() || !std::equal(lead.begin(), lead.end(), name.begin())) {
    return false;
  }
  std::size_t at = lead.size();
  for (int field = 0; field < 3; ++field) {
    if (field > 0) {
      if (at >= name.size() || name[at] != separator) {
        return false;
      }
      at += 1;
    }
    const std::size_t start = at;
    while (at < name.size() && (field == 0 ? is_digit(name[at]) : is_hex(name[at]))) {
      at += 1;
    }
    if (at == start) {
      return false;
    }
  }
  return at == name.size();
}

}  // namespace

// ---- SharedSegment ----

SharedSegment::SharedSegment(SharedSegment&& other) noexcept
    : name_(std::move(other.name_)),
      data_(std::exchange(other.data_, nullptr)),
      size_(std::exchange(other.size_, 0)),
      handle_(std::exchange(other.handle_, 0)) {}

SharedSegment& SharedSegment::operator=(SharedSegment&& other) noexcept {
  if (this != &other) {
    release();
    name_ = std::move(other.name_);
    data_ = std::exchange(other.data_, nullptr);
    size_ = std::exchange(other.size_, 0);
    handle_ = std::exchange(other.handle_, 0);
  }
  return *this;
}

SharedSegment::~SharedSegment() {
  release();
}

void SharedSegment::release() noexcept {
  if (data_ != nullptr) {
    UnmapViewOfFile(data_);
    data_ = nullptr;
    size_ = 0;
  }
  if (handle_ != 0) {
    CloseHandle(reinterpret_cast<HANDLE>(handle_));  // NOLINT(*-reinterpret-cast, *-no-int-to-ptr)
    handle_ = 0;
  }
}

Result<SharedSegment> SharedSegment::create(std::size_t size) {
  if (size == 0) {
    return invalid_argument_error("a shared memory segment needs a size");
  }
  std::string name;
  {
    Owner& self = owner();
    const std::scoped_lock lock(self.mutex);
    if (self.prefix.empty()) {
      std::random_device random;
      self.prefix = std::string(kNamePrefix) + std::to_string(GetCurrentProcessId()) + "-" +
                    hex(random() & 0xFFFFFFFFU);
    }
    name = self.prefix + "-" + hex(self.next++);
  }
  const auto bytes = static_cast<std::uint64_t>(size);
  HANDLE mapping = CreateFileMappingW(
      INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, static_cast<DWORD>(bytes >> 32U),
      static_cast<DWORD>(bytes & 0xFFFFFFFFULL), widen(name).c_str());
  if (mapping == nullptr) {
    return Status(StatusCode::Unavailable, os_error("CreateFileMappingW " + name, GetLastError()));
  }
  if (GetLastError() == ERROR_ALREADY_EXISTS) {
    CloseHandle(mapping);
    return Status(StatusCode::Unavailable, "shared memory segment " + name + " already exists");
  }
  void* data = MapViewOfFile(mapping, FILE_MAP_ALL_ACCESS, 0, 0, size);
  if (data == nullptr) {
    const DWORD error = GetLastError();
    CloseHandle(mapping);
    return Status(StatusCode::Unavailable, os_error("MapViewOfFile " + name, error));
  }
  SharedSegment segment;
  segment.name_ = std::move(name);
  segment.data_ = static_cast<std::byte*>(data);
  segment.size_ = size;
  segment.handle_ = reinterpret_cast<std::intptr_t>(mapping);  // NOLINT(*-reinterpret-cast)
  return segment;
}

// ---- SharedMapping ----

SharedMapping::SharedMapping(SharedMapping&& other) noexcept
    : data_(std::exchange(other.data_, nullptr)), size_(std::exchange(other.size_, 0)) {}

SharedMapping& SharedMapping::operator=(SharedMapping&& other) noexcept {
  if (this != &other) {
    release();
    data_ = std::exchange(other.data_, nullptr);
    size_ = std::exchange(other.size_, 0);
  }
  return *this;
}

SharedMapping::~SharedMapping() {
  release();
}

void SharedMapping::release() noexcept {
  if (data_ != nullptr) {
    UnmapViewOfFile(data_);
    data_ = nullptr;
    size_ = 0;
  }
}

Result<SharedMapping> SharedMapping::open(const std::string& name, std::size_t size) {
  if (!valid_segment_name(name)) {
    return invalid_argument_error("'" + name + "' is not a shared memory segment name");
  }
  if (size == 0) {
    return invalid_argument_error("an empty shared memory mapping");
  }
  HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, widen(name).c_str());
  if (mapping == nullptr) {
    return Status(StatusCode::Unavailable, os_error("OpenFileMappingW " + name, GetLastError()));
  }
  // The view keeps the mapping object alive after its handle is closed.
  const void* data = MapViewOfFile(mapping, FILE_MAP_READ, 0, 0, size);
  const DWORD error = GetLastError();
  CloseHandle(mapping);
  if (data == nullptr) {
    return Status(StatusCode::Unavailable, os_error("MapViewOfFile " + name, error));
  }
  MEMORY_BASIC_INFORMATION region{};
  if (VirtualQuery(data, &region, sizeof(region)) == 0 || region.RegionSize < size) {
    UnmapViewOfFile(data);
    return Status(StatusCode::Unavailable, "shared memory segment " + name + " is smaller than " +
                                               std::to_string(size) + " bytes");
  }
  SharedMapping view;
  view.data_ = static_cast<const std::byte*>(data);
  view.size_ = size;
  return view;
}

// ---- Names and reaping ----

bool valid_segment_name(std::string_view name) noexcept {
  return name.size() <= kMaxNameLength && name_shape(name, kNamePrefix, '-');
}

bool segment_exists(const std::string& name) noexcept {
  HANDLE mapping = OpenFileMappingW(FILE_MAP_READ, FALSE, widen(name).c_str());
  if (mapping == nullptr) {
    return false;
  }
  CloseHandle(mapping);
  return true;
}

std::string segment_directory() {
  return {};
}

std::size_t reap_stale_segments() noexcept {
  return 0;
}

bool reap_owner_of(const std::string& /*name*/, std::int64_t /*timeout_ns*/) noexcept {
  return true;
}

}  // namespace fe::platform
