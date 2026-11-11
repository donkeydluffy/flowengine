// Shared voxel grid helpers (flowengine_scanner/voxel_grid.h).
#include "flowengine_scanner/voxel_grid.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#include "flowengine_scanner/math.h"

namespace fe::scanner {

bool smallest_eigenvector(const Mat3& a, Vec3& out, double line_ratio) noexcept {
  constexpr double kTwoThirdsPi = 2.0943951023931957;
  constexpr double kSix = 6.0;
  const double p1 = (a(0, 1) * a(0, 1)) + (a(0, 2) * a(0, 2)) + (a(1, 2) * a(1, 2));
  const double q = trace(a) / 3.0;
  const double d0 = a(0, 0) - q;
  const double d1 = a(1, 1) - q;
  const double d2 = a(2, 2) - q;
  const double p2 = (d0 * d0) + (d1 * d1) + (d2 * d2) + (2.0 * p1);
  const double p = std::sqrt(p2 / kSix);
  if (!(p > 0)) {
    return false;
  }
  const Mat3 b = (a - (Mat3::identity() * q)) * (1.0 / p);
  const double r = std::clamp(determinant(b) / 2.0, -1.0, 1.0);
  const double phi = std::acos(r) / 3.0;
  const double largest = q + (2.0 * p * std::cos(phi));
  const double smallest = q + (2.0 * p * std::cos(phi + kTwoThirdsPi));
  const double middle = (3.0 * q) - largest - smallest;
  if (!(middle > line_ratio * largest)) {
    return false;
  }
  const Mat3 m = a - (Mat3::identity() * smallest);
  const Vec3 c01 = cross(m.row(0), m.row(1));
  const Vec3 c02 = cross(m.row(0), m.row(2));
  const Vec3 c12 = cross(m.row(1), m.row(2));
  const double n01 = dot(c01, c01);
  const double n02 = dot(c02, c02);
  const double n12 = dot(c12, c12);
  Vec3 best = c12;
  if (n01 >= n02 && n01 >= n12) {
    best = c01;
  } else if (n02 >= n12) {
    best = c02;
  }
  const double length = norm(best);
  if (!(length > 0)) {
    return false;
  }
  out = best / length;
  return true;
}

void Moments::add_shifted(const Moments& o, Vec3 shift) noexcept {
  // Sum (x + a) = Sx + n a; Sum (x + a)(y + b) = Sxy + a Sy + b Sx + n a b.
  const std::array<double, 3> s = {shift.x, shift.y, shift.z};
  constexpr std::array<std::array<int, 2>, 6> kPairs = {
      {{0, 0}, {0, 1}, {0, 2}, {1, 1}, {1, 2}, {2, 2}}};
  for (std::size_t k = 0; k < kPairs.size(); ++k) {
    const auto i = static_cast<std::size_t>(kPairs[k][0]);
    const auto j = static_cast<std::size_t>(kPairs[k][1]);
    products[k] += o.products[k] + (s[i] * o.sum[j]) + (s[j] * o.sum[i]) + (o.n * s[i] * s[j]);
  }
  for (std::size_t i = 0; i < 3; ++i) {
    sum[i] += o.sum[i] + (o.n * s[i]);
  }
  n += o.n;
}

// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): sample count, then line ratio.
bool Moments::normal(Vec3& out, double min_samples, double line_ratio) const noexcept {
  if (n < min_samples) {
    return false;
  }
  const double inv = 1.0 / n;
  const std::array<double, 3> m = {sum[0] * inv, sum[1] * inv, sum[2] * inv};
  Mat3 covariance;
  covariance(0, 0) = (products[0] * inv) - (m[0] * m[0]);
  covariance(0, 1) = (products[1] * inv) - (m[0] * m[1]);
  covariance(0, 2) = (products[2] * inv) - (m[0] * m[2]);
  covariance(1, 1) = (products[3] * inv) - (m[1] * m[1]);
  covariance(1, 2) = (products[4] * inv) - (m[1] * m[2]);
  covariance(2, 2) = (products[5] * inv) - (m[2] * m[2]);
  covariance(1, 0) = covariance(0, 1);
  covariance(2, 0) = covariance(0, 2);
  covariance(2, 1) = covariance(1, 2);
  return smallest_eigenvector(covariance, out, line_ratio);
}

void NormalGrid::fit() {
  constexpr double kMinSamples = 4;
  const auto& blocks = grid_.blocks();
  for (std::uint32_t b = 0; b < blocks.size(); ++b) {
    const BlockCoord coord = blocks[b].coord;
    for_each_voxel(blocks[b].occupied, [&](std::uint32_t local) {
      const VoxelCoord c = voxel_at(coord, local);
      Moments sum;
      for (int dz = -1; dz <= 1; ++dz) {
        for (int dy = -1; dy <= 1; ++dy) {
          for (int dx = -1; dx <= 1; ++dx) {
            const Cell* n = grid_.find({c[0] + dx, c[1] + dy, c[2] + dz});
            if (n != nullptr) {
              sum.add_shifted(n->moments, Vec3{dx * cell_, dy * cell_, dz * cell_});
            }
          }
        }
      }
      Cell& cell = grid_.voxels()[grid_.voxel_index(b, local)];
      cell.has_normal = sum.normal(cell.normal, kMinSamples, line_ratio_);
    });
  }
}

}  // namespace fe::scanner
