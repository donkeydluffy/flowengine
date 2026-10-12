// Distances between two xyz point clouds for the point cloud comparator
// (flowengine/recording/compare.h, docs/replay.md "Version comparison").
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace fe::recording::detail {

struct Point3 {
  float x = 0.0F;
  float y = 0.0F;
  float z = 0.0F;
};

struct CloudDistance {
  // (mean of d(a, B) + mean of d(b, A)) / 2 and max of both maxima; 0 for two empty clouds.
  double chamfer = 0.0;
  double hausdorff = 0.0;
  // The deadline passed before every distance was measured (the figures are meaningless).
  bool timed_out = false;
};

// Every point finite; at least one point in each cloud, or both empty (the caller checks).
// Brute force when |a| x |b| <= brute_force_pairs, else a uniform grid over each target cloud
// (exact nearest neighbours either way; a query farther from the grid than its extent scans
// the cloud). Stops early once `deadline` has passed.
CloudDistance cloud_distance(
    const std::vector<Point3>& a, const std::vector<Point3>& b, std::uint64_t brute_force_pairs,
    std::chrono::steady_clock::time_point deadline = std::chrono::steady_clock::time_point::max());

}  // namespace fe::recording::detail
