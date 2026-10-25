// POSIX: Unix domain stream sockets in a private (0700) directory.
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <string>
#include <system_error>
#include <thread>
#include <utility>

#include "flowengine/status.h"

#include "platform/ipc.h"
#include <fcntl.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <sys/un.h>
#include <unistd.h>

namespace fe::platform {
namespace {

// sockaddr_un::sun_path holds 104 (macOS) or 108 (Linux) bytes including the NUL.
constexpr std::size_t kMaxSocketPath = sizeof(sockaddr_un::sun_path) - 1;

// How long write_all() waits for a non-blocking stream to become writable before it tries
// again. shutdown() makes the next send fail; the slice bounds the wait where it does not wake.
constexpr int kWriteSliceMs = 100;

std::string os_error(const char* what, int code) {
  return std::string(what) + ": " + std::strerror(code);  // NOLINT(concurrency-mt-unsafe)
}

void set_cloexec(int fd) noexcept {
  // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg, *-signed-bitwise): the fcntl API.
  const int flags = fcntl(fd, F_GETFD);
  if (flags >= 0) {
    fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
  }
  // NOLINTEND(cppcoreguidelines-pro-type-vararg, *-signed-bitwise)
}

// A stream socket that never raises SIGPIPE (macOS: per socket; Linux: MSG_NOSIGNAL on
// every send) and is not inherited by children (they must not keep the peer's end open).
int make_socket() {
#ifdef SOCK_CLOEXEC
  const int fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);  // NOLINT(*-signed-bitwise)
#else
  const int fd = socket(AF_UNIX, SOCK_STREAM, 0);
#endif
  if (fd < 0) {
    return fd;
  }
  set_cloexec(fd);
#ifdef SO_NOSIGPIPE
  const int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  return fd;
}

bool fill_address(const std::string& path, sockaddr_un& address) {
  if (path.size() > kMaxSocketPath) {
    return false;
  }
  address = sockaddr_un{};
  address.sun_family = AF_UNIX;
  std::memcpy(&address.sun_path[0], path.data(), path.size());
  return true;
}

// Process ID of the peer of a connected socket; 0 when the platform cannot tell.
std::int64_t peer_pid(int fd) noexcept {
#ifdef __linux__
  ucred credentials{};
  socklen_t size = sizeof(credentials);
  if (getsockopt(fd, SOL_SOCKET, SO_PEERCRED, &credentials, &size) == 0) {
    return credentials.pid;
  }
#elif defined(__APPLE__)
  pid_t pid = 0;
  socklen_t size = sizeof(pid);
  if (getsockopt(fd, SOL_LOCAL, LOCAL_PEERPID, &pid, &size) == 0) {
    return pid;
  }
#else
  static_cast<void>(fd);
#endif
  return 0;
}

// A short private directory for the socket: TMPDIR on macOS can be too long for sun_path.
Result<std::string> make_private_directory() {
  std::error_code ec;
  std::string base = std::filesystem::temp_directory_path(ec).string();
  if (ec || base.size() + 32 > kMaxSocketPath) {
    base = "/tmp";
  }
  while (base.size() > 1 && base.back() == '/') {
    base.pop_back();
  }
  std::string pattern = base + "/fe-ipc-XXXXXX";
  // mkdtemp creates the directory with mode 0700.
  if (mkdtemp(pattern.data()) == nullptr) {
    return Status(StatusCode::Unavailable, os_error("mkdtemp", errno));
  }
  return pattern;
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
  return handle_ >= 0;
}

Status IpcStream::write_all(const void* data, std::size_t size) const {
  const auto* bytes = static_cast<const std::uint8_t*>(data);
  const int fd = static_cast<int>(handle_);
  while (size > 0) {
#ifdef MSG_NOSIGNAL
    const ssize_t n = socket_ ? send(fd, bytes, size, MSG_NOSIGNAL) : write(fd, bytes, size);
#else
    const ssize_t n = socket_ ? send(fd, bytes, size, 0) : write(fd, bytes, size);
#endif
    if (n < 0) {
      const int error = errno;
      if (error == EINTR) {
        continue;
      }
      // The kernel is out of buffers for now (Darwin under load), not the peer: retry shortly.
      // poll() would report the stream writable at once, so sleep instead.
      if (error == ENOBUFS) {
        std::this_thread::sleep_for(std::chrono::milliseconds(1));
        continue;
      }
      // A non-blocking stream is full: wait until the peer reads.
      if (error == EAGAIN || error == EWOULDBLOCK) {
        pollfd waiting{fd, POLLOUT, 0};
        if (poll(&waiting, 1, kWriteSliceMs) < 0 && errno != EINTR) {
          return {StatusCode::Unavailable, os_error("poll", errno)};
        }
        continue;
      }
      return {StatusCode::Unavailable, os_error("write", error)};
    }
    bytes += n;
    size -= static_cast<std::size_t>(n);
  }
  return {};
}

Result<std::size_t> IpcStream::read_some(void* data, std::size_t size) const {
  for (;;) {
    const ssize_t n = read(static_cast<int>(handle_), data, size);
    if (n >= 0) {
      return static_cast<std::size_t>(n);
    }
    if (errno != EINTR) {
      return Status(StatusCode::Unavailable, os_error("read", errno));
    }
  }
}

Result<bool> IpcStream::wait_readable(std::int64_t timeout_ns) const {
  pollfd waiting{static_cast<int>(handle_), POLLIN, 0};
  const std::int64_t ms = timeout_ns <= 0 ? 0 : (timeout_ns + 999'999) / 1'000'000;
  for (;;) {
    const int ready = poll(&waiting, 1, ms > 0x7fffffff ? 0x7fffffff : static_cast<int>(ms));
    if (ready >= 0) {
      return ready > 0;
    }
    if (errno != EINTR) {
      return Status(StatusCode::Unavailable, os_error("poll", errno));
    }
  }
}

Status IpcStream::read_exact(void* data, std::size_t size) const {
  auto* bytes = static_cast<std::uint8_t*>(data);
  while (size > 0) {
    FE_ASSIGN_OR_RETURN(const std::size_t n, read_some(bytes, size));
    if (n == 0) {
      return {StatusCode::Unavailable, "end of stream"};
    }
    bytes += n;
    size -= n;
  }
  return {};
}

// NOLINTNEXTLINE(readability-make-member-function-const): ends the stream (state on Windows).
void IpcStream::shutdown() noexcept {
  if (handle_ >= 0 && socket_) {
    ::shutdown(static_cast<int>(handle_), SHUT_RDWR);
  }
}

void IpcStream::close() noexcept {
  if (handle_ >= 0) {
    ::close(static_cast<int>(std::exchange(handle_, -1)));
  }
}

// ---- IpcListener ----

IpcListener::IpcListener(IpcListener&& other) noexcept
    : name_(std::move(other.name_)),
      directory_(std::move(other.directory_)),
      handle_(std::exchange(other.handle_, -1)) {
  other.name_.clear();
  other.directory_.clear();
}

IpcListener& IpcListener::operator=(IpcListener&& other) noexcept {
  if (this != &other) {
    close();
    name_ = std::move(other.name_);
    directory_ = std::move(other.directory_);
    handle_ = std::exchange(other.handle_, -1);
    other.name_.clear();
    other.directory_.clear();
  }
  return *this;
}

IpcListener::~IpcListener() {
  close();
}

Result<IpcListener> IpcListener::create(bool /*low_integrity_peer*/) {
  FE_ASSIGN_OR_RETURN(std::string directory, make_private_directory());
  IpcListener listener;
  listener.directory_ = directory;
  listener.name_ = directory + "/host.sock";
  sockaddr_un address{};
  if (!fill_address(listener.name_, address)) {
    return Status(StatusCode::Unavailable, "socket path '" + listener.name_ + "' is too long");
  }
  const int fd = make_socket();
  if (fd < 0) {
    return Status(StatusCode::Unavailable, os_error("socket", errno));
  }
  listener.handle_ = fd;
  // NOLINTNEXTLINE(*-reinterpret-cast): the sockets API takes a generic address.
  if (bind(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0 ||
      listen(fd, 1) != 0) {
    return Status(StatusCode::Unavailable, os_error("bind/listen", errno));
  }
  return listener;
}

// NOLINTNEXTLINE(readability-make-member-function-const, bugprone-easily-swappable-parameters)
Result<IpcStream> IpcListener::accept(std::int64_t timeout_ns, std::int64_t expected_pid) {
  if (handle_ < 0) {
    return Status(StatusCode::FailedPrecondition, "listener is closed");
  }
  pollfd waiting{static_cast<int>(handle_), POLLIN, 0};
  const std::int64_t ms = timeout_ns <= 0 ? 0 : (timeout_ns + 999'999) / 1'000'000;
  int ready = -1;
  while (ready < 0) {
    ready = poll(&waiting, 1, ms > 0x7fffffff ? 0x7fffffff : static_cast<int>(ms));
    if (ready < 0 && errno != EINTR) {
      break;
    }
  }
  if (ready < 0) {
    return Status(StatusCode::Unavailable, os_error("poll", errno));
  }
  if (ready == 0) {
    return Status(StatusCode::DeadlineExceeded, "no plugin host connected in time");
  }
  int fd = -1;
  while (fd < 0) {
#ifdef __linux__
    fd = accept4(static_cast<int>(handle_), nullptr, nullptr, SOCK_CLOEXEC);
#else
    fd = ::accept(static_cast<int>(handle_), nullptr, nullptr);
#endif
    if (fd < 0 && errno != EINTR) {
      break;
    }
  }
  if (fd < 0) {
    return Status(StatusCode::Unavailable, os_error("accept", errno));
  }
  set_cloexec(fd);
#ifdef SO_NOSIGPIPE
  const int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
  IpcStream stream = IpcStream::adopt(fd, true);
  const std::int64_t peer = peer_pid(fd);
  if (expected_pid > 0 && peer > 0 && peer != expected_pid) {
    return Status(StatusCode::PermissionDenied, "process " + std::to_string(peer) +
                                                    " connected instead of the plugin host " +
                                                    std::to_string(expected_pid));
  }
  return stream;
}

void IpcListener::close() noexcept {
  if (handle_ >= 0) {
    ::close(static_cast<int>(std::exchange(handle_, -1)));
  }
  if (!name_.empty()) {
    unlink(name_.c_str());
    name_.clear();
  }
  if (!directory_.empty()) {
    rmdir(directory_.c_str());
    directory_.clear();
  }
}

Result<IpcStream> ipc_connect(const std::string& name) {
  sockaddr_un address{};
  if (!fill_address(name, address)) {
    return Status(StatusCode::Unavailable, "socket path '" + name + "' is too long");
  }
  const int fd = make_socket();
  if (fd < 0) {
    return Status(StatusCode::Unavailable, os_error("socket", errno));
  }
  IpcStream stream = IpcStream::adopt(fd, true);
  int result = -1;
  while (result != 0) {
    // NOLINTNEXTLINE(*-reinterpret-cast): the sockets API takes a generic address.
    result = connect(fd, reinterpret_cast<const sockaddr*>(&address), sizeof(address));
    if (result != 0 && errno != EINTR) {
      break;
    }
  }
  if (result != 0) {
    return Status(StatusCode::Unavailable, os_error(("connect to '" + name + "'").c_str(), errno));
  }
  return stream;
}

}  // namespace fe::platform
