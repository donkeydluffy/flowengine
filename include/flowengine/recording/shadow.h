// Shadow runs (milestone C, docs/shadow-run.md): a second graph instance in the same process,
// usually another revision of a production graph, fed the packets a running production
// instance pushes (zero-copy), with its graph outputs compared online with the production
// outputs by the comparators of flowengine/recording/compare.h. Part of the optional
// fe_recording module.
//
//   fe::recording::ShadowOptions options;
//   options.comparators.push_back(fe::recording::ComparatorRule::for_output(
//       "depth", fe::recording::float_tolerance_comparator(tolerance)));
//   auto shadow = fe::recording::ShadowRun::start(*production, candidate, options).value();
//   ...                                    // production runs as usual
//   fe::recording::ShadowReport report = shadow->report();   // live: drops, pairs, differences
//   report = shadow->stop().value();                         // final
//
// The production path never waits for the shadow. A tap is attached to the production instance
// (one null test per pushed edge while none is). It hands each packet pushed into a tapped edge,
// under the production instance's scheduling lock, to a bounded queue of the shadow (one short
// critical section of the shadow's own lock, no allocation of payloads, no call into the shadow
// engine, no thread wake-up): when the queue is full the packet is dropped for the shadow only
// and counted (ShadowReport::dropped). The shadow's driver thread polls the queue every
// millisecond and feeds the queued packets to the shadow's
// source node, which emits them as they are (the same PacketRef: payload bytes are never
// copied), one per activation, so a slow shadow fills its own edges, then the queue, then
// drops. Nothing the shadow does reaches the production instance: no backpressure, no packets,
// no state.
//
// The shadow graph. Derived from `graph` as a replay derives its graph
// (flowengine/recording/replay.h, docs/replay.md), with the production instance's output ports
// standing in for recorded channels:
//   - ShadowOptions::injections names production output ports ("input:<name>" / "out" for a
//     graph input) and where their packets enter `graph`: an input port, or (by default) every
//     consumer of the same port in `graph`. Without injections, every source of the production
//     graph (a node without inputs, or a graph input) that `graph` also has feeds the shadow.
//   - Edges into the targets are removed, the upstream nodes that only fed them too; one source
//     node (ID "fe-shadow", type "fe.shadow.source") with one output port per injection feeds
//     the targets.
//   - Side-effect isolation follows the replay rules (FR-REPLAY-005): nodes that declare a side
//     effect (NodeDescriptor::side_effect) are replaced by inert stubs unless
//     ShadowOptions::allow_side_effects is set.
//   - Every node runs on the shadow's own engine (its own workers), on ShadowOptions::domain.
// Data packets and watermarks are fed; End-of-Stream and barrier packets are not: the shadow
// source ends once every injected production port sent End-of-Stream and the queue is empty,
// or at stop(); the shadow ends once the production run ended too (its outputs downstream of
// the fed ports are compared), or at stop().
//
// Online comparison. Every graph output both graphs have (by name) is compared: the production
// packets pushed into the output's edge with the packets reaching the shadow's output, in pairs
// (PacketPairing; by default StreamFrame: by stream key and frame, which survives drops; Order
// pairs the i-th packets and loses its alignment for good at the first drop). Each pair is
// compared on its own by a fresh comparator of the output's rule (ComparatorRule; none:
// exact_comparator(), the pair's packet digests): begin(), compare() when it needs packets,
// finish() with the pair's digests. A failing verdict is a difference: counted per output, kept
// among the last ShadowOptions::max_differences, logged and published as an Alert event
// (component "shadow", at most one per output and second) on the production engine. Packets
// that wait for their partner are bounded per output and side (max_pending); the oldest beyond
// it, and those left at the end, are counted unpaired, not as differences (a production output
// whose input the shadow dropped, or that was in flight when the shadow was attached, never
// gets a partner).
//
// Cost. The shadowed segment runs twice: count on about twice its CPU, and on its memory twice
// (the shadow's own buffers and queues), plus the production packets the shadow holds: queued
// inputs and pending production outputs, bounded by queue_packets, max_pending and
// max_held_bytes. Those payloads come from production pools and stay allocated while held, and
// a production node that turns a held input buffer back into a writable lease finds it shared
// (its WritePolicy applies), as with a recording tap.
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/recording/compare.h"
#include "flowengine/recording/replay.h"
#include "flowengine/status.h"

namespace fe::recording {

namespace detail {
class ShadowCore;
}  // namespace detail

// Where the packets of one production output port enter the shadow graph.
struct ShadowInjection {
  // Output port of the production graph ("input:<name>" and "out" for a graph input).
  std::string from_node;
  std::string from_port;
  // Input port of the shadow graph; empty `node`: every consumer of the same port in the
  // shadow graph (and the graph outputs bound to it).
  std::string node;
  std::string port;
};

// ShadowOptions::max_held_bytes by default: 256 MiB.
inline constexpr std::uint64_t kDefaultShadowHeldBytes = std::uint64_t{256} << 20U;

struct ShadowOptions {
  // Production ports fed to the shadow and where; empty = the production graph's sources that
  // the shadow graph also has (header comment).
  std::vector<ShadowInjection> injections;
  // Packets queued between the production tap and the shadow source (>= 1). A packet arriving
  // while the queue is full, or that would exceed max_held_bytes, is dropped for the shadow.
  std::size_t queue_packets = 16;
  // Graph output packets waiting for their partner, per output and side (>= 1). Beyond, the
  // oldest is given up and counted unpaired.
  std::size_t max_pending = 64;
  // Payload bytes of production packets the shadow holds at once (queued inputs and pending
  // production outputs; >= 1). A production output that would exceed it gives up the oldest
  // pending ones of its output, or is not kept (unpaired).
  std::uint64_t max_held_bytes = kDefaultShadowHeldBytes;
  // Differences kept in ShadowReport::differences (the most recent ones; 0 = none, only
  // counted).
  std::size_t max_differences = 64;
  // First match wins (compare.h); unmatched outputs: exact_comparator().
  std::vector<ComparatorRule> comparators;
  PacketPairing pairing = PacketPairing::StreamFrame;
  // FR-REPLAY-005: run nodes that declare side effects for real.
  bool allow_side_effects = false;
  // Options of the shadow's own engine. Null hooks take the production engine's
  // (allocator, log sink, copy stats); hooks.packet_tap is never used.
  EngineOptions engine;
  // Execution domain of the shadow engine every node of the shadow graph runs on (one of
  // engine.domains; empty = its default domain).
  std::string domain;
  // Options of the shadow graph's instance (deployment, run config, state). Entries of removed
  // nodes are ignored.
  InstanceOptions instance;
  // Bound on stop(): the time the shadow gets to process what it was fed before it is
  // cancelled, nanoseconds (>= 0).
  std::int64_t stop_timeout_ns = 10'000'000'000;
};

// One resolved injection.
struct ShadowInjectionInfo {
  std::string from_node;
  std::string from_port;
  // Output port of the shadow source, the input ports it feeds and the graph outputs it is
  // bound to in the shadow graph.
  std::string port;
  std::vector<InputPortRef> targets;
  std::vector<std::string> outputs;
};

// How the shadow graph was formed.
struct ShadowInfo {
  // The derived revision run in the shadow.
  GraphRevision graph;
  std::string source_node;
  std::vector<ShadowInjectionInfo> injections;
  // Nodes removed (upstream of the injection points only), and nodes replaced by stubs
  // because of their side effects, in graph order.
  std::vector<std::string> removed_nodes;
  std::vector<std::string> stubbed_nodes;
  // Graph outputs both graphs have (compared), by name.
  std::vector<std::string> compared_outputs;
};

enum class ShadowState : std::uint8_t {
  Running = 0,
  // stop() requested: the shadow processes what it was fed.
  Stopping = 1,
  // The shadow run ended (stopped, or its source ended and the production run ended) and
  // its last outputs were compared.
  Finished = 2,
  // The shadow run failed (ShadowReport::status); the production instance is unaffected.
  Failed = 3,
};

std::string_view shadow_state_name(ShadowState state) noexcept;

// One graph output.
struct ShadowOutputReport {
  std::string name;
  bool in_production = false;
  bool in_shadow = false;
  // Comparator name; empty when only one side has the output (not compared).
  std::string comparator;
  // Data packets observed on either side.
  std::uint64_t production_packets = 0;
  std::uint64_t shadow_packets = 0;
  // Pairs compared, and those whose verdict failed.
  std::uint64_t pairs = 0;
  std::uint64_t differences = 0;
  // Packets given up without a partner (max_pending, max_held_bytes, or left at the end).
  std::uint64_t unpaired_production = 0;
  std::uint64_t unpaired_shadow = 0;
  // Packets waiting for a partner now.
  std::size_t pending_production = 0;
  std::size_t pending_shadow = 0;
};

// One pair whose verdict failed.
struct ShadowDifference {
  // Increasing from 1 within the shadow run.
  std::uint64_t id = 0;
  std::string output;
  // Monotonic clock, nanoseconds.
  std::int64_t time_ns = 0;
  // Of the production packet: stream key, frame and packet ID; and the shadow packet's ID.
  std::uint64_t stream_key = 0;
  std::uint64_t sequence = 0;
  std::uint64_t production_packet_id = 0;
  std::uint64_t shadow_packet_id = 0;
  std::string comparator;
  std::vector<ComparisonMetric> metrics;
  std::string detail;
};

struct ShadowReport {
  ShadowState state = ShadowState::Running;
  // Why the shadow failed (OK otherwise).
  Status status;
  // Data packets and watermarks the tap offered from the injected ports, fed to the shadow,
  // and dropped for the shadow (queue full, max_held_bytes, still queued or not emitted when the
  // shadow ended), with the dropped payload bytes.
  std::uint64_t offered = 0;
  std::uint64_t fed = 0;
  std::uint64_t dropped = 0;
  std::uint64_t dropped_bytes = 0;
  // The queue now and its high-water mark; payload bytes of production packets held now and
  // at most (queued inputs and pending production outputs).
  std::size_t queued = 0;
  std::size_t queue_peak = 0;
  std::uint64_t held_bytes = 0;
  std::uint64_t held_peak_bytes = 0;
  // Over every compared output.
  std::uint64_t pairs = 0;
  std::uint64_t differences = 0;
  // Every graph output of either graph, by name.
  std::vector<ShadowOutputReport> outputs;
  // The last ShadowOptions::max_differences differences, oldest first.
  std::vector<ShadowDifference> recent_differences;
  // The shadow graph run.
  RunProgress run;
};

// One shadow run attached to a production graph instance. Thread-safe. Destroying it
// detaches the tap and cancels the shadow at once. The production instance may end first
// (the shadow then just receives nothing more); destroying the shadow never affects it.
class ShadowRun {
 public:
  // Derives the shadow graph from `graph` (the derivation's errors: NotFound for an unknown
  // production or shadow port, InvalidArgument for incompatible types or no source to feed),
  // creates the shadow engine and instance, checks every compared output against its
  // comparator (begin(): InvalidArgument for an output it refuses), starts the shadow run
  // (ContinuousStream) and attaches the tap. FailedPrecondition when another shadow (or
  // runtime tap) is attached to `production`, or when its run already ended (an instance
  // that never ran may be shadowed: its first run feeds the shadow); InvalidArgument for bad
  // options.
  static Result<std::unique_ptr<ShadowRun>> start(GraphInstance& production,
                                                  const GraphRevision& graph,
                                                  ShadowOptions options = {});

  ShadowRun(const ShadowRun&) = delete;
  ShadowRun& operator=(const ShadowRun&) = delete;
  ShadowRun(ShadowRun&&) = delete;
  ShadowRun& operator=(ShadowRun&&) = delete;
  ~ShadowRun();

  const ShadowInfo& info() const noexcept;
  // Snapshot of the counters, outputs and recent differences.
  ShadowReport report() const;
  // Detaches the tap, lets the shadow process what it was fed (up to stop_timeout_ns, then
  // cancels it), compares its last outputs and returns the final report; once stopped, the
  // same report again.
  Result<ShadowReport> stop();

 private:
  explicit ShadowRun(std::shared_ptr<detail::ShadowCore> core) noexcept;

  std::shared_ptr<detail::ShadowCore> core_;
};

}  // namespace fe::recording
