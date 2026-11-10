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
//   scan.tracking       inputs "points3d" (kPoints3DDataType) and "markers3d"
//                       (kMarkers3DDataType) in Input Group "frame": ExactKey on
//                       PacketField::sequence(), timeout 500 ms, DropIncomplete (a frame
//                       whose other half does not arrive in time is dropped and counted in
//                       InputGroupMetrics::incomplete / timeouts). Output "posed_frame"
//                       (kPosedFrameDataType): one packet per matched frame, lost frames
//                       included, with the input's points3d and markers3d bytes unchanged and
//                       the MarkerTracker result (flowengine_scanner/tracking.h; the frame is
//                       the packet's sequence). StateKind::RunScoped: the marker map, the
//                       candidates and the keyframe observations are private state, emptied
//                       when a run starts (Checkpointable state and the Freeze export of
//                       marker_map / marker_obs come with P5). Parameters: min_markers Int (4),
//                       max_residual_mm Double (0.15). Operation kResetMapOperation (Sync,
//                       no permission): empties the map and starts a new world epoch before
//                       the next frame; results "markers" (map markers and candidates
//                       cleared) and "world_epoch".
//
// scan.frame_replay: a source (DedicatedThread, Stateless, NotRecoverable, may block) that
// replays pre-rendered frames as a camera would deliver them. prepare() loads
// frame_file_name(directory, "left" / "right" / "truth", i) for i = 0, 1, ... until a left
// image is missing (or `frames` are loaded) into memory. A virtual camera captures frame k at
// t0 + k / fps (t0: the first activation); captured frames wait in a ring of `ring` frames,
// and when a frame is captured into a full ring the oldest one is overwritten and counted as
// dropped. Each activation emits the oldest waiting frame; a back-pressured source is not
// activated, so the ring is the only place where this node drops frames (design §2.3: the
// out-edges are Block). Packets carry the scan.frames layout of scan.sim_source with
// sequence = k (strictly increasing, gaps = drops), payloads 0 / 1 / 2 = left / right / truth
// of loaded frame k mod n (shared, not copied; payload 2 only when every truth file exists),
// and event_time_ns = the capture time on the steady clock (std::chrono::steady_clock, ns
// since its epoch), unlike scan.sim_source's index / fps: end-to-end latency is the arrival
// time minus event_time_ns. It ends after loops x n frames are captured and emitted or
// dropped. Parameters: directory String (required), fps Double (120), frames Int (0 = all),
// loops Int (1), ring Int (4). Operation kReplayStatsOperation (Sync, idempotent): results
// "captured", "emitted", "dropped" (this run, or the last one; read separately, so during a
// run they are approximate: captured = emitted + dropped holds once the run has ended).
//
// scan.preview_fusion: input "posed_frame" (kPosedFrameDataType), output "preview_delta"
// (kPreviewDeltaDataType, flowengine_scanner/preview.h). InstanceSerial, StateKind::RunScoped:
// every run starts with an empty PreviewFusion grid. Per input packet it fuses the frame's
// points with its pose (a frame of a new world epoch first clears the grid; lost frames are
// not fused) and emits one packet, with the input's sequence, event time and stream key,
// holding the delta of the blocks that changed (full contents); nothing is emitted when no
// block changed and no reset is pending. The first delta of a run, and the first after an
// epoch change, has `reset` set. Parameters: voxel_mm Double (0.5, >= 0.5), normal_radius Int
// (1). Operation kExportSnapshotOperation (Sync), argument path String (""): writes every
// voxel as binary PLY (write_preview_ply) when path is set; results "blocks", "voxels",
// "digest" (preview_digest() of the blocks, its bits as Int), "world_epoch", "frames_fused",
// "frames_lost", "deltas", "resets" and "sequence_gaps" (frames missing between consecutive
// inputs: dropped on its input edge or anywhere upstream, e.g. in the source's ring).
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
#include <cstdint>
#include <string>
#include <string_view>

#include "flowengine/config.h"
#include "flowengine/graph.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "flowengine_scanner/simulator.h"

namespace fe::scanner {

inline constexpr std::string_view kSimSourceType = "scan.sim_source";
inline constexpr std::string_view kLaserExtractType = "scan.laser_extract";
inline constexpr std::string_view kMarkerDetectType = "scan.marker_detect";
inline constexpr std::string_view kLaserReconType = "scan.laser_recon";
inline constexpr std::string_view kMarkerReconType = "scan.marker_recon";
inline constexpr std::string_view kTrackingType = "scan.tracking";
inline constexpr std::string_view kFrameReplayType = "scan.frame_replay";
inline constexpr std::string_view kPreviewFusionType = "scan.preview_fusion";
inline constexpr std::string_view kFramesDataType = "scan.frames";

inline constexpr std::string_view kResetMapOperation = "tracking.reset_map";
inline constexpr std::string_view kReplayStatsOperation = "frame_replay.stats";
inline constexpr std::string_view kExportSnapshotOperation = "preview_fusion.export_snapshot";

inline constexpr std::size_t kLeftImagePayload = 0;
inline constexpr std::size_t kRightImagePayload = 1;
inline constexpr std::size_t kGroundTruthPayload = 2;

inline constexpr std::string_view kWidthKey = "scan.width";
inline constexpr std::string_view kHeightKey = "scan.height";
inline constexpr std::string_view kStrideKey = "scan.stride";

// The simulator configuration of a scan.sim_source instance with the resolved parameter
// `values` (missing parameters take their defaults). InvalidArgument for a bad scene name.
Result<SimulatorConfig> sim_source_config(const ParamSet& values);

// The file of frame `frame` in a frame directory (fe_scan_sim, scan.frame_replay):
// `directory`/`kind`_NNNNNN.pgm for kind "left" and "right", .bin for "truth" (at least six
// digits, zero-padded).
std::string frame_file_name(const std::string& directory, std::string_view kind,
                            std::uint64_t frame);

// The Coalesce function of an edge carrying scan.preview_delta packets (the Main graph's
// "preview" output): merge_preview_deltas() of the queued and the arriving packet, in a buffer
// from a pool of its own (1 to 256 MiB, allocated on demand; a larger merged delta, after a
// long consumer stall, gets a buffer of its own size); the merged packet carries the arriving
// packet's header. A merge error (deltas that do not follow each other) fails the run.
Result<CoalesceFunction> preview_delta_coalesce();

namespace detail {
// preview_delta_coalesce() with `largest_pooled` bytes as the largest pooled buffer (tests).
Result<CoalesceFunction> preview_delta_coalesce(std::size_t largest_pooled);
}  // namespace detail

// Registers every scanner node type in `registry`; AlreadyExists when one is already
// registered.
Status register_all(NodeRegistry& registry);

}  // namespace fe::scanner
