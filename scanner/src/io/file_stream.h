// Buffered binary files for the out-of-core Finalize (scratch clouds, streamed PLY files) and
// 64-bit seek/tell. Every error names the file and the OS reason (e.g. "No space left on
// device"). Internal to fe_scanner.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>

#include "flowengine/status.h"

namespace fe::scanner::detail {

// 64-bit seek and tell (files outgrow a 32-bit long on Windows).
int seek64(std::FILE* file, std::uint64_t offset, int whence);
std::int64_t tell64(std::FILE* file);

// Removes `path` if it exists; errors are ignored (scratch cleanup).
void remove_quietly(const std::string& path) noexcept;

// Bytes free on the file system holding `path` (a file or directory); 0 when unknown.
std::uint64_t free_disk_bytes(const std::string& path);

// FailedPrecondition when the file system of `path` has less than `needed` bytes free
// (`what` names the data in the message); OK when the free space is unknown.
Status check_free_disk(const std::string& path, std::uint64_t needed, const std::string& what);

// Sequential writer with a large buffer; the first error sticks and is returned by close().
class OutFile {
 public:
  OutFile() = default;
  OutFile(const OutFile&) = delete;
  OutFile& operator=(const OutFile&) = delete;
  OutFile(OutFile&&) = delete;
  OutFile& operator=(OutFile&&) = delete;
  ~OutFile();

  // Creates (truncates) `path`.
  Status open(const std::string& path);
  void write(const void* data, std::size_t size);
  // Overwrites `size` bytes at `offset` (before close()), then continues at the end.
  void patch(std::uint64_t offset, const void* data, std::size_t size);
  // Appends the whole content of file `from`.
  void append_file(const std::string& from);
  // Flushes and closes; the first error of any call since open().
  Status close();

  bool is_open() const noexcept { return file_ != nullptr; }
  // The first error so far (OK when none): writers return it so that a full disk stops a
  // stage at once.
  const Status& status() const noexcept { return status_; }
  std::uint64_t bytes() const noexcept { return bytes_; }
  const std::string& path() const noexcept { return path_; }

 private:
  void fail(const std::string& what);

  std::FILE* file_ = nullptr;
  std::string path_;
  std::uint64_t bytes_ = 0;
  Status status_;
};

// Reader with a large buffer and positioned reads.
class InFile {
 public:
  InFile() = default;
  InFile(const InFile&) = delete;
  InFile& operator=(const InFile&) = delete;
  InFile(InFile&& other) noexcept;
  InFile& operator=(InFile&& other) noexcept;
  ~InFile();

  Status open(const std::string& path);
  std::uint64_t size() const noexcept { return size_; }
  // Reads exactly `size` bytes at `offset` (DataLoss otherwise).
  Status read_at(std::uint64_t offset, void* out, std::size_t size);

 private:
  std::FILE* file_ = nullptr;
  std::string path_;
  std::uint64_t size_ = 0;
  // Where the next read starts without a seek.
  std::uint64_t position_ = 0;
};

}  // namespace fe::scanner::detail
