#include <cctype>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/status.h"

#include "binary_io.h"
#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/image.h"
#include "flowengine_scanner/math.h"

namespace fe::scanner {
namespace {

using detail::check_end;
using detail::check_header;
using detail::kF64;
using detail::Reader;
using detail::Writer;

constexpr std::string_view kCalibrationMagic = "FESC";
constexpr std::string_view kGroundTruthMagic = "FEGT";
constexpr std::size_t kTransformBytes = 12 * kF64;
constexpr std::size_t kMarkerBytes = 4 + (14 * kF64);
constexpr std::size_t kLaserPointBytes = 4 + (11 * kF64);
constexpr std::size_t kGroundTruthHeaderBytes = 4 + 4 + 8 + 8 + kTransformBytes + 4 + 4;
constexpr std::size_t kReadChunk = 65536;
// Caps on decoded counts, so a corrupt count cannot ask for a huge allocation.
constexpr std::uint32_t kMaxPlanes = 4096;
// Largest PGM side read_pgm accepts (the calibration's image size limit).
constexpr long kMaxPgmSide = 65536;

// Skips whitespace and '#' comments at `pos`, then reads a decimal number (at most
// kMaxPgmSide) into `out`.
bool pgm_number(long& out, const std::vector<std::uint8_t>& bytes, std::size_t& pos) {
  for (;;) {
    while (pos < bytes.size() && std::isspace(bytes[pos]) != 0) {
      ++pos;
    }
    if (pos >= bytes.size() || bytes[pos] != '#') {
      break;
    }
    while (pos < bytes.size() && bytes[pos] != '\n') {
      ++pos;
    }
  }
  long v = 0;
  const std::size_t start = pos;
  while (pos < bytes.size() && std::isdigit(bytes[pos]) != 0 && v <= kMaxPgmSide) {
    v = (v * 10) + (bytes[pos] - '0');
    ++pos;
  }
  out = v;
  return pos > start && v <= kMaxPgmSide;
}

struct FileCloser {
  void operator()(std::FILE* file) const noexcept {
    if (file != nullptr) {
      std::fclose(file);
    }
  }
};

}  // namespace

std::vector<std::uint8_t> encode_calibration(const StereoCalibration& calibration) {
  Writer w;
  w.magic(kCalibrationMagic);
  w.u32(kCalibrationFormatVersion);
  w.camera(calibration.left);
  w.camera(calibration.right);
  w.transform(calibration.right_from_left);
  w.u32(static_cast<std::uint32_t>(calibration.laser_planes.size()));
  for (const LaserPlane& plane : calibration.laser_planes) {
    w.vec3(plane.normal);
    w.f64(plane.offset);
  }
  return w.take();
}

Result<StereoCalibration> decode_calibration(const std::uint8_t* data, std::size_t size) {
  constexpr std::string_view kWhat = "calibration";
  Reader r(data, size);
  FE_RETURN_IF_ERROR(check_header(r, kCalibrationMagic, kCalibrationFormatVersion, kWhat));
  StereoCalibration c;
  c.left = r.camera();
  c.right = r.camera();
  c.right_from_left = r.transform();
  const std::uint32_t planes = r.u32();
  if (!r.ok() || planes > kMaxPlanes || planes > r.remaining() / (4 * kF64)) {
    return invalid_argument_error("calibration: truncated data or bad plane count");
  }
  c.laser_planes.reserve(planes);
  for (std::uint32_t i = 0; i < planes; ++i) {
    LaserPlane plane;
    plane.normal = r.vec3();
    plane.offset = r.f64();
    c.laser_planes.push_back(plane);
  }
  FE_RETURN_IF_ERROR(check_end(r, kWhat));
  return c;
}

std::size_t encoded_ground_truth_size(std::size_t markers, std::size_t laser_points) noexcept {
  return kGroundTruthHeaderBytes + (markers * kMarkerBytes) + (laser_points * kLaserPointBytes);
}

std::vector<std::uint8_t> encode_ground_truth(const FrameGroundTruth& truth) {
  Writer w;
  w.reserve(encoded_ground_truth_size(truth.markers.size(), truth.laser_points.size()));
  w.magic(kGroundTruthMagic);
  w.u32(kGroundTruthFormatVersion);
  w.u64(truth.frame);
  w.f64(truth.time_s);
  w.transform(truth.world_from_left);
  w.u32(static_cast<std::uint32_t>(truth.markers.size()));
  for (const MarkerTruth& m : truth.markers) {
    w.u32(m.id);
    w.vec3(m.center_world);
    w.vec3(m.normal_world);
    w.vec2(m.left.projected_center);
    w.vec2(m.left.ellipse_center);
    w.vec2(m.right.projected_center);
    w.vec2(m.right.ellipse_center);
  }
  w.u32(static_cast<std::uint32_t>(truth.laser_points.size()));
  for (const LaserPointTruth& p : truth.laser_points) {
    w.u32(p.plane);
    w.vec3(p.point_left);
    w.vec2(p.pixel_left);
    w.vec2(p.pixel_right);
    w.vec2(p.tangent_left);
    w.vec2(p.tangent_right);
  }
  return w.take();
}

Result<FrameGroundTruth> decode_ground_truth(const std::uint8_t* data, std::size_t size) {
  constexpr std::string_view kWhat = "ground truth";
  Reader r(data, size);
  FE_RETURN_IF_ERROR(check_header(r, kGroundTruthMagic, kGroundTruthFormatVersion, kWhat));
  FrameGroundTruth t;
  t.frame = r.u64();
  t.time_s = r.f64();
  t.world_from_left = r.transform();
  const std::uint32_t markers = r.u32();
  if (!r.ok() || markers > r.remaining() / kMarkerBytes) {
    return invalid_argument_error("ground truth: truncated data or bad marker count");
  }
  t.markers.resize(markers);
  for (MarkerTruth& m : t.markers) {
    m.id = r.u32();
    m.center_world = r.vec3();
    m.normal_world = r.vec3();
    m.left.projected_center = r.vec2();
    m.left.ellipse_center = r.vec2();
    m.right.projected_center = r.vec2();
    m.right.ellipse_center = r.vec2();
  }
  const std::uint32_t points = r.u32();
  if (!r.ok() || points > r.remaining() / kLaserPointBytes) {
    return invalid_argument_error("ground truth: truncated data or bad laser point count");
  }
  t.laser_points.resize(points);
  for (LaserPointTruth& p : t.laser_points) {
    p.plane = r.u32();
    p.point_left = r.vec3();
    p.pixel_left = r.vec2();
    p.pixel_right = r.vec2();
    p.tangent_left = r.vec2();
    p.tangent_right = r.vec2();
  }
  FE_RETURN_IF_ERROR(check_end(r, kWhat));
  return t;
}

Status write_file(const std::string& path, const std::vector<std::uint8_t>& bytes) {
  const std::unique_ptr<std::FILE, FileCloser> file(std::fopen(path.c_str(), "wb"));
  if (!file) {
    return {StatusCode::Unavailable, "cannot open '" + path + "' for writing"};
  }
  if (!bytes.empty() && std::fwrite(bytes.data(), 1, bytes.size(), file.get()) != bytes.size()) {
    return {StatusCode::Unavailable, "cannot write '" + path + "'"};
  }
  if (std::fflush(file.get()) != 0) {
    return {StatusCode::Unavailable, "cannot flush '" + path + "'"};
  }
  return {};
}

Result<std::vector<std::uint8_t>> read_file(const std::string& path) {
  const std::unique_ptr<std::FILE, FileCloser> file(std::fopen(path.c_str(), "rb"));
  if (!file) {
    return Status{StatusCode::Unavailable, "cannot open '" + path + "'"};
  }
  std::vector<std::uint8_t> bytes;
  for (;;) {
    const std::size_t old_size = bytes.size();
    bytes.resize(old_size + kReadChunk);
    const std::size_t n = std::fread(bytes.data() + old_size, 1, kReadChunk, file.get());
    bytes.resize(old_size + n);
    if (n < kReadChunk) {
      break;
    }
  }
  if (std::ferror(file.get()) != 0) {
    return Status{StatusCode::Unavailable, "cannot read '" + path + "'"};
  }
  return bytes;
}

Status write_pgm(const std::string& path, const GrayImage& image) {
  const std::string header =
      "P5\n" + std::to_string(image.width()) + " " + std::to_string(image.height()) + "\n255\n";
  std::vector<std::uint8_t> bytes(header.begin(), header.end());
  bytes.insert(bytes.end(), image.pixels().begin(), image.pixels().end());
  return write_file(path, bytes);
}

Result<GrayImage> read_pgm(const std::string& path) {
  FE_ASSIGN_OR_RETURN(const std::vector<std::uint8_t> bytes, read_file(path));
  const auto bad = [&path](const char* why) {
    return invalid_argument_error("'" + path + "': " + why);
  };
  std::size_t pos = 0;
  if (bytes.size() < 3 || bytes[0] != 'P' || bytes[1] != '5' || std::isspace(bytes[2]) == 0) {
    return bad("not a binary PGM (P5)");
  }
  pos = 2;
  long width = 0;
  long height = 0;
  long maxval = 0;
  if (!pgm_number(width, bytes, pos) || !pgm_number(height, bytes, pos) ||
      !pgm_number(maxval, bytes, pos) || width <= 0 || height <= 0) {
    return bad("bad PGM header");
  }
  if (maxval != 255) {
    return bad("only 8-bit PGM (maxval 255) is supported");
  }
  if (pos >= bytes.size() || std::isspace(bytes[pos]) == 0) {
    return bad("bad PGM header");
  }
  ++pos;
  const auto size = static_cast<std::size_t>(width) * static_cast<std::size_t>(height);
  if (bytes.size() - pos != size) {
    return bad("PGM pixel data does not match its size");
  }
  GrayImage image(static_cast<int>(width), static_cast<int>(height));
  std::memcpy(image.data(), bytes.data() + pos, size);
  return image;
}

}  // namespace fe::scanner
