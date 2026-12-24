// Rotations (SO(3) exponential and logarithm, unit quaternions), rigid transforms, and the
// small linear algebra the scanner needs: the symmetric 3x3 eigen decomposition and the 3x3
// SVD (both Jacobi), and the weighted rigid fit of two point sets (Kabsch).
#pragma once

#include <cstddef>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/math.h"

namespace fe::scanner {

// ---- Rotations ----

// Rotation matrix of the rotation vector `w` (axis * angle in radians, Rodrigues).
Mat3 so3_exp(Vec3 w) noexcept;
// Rotation vector of the rotation matrix `r` (angle in [0, pi]). `r` must be orthonormal
// with determinant +1; the result is accurate near 0 and near pi.
Vec3 so3_log(const Mat3& r) noexcept;

// Unit quaternion w + xi + yj + zk (Hamilton convention, active rotation).
struct Quaternion {
  double w = 1;
  double x = 0;
  double y = 0;
  double z = 0;
};

Quaternion quaternion_from_matrix(const Mat3& r) noexcept;
// `q` need not be normalized; it is normalized first.
Mat3 matrix_from_quaternion(Quaternion q) noexcept;
Quaternion operator*(Quaternion a, Quaternion b) noexcept;

// ---- Rigid transforms ----

// x' = rotation * x + translation. As a pose "a_from_b" it maps coordinates of frame b into
// frame a (e.g. the rig pose "world_from_left" maps left camera coordinates to world).
struct RigidTransform {
  Mat3 rotation = Mat3::identity();
  Vec3 translation;

  Vec3 apply(Vec3 x) const noexcept { return (rotation * x) + translation; }
  // Rotation only (directions, normals).
  Vec3 apply_direction(Vec3 d) const noexcept { return rotation * d; }
  RigidTransform inverse() const noexcept {
    const Mat3 rt = transpose(rotation);
    return {rt, -(rt * translation)};
  }
  Mat4 matrix() const noexcept { return Mat4::from_rotation_translation(rotation, translation); }
};

// (a * b).apply(x) == a.apply(b.apply(x)).
inline RigidTransform operator*(const RigidTransform& a, const RigidTransform& b) noexcept {
  return {a.rotation * b.rotation, a.apply(b.translation)};
}

// A pose: the rigid transform from a body frame to a reference frame.
using Pose = RigidTransform;

// ---- Decompositions ----

// a = vectors * diag(values) * vectors^T, eigenvalues in descending order, eigenvectors as
// orthonormal columns forming a right-handed basis.
struct SymmetricEigen3 {
  Vec3 values;
  Mat3 vectors;
};
// Cyclic Jacobi on the symmetric part of `a_in` ((a_in + a_in^T) / 2).
SymmetricEigen3 symmetric_eigen(const Mat3& a_in) noexcept;

// a = u * diag(singular_values) * v^T with singular values >= 0 in descending order, `u` and
// `v` orthonormal (each may have determinant -1).
struct Svd3 {
  Mat3 u;
  Vec3 singular_values;
  Mat3 v;
};
// One-sided Jacobi (Hestenes) on the columns of `a`; rank-deficient inputs get a completed
// orthonormal `u`.
Svd3 svd(const Mat3& a) noexcept;

// The rigid transform T minimizing sum_i w_i |T(source_i) - target_i|^2 (Kabsch with the
// reflection correction). `weights` is empty (all 1) or one non-negative weight per point.
// InvalidArgument when the sizes differ, a weight is negative or not finite, or fewer than
// three points carry weight; FailedPrecondition when the weighted points are collinear (the
// rotation is not determined).
Result<RigidTransform> kabsch(const std::vector<Vec3>& source, const std::vector<Vec3>& target,
                              const std::vector<double>& weights = {});

}  // namespace fe::scanner
