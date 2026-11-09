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
#pragma once

#include <cstddef>
#include <string_view>

#include "flowengine/config.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "flowengine_scanner/simulator.h"

namespace fe::scanner {

inline constexpr std::string_view kSimSourceType = "scan.sim_source";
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
