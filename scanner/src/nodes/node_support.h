// Helpers shared by the scanner node types (internal to fe_scanner): parameter specs, frame
// images, payload pools and packets, Thread Service workers and calibration loading.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/config.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "flowengine_scanner/camera.h"
#include "flowengine_scanner/image.h"
#include "flowengine_scanner/parallel.h"

namespace fe::scanner::detail {

struct ParamRange {
  double min = 0;
  double max = 0;
};

ParamSpec int_param(std::string id, std::int64_t default_value, ParamRange range,
                    ParamCategory category, std::string help);
ParamSpec double_param(std::string id, double default_value, ParamRange range,
                       ParamCategory category, std::string help);
ParamSpec string_param(std::string id, std::string default_value, ParamCategory category,
                       std::string help);
ParamSpec enum_param(std::string id, std::vector<std::string> values, std::string default_value,
                     ParamCategory category, std::string help);

// The resolved value of parameter `id`, or `fallback` when it is absent.
template <typename T>
T value_or(const ParamSet& values, std::string_view id, const T& fallback) {
  const T* value = values.get<T>(id);
  return value != nullptr ? *value : fallback;
}

// The "workers" parameter of the recognition nodes: Thread Service threads that help the
// activation's thread with the bands of an image.
ParamSpec workers_param(std::int64_t default_value);

// Image `payload` of a scan.frames packet (metadata kWidthKey, kHeightKey, kStrideKey).
// InvalidArgument for a missing payload or metadata, or a payload too short for them.
Result<GrayImageView> frame_image(const Packet& frames, std::size_t payload);

// A pool for one node's encoded payloads: size classes from 64 KiB to 256 MiB, allocated on
// demand.
Result<BufferPool> make_payload_pool(const LifecycleContext& ctx, std::string_view name);

// Emits `bytes` as the only payload of a packet that carries `source`'s sequence, event time
// and stream key.
Status emit_payload(ProcessContext& ctx, std::size_t port, const Packet& source, BufferPool& pool,
                    const std::vector<std::uint8_t>& bytes);

// The "pool" parameter of the recognition nodes: nodes with the same non-empty name share one
// TaskPool (node_task_pool()); empty gives the node a pool of its own.
ParamSpec pool_param();

// The node's TaskPool for a "pool" parameter value: a new pool of its own for an empty name,
// otherwise the pool registered under `name` in this process, created on first use. A
// registered pool lives while a node or worker holds it; a call after the last holder
// released it gets a new pool. Thread-safe.
std::shared_ptr<TaskPool> node_task_pool(const std::string& name);

// Starts `count` Thread Service threads that work for `pool`. Each stops on its own stop
// request, so the threads of nodes that share a pool stop with their node only. Call from
// prepare(): the threads live until the node is destroyed.
Status start_workers(const LifecycleContext& ctx, const std::shared_ptr<TaskPool>& pool,
                     std::size_t count);

// The "calibration_path" parameter.
ParamSpec calibration_path_param();

// The stereo calibration of a reconstruction node, from prepare(): the artifact bound as
// "calibration" when the node runs in a Run Plan phase that has one, otherwise the
// calibration.bin file at `path`. Decoded (decode_calibration) and checked
// (validate_calibration with `min_planes`); the error names the source.
// FailedPrecondition when neither is available.
Result<StereoCalibration> load_calibration(const LifecycleContext& ctx, const std::string& path,
                                           std::size_t min_planes);

// Register scan.laser_extract and scan.marker_detect (recognition.cpp), and scan.laser_recon
// and scan.marker_recon (reconstruction.cpp).
Status register_recognition_nodes(NodeRegistry& registry);
Status register_reconstruction_nodes(NodeRegistry& registry);
// scan.tracking (tracking_node.cpp) and scan.frame_replay (frame_replay.cpp).
Status register_tracking_node(NodeRegistry& registry);
Status register_frame_replay_node(NodeRegistry& registry);
// scan.preview_fusion (preview_fusion_node.cpp).
Status register_preview_fusion_node(NodeRegistry& registry);
// scan.fragment_fusion and scan.fragment_store (fragment_nodes.cpp); scan.bundle_adjust,
// scan.fragment_merge, scan.outlier_filter, scan.mesher and scan.quality (finalize_nodes.cpp).
Status register_fragment_nodes(NodeRegistry& registry);
Status register_finalize_nodes(NodeRegistry& registry);

}  // namespace fe::scanner::detail
