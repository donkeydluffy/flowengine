#include "flowengine_scanner/payloads.h"

#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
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

}  // namespace fe::scanner
