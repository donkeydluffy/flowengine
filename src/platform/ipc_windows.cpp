// Windows: local-only named pipes with overlapped I/O (a blocking ReadFile on a synchronous
// handle would serialize with a WriteFile from another thread).
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "platform/ipc.h"
#include <windows.h>
// windows.h first: sddl.h depends on its macros (WINADVAPI).
#include <sddl.h>

namespace fe::platform {
namespace {

constexpr DWORD kPipeBuffer = 1U << 16U;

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

std::string os_error(const char* what, DWORD code) {
  return std::string(what) + ": Windows error " + std::to_string(code);
}

HANDLE as_handle(std::intptr_t handle) noexcept {
  return reinterpret_cast<HANDLE>(handle);  // NOLINT(*-reinterpret-cast, *-int-to-ptr)
}

// Runs one overlapped ReadFile/WriteFile to completion; the transferred byte count, or the
// error (ERROR_OPERATION_ABORTED after shutdown()).
template <typename Start>
DWORD overlapped(HANDLE handle, Start start, DWORD& transferred) {
  OVERLAPPED op{};
  op.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (op.hEvent == nullptr) {
    return GetLastError();
  }
  DWORD error = ERROR_SUCCESS;
  if (!start(&op)) {
    error = GetLastError();
    if (error == ERROR_IO_PENDING) {
      error = ERROR_SUCCESS;
    }
  }
  if (error == ERROR_SUCCESS && !GetOverlappedResult(handle, &op, &transferred, TRUE)) {
    error = GetLastError();
  }
  CloseHandle(op.hEvent);
  return error;
}

std::atomic<std::uint64_t> next_pipe{1};

// A security descriptor granting the current user, LocalSystem and administrators full
// access, with a low mandatory label (no-write-up), so that a low integrity process of the
// user can open the pipe for writing; null when it cannot be built (LocalFree() it).
PSECURITY_DESCRIPTOR low_integrity_descriptor() {
  HANDLE token = nullptr;
  if (OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token) == FALSE) {
    return nullptr;
  }
  DWORD size = 0;
  GetTokenInformation(token, TokenUser, nullptr, 0, &size);
  std::vector<std::uint8_t> user(size);
  const bool known =
      size != 0 && GetTokenInformation(token, TokenUser, user.data(), size, &size) != FALSE;
  CloseHandle(token);
  LPWSTR sid = nullptr;
  // NOLINTNEXTLINE(*-reinterpret-cast): the buffer holds a TOKEN_USER.
  if (!known ||
      ConvertSidToStringSidW(reinterpret_cast<TOKEN_USER*>(user.data())->User.Sid, &sid) == FALSE) {
    return nullptr;
  }
  const std::wstring sddl =
      std::wstring(L"D:P(A;;GA;;;") + sid + L")(A;;GA;;;SY)(A;;GA;;;BA)S:(ML;;NW;;;LW)";
  LocalFree(sid);
  PSECURITY_DESCRIPTOR descriptor = nullptr;
  if (ConvertStringSecurityDescriptorToSecurityDescriptorW(sddl.c_str(), SDDL_REVISION_1,
                                                           &descriptor, nullptr) == FALSE) {
    return nullptr;
  }
  return descriptor;
}

}  // namespace

// ---- IpcStream ----

IpcStream::IpcStream(IpcStream&& other) noexcept
    : handle_(std::exchange(other.handle_, -1)),
      socket_(other.socket_),
      shut_(other.shut_.load()) {}

IpcStream& IpcStream::operator=(IpcStream&& other) noexcept {
  if (this != &other) {
    close();
    handle_ = std::exchange(other.handle_, -1);
    socket_ = other.socket_;
    shut_.store(other.shut_.load());
  }
  return *this;
}

IpcStream::~IpcStream() {
  close();
}

IpcStream IpcStream::adopt(std::intptr_t handle, bool socket) noexcept {
  IpcStream stream;
  stream.handle_ = handle;
  stream.socket_ = socket;
  return stream;
}

bool IpcStream::valid() const noexcept {
  return handle_ != -1;
}

Status IpcStream::write_all(const void* data, std::size_t size) const {
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  const HANDLE handle = as_handle(handle_);
  while (size > 0) {
    if (shut_.load()) {
      return Status(StatusCode::Unavailable, "stream was shut down");
    }
    const DWORD chunk = size > (1U << 30U) ? (1U << 30U) : static_cast<DWORD>(size);
    DWORD written = 0;
    const DWORD error = overlapped(
        handle,
        [&](OVERLAPPED* op) { return WriteFile(handle, bytes, chunk, nullptr, op) != FALSE; },
        written);
    if (error != ERROR_SUCCESS) {
      return Status(StatusCode::Unavailable, os_error("WriteFile", error));
    }
    bytes += written;
    size -= written;
  }
  return {};
}

Result<std::size_t> IpcStream::read_some(void* data, std::size_t size) const {
  if (shut_.load()) {
    return Status(StatusCode::Unavailable, "stream was shut down");
  }
  const HANDLE handle = as_handle(handle_);
  const DWORD chunk = size > (1U << 30U) ? (1U << 30U) : static_cast<DWORD>(size);
  DWORD read = 0;
  DWORD error = ERROR_SUCCESS;
  if (socket_) {
    error = overlapped(
        handle, [&](OVERLAPPED* op) { return ReadFile(handle, data, chunk, nullptr, op) != FALSE; },
        read);
  } else if (!ReadFile(handle, data, chunk, &read, nullptr)) {
    error = GetLastError();
  }
  if (error == ERROR_BROKEN_PIPE || error == ERROR_PIPE_NOT_CONNECTED ||
      error == ERROR_HANDLE_EOF) {
    return std::size_t{0};
  }
  if (error != ERROR_SUCCESS) {
    return Status(StatusCode::Unavailable, os_error("ReadFile", error));
  }
  return static_cast<std::size_t>(read);
}

Result<bool> IpcStream::wait_readable(std::int64_t timeout_ns) const {
  // Anonymous pipes have no wait primitive: peek until data, end of stream or timeout.
  const ULONGLONG deadline =
      GetTickCount64() + static_cast<ULONGLONG>(timeout_ns <= 0 ? 0 : timeout_ns / 1'000'000);
  for (;;) {
    DWORD available = 0;
    if (!PeekNamedPipe(as_handle(handle_), nullptr, 0, nullptr, &available, nullptr)) {
      return true;  // broken pipe: the next read reports the end of the stream
    }
    if (available > 0) {
      return true;
    }
    if (GetTickCount64() >= deadline) {
      return false;
    }
    Sleep(10);
  }
}

Status IpcStream::read_exact(void* data, std::size_t size) const {
  auto* bytes = static_cast<std::uint8_t*>(data);
  while (size > 0) {
    FE_ASSIGN_OR_RETURN(const std::size_t n, read_some(bytes, size));
    if (n == 0) {
      return Status(StatusCode::Unavailable, "end of stream");
    }
    bytes += n;
    size -= n;
  }
  return {};
}

void IpcStream::shutdown() noexcept {
  if (handle_ != -1) {
    shut_.store(true);
    CancelIoEx(as_handle(handle_), nullptr);
    if (socket_) {
      DisconnectNamedPipe(as_handle(handle_));
    }
  }
}

void IpcStream::close() noexcept {
  if (handle_ != -1) {
    CloseHandle(as_handle(std::exchange(handle_, -1)));
  }
}

// ---- IpcListener ----

IpcListener::IpcListener(IpcListener&& other) noexcept
    : name_(std::move(other.name_)),
      directory_(std::move(other.directory_)),
      handle_(std::exchange(other.handle_, -1)) {
  other.name_.clear();
}

IpcListener& IpcListener::operator=(IpcListener&& other) noexcept {
  if (this != &other) {
    close();
    name_ = std::move(other.name_);
    directory_ = std::move(other.directory_);
    handle_ = std::exchange(other.handle_, -1);
    other.name_.clear();
  }
  return *this;
}

IpcListener::~IpcListener() {
  close();
}

Result<IpcListener> IpcListener::create(bool low_integrity_peer) {
  IpcListener listener;
  listener.name_ = "\\\\.\\pipe\\flowengine-" + std::to_string(GetCurrentProcessId()) + "-" +
                   std::to_string(next_pipe.fetch_add(1)) + "-" + std::to_string(GetTickCount64());
  // The default security descriptor grants access to the creator, LocalSystem and
  // administrators only; FILE_FLAG_FIRST_PIPE_INSTANCE refuses a squatter that created the
  // name first, PIPE_REJECT_REMOTE_CLIENTS refuses network clients.
  // A sandboxed host runs at low integrity (D13): the pipe then says so explicitly.
  SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), nullptr, FALSE};
  if (low_integrity_peer) {
    security.lpSecurityDescriptor = low_integrity_descriptor();
    if (security.lpSecurityDescriptor == nullptr) {
      return Status(StatusCode::Unavailable,
                    os_error("low integrity pipe security descriptor", GetLastError()));
    }
  }
  const HANDLE pipe =
      CreateNamedPipeW(widen(listener.name_).c_str(),
                       PIPE_ACCESS_DUPLEX | FILE_FLAG_OVERLAPPED | FILE_FLAG_FIRST_PIPE_INSTANCE,
                       PIPE_TYPE_BYTE | PIPE_READMODE_BYTE | PIPE_WAIT | PIPE_REJECT_REMOTE_CLIENTS,
                       1, kPipeBuffer, kPipeBuffer, 0, low_integrity_peer ? &security : nullptr);
  const DWORD error = GetLastError();
  LocalFree(security.lpSecurityDescriptor);
  if (pipe == INVALID_HANDLE_VALUE) {
    return Status(StatusCode::Unavailable, os_error("CreateNamedPipeW", error));
  }
  listener.handle_ = reinterpret_cast<std::intptr_t>(pipe);  // NOLINT(*-reinterpret-cast)
  return listener;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): timeout, then the peer.
Result<IpcStream> IpcListener::accept(std::int64_t timeout_ns, std::int64_t expected_pid) {
  if (handle_ == -1) {
    return Status(StatusCode::FailedPrecondition, "listener is closed");
  }
  const HANDLE pipe = as_handle(handle_);
  OVERLAPPED op{};
  op.hEvent = CreateEventW(nullptr, TRUE, FALSE, nullptr);
  if (op.hEvent == nullptr) {
    return Status(StatusCode::Unavailable, os_error("CreateEventW", GetLastError()));
  }
  DWORD error = ERROR_SUCCESS;
  if (!ConnectNamedPipe(pipe, &op)) {
    error = GetLastError();
  }
  if (error == ERROR_IO_PENDING) {
    const std::int64_t ms = timeout_ns <= 0 ? 0 : (timeout_ns + 999'999) / 1'000'000;
    const DWORD wait =
        WaitForSingleObject(op.hEvent, ms > 0x7ffffffe ? 0x7ffffffe : static_cast<DWORD>(ms));
    if (wait != WAIT_OBJECT_0) {
      CancelIoEx(pipe, &op);
      DWORD ignored = 0;
      GetOverlappedResult(pipe, &op, &ignored, TRUE);
      CloseHandle(op.hEvent);
      return Status(StatusCode::DeadlineExceeded, "no plugin host connected in time");
    }
    DWORD ignored = 0;
    error = GetOverlappedResult(pipe, &op, &ignored, FALSE) ? ERROR_SUCCESS : GetLastError();
  } else if (error == ERROR_PIPE_CONNECTED) {
    error = ERROR_SUCCESS;
  }
  CloseHandle(op.hEvent);
  if (error != ERROR_SUCCESS) {
    return Status(StatusCode::Unavailable, os_error("ConnectNamedPipe", error));
  }
  ULONG client = 0;
  if (expected_pid > 0 && GetNamedPipeClientProcessId(pipe, &client) &&
      static_cast<std::int64_t>(client) != expected_pid) {
    return Status(StatusCode::PermissionDenied, "process " + std::to_string(client) +
                                                    " connected instead of the plugin host " +
                                                    std::to_string(expected_pid));
  }
  // The connected instance becomes the stream; the listener has no pipe left.
  return IpcStream::adopt(std::exchange(handle_, -1), true);
}

void IpcListener::close() noexcept {
  if (handle_ != -1) {
    CloseHandle(as_handle(std::exchange(handle_, -1)));
  }
  name_.clear();
}

Result<IpcStream> ipc_connect(const std::string& name) {
  const std::wstring wide = widen(name);
  for (int attempt = 0; attempt < 50; ++attempt) {
    const HANDLE pipe = CreateFileW(wide.c_str(), GENERIC_READ | GENERIC_WRITE, 0, nullptr,
                                    OPEN_EXISTING, FILE_FLAG_OVERLAPPED, nullptr);
    if (pipe != INVALID_HANDLE_VALUE) {
      return IpcStream::adopt(reinterpret_cast<std::intptr_t>(pipe),  // NOLINT(*-reinterpret-cast)
                              true);
    }
    const DWORD error = GetLastError();
    if (error != ERROR_PIPE_BUSY || !WaitNamedPipeW(wide.c_str(), 100)) {
      if (error != ERROR_PIPE_BUSY) {
        return Status(StatusCode::Unavailable,
                      os_error(("CreateFileW('" + name + "')").c_str(), error));
      }
    }
  }
  return Status(StatusCode::Unavailable, "named pipe '" + name + "' stays busy");
}

}  // namespace fe::platform
