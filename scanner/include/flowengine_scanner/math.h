// Fixed-size vectors and matrices (double) for the scanner: Vec2/3/4, Mat3, Mat4. Header-only
// value types with the usual arithmetic; matrices are row-major (m[row][col]).
#pragma once

#include <array>
#include <cmath>
#include <cstddef>

namespace fe::scanner {

struct Vec2 {
  double x = 0;
  double y = 0;

  // Precondition: i < 2 (any other index reads y).
  constexpr double operator[](std::size_t i) const noexcept { return i == 0 ? x : y; }
  constexpr double& operator[](std::size_t i) noexcept { return i == 0 ? x : y; }
};

struct Vec3 {
  double x = 0;
  double y = 0;
  double z = 0;

  // Precondition: i < 3 (any other index reads z).
  constexpr double operator[](std::size_t i) const noexcept {
    if (i == 0) {
      return x;
    }
    if (i == 1) {
      return y;
    }
    return z;
  }
  constexpr double& operator[](std::size_t i) noexcept {
    if (i == 0) {
      return x;
    }
    if (i == 1) {
      return y;
    }
    return z;
  }
};

struct Vec4 {
  double x = 0;
  double y = 0;
  double z = 0;
  double w = 0;

  // Precondition: i < 4 (any other index reads w).
  constexpr double operator[](std::size_t i) const noexcept {
    if (i == 0) {
      return x;
    }
    if (i == 1) {
      return y;
    }
    if (i == 2) {
      return z;
    }
    return w;
  }
  constexpr double& operator[](std::size_t i) noexcept {
    if (i == 0) {
      return x;
    }
    if (i == 1) {
      return y;
    }
    if (i == 2) {
      return z;
    }
    return w;
  }
};

constexpr Vec2 operator+(Vec2 a, Vec2 b) noexcept {
  return {a.x + b.x, a.y + b.y};
}
constexpr Vec2 operator-(Vec2 a, Vec2 b) noexcept {
  return {a.x - b.x, a.y - b.y};
}
constexpr Vec2 operator-(Vec2 a) noexcept {
  return {-a.x, -a.y};
}
constexpr Vec2 operator*(Vec2 a, double s) noexcept {
  return {a.x * s, a.y * s};
}
constexpr Vec2 operator*(double s, Vec2 a) noexcept {
  return {a.x * s, a.y * s};
}
constexpr Vec2 operator/(Vec2 a, double s) noexcept {
  return {a.x / s, a.y / s};
}
constexpr double dot(Vec2 a, Vec2 b) noexcept {
  return (a.x * b.x) + (a.y * b.y);
}
constexpr double cross(Vec2 a, Vec2 b) noexcept {
  return (a.x * b.y) - (a.y * b.x);
}
inline double norm(Vec2 a) noexcept {
  return std::sqrt(dot(a, a));
}

constexpr Vec3 operator+(Vec3 a, Vec3 b) noexcept {
  return {a.x + b.x, a.y + b.y, a.z + b.z};
}
constexpr Vec3 operator-(Vec3 a, Vec3 b) noexcept {
  return {a.x - b.x, a.y - b.y, a.z - b.z};
}
constexpr Vec3 operator-(Vec3 a) noexcept {
  return {-a.x, -a.y, -a.z};
}
constexpr Vec3 operator*(Vec3 a, double s) noexcept {
  return {a.x * s, a.y * s, a.z * s};
}
constexpr Vec3 operator*(double s, Vec3 a) noexcept {
  return {a.x * s, a.y * s, a.z * s};
}
constexpr Vec3 operator/(Vec3 a, double s) noexcept {
  return {a.x / s, a.y / s, a.z / s};
}
constexpr Vec3& operator+=(Vec3& a, Vec3 b) noexcept {
  return a = a + b;
}
constexpr Vec3& operator-=(Vec3& a, Vec3 b) noexcept {
  return a = a - b;
}
constexpr double dot(Vec3 a, Vec3 b) noexcept {
  return (a.x * b.x) + (a.y * b.y) + (a.z * b.z);
}
constexpr Vec3 cross(Vec3 a, Vec3 b) noexcept {
  return {(a.y * b.z) - (a.z * b.y), (a.z * b.x) - (a.x * b.z), (a.x * b.y) - (a.y * b.x)};
}
inline double norm(Vec3 a) noexcept {
  return std::sqrt(dot(a, a));
}
// `a` scaled to unit length; the zero vector stays zero.
inline Vec3 normalized(Vec3 a) noexcept {
  const double n = norm(a);
  return n > 0 ? a / n : a;
}

constexpr Vec4 operator+(Vec4 a, Vec4 b) noexcept {
  return {a.x + b.x, a.y + b.y, a.z + b.z, a.w + b.w};
}
constexpr Vec4 operator-(Vec4 a, Vec4 b) noexcept {
  return {a.x - b.x, a.y - b.y, a.z - b.z, a.w - b.w};
}
constexpr Vec4 operator*(Vec4 a, double s) noexcept {
  return {a.x * s, a.y * s, a.z * s, a.w * s};
}
constexpr double dot(Vec4 a, Vec4 b) noexcept {
  return (a.x * b.x) + (a.y * b.y) + (a.z * b.z) + (a.w * b.w);
}
inline double norm(Vec4 a) noexcept {
  return std::sqrt(dot(a, a));
}

struct Mat3 {
  std::array<std::array<double, 3>, 3> m{};

  static constexpr Mat3 identity() noexcept {
    Mat3 r;
    r.m[0][0] = 1;
    r.m[1][1] = 1;
    r.m[2][2] = 1;
    return r;
  }
  static constexpr Mat3 diagonal(Vec3 d) noexcept {
    Mat3 r;
    r.m[0][0] = d.x;
    r.m[1][1] = d.y;
    r.m[2][2] = d.z;
    return r;
  }
  // The matrix whose columns are `c0`, `c1`, `c2`.
  static constexpr Mat3 from_columns(Vec3 c0, Vec3 c1, Vec3 c2) noexcept {
    Mat3 r;
    for (std::size_t i = 0; i < 3; ++i) {
      r.m[i][0] = c0[i];
      r.m[i][1] = c1[i];
      r.m[i][2] = c2[i];
    }
    return r;
  }
  // a * b^T.
  static constexpr Mat3 outer(Vec3 a, Vec3 b) noexcept {
    Mat3 r;
    for (std::size_t i = 0; i < 3; ++i) {
      for (std::size_t j = 0; j < 3; ++j) {
        r.m[i][j] = a[i] * b[j];
      }
    }
    return r;
  }
  // The cross-product matrix: skew(w) * v == cross(w, v).
  static constexpr Mat3 skew(Vec3 w) noexcept {
    Mat3 r;
    r.m[0][1] = -w.z;
    r.m[0][2] = w.y;
    r.m[1][0] = w.z;
    r.m[1][2] = -w.x;
    r.m[2][0] = -w.y;
    r.m[2][1] = w.x;
    return r;
  }

  constexpr double operator()(std::size_t row, std::size_t col) const noexcept {
    return m[row][col];
  }
  constexpr double& operator()(std::size_t row, std::size_t col) noexcept { return m[row][col]; }
  constexpr Vec3 row(std::size_t i) const noexcept { return {m[i][0], m[i][1], m[i][2]}; }
  constexpr Vec3 col(std::size_t j) const noexcept { return {m[0][j], m[1][j], m[2][j]}; }
};

constexpr Mat3 operator*(const Mat3& a, const Mat3& b) noexcept {
  Mat3 r;
  for (std::size_t i = 0; i < 3; ++i) {
    for (std::size_t j = 0; j < 3; ++j) {
      r.m[i][j] = (a.m[i][0] * b.m[0][j]) + (a.m[i][1] * b.m[1][j]) + (a.m[i][2] * b.m[2][j]);
    }
  }
  return r;
}
constexpr Vec3 operator*(const Mat3& a, Vec3 v) noexcept {
  return {dot(a.row(0), v), dot(a.row(1), v), dot(a.row(2), v)};
}
constexpr Mat3 operator+(const Mat3& a, const Mat3& b) noexcept {
  Mat3 r;
  for (std::size_t i = 0; i < 3; ++i) {
    for (std::size_t j = 0; j < 3; ++j) {
      r.m[i][j] = a.m[i][j] + b.m[i][j];
    }
  }
  return r;
}
constexpr Mat3 operator-(const Mat3& a, const Mat3& b) noexcept {
  Mat3 r;
  for (std::size_t i = 0; i < 3; ++i) {
    for (std::size_t j = 0; j < 3; ++j) {
      r.m[i][j] = a.m[i][j] - b.m[i][j];
    }
  }
  return r;
}
constexpr Mat3 operator*(const Mat3& a, double s) noexcept {
  Mat3 r;
  for (std::size_t i = 0; i < 3; ++i) {
    for (std::size_t j = 0; j < 3; ++j) {
      r.m[i][j] = a.m[i][j] * s;
    }
  }
  return r;
}
constexpr Mat3 operator*(double s, const Mat3& a) noexcept {
  return a * s;
}

constexpr Mat3 transpose(const Mat3& a) noexcept {
  Mat3 r;
  for (std::size_t i = 0; i < 3; ++i) {
    for (std::size_t j = 0; j < 3; ++j) {
      r.m[i][j] = a.m[j][i];
    }
  }
  return r;
}
constexpr double determinant(const Mat3& a) noexcept {
  return dot(a.row(0), cross(a.row(1), a.row(2)));
}
constexpr double trace(const Mat3& a) noexcept {
  return a.m[0][0] + a.m[1][1] + a.m[2][2];
}
// Frobenius norm.
inline double frobenius_norm(const Mat3& a) noexcept {
  double s = 0;
  for (const auto& row : a.m) {
    for (const double v : row) {
      s += v * v;
    }
  }
  return std::sqrt(s);
}
// Inverse through the adjugate; false (and `out` untouched) when |det| <= `epsilon`.
inline bool invert(const Mat3& a, Mat3& out, double epsilon = 0) noexcept {
  const Vec3 r0 = a.row(0);
  const Vec3 r1 = a.row(1);
  const Vec3 r2 = a.row(2);
  const Vec3 c0 = cross(r1, r2);
  const Vec3 c1 = cross(r2, r0);
  const Vec3 c2 = cross(r0, r1);
  const double det = dot(r0, c0);
  if (!(std::abs(det) > epsilon)) {
    return false;
  }
  out = Mat3::from_columns(c0, c1, c2) * (1.0 / det);
  return true;
}

struct Mat4 {
  std::array<std::array<double, 4>, 4> m{};

  static constexpr Mat4 identity() noexcept {
    Mat4 r;
    for (std::size_t i = 0; i < 4; ++i) {
      r.m[i][i] = 1;
    }
    return r;
  }
  // The homogeneous transform [rotation translation; 0 0 0 1].
  static constexpr Mat4 from_rotation_translation(const Mat3& rotation, Vec3 translation) noexcept {
    Mat4 r = identity();
    for (std::size_t i = 0; i < 3; ++i) {
      for (std::size_t j = 0; j < 3; ++j) {
        r.m[i][j] = rotation.m[i][j];
      }
      r.m[i][3] = translation[i];
    }
    return r;
  }

  constexpr double operator()(std::size_t row, std::size_t col) const noexcept {
    return m[row][col];
  }
  constexpr double& operator()(std::size_t row, std::size_t col) noexcept { return m[row][col]; }
};

constexpr Mat4 operator*(const Mat4& a, const Mat4& b) noexcept {
  Mat4 r;
  for (std::size_t i = 0; i < 4; ++i) {
    for (std::size_t j = 0; j < 4; ++j) {
      double s = 0;
      for (std::size_t k = 0; k < 4; ++k) {
        s += a.m[i][k] * b.m[k][j];
      }
      r.m[i][j] = s;
    }
  }
  return r;
}
constexpr Vec4 operator*(const Mat4& a, Vec4 v) noexcept {
  Vec4 r;
  for (std::size_t i = 0; i < 4; ++i) {
    r[i] = (a.m[i][0] * v.x) + (a.m[i][1] * v.y) + (a.m[i][2] * v.z) + (a.m[i][3] * v.w);
  }
  return r;
}
constexpr Mat4 transpose(const Mat4& a) noexcept {
  Mat4 r;
  for (std::size_t i = 0; i < 4; ++i) {
    for (std::size_t j = 0; j < 4; ++j) {
      r.m[i][j] = a.m[j][i];
    }
  }
  return r;
}

}  // namespace fe::scanner
