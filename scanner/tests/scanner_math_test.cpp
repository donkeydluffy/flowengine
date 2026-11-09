// Scanner math: vectors and matrices, SO(3), rigid transforms, Jacobi eigen / SVD, Kabsch.
#include <cmath>
#include <cstddef>
#include <vector>

#include "doctest/doctest.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/random.h"

namespace {

using fe::scanner::Mat3;
using fe::scanner::Rng;
using fe::scanner::Vec3;

constexpr double kPi = 3.14159265358979323846;

double max_abs_diff(const Mat3& a, const Mat3& b) {
  double m = 0;
  for (std::size_t i = 0; i < 3; ++i) {
    for (std::size_t j = 0; j < 3; ++j) {
      m = std::max(m, std::abs(a(i, j) - b(i, j)));
    }
  }
  return m;
}

Mat3 random_matrix(Rng& rng) {
  Mat3 m;
  for (std::size_t i = 0; i < 3; ++i) {
    for (std::size_t j = 0; j < 3; ++j) {
      m(i, j) = rng.uniform(-10, 10);
    }
  }
  return m;
}

Vec3 random_unit(Rng& rng) {
  return fe::scanner::normalized({rng.normal(), rng.normal(), rng.normal()});
}

Mat3 random_rotation(Rng& rng) {
  return fe::scanner::so3_exp(random_unit(rng) * rng.uniform(0, kPi));
}

void check_orthonormal(const Mat3& m, double tolerance) {
  CHECK(max_abs_diff(fe::scanner::transpose(m) * m, Mat3::identity()) < tolerance);
}

}  // namespace

TEST_CASE("Mat3 inverse, determinant and products") {
  Rng rng(1);
  for (int i = 0; i < 100; ++i) {
    const Mat3 a = random_matrix(rng);
    Mat3 inv;
    REQUIRE(fe::scanner::invert(a, inv));
    CHECK(max_abs_diff(a * inv, Mat3::identity()) < 1e-10);
    CHECK(fe::scanner::determinant(a * inv) == doctest::Approx(1.0).epsilon(1e-10));
  }
  Mat3 singular = Mat3::outer({1, 2, 3}, {4, 5, 6});
  Mat3 out = Mat3::identity();
  CHECK_FALSE(fe::scanner::invert(singular, out, 1e-9));
  CHECK(max_abs_diff(out, Mat3::identity()) == 0);
  CHECK(fe::scanner::norm((Mat3::skew({1, 2, 3}) * Vec3{4, 5, 6}) -
                          fe::scanner::cross({1, 2, 3}, {4, 5, 6})) == 0);
}

TEST_CASE("symmetric eigen decomposition of known matrices") {
  // Tridiagonal [2 -1 0; -1 2 -1; 0 -1 2]: eigenvalues 2 + sqrt(2), 2, 2 - sqrt(2).
  Mat3 a;
  a.m = {{{2, -1, 0}, {-1, 2, -1}, {0, -1, 2}}};
  const fe::scanner::SymmetricEigen3 e = fe::scanner::symmetric_eigen(a);
  CHECK(e.values.x == doctest::Approx(2 + std::sqrt(2.0)).epsilon(1e-14));
  CHECK(e.values.y == doctest::Approx(2.0).epsilon(1e-14));
  CHECK(e.values.z == doctest::Approx(2 - std::sqrt(2.0)).epsilon(1e-14));
  check_orthonormal(e.vectors, 1e-14);
  CHECK(fe::scanner::determinant(e.vectors) == doctest::Approx(1.0));
  // The middle eigenvector is (1, 0, -1) / sqrt(2) up to sign.
  CHECK(std::abs(e.vectors(0, 1) * e.vectors(2, 1)) == doctest::Approx(0.5).epsilon(1e-12));

  const fe::scanner::SymmetricEigen3 d = fe::scanner::symmetric_eigen(Mat3::diagonal({1, 5, 3}));
  CHECK(d.values.x == 5);
  CHECK(d.values.y == 3);
  CHECK(d.values.z == 1);

  Rng rng(2);
  for (int i = 0; i < 200; ++i) {
    const Mat3 r = random_rotation(rng);
    const Vec3 values{rng.uniform(-5, 5), rng.uniform(-5, 5), rng.uniform(-5, 5)};
    const Mat3 s = r * Mat3::diagonal(values) * fe::scanner::transpose(r);
    const fe::scanner::SymmetricEigen3 se = fe::scanner::symmetric_eigen(s);
    check_orthonormal(se.vectors, 1e-12);
    CHECK(se.values.x >= se.values.y);
    CHECK(se.values.y >= se.values.z);
    const Mat3 back = se.vectors * Mat3::diagonal(se.values) * fe::scanner::transpose(se.vectors);
    CHECK(max_abs_diff(back, s) < 1e-12);
  }
}

TEST_CASE("3x3 SVD of known and random matrices") {
  const fe::scanner::Svd3 d = fe::scanner::svd(Mat3::diagonal({3, -2, 1}));
  CHECK(d.singular_values.x == doctest::Approx(3));
  CHECK(d.singular_values.y == doctest::Approx(2));
  CHECK(d.singular_values.z == doctest::Approx(1));

  // Known singular values through random orthogonal factors.
  Rng rng(3);
  for (int i = 0; i < 200; ++i) {
    const Mat3 u = random_rotation(rng);
    const Mat3 v = random_rotation(rng);
    const Mat3 a = u * Mat3::diagonal({7, 2.5, 0.01}) * fe::scanner::transpose(v);
    const fe::scanner::Svd3 s = fe::scanner::svd(a);
    CHECK(s.singular_values.x == doctest::Approx(7).epsilon(1e-12));
    CHECK(s.singular_values.y == doctest::Approx(2.5).epsilon(1e-12));
    CHECK(s.singular_values.z == doctest::Approx(0.01).epsilon(1e-9));
  }
  for (int i = 0; i < 500; ++i) {
    const Mat3 a = random_matrix(rng);
    const fe::scanner::Svd3 s = fe::scanner::svd(a);
    check_orthonormal(s.u, 1e-12);
    check_orthonormal(s.v, 1e-12);
    CHECK(s.singular_values.x >= s.singular_values.y);
    CHECK(s.singular_values.y >= s.singular_values.z);
    CHECK(s.singular_values.z >= 0);
    const Mat3 back = s.u * Mat3::diagonal(s.singular_values) * fe::scanner::transpose(s.v);
    CHECK(max_abs_diff(back, a) < 1e-11);
  }
  // Rank-deficient inputs still get orthonormal factors.
  for (const Mat3& a : {Mat3::outer({1, 2, 3}, {-1, 0.5, 2}), Mat3{},
                        Mat3::outer({1, 0, 0}, {0, 1, 0}) + Mat3::outer({0, 0, 1}, {1, 0, 0})}) {
    const fe::scanner::Svd3 s = fe::scanner::svd(a);
    check_orthonormal(s.u, 1e-12);
    check_orthonormal(s.v, 1e-12);
    const Mat3 back = s.u * Mat3::diagonal(s.singular_values) * fe::scanner::transpose(s.v);
    CHECK(max_abs_diff(back, a) < 1e-12);
  }
}

TEST_CASE("SO(3) exp/log and quaternion round trips") {
  Rng rng(4);
  std::vector<Vec3> vectors;
  for (int i = 0; i < 500; ++i) {
    vectors.push_back(random_unit(rng) * rng.uniform(0, kPi * 0.999));
  }
  vectors.push_back({0, 0, 0});
  vectors.push_back({1e-12, -2e-12, 0});
  vectors.push_back(random_unit(rng) * 1e-6);
  vectors.push_back(random_unit(rng) * (kPi - 1e-7));
  vectors.push_back(Vec3{0, 0, 1} * (kPi - 1e-9));
  for (const Vec3& w : vectors) {
    const Mat3 r = fe::scanner::so3_exp(w);
    check_orthonormal(r, 1e-14);
    CHECK(fe::scanner::determinant(r) == doctest::Approx(1.0).epsilon(1e-14));
    const Vec3 back = fe::scanner::so3_log(r);
    CHECK(fe::scanner::norm(back - w) < 1e-9);
    const fe::scanner::Quaternion q = fe::scanner::quaternion_from_matrix(r);
    CHECK(max_abs_diff(fe::scanner::matrix_from_quaternion(q), r) < 1e-14);
  }
  // Angle pi exactly: the axis is recovered up to sign.
  const Mat3 half_turn = fe::scanner::so3_exp(Vec3{0, 1, 0} * kPi);
  const Vec3 axis = fe::scanner::so3_log(half_turn);
  CHECK(std::abs(axis.y) == doctest::Approx(kPi).epsilon(1e-12));
  const Vec3 rotated = fe::scanner::so3_exp(Vec3{0, 0, kPi / 2}) * Vec3{1, 0, 0};
  CHECK(rotated.x == doctest::Approx(0).epsilon(1e-15));
  CHECK(rotated.y == doctest::Approx(1));
  // Quaternion products compose rotations.
  const Mat3 a = random_rotation(rng);
  const Mat3 b = random_rotation(rng);
  const fe::scanner::Quaternion qab =
      fe::scanner::quaternion_from_matrix(a) * fe::scanner::quaternion_from_matrix(b);
  CHECK(max_abs_diff(fe::scanner::matrix_from_quaternion(qab), a * b) < 1e-13);
}

TEST_CASE("rigid transforms compose and invert") {
  Rng rng(5);
  const fe::scanner::RigidTransform a{random_rotation(rng), {1, 2, 3}};
  const fe::scanner::RigidTransform b{random_rotation(rng), {-4, 0.5, 9}};
  const Vec3 x{0.3, -7, 2};
  CHECK(fe::scanner::norm((a * b).apply(x) - a.apply(b.apply(x))) < 1e-12);
  CHECK(fe::scanner::norm(a.inverse().apply(a.apply(x)) - x) < 1e-12);
  const fe::scanner::Mat4 m = a.matrix();
  const fe::scanner::Vec4 h = m * fe::scanner::Vec4{x.x, x.y, x.z, 1};
  CHECK(fe::scanner::norm(Vec3{h.x, h.y, h.z} - a.apply(x)) < 1e-12);
  CHECK(h.w == 1);
}

TEST_CASE("Kabsch recovers random rigid transforms") {
  Rng rng(6);
  for (int trial = 0; trial < 100; ++trial) {
    const fe::scanner::RigidTransform truth{
        random_rotation(rng),
        {rng.uniform(-500, 500), rng.uniform(-500, 500), rng.uniform(-500, 500)}};
    std::vector<Vec3> source;
    std::vector<Vec3> target;
    std::vector<Vec3> noisy;
    for (int i = 0; i < 40; ++i) {
      const Vec3 p{rng.uniform(-100, 100), rng.uniform(-100, 100), rng.uniform(-100, 100)};
      source.push_back(p);
      target.push_back(truth.apply(p));
      noisy.push_back(truth.apply(p) + Vec3{rng.normal(), rng.normal(), rng.normal()} * 0.01);
    }
    const fe::Result<fe::scanner::RigidTransform> exact = fe::scanner::kabsch(source, target);
    REQUIRE(exact.ok());
    CHECK(max_abs_diff(exact->rotation, truth.rotation) < 1e-12);
    CHECK(fe::scanner::norm(exact->translation - truth.translation) < 1e-9);

    const fe::Result<fe::scanner::RigidTransform> fit = fe::scanner::kabsch(source, noisy);
    REQUIRE(fit.ok());
    const double angle = fe::scanner::norm(
        fe::scanner::so3_log(fit->rotation * fe::scanner::transpose(truth.rotation)));
    CHECK(angle < 2e-4);  // 0.01 mm noise over a 100 mm cloud
    CHECK(fe::scanner::norm(fit->translation - truth.translation) < 0.02);

    // Weights: gross outliers with zero weight do not matter; the rest are exact.
    std::vector<Vec3> corrupted = target;
    std::vector<double> weights(source.size(), 1.0);
    for (std::size_t i = 0; i < 10; ++i) {
      corrupted[i] = corrupted[i] + Vec3{50, -80, 30};
      weights[i] = 0;
    }
    for (std::size_t i = 10; i < weights.size(); ++i) {
      weights[i] = rng.uniform(0.1, 3);
    }
    const fe::Result<fe::scanner::RigidTransform> weighted =
        fe::scanner::kabsch(source, corrupted, weights);
    REQUIRE(weighted.ok());
    CHECK(max_abs_diff(weighted->rotation, truth.rotation) < 1e-12);
    CHECK(fe::scanner::norm(weighted->translation - truth.translation) < 1e-9);
  }
}

TEST_CASE("Kabsch handles planar sets and rejects degenerate input") {
  Rng rng(7);
  const fe::scanner::RigidTransform truth{random_rotation(rng), {10, 20, 30}};
  std::vector<Vec3> source;
  std::vector<Vec3> target;
  for (int i = 0; i < 4; ++i) {
    const Vec3 p{rng.uniform(-10, 10), rng.uniform(-10, 10), 0};  // coplanar
    source.push_back(p);
    target.push_back(truth.apply(p));
  }
  const fe::Result<fe::scanner::RigidTransform> planar = fe::scanner::kabsch(source, target);
  REQUIRE(planar.ok());
  CHECK(fe::scanner::determinant(planar->rotation) == doctest::Approx(1.0));
  CHECK(max_abs_diff(planar->rotation, truth.rotation) < 1e-10);

  CHECK(fe::scanner::kabsch({{0, 0, 0}, {1, 0, 0}}, {{0, 0, 0}, {1, 0, 0}}).status().code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(fe::scanner::kabsch({{0, 0, 0}, {1, 0, 0}, {2, 0, 0}}, {{0, 0, 0}, {1, 0, 0}, {2, 0, 0}})
            .status()
            .code() == fe::StatusCode::FailedPrecondition);
  CHECK(fe::scanner::kabsch(source, target, {1, 1, -1, 1}).status().code() ==
        fe::StatusCode::InvalidArgument);
  CHECK(fe::scanner::kabsch(source, {target[0]}).status().code() ==
        fe::StatusCode::InvalidArgument);
}
