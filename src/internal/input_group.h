// Input Group runtime: engine-owned group buffers, watermarks, timeouts, policies and the
// built-in matchers (PRD §10). Not thread-safe: the owning graph instance serializes all
// calls with its scheduling lock, and matcher code never calls into the engine.
//
// The scheduler drives a group in two steps while the node can accept an activation:
//   1. ingestion: for each port that still wants packets (wants()), the oldest packet of
//      the port's edges is moved into the group buffer with admit(), unless the group's
//      overflow policy is Block and the packet does not fit (must_wait());
//   2. poll(): resolves expired matches and forms at most one MatchBundle.
// It repeats both while poll() reports progress, and arms a timer for next_deadline().
#pragma once

#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/input_group.h"
#include "flowengine/node.h"
#include "flowengine/status.h"

namespace fe::detail {

inline constexpr std::size_t kNoIndex = static_cast<std::size_t>(-1);
inline constexpr std::int64_t kNever = std::numeric_limits<std::int64_t>::max();
inline constexpr std::int64_t kForever = std::numeric_limits<std::int64_t>::max();

// ---- Runtime ----

// A packet in a group buffer with the fields the matcher extracted on admission.
struct GroupPacket {
  PacketRef packet;
  std::size_t bytes = 0;
  std::int64_t ingest_ns = 0;
  // Admission order within the group.
  std::uint64_t seq = 0;
  // Timestamp field (time-based matchers only).
  std::int64_t time = 0;
  // Epoch fields selected by the epoch rule.
  std::uint64_t config_epoch = 0;
  std::uint64_t membership_epoch = 0;
  // ExactKey: encoded key and its hash.
  std::string key;
  std::uint64_t key_hash = 0;
  // BarrierAll: flagged Barrier, and its id.
  bool barrier = false;
  std::uint64_t barrier_id = 0;
  // Delivered in at least one bundle.
  bool used = false;
  // Deadline Hint (FR-QOS-003): entry into its edge queue plus the edge's latency budget, or
  // kNever; it applies to the first bundle that delivers the packet.
  std::int64_t due_ns = kNever;
};

struct MatchBundle {
  // Per node input port.
  std::vector<std::vector<PacketRef>> inputs;
  MatchInfo info;
  // Packets the bundle took out of the group buffer (reused values, side inputs and
  // defaults are not counted).
  std::size_t consumed = 0;
  // Earliest GroupPacket::due_ns of the packets it delivers for the first time (side inputs
  // and defaults excluded), or kNever.
  std::int64_t due_ns = kNever;
};

// Packet field readers shared by the matchers.
Result<std::int64_t> read_integer(const Packet& packet, const PacketField& field);
// Appends a type-tagged encoding of `field`, so equal encodings mean equal typed values.
Status append_key(const Packet& packet, const PacketField& field, std::string& out);
std::uint64_t hash_key(const std::string& text) noexcept;

// A late packet forwarded to a node output port (LatePolicy::SideOutput).
struct SideOutput {
  std::size_t port = 0;
  PacketRef packet;
};

enum class PollResult : std::uint8_t {
  // Nothing to do until more input, time or a closed port.
  Idle = 0,
  // State changed (packets dropped/resolved) without a bundle; ingest and poll again.
  Progress = 1,
  // `out` holds a bundle.
  Bundle = 2,
};

// Run state of a group for checkpointing (FR-MATCH-025). Buffered packets are kept by
// reference (no payload copy) with their admission order and age; counters and reopened
// late windows are not part of the state. The serialized form (packets with their payload
// bytes) is encode_groups() in internal/state_services.h; `matcher_state` is an opaque
// per-matcher section (empty for the built-in matchers; the custom matcher's ID and
// decision state for MatcherKind::Custom).
struct GroupSnapshot {
  struct Port {
    std::vector<PacketRef> packets;
    std::vector<bool> used;
    std::vector<std::uint64_t> seq;
    std::vector<std::int64_t> age_ns;
    std::int64_t observed_max = kNoWatermark;
    std::int64_t explicit_watermark = kNoWatermark;
    bool closed = false;
    bool blocked = false;
  };
  std::string group;
  MatcherKind matcher = MatcherKind::ZipByOrder;
  std::vector<Port> ports;
  // WindowJoin: per epoch (config, membership) the end of the last fired window.
  std::vector<std::pair<std::pair<std::uint64_t, std::uint64_t>, std::int64_t>> fired_end;
  // BarrierAll alignment.
  bool aligning = false;
  std::uint64_t aligning_id = 0;
  std::int64_t aligning_since_ns = 0;
  bool has_completed = false;
  std::uint64_t last_completed_id = 0;
  std::vector<std::uint8_t> matcher_state;
  // Not OK when the matcher could not save its state: the checkpoint fails with it.
  Status error;
};

class InputGroupRuntime {
 public:
  // `index` is the group's index in the node; `spec` must have been validated.
  static Result<std::unique_ptr<InputGroupRuntime>> create(const NodeDescriptor& descriptor,
                                                           std::size_t index,
                                                           const InputGroupSpec& spec);

  InputGroupRuntime(const InputGroupRuntime&) = delete;
  InputGroupRuntime& operator=(const InputGroupRuntime&) = delete;
  InputGroupRuntime(InputGroupRuntime&&) = delete;
  InputGroupRuntime& operator=(InputGroupRuntime&&) = delete;
  virtual ~InputGroupRuntime() = default;

  std::size_t index() const noexcept { return index_; }
  const std::string& id() const noexcept { return id_; }
  const InputGroupConfig& config() const noexcept { return config_; }
  std::size_t port_count() const noexcept { return ports_.size(); }
  // Node input port index of group-local port `local`.
  std::size_t node_port(std::size_t local) const noexcept { return ports_[local].node_port; }

  // Ingestion.
  bool wants(std::size_t local) const;
  // True when the Block overflow policy keeps `packet` in its edge for now.
  bool must_wait(std::size_t local, const Packet& packet, std::size_t bytes) const;
  // Admits a packet taken from an edge of `local`: late, duplicate and overflow policies
  // apply. `due_ns` is its GroupPacket::due_ns. An error must fail the run.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): port, packet, size, time.
  Status admit(std::size_t local, PacketRef packet, std::size_t bytes, std::int64_t now,
               std::vector<SideOutput>& side, std::int64_t due_ns = kNever);

  // Resolves expired matches and forms at most one bundle. An error must fail the run.
  Result<PollResult> poll(std::int64_t now, MatchBundle& out);
  // Earliest wall-clock time at which poll() has a timeout to apply, or kNever.
  std::int64_t next_deadline() const;

  // End of input on every port (the node's input ended, or was ended at quiescence):
  // incomplete matches resolve with MatchReason::EndOfInput. close_port() closes one port
  // whose edges all delivered End-of-Stream.
  void close();
  void close_port(std::size_t local);
  // An explicit Watermark on the port: no packet with a smaller time follows.
  void advance_watermark(std::size_t local, std::int64_t watermark);

  // Discards every buffered packet and the run state (watermarks, alignment, windows,
  // closed ports). Returns the number of packets discarded.
  std::size_t clear();
  std::size_t buffered_packets() const noexcept { return total_packets_; }
#ifdef FE_HAVE_DEBUG
  // Debug inspection (flowengine/debug.h): calls `visit` with each port's ID and buffered
  // packets in admission order, until it returns false.
  void visit_buffered(
      const std::function<bool(const std::string& port, const GroupPacket& packet)>& visit) const;
#endif

  InputGroupMetrics metrics() const;
  GroupSnapshot snapshot(std::int64_t now) const;
  // Replaces the run state; InvalidArgument when the snapshot belongs to another group
  // layout (or custom matcher). Packets are re-admitted at `now` without
  // late/duplicate/overflow checks.
  Status restore(const GroupSnapshot& snapshot, std::int64_t now);

 protected:
  struct Port {
    std::size_t node_port = 0;
    std::string id;
    PortRole role = PortRole::Required;
    std::deque<GroupPacket> packets;
    std::int64_t observed_max = kNoWatermark;
    std::int64_t explicit_watermark = kNoWatermark;
    bool closed = false;
    // BarrierAll: holds a barrier and takes no packets until alignment ends.
    bool blocked = false;
  };
  // Indices into Port::packets, per group-local port.
  using Picks = std::vector<std::vector<std::size_t>>;
  // A late packet that reopens its window (LatePolicy::ReopenWindow).
  struct ReopenedWindow {
    std::size_t local = 0;
    GroupPacket packet;
    std::int64_t start_ns = 0;
    std::int64_t end_ns = 0;
  };

  InputGroupRuntime(const NodeDescriptor& descriptor, std::size_t index,
                    const InputGroupSpec& spec);

  // ---- Matcher hooks ----
  // Packets a normal (Required/Optional) port still wants.
  virtual std::size_t normal_demand(std::size_t local) const = 0;
  // Whether the matcher reads packet times (and maintains watermarks).
  virtual bool uses_time() const = 0;
  // Duplicate detection: true when `a` and `b` (same port, same epoch) are duplicates.
  virtual bool duplicates(const GroupPacket& a, const GroupPacket& b) const;
  // Matcher-specific fields of an admitted packet (keys, barrier ids).
  virtual Status extract_matcher(std::size_t local, GroupPacket& packet) const;
  // KeySerial key of a bundle (default: stream_key of the first packet in port order).
  virtual std::uint64_t bundle_key(const GroupPacket* reference, const MatchBundle& out) const;
  // Whether bundles formed for `reason` report missing Required ports.
  virtual bool evaluates_missing(MatchReason reason) const;
  // Earliest reference time of a bundle that may contain a packet at `time` (side input
  // history is kept back to it).
  virtual std::int64_t earliest_bundle_time(std::int64_t time) const;
  // Matcher-specific lateness (windows already fired, stale barriers).
  virtual bool matcher_late(std::size_t local, const GroupPacket& packet) const;
  virtual Result<PollResult> match(std::int64_t now, MatchBundle& out) = 0;
  virtual std::int64_t match_deadline() const = 0;
  // Packets of `picks` a bundle takes out of the buffer for good (MatchBundle::consumed).
  virtual std::size_t consumed_count(const Picks& picks) const;
  // Whether bundles consume (remove) the packets of `local`.
  virtual bool consumes(std::size_t local) const;
  // ReopenWindow: fills the window bounds; false when the packet must be dropped instead.
  virtual bool reopen(std::size_t local, const GroupPacket& packet, ReopenedWindow& window) const;
  virtual void reset_matcher() {}
  virtual void snapshot_matcher(GroupSnapshot& /*snapshot*/) const {}
  // Checked before restore() changes anything.
  virtual Status check_matcher_state(const GroupSnapshot& /*snapshot*/) const { return {}; }
  virtual Status restore_matcher(const GroupSnapshot& /*snapshot*/) { return {}; }

  // ---- Helpers for matchers ----
  std::vector<Port>& ports() noexcept { return ports_; }
  const std::vector<Port>& ports() const noexcept { return ports_; }
  // Group-local index of the primary port (kNoIndex when the matcher has none).
  std::size_t primary() const noexcept { return primary_; }
  const std::vector<std::size_t>& required() const noexcept { return required_; }
  // Required and Optional ports.
  const std::vector<std::size_t>& normal() const noexcept { return normal_; }
  bool is_normal(std::size_t local) const noexcept;
  bool is_required(std::size_t local) const noexcept {
    return ports_[local].role == PortRole::Required;
  }
  // Event-time progress of a port: no later packet has a smaller time (kNoWatermark if
  // unknown). Packets below it are late.
  std::int64_t progress(std::size_t local) const noexcept;
  // Progress for decisions: kForever once the port is closed.
  std::int64_t port_watermark(std::size_t local) const noexcept;
  // Minimum port watermark over the Required ports (kNoWatermark if any is unknown).
  std::int64_t group_watermark() const noexcept;
  static bool same_epoch(const GroupPacket& a, const GroupPacket& b) noexcept;
  // Epoch order (config, then membership).
  static bool epoch_before(const GroupPacket& a, const GroupPacket& b) noexcept;
  // Every port in `locals` is closed.
  bool all_closed(const std::vector<std::size_t>& locals) const noexcept;
  // Required ports without a pick.
  std::vector<std::size_t> missing_required(const Picks& picks) const;
  Picks empty_picks() const { return Picks(ports_.size()); }
  // Oldest admission time among the picked packets.
  std::int64_t oldest_ingest(const Picks& picks) const noexcept;
  // Port of the latest admitted picked packet.
  std::size_t last_arrival_port(const Picks& picks) const noexcept;
  bool timed_out(std::int64_t since_ns, std::int64_t now) const noexcept;
  // Whether a timeout may resolve matches (timeout set and policy not Wait).
  bool timeout_applies() const noexcept;
  // Wait never resolves on timeout or end of input.
  bool may_resolve(MatchReason reason) const noexcept;
  std::string describe() const;

  // Builds `out` from `picks` (plus Side inputs and, for missing Required ports under
  // UseDefault, defaults), then removes consumed packets.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): reason, port, time are distinct.
  void fill_bundle(Picks& picks, MatchReason reason, std::size_t trigger_local,
                   std::int64_t ref_time, std::int64_t now, MatchBundle& out);
  // Applies the missing policy to the incomplete match `picks`.
  Result<PollResult> resolve_incomplete(Picks& picks, MatchReason reason, std::size_t trigger_local,
                                        std::int64_t ref_time, std::int64_t now, MatchBundle& out);
  // Removes picked packets of consuming ports (counted as dropped when never used).
  void discard_picks(Picks& picks);
  // Removes picked packets of every port (all_ports) or of consuming ports only.
  void remove_picks(Picks& picks, bool all_ports);
  // Removes packet `position` of `local` (counted as dropped when never used).
  void discard(std::size_t local, std::size_t position);
  // Counts a buffered packet as late and drops it.
  void drop_late(std::size_t local, std::size_t position);

 private:
  std::size_t index_;
  std::string id_;
  InputGroupConfig config_;
  std::vector<Port> ports_;
  std::size_t primary_ = kNoIndex;
  std::vector<std::size_t> required_;
  std::vector<std::size_t> normal_;
  std::vector<std::size_t> side_;
  std::vector<std::size_t> event_;
  // Default packet per local port (UseDefault).
  std::vector<PacketRef> defaults_;
  std::size_t late_output_port_ = kNoIndex;
  std::size_t node_inputs_ = 0;

  Status extract(std::size_t local, GroupPacket& packet) const;
  Status handle_late(std::size_t local, GroupPacket packet, std::vector<SideOutput>& side);
  // Applies the duplicate policy; false when the arriving packet is dropped.
  Result<bool> handle_duplicate(std::size_t local, const GroupPacket& packet);
  bool fits(std::size_t local, std::size_t bytes, std::int64_t time, bool timed) const;
  // Applies the overflow policy; false when the arriving packet is dropped.
  Result<bool> make_room(std::size_t local, const GroupPacket& packet, bool in_port);
  // Drops the oldest evictable packet; false when there is none.
  bool evict_oldest();
  void push(std::size_t local, GroupPacket packet);
  bool side_eligible(const GroupPacket& candidate, const GroupPacket* reference,
                     std::int64_t ref_time) const;
  void attach_side_inputs(const GroupPacket* reference, std::int64_t ref_time, MatchBundle& out);
  void fill_missing(const Picks& picks, MatchReason reason, MatchBundle& out);
  void prune_side_history();
  bool poll_event(std::int64_t now, MatchBundle& out);
  bool poll_reopened(std::int64_t now, MatchBundle& out);
  void record_bundle(const MatchBundle& out, std::int64_t oldest_ingest, std::int64_t now);
  // Checks a snapshot before restore() changes anything: admission order and matcher
  // state.
  Status check_snapshot(const GroupSnapshot& snapshot) const;
  Status fail_incomplete(const std::vector<std::size_t>& missing, MatchReason reason) const;

  std::uint64_t next_seq_ = 0;
  std::size_t total_packets_ = 0;
  std::size_t total_bytes_ = 0;
  std::deque<ReopenedWindow> reopened_;
  // State changed since the last Idle poll (skips re-matching an unchanged buffer). Every
  // path that changes buffers, watermarks or closed ports outside poll() must set it.
  bool changed_ = true;
  // Packets removed so far (detects progress made while polling).
  std::uint64_t removals_ = 0;

  // Metrics.
  std::uint64_t candidates_ = 0;
  std::uint64_t bundles_ = 0;
  std::uint64_t complete_ = 0;
  std::uint64_t partial_ = 0;
  std::uint64_t defaulted_ = 0;
  std::uint64_t incomplete_ = 0;
  std::uint64_t timeouts_ = 0;
  std::uint64_t late_ = 0;
  std::uint64_t duplicates_ = 0;
  std::uint64_t overflows_ = 0;
  std::uint64_t delivered_ = 0;
  std::uint64_t dropped_ = 0;
  std::uint64_t total_wait_ns_ = 0;
  std::uint64_t max_wait_ns_ = 0;
  std::size_t peak_packets_ = 0;
  std::size_t peak_bytes_ = 0;
};

// The group of MatcherKind::Custom (input_group_custom.cpp): creates the node type's
// custom matcher selected by `spec`.
Result<std::unique_ptr<InputGroupRuntime>> create_custom_group(const NodeDescriptor& descriptor,
                                                               std::size_t index,
                                                               const InputGroupSpec& spec);

}  // namespace fe::detail
