// The tracker's freeze exports and its restore (flowengine_scanner/tracking.h).
#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "binary_io.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/tracking.h"

namespace fe::scanner {
namespace {

using detail::check_end;
using detail::check_header;
using detail::kF64;
using detail::kU32;
using detail::kU64;
using detail::Reader;
using detail::Writer;

constexpr std::string_view kMapMagic = "FEMM";
constexpr std::string_view kObsMagic = "FEMO";
constexpr std::uint32_t kConfirmedFlag = 1;
constexpr std::size_t kMapMarkerBytes = kU32 + (4 * kF64) + (2 * kU32) + (2 * kU64);
constexpr std::size_t kKeyframeMinBytes = kU64 + (12 * kF64) + (2 * kU32);

}  // namespace

Status MarkerTracker::restore(std::uint32_t epoch, std::vector<MapMarker> markers,
                              std::vector<Keyframe> keyframes) {
  for (std::size_t i = 0; i < markers.size(); ++i) {
    if (markers[i].id != i) {
      return invalid_argument_error("tracking restore: marker IDs are not 0, 1, 2, ...");
    }
  }
  for (const Keyframe& k : keyframes) {
    for (const MarkerObservation& o : k.observations) {
      if (o.marker_id >= markers.size()) {
        return invalid_argument_error("tracking restore: a keyframe names an unknown marker");
      }
    }
  }
  reset();
  epoch_ = epoch;
  markers_ = std::move(markers);
  confirmed_ = static_cast<std::size_t>(std::count_if(
      markers_.begin(), markers_.end(), [](const MapMarker& m) { return m.confirmed; }));
  keyframes_ = std::move(keyframes);
  if (!keyframes_.empty()) {
    for (const MarkerObservation& o : keyframes_.back().observations) {
      keyframe_ids_.push_back(o.marker_id);
    }
    std::sort(keyframe_ids_.begin(), keyframe_ids_.end());
  }
  return {};
}

std::vector<std::uint8_t> encode_marker_map(const MarkerMapExport& map) {
  Writer w;
  w.reserve(16 + (map.markers.size() * kMapMarkerBytes));
  w.magic(kMapMagic);
  w.u32(kMarkerMapFormatVersion);
  w.u32(map.world_epoch);
  w.u32(static_cast<std::uint32_t>(map.markers.size()));
  for (const MapMarker& m : map.markers) {
    w.u32(m.id);
    w.vec3(m.position);
    w.f64(m.weight);
    w.u32(m.observations);
    w.u32(m.confirmed ? kConfirmedFlag : 0);
    w.u64(m.first_frame);
    w.u64(m.last_frame);
  }
  return w.take();
}

Result<MarkerMapExport> decode_marker_map(const std::uint8_t* data, std::size_t size) {
  Reader r(data, size);
  FE_RETURN_IF_ERROR(check_header(r, kMapMagic, kMarkerMapFormatVersion, "marker_map"));
  MarkerMapExport map;
  map.world_epoch = r.u32();
  const std::uint32_t count = r.u32();
  if (!r.ok() || count > r.remaining() / kMapMarkerBytes) {
    return invalid_argument_error("marker_map: count exceeds the data");
  }
  map.markers.resize(count);
  for (std::uint32_t i = 0; i < count; ++i) {
    MapMarker& m = map.markers[i];
    m.id = r.u32();
    m.position = r.vec3();
    m.weight = r.f64();
    m.observations = r.u32();
    const std::uint32_t flags = r.u32();
    m.first_frame = r.u64();
    m.last_frame = r.u64();
    if ((flags & ~kConfirmedFlag) != 0) {
      return invalid_argument_error("marker_map: unknown flags");
    }
    if (m.id != i) {
      return invalid_argument_error("marker_map: marker IDs out of order");
    }
    m.confirmed = (flags & kConfirmedFlag) != 0;
  }
  FE_RETURN_IF_ERROR(check_end(r, "marker_map"));
  return map;
}

std::vector<std::uint8_t> encode_marker_obs(const MarkerObsExport& obs) {
  Writer w;
  w.magic(kObsMagic);
  w.u32(kMarkerObsFormatVersion);
  w.u32(obs.world_epoch);
  w.u32(static_cast<std::uint32_t>(obs.keyframes.size()));
  for (const Keyframe& k : obs.keyframes) {
    w.u64(k.frame);
    w.transform(k.world_from_camera);
    w.u32(static_cast<std::uint32_t>(k.observations.size()));
    Markers3D markers;
    markers.frame = k.frame;
    for (const MarkerObservation& o : k.observations) {
      w.u32(o.marker_id);
      markers.markers.push_back(o.marker);
    }
    const std::vector<std::uint8_t> bytes = encode_markers3d(markers);
    w.u32(static_cast<std::uint32_t>(bytes.size()));
    w.raw(bytes.data(), bytes.size());
  }
  return w.take();
}

Result<MarkerObsExport> decode_marker_obs(const std::uint8_t* data, std::size_t size) {
  Reader r(data, size);
  FE_RETURN_IF_ERROR(check_header(r, kObsMagic, kMarkerObsFormatVersion, "marker_obs"));
  MarkerObsExport obs;
  obs.world_epoch = r.u32();
  const std::uint32_t count = r.u32();
  if (!r.ok() || count > r.remaining() / kKeyframeMinBytes) {
    return invalid_argument_error("marker_obs: keyframe count exceeds the data");
  }
  obs.keyframes.resize(count);
  for (Keyframe& k : obs.keyframes) {
    k.frame = r.u64();
    k.world_from_camera = r.transform();
    const std::uint32_t ids = r.u32();
    if (!r.ok() || ids > r.remaining() / kU32) {
      return invalid_argument_error("marker_obs: ID count exceeds the data");
    }
    std::vector<std::uint32_t> marker_ids(ids);
    for (std::uint32_t& id : marker_ids) {
      id = r.u32();
    }
    const std::uint32_t bytes = r.u32();
    const std::uint8_t* p = r.bytes(bytes);
    if (!r.ok() || p == nullptr) {
      return invalid_argument_error("marker_obs: truncated observations");
    }
    FE_ASSIGN_OR_RETURN(const Markers3D markers, decode_markers3d(p, bytes));
    if (markers.markers.size() != ids) {
      return invalid_argument_error("marker_obs: ID count differs from the observation count");
    }
    for (std::uint32_t i = 0; i < ids; ++i) {
      k.observations.push_back({marker_ids[i], markers.markers[i]});
    }
  }
  FE_RETURN_IF_ERROR(check_end(r, "marker_obs"));
  return obs;
}

}  // namespace fe::scanner
