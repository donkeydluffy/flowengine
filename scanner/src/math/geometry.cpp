#include "flowengine_scanner/geometry.h"

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/math.h"

namespace fe::scanner {
namespace {

constexpr int kMaxJacobiSweeps = 64;

Vec3 vee(const Mat3& a) noexcept {
  return {a(2, 1) - a(1, 2), a(0, 2) - a(2, 0), a(1, 0) - a(0, 1)};
}

// Any unit vector orthogonal to the unit vector `a`.
Vec3 any_orthogonal(Vec3 a) noexcept {
  const Vec3 other = std::abs(a.x) < 0.9 ? Vec3{1, 0, 0} : Vec3{0, 1, 0};
  return normalized(cross(a, other));
}

void set_col(Mat3& m, std::size_t j, Vec3 c) noexcept {
  m(0, j) = c.x;
  m(1, j) = c.y;
  m(2, j) = c.z;
}

// One Jacobi rotation zeroing a(p, q): a <- J^T a J, v <- v J with J the rotation in the
// (p, q) plane.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
void jacobi_rotate(Mat3& a, Mat3& v, std::size_t p, std::size_t q) noexcept {
  const double apq = a(p, q);
  if (apq == 0) {
    return;
  }
  const double theta = (a(q, q) - a(p, p)) / (2.0 * apq);
  const double t = (theta >= 0 ? 1.0 : -1.0) / (std::abs(theta) + std::sqrt((theta * theta) + 1.0));
  const double c = 1.0 / std::sqrt((t * t) + 1.0);
  const double s = t * c;
  for (std::size_t k = 0; k < 3; ++k) {
    const double akp = a(k, p);
    const double akq = a(k, q);
    a(k, p) = (c * akp) - (s * akq);
    a(k, q) = (s * akp) + (c * akq);
  }
  for (std::size_t k = 0; k < 3; ++k) {
    const double apk = a(p, k);
    const double aqk = a(q, k);
    a(p, k) = (c * apk) - (s * aqk);
    a(q, k) = (s * apk) + (c * aqk);
  }
  for (std::size_t k = 0; k < 3; ++k) {
    const double vkp = v(k, p);
    const double vkq = v(k, q);
    v(k, p) = (c * vkp) - (s * vkq);
    v(k, q) = (s * vkp) + (c * vkq);
  }
}

}  // namespace

Mat3 so3_exp(Vec3 w) noexcept {
  const double theta2 = dot(w, w);
  const double theta = std::sqrt(theta2);
  double a = 0;  // sin(theta) / theta
  double b = 0;  // (1 - cos(theta)) / theta^2
  if (theta < 1e-4) {
    a = 1.0 - (theta2 / 6.0);
    b = 0.5 - (theta2 / 24.0);
  } else {
    a = std::sin(theta) / theta;
    b = (1.0 - std::cos(theta)) / theta2;
  }
  const Mat3 k = Mat3::skew(w);
  return Mat3::identity() + (k * a) + ((k * k) * b);
}

Vec3 so3_log(const Mat3& r) noexcept {
  const double cos_theta = std::clamp((trace(r) - 1.0) * 0.5, -1.0, 1.0);
  const Vec3 v = vee(r);  // 2 sin(theta) * axis
  if (cos_theta > 0.99) {
    // sin(theta) from the antisymmetric part is accurate here; theta / sin(theta) by series
    // near 0.
    const double sin_theta = 0.5 * norm(v);
    const double theta = std::atan2(sin_theta, cos_theta);
    const double scale =
        theta < 1e-4 ? 0.5 * (1.0 + (theta * theta / 6.0)) : theta / (2.0 * sin_theta);
    return v * scale;
  }
  // atan2 keeps the angle accurate near pi, where acos loses half the digits.
  const double sin_theta = 0.5 * norm(v);
  const double theta = std::atan2(sin_theta, cos_theta);
  if (cos_theta > -0.99) {
    return v * (theta / (2.0 * sin_theta));
  }
  // Near pi: (r + r^T) / 2 - cos(theta) I = (1 - cos(theta)) a a^T.
  const Mat3 sym = ((r + transpose(r)) * 0.5) - (Mat3::identity() * cos_theta);
  std::size_t best = 0;
  for (std::size_t i = 1; i < 3; ++i) {
    if (sym(i, i) > sym(best, best)) {
      best = i;
    }
  }
  Vec3 axis = normalized(sym.col(best));
  if (dot(axis, v) < 0) {
    axis = -axis;
  }
  return axis * theta;
}

Quaternion quaternion_from_matrix(const Mat3& r) noexcept {
  Quaternion q;
  const double tr = trace(r);
  if (tr > 0) {
    const double s = 2.0 * std::sqrt(tr + 1.0);
    q.w = 0.25 * s;
    q.x = (r(2, 1) - r(1, 2)) / s;
    q.y = (r(0, 2) - r(2, 0)) / s;
    q.z = (r(1, 0) - r(0, 1)) / s;
  } else if (r(0, 0) > r(1, 1) && r(0, 0) > r(2, 2)) {
    const double s = 2.0 * std::sqrt(1.0 + r(0, 0) - r(1, 1) - r(2, 2));
    q.w = (r(2, 1) - r(1, 2)) / s;
    q.x = 0.25 * s;
    q.y = (r(0, 1) + r(1, 0)) / s;
    q.z = (r(0, 2) + r(2, 0)) / s;
  } else if (r(1, 1) > r(2, 2)) {
    const double s = 2.0 * std::sqrt(1.0 + r(1, 1) - r(0, 0) - r(2, 2));
    q.w = (r(0, 2) - r(2, 0)) / s;
    q.x = (r(0, 1) + r(1, 0)) / s;
    q.y = 0.25 * s;
    q.z = (r(1, 2) + r(2, 1)) / s;
  } else {
    const double s = 2.0 * std::sqrt(1.0 + r(2, 2) - r(0, 0) - r(1, 1));
    q.w = (r(1, 0) - r(0, 1)) / s;
    q.x = (r(0, 2) + r(2, 0)) / s;
    q.y = (r(1, 2) + r(2, 1)) / s;
    q.z = 0.25 * s;
  }
  if (q.w < 0) {
    q = {-q.w, -q.x, -q.y, -q.z};
  }
  return q;
}

Mat3 matrix_from_quaternion(Quaternion q) noexcept {
  const double n = std::sqrt((q.w * q.w) + (q.x * q.x) + (q.y * q.y) + (q.z * q.z));
  if (n > 0) {
    q = {q.w / n, q.x / n, q.y / n, q.z / n};
  } else {
    return Mat3::identity();
  }
  Mat3 r;
  r(0, 0) = 1 - (2 * ((q.y * q.y) + (q.z * q.z)));
  r(0, 1) = 2 * ((q.x * q.y) - (q.z * q.w));
  r(0, 2) = 2 * ((q.x * q.z) + (q.y * q.w));
  r(1, 0) = 2 * ((q.x * q.y) + (q.z * q.w));
  r(1, 1) = 1 - (2 * ((q.x * q.x) + (q.z * q.z)));
  r(1, 2) = 2 * ((q.y * q.z) - (q.x * q.w));
  r(2, 0) = 2 * ((q.x * q.z) - (q.y * q.w));
  r(2, 1) = 2 * ((q.y * q.z) + (q.x * q.w));
  r(2, 2) = 1 - (2 * ((q.x * q.x) + (q.y * q.y)));
  return r;
}

Quaternion operator*(Quaternion a, Quaternion b) noexcept {
  return {(a.w * b.w) - (a.x * b.x) - (a.y * b.y) - (a.z * b.z),
          (a.w * b.x) + (a.x * b.w) + (a.y * b.z) - (a.z * b.y),
          (a.w * b.y) - (a.x * b.z) + (a.y * b.w) + (a.z * b.x),
          (a.w * b.z) + (a.x * b.y) - (a.y * b.x) + (a.z * b.w)};
}

SymmetricEigen3 symmetric_eigen(const Mat3& a_in) noexcept {
  Mat3 a = (a_in + transpose(a_in)) * 0.5;
  Mat3 v = Mat3::identity();
  for (int sweep = 0; sweep < kMaxJacobiSweeps; ++sweep) {
    const double off = std::abs(a(0, 1)) + std::abs(a(0, 2)) + std::abs(a(1, 2));
    const double diag = std::abs(a(0, 0)) + std::abs(a(1, 1)) + std::abs(a(2, 2));
    if (off <= 1e-300 || off <= 1e-17 * diag) {
      break;
    }
    for (std::size_t p = 0; p < 2; ++p) {
      for (std::size_t q = p + 1; q < 3; ++q) {
        jacobi_rotate(a, v, p, q);
      }
    }
  }
  std::array<std::size_t, 3> order{0, 1, 2};
  std::sort(order.begin(), order.end(),
            [&a](std::size_t i, std::size_t j) { return a(i, i) > a(j, j); });
  SymmetricEigen3 result;
  for (std::size_t i = 0; i < 3; ++i) {
    result.values[i] = a(order[i], order[i]);
    set_col(result.vectors, i, v.col(order[i]));
  }
  if (determinant(result.vectors) < 0) {
    set_col(result.vectors, 2, -result.vectors.col(2));
  }
  return result;
}

Svd3 svd(const Mat3& a) noexcept {
  std::array<Vec3, 3> u{a.col(0), a.col(1), a.col(2)};
  std::array<Vec3, 3> v{Vec3{1, 0, 0}, Vec3{0, 1, 0}, Vec3{0, 0, 1}};
  for (int sweep = 0; sweep < kMaxJacobiSweeps; ++sweep) {
    bool rotated = false;
    for (std::size_t p = 0; p < 2; ++p) {
      for (std::size_t q = p + 1; q < 3; ++q) {
        const double alpha = dot(u[p], u[p]);
        const double beta = dot(u[q], u[q]);
        const double gamma = dot(u[p], u[q]);
        if (gamma == 0 || std::abs(gamma) <= 1e-15 * std::sqrt(alpha * beta)) {
          continue;
        }
        rotated = true;
        const double zeta = (beta - alpha) / (2.0 * gamma);
        const double t =
            (zeta >= 0 ? 1.0 : -1.0) / (std::abs(zeta) + std::sqrt(1.0 + (zeta * zeta)));
        const double c = 1.0 / std::sqrt(1.0 + (t * t));
        const double s = c * t;
        const Vec3 up = u[p];
        const Vec3 uq = u[q];
        u[p] = (up * c) - (uq * s);
        u[q] = (up * s) + (uq * c);
        const Vec3 vp = v[p];
        const Vec3 vq = v[q];
        v[p] = (vp * c) - (vq * s);
        v[q] = (vp * s) + (vq * c);
      }
    }
    if (!rotated) {
      break;
    }
  }
  std::array<double, 3> sigma{norm(u[0]), norm(u[1]), norm(u[2])};
  std::array<std::size_t, 3> order{0, 1, 2};
  std::sort(order.begin(), order.end(),
            [&sigma](std::size_t i, std::size_t j) { return sigma[i] > sigma[j]; });
  Svd3 result;
  std::array<Vec3, 3> uc{};
  const double tolerance = sigma[order[0]] * 1e-13;
  std::size_t rank = 0;
  for (std::size_t i = 0; i < 3; ++i) {
    const std::size_t k = order[i];
    result.singular_values[i] = sigma[k];
    set_col(result.v, i, v[k]);
    if (sigma[k] > tolerance && sigma[k] > 0) {
      uc[i] = u[k] / sigma[k];
      ++rank;
    }
  }
  if (rank == 0) {
    uc = {Vec3{1, 0, 0}, Vec3{0, 1, 0}, Vec3{0, 0, 1}};
  } else if (rank == 1) {
    uc[1] = any_orthogonal(uc[0]);
    uc[2] = cross(uc[0], uc[1]);
  } else if (rank == 2) {
    uc[2] = normalized(cross(uc[0], uc[1]));
  }
  for (std::size_t i = 0; i < 3; ++i) {
    set_col(result.u, i, uc[i]);
  }
  return result;
}

Result<RigidTransform> kabsch(const std::vector<Vec3>& source, const std::vector<Vec3>& target,
                              const std::vector<double>& weights) {
  if (source.size() != target.size()) {
    return invalid_argument_error("kabsch: source has " + std::to_string(source.size()) +
                                  " points, target " + std::to_string(target.size()));
  }
  if (!weights.empty() && weights.size() != source.size()) {
    return invalid_argument_error("kabsch: expected one weight per point");
  }
  double total = 0;
  std::size_t weighted = 0;
  Vec3 cs;
  Vec3 ct;
  for (std::size_t i = 0; i < source.size(); ++i) {
    const double w = weights.empty() ? 1.0 : weights[i];
    if (!std::isfinite(w) || w < 0) {
      return invalid_argument_error("kabsch: weights must be finite and non-negative");
    }
    if (w > 0) {
      ++weighted;
    }
    total += w;
    cs += source[i] * w;
    ct += target[i] * w;
  }
  if (weighted < 3 || !(total > 0)) {
    return invalid_argument_error("kabsch: needs at least three weighted points");
  }
  cs = cs / total;
  ct = ct / total;
  Mat3 h;
  for (std::size_t i = 0; i < source.size(); ++i) {
    const double w = weights.empty() ? 1.0 : weights[i];
    h = h + (Mat3::outer(source[i] - cs, target[i] - ct) * w);
  }
  const Svd3 d = svd(h);
  if (!(d.singular_values[1] > 1e-12 * d.singular_values[0])) {
    return failed_precondition_error("kabsch: the weighted points are collinear");
  }
  const double sign = determinant(d.v * transpose(d.u)) < 0 ? -1.0 : 1.0;
  RigidTransform result;
  result.rotation = d.v * Mat3::diagonal({1, 1, sign}) * transpose(d.u);
  result.translation = ct - (result.rotation * cs);
  return result;
}

}  // namespace fe::scanner
