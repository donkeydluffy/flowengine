// Distances between two xyz point clouds for the point cloud comparator
// (flowengine/recording/compare.h, docs/replay.md "Version comparison").
#pragma once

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
};

// Every point finite; at least one point in each cloud, or both empty (the caller checks).
// Brute force when |a| x |b| <= brute_force_pairs, else a uniform grid over each target cloud
// (exact nearest neighbours either way).
CloudDistance cloud_distance(const std::vector<Point3>& a, const std::vector<Point3>& b,
                             std::uint64_t brute_force_pairs);

}  // namespace fe::recording::detail
