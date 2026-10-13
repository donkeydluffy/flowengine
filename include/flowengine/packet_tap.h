// Packet taps: read-only observation of the packets graph instances push into their edges,
// for recording (flowengine/recording/) and similar tools (PRD §16.1, FR-REC-001/007).
//
// A tap is installed engine-wide through RuntimeHooks::packet_tap. When a graph instance is
// created, the engine asks the tap once per edge whether it wants the edge (wants()); from
// then on every packet pushed into a wanted edge is handed to on_packet() as the shared,
// immutable PacketRef the edge receives. Payload bytes are never copied for a tap: keeping
// the PacketRef keeps the payload buffers alive, which is the tap's to bound.
//
// Packets are handed over as they are pushed, before the edge's queue-full policy decides
// what to do with them, in push order per edge: the data packets and watermarks nodes emit
// (graph inputs included) and the End-of-Stream and barrier packets the engine forwards.
// A packet emitted on an output port with several edges reaches the tap once per wanted
// edge; TapPoint::from_port_edge tells the edges of one port apart.
//
// Without a tap, or for edges a tap does not want, the cost is one branch per pushed edge.
#pragma once

#include <cstddef>
#include <cstdint>
#include <optional>
#include <string_view>

#include "flowengine/artifact.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"

namespace fe {

// One edge of a graph instance, as offered to PacketTap::wants(). The views and the graph
// are only valid during the call.
struct TapPoint {
  // The instance's graph revision.
  const GraphRevision* graph = nullptr;
  // The Run Plan Run and phase the instance executes (0 / none outside of a Run).
  std::uint64_t plan_run_id = 0;
  std::optional<PhaseKind> phase;
  // Edge ID (GraphEdge::id; graph input and output bindings use "input:<name>->node.port"
  // and "node.port->output:<name>").
  std::string_view edge;
  // Producer node and output port ID ("input:<name>" / "out" for a graph input), and the
  // edge's position among the edges of that output port (0 for the first).
  std::string_view from_node;
  std::string_view from_port;
  std::size_t from_port_edge = 0;
  // Consumer node and input port ID ("output:<name>" / "in" for a graph output).
  std::string_view to_node;
  std::string_view to_port;
  // The instance's Membership Epoch (InstanceOptions::membership_epoch).
  std::uint64_t membership_epoch = 0;
};

// Tap-chosen identifier of a wanted edge; kNoTap declines it.
using TapToken = std::uint32_t;
inline constexpr TapToken kNoTap = 0;

class PacketTap {
 public:
  PacketTap() = default;
  virtual ~PacketTap() = default;
  PacketTap(const PacketTap&) = delete;
  PacketTap& operator=(const PacketTap&) = delete;
  PacketTap(PacketTap&&) = delete;
  PacketTap& operator=(PacketTap&&) = delete;

  // Called while a graph instance is created (Engine::instantiate(), a Run Plan phase), on
  // the creating thread, possibly concurrently for different instances. Returns the token
  // on_packet() receives for this edge, or kNoTap.
  virtual TapToken wants(const TapPoint& point) = 0;

  // Called for every packet pushed into an edge whose wants() returned `token`, from the
  // pushing thread (an engine worker or a run's control thread) with the instance's
  // scheduling lock held. Must be fast, must not block or wait for I/O, and must not call
  // into the engine; it may keep `packet`.
  virtual void on_packet(TapToken token, const PacketRef& packet) noexcept = 0;
};

}  // namespace fe
