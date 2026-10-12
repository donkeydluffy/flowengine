// Linux and Android: /proc/self/status for the resident size, its high-water mark and the
// thread count, /proc/self/fd for the open file descriptors.
#include <charconv>
#include <cstdint>
#include <fstream>
#include <optional>
#include <string>
#include <string_view>
#include <system_error>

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

// The number after "<key>:" on `line` (leading blanks skipped), if the line starts so.
std::optional<std::uint64_t> field(std::string_view line, std::string_view key) {
  if (line.size() <= key.size() || line.substr(0, key.size()) != key || line[key.size()] != ':') {
    return std::nullopt;
  }
  std::string_view rest = line.substr(key.size() + 1);
  while (!rest.empty() && (rest.front() == ' ' || rest.front() == '\t')) {
    rest.remove_prefix(1);
  }
  std::uint64_t value = 0;
  const auto [end, error] = std::from_chars(rest.data(), rest.data() + rest.size(), value);
  if (error != std::errc() || end == rest.data()) {
    return std::nullopt;
  }
  return value;
}

StatusFields read_status() {
  StatusFields fields;
  std::ifstream file("/proc/self/status");
  std::string line;
  while (std::getline(file, line)) {
    if (const auto rss = field(line, "VmRSS")) {
      fields.rss_kb = rss;
    } else if (const auto hwm = field(line, "VmHWM")) {
      fields.hwm_kb = hwm;
    } else if (const auto threads = field(line, "Threads")) {
      fields.threads = threads;
    }
  }
  return fields;
}

std::optional<std::uint64_t> open_fds() noexcept {
  DIR* dir = opendir("/proc/self/fd");
  if (dir == nullptr) {
    return std::nullopt;
  }
  std::uint64_t count = 0;
  while (const dirent* entry = readdir(dir)) {  // NOLINT(concurrency-mt-unsafe): own DIR
    const std::string_view name(static_cast<const char*>(entry->d_name));
    if (name != "." && name != "..") {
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
