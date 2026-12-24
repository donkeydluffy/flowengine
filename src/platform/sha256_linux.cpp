// Linux and Android: the kernel crypto API through an AF_ALG "hash" socket. This is the
// platform's cryptography interface (no user-space library and no cryptography of our
// own). Kernels built without CONFIG_CRYPTO_USER_API_HASH, or sandboxes that forbid AF_ALG
// sockets, make hashing Unimplemented with the reason.
#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <utility>

#include "flowengine/status.h"

#include "platform/sha256.h"
#include <linux/if_alg.h>
#include <sys/socket.h>
#include <unistd.h>

namespace fe::platform {
namespace {

// Bytes handed to the kernel per send().
constexpr std::size_t kChunk = std::size_t{1} << 20U;

std::string errno_text(int error) {
  // Copied at once; a concurrent strerror() could only garble this diagnostic text.
  // NOLINTNEXTLINE(concurrency-mt-unsafe)
  return std::to_string(error) + " (" + std::strerror(error) + ")";
}

class FileDescriptor {
 public:
  explicit FileDescriptor(int fd) noexcept : fd_(fd) {}
  FileDescriptor(const FileDescriptor&) = delete;
  FileDescriptor& operator=(const FileDescriptor&) = delete;
  FileDescriptor(FileDescriptor&& other) noexcept : fd_(std::exchange(other.fd_, -1)) {}
  FileDescriptor& operator=(FileDescriptor&&) = delete;
  ~FileDescriptor() {
    if (fd_ >= 0) {
      ::close(fd_);
    }
  }
  int get() const noexcept { return fd_; }

 private:
  int fd_;
};

class KernelSha256 final : public Sha256 {
 public:
  KernelSha256(FileDescriptor socket, FileDescriptor operation) noexcept
      : socket_(std::move(socket)), operation_(std::move(operation)) {}

  Status update(const std::uint8_t* data, std::size_t size) override {
    while (size > 0) {
      const std::size_t piece = std::min(size, kChunk);
      // MSG_MORE: the hash continues with the next send.
      const ssize_t sent = ::send(operation_.get(), data, piece, MSG_MORE);
      if (sent < 0) {
        if (errno == EINTR) {
          continue;
        }
        return internal_error("AF_ALG send failed: " + errno_text(errno));
      }
      data += sent;
      size -= static_cast<std::size_t>(sent);
    }
    return {};
  }

  Result<Sha256Digest> finish() override {
    // An empty send without MSG_MORE finalizes the hash. Bionic declares send()'s buffer
    // nonnull, so pass a valid pointer even though no byte is read.
    const char none = 0;
    while (::send(operation_.get(), &none, 0, 0) < 0) {
      if (errno != EINTR) {
        return internal_error("AF_ALG send failed: " + errno_text(errno));
      }
    }
    Sha256Digest digest{};
    std::size_t received = 0;
    while (received < digest.size()) {
      const ssize_t n =
          ::read(operation_.get(), digest.data() + received, digest.size() - received);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n <= 0) {
        return internal_error("AF_ALG read failed: " + errno_text(n < 0 ? errno : EIO));
      }
      received += static_cast<std::size_t>(n);
    }
    return digest;
  }

 private:
  FileDescriptor socket_;
  FileDescriptor operation_;
};

Status unavailable(const char* step, int error) {
  return {StatusCode::Unimplemented,
          std::string("SHA-256 is unavailable: the kernel crypto API (AF_ALG) refused ") + step +
              ": " + errno_text(error)};
}

}  // namespace

Result<std::unique_ptr<Sha256>> Sha256::create() {
  FileDescriptor socket(::socket(AF_ALG, SOCK_SEQPACKET | SOCK_CLOEXEC, 0));
  if (socket.get() < 0) {
    return unavailable("socket()", errno);
  }
  sockaddr_alg address{};
  address.salg_family = AF_ALG;
  std::memcpy(static_cast<void*>(address.salg_type), "hash", sizeof("hash"));
  std::memcpy(static_cast<void*>(address.salg_name), "sha256", sizeof("sha256"));
  // The socket API takes the generic address type.
  if (::bind(socket.get(),
             reinterpret_cast<const sockaddr*>(&address),  // NOLINT(*-reinterpret-cast)
             sizeof(address)) != 0) {
    return unavailable("bind(hash, sha256)", errno);
  }
  FileDescriptor operation(::accept4(socket.get(), nullptr, nullptr, SOCK_CLOEXEC));
  if (operation.get() < 0) {
    return unavailable("accept()", errno);
  }
  return std::unique_ptr<Sha256>(new KernelSha256(std::move(socket), std::move(operation)));
}

}  // namespace fe::platform
