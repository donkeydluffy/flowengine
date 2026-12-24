// Buffered binary files and 64-bit seek/tell (file_stream.h).
#include "file_stream.h"

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <string>
#include <system_error>
#include <utility>
#include <vector>

#include "flowengine/status.h"

namespace fe::scanner::detail {
namespace {

constexpr std::size_t kBufferBytes = std::size_t{1} << 20U;

std::string os_reason(int error) {
  return error != 0 ? std::generic_category().message(error) : std::string("I/O error");
}

}  // namespace

int seek64(std::FILE* file, std::uint64_t offset, int whence) {
#ifdef _WIN32
  return _fseeki64(file, static_cast<__int64>(offset), whence);
#else
  return fseeko(file, static_cast<off_t>(offset), whence);
#endif
}

std::int64_t tell64(std::FILE* file) {
#ifdef _WIN32
  return _ftelli64(file);
#else
  return static_cast<std::int64_t>(ftello(file));
#endif
}

void remove_quietly(const std::string& path) noexcept {
  if (!path.empty()) {
    static_cast<void>(std::remove(path.c_str()));
  }
}

std::uint64_t free_disk_bytes(const std::string& path) {
  std::error_code error;
  std::filesystem::path p(path);
  if (!std::filesystem::is_directory(p, error)) {
    p = p.parent_path();
  }
  if (p.empty()) {
    p = ".";
  }
  const std::filesystem::space_info info = std::filesystem::space(p, error);
  return error ? 0 : static_cast<std::uint64_t>(info.available);
}

Status check_free_disk(const std::string& path, std::uint64_t needed, const std::string& what) {
  const std::uint64_t free = free_disk_bytes(path);
  if (free != 0 && free < needed) {
    return failed_precondition_error(what + " needs " + std::to_string(needed) +
                                     " bytes of disk next to '" + path + "', " +
                                     std::to_string(free) + " are free");
  }
  return {};
}

// ---- OutFile ----

OutFile::~OutFile() {
  if (file_ != nullptr) {
    std::fclose(file_);
  }
}

Status OutFile::open(const std::string& path) {
  if (file_ != nullptr) {
    std::fclose(file_);
  }
  path_ = path;
  bytes_ = 0;
  status_ = {};
  errno = 0;
  file_ = std::fopen(path.c_str(), "wb");
  if (file_ == nullptr) {
    return {StatusCode::Unavailable, "cannot create '" + path + "': " + os_reason(errno)};
  }
  std::setvbuf(file_, nullptr, _IOFBF, kBufferBytes);
  return {};
}

void OutFile::fail(const std::string& what) {
  if (status_.ok()) {
    status_ = {StatusCode::Unavailable, "cannot " + what + " '" + path_ + "' (" +
                                            std::to_string(bytes_) +
                                            " bytes written): " + os_reason(errno)};
  }
}

void OutFile::write(const void* data, std::size_t size) {
  if (file_ == nullptr || !status_.ok() || size == 0) {
    return;
  }
  errno = 0;
  if (std::fwrite(data, 1, size, file_) != size) {
    fail("write");
    return;
  }
  bytes_ += size;
}

void OutFile::patch(std::uint64_t offset, const void* data, std::size_t size) {
  if (file_ == nullptr || !status_.ok()) {
    return;
  }
  errno = 0;
  if (seek64(file_, offset, SEEK_SET) != 0 || std::fwrite(data, 1, size, file_) != size ||
      seek64(file_, 0, SEEK_END) != 0) {
    fail("patch");
  }
}

void OutFile::append_file(const std::string& from) {
  if (file_ == nullptr || !status_.ok()) {
    return;
  }
  std::FILE* in = std::fopen(from.c_str(), "rb");
  if (in == nullptr) {
    fail("append '" + from + "' to");
    return;
  }
  std::vector<char> buffer(kBufferBytes);
  for (;;) {
    const std::size_t n = std::fread(buffer.data(), 1, buffer.size(), in);
    write(buffer.data(), n);
    if (n < buffer.size() || !status_.ok()) {
      break;
    }
  }
  if (std::ferror(in) != 0) {
    fail("read '" + from + "' for");
  }
  std::fclose(in);
}

Status OutFile::close() {
  if (file_ == nullptr) {
    return status_;
  }
  errno = 0;
  if (std::fflush(file_) != 0) {
    fail("flush");
  }
  errno = 0;
  if (std::fclose(file_) != 0) {
    fail("close");
  }
  file_ = nullptr;
  return status_;
}

// ---- InFile ----

InFile::InFile(InFile&& other) noexcept
    : file_(std::exchange(other.file_, nullptr)),
      path_(std::move(other.path_)),
      size_(other.size_),
      position_(other.position_) {}

InFile& InFile::operator=(InFile&& other) noexcept {
  if (this != &other) {
    if (file_ != nullptr) {
      std::fclose(file_);
    }
    file_ = std::exchange(other.file_, nullptr);
    path_ = std::move(other.path_);
    size_ = other.size_;
    position_ = other.position_;
  }
  return *this;
}

InFile::~InFile() {
  if (file_ != nullptr) {
    std::fclose(file_);
  }
}

Status InFile::open(const std::string& path) {
  if (file_ != nullptr) {
    static_cast<void>(std::fclose(file_));
    file_ = nullptr;
  }
  path_ = path;
  errno = 0;
  file_ = std::fopen(path.c_str(), "rb");
  if (file_ == nullptr) {
    return {StatusCode::NotFound, "cannot open '" + path + "': " + os_reason(errno)};
  }
  std::setvbuf(file_, nullptr, _IOFBF, kBufferBytes);
  if (seek64(file_, 0, SEEK_END) != 0 || tell64(file_) < 0) {
    return {StatusCode::DataLoss, "cannot size '" + path + "'"};
  }
  size_ = static_cast<std::uint64_t>(tell64(file_));
  position_ = size_;
  return {};
}

Status InFile::read_at(std::uint64_t offset, void* out, std::size_t size) {
  if (file_ == nullptr) {
    return failed_precondition_error("read of a closed file");
  }
  if (offset != position_ && seek64(file_, offset, SEEK_SET) != 0) {
    position_ = size_ + 1;
    return {StatusCode::DataLoss,
            "cannot seek to " + std::to_string(offset) + " in '" + path_ + "'"};
  }
  if (std::fread(out, 1, size, file_) != size) {
    position_ = size_ + 1;
    return {StatusCode::DataLoss, "cannot read " + std::to_string(size) + " bytes at " +
                                      std::to_string(offset) + " of '" + path_ + "' (size " +
                                      std::to_string(size_) + ")"};
  }
  position_ = offset + size;
  return {};
}

}  // namespace fe::scanner::detail
