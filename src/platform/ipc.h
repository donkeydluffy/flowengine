// Platform-local byte streams between an engine and its plugin host processes (B8,
// FR-IPC-001): a Unix domain socket in a private directory (POSIX) or a local-only named pipe
// (Windows), the local transports of platform/transport.h. The only place that calls the OS
// socket and pipe APIs for them; used by the process plugin module (src/process_plugin/).
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <string>

#include "flowengine/status.h"

#include "platform/transport.h"

namespace fe::platform {

// One connected stream (also the read end of a child's output pipe). Move-only. One thread
// may read while another writes; shutdown() may be called from any thread.
class IpcStream final : public Transport {
 public:
  IpcStream() noexcept = default;
  IpcStream(const IpcStream&) = delete;
  IpcStream& operator=(const IpcStream&) = delete;
  IpcStream(IpcStream&& other) noexcept;
  IpcStream& operator=(IpcStream&& other) noexcept;
  ~IpcStream() override;

  // The kind of the streams IpcListener and ipc_connect() make.
  TransportKind kind() const noexcept override {
#ifdef _WIN32
    return TransportKind::NamedPipe;
#else
    return TransportKind::UnixSocket;
#endif
  }
  bool valid() const noexcept;
  // Writes all `size` bytes. Unavailable when the peer is gone or after shutdown().
  Status write_all(const void* data, std::size_t size) const override;
  // Reads exactly `size` bytes. Unavailable at end of stream (the peer closed it), on an
  // error or after shutdown().
  Status read_exact(void* data, std::size_t size) const override;
  // Reads what is available, up to `size` bytes, waiting for at least one; 0 at end of
  // stream. Unavailable on an error or after shutdown().
  Result<std::size_t> read_some(void* data, std::size_t size) const;
  // Waits up to `timeout_ns` until a read would not block (data or end of stream): true
  // then, false on timeout. For the readers of a child's output pipes, which must be able to
  // stop while another process (one the child started) still holds the pipe open.
  Result<bool> wait_readable(std::int64_t timeout_ns) const;
  // Wakes blocked reads and writes and makes later ones fail; the handle stays open until
  // close() so no other thread can see it reused.
  void shutdown() noexcept override;
  void close() noexcept;

  // Wraps an OS handle (file descriptor or HANDLE) the stream then owns. `socket` selects
  // socket calls on POSIX.
  static IpcStream adopt(std::intptr_t handle, bool socket) noexcept;

 private:
  std::intptr_t handle_ = -1;
  bool socket_ = false;
  // Windows: set by shutdown() (overlapped I/O is cancelled, the handle kept open); read by
  // other threads.
  std::atomic<bool> shut_{false};
};

// A private endpoint one plugin host connects to. The listener removes its endpoint (socket
// file and directory) when destroyed.
class IpcListener {
 public:
  IpcListener() noexcept = default;
  IpcListener(const IpcListener&) = delete;
  IpcListener& operator=(const IpcListener&) = delete;
  IpcListener(IpcListener&& other) noexcept;
  IpcListener& operator=(IpcListener&& other) noexcept;
  ~IpcListener();

  // A new endpoint only the current user can connect to: a socket in a fresh 0700 directory
  // under the temporary directory, or a named pipe that refuses remote clients and second
  // instances. Unavailable with the OS error when it cannot be created. Windows: with
  // `low_integrity_peer`, the pipe carries a low mandatory label, so that a plugin host
  // sandboxed at low integrity can write to it (POSIX: ignored).
  static Result<IpcListener> create(bool low_integrity_peer = false);

  // What the plugin host passes to ipc_connect().
  const std::string& name() const noexcept { return name_; }
  // Waits up to `timeout_ns` for one connection. When `expected_pid` > 0 and the platform can
  // tell the peer's process ID (SO_PEERCRED, LOCAL_PEERPID, GetNamedPipeClientProcessId), a
  // connection from another process is refused with PermissionDenied. DeadlineExceeded when
  // nobody connected in time.
  Result<IpcStream> accept(std::int64_t timeout_ns, std::int64_t expected_pid);
  void close() noexcept;

 private:
  std::string name_;
  std::string directory_;
  std::intptr_t handle_ = -1;
};

// Connects to an endpoint made by IpcListener::create(). Unavailable when it cannot.
Result<IpcStream> ipc_connect(const std::string& name);

}  // namespace fe::platform
