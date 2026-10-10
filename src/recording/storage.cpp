// Local-file RecordingStorage.
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <system_error>
#include <utility>

#include "flowengine/recording/recording.h"
#include "flowengine/status.h"

namespace fe::recording {
namespace {

Status io_error(const std::string& what, const std::string& path, int error) {
  const std::string message = what + " '" + path + "': " + std::generic_category().message(error);
  return {error == ENOSPC ? StatusCode::ResourceExhausted : StatusCode::DataLoss, message};
}

class LocalFile final : public RecordingFile {
 public:
  LocalFile(std::FILE* file, std::string path) : file_(file), path_(std::move(path)) {}
  LocalFile(const LocalFile&) = delete;
  LocalFile& operator=(const LocalFile&) = delete;
  LocalFile(LocalFile&&) = delete;
  LocalFile& operator=(LocalFile&&) = delete;
  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  ~LocalFile() override { (void)close(); }

  Status write(const std::uint8_t* data, std::size_t size) override {
    if (file_ == nullptr) {
      return failed_precondition_error("recording file '" + path_ + "' is closed");
    }
    errno = 0;
    if (std::fwrite(data, 1, size, file_) != size) {
      return io_error("cannot write recording file", path_, errno != 0 ? errno : EIO);
    }
    return {};
  }
  Status flush() override {
    errno = 0;
    if (file_ != nullptr && std::fflush(file_) != 0) {
      return io_error("cannot flush recording file", path_, errno != 0 ? errno : EIO);
    }
    return {};
  }
  Status close() override {
    if (file_ == nullptr) {
      return {};
    }
    errno = 0;
    const int result = std::fclose(file_);  // NOLINT(cppcoreguidelines-owning-memory)
    file_ = nullptr;
    if (result != 0) {
      return io_error("cannot close recording file", path_, errno != 0 ? errno : EIO);
    }
    return {};
  }

 private:
  std::FILE* file_;
  std::string path_;
};

class LocalStorage final : public RecordingStorage {
 public:
  Status create_directory(const std::string& path) override {
    std::error_code error;
    std::filesystem::create_directories(path, error);
    if (error) {
      return {StatusCode::DataLoss,
              "cannot create recording directory '" + path + "': " + error.message()};
    }
    return {};
  }
  Result<std::unique_ptr<RecordingFile>> create(const std::string& path) override {
    std::error_code error;
    if (std::filesystem::exists(path, error)) {
      return Status(StatusCode::AlreadyExists, "recording file '" + path + "' already exists");
    }
    errno = 0;
    std::FILE* file = std::fopen(path.c_str(), "wb");  // NOLINT(cppcoreguidelines-owning-memory)
    if (file == nullptr) {
      return io_error("cannot create recording file", path, errno != 0 ? errno : EIO);
    }
    return std::unique_ptr<RecordingFile>(new LocalFile(file, path));
  }
  Status remove(const std::string& path) override {
    std::error_code error;
    std::filesystem::remove(path, error);
    if (error) {
      return {StatusCode::DataLoss, "cannot remove '" + path + "': " + error.message()};
    }
    return {};
  }
};

}  // namespace

std::shared_ptr<RecordingStorage> local_storage() {
  return std::make_shared<LocalStorage>();
}

}  // namespace fe::recording
