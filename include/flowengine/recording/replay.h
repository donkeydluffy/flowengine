// Replay (PRD §16.2, FR-REPLAY-001..005, NFR-DET-003): plays the packets of a recording
// (flowengine/recording/reader.h) into a graph revision, from its sources or into any
// compatible input port, with playback control, time modes, side-effect isolation and the
// digest comparison of two graph revisions (N revisions with output comparators:
// flowengine/recording/compare.h). Part of the optional fe_recording module.
//
//   auto reader = fe::recording::RecordingReader::open(dir).value();
//   fe::recording::ReplayOptions options;
//   options.time_mode = fe::recording::ReplayTimeMode::DeterministicStep;
//   auto replay = fe::recording::Replay::create(*reader, *engine, graph, options).value();
//   replay->start();
//   fe::recording::ReplayResult result = replay->wait().value();   // per-output digests
//
// The replayed graph (docs/replay.md). Replay never modifies `graph`; it derives a new
// revision of the same name:
//   1. Each injection names a recorded channel and where its packets enter: an input port,
//      or (by default) where they were recorded: every consumer of the channel's producer
//      port for OutputPort / Phase / Run channels ("from the source"), the channel's
//      destination port for InputPort / Edge channels. Graph outputs bound to a replaced
//      producer port are bound to the replay source instead.
//   2. Every edge and graph input binding into a target port is removed, so nothing
//      upstream of an injection point feeds it any more.
//   3. Nodes left without any consumer (no edge to a remaining node, no graph output) that
//      had one before are removed, repeatedly: the upstream subgraph that only fed the
//      injection points disappears; other branches stay.
//   4. One source node (ID "fe-replay", type "fe.replay.source") with one output port per
//      injection ("c<channel>") feeds the target ports, with the queue options of the edges
//      it replaces. Its ports carry the recorded port's data type and schema, so the graph
//      builder checks them against the targets like any edge.
//   5. Nodes that declare a side effect (NodeDescriptor::side_effect) are replaced by inert
//      stubs with the same ports (they consume their inputs, emit nothing, refuse their
//      operations) unless ReplayOptions::allow_side_effects is set (FR-REPLAY-005).
// Without injections, every channel of the graph's name whose producer is a source (a node
// without inputs, or a graph input) present in `graph` is replayed from that source (one per
// producer port, or one per recorded edge when only InputPort / Edge channels record it).
//
// Playback (FR-REPLAY-001). The replay source emits the recorded data packets and
// watermarks of the injected channels in recording order (one per activation, so edge
// backpressure throttles it like any source; recorded End-of-Stream and barrier packets are
// not replayed: the source ends after the last packet). Packets carry PacketFlags::Replay.
// Pacing follows the recorded record times scaled by `speed`, or none (`speed` 0, and in
// DeterministicStep). pause() / resume() hold and release the replay source only (the rest
// of the graph keeps processing what it received); step() releases one data packet and
// step_frame() the data packets of the next frame (consecutive packets with the same
// PacketHeader::sequence) while paused; seek_time() / seek_sequence() move within the
// interval; `loops` repeats it; inject() / inject_sequence() emit one given packet.
//
// Time modes (FR-REPLAY-002). Event times (and watermarks) are:
//   OriginalEventTime  kept as recorded.
//   RemapToNow         shifted by one offset so the first packet of each pass (and after a
//                      seek) carries now(); deltas are kept, so time never goes back.
//   VirtualClock       rebased onto a virtual timeline starting at virtual_origin_ns that
//                      advances by the recorded deltas only: pauses, wall time and speed do
//                      not change it, and passes and seeks continue it (it never goes back).
//   DeterministicStep  kept as recorded; the replay waits for each released packet to be
//                      processed through the whole graph (a barrier injected after it
//                      reached every sink) before the next one, and does not pace: results
//                      do not depend on timing when the replay source is the graph's only
//                      source (NFR-DET-003). clock_ns() is the event time
//                      of the last released packet.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/packet.h"
#include "flowengine/recording/reader.h"
#include "flowengine/status.h"

namespace fe::recording {

namespace detail {
class ReplayCore;
}  // namespace detail

enum class ReplayTimeMode : std::uint8_t {
  OriginalEventTime = 0,
  RemapToNow = 1,
  VirtualClock = 2,
  DeterministicStep = 3,
};

std::string_view replay_time_mode_name(ReplayTimeMode mode) noexcept;

// Where one recorded channel's packets enter the replayed graph (FR-REPLAY-003).
struct ReplayInjection {
  // RecordedChannel::id.
  std::uint32_t channel = 0;
  // Input port of `graph` the packets enter. Empty `node`: where they were recorded (see
  // the header comment).
  std::string node;
  std::string port;
};

struct ReplayOptions {
  // Channels to replay and where; empty = from the recorded sources (header comment).
  std::vector<ReplayInjection> injections;
  ReplayTimeMode time_mode = ReplayTimeMode::OriginalEventTime;
  // Pacing against record times: 1 = recorded speed, 2 = twice as fast, 0 = as fast as the
  // graph takes the packets. Ignored by DeterministicStep. Finite, >= 0.
  double speed = 1.0;
  // Inclusive interval of record times and recording sequences replayed.
  std::int64_t from_time_ns = std::numeric_limits<std::int64_t>::min();
  std::int64_t to_time_ns = std::numeric_limits<std::int64_t>::max();
  std::uint64_t from_sequence = 0;
  std::uint64_t to_sequence = std::numeric_limits<std::uint64_t>::max();
  // Passes over the interval; 0 = until stop() or cancel(). A pass that releases no packet
  // ends the replay.
  std::uint32_t loops = 1;
  // Nothing is released after start() until resume(), step() or step_frame().
  bool start_paused = false;
  // VirtualClock: event time of the first replayed packet.
  std::int64_t virtual_origin_ns = 0;
  // RemapToNow: the current time, nanoseconds; null = the steady clock (the engine's
  // monotonic clock).
  std::function<std::int64_t()> now;
  // FR-REPLAY-005: run nodes that declare side effects for real.
  bool allow_side_effects = false;
  // Replay channels recorded below FullPayload (HeaderOnly / HeaderMetadata) or degraded
  // packets: they are emitted without the parts that were not recorded. Without it such a
  // channel is rejected by create() and a packet that lost payloads fails the replay.
  bool allow_partial_packets = false;
  // Options of the replayed graph's instance (deployment, run config, state store and
  // restore). Deployment and Run Config entries of removed nodes are ignored.
  InstanceOptions instance;
  // Graph output packets kept per output in ReplayResult (0 = only digested).
  std::size_t max_output_packets = 0;
  // Also receives every graph output packet (see OutputCallback).
  OutputCallback on_output;
};

// Order-dependent digest of a packet sequence (packet_hash() of each, combined with FNV-1a).
struct PacketDigest {
  static constexpr std::uint64_t kEmpty = 1469598103934665603ULL;

  std::uint64_t packets = 0;
  std::uint64_t hash = kEmpty;

  void add(const Packet& packet) noexcept;
  friend bool operator==(const PacketDigest& a, const PacketDigest& b) noexcept {
    return a.packets == b.packets && a.hash == b.hash;
  }
  friend bool operator!=(const PacketDigest& a, const PacketDigest& b) noexcept {
    return !(a == b);
  }
};

// One resolved injection.
struct ReplayInjectionInfo {
  std::uint32_t channel = 0;
  // Output port of the replay source.
  std::string port;
  // Input ports it feeds, and graph outputs it was bound to (a replaced producer port's).
  std::vector<InputPortRef> targets;
  std::vector<std::string> outputs;
  // The recorded port type checked against the targets.
  std::string data_type;
  std::uint32_t schema_id = 0;
  std::uint32_t schema_version = 0;
};

// How the replayed graph was formed.
struct ReplayInfo {
  // The derived revision (same name as the replayed graph).
  GraphRevision graph;
  // ID of the replay source node.
  std::string source_node;
  std::vector<ReplayInjectionInfo> injections;
  // Nodes removed (upstream of the injection points only), and nodes replaced by stubs
  // because of their side effects, in graph order.
  std::vector<std::string> removed_nodes;
  std::vector<std::string> stubbed_nodes;
  // The recording is truncated (RecordingInfo::truncated): it is replayed up to its last
  // complete record.
  bool truncated = false;
};

enum class ReplayState : std::uint8_t {
  // Created, start() not called.
  Ready = 0,
  Playing = 1,
  Paused = 2,
  // The replay source ended: end of the interval and loops, stop(), cancel() or an error.
  Finished = 3,
};

std::string_view replay_state_name(ReplayState state) noexcept;

struct ReplayProgress {
  ReplayState state = ReplayState::Ready;
  // Passes started (1 during the first).
  std::uint32_t pass = 0;
  // Recorded data packets and watermarks released, packets given to inject() /
  // inject_sequence(), recorded End-of-Stream / barrier packets not replayed, and barriers
  // completed (DeterministicStep).
  std::uint64_t packets = 0;
  std::uint64_t watermarks = 0;
  std::uint64_t injected = 0;
  std::uint64_t skipped_control = 0;
  std::uint64_t barriers = 0;
  // Of the last released recorded packet: recording sequence, record time, and the event
  // time it was emitted with.
  std::uint64_t last_sequence = 0;
  std::int64_t last_record_time_ns = 0;
  std::int64_t last_event_time_ns = 0;
  // The replay clock: the virtual time (VirtualClock, DeterministicStep: the event time of
  // the last released packet), otherwise now().
  std::int64_t clock_ns = 0;
};

struct ReplayOutput {
  // Graph output name.
  std::string name;
  PacketDigest digest;
  // The first ReplayOptions::max_output_packets packets.
  std::vector<PacketRef> packets;
};

struct ReplayResult {
  // OK when the replay reached its end (or was stopped with stop()) and the graph run
  // completed; otherwise the replay's error or the run's status.
  Status status;
  // The graph run (its outputs are in `outputs`, not in run.outputs).
  RunResult run;
  // Every graph output of the replayed graph, by name.
  std::vector<ReplayOutput> outputs;
  // Node metrics (latency, activations) after the run, in graph order.
  std::vector<NodeMetrics> nodes;
  // Payload copies counted by the engine's CopyStats (RuntimeHooks::copy_stats) during the
  // replay. With the default global counter this includes the reader's payload restores
  // (ReaderOptions::pool): give the engine its own counter to count the graph's copies only.
  CopyStatsSnapshot copies;
  ReplayProgress progress;

  // nullptr if absent.
  const ReplayOutput* output(std::string_view name) const noexcept;
};

// One replay session: the derived graph's instance and the replay source's controller.
// Thread-safe. The reader and the engine must outlive it. Destroying it cancels a replay
// that is still running and waits for it to end.
class Replay {
 public:
  // Resolves the injections, checks each recorded channel against its target ports
  // (InvalidArgument for an incompatible data type, schema or memory domain, a target that
  // is not an input port of `graph`, a channel recorded below FullPayload without
  // allow_partial_packets; NotFound for an unknown channel or port, or no recorded source
  // without injections), derives the replayed graph (its builder's status) and instantiates
  // it on `engine` (the instance's status). InvalidArgument for bad options.
  static Result<std::unique_ptr<Replay>> create(const RecordingReader& reader, Engine& engine,
                                                const GraphRevision& graph,
                                                ReplayOptions options = {});

  Replay(const Replay&) = delete;
  Replay& operator=(const Replay&) = delete;
  Replay(Replay&&) = delete;
  Replay& operator=(Replay&&) = delete;
  ~Replay();

  const ReplayInfo& info() const noexcept;
  // The replayed graph's instance (metrics, operations). End the replay through stop() /
  // cancel(), not through the instance.
  GraphInstance& instance() noexcept;

  // Starts the graph run (FiniteBatch) and playback; FailedPrecondition when already
  // started, the run's start() status otherwise.
  Status start();

  // FailedPrecondition before start() and once finished; no-ops when already in effect.
  Status pause();
  Status resume();
  // While paused: releases the next recorded data packet (with the watermarks before it) /
  // every data packet of the next frame, and returns once they were emitted
  // (DeterministicStep: processed through the graph). FailedPrecondition when not paused,
  // OutOfRange when the replay reached its end first, Cancelled after cancel(),
  // DeadlineExceeded after `timeout_ns` (the step is withdrawn unless it is being carried
  // out; packets of a frame step already released stay released; a timeout of 0 always
  // withdraws it). A frame also ends with its pass and at a seek.
  Status step(std::int64_t timeout_ns = kWaitForever);
  Status step_frame(std::int64_t timeout_ns = kWaitForever);
  // Continues at the first packet at or after record time `time_ns` / recording sequence
  // `sequence`, within the interval (OutOfRange outside it), in the current pass; applied
  // before the next release. FailedPrecondition before start() and once finished.
  Status seek_time(std::int64_t time_ns);
  Status seek_sequence(std::uint64_t sequence);
  // Emits `packet` (data or watermark) through the injection of `channel` now, also while
  // paused, and returns once it was emitted (DeterministicStep: processed). Its times are
  // used as given. NotFound for a channel that is not injected, InvalidArgument for a
  // packet the replay source cannot emit (End-of-Stream, barrier), FailedPrecondition before
  // start() and once finished, DeadlineExceeded after `timeout_ns` (the packet is withdrawn
  // unless it is being emitted).
  Status inject(std::uint32_t channel, Packet packet, std::int64_t timeout_ns = kWaitForever);
  // Reads the recorded packet with recording sequence `sequence` of an injected channel and
  // emits it like inject(), with the time mode applied. NotFound when there is none.
  Status inject_sequence(std::uint64_t sequence, std::int64_t timeout_ns = kWaitForever);

  // Ends playback: the replay source ends after the packet being emitted, and the graph
  // processes what it received (graceful). cancel() stops the run at once.
  Status stop();
  void cancel() noexcept;

  ReplayProgress progress() const;
  // Waits until the replay's graph run ended and returns the result (once; then
  // FailedPrecondition). FailedPrecondition before start(), DeadlineExceeded on timeout.
  Result<ReplayResult> wait(std::int64_t timeout_ns = kWaitForever);

 private:
  explicit Replay(std::shared_ptr<detail::ReplayCore> core) noexcept;

  std::shared_ptr<detail::ReplayCore> core_;
};

// create() + start() + wait().
Result<ReplayResult> replay(const RecordingReader& reader, Engine& engine,
                            const GraphRevision& graph, ReplayOptions options = {});

// Version comparison of two revisions by digest (FR-REPLAY-004; see compare.h for more): one
// graph output of either revision.
struct OutputComparison {
  std::string name;
  bool in_base = false;
  bool in_candidate = false;
  PacketDigest base;
  PacketDigest candidate;
  // Present in both with equal digests.
  bool equal = false;
};

struct ReplayComparison {
  // Every output of either revision is equal.
  bool equal = false;
  // By name.
  std::vector<OutputComparison> outputs;
  // The two replays (latency per node, copies, run statistics).
  ReplayResult base;
  ReplayResult candidate;
};

// Replays the same recording into `base` and then `candidate`, each on its own engine
// created from `engine` (with a private CopyStats), and compares the digests of their graph
// outputs (the results keep digests, not packets: max_output_packets is ignored). Replays that do
// not complete fail the comparison with their status. InvalidArgument for RemapToNow, whose event
// times differ between the two runs, and for loops 0 or start_paused (they never complete); use
// DeterministicStep for graphs whose output order depends on timing. The two-revision form of
// compare_revisions() (flowengine/recording/compare.h), which adds N candidates, numeric
// tolerances, point cloud distances and memory peaks.
Result<ReplayComparison> compare_replays(const RecordingReader& reader, const GraphRevision& base,
                                         const GraphRevision& candidate,
                                         const ReplayOptions& options = {},
                                         EngineOptions engine = {});

}  // namespace fe::recording
