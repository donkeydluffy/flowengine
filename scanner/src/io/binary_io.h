// Little-endian binary writer and bounds-checked reader shared by the scanner's versioned
// encodings (calibration, ground truth, payloads). Internal to fe_scanner.
#pragma once

#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/math.h"

namespace fe::scanner::detail {

inline constexpr std::size_t kF64 = 8;
inline constexpr std::size_t kU32 = 4;
inline constexpr std::size_t kU64 = 8;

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
  void raw(const std::uint8_t* data, std::size_t size) {
    if (size > 0) {
      bytes_.insert(bytes_.end(), data, data + size);
    }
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
  // The next `n` bytes in place (nullptr, and the reader fails, when fewer remain).
  const std::uint8_t* bytes(std::size_t n) {
    if (!take(n)) {
      return nullptr;
    }
    return data_ + pos_ - n;
  }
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

// Reads and checks the magic and the format version (1..supported).
inline Status check_header(Reader& reader, std::string_view magic, std::uint32_t supported,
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

// The reader consumed exactly its input.
inline Status check_end(const Reader& reader, std::string_view what) {
  if (!reader.ok()) {
    return invalid_argument_error(std::string(what) + ": truncated data");
  }
  if (reader.remaining() != 0) {
    return invalid_argument_error(std::string(what) + ": " + std::to_string(reader.remaining()) +
                                  " trailing bytes");
  }
  return {};
}

}  // namespace fe::scanner::detail
