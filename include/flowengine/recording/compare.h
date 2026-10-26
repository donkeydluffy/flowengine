// Version comparison (PRD §16.2 FR-REPLAY-004): one recording replayed into a base graph
// revision and N candidate revisions, each on its own engine, and the graph outputs of every
// candidate compared with the base's by an OutputComparator per output, with the latency,
// payload copies and memory peak of every replay and their deltas against the base. Part of
// the optional fe_recording module (docs/replay.md "Version comparison").
//
//   fe::recording::CompareOptions options;
//   options.replay.time_mode = fe::recording::ReplayTimeMode::DeterministicStep;
//   fe::recording::FloatToleranceOptions tolerance;
//   tolerance.abs_tolerance = 1e-5;
//   options.comparators.push_back(
//       fe::recording::ComparatorRule::for_output("depth", float_tolerance_comparator(tolerance)));
//   auto comparison = fe::recording::compare_revisions(*reader, base, {v2, v3}, options).value();
//
// Comparators. Every graph output is compared by the comparator of the first rule (in
// CompareOptions::comparators) that names the output, else of the first that names the
// schema ID of the port the output is bound to, else of the first that names its data type,
// else by exact_comparator() (the packet digests, PacketDigest). A comparator sees the output's
// port type in the base and the candidate (OutputDescription) and may refuse it (begin():
// InvalidArgument, for example a payload layout it does not know), which fails the call before
// any replay runs.
//
// Declared non-determinism (NFR-DET-002). An output no rule names is compared by the
// declaration of the node type its graph output is bound to (NodeDescriptor::determinism,
// OutputDescription::determinism), before the exact comparator would apply:
//   Deterministic  exact_comparator()
//   OrderOnly      unordered_comparator()
//   Numeric        float_tolerance_comparator() with the node type's abs / rel tolerance
//   Arbitrary      header_only_comparator()
// When the base's node type declares one it applies, else the candidate's. A rule of
// CompareOptions::comparators always wins, whatever the node declares. Only the node a graph
// output is bound to is consulted: a deterministic node downstream of a non-deterministic one
// is not inferred non-deterministic. OutputDiff::source and the members after it report which
// comparator choice applied and what it declared.
//
// Pairing. Packet comparators (OutputComparator::needs_packets()) get the packets of an output
// in pairs, base and candidate:
//   Order        the i-th packet of the base with the i-th of the candidate (what the digest
//                compares: output order).
//   StreamFrame  by (PacketHeader::stream_key, PacketHeader::sequence): the k-th base packet
//                with a key with the k-th candidate packet with that key, in base order.
// Packets left without a partner (the outputs have different packet counts, or keys only one
// side has) are counted per side (OutputDiff::unpaired_base / unpaired_candidate) and fail the
// output whatever the comparator says. Control packets never reach graph outputs.
//
// Built-in comparators (all of them also require the paired packets' header content and
// metadata, as packet_hash() covers them, to be equal unless told otherwise; they differ in how
// payloads are compared):
//   exact_comparator()            digests of the whole output (header content, metadata, payload
//                                 bytes); does not keep packets.
//   float_tolerance_comparator()  payloads as arrays of float32 or float64 (host byte order),
//                                 element-wise within an absolute or relative tolerance.
//   point_cloud_comparator()      payloads as xyz float32 points (one cloud per packet: all
//                                 payloads concatenated), by symmetric Chamfer and Hausdorff
//                                 distance against thresholds.
// Payload layouts are never guessed: the float comparator takes its element type from
// FloatToleranceOptions::element, else from the output's data type (kFloat32ArrayType,
// kFloat64ArrayType); the point cloud comparator accepts kPointsXyzF32Type or a layout declared
// with PointCloudOptions::declared_layout. Any other data type ("*" included) is refused with
// InvalidArgument naming the output, its data type and schema.
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/packet.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/replay.h"
#include "flowengine/status.h"

namespace fe::recording {

// Data types (PortDescriptor::data_type) whose payload layout the built-in comparators know:
// every payload a packed array of float32 / float64 values; every payload packed xyz float32
// triples (12 bytes per point). Host byte order.
inline constexpr std::string_view kFloat32ArrayType = "fe.float32[]";
inline constexpr std::string_view kFloat64ArrayType = "fe.float64[]";
inline constexpr std::string_view kPointsXyzF32Type = "fe.points.xyz_f32";

// A graph output as one replayed graph has it: the type of the port it is bound to, and the
// determinism declared by the type of the node it is bound to.
struct OutputDescription {
  std::string name;
  std::string data_type;
  std::uint32_t schema_id = 0;
  std::uint32_t schema_version = 0;
  // NodeDescriptor::type_id, ::determinism and ::tolerance of the bound node (the defaults:
  // unknown or deterministic).
  std::string node_type;
  Determinism determinism = Determinism::Deterministic;
  ComparisonTolerance tolerance;
};

// One named figure of a comparison, e.g. {"max_abs_error", 1e-7}.
struct ComparisonMetric {
  std::string name;
  double value = 0.0;
};

// What a comparator concluded for one output of one candidate.
struct ComparatorVerdict {
  bool pass = false;
  std::vector<ComparisonMetric> metrics;
  // Why it failed (the first problem), or empty.
  std::string detail;
};

// The digests and pairing of one output, given to OutputComparator::finish().
struct OutputPairing {
  PacketDigest base;
  PacketDigest candidate;
  // Pairs given to compare() (0 when needs_packets() is false).
  std::uint64_t pairs = 0;
  std::uint64_t unpaired_base = 0;
  std::uint64_t unpaired_candidate = 0;
};

// Compares one graph output of a candidate with the base's. One instance per output and
// candidate, called from one thread: begin(), compare() for every pair in order (when
// needs_packets()), finish().
class OutputComparator {
 public:
  OutputComparator() = default;
  virtual ~OutputComparator() = default;
  OutputComparator(const OutputComparator&) = delete;
  OutputComparator& operator=(const OutputComparator&) = delete;
  OutputComparator(OutputComparator&&) = delete;
  OutputComparator& operator=(OutputComparator&&) = delete;

  // Shown in results ("exact", "float", "pointcloud").
  virtual std::string_view name() const noexcept = 0;
  // Whether compare() receives the packets; false: finish() decides from the digests.
  virtual bool needs_packets() const noexcept { return true; }
  // The output's port type in both graphs; InvalidArgument refuses the output (unknown
  // layout), failing compare_revisions() before any replay runs.
  virtual Status begin(const OutputDescription& base, const OutputDescription& candidate) = 0;
  // One pair of packets (data packets, never control packets).
  virtual void compare(const Packet& base, const Packet& candidate) = 0;
  // The verdict over every pair. Unpaired packets fail the output whatever it returns.
  virtual ComparatorVerdict finish(const OutputPairing& pairing) = 0;
};

using ComparatorFactory = std::function<std::unique_ptr<OutputComparator>()>;

// Which outputs a comparator applies to: exactly one of `output`, `schema_id` (non-zero) and
// `data_type` (non-empty) is set.
struct ComparatorRule {
  std::string output;
  std::uint32_t schema_id = 0;
  std::string data_type;
  ComparatorFactory factory;

  static ComparatorRule for_output(std::string name, ComparatorFactory factory);
  static ComparatorRule for_schema(std::uint32_t schema_id, ComparatorFactory factory);
  static ComparatorRule for_data_type(std::string data_type, ComparatorFactory factory);
};

// Packet digests (PacketDigest) of the whole output must be equal.
ComparatorFactory exact_comparator();

// The same packets, in any order: the packets of the output (header content, metadata and
// payload bytes, as packet_hash() covers them) must form the same multiset in the base and the
// candidate. Metrics: packets, unmatched (packets without an equal one on the other side).
// An output beyond max_compared_packets or max_compared_bytes cannot be compared this way and
// is compared by its digests (which depend on order), with a detail saying so.
ComparatorFactory unordered_comparator();

// Payload bytes are ignored: the paired packets must have equal header content and metadata,
// as packet_hash() covers them, and the outputs equal packet counts (unpaired packets fail the
// output). Metrics: packets, mismatched_packets.
ComparatorFactory header_only_comparator();

enum class FloatElement : std::uint8_t {
  // From the output's data type: kFloat32ArrayType or kFloat64ArrayType.
  FromDataType = 0,
  Float32 = 1,
  Float64 = 2,
};

struct FloatToleranceOptions {
  // An element is within tolerance when |a - b| <= abs_tolerance or
  // |a - b| <= rel_tolerance * max(|a|, |b|). Both finite and >= 0. NaN equals NaN only, an
  // infinity only the same infinity.
  double abs_tolerance = 0.0;
  double rel_tolerance = 0.0;
  // Declares the element type for data types the comparator does not know (e.g. a schema).
  FloatElement element = FloatElement::FromDataType;
  // Also require equal header content and metadata (packet_hash() fields other than payloads).
  bool compare_header_and_metadata = true;
};

// Element-wise float comparison of every payload (payload i with payload i; payload counts and
// element counts must be equal). Metrics: elements, max_abs_error, max_rel_error,
// over_tolerance (elements outside the tolerance), mismatched_packets (different payload or
// element counts, header or metadata). Passes when the last two are 0.
ComparatorFactory float_tolerance_comparator(FloatToleranceOptions options = {});

// Clouds whose |A| x |B| is at most this many point pairs are compared by brute force
// (O(|A| |B|)); larger ones through a uniform grid (docs/replay.md).
inline constexpr std::uint64_t kPointCloudBruteForcePairs = std::uint64_t{1} << 22U;

struct PointCloudOptions {
  // A packet passes when its Chamfer distance is <= max_chamfer and its Hausdorff distance
  // <= max_hausdorff (finite, >= 0).
  double max_chamfer = 0.0;
  double max_hausdorff = 0.0;
  // Accept outputs of any data type as xyz float32 clouds (the caller declares the layout).
  bool declared_layout = false;
  // Also require equal header content and metadata (packet_hash() fields other than payloads).
  bool compare_header_and_metadata = true;
};

// Chamfer and Hausdorff distance of each packet's cloud (all payloads concatenated, each a
// whole number of 12-byte xyz float32 points). With d(p, S) the Euclidean distance from p to
// the nearest point of S:
//   Chamfer(A, B)   = (mean over a in A of d(a, B) + mean over b in B of d(b, A)) / 2
//   Hausdorff(A, B) = max(max over a in A of d(a, B), max over b in B of d(b, A))
// Two empty clouds are at distance 0; an empty and a non-empty cloud, or a non-finite
// coordinate, fail the packet. Metrics: points, max_chamfer, mean_chamfer, max_hausdorff,
// over_threshold (packets beyond a threshold), mismatched_packets (malformed clouds, header
// or metadata). Passes when the last two are 0.
ComparatorFactory point_cloud_comparator(PointCloudOptions options = {});

// CompareOptions::max_compared_bytes by default: 1 GiB.
inline constexpr std::uint64_t kDefaultMaxComparedBytes = std::uint64_t{1} << 30U;

enum class PacketPairing : std::uint8_t {
  Order = 0,
  StreamFrame = 1,
};

std::string_view packet_pairing_name(PacketPairing pairing) noexcept;

struct CompareOptions {
  // Options of every replay. max_output_packets is ignored (the comparison keeps what its
  // comparators need); on_output still receives every output packet of every replay.
  // RemapToNow is refused: it gives each replay other event times. loops 0 and start_paused
  // are refused whatever timeout_ns is: nothing stops or resumes the replays.
  ReplayOptions replay;
  // Each replay runs on its own engine created from these options, with a private CopyStats
  // and an allocator that tracks the peak (wrapping hooks.allocator).
  EngineOptions engine;
  // First match wins (see the header comment); unmatched outputs: exact_comparator().
  std::vector<ComparatorRule> comparators;
  PacketPairing pairing = PacketPairing::Order;
  // Packets kept per output and replay for packet comparators, as copies in a pool of the
  // comparison's own (not counted in ReplayCost). An output with more is compared by its
  // digests only (equal digests pass), with a detail saying so.
  std::size_t max_compared_packets = 100000;
  // Bytes of the pool's blocks that hold kept packets, across every output and replay at once
  // (the base's packets stay until the last candidate ran; a candidate's are released after
  // its comparison). A payload takes the smallest of 256 B, 4 KiB, 64 KiB, ... 256 MiB that
  // holds it. An output whose next packet would exceed the budget releases what it kept and
  // is compared by its digests only, with a detail saying so; which output reaches the limit
  // first can depend on the order the replays emit them. At least 1.
  std::uint64_t max_compared_bytes = kDefaultMaxComparedBytes;
  // Bound on the whole comparison, nanoseconds (kWaitForever = none): the replay running at
  // the deadline is cancelled, comparators stop between pairs (the point cloud comparator
  // also within one), and compare_revisions() returns DeadlineExceeded.
  std::int64_t timeout_ns = kWaitForever;
};

// Cost of one replay. Latency figures sum each node's percentile (a coarse whole-graph figure).
struct ReplayCost {
  std::uint64_t latency_p50_sum_ns = 0;
  std::uint64_t latency_p99_sum_ns = 0;
  // Payload copies and bytes counted by the replay's CopyStats.
  std::uint64_t copies = 0;
  std::uint64_t copied_bytes = 0;
  // High-water mark of bytes held from the engine's allocator during the replay (buffer pools
  // of the nodes and the engine that use RuntimeHooks::allocator; not the reader's restore
  // pool, nor memory nodes allocate otherwise).
  std::uint64_t allocator_peak_bytes = 0;
  // Sum over the edges of EdgeMetrics::peak_bytes: payload bytes queued at the edges' high-water
  // marks (an upper bound of what was queued at once; shared payloads count per edge).
  std::uint64_t queue_peak_bytes = 0;
};

// Candidate minus base for each ReplayCost figure.
struct ReplayCostDelta {
  std::int64_t latency_p50_sum_ns = 0;
  std::int64_t latency_p99_sum_ns = 0;
  std::int64_t copies = 0;
  std::int64_t copied_bytes = 0;
  std::int64_t allocator_peak_bytes = 0;
  std::int64_t queue_peak_bytes = 0;
};

// Where the comparator of an output came from.
enum class ComparatorSource : std::uint8_t {
  // No rule and no declaration: exact_comparator().
  Default = 0,
  // A rule of CompareOptions::comparators.
  Rule = 1,
  // The determinism declared by the node type the output is bound to.
  Declared = 2,
};

std::string_view comparator_source_name(ComparatorSource source) noexcept;

// One graph output of a candidate against the base.
struct OutputDiff {
  std::string name;
  bool in_base = false;
  bool in_candidate = false;
  // ComparatorVerdict, the comparator's name, and how the packets were paired. An output only
  // one side has fails with the comparator "missing".
  std::string comparator;
  bool pass = false;
  OutputPairing pairing;
  std::vector<ComparisonMetric> metrics;
  std::string detail;
  // Which choice picked the comparator. For Declared: the node type that declared it, what it
  // declared and the tolerance applied (zero unless Numeric).
  ComparatorSource source = ComparatorSource::Default;
  std::string declared_by;
  Determinism determinism = Determinism::Deterministic;
  ComparisonTolerance tolerance;
};

// One replayed revision.
struct RevisionReplay {
  std::string graph;
  std::uint64_t revision = 0;
  // Digests, not packets (max_output_packets is ignored).
  ReplayResult result;
  ReplayCost cost;
};

struct CandidateComparison {
  RevisionReplay replay;
  // Every output passed.
  bool pass = false;
  // Every output of either side, by name.
  std::vector<OutputDiff> outputs;
  ReplayCostDelta delta;
};

struct RevisionComparison {
  // Every candidate passed.
  bool pass = false;
  RevisionReplay base;
  // In the order given.
  std::vector<CandidateComparison> candidates;
};

// Replays the recording into `base` and then into each candidate, one at a time, each on its
// own engine, and compares every candidate's graph outputs with the base's. InvalidArgument
// without candidates, for RemapToNow, loops 0 or start_paused, a bad rule or options, or an output
// a comparator refuses (before any replay runs); a replay that cannot be created or does not
// complete fails the call with its status, naming the revision; DeadlineExceeded after timeout_ns.
Result<RevisionComparison> compare_revisions(const RecordingReader& reader,
                                             const GraphRevision& base,
                                             const std::vector<GraphRevision>& candidates,
                                             const CompareOptions& options = {});

}  // namespace fe::recording
