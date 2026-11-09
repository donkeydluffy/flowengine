#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/math.h"

namespace fe::scanner {
namespace {

constexpr std::string_view kCalibrationMagic = "FESC";
constexpr std::string_view kGroundTruthMagic = "FEGT";
constexpr std::size_t kF64 = 8;
constexpr std::size_t kTransformBytes = 12 * kF64;
constexpr std::size_t kMarkerBytes = 4 + (14 * kF64);
constexpr std::size_t kLaserPointBytes = 4 + (11 * kF64);
constexpr std::size_t kGroundTruthHeaderBytes = 4 + 4 + 8 + 8 + kTransformBytes + 4 + 4;
constexpr std::size_t kReadChunk = 65536;
// Caps on decoded counts, so a corrupt count cannot ask for a huge allocation.
constexpr std::uint32_t kMaxPlanes = 4096;

class Writer {
 public:
  void magic(std::string_view m) {
    for (const char c : m) {
      bytes_.push_back(static_cast<std::uint8_t>(c));
    }
  }
  void u32(std::uint32_t v) {
    for (unsigned i = 0; i < 4; ++i) {
      bytes_.push_back(static_cast<std::uint8_t>((v >> (8U * i)) & 0xFFU));
    }
  }
  void i32(std::int32_t v) { u32(static_cast<std::uint32_t>(v)); }
  void u64(std::uint64_t v) {
    for (unsigned i = 0; i < 8; ++i) {
      bytes_.push_back(static_cast<std::uint8_t>((v >> (8U * i)) & 0xFFU));
    }
  }
  void f64(double v) {
    std::uint64_t bits = 0;
    std::memcpy(&bits, &v, sizeof bits);
    u64(bits);
  }
  void vec2(Vec2 v) {
    f64(v.x);
    f64(v.y);
  }
  void vec3(Vec3 v) {
    f64(v.x);
    f64(v.y);
    f64(v.z);
  }
  void transform(const RigidTransform& t) {
    for (std::size_t i = 0; i < 3; ++i) {
      for (std::size_t j = 0; j < 3; ++j) {
        f64(t.rotation(i, j));
      }
    }
    vec3(t.translation);
  }
  void camera(const CameraIntrinsics& c) {
    i32(c.width);
    i32(c.height);
    f64(c.fx);
    f64(c.fy);
    f64(c.cx);
    f64(c.cy);
    f64(c.distortion.k1);
    f64(c.distortion.k2);
    f64(c.distortion.p1);
    f64(c.distortion.p2);
    f64(c.distortion.k3);
  }
  std::vector<std::uint8_t> take() { return std::move(bytes_); }
  void reserve(std::size_t n) { bytes_.reserve(n); }

 private:
  std::vector<std::uint8_t> bytes_;
};

class Reader {
 public:
  Reader(const std::uint8_t* data, std::size_t size) : data_(data), size_(size) {}

  bool ok() const noexcept { return ok_; }
  std::size_t remaining() const noexcept { return size_ - pos_; }

  bool magic(std::string_view m) {
    if (!take(m.size())) {
      return false;
    }
    return std::memcmp(data_ + pos_ - m.size(), m.data(), m.size()) == 0;
  }
  std::uint32_t u32() {
    if (!take(4)) {
      return 0;
    }
    std::uint32_t v = 0;
    for (unsigned i = 0; i < 4; ++i) {
      v |= static_cast<std::uint32_t>(data_[pos_ - 4 + i]) << (8U * i);
    }
    return v;
  }
  std::int32_t i32() { return static_cast<std::int32_t>(u32()); }
  std::uint64_t u64() {
    if (!take(8)) {
      return 0;
    }
    std::uint64_t v = 0;
    for (unsigned i = 0; i < 8; ++i) {
      v |= static_cast<std::uint64_t>(data_[pos_ - 8 + i]) << (8U * i);
    }
    return v;
  }
  double f64() {
    const std::uint64_t bits = u64();
    double v = 0;
    std::memcpy(&v, &bits, sizeof v);
    return v;
  }
  Vec2 vec2() {
    const double x = f64();
    const double y = f64();
    return {x, y};
  }
  Vec3 vec3() {
    const double x = f64();
    const double y = f64();
    const double z = f64();
    return {x, y, z};
  }
  RigidTransform transform() {
    RigidTransform t;
    for (std::size_t i = 0; i < 3; ++i) {
      for (std::size_t j = 0; j < 3; ++j) {
        t.rotation(i, j) = f64();
      }
    }
    t.translation = vec3();
    return t;
  }
  CameraIntrinsics camera() {
    CameraIntrinsics c;
    c.width = i32();
    c.height = i32();
    c.fx = f64();
    c.fy = f64();
    c.cx = f64();
    c.cy = f64();
    c.distortion.k1 = f64();
    c.distortion.k2 = f64();
    c.distortion.p1 = f64();
    c.distortion.p2 = f64();
    c.distortion.k3 = f64();
    return c;
  }

 private:
  bool take(std::size_t n) {
    if (!ok_ || n > size_ - pos_) {
      ok_ = false;
      return false;
    }
    pos_ += n;
    return true;
  }

  const std::uint8_t* data_;
  std::size_t size_;
  std::size_t pos_ = 0;
  bool ok_ = true;
};

Status check_header(Reader& reader, std::string_view magic, std::uint32_t supported,
                    std::string_view what) {
  if (!reader.magic(magic)) {
    return invalid_argument_error(std::string(what) + ": bad magic (expected \"" +
                                  std::string(magic) + "\")");
  }
  const std::uint32_t version = reader.u32();
  if (!reader.ok()) {
    return invalid_argument_error(std::string(what) + ": truncated header");
  }
  if (version == 0 || version > supported) {
    return invalid_argument_error(std::string(what) + ": unsupported format version " +
                                  std::to_string(version));
  }
  return {};
}

Status check_end(const Reader& reader, std::string_view what) {
  if (!reader.ok()) {
    return invalid_argument_error(std::string(what) + ": truncated data");
  }
  if (reader.remaining() != 0) {
    return invalid_argument_error(std::string(what) + ": " + std::to_string(reader.remaining()) +
                                  " trailing bytes");
  }
  return {};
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

}  // namespace fe::scanner
