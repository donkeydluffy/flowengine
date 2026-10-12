// Linux and Android: /proc/self/status for the resident size, its high-water mark and the
// thread count, /proc/self/fd for the open file descriptors.
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <optional>

#include "platform/process_stats.h"
#include <dirent.h>

namespace fe::platform {
namespace {

// Fields of /proc/self/status (VmRSS and VmHWM are in kB).
struct StatusFields {
  std::optional<std::uint64_t> rss_kb;
  std::optional<std::uint64_t> hwm_kb;
  std::optional<std::uint64_t> threads;
};

StatusFields read_status() noexcept {
  StatusFields fields;
  std::FILE* file =
      std::fopen("/proc/self/status", "r");  // NOLINT(cppcoreguidelines-owning-memory)
  if (file == nullptr) {
    return fields;
  }
  char line[256];
  while (std::fgets(line, sizeof(line), file) != nullptr) {
    unsigned long long value = 0;  // NOLINT(google-runtime-int): sscanf %llu
    // NOLINTBEGIN(cert-err34-c): the line format is fixed by the kernel
    if (std::sscanf(line, "VmRSS: %llu kB", &value) == 1) {
      fields.rss_kb = value;
    } else if (std::sscanf(line, "VmHWM: %llu kB", &value) == 1) {
      fields.hwm_kb = value;
    } else if (std::sscanf(line, "Threads: %llu", &value) == 1) {
      fields.threads = value;
    }
    // NOLINTEND(cert-err34-c)
  }
  std::fclose(file);  // NOLINT(cppcoreguidelines-owning-memory)
  return fields;
}

std::optional<std::uint64_t> open_fds() noexcept {
  DIR* dir = opendir("/proc/self/fd");
  if (dir == nullptr) {
    return std::nullopt;
  }
  std::uint64_t count = 0;
  while (const dirent* entry = readdir(dir)) {  // NOLINT(concurrency-mt-unsafe): own DIR
    if (std::strcmp(entry->d_name, ".") != 0 && std::strcmp(entry->d_name, "..") != 0) {
      ++count;
    }
  }
  closedir(dir);
  // The directory stream's own descriptor was listed too.
  return count > 0 ? count - 1 : 0;
}

}  // namespace

ProcessStats sample_process_stats() {
  ProcessStats stats;
  const StatusFields fields = read_status();
  if (fields.rss_kb) {
    stats.rss_bytes = *fields.rss_kb * 1024;
  }
  if (fields.hwm_kb) {
    stats.peak_rss_bytes = *fields.hwm_kb * 1024;
  }
  stats.threads = fields.threads;
  stats.open_handles = open_fds();
  return stats;
}

const char* handle_kind() noexcept {
  return "fds";
}

}  // namespace fe::platform
