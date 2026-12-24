#include "flowengine_scanner/payloads.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "binary_io.h"
#include "flowengine_scanner/math.h"

namespace fe::scanner {
namespace {

using detail::check_end;
using detail::check_header;
using detail::kF64;
using detail::kU32;
using detail::kU64;
using detail::Reader;
using detail::Writer;

constexpr std::string_view kStripesMagic = "FES2";
constexpr std::string_view kMarkers2DMagic = "FEM2";
constexpr std::string_view kPointsMagic = "FEP3";
constexpr std::string_view kMarkers3DMagic = "FEM3";
constexpr std::string_view kPosedMagic = "FEPF";
constexpr std::uint32_t kKeyframeFlag = 1U;
constexpr std::size_t kHeaderBytes = 8;
constexpr std::size_t kStripePointBytes = (6 * kF64) + kU32;
constexpr std::size_t kEllipseBytes = (6 * kF64) + kU32;
constexpr std::size_t kPointBytes = (4 * kF64) + kU32;
constexpr std::size_t kMarker3DBytes = (4 * kF64) + (2 * kEllipseBytes);

void write_ellipse(Writer& w, const Ellipse2D& e) {
  w.vec2(e.center);
  w.f64(e.semi_major);
  w.f64(e.semi_minor);
  w.f64(e.angle);
  w.f64(e.residual);
  w.u32(e.edge_points);
}

Ellipse2D read_ellipse(Reader& r) {
  Ellipse2D e;
  e.center = r.vec2();
  e.semi_major = r.f64();
  e.semi_minor = r.f64();
  e.angle = r.f64();
  e.residual = r.f64();
  e.edge_points = r.u32();
  return e;
}

// Reads a count and checks that `item_bytes`-sized items of that many fit in the input.
Result<std::uint32_t> read_count(Reader& r, std::size_t item_bytes, std::string_view what) {
  const std::uint32_t count = r.u32();
  if (!r.ok() || count > r.remaining() / item_bytes) {
    return invalid_argument_error(std::string(what) + ": truncated data or bad count");
  }
  return count;
}

Status read_ellipses(Reader& r, std::vector<Ellipse2D>& out) {
  FE_ASSIGN_OR_RETURN(const std::uint32_t count, read_count(r, kEllipseBytes, "markers2d"));
  out.reserve(count);
  for (std::uint32_t i = 0; i < count; ++i) {
    out.push_back(read_ellipse(r));
  }
  return {};
}

}  // namespace

std::vector<std::uint8_t> encode_stripes2d(const Stripes2D& stripes) {
  Writer w;
  w.reserve(kHeaderBytes + kU64 + (5 * kU32) + (stripes.points.size() * kStripePointBytes));
  w.magic(kStripesMagic);
  w.u32(kStripes2DFormatVersion);
  w.u64(stripes.frame);
  w.u32(stripes.camera);
  w.i32(stripes.width);
  w.i32(stripes.height);
  w.u32(stripes.segment_count);
  w.u32(static_cast<std::uint32_t>(stripes.points.size()));
  for (const StripePoint& p : stripes.points) {
    w.vec2(p.center);
    w.vec2(p.normal);
    w.f64(p.width);
    w.f64(p.strength);
    w.u32(p.segment);
  }
  return w.take();
}

Result<Stripes2D> decode_stripes2d(const std::uint8_t* data, std::size_t size) {
  constexpr std::string_view kWhat = "stripes2d";
  Reader r(data, size);
  FE_RETURN_IF_ERROR(check_header(r, kStripesMagic, kStripes2DFormatVersion, kWhat));
  Stripes2D s;
  s.frame = r.u64();
  s.camera = r.u32();
  s.width = r.i32();
  s.height = r.i32();
  s.segment_count = r.u32();
  if (r.ok() && s.camera != kLeftCamera && s.camera != kRightCamera) {
    return invalid_argument_error("stripes2d: bad camera " + std::to_string(s.camera));
  }
  FE_ASSIGN_OR_RETURN(const std::uint32_t count, read_count(r, kStripePointBytes, kWhat));
  s.points.resize(count);
  for (StripePoint& p : s.points) {
    p.center = r.vec2();
    p.normal = r.vec2();
    p.width = r.f64();
    p.strength = r.f64();
    p.segment = r.u32();
    if (p.segment >= s.segment_count) {
      return invalid_argument_error("stripes2d: segment " + std::to_string(p.segment) +
                                    " not below the segment count");
    }
  }
  FE_RETURN_IF_ERROR(check_end(r, kWhat));
  return s;
}

std::vector<std::uint8_t> encode_markers2d(const Markers2D& markers) {
  Writer w;
  w.reserve(kHeaderBytes + kU64 + (4 * kU32) +
            ((markers.left.size() + markers.right.size()) * kEllipseBytes));
  w.magic(kMarkers2DMagic);
  w.u32(kMarkers2DFormatVersion);
  w.u64(markers.frame);
  w.i32(markers.width);
  w.i32(markers.height);
  for (const std::vector<Ellipse2D>* side : {&markers.left, &markers.right}) {
    w.u32(static_cast<std::uint32_t>(side->size()));
    for (const Ellipse2D& e : *side) {
      write_ellipse(w, e);
    }
  }
  return w.take();
}

Result<Markers2D> decode_markers2d(const std::uint8_t* data, std::size_t size) {
  constexpr std::string_view kWhat = "markers2d";
  Reader r(data, size);
  FE_RETURN_IF_ERROR(check_header(r, kMarkers2DMagic, kMarkers2DFormatVersion, kWhat));
  Markers2D m;
  m.frame = r.u64();
  m.width = r.i32();
  m.height = r.i32();
  FE_RETURN_IF_ERROR(read_ellipses(r, m.left));
  FE_RETURN_IF_ERROR(read_ellipses(r, m.right));
  FE_RETURN_IF_ERROR(check_end(r, kWhat));
  return m;
}

std::vector<std::uint8_t> encode_points3d(const Points3D& points) {
  Writer w;
  w.reserve(kHeaderBytes + kU64 + kU32 + (points.points.size() * kPointBytes));
  w.magic(kPointsMagic);
  w.u32(kPoints3DFormatVersion);
  w.u64(points.frame);
  w.u32(static_cast<std::uint32_t>(points.points.size()));
  for (const LaserPoint3D& p : points.points) {
    w.vec3(p.point);
    w.u32(p.plane);
    w.f64(p.residual);
  }
  return w.take();
}

Result<Points3D> decode_points3d(const std::uint8_t* data, std::size_t size) {
  constexpr std::string_view kWhat = "points3d";
  Reader r(data, size);
  FE_RETURN_IF_ERROR(check_header(r, kPointsMagic, kPoints3DFormatVersion, kWhat));
  Points3D p;
  p.frame = r.u64();
  FE_ASSIGN_OR_RETURN(const std::uint32_t count, read_count(r, kPointBytes, kWhat));
  p.points.resize(count);
  for (LaserPoint3D& q : p.points) {
    q.point = r.vec3();
    q.plane = r.u32();
    q.residual = r.f64();
  }
  FE_RETURN_IF_ERROR(check_end(r, kWhat));
  return p;
}

Status check_points3d(const std::uint8_t* data, std::size_t size) {
  constexpr std::string_view kWhat = "points3d";
  Reader r(data, size);
  FE_RETURN_IF_ERROR(check_header(r, kPointsMagic, kPoints3DFormatVersion, kWhat));
  (void)r.u64();
  FE_ASSIGN_OR_RETURN(const std::uint32_t count, read_count(r, kPointBytes, kWhat));
  (void)r.bytes(static_cast<std::size_t>(count) * kPointBytes);
  return check_end(r, kWhat);
}

std::vector<std::uint8_t> encode_markers3d(const Markers3D& markers) {
  Writer w;
  w.reserve(kHeaderBytes + kU64 + kU32 + (markers.markers.size() * kMarker3DBytes));
  w.magic(kMarkers3DMagic);
  w.u32(kMarkers3DFormatVersion);
  w.u64(markers.frame);
  w.u32(static_cast<std::uint32_t>(markers.markers.size()));
  for (const Marker3D& m : markers.markers) {
    w.vec3(m.center);
    write_ellipse(w, m.left);
    write_ellipse(w, m.right);
    w.f64(m.epipolar_residual);
  }
  return w.take();
}

Result<Markers3D> decode_markers3d(const std::uint8_t* data, std::size_t size) {
  constexpr std::string_view kWhat = "markers3d";
  Reader r(data, size);
  FE_RETURN_IF_ERROR(check_header(r, kMarkers3DMagic, kMarkers3DFormatVersion, kWhat));
  Markers3D m;
  m.frame = r.u64();
  FE_ASSIGN_OR_RETURN(const std::uint32_t count, read_count(r, kMarker3DBytes, kWhat));
  m.markers.resize(count);
  for (Marker3D& q : m.markers) {
    q.center = r.vec3();
    q.left = read_ellipse(r);
    q.right = read_ellipse(r);
    q.epipolar_residual = r.f64();
  }
  FE_RETURN_IF_ERROR(check_end(r, kWhat));
  return m;
}

std::vector<std::uint8_t> encode_posed_frame(const PosedFrame& frame) {
  const std::vector<std::uint8_t> points = encode_points3d(frame.points);
  const std::vector<std::uint8_t> markers = encode_markers3d(frame.markers);
  return encode_posed_frame(frame.pose, points.data(), points.size(), markers.data(),
                            markers.size());
}

std::vector<std::uint8_t> encode_posed_frame(const FramePose& pose, const std::uint8_t* points3d,
                                             std::size_t points3d_size,
                                             const std::uint8_t* markers3d,
                                             std::size_t markers3d_size) {
  Writer w;
  w.reserve(kHeaderBytes + kU64 + (2 * kU32) + (13 * kF64) + (3 * kU32) +
            (pose.marker_ids.size() * kU32) + (2 * kU32) + points3d_size + markers3d_size);
  w.magic(kPosedMagic);
  w.u32(kPosedFrameFormatVersion);
  w.u64(pose.frame);
  w.u32(static_cast<std::uint32_t>(pose.status));
  w.u32(pose.world_epoch);
  w.transform(pose.world_from_camera);
  w.f64(pose.residual_mm);
  w.u32(pose.inliers);
  w.u32(pose.keyframe ? kKeyframeFlag : 0U);
  w.u32(static_cast<std::uint32_t>(pose.marker_ids.size()));
  for (const std::uint32_t id : pose.marker_ids) {
    w.u32(id);
  }
  w.u32(static_cast<std::uint32_t>(points3d_size));
  w.raw(points3d, points3d_size);
  w.u32(static_cast<std::uint32_t>(markers3d_size));
  w.raw(markers3d, markers3d_size);
  return w.take();
}

namespace {

// The fixed fields of a FramePose after the header (frame .. flags).
Status read_pose_fields(Reader& r, FramePose& p) {
  p.frame = r.u64();
  const std::uint32_t status = r.u32();
  p.world_epoch = r.u32();
  p.world_from_camera = r.transform();
  p.residual_mm = r.f64();
  p.inliers = r.u32();
  const std::uint32_t flags = r.u32();
  if (r.ok() && status > static_cast<std::uint32_t>(TrackingStatus::Relocalized)) {
    return invalid_argument_error("posed_frame: bad status " + std::to_string(status));
  }
  if (r.ok() && (flags & ~kKeyframeFlag) != 0) {
    return invalid_argument_error("posed_frame: unknown flags " + std::to_string(flags));
  }
  p.status = static_cast<TrackingStatus>(status);
  p.keyframe = (flags & kKeyframeFlag) != 0;
  return {};
}

// A length-prefixed nested encoding, decoded with `decode`.
template <typename T>
Status read_nested(Reader& r, Result<T> (*decode)(const std::uint8_t*, std::size_t), T& out) {
  FE_ASSIGN_OR_RETURN(const std::uint32_t bytes, read_count(r, 1, "posed_frame"));
  const std::uint8_t* nested = r.bytes(bytes);
  if (nested == nullptr) {
    return invalid_argument_error("posed_frame: truncated data");
  }
  Result<T> decoded = decode(nested, bytes);
  if (!decoded.ok()) {
    return invalid_argument_error("posed_frame: " + std::string(decoded.status().message()));
  }
  out = std::move(decoded).value();
  return {};
}

}  // namespace

Result<PosedFrame> decode_posed_frame(const std::uint8_t* data, std::size_t size) {
  constexpr std::string_view kWhat = "posed_frame";
  Reader r(data, size);
  FE_RETURN_IF_ERROR(check_header(r, kPosedMagic, kPosedFrameFormatVersion, kWhat));
  PosedFrame f;
  FramePose& p = f.pose;
  FE_RETURN_IF_ERROR(read_pose_fields(r, p));
  FE_ASSIGN_OR_RETURN(const std::uint32_t ids, read_count(r, kU32, kWhat));
  p.marker_ids.resize(ids);
  for (std::uint32_t& id : p.marker_ids) {
    id = r.u32();
  }
  FE_RETURN_IF_ERROR(read_nested(r, decode_points3d, f.points));
  FE_RETURN_IF_ERROR(read_nested(r, decode_markers3d, f.markers));
  FE_RETURN_IF_ERROR(check_end(r, kWhat));
  if (p.marker_ids.size() != f.markers.markers.size()) {
    return invalid_argument_error("posed_frame: " + std::to_string(p.marker_ids.size()) +
                                  " marker IDs for " + std::to_string(f.markers.markers.size()) +
                                  " markers");
  }
  return f;
}

}  // namespace fe::scanner
