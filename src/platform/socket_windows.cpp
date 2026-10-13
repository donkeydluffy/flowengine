// Windows: non-blocking Winsock sockets waited on with WSAPoll().
#ifndef NOMINMAX
#define NOMINMAX
#endif
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <utility>

#include "flowengine/status.h"

#include "platform/socket.h"
// winsock2.h before windows.h (which it includes).
#include <winsock2.h>
#include <ws2tcpip.h>

namespace fe::platform {
namespace {

std::string wsa_error(const char* what, int code) {
  return std::string(what) + ": Winsock error " + std::to_string(code);
}

SOCKET as_socket(std::intptr_t handle) noexcept {
  return static_cast<SOCKET>(handle);
}

void make_non_blocking(SOCKET socket) noexcept {
  u_long one = 1;
  ioctlsocket(socket, FIONBIO, &one);
  SetHandleInformation(reinterpret_cast<HANDLE>(socket), HANDLE_FLAG_INHERIT, 0);
}

int timeout_ms(std::int64_t timeout_ns) noexcept {
  constexpr std::int64_t kNsPerMs = 1'000'000;
  constexpr std::int64_t kMaxMs = 1'000'000'000;
  if (timeout_ns <= 0) {
    return 0;
  }
  return static_cast<int>(std::min((timeout_ns + kNsPerMs - 1) / kNsPerMs, kMaxMs));
}

Result<bool> wait_for(SOCKET socket, SHORT events, std::int64_t timeout_ns) {
  WSAPOLLFD entry{socket, events, 0};
  const int ready = WSAPoll(&entry, 1, timeout_ms(timeout_ns));
  if (ready == SOCKET_ERROR) {
    return Status(StatusCode::Unavailable, wsa_error("WSAPoll", WSAGetLastError()));
  }
  return ready > 0;
}

std::string address_text(const sockaddr_storage& address) {
  char host[NI_MAXHOST] = {};
  char port[NI_MAXSERV] = {};
  if (getnameinfo(reinterpret_cast<const sockaddr*>(&address),
                  static_cast<socklen_t>(sizeof(address)), host, static_cast<DWORD>(sizeof(host)),
                  port, static_cast<DWORD>(sizeof(port)), NI_NUMERICHOST | NI_NUMERICSERV) != 0) {
    return "unknown";
  }
  return address.ss_family == AF_INET6 ? "[" + std::string(host) + "]:" + port
                                       : std::string(host) + ":" + port;
}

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
  hints.ai_flags = AI_NUMERICSERV | (passive ? AI_PASSIVE : 0);
  const std::string service = std::to_string(port);
  const int error = getaddrinfo(host.c_str(), service.c_str(), &hints, &list.head);
  if (error != 0 || list.head == nullptr) {
    return invalid_argument_error("cannot resolve '" + host + "': Winsock error " +
                                  std::to_string(error));
  }
  return {};
}

}  // namespace

Status init_sockets() {
  static std::once_flag once;
  static int result = 0;
  std::call_once(once, [] {
    WSADATA data{};
    result = WSAStartup(MAKEWORD(2, 2), &data);
  });
  return result == 0 ? Status() : Status(StatusCode::Unavailable, wsa_error("WSAStartup", result));
}

// ---- TcpStream ----

TcpStream::TcpStream(TcpStream&& other) noexcept
    : handle_(std::exchange(other.handle_, kInvalid)), peer_(std::move(other.peer_)) {}

TcpStream& TcpStream::operator=(TcpStream&& other) noexcept {
  if (this != &other) {
    if (handle_ != kInvalid) {
      closesocket(as_socket(handle_));
    }
    handle_ = std::exchange(other.handle_, kInvalid);
    peer_ = std::move(other.peer_);
  }
  return *this;
}

TcpStream::~TcpStream() {
  if (handle_ != kInvalid) {
    closesocket(as_socket(handle_));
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
  const SOCKET socket = as_socket(handle_);
  const int chunk = static_cast<int>(std::min<std::size_t>(size, 1U << 30U));
  for (;;) {
    const int got = ::recv(socket, static_cast<char*>(data), chunk, 0);
    if (got >= 0) {
      return static_cast<std::size_t>(got);
    }
    const int error = WSAGetLastError();
    if (error != WSAEWOULDBLOCK) {
      return Status(StatusCode::Unavailable, wsa_error("recv", error));
    }
    FE_ASSIGN_OR_RETURN(const bool ready, wait_for(socket, POLLRDNORM, timeout_ns));
    if (!ready) {
      return Status(StatusCode::DeadlineExceeded, "no data before the timeout");
    }
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): buffer, size, then a timeout.
Result<std::size_t> TcpStream::write_some(const void* data, std::size_t size,
                                          std::int64_t timeout_ns) const {
  const SOCKET socket = as_socket(handle_);
  const int chunk = static_cast<int>(std::min<std::size_t>(size, 1U << 30U));
  const auto began = std::chrono::steady_clock::now();
  for (;;) {
    const int sent = ::send(socket, static_cast<const char*>(data), chunk, 0);
    if (sent > 0 || (sent == 0 && chunk == 0)) {
      return static_cast<std::size_t>(sent);
    }
    const int error = WSAGetLastError();
    // Windows is out of buffer space for now (under load), not the connection: retry shortly.
    // WSAPoll() would report the socket writable at once, so sleep instead.
    if (sent == SOCKET_ERROR && error == WSAENOBUFS) {
      if (std::chrono::steady_clock::now() - began >= std::chrono::nanoseconds(timeout_ns)) {
        return Status(StatusCode::DeadlineExceeded, wsa_error("send", WSAENOBUFS));
      }
      std::this_thread::sleep_for(std::chrono::milliseconds(1));
      continue;
    }
    if (sent == SOCKET_ERROR && error != WSAEWOULDBLOCK) {
      return Status(StatusCode::Unavailable, wsa_error("send", error));
    }
    FE_ASSIGN_OR_RETURN(const bool ready, wait_for(socket, POLLWRNORM, timeout_ns));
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
    ::shutdown(as_socket(handle_), SD_BOTH);
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): host, port, then a timeout.
Result<TcpStream> TcpStream::connect(const std::string& host, std::uint16_t port,
                                     std::int64_t timeout_ns) {
  FE_RETURN_IF_ERROR(init_sockets());
  AddressList list;
  FE_RETURN_IF_ERROR(resolve(host, port, false, list));
  Status last = Status(StatusCode::Unavailable, "no address for '" + host + "'");
  for (const addrinfo* entry = list.head; entry != nullptr; entry = entry->ai_next) {
    const SOCKET socket = ::socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
    if (socket == INVALID_SOCKET) {
      last = Status(StatusCode::Unavailable, wsa_error("socket", WSAGetLastError()));
      continue;
    }
    make_non_blocking(socket);
    // Frames go out in several writes (header, head, payload chunks): no Nagle delay.
    const BOOL one = TRUE;
    setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one),
               static_cast<int>(sizeof(one)));
    TcpStream stream = adopt(static_cast<std::intptr_t>(socket), host + ":" + std::to_string(port));
    if (::connect(socket, entry->ai_addr, static_cast<int>(entry->ai_addrlen)) == SOCKET_ERROR &&
        WSAGetLastError() != WSAEWOULDBLOCK) {
      last = Status(StatusCode::Unavailable, wsa_error("connect", WSAGetLastError()));
      continue;
    }
    FE_ASSIGN_OR_RETURN(const bool ready, wait_for(socket, POLLWRNORM, timeout_ns));
    int error = ready ? 0 : WSAETIMEDOUT;
    int length = static_cast<int>(sizeof(error));
    if (ready &&
        getsockopt(socket, SOL_SOCKET, SO_ERROR, reinterpret_cast<char*>(&error), &length) != 0) {
      error = WSAGetLastError();
    }
    if (error == 0) {
      return stream;
    }
    last = Status(StatusCode::Unavailable, wsa_error("connect", error));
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
    closesocket(as_socket(std::exchange(handle_, kInvalid)));
  }
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): host, port, then the backlog.
Result<TcpListener> TcpListener::listen(const std::string& host, std::uint16_t port, int backlog) {
  FE_RETURN_IF_ERROR(init_sockets());
  AddressList list;
  FE_RETURN_IF_ERROR(resolve(host, port, true, list));
  Status last = Status(StatusCode::Unavailable, "no address for '" + host + "'");
  for (const addrinfo* entry = list.head; entry != nullptr; entry = entry->ai_next) {
    const SOCKET socket = ::socket(entry->ai_family, entry->ai_socktype, entry->ai_protocol);
    if (socket == INVALID_SOCKET) {
      last = Status(StatusCode::Unavailable, wsa_error("socket", WSAGetLastError()));
      continue;
    }
    TcpListener listener;
    listener.handle_ = static_cast<std::intptr_t>(socket);
    make_non_blocking(socket);
    // Refuses a second listener on the same port (Windows' SO_REUSEADDR would allow it).
    const BOOL one = TRUE;
    setsockopt(socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE, reinterpret_cast<const char*>(&one),
               static_cast<int>(sizeof(one)));
    if (::bind(socket, entry->ai_addr, static_cast<int>(entry->ai_addrlen)) == SOCKET_ERROR ||
        ::listen(socket, backlog) == SOCKET_ERROR) {
      last = Status(StatusCode::Unavailable,
                    wsa_error(("cannot listen on " + host + ":" + std::to_string(port)).c_str(),
                              WSAGetLastError()));
      continue;
    }
    sockaddr_storage bound{};
    int length = static_cast<int>(sizeof(bound));
    if (getsockname(socket, reinterpret_cast<sockaddr*>(&bound), &length) == 0) {
      listener.port_ = bound.ss_family == AF_INET6
                           ? ntohs(reinterpret_cast<const sockaddr_in6*>(&bound)->sin6_port)
                           : ntohs(reinterpret_cast<const sockaddr_in*>(&bound)->sin_port);
    }
    return listener;
  }
  return last;
}

Result<TcpStream> TcpListener::accept(std::int64_t timeout_ns) const {
  const SOCKET socket = as_socket(handle_);
  FE_ASSIGN_OR_RETURN(const bool ready, wait_for(socket, POLLRDNORM, timeout_ns));
  if (!ready) {
    return Status(StatusCode::DeadlineExceeded, "no connection before the timeout");
  }
  sockaddr_storage address{};
  int length = static_cast<int>(sizeof(address));
  const SOCKET client = ::accept(socket, reinterpret_cast<sockaddr*>(&address), &length);
  if (client == INVALID_SOCKET) {
    const int error = WSAGetLastError();
    return error == WSAEWOULDBLOCK || error == WSAECONNRESET
               ? Status(StatusCode::DeadlineExceeded, "the connection went away")
               : Status(StatusCode::Unavailable, wsa_error("accept", error));
  }
  make_non_blocking(client);
  const BOOL one = TRUE;
  setsockopt(client, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&one),
             static_cast<int>(sizeof(one)));
  return TcpStream::adopt(static_cast<std::intptr_t>(client), address_text(address));
}

}  // namespace fe::platform
