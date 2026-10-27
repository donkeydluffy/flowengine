// A flowengine-remote-host started per test (FE_REMOTE_HOST_PATH serving FE_TEST_PLUGIN_PATH
// on 127.0.0.1): the remote node and remote Control API tests.
#pragma once

#include <atomic>
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "doctest/doctest.h"
#include "internal/clock.h"
#include "platform/process.h"

namespace fe_test {

inline constexpr std::int64_t kSecond = 1'000'000'000;

// A flowengine-remote-host serving the test plugin on 127.0.0.1 (a free port). Its stderr is
// kept for failure messages.
class RemoteHost {
 public:
  explicit RemoteHost(std::vector<std::string> extra = {}) {
    fe::platform::SpawnOptions spawn;
    spawn.executable = FE_REMOTE_HOST_PATH;
    spawn.args = {"--listen", "127.0.0.1:0", "--plugin", FE_TEST_PLUGIN_PATH};
    spawn.args.insert(spawn.args.end(), extra.begin(), extra.end());
    auto child = fe::platform::ChildProcess::spawn(spawn);
    REQUIRE(child.ok());
    child_ = std::move(child).value();
    err_ = std::thread([this] { drain(child_.stderr_pipe(), &errors_); });
    endpoint_ = read_endpoint();
    if (endpoint_.empty()) {
      // The REQUIRE below throws out of the constructor: a drain thread still joinable then
      // would end the whole test binary in std::terminate (SIGABRT).
      stop();
    }
    INFO(errors());
    REQUIRE_FALSE(endpoint_.empty());
  }
  RemoteHost(const RemoteHost&) = delete;
  RemoteHost& operator=(const RemoteHost&) = delete;
  RemoteHost(RemoteHost&&) = delete;
  RemoteHost& operator=(RemoteHost&&) = delete;
  ~RemoteHost() { stop(); }

  const std::string& endpoint() const noexcept { return endpoint_; }
  std::int64_t pid() const noexcept { return child_.pid(); }
  fe::platform::ChildProcess& child() noexcept { return child_; }
  std::string errors() const {
    const std::scoped_lock lock(mutex_);
    return errors_;
  }

 private:
  // Kills the host and joins the drain thread (errors() keeps what the host wrote).
  void stop() noexcept {
    child_.kill();
    static_cast<void>(child_.wait(-1));
    done_.store(true);
    if (err_.joinable()) {
      err_.join();
    }
  }

  // "flowengine-remote-host: listening on 127.0.0.1:<port>" on stdout.
  std::string read_endpoint() {
    std::string out;
    const std::int64_t deadline = fe::detail::monotonic_ns() + 30 * kSecond;
    while (fe::detail::monotonic_ns() < deadline) {
      auto readable = child_.stdout_pipe().wait_readable(100'000'000);
      if (!readable.ok()) {
        break;
      }
      if (!*readable) {
        continue;
      }
      char buffer[256];
      auto n = child_.stdout_pipe().read_some(buffer, sizeof(buffer));
      if (!n.ok() || *n == 0) {
        break;
      }
      out.append(buffer, *n);
      const std::size_t at = out.find("listening on ");
      const std::size_t end = at != std::string::npos ? out.find('\n', at) : std::string::npos;
      if (end != std::string::npos) {
        // Windows text-mode stdout ends the line with "\r\n".
        const std::size_t stop = end > at && out[end - 1] == '\r' ? end - 1 : end;
        return out.substr(at + 13, stop - at - 13);
      }
    }
    return {};
  }

  void drain(fe::platform::IpcStream& pipe, std::string* into) {
    for (;;) {
      auto readable = pipe.wait_readable(100'000'000);
      if (!readable.ok()) {
        return;
      }
      if (!*readable) {
        if (done_.load()) {
          return;
        }
        continue;
      }
      char buffer[512];
      auto n = pipe.read_some(buffer, sizeof(buffer));
      if (!n.ok() || *n == 0) {
        return;
      }
      const std::scoped_lock lock(mutex_);
      into->append(buffer, *n);
    }
  }

  fe::platform::ChildProcess child_;
  std::string endpoint_;
  std::thread err_;
  std::atomic<bool> done_{false};
  mutable std::mutex mutex_;
  std::string errors_;
};

}  // namespace fe_test
