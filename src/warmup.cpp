#include "internal/warmup.h"

#include <algorithm>
#include <string>

#include "flowengine/node.h"
#include "flowengine/status.h"

namespace fe {

std::string_view warmup_state_name(WarmupState state) noexcept {
  switch (state) {
    case WarmupState::Unknown:
      return "Unknown";
    case WarmupState::Running:
      return "Running";
    case WarmupState::Done:
      return "Done";
    case WarmupState::Failed:
      return "Failed";
  }
  return "Unknown";
}

double WarmupInfo::fraction() const noexcept {
  if (total == 0) {
    return -1.0;
  }
  return std::min(1.0, static_cast<double>(done) / static_cast<double>(total));
}

namespace detail {

void WarmupTracker::begin(std::int64_t now_ns) {
  const std::scoped_lock lock(mutex_);
  active_ = true;
  reported_ = false;
  state_ = WarmupState::Unknown;
  estimated_ns_ = 0;
  done_ = 0;
  total_ = 0;
  started_ns_ = now_ns;
  ended_ns_ = 0;
  last_published_ns_ = 0;
  published_ = false;
}

bool WarmupTracker::touch_locked(std::int64_t now_ns) {
  reported_ = true;
  state_ = WarmupState::Running;
  if (published_ && now_ns - last_published_ns_ < kWarmupEventIntervalNs) {
    return false;
  }
  published_ = true;
  last_published_ns_ = now_ns;
  return true;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): estimate, then time.
Status WarmupTracker::report_estimate(std::int64_t estimated_ns, std::int64_t now_ns,
                                      WarmupInfo& info, bool& publish) {
  if (estimated_ns < 0) {
    return invalid_argument_error("report_warmup_estimate: the estimate is negative");
  }
  const std::scoped_lock lock(mutex_);
  if (!active_) {
    return failed_precondition_error("report_warmup_estimate: warmup() is not running");
  }
  estimated_ns_ = estimated_ns;
  publish = touch_locked(now_ns);
  info = snapshot_locked(now_ns);
  return {};
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): done, total, then time.
Status WarmupTracker::report_progress(std::uint64_t done, std::uint64_t total, std::int64_t now_ns,
                                      WarmupInfo& info, bool& publish) {
  if (total != 0 && done > total) {
    return invalid_argument_error("report_warmup_progress: done exceeds total");
  }
  const std::scoped_lock lock(mutex_);
  if (!active_) {
    return failed_precondition_error("report_warmup_progress: warmup() is not running");
  }
  done_ = done;
  total_ = total;
  publish = touch_locked(now_ns);
  info = snapshot_locked(now_ns);
  return {};
}

bool WarmupTracker::end(bool ok, std::int64_t now_ns, WarmupInfo& info) {
  const std::scoped_lock lock(mutex_);
  active_ = false;
  ended_ns_ = now_ns;
  if (!reported_) {
    return false;
  }
  state_ = ok ? WarmupState::Done : WarmupState::Failed;
  if (ok && total_ != 0) {
    done_ = total_;
  }
  info = snapshot_locked(now_ns);
  return true;
}

WarmupInfo WarmupTracker::info(std::int64_t now_ns) const {
  const std::scoped_lock lock(mutex_);
  return snapshot_locked(now_ns);
}

WarmupInfo WarmupTracker::snapshot_locked(std::int64_t now_ns) const {
  WarmupInfo out;
  if (!reported_) {
    return out;
  }
  out.state = state_;
  out.estimated_ns = estimated_ns_;
  out.done = done_;
  out.total = total_;
  out.elapsed_ns = std::max<std::int64_t>(0, (active_ ? now_ns : ended_ns_) - started_ns_);
  return out;
}

}  // namespace detail
}  // namespace fe
