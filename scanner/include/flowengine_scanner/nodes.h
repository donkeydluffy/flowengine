// Scanner node types (library fe_scanner). Registration is explicit (register_all), like
// fe::reference_nodes: static registrars would be dropped from a static library.
//
//   scan.sim_source  source (DedicatedThread, Stateless, SourceRecovery::Offset); renders
//                    the simulator's frames 0 .. frames-1 and emits one packet per frame on
//                    output "frames" (data type kFramesDataType):
//                      header.sequence      frame index
//                      header.event_time_ns frame index / fps
//                      payload 0 / 1        left / right 8-bit image, row-major, stride bytes
//                                           per row (metadata kWidthKey, kHeightKey,
//                                           kStrideKey)
//                      payload 2            encode_ground_truth() of the frame
//                    then ends its stream. Reports position offset = frames emitted, total =
//                    frames; a restored run resumes at the recorded offset (frames are a pure
//                    function of the configuration and the index). Parameters (all Cold):
//                      scene         Enum plane | sphere | box | test_part (test_part)
//                      ply_path      String: mesh file used instead of the preset ("")
//                      width, height Int image size (1600 x 1200)
//                      laser_planes  Int (7)
//                      frames        Int frames to emit (600)
//                      fps           Double (120)
//                      seed          Int (1): markers and noise
//                      noise         Double sensor noise sigma in DN (2)
//                    The calibration of the simulated rig is
//                    Simulator::create(*sim_source_config(values))->calibration().
//
// The recognition and reconstruction nodes (design §2.2, §2.3) are InstanceSerial and
// Stateless, with TrafficClass::Data ports; each output packet carries the sequence, event
// time and stream key of the packet it was computed from and one payload, the encoding of
// flowengine_scanner/payloads.h. A malformed input packet fails the run (InvalidArgument).
//
//   scan.laser_extract  input "frames" (kFramesDataType), output "stripes2d"
//                       (kStripes2DDataType): extract_stripes() of one camera's image.
//                       Parameters: camera Enum left | right (left; payload 0 / 1),
//                       workers Int (3).
//   scan.marker_detect  input "frames", output "markers2d" (kMarkers2DDataType):
//                       detect_markers() of both images. Parameter: workers Int (3).
//   scan.laser_recon    inputs "stripes_left", "stripes_right" (kStripes2DDataType) and
//                       "markers" (kMarkers2DDataType) in Input Group "frame": ExactKey on
//                       PacketField::sequence(), timeout 500 ms, MissingPolicy::DropIncomplete
//                       (a frame missing an input is dropped; InputGroupMetrics::incomplete
//                       counts it). Output "points3d" (kPoints3DDataType):
//                       reconstruct_laser(). Parameter: calibration_path String ("").
//   scan.marker_recon   input "markers", output "markers3d" (kMarkers3DDataType):
//                       reconstruct_markers(). Parameters: calibration_path String (""),
//                       marker_diameter_mm Double (6).
//
// workers: Thread Service threads (LifecycleContext::start_thread(), started in prepare())
// that share an image's row bands with the activation's thread; results do not depend on it.
//
// Calibration (both reconstruction nodes, in prepare()): the artifact bound to the Run Plan
// phase as "calibration" (memory content, or the file a file artifact names) when there is
// one, otherwise the file calibration_path; decoded with decode_calibration() and checked
// with validate_calibration() (scan.laser_recon needs at least one laser plane). Neither
// available: FailedPrecondition; a bad file or value: the decoder's or validator's error,
// prefixed with the source. An input whose image size differs from the calibration's fails
// the run.
#pragma once

#include <cstddef>
#include <string_view>

#include "flowengine/config.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "flowengine_scanner/simulator.h"

namespace fe::scanner {

inline constexpr std::string_view kSimSourceType = "scan.sim_source";
inline constexpr std::string_view kLaserExtractType = "scan.laser_extract";
inline constexpr std::string_view kMarkerDetectType = "scan.marker_detect";
inline constexpr std::string_view kLaserReconType = "scan.laser_recon";
inline constexpr std::string_view kMarkerReconType = "scan.marker_recon";
inline constexpr std::string_view kFramesDataType = "scan.frames";

inline constexpr std::size_t kLeftImagePayload = 0;
inline constexpr std::size_t kRightImagePayload = 1;
inline constexpr std::size_t kGroundTruthPayload = 2;

inline constexpr std::string_view kWidthKey = "scan.width";
inline constexpr std::string_view kHeightKey = "scan.height";
inline constexpr std::string_view kStrideKey = "scan.stride";

// The simulator configuration of a scan.sim_source instance with the resolved parameter
// `values` (missing parameters take their defaults). InvalidArgument for a bad scene name.
Result<SimulatorConfig> sim_source_config(const ParamSet& values);

// Registers every scanner node type in `registry`; AlreadyExists when one is already
// registered.
Status register_all(NodeRegistry& registry);

}  // namespace fe::scanner
