// POSIX: non-blocking BSD sockets waited on with poll().
#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <thread>
#include <utility>

#include "flowengine/status.h"

#include "platform/socket.h"
#include <arpa/inet.h>
#include <fcntl.h>
#include <netdb.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/types.h>
#include <unistd.h>

namespace fe::platform {
namespace {

std::string os_error(const char* what, int code) {
  return std::string(what) + ": " + std::strerror(code);  // NOLINT(concurrency-mt-unsafe)
}

// NOLINTBEGIN(cppcoreguidelines-pro-type-vararg, *-signed-bitwise): the fcntl API.
void configure(int fd) noexcept {
  const int fd_flags = fcntl(fd, F_GETFD);
  if (fd_flags >= 0) {
    fcntl(fd, F_SETFD, fd_flags | FD_CLOEXEC);
  }
  const int flags = fcntl(fd, F_GETFL);
  if (flags >= 0) {
    fcntl(fd, F_SETFL, flags | O_NONBLOCK);
  }
#ifdef SO_NOSIGPIPE
  const int one = 1;
  setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &one, sizeof(one));
#endif
}
// NOLINTEND(cppcoreguidelines-pro-type-vararg, *-signed-bitwise)

#ifdef MSG_NOSIGNAL
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

int timeout_ms(std::int64_t timeout_ns) noexcept {
  constexpr std::int64_t kNsPerMs = 1'000'000;
  constexpr std::int64_t kMaxMs = 1'000'000'000;
  if (timeout_ns <= 0) {
    return 0;
  }
  return static_cast<int>(std::min((timeout_ns + kNsPerMs - 1) / kNsPerMs, kMaxMs));
}

// Waits for `events` on `fd`: true when ready (or in error, which the next call reports).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): descriptor, events, then a timeout.
Result<bool> wait_for(int fd, short events, std::int64_t timeout_ns) {
  pollfd entry{fd, events, 0};
  for (;;) {
    const int ready = poll(&entry, 1, timeout_ms(timeout_ns));
    if (ready >= 0) {
      return ready > 0;
    }
    if (errno != EINTR) {
      return Status(StatusCode::Unavailable, os_error("poll", errno));
    }
  }
}

// NOLINTBEGIN(cppcoreguidelines-pro-type-reinterpret-cast): the sockaddr API.
std::string address_text(const sockaddr_storage& address) {
  std::array<char, NI_MAXHOST> host{};
  std::array<char, NI_MAXSERV> port{};
  // NOLINTNEXTLINE(*-signed-bitwise): flag constants of the getnameinfo API.
  if (getnameinfo(reinterpret_cast<const sockaddr*>(&address), sizeof(address), host.data(),
                  host.size(), port.data(), port.size(), NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
    return "unknown";
  }
  return address.ss_family == AF_INET6
             ? "[" + std::string(host.data()) + "]:" + std::string(port.data())
             : std::string(host.data()) + ":" + std::string(port.data());
}

std::uint16_t port_of(const sockaddr_storage& address) {
  return address.ss_family == AF_INET6
             ? ntohs(reinterpret_cast<const sockaddr_in6*>(&address)->sin6_port)
             : ntohs(reinterpret_cast<const sockaddr_in*>(&address)->sin_port);
}

sockaddr* as_address(sockaddr_storage& address) {
  return reinterpret_cast<sockaddr*>(&address);
}
// NOLINTEND(cppcoreguidelines-pro-type-reinterpret-cast)

struct AddressList {
  addrinfo* head = nullptr;
  AddressList() = default;
  AddressList(const AddressList&) = delete;
  AddressList& operator=(const AddressList&) = delete;
  AddressList(AddressList&&) = delete;
  AddressList& operator=(AddressList&&) = delete;
  ~AddressList() {
    if (head != nullptr) {
      freeaddrinfo(head);
    }
  }
};

Status resolve(const std::string& host, std::uint16_t port, bool passive, AddressList& list) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;
  // NOLINTNEXTLINE(*-signed-bitwise): flag constants of the getaddrinfo API.
  hints.ai_flags = AI_NUMERICSERV | (passive ? AI_PASSIVE : 0);
  const std::string service = std::to_string(port);
  const int error = getaddrinfo(host.c_str(), service.c_str(), &hints, &list.head);
  if (error != 0 || list.head == nullptr) {
    return invalid_argument_error("cannot resolve '" + host + "': " + gai_strerror(error));
  }
  return {};
}

}  // namespace

Status init_sockets() {
  return {};
}

// ---- TcpStream ----

TcpStream::TcpStream(TcpStream&& other) noexcept
    : handle_(std::exchange(other.handle_, kInvalid)), peer_(std::move(other.peer_)) {}

TcpStream& TcpStream::operator=(TcpStream&& other) noexcept {
  if (this != &other) {
    if (handle_ != kInvalid) {
      ::close(static_cast<int>(handle_));
    }
    handle_ = std::exchange(other.handle_, kInvalid);
    peer_ = std::move(other.peer_);
  }
  return *this;
}

TcpStream::~TcpStream() {
  if (handle_ != kInvalid) {
    ::close(static_cast<int>(handle_));
  }
}

TcpStream TcpStream::adopt(std::intptr_t handle, std::string peer) noexcept {
  TcpStream stream;
  stream.handle_ = handle;
  stream.peer_ = std::move(peer);
  return stream;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): buffer, size, then a timeout.
Result<std::size_t> TcpStream::read_some(void* data, std::size_t size,
                                         std::int64_t timeout_ns) const {
  const int fd = static_cast<int>(handle_);
  for (;;) {
    const ssize_t got = ::recv(fd, data, size, 0);
    if (got >= 0) {
      return static_cast<std::size_t>(got);
    }
    if (errno == EINTR) {
      continue;
    }
    if (errno != EAGAIN && errno != EWOULDBLOCK) {
      return Status(StatusCode::Unavailable, os_error("recv", errno));
    }
    FE_ASSIGN_OR_RETURN(const bool ready, wait_for(fd, POLLIN, timeout_ns));
    if (!ready) {
      return Status(StatusCode::DeadlineExceeded, "no data before the timeout");
    }
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): buffer, size, then a timeout.
Result<std::size_t> TcpStream::write_some(const void* data, std::size_t size,
                                          std::int64_t timeout_ns) const {
  const int fd = static_cast<int>(handle_);
  const auto began = std::chrono::steady_clock::now();
  for (;;) {
    const ssize_t sent = ::send(fd, data, size, kSendFlags);
    if (sent > 0 || (sent == 0 && size == 0)) {
      return static_cast<std::size_t>(sent);
    }
    if (sent < 0 && errno == EINTR) {
      continue;
    }
    // The kernel is out of network buffers for now (Darwin under load), not the connection:
    // retry shortly. poll() would report the socket writable at once, so sleep instead.
    if (sent < 0 && errno == ENOBUFS) {
      if (std::chrono::steady_clock::now() - began >= std::chrono::nanoseconds(timeout_ns)) {
        return Status(StatusCode::DeadlineExceeded, os_error("send", ENOBUFS));
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    }
    if (sent < 0 && errno != EAGAIN && errno != EWOULDBLOCK) {
      return Status(StatusCode::Unavailable, os_error("send", errno));
    }
    FE_ASSIGN_OR_RETURN(const bool ready, wait_for(fd, POLLOUT, timeout_ns));
    if (!ready) {
      return Status(StatusCode::DeadlineExceeded, "the peer did not read before the timeout");
    }
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): buffer, size, then a timeout.
Status TcpStream::write_all(const void* data, std::size_t size, std::int64_t timeout_ns) const {
  const auto* bytes = static_cast<const char*>(data);
  while (size > 0) {
    FE_ASSIGN_OR_RETURN(const std::size_t sent, write_some(bytes, size, timeout_ns));
    bytes += sent;
    size -= sent;
  }
  return {};
}

void TcpStream::shutdown() const noexcept {
  if (handle_ != kInvalid) {
    ::shutdown(static_cast<int>(handle_), SHUT_RDWR);
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): host, port, then a timeout.
Result<TcpStream> TcpStream::connect(const std::string& host, std::uint16_t port,
                                     std::int64_t timeout_ns) {
  AddressList list;
  FE_RETURN_IF_ERROR(resolve(host, port, false, list));
  Status last = Status(StatusCode::Unavailable, "no address for '" + host + "'");
  for (const addrinfo* entry = list.head; entry != nullptr; entry = entry->ai_next) {
    const int fd = ::socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
    if (fd < 0) {
      last = Status(StatusCode::Unavailable, os_error("socket", errno));
      continue;
    }
    configure(fd);
    // Frames go out in several writes (header, head, payload chunks): no Nagle delay.
    const int one = 1;
    setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
    TcpStream stream = adopt(fd, host + ":" + std::to_string(port));
    if (::connect(fd, entry->ai_addr, entry->ai_addrlen) != 0 && errno != EINPROGRESS) {
      last = Status(StatusCode::Unavailable, os_error("connect", errno));
      continue;
    }
    FE_ASSIGN_OR_RETURN(const bool ready, wait_for(fd, POLLOUT, timeout_ns));
    int error = ready ? 0 : ETIMEDOUT;
    socklen_t length = sizeof(error);
    if (ready && getsockopt(fd, SOL_SOCKET, SO_ERROR, &error, &length) != 0) {
      error = errno;
    }
    if (error == 0) {
      return stream;
    }
    last = Status(StatusCode::Unavailable, os_error("connect", error));
  }
  return last;
}

// ---- TcpListener ----

TcpListener::TcpListener(TcpListener&& other) noexcept
    : handle_(std::exchange(other.handle_, kInvalid)), port_(other.port_) {}

TcpListener& TcpListener::operator=(TcpListener&& other) noexcept {
  if (this != &other) {
    close();
    handle_ = std::exchange(other.handle_, kInvalid);
    port_ = other.port_;
  }
  return *this;
}

TcpListener::~TcpListener() {
  close();
}

void TcpListener::close() noexcept {
  if (handle_ != kInvalid) {
    ::close(static_cast<int>(std::exchange(handle_, kInvalid)));
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): host, port, then the backlog.
Result<TcpListener> TcpListener::listen(const std::string& host, std::uint16_t port, int backlog) {
  AddressList list;
  FE_RETURN_IF_ERROR(resolve(host, port, true, list));
  Status last = Status(StatusCode::Unavailable, "no address for '" + host + "'");
  for (const addrinfo* entry = list.head; entry != nullptr; entry = entry->ai_next) {
    const int fd = ::socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
    if (fd < 0) {
      last = Status(StatusCode::Unavailable, os_error("socket", errno));
      continue;
    }
    TcpListener listener;
    listener.handle_ = fd;
    configure(fd);
    const int one = 1;
    setsockopt(fd, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));
    if (::bind(fd, entry->ai_addr, entry->ai_addrlen) != 0 || ::listen(fd, backlog) != 0) {
      last = Status(
          StatusCode::Unavailable,
          os_error(("cannot listen on " + host + ":" + std::to_string(port)).c_str(), errno));
      continue;
    }
    sockaddr_storage bound{};
    socklen_t length = sizeof(bound);
    if (getsockname(fd, as_address(bound), &length) == 0) {
      listener.port_ = port_of(bound);
    }
    return listener;
  }
  return last;
}

Result<TcpStream> TcpListener::accept(std::int64_t timeout_ns) const {
  const int fd = static_cast<int>(handle_);
  FE_ASSIGN_OR_RETURN(const bool ready, wait_for(fd, POLLIN, timeout_ns));
  if (!ready) {
    return Status(StatusCode::DeadlineExceeded, "no connection before the timeout");
  }
  sockaddr_storage address{};
  socklen_t length = sizeof(address);
  const int client = ::accept(fd, as_address(address), &length);
  if (client < 0) {
    // The peer may have given up between poll() and accept().
    return errno == EAGAIN || errno == EWOULDBLOCK || errno == ECONNABORTED || errno == EINTR
               ? Status(StatusCode::DeadlineExceeded, "the connection went away")
               : Status(StatusCode::Unavailable, os_error("accept", errno));
  }
  configure(client);
  const int one = 1;
  setsockopt(client, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));
  return TcpStream::adopt(client, address_text(address));
}

}  // namespace fe::platform
