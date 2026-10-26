// Warmup report of one node instance (FR-NODE-014, see LifecycleContext::report_warmup_*).
//
// Concurrency: one mutex guards everything; it is a leaf lock (nothing is called while it is
// held), so reports may come from any thread, with or without the graph instance's lock.
#pragma once

#include <cstdint>
#include <mutex>

#include "flowengine/node.h"
#include "flowengine/status.h"

namespace fe::detail {

// At most one WarmupProgress event per node in this interval while warmup() runs.
inline constexpr std::int64_t kWarmupEventIntervalNs = 250'000'000;

class WarmupTracker {
 public:
  // warmup() is about to run: opens the reporting window and forgets an earlier report.
  void begin(std::int64_t now_ns);
  // LifecycleContext::report_warmup_estimate() / _progress(). `publish` tells whether the
  // caller should publish `info` now (the first report, or the interval passed).
  Status report_estimate(std::int64_t estimated_ns, std::int64_t now_ns, WarmupInfo& info,
                         bool& publish);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): done, then total.
  Status report_progress(std::uint64_t done, std::uint64_t total, std::int64_t now_ns,
                         WarmupInfo& info, bool& publish);
  // warmup() returned with `ok`: closes the window. False (nothing to publish) when the node
  // reported nothing; otherwise `info` is the final state.
  bool end(bool ok, std::int64_t now_ns, WarmupInfo& info);
  // The report as of `now_ns`.
  WarmupInfo info(std::int64_t now_ns) const;

 private:
  WarmupInfo snapshot_locked(std::int64_t now_ns) const;
  // Marks the node as reporting and decides whether the report is published.
  bool touch_locked(std::int64_t now_ns);

  mutable std::mutex mutex_;
  bool active_ = false;
  bool reported_ = false;
  WarmupState state_ = WarmupState::Unknown;
  std::int64_t estimated_ns_ = 0;
  std::uint64_t done_ = 0;
  std::uint64_t total_ = 0;
  std::int64_t started_ns_ = 0;
  std::int64_t ended_ns_ = 0;
  std::int64_t last_published_ns_ = 0;
  bool published_ = false;
};

}  // namespace fe::detail
