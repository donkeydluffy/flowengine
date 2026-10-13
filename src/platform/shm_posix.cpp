// POSIX shared memory segments (platform/shm.h): shm_open + mmap, with the owner registry
// (lock and marker files in a private directory) that lets a later process unlink the
// segments of an owner that crashed.
#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <filesystem>
#include <mutex>
#include <random>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "internal/immortal.h"
#include "platform/shm.h"
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <unistd.h>

namespace fe::platform {
namespace {

// PSHMNAMLEN on macOS; Linux allows longer names.
constexpr std::size_t kMaxNameLength = 31;
constexpr std::string_view kLockSuffix = ".lock";
// A lock file before it is locked and renamed to its final name.
constexpr std::string_view kNewSuffix = ".new";
constexpr std::string_view kMarkerSuffix = ".seg";
constexpr std::uint64_t kMaxSequence = 0xFFFFFFFFULL;
// A ".new" lock file this old belongs to an owner that crashed while starting.
constexpr time_t kStaleStartSeconds = 60;
// How often reap_owner_of() looks at the owner's lock again.
constexpr std::int64_t kReapPollNs = 5'000'000;

std::string os_error(const std::string& what, int code) {
  return what + ": " + std::strerror(code);  // NOLINT(concurrency-mt-unsafe)
}

std::string hex(std::uint64_t value) {
  constexpr std::string_view kDigits = "0123456789abcdef";
  std::string out;
  for (;;) {
    out.insert(out.begin(), kDigits[value & 0xFU]);
    value >>= 4U;
    if (value == 0) {
      return out;
    }
  }
}

bool ends_with(std::string_view text, std::string_view suffix) noexcept {
  return text.size() >= suffix.size() && std::equal(suffix.rbegin(), suffix.rend(), text.rbegin());
}

void set_cloexec(int fd) noexcept {
  // NOLINTBEGIN(cppcoreguidelines-pro-type-vararg, *-signed-bitwise): the fcntl API.
  const int flags = fcntl(fd, F_GETFD);
  if (flags >= 0) {
    fcntl(fd, F_SETFD, flags | FD_CLOEXEC);
  }
  // NOLINTEND(cppcoreguidelines-pro-type-vararg, *-signed-bitwise)
}

int open_file(const std::string& path, int flags) noexcept {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, *-signed-bitwise): the open API.
  return ::open(path.c_str(), flags | O_CLOEXEC, 0600);
}

std::string directory_path() {
  std::error_code ec;
  std::string base = std::filesystem::temp_directory_path(ec).string();
  if (ec || base.empty()) {
    base = "/tmp";
  }
  while (base.size() > 1 && base.back() == '/') {
    base.pop_back();
  }
  return base + "/fe-shm-" + std::to_string(geteuid());
}

// The registry directory, created private (0700) if needed. Refused when it exists but is
// not a directory of this user that only this user can enter.
Result<std::string> private_directory() {
  std::string directory = directory_path();
  if (mkdir(directory.c_str(), 0700) != 0 && errno != EEXIST) {
    return Status(StatusCode::Unavailable, os_error("mkdir " + directory, errno));
  }
  struct stat info{};
  if (lstat(directory.c_str(), &info) != 0) {
    return Status(StatusCode::Unavailable, os_error("lstat " + directory, errno));
  }
  // NOLINTNEXTLINE(*-signed-bitwise): the st_mode bits.
  if (!S_ISDIR(info.st_mode) || info.st_uid != geteuid() || (info.st_mode & 077U) != 0) {
    return Status(StatusCode::Unavailable,
                  "shared memory registry " + directory + " is not a private directory");
  }
  return directory;
}

// "<prefix>" of a segment name "/<prefix>_<sequence>" or a marker "<prefix>_<sequence>.seg".
std::string_view prefix_of(std::string_view base) noexcept {
  const std::size_t cut = base.rfind('_');
  if (cut == std::string_view::npos) {
    return {};
  }
  base.remove_suffix(base.size() - cut);
  return base;
}

// This process as an owner of segments: its registry entry, created by the first segment.
struct Owner {
  std::mutex mutex;
  bool ready = false;
  std::string directory;
  std::string prefix;
  int lock = -1;
  std::uint64_t next = 1;
  // The process is exiting (remove_at_exit() ran): no new segments.
  bool exiting = false;
};

Owner& owner() noexcept {
  // Never destroyed: segments may be released during static destruction.
  static detail::Immortal<Owner> instance;
  return instance.get();
}

// The own prefix once the owner is set up (empty before).
std::string own_prefix() {
  Owner& self = owner();
  const std::scoped_lock lock(self.mutex);
  return self.ready ? self.prefix : std::string();
}

struct Listing {
  // Owner prefixes seen (lock files, final or new, and markers), and segment markers (base
  // names without suffix).
  std::set<std::string, std::less<>> prefixes;
  std::vector<std::string> markers;
};

Listing list_directory(const std::string& directory) {
  Listing listing;
  DIR* dir = opendir(directory.c_str());
  if (dir == nullptr) {
    return listing;
  }
  // NOLINTNEXTLINE(concurrency-mt-unsafe): each DIR stream is used by one thread only.
  for (const dirent* entry = readdir(dir); entry != nullptr; entry = readdir(dir)) {
    const std::string_view name(&entry->d_name[0]);
    if (ends_with(name, kLockSuffix)) {
      listing.prefixes.emplace(name.substr(0, name.size() - kLockSuffix.size()));
    } else if (ends_with(name, kNewSuffix)) {
      listing.prefixes.emplace(name.substr(0, name.size() - kNewSuffix.size()));
    } else if (ends_with(name, kMarkerSuffix)) {
      const std::string_view marker = name.substr(0, name.size() - kMarkerSuffix.size());
      listing.markers.emplace_back(marker);
      listing.prefixes.emplace(prefix_of(marker));
    }
  }
  closedir(dir);
  return listing;
}

// Whether the owner of `prefix` has ended. Decided from its lock file now, not from a
// directory listing (an owner may have renamed its lock since): ended when the lock can be
// taken (its fd, still locked, goes to `held`) or when there is neither a lock nor a starting
// one; alive when the lock is held, when the file cannot be checked, and while the owner is
// still starting (only its ".new" file exists; one left by a crash during start-up is taken
// once it is older than kStaleStartSeconds).
bool owner_ended(const std::string& directory, const std::string& prefix, int& held) {
  held = -1;
  const std::string lock = directory + "/" + prefix + std::string(kLockSuffix);
  int fd = open_file(lock, O_RDWR);
  if (fd < 0 && errno == ENOENT) {
    const std::string fresh = directory + "/" + prefix + std::string(kNewSuffix);
    struct stat info{};
    if (stat(fresh.c_str(), &info) != 0) {
      return errno == ENOENT;
    }
    if (time(nullptr) - info.st_mtime < kStaleStartSeconds) {
      return false;
    }
    fd = open_file(fresh, O_RDWR);
  }
  if (fd < 0) {
    return false;  // Cannot tell: leave it alone.
  }
  // NOLINTNEXTLINE(*-signed-bitwise): the flock flags.
  if (flock(fd, LOCK_EX | LOCK_NB) != 0) {
    close(fd);
    return false;
  }
  held = fd;
  return true;
}

// Unlinks the segments of the ended owner `prefix` and its registry files, while its lock is
// held (`held`, -1 when it has none). Returns how many segments it unlinked.
std::size_t reap_owner(const std::string& directory, const Listing& listing,
                       const std::string& prefix, int held) {
  std::size_t reaped = 0;
  for (const std::string& marker : listing.markers) {
    if (prefix_of(marker) != prefix) {
      continue;
    }
    std::string segment = "/";
    segment += marker;
    if (shm_unlink(segment.c_str()) == 0) {
      ++reaped;
    }
    std::string path = directory;
    path += "/";
    path += marker;
    path += kMarkerSuffix;
    unlink(path.c_str());
  }
  if (held >= 0) {
    unlink((directory + "/" + prefix + std::string(kLockSuffix)).c_str());
    unlink((directory + "/" + prefix + std::string(kNewSuffix)).c_str());
    close(held);
  }
  return reaped;
}

// Reaps the segments of ended owners in `directory` (only `only`'s when not empty), never
// those of `mine` (this process's prefix, empty before it has one).
std::size_t reap_directory(const std::string& directory, std::string_view only,
                           std::string_view mine) {
  const Listing listing = list_directory(directory);
  std::size_t reaped = 0;
  for (const std::string& prefix : listing.prefixes) {
    if ((!only.empty() && prefix != only) || prefix == mine) {
      continue;
    }
    int held = -1;
    if (owner_ended(directory, prefix, held)) {
      reaped += reap_owner(directory, listing, prefix, held);
    }
  }
  return reaped;
}

// A normal exit (std::exit, return from main): removes the segments this process still has
// (pools never destroyed) and its lock, so nothing is left for a reaper. Their mappings stay
// valid until unmapped. Killed processes leave theirs to the next owner's reaping.
// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void remove_at_exit() noexcept {
  Owner& self = owner();
  const std::unique_lock lock(self.mutex, std::try_to_lock);
  if (!lock.owns_lock() || self.lock < 0) {
    return;
  }
  self.exiting = true;
  for (const std::string& marker : list_directory(self.directory).markers) {
    if (prefix_of(marker) == self.prefix) {
      shm_unlink(("/" + marker).c_str());
      unlink((self.directory + "/" + marker + std::string(kMarkerSuffix)).c_str());
    }
  }
  unlink((self.directory + "/" + self.prefix + std::string(kLockSuffix)).c_str());
  close(self.lock);
  self.lock = -1;
}

// Sets up this process as an owner (with `self.mutex` held): registry directory, reaping,
// prefix and its lock.
Status set_up(Owner& self) {
  FE_ASSIGN_OR_RETURN(self.directory, private_directory());
  reap_directory(self.directory, {}, {});
  std::random_device random;
  self.prefix = "fe" + std::to_string(getpid()) + "_" + hex(random() & 0xFFFFFFFFU);
  // Created under a temporary name and renamed once locked, so a reaper never sees it
  // unlocked.
  const std::string fresh = self.directory + "/" + self.prefix + std::string(kNewSuffix);
  const std::string final_name = self.directory + "/" + self.prefix + std::string(kLockSuffix);
  // NOLINTNEXTLINE(*-signed-bitwise): open flags.
  const int fd = open_file(fresh, O_RDWR | O_CREAT | O_EXCL);
  if (fd < 0) {
    return {StatusCode::Unavailable, os_error("create " + fresh, errno)};
  }
  // NOLINTNEXTLINE(*-signed-bitwise): the flock flags.
  if (flock(fd, LOCK_EX | LOCK_NB) != 0 || rename(fresh.c_str(), final_name.c_str()) != 0) {
    const int error = errno;
    close(fd);
    unlink(fresh.c_str());
    return {StatusCode::Unavailable, os_error("lock " + final_name, error)};
  }
  self.lock = fd;
  std::atexit(remove_at_exit);
  return {};
}

std::string marker_path(const std::string& directory, const std::string& name) {
  return directory + "/" + name.substr(1) + std::string(kMarkerSuffix);
}

bool is_digit(char c) noexcept {
  return c >= '0' && c <= '9';
}

bool is_hex(char c) noexcept {
  return is_digit(c) || (c >= 'a' && c <= 'f');
}

// Whether `name` is `lead`, decimal digits, then two runs of hex digits, the three runs
// separated by `separator`.
bool name_shape(std::string_view name, std::string_view lead, char separator) noexcept {
  if (name.size() < lead.size() || !std::equal(lead.begin(), lead.end(), name.begin())) {
    return false;
  }
  std::size_t at = lead.size();
  for (int field = 0; field < 3; ++field) {
    if (field > 0) {
      if (at >= name.size() || name[at] != separator) {
        return false;
      }
      at += 1;
    }
    const std::size_t start = at;
    while (at < name.size() && (field == 0 ? is_digit(name[at]) : is_hex(name[at]))) {
      at += 1;
    }
    if (at == start) {
      return false;
    }
  }
  return at == name.size();
}

}  // namespace

// ---- SharedSegment ----

SharedSegment::SharedSegment(SharedSegment&& other) noexcept
    : name_(std::move(other.name_)),
      data_(std::exchange(other.data_, nullptr)),
      size_(std::exchange(other.size_, 0)),
      handle_(std::exchange(other.handle_, 0)) {}

SharedSegment& SharedSegment::operator=(SharedSegment&& other) noexcept {
  if (this != &other) {
    release();
    name_ = std::move(other.name_);
    data_ = std::exchange(other.data_, nullptr);
    size_ = std::exchange(other.size_, 0);
    handle_ = std::exchange(other.handle_, 0);
  }
  return *this;
}

SharedSegment::~SharedSegment() {
  release();
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void SharedSegment::release() noexcept {
  if (data_ == nullptr) {
    return;
  }
  munmap(data_, size_);
  shm_unlink(name_.c_str());
  unlink(marker_path(owner().directory, name_).c_str());
  data_ = nullptr;
  size_ = 0;
}

Result<SharedSegment> SharedSegment::create(std::size_t size) {
  if (size == 0) {
    return invalid_argument_error("a shared memory segment needs a size");
  }
  Owner& self = owner();
  std::string name;
  std::string marker;
  {
    const std::scoped_lock lock(self.mutex);
    if (!self.ready) {
      // Not cached when it fails: the next pool tries again (a busy directory, a race).
      FE_RETURN_IF_ERROR(set_up(self));
      self.ready = true;
    }
    if (self.exiting) {
      return Status(StatusCode::Unavailable, "the process is exiting");
    }
    if (self.next > kMaxSequence) {
      return resource_exhausted_error("no shared memory segment names left in this process");
    }
    name = "/" + self.prefix + "_" + hex(self.next++);
    marker = marker_path(self.directory, name);
  }
  if (name.size() > kMaxNameLength) {
    return internal_error("shared memory segment name '" + name + "' is too long");
  }
  // The marker comes first: a crash at any later point leaves something to reap.
  // NOLINTNEXTLINE(*-signed-bitwise): open flags.
  const int mark = open_file(marker, O_WRONLY | O_CREAT | O_EXCL);
  if (mark < 0) {
    return Status(StatusCode::Unavailable, os_error("create " + marker, errno));
  }
  close(mark);
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg, *-signed-bitwise): the shm_open API.
  const int fd = shm_open(name.c_str(), O_RDWR | O_CREAT | O_EXCL, 0600);
  if (fd < 0) {
    const int error = errno;
    unlink(marker.c_str());
    return Status(StatusCode::Unavailable, os_error("shm_open " + name, error));
  }
  set_cloexec(fd);
  void* data = MAP_FAILED;
  if (ftruncate(fd, static_cast<off_t>(size)) == 0) {
    // NOLINTNEXTLINE(*-signed-bitwise): mmap flags.
    data = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
  }
  const int error = errno;
  close(fd);
  if (data == MAP_FAILED) {
    shm_unlink(name.c_str());
    unlink(marker.c_str());
    return Status(StatusCode::Unavailable, os_error("map shared memory segment " + name + " of " +
                                                        std::to_string(size) + " bytes",
                                                    error));
  }
  SharedSegment segment;
  segment.name_ = std::move(name);
  segment.data_ = static_cast<std::byte*>(data);
  segment.size_ = size;
  return segment;
}

// ---- SharedMapping ----

SharedMapping::SharedMapping(SharedMapping&& other) noexcept
    : data_(std::exchange(other.data_, nullptr)), size_(std::exchange(other.size_, 0)) {}

SharedMapping& SharedMapping::operator=(SharedMapping&& other) noexcept {
  if (this != &other) {
    release();
    data_ = std::exchange(other.data_, nullptr);
    size_ = std::exchange(other.size_, 0);
  }
  return *this;
}

SharedMapping::~SharedMapping() {
  release();
}

void SharedMapping::release() noexcept {
  if (data_ != nullptr) {
    // munmap takes a non-const pointer; the mapping is read-only.
    munmap(const_cast<std::byte*>(data_), size_);  // NOLINT(*-const-cast)
    data_ = nullptr;
    size_ = 0;
  }
}

Result<SharedMapping> SharedMapping::open(const std::string& name, std::size_t size) {
  if (!valid_segment_name(name)) {
    return invalid_argument_error("'" + name + "' is not a shared memory segment name");
  }
  if (size == 0) {
    return invalid_argument_error("an empty shared memory mapping");
  }
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the shm_open API.
  const int fd = shm_open(name.c_str(), O_RDONLY, 0);
  if (fd < 0) {
    return Status(StatusCode::Unavailable, os_error("shm_open " + name, errno));
  }
  set_cloexec(fd);
  struct stat info{};
  if (fstat(fd, &info) != 0 || info.st_size < 0 ||
      static_cast<std::uint64_t>(info.st_size) < size) {
    close(fd);
    return Status(StatusCode::Unavailable, "shared memory segment " + name + " is smaller than " +
                                               std::to_string(size) + " bytes");
  }
  const void* data = mmap(nullptr, size, PROT_READ, MAP_SHARED, fd, 0);
  const int error = errno;
  close(fd);
  if (data == MAP_FAILED) {
    return Status(StatusCode::Unavailable, os_error("map shared memory segment " + name, error));
  }
  SharedMapping mapping;
  mapping.data_ = static_cast<const std::byte*>(data);
  mapping.size_ = size;
  return mapping;
}

// ---- Names and reaping ----

bool valid_segment_name(std::string_view name) noexcept {
  return name.size() <= kMaxNameLength && name_shape(name, "/fe", '_');
}

bool segment_exists(const std::string& name) noexcept {
  // NOLINTNEXTLINE(cppcoreguidelines-pro-type-vararg): the shm_open API.
  const int fd = shm_open(name.c_str(), O_RDONLY, 0);
  if (fd < 0) {
    return false;
  }
  close(fd);
  return true;
}

std::string segment_directory() {
  return directory_path();
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
std::size_t reap_stale_segments() noexcept {
  return reap_directory(directory_path(), {}, own_prefix());
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
bool reap_owner_of(const std::string& name, std::int64_t timeout_ns) noexcept {
  if (!valid_segment_name(name)) {
    return false;
  }
  const std::string prefix(prefix_of(std::string_view(name).substr(1)));
  const std::string mine = own_prefix();
  if (prefix == mine) {
    return false;
  }
  const std::string directory = directory_path();
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::nanoseconds(timeout_ns);
  for (;;) {
    int held = -1;
    if (owner_ended(directory, prefix, held)) {
      if (held >= 0) {
        close(held);
      }
      reap_directory(directory, prefix, mine);
      return true;
    }
    if (std::chrono::steady_clock::now() >= deadline) {
      return false;
    }
    // The owner's lock is released with its last file descriptors, which the kernel may
    // close after the connection's: poll it briefly.
    std::this_thread::sleep_for(std::chrono::nanoseconds(kReapPollNs));
  }
}

}  // namespace fe::platform
