// Encodings of the P2 payloads (flowengine_scanner/payloads.h): round trips and rejections.
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/payloads.h"

namespace {

using fe::scanner::Ellipse2D;
using fe::scanner::Markers2D;
using fe::scanner::Markers3D;
using fe::scanner::Points3D;
using fe::scanner::Stripes2D;

Stripes2D sample_stripes() {
  Stripes2D s;
  s.frame = 0x0102030405060708ULL;
  s.camera = fe::scanner::kRightCamera;
  s.width = 1600;
  s.height = 1200;
  s.segment_count = 2;
  s.points.push_back({{10.25, -3.5}, {0.6, 0.8}, 1.3, 42.0, 0});
  s.points.push_back({{11.125, 7.0}, {-1.0, 0.0}, 0.9, 17.5, 1});
  return s;
}

Ellipse2D sample_ellipse(double x) {
  return {{x, 2.5}, 20.25, 9.5, -0.75, 0.0125, 140};
}

Markers2D sample_markers() {
  Markers2D m;
  m.frame = 77;
  m.width = 640;
  m.height = 480;
  m.left = {sample_ellipse(1.0), sample_ellipse(2.0)};
  m.right = {sample_ellipse(3.0)};
  return m;
}

Points3D sample_points() {
  Points3D p;
  p.frame = 9;
  p.points.push_back({{1.0, -2.0, 300.5}, 3, 0.002});
  p.points.push_back({{-4.0, 5.5, 299.0}, 6, 0.0});
  return p;
}

Markers3D sample_markers3d() {
  Markers3D m;
  m.frame = 11;
  m.markers.push_back({{1.5, 2.5, 310.0}, sample_ellipse(4.0), sample_ellipse(5.0), 0.03});
  return m;
}

bool same(const Ellipse2D& a, const Ellipse2D& b) {
  return a.center.x == b.center.x && a.center.y == b.center.y && a.semi_major == b.semi_major &&
         a.semi_minor == b.semi_minor && a.angle == b.angle && a.residual == b.residual &&
         a.edge_points == b.edge_points;
}

template <typename T, typename Decode>
void check_truncations_rejected(const std::vector<std::uint8_t>& bytes, Decode decode) {
  for (std::size_t n = 0; n < bytes.size(); ++n) {
    const fe::Result<T> r = decode(bytes.data(), n);
    CHECK_FALSE(r.ok());
  }
  std::vector<std::uint8_t> longer = bytes;
  longer.push_back(0);
  CHECK_FALSE(decode(longer.data(), longer.size()).ok());
  std::vector<std::uint8_t> bad_magic = bytes;
  bad_magic[0] ^= 0xFFU;
  CHECK_FALSE(decode(bad_magic.data(), bad_magic.size()).ok());
  std::vector<std::uint8_t> newer = bytes;
  newer[4] = 2;  // version, little-endian u32 after the magic
  CHECK_FALSE(decode(newer.data(), newer.size()).ok());
}

}  // namespace

TEST_CASE("stripes2d round trip and rejections") {
  const Stripes2D s = sample_stripes();
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_stripes2d(s);
  CHECK(std::memcmp(bytes.data(), "FES2", 4) == 0);
  const fe::Result<Stripes2D> d = fe::scanner::decode_stripes2d(bytes.data(), bytes.size());
  REQUIRE(d.ok());
  CHECK(d->frame == s.frame);
  CHECK(d->camera == s.camera);
  CHECK(d->width == s.width);
  CHECK(d->height == s.height);
  CHECK(d->segment_count == s.segment_count);
  REQUIRE(d->points.size() == s.points.size());
  for (std::size_t i = 0; i < s.points.size(); ++i) {
    CHECK(d->points[i].center.x == s.points[i].center.x);
    CHECK(d->points[i].center.y == s.points[i].center.y);
    CHECK(d->points[i].normal.x == s.points[i].normal.x);
    CHECK(d->points[i].normal.y == s.points[i].normal.y);
    CHECK(d->points[i].width == s.points[i].width);
    CHECK(d->points[i].strength == s.points[i].strength);
    CHECK(d->points[i].segment == s.points[i].segment);
  }
  check_truncations_rejected<Stripes2D>(bytes, fe::scanner::decode_stripes2d);

  Stripes2D bad_camera = s;
  bad_camera.camera = 2;
  const std::vector<std::uint8_t> b1 = fe::scanner::encode_stripes2d(bad_camera);
  CHECK_FALSE(fe::scanner::decode_stripes2d(b1.data(), b1.size()).ok());
  Stripes2D bad_segment = s;
  bad_segment.points[1].segment = 2;
  const std::vector<std::uint8_t> b2 = fe::scanner::encode_stripes2d(bad_segment);
  CHECK_FALSE(fe::scanner::decode_stripes2d(b2.data(), b2.size()).ok());
  // A point count larger than the input can hold.
  std::vector<std::uint8_t> huge = bytes;
  const std::size_t count_offset = 4 + 4 + 8 + 4 + 4 + 4 + 4;
  huge[count_offset + 3] = 0x7F;
  CHECK_FALSE(fe::scanner::decode_stripes2d(huge.data(), huge.size()).ok());
}

TEST_CASE("markers2d round trip and rejections") {
  const Markers2D m = sample_markers();
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_markers2d(m);
  CHECK(std::memcmp(bytes.data(), "FEM2", 4) == 0);
  const fe::Result<Markers2D> d = fe::scanner::decode_markers2d(bytes.data(), bytes.size());
  REQUIRE(d.ok());
  CHECK(d->frame == m.frame);
  CHECK(d->width == m.width);
  CHECK(d->height == m.height);
  REQUIRE(d->left.size() == 2);
  REQUIRE(d->right.size() == 1);
  CHECK(same(d->left[0], m.left[0]));
  CHECK(same(d->left[1], m.left[1]));
  CHECK(same(d->right[0], m.right[0]));
  check_truncations_rejected<Markers2D>(bytes, fe::scanner::decode_markers2d);
}

TEST_CASE("points3d round trip and rejections") {
  const Points3D p = sample_points();
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_points3d(p);
  CHECK(std::memcmp(bytes.data(), "FEP3", 4) == 0);
  const fe::Result<Points3D> d = fe::scanner::decode_points3d(bytes.data(), bytes.size());
  REQUIRE(d.ok());
  CHECK(d->frame == p.frame);
  REQUIRE(d->points.size() == 2);
  for (std::size_t i = 0; i < 2; ++i) {
    CHECK(d->points[i].point.x == p.points[i].point.x);
    CHECK(d->points[i].point.y == p.points[i].point.y);
    CHECK(d->points[i].point.z == p.points[i].point.z);
    CHECK(d->points[i].plane == p.points[i].plane);
    CHECK(d->points[i].residual == p.points[i].residual);
  }
  check_truncations_rejected<Points3D>(bytes, fe::scanner::decode_points3d);
  // An empty frame round-trips too.
  const std::vector<std::uint8_t> empty = fe::scanner::encode_points3d(Points3D{});
  const fe::Result<Points3D> e = fe::scanner::decode_points3d(empty.data(), empty.size());
  REQUIRE(e.ok());
  CHECK(e->points.empty());
}

TEST_CASE("markers3d round trip and rejections") {
  const Markers3D m = sample_markers3d();
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_markers3d(m);
  CHECK(std::memcmp(bytes.data(), "FEM3", 4) == 0);
  const fe::Result<Markers3D> d = fe::scanner::decode_markers3d(bytes.data(), bytes.size());
  REQUIRE(d.ok());
  CHECK(d->frame == m.frame);
  REQUIRE(d->markers.size() == 1);
  CHECK(d->markers[0].center.x == m.markers[0].center.x);
  CHECK(d->markers[0].center.y == m.markers[0].center.y);
  CHECK(d->markers[0].center.z == m.markers[0].center.z);
  CHECK(same(d->markers[0].left, m.markers[0].left));
  CHECK(same(d->markers[0].right, m.markers[0].right));
  CHECK(d->markers[0].epipolar_residual == m.markers[0].epipolar_residual);
  check_truncations_rejected<Markers3D>(bytes, fe::scanner::decode_markers3d);
}

TEST_CASE("check_points3d accepts exactly what decode_points3d accepts") {
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_points3d(sample_points());
  CHECK(fe::scanner::check_points3d(bytes.data(), bytes.size()).ok());
  for (std::size_t n = 0; n < bytes.size(); ++n) {
    CHECK_FALSE(fe::scanner::check_points3d(bytes.data(), n).ok());
  }
  std::vector<std::uint8_t> longer = bytes;
  longer.push_back(0);
  CHECK_FALSE(fe::scanner::check_points3d(longer.data(), longer.size()).ok());
  std::vector<std::uint8_t> newer = bytes;
  newer[4] = 2;
  CHECK_FALSE(fe::scanner::check_points3d(newer.data(), newer.size()).ok());
  std::vector<std::uint8_t> huge = bytes;
  huge[4 + 4 + 8 + 3] = 0x7F;
  CHECK_FALSE(fe::scanner::check_points3d(huge.data(), huge.size()).ok());
}

TEST_CASE("posed_frame round trip and rejections") {
  fe::scanner::PosedFrame f;
  f.pose.frame = 0x0A0B0C0D0E0F1011ULL;
  f.pose.status = fe::scanner::TrackingStatus::Relocalized;
  f.pose.world_epoch = 3;
  f.pose.world_from_camera.rotation = fe::scanner::so3_exp({0.1, -0.2, 0.3});
  f.pose.world_from_camera.translation = {1.5, -2.25, 300.125};
  f.pose.residual_mm = 0.0123;
  f.pose.inliers = 17;
  f.pose.keyframe = true;
  f.points = sample_points();
  f.markers = sample_markers3d();
  f.markers.markers.push_back(f.markers.markers[0]);
  f.pose.marker_ids = {42, fe::scanner::kNoMarkerId};
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_posed_frame(f);
  CHECK(std::memcmp(bytes.data(), "FEPF", 4) == 0);
  // The pre-encoded overload writes the same bytes.
  const std::vector<std::uint8_t> points = fe::scanner::encode_points3d(f.points);
  const std::vector<std::uint8_t> markers = fe::scanner::encode_markers3d(f.markers);
  CHECK(fe::scanner::encode_posed_frame(f.pose, points.data(), points.size(), markers.data(),
                                        markers.size()) == bytes);
  const fe::Result<fe::scanner::PosedFrame> d =
      fe::scanner::decode_posed_frame(bytes.data(), bytes.size());
  REQUIRE(d.ok());
  CHECK(d->pose.frame == f.pose.frame);
  CHECK(d->pose.status == f.pose.status);
  CHECK(d->pose.world_epoch == 3);
  for (std::size_t i = 0; i < 3; ++i) {
    for (std::size_t j = 0; j < 3; ++j) {
      CHECK(d->pose.world_from_camera.rotation(i, j) == f.pose.world_from_camera.rotation(i, j));
    }
  }
  CHECK(d->pose.world_from_camera.translation.z == 300.125);
  CHECK(d->pose.residual_mm == f.pose.residual_mm);
  CHECK(d->pose.inliers == 17);
  CHECK(d->pose.keyframe);
  CHECK(d->pose.marker_ids == f.pose.marker_ids);
  CHECK(fe::scanner::encode_points3d(d->points) == points);
  CHECK(fe::scanner::encode_markers3d(d->markers) == markers);
  check_truncations_rejected<fe::scanner::PosedFrame>(bytes, fe::scanner::decode_posed_frame);

  // A lost frame without points or markers.
  fe::scanner::PosedFrame lost;
  const std::vector<std::uint8_t> empty = fe::scanner::encode_posed_frame(lost);
  const fe::Result<fe::scanner::PosedFrame> e =
      fe::scanner::decode_posed_frame(empty.data(), empty.size());
  REQUIRE(e.ok());
  CHECK(e->pose.status == fe::scanner::TrackingStatus::Lost);
  CHECK_FALSE(e->pose.keyframe);

  // Rejections: status, flags, ID count, nested encodings.
  const std::size_t status_offset = 4 + 4 + 8;
  const std::size_t flags_offset = status_offset + 4 + 4 + (12 * 8) + 8 + 4;
  std::vector<std::uint8_t> bad = bytes;
  bad[status_offset] = 3;
  CHECK_FALSE(fe::scanner::decode_posed_frame(bad.data(), bad.size()).ok());
  bad = bytes;
  bad[flags_offset] = 2;
  CHECK_FALSE(fe::scanner::decode_posed_frame(bad.data(), bad.size()).ok());
  fe::scanner::PosedFrame mismatch = f;
  mismatch.pose.marker_ids.pop_back();
  const std::vector<std::uint8_t> m1 = fe::scanner::encode_posed_frame(mismatch);
  CHECK_FALSE(fe::scanner::decode_posed_frame(m1.data(), m1.size()).ok());
  std::vector<std::uint8_t> bad_points(points);
  bad_points[0] ^= 0xFFU;
  const std::vector<std::uint8_t> m2 = fe::scanner::encode_posed_frame(
      f.pose, bad_points.data(), bad_points.size(), markers.data(), markers.size());
  const fe::Result<fe::scanner::PosedFrame> r2 =
      fe::scanner::decode_posed_frame(m2.data(), m2.size());
  REQUIRE_FALSE(r2.ok());
  CHECK(r2.status().to_string().find("points3d") != std::string::npos);
}
