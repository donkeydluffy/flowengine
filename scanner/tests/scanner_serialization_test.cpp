// Versioned little-endian encodings of the calibration and the per-frame ground truth.
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "doctest/doctest.h"
#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/image.h"
#include "flowengine_scanner/math.h"

namespace {

using fe::scanner::Vec2;
using fe::scanner::Vec3;

fe::scanner::StereoCalibration sample_calibration() {
  fe::scanner::StereoCalibration c;
  c.left = {1600, 1200, 2000.5, 2001.25, 799.5, 600.125, {-0.08, 0.12, 0.0005, -0.0003, 0.01}};
  c.right = {1600, 1200, 1999.0, 1998.5, 801.0, 598.0, {-0.07, 0.1, -0.0004, 0.0002, 0}};
  c.right_from_left = {fe::scanner::so3_exp({0.01, -0.6, 0.002}), {-190.1, 0.3, 61.7}};
  c.laser_planes = {{fe::scanner::normalized({0.9, -0.1, 0.2}), 12.5},
                    {fe::scanner::normalized({-0.4, 0.8, 0.1}), -3.25}};
  return c;
}

fe::scanner::FrameGroundTruth sample_truth() {
  fe::scanner::FrameGroundTruth t;
  t.frame = 123456789012ULL;
  t.time_s = 1028.80657;
  t.world_from_left = {fe::scanner::so3_exp({1.0, 0.5, -0.25}), {100, -200, 300.5}};
  t.markers.push_back({7,
                       {1.5, 2.5, 3.5},
                       {0, 0, 1},
                       {{10.25, 20.5}, {10.3, 20.4}},
                       {{30.125, 40.0625}, {30.2, 40.1}}});
  t.markers.push_back({9, {-1, -2, -3}, {0, 1, 0}, {{1, 2}, {3, 4}}, {{5, 6}, {7, 8}}});
  t.laser_points.push_back(
      {3, {4, 5, 6}, {100.5, 200.25}, {300.125, 400.0625}, {0.6, 0.8}, {-0.8, 0.6}});
  return t;
}

bool same(const fe::scanner::CameraIntrinsics& a, const fe::scanner::CameraIntrinsics& b) {
  return a.width == b.width && a.height == b.height && a.fx == b.fx && a.fy == b.fy &&
         a.cx == b.cx && a.cy == b.cy && a.distortion.k1 == b.distortion.k1 &&
         a.distortion.k2 == b.distortion.k2 && a.distortion.p1 == b.distortion.p1 &&
         a.distortion.p2 == b.distortion.p2 && a.distortion.k3 == b.distortion.k3;
}

bool same(const fe::scanner::RigidTransform& a, const fe::scanner::RigidTransform& b) {
  return a.rotation.m == b.rotation.m && a.translation.x == b.translation.x &&
         a.translation.y == b.translation.y && a.translation.z == b.translation.z;
}

bool same(Vec2 a, Vec2 b) {
  return a.x == b.x && a.y == b.y;
}
bool same(Vec3 a, Vec3 b) {
  return a.x == b.x && a.y == b.y && a.z == b.z;
}

}  // namespace

TEST_CASE("calibration round trip is exact") {
  const fe::scanner::StereoCalibration c = sample_calibration();
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_calibration(c);
  // Magic and version, little-endian.
  REQUIRE(bytes.size() > 8);
  CHECK(std::string(bytes.begin(), bytes.begin() + 4) == "FESC");
  CHECK(bytes[4] == 1);
  CHECK(bytes[5] == 0);
  const fe::Result<fe::scanner::StereoCalibration> back =
      fe::scanner::decode_calibration(bytes.data(), bytes.size());
  REQUIRE(back.ok());
  CHECK(same(back->left, c.left));
  CHECK(same(back->right, c.right));
  CHECK(same(back->right_from_left, c.right_from_left));
  REQUIRE(back->laser_planes.size() == 2);
  for (std::size_t i = 0; i < 2; ++i) {
    CHECK(same(back->laser_planes[i].normal, c.laser_planes[i].normal));
    CHECK(back->laser_planes[i].offset == c.laser_planes[i].offset);
  }
  // Byte-exact re-encoding.
  CHECK(fe::scanner::encode_calibration(*back) == bytes);
}

TEST_CASE("ground truth round trip is exact") {
  const fe::scanner::FrameGroundTruth t = sample_truth();
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_ground_truth(t);
  CHECK(bytes.size() == fe::scanner::encoded_ground_truth_size(2, 1));
  CHECK(std::string(bytes.begin(), bytes.begin() + 4) == "FEGT");
  const fe::Result<fe::scanner::FrameGroundTruth> back =
      fe::scanner::decode_ground_truth(bytes.data(), bytes.size());
  REQUIRE(back.ok());
  CHECK(back->frame == t.frame);
  CHECK(back->time_s == t.time_s);
  CHECK(same(back->world_from_left, t.world_from_left));
  REQUIRE(back->markers.size() == 2);
  CHECK(back->markers[0].id == 7);
  CHECK(same(back->markers[0].center_world, t.markers[0].center_world));
  CHECK(same(back->markers[0].left.ellipse_center, t.markers[0].left.ellipse_center));
  CHECK(same(back->markers[0].right.projected_center, t.markers[0].right.projected_center));
  REQUIRE(back->laser_points.size() == 1);
  CHECK(back->laser_points[0].plane == 3);
  CHECK(same(back->laser_points[0].pixel_right, t.laser_points[0].pixel_right));
  CHECK(same(back->laser_points[0].tangent_left, t.laser_points[0].tangent_left));
  CHECK(fe::scanner::encode_ground_truth(*back) == bytes);

  const fe::scanner::FrameGroundTruth empty;
  const std::vector<std::uint8_t> empty_bytes = fe::scanner::encode_ground_truth(empty);
  CHECK(empty_bytes.size() == fe::scanner::encoded_ground_truth_size(0, 0));
  CHECK(fe::scanner::decode_ground_truth(empty_bytes.data(), empty_bytes.size()).ok());
}

TEST_CASE("decoders reject malformed input") {
  const std::vector<std::uint8_t> calibration =
      fe::scanner::encode_calibration(sample_calibration());
  const std::vector<std::uint8_t> truth = fe::scanner::encode_ground_truth(sample_truth());
  // Every truncation fails.
  for (std::size_t n = 0; n < calibration.size(); ++n) {
    CHECK_FALSE(fe::scanner::decode_calibration(calibration.data(), n).ok());
  }
  for (std::size_t n = 0; n < truth.size(); ++n) {
    CHECK_FALSE(fe::scanner::decode_ground_truth(truth.data(), n).ok());
  }
  // Trailing bytes.
  std::vector<std::uint8_t> longer = truth;
  longer.push_back(0);
  CHECK_FALSE(fe::scanner::decode_ground_truth(longer.data(), longer.size()).ok());
  // Wrong magic: the two formats are not interchangeable.
  CHECK_FALSE(fe::scanner::decode_ground_truth(calibration.data(), calibration.size()).ok());
  CHECK_FALSE(fe::scanner::decode_calibration(truth.data(), truth.size()).ok());
  // A newer version.
  std::vector<std::uint8_t> newer = calibration;
  newer[4] = 2;
  const fe::Result<fe::scanner::StereoCalibration> rejected =
      fe::scanner::decode_calibration(newer.data(), newer.size());
  CHECK(rejected.status().code() == fe::StatusCode::InvalidArgument);
  CHECK(rejected.status().message().find("version 2") != std::string::npos);
  // A corrupt count larger than the data.
  std::vector<std::uint8_t> huge = truth;
  const std::size_t marker_count_offset = 4 + 4 + 8 + 8 + (12 * 8);
  huge[marker_count_offset + 3] = 0x7F;
  CHECK_FALSE(fe::scanner::decode_ground_truth(huge.data(), huge.size()).ok());
}

TEST_CASE("files round trip") {
  const std::string path = "scanner_serialization_test.bin";
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_calibration(sample_calibration());
  REQUIRE(fe::scanner::write_file(path, bytes).ok());
  const fe::Result<std::vector<std::uint8_t>> read = fe::scanner::read_file(path);
  REQUIRE(read.ok());
  CHECK(*read == bytes);
  std::remove(path.c_str());
  CHECK(fe::scanner::read_file(path).status().code() == fe::StatusCode::Unavailable);
}

TEST_CASE("PGM files round trip") {
  const std::string path = "scanner_serialization_test.pgm";
  fe::scanner::GrayImage image(5, 3);
  for (int y = 0; y < 3; ++y) {
    for (int x = 0; x < 5; ++x) {
      image.at(x, y) = static_cast<std::uint8_t>((y * 5) + x + 10);
    }
  }
  REQUIRE(fe::scanner::write_pgm(path, image).ok());
  const fe::Result<fe::scanner::GrayImage> read = fe::scanner::read_pgm(path);
  REQUIRE(read.ok());
  CHECK(read->width() == 5);
  CHECK(read->height() == 3);
  CHECK(read->pixels() == image.pixels());
  // A header comment is accepted.
  const std::string header = "P5\n# comment\n5 3\n255\n";
  std::vector<std::uint8_t> bytes(header.begin(), header.end());
  bytes.insert(bytes.end(), image.pixels().begin(), image.pixels().end());
  REQUIRE(fe::scanner::write_file(path, bytes).ok());
  CHECK(fe::scanner::read_pgm(path).ok());
  // Rejected: short or long pixel data, another format, 16-bit, a missing or huge size.
  const auto rejected = [&](const std::string& text, std::size_t pixels) {
    std::vector<std::uint8_t> b(text.begin(), text.end());
    b.insert(b.end(), pixels, 7);
    REQUIRE(fe::scanner::write_file(path, b).ok());
    return fe::scanner::read_pgm(path).status().code() == fe::StatusCode::InvalidArgument;
  };
  CHECK(rejected("P5\n5 3\n255\n", 14));
  CHECK(rejected("P5\n5 3\n255\n", 16));
  CHECK(rejected("P2\n5 3\n255\n", 15));
  CHECK(rejected("P5\n5 3\n65535\n", 30));
  CHECK(rejected("P5\n5\n", 15));
  CHECK(rejected("P51 1 255\n", 1));  // no whitespace after the magic
  CHECK(rejected("P5\n99999999999 3\n255\n", 15));
  std::remove(path.c_str());
  CHECK(fe::scanner::read_pgm(path).status().code() == fe::StatusCode::Unavailable);
}
