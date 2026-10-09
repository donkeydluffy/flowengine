// Input Groups and Matchers (PRD §10, FR-MATCH-001..004, 010..016, 020..025).
//
// A node's input ports are partitioned into Input Groups. Each group has its own Matcher
// and configuration and independently forms MatchBundles; every bundle becomes one
// Activation (FR-SCHED-001), which reports the group that fired and the triggering port
// (fe::ProcessContext::match()).
//
// Declaration and selection (FR-MATCH-001/002): the node type declares its groups in
// NodeDescriptor::input_groups (ports, supported matchers, default configuration and
// allowed ranges); a graph picks a matcher and configuration per node instance and group
// in NodeOptions::input_groups. A node type that declares no group gets one implicit
// group "default" over all its input ports (see kDefaultInputGroup).
//
// Engine responsibilities (FR-MATCH-003): the engine moves packets from a group's edge
// queues into a bounded, engine-owned group buffer, keeps per-port watermarks, runs
// timeouts, applies the missing/duplicate/late/overflow policies, isolates epochs,
// accounts budgets and records metrics. Matched packets are shared PacketRefs: forming a
// bundle never copies payload bytes.
//
// Ingestion: packets enter a group buffer only when the node can accept an activation
// (a concurrency slot is free and its outputs accept data), so a busy or backpressured
// node keeps unconsumed packets in its edges, where the edge's queue-full policy applies.
// Timeouts, watermarks and the end of input are likewise evaluated when the node can
// accept an activation. A group buffer holds at most max_packets packets and max_bytes
// payload bytes; every port keeps one of the max_packets slots, so one busy port cannot
// take them all (bytes are not reserved per port: under OverflowPolicy::Block a buffer
// whose bytes are held by packets that cannot match waits for a timeout or the end of
// input). Matcher state is run-scoped: it is discarded when a run ends.
//
// Control packets (flowengine/packet.h) never enter a group buffer: the engine consumes
// them at the head of the edge, after every data packet before them. A Watermark raises
// the port's watermark (the minimum over the port's edges); End-of-Stream closes the port
// once every edge of the port ended, and incomplete matches waiting for a closed port
// resolve at once (MatchReason::EndOfInput); a Barrier blocks its edge while the node
// aligns it (see BarrierAll).
//
// Roles of the ports in a group (PortRole):
//   Required  needed for a complete match; when one is missing at a decision point the
//             missing policy applies.
//   Optional  included when a matching packet is available; never waited for.
//   Side      a slowly changing value: the latest value (or, in time-based groups, the
//             latest value at or before the bundle time) is attached to every bundle and
//             kept for later bundles. Never waited for; may cross epochs (see
//             InputGroupConfig::side_inputs_cross_epoch).
//   Event     every packet fires its own activation immediately (MatchReason::Event),
//             independently of the matcher.
//
// Matchers (FR-MATCH-010..016). "Normal" ports are the Required and Optional ports;
// times come from InputGroupConfig::timestamp_field (header event time by default).
//   ZipByOrder        pairs the oldest packet of every normal port (arrival order); for
//                     equal-rate streams without reordering. With no Required port it
//                     fires as soon as any normal port has a packet.
//   ExactKey          packets whose key_fields are all equal (same types and values) form
//                     a match; one packet per port, oldest first.
//   NearestTimestamp  for each packet of primary_port (in arrival order), every other
//                     normal port contributes the packet whose time is nearest, within
//                     tolerance_ns inclusive (|t - t_primary| <= tolerance); ties go to
//                     the earlier time. A port is decided once its watermark reaches
//                     t_primary + min(best distance, tolerance).
//   LatestValue       each packet of primary_port is matched with the latest packet of
//                     every other normal port (values are kept and reused; time is not
//                     read). A missing value is waited for under MissingPolicy::Wait;
//                     other policies resolve it once timeout_ns expires, at once when
//                     timeout_ns is 0 (reported as MatchReason::Timeout).
//   LatestBefore      as LatestValue, but the value is the latest one whose time is <= the
//                     primary packet's time (inclusive); decided once the value port's
//                     watermark is past the primary time.
//   WindowJoin        event-time windows over all normal ports (WindowSpec): tumbling and
//                     sliding windows are half-open [start, end); sessions close after a
//                     gap of at least gap_ns. A window fires when the group watermark
//                     reaches its end (or on count, see WindowTrigger), with every packet
//                     of the window per port in time order.
//   AnyInput          every packet fires its own activation; the oldest arrival first.
//   BarrierAll        delivers barriers to the node. In a running graph the engine aligns
//                     every barrier at every node (GraphInstance::inject_barrier): each
//                     input edge that delivered it is blocked until all open edges did.
//                     Once aligned and settled, each BarrierAll group gets one activation
//                     (MatchReason::Complete, MatchInfo::barrier_id) carrying the barrier
//                     packet on every Required port (every normal port if none is
//                     Required; `partial` when a port ended before the barrier), before the
//                     barrier moves downstream. Data packets pass through one per
//                     activation (MatchReason::Passthrough). Since the engine aligns, the
//                     group's timeout and missing policy do not apply to engine barriers.
//                     (The group's own alignment of Barrier-flagged packets, by
//                     barrier_field, applies only to packets admitted directly, which the
//                     engine never does: barriers cannot be emitted by nodes.)
//   Custom            a matching rule supplied by the node type (FR-MATCH-017): it reads the
//                     buffered candidates and decides which form a bundle, while the engine
//                     keeps the buffer, bounds, policies, metrics and checkpoints. See
//                     flowengine/custom_matcher.h.
//
// Watermarks: with WatermarkSource::EventTime, a port's watermark is the highest time
// observed on it minus max_out_of_order_ns, or a higher explicit Watermark packet (with
// WatermarkSource::None only explicit watermarks count); the
// group watermark is the minimum over its Required ports. A packet whose time is below its
// port's watermark is late. ZipByOrder, AnyInput and BarrierAll do not use time.
//
// Decision points: an incomplete match is resolved by the missing policy when it times
// out (timeout_ns of wall-clock time since its oldest packet entered the group buffer,
// MatchReason::Timeout), when event time shows it can no longer complete (Watermark), when
// its packets belong to an older epoch than the rest (EpochChange), and at the end of input
// (EndOfInput: a port is closed once all its edges delivered End-of-Stream; the whole
// group is closed when the node's input ended, or when the engine ends a node's input at
// quiescence; see flowengine/engine.h).
#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/packet.h"
#include "flowengine/status.h"

namespace fe {

// ID of the implicit group of a node type that declares no Input Group. It contains every
// input port in declaration order and uses ZipByOrder with PortRole::Required for ports
// declaring `required` and PortRole::Optional for the others, MissingPolicy::Wait,
// EpochRule::SameConfigEpoch, WatermarkSource::None, max_packets = number of ports and
// max_bytes = 0 (it never holds more than one packet per port). This is the input rule of
// earlier releases: an activation takes the oldest packet of every connected required
// port and of each connected optional port that has one (fan-in edges merged by arrival).
// Since config transactions change the Config Epoch, heads of different epochs are never
// paired (FR-MATCH-022; see the joins note in flowengine/config.h). NodeOptions::input_groups
// may override it under this ID.
inline constexpr std::string_view kDefaultInputGroup = "default";

// Group index of activations that were not formed by an Input Group (sources, flush).
inline constexpr std::size_t kNoInputGroup = static_cast<std::size_t>(-1);

enum class MatcherKind : std::uint8_t {
  ZipByOrder = 0,
  ExactKey = 1,
  NearestTimestamp = 2,
  LatestValue = 3,
  LatestBefore = 4,
  WindowJoin = 5,
  AnyInput = 6,
  BarrierAll = 7,
  // A matcher declared by the node type (InputGroupDescriptor::custom_matchers).
  Custom = 8,
};

std::string_view matcher_kind_name(MatcherKind kind) noexcept;

enum class PortRole : std::uint8_t {
  Required = 0,
  Optional = 1,
  Side = 2,
  Event = 3,
};

std::string_view port_role_name(PortRole role) noexcept;

// What happens to an incomplete match at a decision point (FR-MATCH-020).
enum class MissingPolicy : std::uint8_t {
  // Keep waiting for data. Timeouts do not apply (a timeout with Wait is rejected) and the
  // end of input leaves the packets unconsumed; when event time or an epoch change shows
  // the match can never complete, its packets are dropped.
  Wait = 0,
  // Drop the packets of the incomplete match.
  DropIncomplete = 1,
  // Deliver what is there; MatchInfo::partial is set and missing ports have no packet.
  EmitPartial = 2,
  // Fill every missing Required port with its InputGroupConfig::defaults packet;
  // MatchInfo::defaulted is set. Every Required port that can be missing needs a default.
  UseDefault = 3,
  // Fail the run: DeadlineExceeded after a timeout, FailedPrecondition otherwise.
  FailRun = 4,
};

std::string_view missing_policy_name(MissingPolicy policy) noexcept;

// What happens to a late packet (FR-MATCH-021).
enum class LatePolicy : std::uint8_t {
  Drop = 0,
  // Forward the packet unchanged (shared, zero copy) to the node's output port named by
  // InputGroupConfig::late_output_port, as if the node had emitted it.
  SideOutput = 1,
  // WindowJoin only (restricted): a late packet no older than the watermark minus
  // WindowSpec::allowed_lateness_ns reopens its window, which fires again immediately
  // with only the late packet (MatchReason::Late; earlier packets of the window are not
  // retained). It is buffered under the group bounds like any packet (the overflow policy
  // applies). Older late packets are dropped.
  ReopenWindow = 2,
  // Fail the run with OutOfRange.
  Fail = 3,
};

std::string_view late_policy_name(LatePolicy policy) noexcept;

// What happens when a port receives a packet equal to one it still buffers: same key
// (ExactKey) or same time (NearestTimestamp, LatestBefore, WindowJoin) in the same epoch.
// Other matchers do not detect duplicates.
enum class DuplicatePolicy : std::uint8_t {
  // Buffer both; they match in arrival order.
  KeepAll = 0,
  // Drop the arriving packet.
  KeepFirst = 1,
  // Drop the buffered packet(s) and keep the arriving one.
  KeepLast = 2,
  // Fail the run with AlreadyExists.
  Fail = 3,
};

std::string_view duplicate_policy_name(DuplicatePolicy policy) noexcept;

// What happens when a packet does not fit the group buffer (max_packets, max_bytes,
// max_time_span_ns).
enum class OverflowPolicy : std::uint8_t {
  // Leave the packet in its edge queue until there is room (backpressure through the
  // edge). A packet larger than max_bytes can never fit and fails the run with
  // ResourceExhausted.
  Block = 0,
  // Drop the oldest buffered packets until the arriving one fits.
  DropOldest = 1,
  // Drop the arriving packet.
  DropNewest = 2,
  // Fail the run with ResourceExhausted.
  Fail = 3,
};

std::string_view overflow_policy_name(OverflowPolicy policy) noexcept;

// Epoch isolation of normal ports (FR-MATCH-022). Packets that differ in the selected
// epoch fields never match each other.
enum class EpochRule : std::uint8_t {
  Ignore = 0,
  SameConfigEpoch = 1,
  SameConfigAndMembershipEpoch = 2,
};

enum class WatermarkSource : std::uint8_t {
  // No event-time progress: no late packets; time-based matchers decide only through
  // timeouts and the end of input. Packets are still assumed to arrive in time order per
  // port: candidates and side values older than the current primary / bundle time are
  // pruned, so an out-of-order primary packet may not find them.
  None = 0,
  // Derived from observed packet times and max_out_of_order_ns.
  EventTime = 1,
};

enum class WindowKind : std::uint8_t {
  Tumbling = 0,
  Sliding = 1,
  Session = 2,
};

// When a window fires (aggregate trigger).
enum class WindowTrigger : std::uint8_t {
  // When the group watermark reaches the window end (or it times out / input ends).
  OnClose = 0,
  // Tumbling windows only: the trigger_count earliest packets of a window fire as one
  // bundle as soon as they include every Required port (trigger_count must be >= the number
  // of Required ports); the remainder fires when the window closes.
  OnCount = 1,
};

struct WindowSpec {
  WindowKind kind = WindowKind::Tumbling;
  // Tumbling/Sliding: window length (> 0). Windows start at origin_ns + k * slide.
  std::int64_t size_ns = 0;
  // Sliding: distance between window starts (0 < slide_ns <= size_ns).
  std::int64_t slide_ns = 0;
  // Session: a gap of at least gap_ns between consecutive times starts a new session.
  std::int64_t gap_ns = 0;
  std::int64_t origin_ns = 0;
  WindowTrigger trigger = WindowTrigger::OnClose;
  std::size_t trigger_count = 0;
  // LatePolicy::ReopenWindow horizon.
  std::int64_t allowed_lateness_ns = 0;
};

// A packet field read by a matcher: a header field or a metadata entry. Keys may be of
// any metadata type; times must be integers (nanoseconds). A packet lacking a field the
// group needs fails the run with InvalidArgument.
struct PacketField {
  enum class Source : std::uint8_t {
    Metadata = 0,
    Sequence = 1,
    StreamKey = 2,
    EventTime = 3,
    IngestTime = 4,
    PacketId = 5,
  };

  Source source = Source::EventTime;
  // Metadata key (Source::Metadata only).
  std::string key;

  static PacketField metadata(std::string key);
  static PacketField sequence() { return PacketField{Source::Sequence, {}}; }
  static PacketField stream_key() { return PacketField{Source::StreamKey, {}}; }
  static PacketField event_time() { return PacketField{Source::EventTime, {}}; }
  static PacketField ingest_time() { return PacketField{Source::IngestTime, {}}; }
  static PacketField packet_id() { return PacketField{Source::PacketId, {}}; }

  // "metadata:<key>" or "header.<field>".
  std::string to_string() const;
};

struct PortRoleBinding {
  std::string port;
  PortRole role = PortRole::Required;
};

// Packet used for a missing Required port under MissingPolicy::UseDefault.
struct DefaultInput {
  std::string port;
  Packet packet;
};

// Configuration of one Input Group of a node instance (PRD §10.4). Durations are
// nanoseconds; 0 disables a timeout or limit unless stated otherwise.
struct InputGroupConfig {
  MatcherKind matcher = MatcherKind::ZipByOrder;
  // Roles of the group's ports; ports not listed are Required.
  std::vector<PortRoleBinding> roles;
  // ExactKey: the key, one or more fields.
  std::vector<PacketField> key_fields;
  // Time of a packet for time-based matching and watermarks.
  PacketField timestamp_field = PacketField::event_time();
  // BarrierAll: barrier id.
  PacketField barrier_field = PacketField::sequence();
  // NearestTimestamp/LatestValue/LatestBefore: the trigger port; must be Required.
  std::string primary_port;
  // NearestTimestamp: inclusive match distance (>= 0).
  std::int64_t tolerance_ns = 0;
  // Wall-clock time an incomplete match may wait in the group buffer.
  std::int64_t timeout_ns = 0;
  // Out-of-orderness tolerated before a packet counts as late (>= 0).
  std::int64_t max_out_of_order_ns = 0;
  MissingPolicy missing = MissingPolicy::Wait;
  DuplicatePolicy duplicate = DuplicatePolicy::KeepAll;
  LatePolicy late = LatePolicy::Drop;
  OverflowPolicy overflow = OverflowPolicy::Block;
  // NearestTimestamp only: a candidate packet may be matched to several primary packets.
  // (LatestValue/LatestBefore values and Side inputs are always reused, WindowJoin packets
  // belong to every window that contains them, other matchers use a packet once.)
  bool allow_reuse = false;
  // Group buffer bounds: packets (>= number of ports in the group), payload bytes (>= 1;
  // 0 = bounded only through the edges, allowed for ZipByOrder and AnyInput, which hold at
  // most one packet per port) and time span between the oldest and newest buffered
  // normal packet (0 = unbounded).
  std::size_t max_packets = 64;
  std::size_t max_bytes = std::size_t{64} << 20U;  // 64 MiB
  std::int64_t max_time_span_ns = 0;
  EpochRule epoch_rule = EpochRule::SameConfigEpoch;
  // Side inputs may come from an older epoch than the bundle (LatestBefore across epochs).
  bool side_inputs_cross_epoch = true;
  // Note: with EventTime, a packet more than max_out_of_order_ns behind the newest one on
  // its port is late. ExactKey, LatestValue, ZipByOrder, AnyInput, BarrierAll and Custom
  // factories default to None.
  WatermarkSource watermark = WatermarkSource::EventTime;
  WindowSpec window;
  std::vector<DefaultInput> defaults;
  // LatePolicy::SideOutput: ID of the node output port that receives late packets.
  std::string late_output_port;
  // Custom: ID of the custom matcher (InputGroupDescriptor::custom_matchers) and the
  // parameters handed to its factory. Both must be empty for the other matchers.
  std::string custom_matcher;
  Metadata custom_params;

  // Role of `port` (Required when not listed).
  PortRole role_of(std::string_view port) const noexcept;

  // Configurations with the matcher's usual defaults.
  static InputGroupConfig zip_by_order();
  static InputGroupConfig exact_key(std::vector<PacketField> fields);
  static InputGroupConfig nearest_timestamp(std::string primary_port, std::int64_t tolerance_ns);
  static InputGroupConfig latest_value(std::string primary_port);
  static InputGroupConfig latest_before(std::string primary_port);
  static InputGroupConfig window_join(WindowSpec window);
  static InputGroupConfig any_input();
  static InputGroupConfig barrier_all();
  static InputGroupConfig custom(std::string matcher_id);
};

inline constexpr std::int64_t kUnlimitedNs = std::numeric_limits<std::int64_t>::max();

// Ranges a node type allows for its group's configuration (FR-MATCH-002). Lower bounds
// are those of InputGroupConfig.
struct InputGroupLimits {
  std::size_t max_packets = std::size_t{1} << 16U;
  std::size_t max_bytes = std::size_t{1} << 30U;  // 1 GiB
  std::int64_t max_tolerance_ns = kUnlimitedNs;
  std::int64_t max_timeout_ns = kUnlimitedNs;
  std::int64_t max_out_of_order_ns = kUnlimitedNs;
  // Longest window size, slide and session gap.
  std::int64_t max_window_ns = kUnlimitedNs;
  std::int64_t max_time_span_ns = kUnlimitedNs;
};

class CustomMatcher;  // flowengine/custom_matcher.h

// Creates the matcher of one Input Group of one graph instance from the group's
// configuration (custom_params carries the instance's parameters). An error fails the
// instantiation. May be called concurrently for different instances.
using CustomMatcherFactory =
    std::function<Result<std::unique_ptr<CustomMatcher>>(const InputGroupConfig& config)>;

// A custom matcher a node type provides for one of its groups.
struct CustomMatcherType {
  // Unique within the group; letters, digits, '_' and '-'.
  std::string id;
  CustomMatcherFactory factory;
};

// An Input Group declared by a node type. Every input port of a node type that declares
// groups belongs to exactly one group.
struct InputGroupDescriptor {
  // Unique among the node's groups; letters, digits, '_' and '-'.
  std::string id;
  // Input port IDs, in the order the group considers them.
  std::vector<std::string> ports;
  // Matchers an instance may select; empty allows only defaults.matcher.
  std::vector<MatcherKind> matchers;
  InputGroupConfig defaults;
  InputGroupLimits limits;
  // Custom matchers an instance may select with MatcherKind::Custom (which `matchers` must
  // allow) and InputGroupConfig::custom_matcher.
  std::vector<CustomMatcherType> custom_matchers;
};

// The effective group of a node in a graph revision (declared or implicit), with the
// configuration the instance selected.
struct InputGroupSpec {
  std::string id;
  std::vector<std::string> ports;
  InputGroupConfig config;
};

// Bound on the matcher buffers of a node, a graph or an engine (FR-MATCH-023): the sum of
// the max_packets / max_bytes of the groups below it. 0 = no bound. GraphBuilder checks the
// node and graph bounds; Engine::instantiate reserves the graph's total against the
// engine bound until the instance is destroyed. Groups with max_bytes = 0 are bounded by
// their edges and are not counted against byte bounds.
struct MatcherBudget {
  std::size_t max_packets = 0;
  std::size_t max_bytes = 0;
};

// Why a bundle was formed.
enum class MatchReason : std::uint8_t {
  // Every Required port matched (for WindowJoin: the window closed or reached its count).
  Complete = 0,
  // An incomplete match timed out (timeout_ns).
  Timeout = 1,
  // Event time showed the match can no longer complete.
  Watermark = 2,
  // Input ended (SingleShot: the run quiesced).
  EndOfInput = 3,
  // The match's packets belong to an older epoch than newer packets on another port.
  EpochChange = 4,
  // A packet on an Event port.
  Event = 5,
  // BarrierAll: a non-barrier packet passed through.
  Passthrough = 6,
  // WindowJoin: a late packet reopened its window (LatePolicy::ReopenWindow).
  Late = 7,
};

std::string_view match_reason_name(MatchReason reason) noexcept;

// What formed an activation (FR-MATCH-015: the triggering port is reported).
struct MatchInfo {
  // Index into the node's groups (NodeDescriptor::input_groups, or 0 for the implicit
  // group); kNoInputGroup for source and flush activations.
  std::size_t group = kNoInputGroup;
  // Valid while the activation runs (do not keep it beyond process() / the completion).
  std::string_view group_id;
  MatcherKind matcher = MatcherKind::ZipByOrder;
  MatchReason reason = MatchReason::Complete;
  // Input port index whose packet triggered or completed the bundle: the primary port for
  // NearestTimestamp/LatestValue/LatestBefore, the arriving port for AnyInput, Event and
  // Passthrough, the last arrival otherwise; NodeDescriptor::kNoPort when a window closed
  // by watermark.
  std::size_t trigger_port = static_cast<std::size_t>(-1);
  // Some Required port has no packet (MissingPolicy::EmitPartial).
  bool partial = false;
  // Some Required port carries its default packet (MissingPolicy::UseDefault).
  bool defaulted = false;
  // Concurrency key (KeySerial): a hash of the key for ExactKey, otherwise the stream_key
  // of the first packet in port order.
  std::uint64_t key = 0;
  // Reference time: the primary packet's time, the window start, or 0.
  std::int64_t time_ns = 0;
  // WindowJoin: window bounds [start, end).
  std::int64_t window_start_ns = 0;
  std::int64_t window_end_ns = 0;
  // BarrierAll: the aligned barrier id.
  std::uint64_t barrier_id = 0;
};

inline constexpr std::int64_t kNoWatermark = std::numeric_limits<std::int64_t>::min();

// Matcher metrics of one Input Group (FR-MATCH-024, FR-OBS-003). Counters are cumulative
// over the graph instance lifetime.
struct InputGroupMetrics {
  std::string node;
  std::string group;
  MatcherKind matcher = MatcherKind::ZipByOrder;
  // Packets admitted from the edges (candidates).
  std::uint64_t candidates = 0;
  // Activations formed, and how many of them were complete / partial / defaulted.
  std::uint64_t bundles = 0;
  std::uint64_t complete = 0;
  std::uint64_t partial = 0;
  std::uint64_t defaulted = 0;
  // Incomplete matches resolved by the missing policy (any reason), and decisions forced
  // by timeout_ns (incomplete or not).
  std::uint64_t incomplete = 0;
  std::uint64_t timeouts = 0;
  std::uint64_t late = 0;
  std::uint64_t duplicates = 0;
  std::uint64_t overflows = 0;
  // Packets delivered in at least one bundle, and packets discarded (incomplete, late,
  // duplicate, overflow, unmatched candidates, epoch changes).
  std::uint64_t delivered = 0;
  std::uint64_t dropped = 0;
  // delivered / (delivered + dropped), 0 when both are 0.
  double match_success_rate = 0.0;
  // Time from a bundle's oldest packet entering the group buffer to the bundle.
  std::uint64_t total_wait_ns = 0;
  std::uint64_t max_wait_ns = 0;
  // Current and peak group buffer contents, and the configured bounds.
  std::size_t buffered_packets = 0;
  std::size_t buffered_bytes = 0;
  std::size_t peak_packets = 0;
  std::size_t peak_bytes = 0;
  std::size_t max_packets = 0;
  std::size_t max_bytes = 0;
  // Group watermark, kNoWatermark when not established.
  std::int64_t watermark_ns = kNoWatermark;
};

}  // namespace fe
