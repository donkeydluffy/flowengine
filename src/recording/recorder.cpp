// Recorder: the packet tap, pre-record rings, the bounded writer queue and its overflow
// policy, the event pump (timeline, triggers, artifact manifests) and the writer thread.
//
// Concurrency. One lock (`mutex_`) guards the channels, rings, queue, level caps and
// counters. The tap takes it with a graph instance's scheduling lock held (lock order:
// instance lock -> recorder lock -> event bus lock), so nothing here calls into the engine,
// a log sink or user code while holding it; events the recorder publishes are collected
// under the lock and published after it is released. The writer thread holds the lock only
// to pop and account queue entries; encoding, codecs, I/O and the bandwidth wait happen
// without it, so the tap never waits for the disk.
#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <filesystem>
#include <functional>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <optional>
#include <set>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <tuple>
#include <utility>
#include <vector>

#include "flowengine/artifact.h"
#include "flowengine/config.h"
#include "flowengine/engine.h"
#include "flowengine/event.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/operation.h"
#include "flowengine/packet.h"
#include "flowengine/packet_tap.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/run_plan.h"
#include "flowengine/status.h"
#include "flowengine/version.h"

#include "internal/artifact_catalog.h"
#include "internal/clock.h"
#include "internal/engine_access.h"
#include "internal/event_bus.h"
#include "platform/build_info.h"
#include "recording/format.h"
#include "recording/writer.h"

namespace fe::recording {
namespace detail {
namespace {

constexpr std::string_view kComponent = "recording";
constexpr std::string_view kRedacted = "<redacted>";
// Estimated memory of a queued record besides its payload.
constexpr std::size_t kItemOverhead = 256;
constexpr std::size_t kMetadataEntryOverhead = 48;
constexpr std::size_t kEventSubscriptionCapacity = 4096;

enum class ItemType : std::uint8_t {
  Packet,
  Timeline,
  Loss,
  Trigger,
  Artifact,
  LevelChange,
  Debug,
  Graph,
  Plan,
  Channel,
  Membership,
  Source,
};

// Header records: written between chunks and repeated in every segment.
bool is_header(ItemType type) noexcept {
  return type == ItemType::Graph || type == ItemType::Plan || type == ItemType::Channel ||
         type == ItemType::Membership || type == ItemType::Source;
}

// A queued (or ring) record. Packet records hold what their level needs: a header copy
// (HeaderOnly), plus a metadata copy (HeaderMetadata), or the shared packet (FullPayload).
struct Item {
  ItemType type = ItemType::Packet;
  std::uint64_t sequence = 0;
  std::int64_t time_ns = 0;
  std::size_t bytes = 0;

  std::uint32_t channel = 0;
  RecordLevel level = RecordLevel::HeaderOnly;
  bool degraded = false;
  bool control = false;
  PacketHeader header;
  std::uint32_t payload_count = 0;
  std::uint64_t payload_bytes = 0;
  Metadata metadata;
  PacketRef packet;

  LossRecord loss;
  LevelChangeRecord level_change;
  std::shared_ptr<const TimelineEntry> timeline;
  std::shared_ptr<const TriggerRecord> trigger;
  std::shared_ptr<const ArtifactInfo> artifact;
  std::shared_ptr<const DebugRecord> debug;
  std::shared_ptr<const RecordedGraph> graph;
  std::shared_ptr<const RecordedPlan> plan;
  std::shared_ptr<const RecordedChannel> channel_info;
  std::shared_ptr<const RecordedMembership> membership;
  std::shared_ptr<const RecordedGraphSource> source;
};

struct ChannelState {
  std::shared_ptr<const RecordedChannel> info;
  RecordLevel level = RecordLevel::HeaderOnly;
  std::uint64_t sampled = 0;
  // Triggered mode: the pre-record ring (Item::sequence holds the tap order).
  std::deque<Item> ring;
  std::size_t ring_bytes = 0;
};

// An event to publish once the lock is released.
struct Notice {
  EventKind kind = EventKind::Recording;
  LogLevel severity = LogLevel::Info;
  std::string message;
  Status error;
  // The recording stopped by itself: RecorderOptions::on_stopped follows the notice.
  bool stopped = false;
};

std::size_t metadata_bytes(const Metadata& metadata) noexcept {
  std::size_t bytes = 0;
  for (const auto& [key, value] : metadata.entries()) {
    bytes += kMetadataEntryOverhead + key.size();
    if (const auto* text = std::get_if<std::string>(&value)) {
      bytes += text->size();
    }
  }
  return bytes;
}

void account(Item& item) noexcept {
  item.bytes = kItemOverhead + metadata_bytes(item.metadata);
  if (item.packet != nullptr) {
    item.bytes +=
        static_cast<std::size_t>(item.payload_bytes) + metadata_bytes(item.packet->metadata());
  }
}

std::int64_t steady_now() {
  return fe::detail::monotonic_ns();
}

std::int64_t system_now() {
  return std::chrono::duration_cast<std::chrono::nanoseconds>(
             std::chrono::system_clock::now().time_since_epoch())
      .count();
}

std::string join(const std::vector<std::string>& items) {
  std::string out;
  for (const std::string& item : items) {
    out += (out.empty() ? "" : ",") + item;
  }
  return out;
}

// Typed event payloads as details (TimelineEntry::details).
StringPairs event_details(const Event& event) {
  StringPairs details;
  if (event.kind == EventKind::RunStateChanged) {
    details.emplace_back("run.state", std::string(run_state_name(event.run_state)));
    details.emplace_back("run.mode", std::string(run_mode_name(event.run_mode)));
  }
  if (event.config.has_value()) {
    const ConfigCommit& commit = *event.config;
    details.emplace_back("config.epoch", std::to_string(commit.epoch));
    details.emplace_back("config.mode", std::string(update_mode_name(commit.mode)));
    details.emplace_back("config.barrier", std::to_string(commit.barrier_id));
    details.emplace_back("config.nodes", join(commit.nodes));
  }
  if (event.run_event.has_value()) {
    const RunEvent& run = *event.run_event;
    details.emplace_back("run_event", std::string(run_event_kind_name(run.kind)));
    if (run.phase.has_value()) {
      details.emplace_back("run_event.phase", std::string(phase_kind_name(*run.phase)));
    }
    details.emplace_back("run_event.state", std::string(phase_state_name(run.state)));
    details.emplace_back("run_event.attempt", std::to_string(run.attempt));
    details.emplace_back("run_event.trigger", run.trigger);
    details.emplace_back("run_event.inputs", join(run.inputs));
    details.emplace_back("run_event.artifacts", join(run.artifacts));
  }
  if (event.operation.has_value()) {
    const OperationRecord& operation = *event.operation;
    details.emplace_back("operation.id", std::to_string(operation.id));
    details.emplace_back("operation.name", operation.operation);
    details.emplace_back("operation.node", operation.node);
    details.emplace_back("operation.caller", operation.caller);
    details.emplace_back("operation.state", std::string(operation_state_name(operation.state)));
    details.emplace_back("operation.params", operation.param_digest);
  }
  if (event.checkpoint.has_value()) {
    details.emplace_back("checkpoint.id", std::to_string(event.checkpoint->id));
    details.emplace_back("checkpoint.name", event.checkpoint->name);
    details.emplace_back("checkpoint.location", event.checkpoint->location);
  }
  return details;
}

RecordedGraph describe_graph(const GraphRevision& graph) {
  RecordedGraph recorded;
  recorded.name = graph.name();
  recorded.revision = graph.revision();
  const auto ports = [](const std::vector<PortDescriptor>& descriptors) {
    std::vector<RecordedPort> out;
    out.reserve(descriptors.size());
    for (const PortDescriptor& port : descriptors) {
      out.push_back({port.id, port.data_type, port.schema_id, port.schema_version});
    }
    return out;
  };
  for (const GraphNode& node : graph.nodes()) {
    recorded.nodes.push_back({node.id, node.type_id, node.descriptor.version,
                              node.descriptor.implementation_version, ports(node.descriptor.inputs),
                              ports(node.descriptor.outputs)});
  }
  for (const GraphEdge& edge : graph.edges()) {
    recorded.edges.push_back({edge.id, edge.from.node, edge.from.port, edge.to.node, edge.to.port});
  }
  for (const GraphPortBinding& input : graph.inputs()) {
    recorded.edges.push_back({"input:" + input.name + "->" + input.node + "." + input.port,
                              "input:" + input.name, "out", input.node, input.port});
  }
  for (const GraphPortBinding& output : graph.outputs()) {
    recorded.edges.push_back({output.node + "." + output.port + "->output:" + output.name,
                              output.node, output.port, "output:" + output.name, "in"});
  }
  return recorded;
}

bool packet_point_matches(const RecordingPoint& point, const TapPoint& site) {
  if (!point.graph.empty() && point.graph != site.graph->name()) {
    return false;
  }
  switch (point.kind) {
    case PointKind::OutputPort:
      return site.from_port_edge == 0 && site.from_node == point.node &&
             site.from_port == point.port;
    case PointKind::InputPort:
      return site.to_node == point.node && site.to_port == point.port;
    case PointKind::Edge:
      return site.edge == point.edge;
    case PointKind::Phase:
      return is_packet_level(point.level) && site.from_port_edge == 0 && site.phase.has_value() &&
             *site.phase == point.phase;
    case PointKind::Run:
      return is_packet_level(point.level) && site.from_port_edge == 0;
  }
  return false;
}

// Whether a Timeline / ArtifactManifest point covers something of `graph` in `phase`
// (empty graph = unknown, matches).
bool scope_matches(const RecordingPoint& point, std::string_view graph,
                   std::optional<PhaseKind> phase) {
  if (!point.graph.empty() && !graph.empty() && point.graph != graph) {
    return false;
  }
  return point.kind == PointKind::Run || (phase.has_value() && *phase == point.phase);
}

std::optional<PhaseKind> phase_from_name(std::string_view name) {
  for (std::size_t i = 0; i < kPhaseCount; ++i) {
    const auto kind = static_cast<PhaseKind>(i);
    if (phase_kind_name(kind) == name) {
      return kind;
    }
  }
  return std::nullopt;
}

}  // namespace

class RecorderCore final : public PacketTap, public LogSink {
 public:
  RecorderCore(RecordingPolicy policy, RecorderOptions options)
      : policy_(std::move(policy)),
        options_(std::move(options)),
        custom_clock_(static_cast<bool>(options_.clock)) {
    if (options_.storage == nullptr) {
      options_.storage = local_storage();
    }
    std::error_code error;
    const std::filesystem::path absolute = std::filesystem::absolute(policy_.directory, error);
    holder_ =
        (error ? std::filesystem::path(policy_.directory) : absolute).lexically_normal().string();
    if (!options_.clock) {
      options_.clock = steady_now;
    }
    for (const RecordingPoint& point : policy_.points) {
      timeline_points_ = timeline_points_ || point.level == RecordLevel::Timeline;
      artifact_points_ = artifact_points_ || point.level == RecordLevel::ArtifactManifest;
    }
  }
  RecorderCore(const RecorderCore&) = delete;
  RecorderCore& operator=(const RecorderCore&) = delete;
  RecorderCore(RecorderCore&&) = delete;
  RecorderCore& operator=(RecorderCore&&) = delete;
  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  ~RecorderCore() override { (void)stop(); }

  Status start();
  TapToken wants(const TapPoint& point) override;
  void on_packet(TapToken token, const PacketRef& packet) noexcept override;
  void write(const LogRecord& record) noexcept override;
  Status attach(Engine& engine);
  Status describe(const RunPlan& plan);
  Status describe_source(const RecordedGraphSource& source);
  Status trigger(std::string reason);
  Status stop();
  RecorderStats stats() const;
  const std::string& directory() const noexcept { return policy_.directory; }

 private:
  StringPairs base_metadata() const;
  std::vector<std::pair<std::string, std::uint64_t>> statistics() const;

  // Lock held for every *_locked function.
  bool passes_filters_locked(const Packet& packet) const;
  static Item packet_item(std::uint32_t channel, const ChannelState& state, const PacketRef& packet,
                          bool control, std::int64_t now);
  void apply_cap_locked(Item& item, RecordLevel cap);
  void push_ring_locked(ChannelState& state, Item item, std::int64_t now);
  // Queues a record under the overflow policy; false when it was dropped.
  bool enqueue_locked(Item item, std::vector<Notice>& notices);
  // Queues a record outside the bounds (metadata and markers).
  void enqueue_exempt_locked(Item item);
  // Records the Membership Epoch of the instance offering `site`, once per instance.
  void note_membership_locked(const TapPoint& site);
  void note_loss_locked(std::uint32_t channel, std::uint64_t count, LossReason reason,
                        std::int64_t now, std::vector<Notice>& notices);
  void update_cap_locked(std::vector<Notice>& notices);
  void change_level_locked(RecordLevel level, const std::string& reason,
                           std::vector<Notice>& notices);
  void trigger_locked(std::string reason, std::int64_t now, std::vector<Notice>& notices);
  void stop_locked(const Status& reason, EventKind kind, std::vector<Notice>& notices);
  double fill_locked() const noexcept;
  std::uint32_t channel_for_locked(std::uint32_t point, const TapPoint& site);

  // `text` with the directory replaced by RecorderOptions::name.
  std::string named(std::string text) const;
  void publish(std::vector<Notice>& notices);
  void pump_events();
  void handle_event(const Event& event);
  bool is_anomaly(const Event& event) const;
  void scan_artifacts();
  void writer_main();
  // Encodes or writes one dequeued record (no lock held); the failure for the caller.
  Status process(const Item& item, WriteFailure& failure);
  // What a failed write lost: packets, and the open chunk's entries (consecutive
  // sequences from `first`).
  struct Lost {
    std::uint32_t packets = 0;
    std::uint32_t entries = 0;
    std::uint64_t first = 0;
  };
  Lost at_risk(const Item* item) const;
  void handle_failure_locked(const Status& status, WriteFailure failure, const Lost& lost,
                             std::vector<Notice>& notices);
  // Writer steps (lock held on entry and exit): pops and writes the next queued record;
  // waits for records or the open chunk's deadline (false when the chunk is due); handles
  // the outcome of a write.
  void write_item(std::unique_lock<std::mutex>& lock, std::int64_t& chunk_started);
  bool wait_for_work(std::unique_lock<std::mutex>& lock, std::int64_t chunk_started);
  void after_write_locked(const Status& status, WriteFailure failure, const Lost& lost,
                          std::unique_lock<std::mutex>& lock);

  RecordingPolicy policy_;
  RecorderOptions options_;
  bool custom_clock_ = false;
  bool timeline_points_ = false;
  bool artifact_points_ = false;

  mutable std::mutex mutex_;
  std::condition_variable writer_cv_;
  RecorderState state_ = RecorderState::Recording;
  Status stop_reason_;
  bool stop_called_ = false;
  bool stopping_ = false;
  bool attached_ = false;
  // Channels by id - 1, their keys, and the sites (tap tokens - 1) with their channels.
  std::vector<ChannelState> channels_;
  std::map<std::tuple<std::uint32_t, std::uint64_t, std::uint64_t, std::string>, std::uint32_t>
      channel_keys_;
  std::vector<std::vector<std::uint32_t>> sites_;
  std::map<std::vector<std::uint32_t>, TapToken> site_keys_;
  std::set<std::pair<std::string, std::uint64_t>> graphs_;
  // Graph instances whose Membership Epoch was recorded: graph, revision, Run, phase (0xFF
  // none) and epoch.
  std::set<std::tuple<std::string, std::uint64_t, std::uint64_t, int, std::uint64_t>> memberships_;
  // Graph sources recorded: graph, revision, source revision and Membership Epoch.
  std::set<std::tuple<std::string, std::uint64_t, std::uint64_t, std::uint64_t>> sources_;
  std::deque<Item> queue_;
  std::size_t queue_bytes_ = 0;
  std::size_t queue_packets_ = 0;
  std::uint64_t next_sequence_ = 1;
  std::uint64_t tap_order_ = 0;
  RecordLevel overflow_cap_ = RecordLevel::FullPayload;
  RecordLevel disk_cap_ = RecordLevel::FullPayload;
  // A drop was reported and the queue has not drained since.
  bool dropping_ = false;
  std::int64_t post_until_ = std::numeric_limits<std::int64_t>::min();
  RecorderStats stats_;
  WriterStats writer_stats_;
  std::shared_ptr<fe::detail::EventBus> bus_;

  // Event pump.
  std::unique_ptr<EventSubscription> subscription_;
  std::optional<ArtifactCatalog> catalog_;
  std::set<std::uint64_t> artifacts_seen_;
  // The recording holds the artifacts it lists by its absolute directory (FR-ART-004).
  std::string holder_;
  std::thread pump_;

  std::unique_ptr<SegmentWriter> writer_;
  // The writer cannot continue (stopped by a write failure): records are discarded. Written
  // under the lock by the writer thread, which alone may read it without the lock.
  bool broken_ = false;
  std::thread writer_thread_;
};

// ---- Setup ----

StringPairs RecorderCore::base_metadata() const {
  static std::atomic<std::uint64_t> counter{0};
  StringPairs metadata;
  const std::int64_t created = system_now();
  metadata.emplace_back("fe.format",
                        std::to_string(kFormatMajor) + "." + std::to_string(kFormatMinor));
  metadata.emplace_back("fe.engine.version", std::to_string(kApiVersionMajor) + "." +
                                                 std::to_string(kApiVersionMinor) + "." +
                                                 std::to_string(kApiVersionPatch));
  metadata.emplace_back("fe.platform", fe::platform::os_name());
  metadata.emplace_back("fe.arch", fe::platform::arch_name());
  metadata.emplace_back("fe.compiler", fe::platform::compiler_name());
  metadata.emplace_back("fe.byte_order", "little");
  metadata.emplace_back("fe.recording.id",
                        std::to_string(created) + "-" + std::to_string(counter.fetch_add(1) + 1));
  metadata.emplace_back("fe.recording.created_system_ns", std::to_string(created));
  metadata.emplace_back("fe.clock", custom_clock_ ? "custom" : "steady");
  metadata.emplace_back("fe.policy.mode",
                        policy_.mode == RecordMode::Continuous ? "Continuous" : "Triggered");
  for (std::size_t i = 0; i < policy_.points.size(); ++i) {
    const RecordingPoint& point = policy_.points[i];
    std::string text = std::string(point_kind_name(point.kind)) + " " +
                       std::string(record_level_name(point.level));
    if (!point.graph.empty()) {
      text += " graph=" + point.graph;
    }
    if (point.kind == PointKind::OutputPort || point.kind == PointKind::InputPort) {
      text += " port=" + point.node + "." + point.port;
    } else if (point.kind == PointKind::Edge) {
      text += " edge=" + point.edge;
    } else if (point.kind == PointKind::Phase) {
      text += " phase=" + std::string(phase_kind_name(point.phase));
    }
    metadata.emplace_back("fe.policy.point." + std::to_string(i), text);
  }
  if (policy_.mode == RecordMode::Triggered) {
    metadata.emplace_back("fe.policy.pre_window_ns", std::to_string(policy_.trigger.pre_window_ns));
    metadata.emplace_back("fe.policy.post_window_ns",
                          std::to_string(policy_.trigger.post_window_ns));
  }
  const RecordingLimits& limits = policy_.limits;
  metadata.emplace_back("fe.policy.overflow", std::string(overflow_policy_name(limits.overflow)));
  metadata.emplace_back("fe.policy.disk_full",
                        std::string(disk_full_policy_name(limits.disk_full)));
  metadata.emplace_back("fe.policy.max_total_bytes", limits.max_total_bytes == kUnboundedCapacity
                                                         ? std::string("unbounded")
                                                         : std::to_string(limits.max_total_bytes));
  metadata.emplace_back("fe.policy.write_bytes_per_second",
                        std::to_string(limits.write_bytes_per_second));
  metadata.emplace_back("fe.policy.compression", policy_.compression != nullptr
                                                     ? std::string(policy_.compression->name())
                                                     : "none");
  metadata.emplace_back("fe.policy.encryption", policy_.encryption != nullptr
                                                    ? std::string(policy_.encryption->name())
                                                    : "none");
  for (const auto& entry : policy_.user_metadata) {
    metadata.push_back(entry);
  }
  return metadata;
}

std::vector<std::pair<std::string, std::uint64_t>> RecorderCore::statistics() const {
  const RecorderStats s = stats();
  return {{"packets_seen", s.packets_seen},
          {"packets_filtered", s.packets_filtered},
          {"packets_sampled_out", s.packets_sampled_out},
          {"packets_recorded", s.packets_recorded},
          {"packets_dropped", s.packets_dropped},
          {"packets_degraded", s.packets_degraded},
          {"ring_evicted", s.ring_evicted},
          {"timeline_recorded", s.timeline_recorded},
          {"timeline_dropped", s.timeline_dropped},
          {"events_lost", s.events_lost},
          {"artifacts_recorded", s.artifacts_recorded},
          {"triggers", s.triggers},
          {"disk_full", s.disk_full}};
}

Status RecorderCore::start() {
  SegmentWriter::Config config;
  config.storage = options_.storage;
  config.directory = policy_.directory;
  config.limits = policy_.limits;
  config.compression = policy_.compression;
  config.encryption = policy_.encryption;
  config.metadata = base_metadata();
  config.clock = options_.clock;
  config.statistics = [this] { return statistics(); };
  writer_ = std::make_unique<SegmentWriter>(std::move(config));
  FE_RETURN_IF_ERROR(writer_->open());
  writer_stats_ = writer_->stats();
  writer_thread_ = std::thread([this] { writer_main(); });
  return {};
}

// ---- Tap ----

std::uint32_t RecorderCore::channel_for_locked(std::uint32_t point, const TapPoint& site) {
  const auto key =
      std::make_tuple(point, site.graph->revision(), site.plan_run_id, std::string(site.edge));
  const auto found = channel_keys_.find(key);
  if (found != channel_keys_.end()) {
    return found->second;
  }
  if (graphs_.emplace(site.graph->name(), site.graph->revision()).second) {
    Item graph;
    graph.type = ItemType::Graph;
    graph.graph = std::make_shared<const RecordedGraph>(describe_graph(*site.graph));
    enqueue_exempt_locked(std::move(graph));
  }
  const RecordingPoint& spec = policy_.points[point];
  auto info = std::make_shared<RecordedChannel>();
  info->id = static_cast<std::uint32_t>(channels_.size() + 1);
  info->point = point;
  info->point_kind = spec.kind;
  info->level = spec.level;
  info->graph = site.graph->name();
  info->graph_revision = site.graph->revision();
  info->phase = site.phase;
  info->plan_run_id = site.plan_run_id;
  info->edge = std::string(site.edge);
  info->from_node = std::string(site.from_node);
  info->from_port = std::string(site.from_port);
  info->to_node = std::string(site.to_node);
  info->to_port = std::string(site.to_port);
  ChannelState state;
  state.info = info;
  state.level = spec.level;
  channels_.push_back(std::move(state));
  channel_keys_.emplace(key, info->id);
  Item channel;
  channel.type = ItemType::Channel;
  channel.channel_info = std::move(info);
  enqueue_exempt_locked(std::move(channel));
  return static_cast<std::uint32_t>(channels_.size());
}

void RecorderCore::note_membership_locked(const TapPoint& site) {
  const int phase = site.phase.has_value() ? static_cast<int>(*site.phase) : 0xFF;
  if (!memberships_
           .emplace(site.graph->name(), site.graph->revision(), site.plan_run_id, phase,
                    site.membership_epoch)
           .second) {
    return;
  }
  auto membership = std::make_shared<RecordedMembership>();
  membership->graph = site.graph->name();
  membership->graph_revision = site.graph->revision();
  membership->plan_run_id = site.plan_run_id;
  membership->phase = site.phase;
  membership->membership_epoch = site.membership_epoch;
  membership->time_ns = options_.clock();
  Item item;
  item.type = ItemType::Membership;
  item.membership = std::move(membership);
  enqueue_exempt_locked(std::move(item));
}

TapToken RecorderCore::wants(const TapPoint& point) {
  if (point.graph == nullptr) {
    return kNoTap;
  }
  const std::scoped_lock lock(mutex_);
  if (state_ != RecorderState::Recording) {
    return kNoTap;
  }
  note_membership_locked(point);
  std::vector<std::uint32_t> channels;
  for (std::size_t i = 0; i < policy_.points.size(); ++i) {
    if (packet_point_matches(policy_.points[i], point)) {
      channels.push_back(channel_for_locked(static_cast<std::uint32_t>(i), point));
    }
  }
  if (channels.empty()) {
    return kNoTap;
  }
  const auto found = site_keys_.find(channels);
  if (found != site_keys_.end()) {
    return found->second;
  }
  sites_.push_back(channels);
  const auto token = static_cast<TapToken>(sites_.size());
  site_keys_.emplace(std::move(channels), token);
  writer_cv_.notify_one();
  return token;
}

bool RecorderCore::passes_filters_locked(const Packet& packet) const {
  const RecordFilter& filter = policy_.filter;
  const PacketHeader& header = packet.header();
  if (!filter.stream_keys.empty() && std::find(filter.stream_keys.begin(), filter.stream_keys.end(),
                                               header.stream_key) == filter.stream_keys.end()) {
    return false;
  }
  if (header.sequence < filter.min_frame || header.sequence > filter.max_frame ||
      header.event_time_ns < filter.min_event_time_ns ||
      header.event_time_ns > filter.max_event_time_ns) {
    return false;
  }
  if (!filter.devices.empty()) {
    const auto* device = packet.metadata().get<std::string>(filter.device_key);
    if (device == nullptr ||
        std::find(filter.devices.begin(), filter.devices.end(), *device) == filter.devices.end()) {
      return false;
    }
  }
  return true;
}

Item RecorderCore::packet_item(std::uint32_t channel, const ChannelState& state,
                               const PacketRef& packet, bool control, std::int64_t now) {
  Item item;
  item.type = ItemType::Packet;
  item.channel = channel;
  item.time_ns = now;
  item.control = control;
  item.level = state.level;
  item.header = packet->header();
  item.payload_count = static_cast<std::uint32_t>(packet->payload_count());
  bool host = true;
  for (std::size_t i = 0; i < packet->payload_count(); ++i) {
    item.payload_bytes += packet->payload(i).length();
    host = host && host_accessible(packet->payload(i).memory_domain());
  }
  if (item.level == RecordLevel::FullPayload && !host) {
    // Device memory is never read on the tap path: header and metadata only.
    item.level = RecordLevel::HeaderMetadata;
    item.degraded = true;
  }
  if (item.level == RecordLevel::FullPayload) {
    item.packet = packet;
  } else if (item.level == RecordLevel::HeaderMetadata) {
    item.metadata = packet->metadata();
  }
  account(item);
  return item;
}

void RecorderCore::apply_cap_locked(Item& item, RecordLevel cap) {
  if (item.type != ItemType::Packet || item.level <= cap) {
    return;
  }
  if (cap == RecordLevel::HeaderMetadata && item.packet != nullptr) {
    item.metadata = item.packet->metadata();
  } else if (cap == RecordLevel::HeaderOnly) {
    item.metadata = Metadata();
  }
  item.packet.reset();
  item.level = cap;
  stats_.packets_degraded += item.degraded ? 0 : 1;  // A device packet was counted already.
  item.degraded = true;
  account(item);
}

void RecorderCore::push_ring_locked(ChannelState& state, Item item, std::int64_t now) {
  item.sequence = ++tap_order_;
  state.ring_bytes += item.bytes;
  stats_.ring_bytes += item.bytes;
  ++stats_.ring_packets;
  state.ring.push_back(std::move(item));
  const TriggerOptions& trigger = policy_.trigger;
  while (!state.ring.empty() &&
         (state.ring.front().time_ns < now - trigger.pre_window_ns ||
          state.ring.size() > trigger.ring_packets || state.ring_bytes > trigger.ring_bytes)) {
    state.ring_bytes -= state.ring.front().bytes;
    stats_.ring_bytes -= state.ring.front().bytes;
    --stats_.ring_packets;
    ++stats_.ring_evicted;
    state.ring.pop_front();
  }
}

double RecorderCore::fill_locked() const noexcept {
  const RecordingLimits& limits = policy_.limits;
  return std::max(static_cast<double>(queue_.size()) / static_cast<double>(limits.queue_records),
                  static_cast<double>(queue_bytes_) / static_cast<double>(limits.queue_bytes));
}

void RecorderCore::change_level_locked(RecordLevel level, const std::string& reason,
                                       std::vector<Notice>& notices) {
  if (broken_) {
    return;  // nothing more is written
  }
  stats_.level_cap = std::min(level, disk_cap_);
  Item change;
  change.type = ItemType::LevelChange;
  change.time_ns = options_.clock();
  change.level_change = {std::min(level, disk_cap_), reason};
  enqueue_exempt_locked(std::move(change));
  notices.push_back(
      {EventKind::Recording, level < RecordLevel::FullPayload ? LogLevel::Warn : LogLevel::Info,
       "recording level " + std::string(record_level_name(stats_.level_cap)) + ": " + reason,
       level < RecordLevel::FullPayload ? resource_exhausted_error("recording writer falls behind")
                                        : Status()});
}

void RecorderCore::update_cap_locked(std::vector<Notice>& notices) {
  const double fill = fill_locked();
  if (fill < 0.25) {
    dropping_ = false;
  }
  if (policy_.limits.overflow != OverflowPolicy::DegradeLevel) {
    return;
  }
  RecordLevel target = RecordLevel::FullPayload;
  if (fill >= 0.75) {
    target = RecordLevel::HeaderOnly;
  } else if (fill >= 0.5) {
    target = RecordLevel::HeaderMetadata;
  }
  if (target < overflow_cap_) {
    overflow_cap_ = target;
    change_level_locked(
        target, "writer queue " + std::to_string(static_cast<int>(fill * 100)) + "% full", notices);
  } else if (overflow_cap_ < RecordLevel::FullPayload && fill < 0.25) {
    overflow_cap_ = RecordLevel::FullPayload;
    change_level_locked(RecordLevel::FullPayload, "writer queue drained", notices);
  }
}

void RecorderCore::enqueue_exempt_locked(Item item) {
  item.sequence = next_sequence_++;
  if (item.type == ItemType::Packet) {
    ++queue_packets_;
  }
  queue_bytes_ += item.bytes;
  queue_.push_back(std::move(item));
  writer_cv_.notify_one();
}

void RecorderCore::note_loss_locked(std::uint32_t channel, std::uint64_t count, LossReason reason,
                                    std::int64_t now, std::vector<Notice>& notices) {
  if (!queue_.empty() && queue_.back().type == ItemType::Loss &&
      queue_.back().loss.reason == reason) {
    LossRecord& loss = queue_.back().loss;
    loss.count += count;
    loss.channel = loss.channel == channel ? channel : 0;
    return;
  }
  if (!dropping_) {
    // Reported once per episode: until the queue drained below a quarter.
    dropping_ = true;
    notices.push_back({EventKind::Recording, LogLevel::Warn,
                       "recording drops records: " + std::string(loss_reason_name(reason)),
                       resource_exhausted_error("recording writer falls behind")});
  }
  Item loss;
  loss.type = ItemType::Loss;
  loss.time_ns = now;
  loss.loss = {channel, count, reason};
  enqueue_exempt_locked(std::move(loss));
}

bool RecorderCore::enqueue_locked(Item item, std::vector<Notice>& notices) {
  const bool packet = item.type == ItemType::Packet;
  if (state_ != RecorderState::Recording) {
    // Stopped by the overflow policy while this record was on its way.
    ++(packet ? stats_.packets_dropped : stats_.timeline_dropped);
    return false;
  }
  update_cap_locked(notices);
  apply_cap_locked(item, std::min(overflow_cap_, disk_cap_));
  const RecordingLimits& limits = policy_.limits;
  const bool full = queue_.size() >= limits.queue_records ||
                    (!queue_.empty() && queue_bytes_ + item.bytes > limits.queue_bytes);
  if (full) {
    if (packet) {
      ++stats_.packets_dropped;
    } else {
      ++stats_.timeline_dropped;
    }
    if (limits.overflow == OverflowPolicy::StopRecording) {
      stop_locked(resource_exhausted_error("recording writer fell behind: queue of " +
                                           std::to_string(queue_.size()) + " records full"),
                  EventKind::Recording, notices);
    } else {
      note_loss_locked(packet ? item.channel : 0, 1, LossReason::QueueFull, item.time_ns, notices);
    }
    return false;
  }
  enqueue_exempt_locked(std::move(item));
  stats_.peak_queue_records = std::max(stats_.peak_queue_records, queue_.size());
  stats_.peak_queue_bytes = std::max(stats_.peak_queue_bytes, queue_bytes_);
  return true;
}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void RecorderCore::on_packet(TapToken token, const PacketRef& packet) noexcept {
  std::vector<Notice> notices;
  {
    const std::scoped_lock lock(mutex_);
    if (state_ != RecorderState::Recording || token == kNoTap || token > sites_.size()) {
      return;
    }
    const bool control = is_control(*packet);
    if (control && !policy_.record_control) {
      return;
    }
    const std::int64_t now = options_.clock();
    const bool passes = control || passes_filters_locked(*packet);
    for (const std::uint32_t id : sites_[token - 1]) {
      ChannelState& state = channels_[id - 1];
      ++stats_.packets_seen;
      if (!passes) {
        ++stats_.packets_filtered;
        continue;
      }
      if (!control && (state.sampled++ % policy_.filter.sample_every) != 0) {
        ++stats_.packets_sampled_out;
        continue;
      }
      Item item = packet_item(id, state, packet, control, now);
      stats_.packets_degraded += item.degraded ? 1 : 0;
      if (policy_.mode == RecordMode::Triggered && !control && now > post_until_) {
        push_ring_locked(state, std::move(item), now);
        continue;
      }
      (void)enqueue_locked(std::move(item), notices);
    }
  }
  publish(notices);
}

// ---- Log sink ----

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
void RecorderCore::write(const LogRecord& record) noexcept {
  LogSink& forward =
      options_.forward_log_sink != nullptr ? *options_.forward_log_sink : default_log_sink();
  forward.write(record);
  if (!timeline_points_ || record.level < policy_.timeline_log_level) {
    return;
  }
  const std::optional<PhaseKind> phase = phase_from_name(record.phase);
  bool wanted = false;
  for (const RecordingPoint& point : policy_.points) {
    wanted = wanted ||
             (point.level == RecordLevel::Timeline && scope_matches(point, record.graph, phase));
  }
  if (!wanted) {
    return;
  }
  auto entry = std::make_shared<TimelineEntry>();
  entry->log = true;
  Event& event = entry->event;
  event.kind = EventKind::Alert;
  event.severity = record.level;
  event.time_ns = steady_now();
  event.wall_time_ns = system_now();
  event.run_id = record.run_id;
  event.plan_run_id = record.plan_run_id;
  event.phase = phase;
  event.graph = std::string(record.graph);
  event.node = std::string(record.node);
  event.config_epoch = record.config_epoch;
  event.has_packet = record.has_packet;
  event.packet_id = record.packet_id;
  event.packet_sequence = record.packet_sequence;
  event.trace_id_high = record.trace_id_high;
  event.trace_id_low = record.trace_id_low;
  event.component = std::string(record.component);
  event.message = std::string(record.message);
  event.error = Status(record.code, std::string());
  std::vector<Notice> notices;
  {
    const std::scoped_lock lock(mutex_);
    Item item;
    item.type = ItemType::Timeline;
    item.time_ns = options_.clock();
    item.bytes = kItemOverhead + event.message.size();
    item.timeline = std::move(entry);
    if (enqueue_locked(std::move(item), notices)) {
      ++stats_.timeline_recorded;
    }
  }
  publish(notices);
}

// ---- Events, triggers ----

std::string RecorderCore::named(std::string text) const {
  const std::string& directory = policy_.directory;
  const std::string& name = options_.name;
  if (name.empty() || directory.empty() || name == directory) {
    return text;
  }
  for (std::size_t at = text.find(directory); at != std::string::npos;
       at = text.find(directory, at + name.size())) {
    text.replace(at, directory.size(), name);
  }
  return text;
}

void RecorderCore::publish(std::vector<Notice>& notices) {
  if (notices.empty()) {
    return;
  }
  for (Notice& notice : notices) {
    notice.message = named(std::move(notice.message));
    if (!notice.error.ok()) {
      notice.error = Status(notice.error.code(), named(notice.error.message()));
    }
  }
  std::shared_ptr<fe::detail::EventBus> bus;
  {
    const std::scoped_lock lock(mutex_);
    bus = bus_;
  }
  bool stopped = false;
  LogSink& log =
      options_.forward_log_sink != nullptr ? *options_.forward_log_sink : default_log_sink();
  for (const Notice& notice : notices) {
    if (notice.severity >= LogLevel::Warn) {
      LogRecord record;
      record.level = notice.severity;
      record.component = kComponent;
      record.message = notice.message;
      record.code = notice.error.code();
      log.write(record);
    }
    if (bus != nullptr && bus->wants(notice.kind)) {
      Event event;
      event.kind = notice.kind;
      event.severity = notice.severity;
      event.component = std::string(kComponent);
      event.message = notice.message;
      event.error = notice.error;
      bus->publish(std::move(event));
    }
    stopped = stopped || notice.stopped;
  }
  notices.clear();
  if (stopped && options_.on_stopped) {
    options_.on_stopped();
  }
}

void RecorderCore::trigger_locked(std::string reason, std::int64_t now,
                                  std::vector<Notice>& notices) {
  ++stats_.triggers;
  auto record = std::make_shared<TriggerRecord>();
  record->reason = std::move(reason);
  record->window_from_ns = now - policy_.trigger.pre_window_ns;
  record->window_to_ns = now + policy_.trigger.post_window_ns;
  notices.push_back(
      {EventKind::Recording, LogLevel::Info, "recording triggered: " + record->reason, Status()});
  Item marker;
  marker.type = ItemType::Trigger;
  marker.time_ns = now;
  marker.bytes = kItemOverhead + record->reason.size();
  marker.trigger = record;
  (void)enqueue_locked(std::move(marker), notices);
  if (policy_.mode != RecordMode::Triggered) {
    return;
  }
  // The pre-window: ring packets from window_from_ns on, in tap order.
  std::vector<Item> window;
  for (ChannelState& state : channels_) {
    for (Item& item : state.ring) {
      if (item.time_ns >= record->window_from_ns) {
        window.push_back(std::move(item));
      } else {
        ++stats_.ring_evicted;
      }
    }
    stats_.ring_bytes -= state.ring_bytes;
    stats_.ring_packets -= state.ring.size();
    state.ring.clear();
    state.ring_bytes = 0;
  }
  std::sort(window.begin(), window.end(),
            [](const Item& a, const Item& b) { return a.sequence < b.sequence; });
  for (Item& item : window) {
    (void)enqueue_locked(std::move(item), notices);
  }
  post_until_ = std::max(post_until_, record->window_to_ns);
}

Status RecorderCore::trigger(std::string reason) {
  std::vector<Notice> notices;
  {
    const std::scoped_lock lock(mutex_);
    if (state_ != RecorderState::Recording) {
      return failed_precondition_error("the recording is stopped");
    }
    trigger_locked(std::move(reason), options_.clock(), notices);
  }
  publish(notices);
  return {};
}

namespace {

// A Debug entry of `event`, queued at record time `now`.
Item debug_item(const Event& event, std::int64_t now) {
  auto record = std::make_shared<DebugRecord>();
  record->engine_sequence = event.sequence;
  record->time_ns = event.time_ns;
  record->wall_time_ns = event.wall_time_ns;
  record->run_id = event.run_id;
  record->plan_run_id = event.plan_run_id;
  record->phase = event.phase;
  record->graph = event.graph;
  record->node = event.node;
  record->has_packet = event.has_packet;
  record->packet_id = event.packet_id;
  record->packet_sequence = event.packet_sequence;
  record->message = event.message;
  if (event.debug.has_value()) {
    record->action = event.debug->action;
    record->edge = event.debug->edge;
    record->stop = event.debug->stop;
    record->breakpoint = event.debug->breakpoint;
    record->point = event.debug->point;
    record->step = event.debug->step;
  }
  Item item;
  item.type = ItemType::Debug;
  item.time_ns = now;
  item.bytes = kItemOverhead + record->message.size();
  item.debug = std::move(record);
  return item;
}

}  // namespace

bool RecorderCore::is_anomaly(const Event& event) const {
  const TriggerOptions& trigger = policy_.trigger;
  if (!trigger.on_error_events || event.kind == EventKind::Recording ||
      event.kind == EventKind::Gap || event.component == kComponent) {
    return false;
  }
  const StatusCode code = event.error.code();
  if (!trigger.error_codes.empty()) {
    return std::find(trigger.error_codes.begin(), trigger.error_codes.end(), code) !=
           trigger.error_codes.end();
  }
  if (code == StatusCode::Cancelled) {
    return false;  // a requested stop, not an anomaly
  }
  return code != StatusCode::Ok || event.severity >= LogLevel::Error;
}

void RecorderCore::handle_event(const Event& event) {
  std::vector<Notice> notices;
  bool scan = false;
  {
    const std::scoped_lock lock(mutex_);
    const std::int64_t now = options_.clock();
    if (event.kind == EventKind::Gap) {
      stats_.events_lost += event.dropped;
      if (state_ == RecorderState::Recording) {
        note_loss_locked(0, event.dropped, LossReason::EventGap, now, notices);
      }
    } else if (event.kind == EventKind::Debug) {
      // Always recorded (a recording must say its run was debug-tainted), as a Debug entry:
      // a 1.0 reader skips it, where it would misread a Timeline entry of an unknown kind.
      if (enqueue_locked(debug_item(event, now), notices)) {
        ++stats_.timeline_recorded;
      }
    } else {
      bool wanted = event.kind == EventKind::ConfigCommitted;
      for (const RecordingPoint& point : policy_.points) {
        wanted = wanted || (point.level == RecordLevel::Timeline &&
                            scope_matches(point, event.graph, event.phase));
      }
      if (wanted) {
        auto entry = std::make_shared<TimelineEntry>();
        entry->event = event;
        entry->event.config.reset();
        entry->event.operation.reset();
        entry->event.run_event.reset();
        entry->event.checkpoint.reset();
        entry->details = event_details(event);
        Item item;
        item.type = ItemType::Timeline;
        item.time_ns = now;
        item.bytes = kItemOverhead + event.message.size();
        item.timeline = std::move(entry);
        if (enqueue_locked(std::move(item), notices)) {
          ++stats_.timeline_recorded;
        }
      }
      if (state_ == RecorderState::Recording && is_anomaly(event)) {
        trigger_locked("event " + std::string(event_kind_name(event.kind)) + ": " +
                           (event.error.ok() ? event.message : event.error.to_string()),
                       now, notices);
      }
      scan = artifact_points_ && event.kind == EventKind::RunPlan;
    }
  }
  publish(notices);
  if (scan) {
    scan_artifacts();
  }
}

void RecorderCore::scan_artifacts() {
  if (!catalog_.has_value() || !artifact_points_) {
    return;
  }
  const ArtifactCatalog catalog = *catalog_;
  const std::vector<ArtifactInfo> artifacts = catalog.list();
  std::vector<const ArtifactInfo*> wanted;
  std::vector<std::uint64_t> ids;
  {
    const std::scoped_lock lock(mutex_);
    for (const ArtifactInfo& info : artifacts) {
      if (!artifacts_seen_.insert(info.id).second) {
        continue;
      }
      for (const RecordingPoint& point : policy_.points) {
        if (point.level == RecordLevel::ArtifactManifest && scope_matches(point, {}, info.phase)) {
          wanted.push_back(&info);
          ids.push_back(info.id);
          break;
        }
      }
    }
  }
  if (wanted.empty()) {
    return;
  }
  // The recording holds what it lists (FR-ART-004): held first, so it never lists an artifact
  // a cleanup removed after list(); outside the lock the tap takes, as the catalog may write
  // its index.
  const std::vector<std::uint64_t> held =
      fe::detail::ArtifactAccess::core(catalog).hold(ids, holder_);
  std::vector<Notice> notices;
  {
    const std::scoped_lock lock(mutex_);
    for (const ArtifactInfo* info : wanted) {
      if (std::find(held.begin(), held.end(), info->id) == held.end()) {
        continue;
      }
      Item item;
      item.type = ItemType::Artifact;
      item.time_ns = options_.clock();
      item.bytes = kItemOverhead + info->uri.size();
      item.artifact = std::make_shared<const ArtifactInfo>(*info);
      if (enqueue_locked(std::move(item), notices)) {
        ++stats_.artifacts_recorded;
      }
    }
  }
  publish(notices);
}

void RecorderCore::pump_events() {
  while (true) {
    Result<Event> event = subscription_->poll(kWaitForever);
    if (!event.ok()) {
      return;  // closed
    }
    handle_event(*event);
  }
}

Status RecorderCore::attach(Engine& engine) {
  SubscribeOptions options;
  options.kinds = kAllEventKinds & ~(event_kind_bit(EventKind::Recording) |
                                     event_kind_bit(EventKind::WarmupProgress));
  options.capacity = kEventSubscriptionCapacity;
  options.replay = true;
  {
    // Held throughout so stop() sees either no subscription or a running pump (lock order
    // recorder -> event bus, as for publishing).
    const std::scoped_lock lock(mutex_);
    if (state_ != RecorderState::Recording || stop_called_) {
      return failed_precondition_error("the recording is stopped");
    }
    if (attached_) {
      return failed_precondition_error("the recorder is already attached to an engine");
    }
    Result<std::unique_ptr<EventSubscription>> subscription = engine.subscribe(options);
    if (!subscription.ok()) {
      return subscription.status();
    }
    attached_ = true;
    bus_ = fe::detail::EngineAccess::events(engine);
    subscription_ = std::move(subscription).value();
    catalog_ = engine.artifacts();
    pump_ = std::thread([this] { pump_events(); });
  }
  std::vector<Notice> notices{
      {EventKind::Recording, LogLevel::Info, "recording to '" + policy_.directory + "'", Status()}};
  publish(notices);
  return {};
}

Status RecorderCore::describe(const RunPlan& plan) {
  auto recorded = std::make_shared<RecordedPlan>();
  recorded->name = plan.name();
  recorded->revision = plan.revision();
  for (const PhaseKind kind : plan.phases()) {
    const PhasePlan* phase = plan.phase(kind);
    recorded->phases.push_back({kind, phase->graph.name(), phase->graph.revision()});
  }
  const std::scoped_lock lock(mutex_);
  if (state_ != RecorderState::Recording) {
    return failed_precondition_error("the recording is stopped");
  }
  for (const PhaseKind kind : plan.phases()) {
    const GraphRevision& graph = plan.phase(kind)->graph;
    if (graphs_.emplace(graph.name(), graph.revision()).second) {
      Item item;
      item.type = ItemType::Graph;
      item.graph = std::make_shared<const RecordedGraph>(describe_graph(graph));
      enqueue_exempt_locked(std::move(item));
    }
  }
  Item item;
  item.type = ItemType::Plan;
  item.plan = std::move(recorded);
  enqueue_exempt_locked(std::move(item));
  return {};
}

Status RecorderCore::describe_source(const RecordedGraphSource& source) {
  const std::scoped_lock lock(mutex_);
  if (state_ != RecorderState::Recording) {
    return failed_precondition_error("the recording is stopped");
  }
  if (sources_
          .emplace(source.graph, source.graph_revision, source.source_revision,
                   source.membership_epoch)
          .second) {
    Item item;
    item.type = ItemType::Source;
    item.source = std::make_shared<const RecordedGraphSource>(source);
    enqueue_exempt_locked(std::move(item));
  }
  return {};
}

void RecorderCore::stop_locked(const Status& reason, EventKind kind, std::vector<Notice>& notices) {
  if (state_ != RecorderState::Recording) {
    return;
  }
  state_ = RecorderState::Stopped;
  stop_reason_ = reason;
  for (ChannelState& state : channels_) {
    state.ring.clear();
    state.ring_bytes = 0;
  }
  stats_.ring_bytes = 0;
  stats_.ring_packets = 0;
  notices.push_back(
      {kind, LogLevel::Error, "recording stopped: " + reason.to_string(), reason, true});
  writer_cv_.notify_all();
}

Status RecorderCore::stop() {
  {
    const std::scoped_lock lock(mutex_);
    if (stop_called_) {
      return stop_reason_;
    }
    stop_called_ = true;
  }
  if (subscription_ != nullptr) {
    subscription_->close();
  }
  if (pump_.joinable()) {
    pump_.join();
  }
  scan_artifacts();
  {
    const std::scoped_lock lock(mutex_);
    if (state_ == RecorderState::Recording) {
      state_ = RecorderState::Stopped;
      for (ChannelState& state : channels_) {
        state.ring.clear();
        state.ring_bytes = 0;
      }
      stats_.ring_bytes = 0;
      stats_.ring_packets = 0;
    }
    stopping_ = true;
    writer_cv_.notify_all();
  }
  if (writer_thread_.joinable()) {
    writer_thread_.join();
  }
  std::vector<Notice> notices{
      {EventKind::Recording, LogLevel::Info, "recording stopped", Status()}};
  publish(notices);
  const std::scoped_lock lock(mutex_);
  return stop_reason_;
}

RecorderStats RecorderCore::stats() const {
  const std::scoped_lock lock(mutex_);
  RecorderStats stats = stats_;
  stats.state = state_;
  stats.stop_reason = stop_reason_;
  stats.level_cap = std::min(overflow_cap_, disk_cap_);
  stats.queue_records = queue_.size();
  stats.queue_bytes = queue_bytes_;
  stats.bytes_written = writer_stats_.bytes_written;
  stats.chunks_written = writer_stats_.chunks_written;
  stats.segments_written = writer_stats_.segments_written;
  stats.segments_deleted = writer_stats_.segments_deleted;
  stats.disk_full = writer_stats_.disk_full;
  stats.throttled_ns = writer_stats_.throttled_ns;
  return stats;
}

// ---- Writer ----

Status RecorderCore::process(const Item& item, WriteFailure& failure) {
  failure = WriteFailure::None;
  switch (item.type) {
    case ItemType::Graph:
    case ItemType::Plan:
    case ItemType::Channel:
    case ItemType::Membership:
    case ItemType::Source: {
      // Header records go between chunks. They are kept even when the chunk was dropped
      // (Degrade), so later segments and summaries still describe every channel.
      Status flushed = writer_->flush_chunk(failure);
      if (failure == WriteFailure::Stop) {
        return flushed;
      }
      Status status;
      if (item.type == ItemType::Graph) {
        status = writer_->add_graph(*item.graph);
      } else if (item.type == ItemType::Plan) {
        status = writer_->add_plan(*item.plan);
      } else if (item.type == ItemType::Membership) {
        status = writer_->add_membership(*item.membership);
      } else if (item.type == ItemType::Source) {
        status = writer_->add_source(*item.source);
      } else {
        status = writer_->add_channel(*item.channel_info);
      }
      if (!status.ok()) {
        failure = WriteFailure::Stop;
        return status;
      }
      return flushed;
    }
    case ItemType::Packet: {
      PacketFields fields;
      fields.channel = item.channel;
      fields.level = item.level;
      fields.degraded = item.degraded;
      fields.control = item.control;
      fields.header = item.header;
      fields.payload_count = item.payload_count;
      fields.payload_bytes = item.payload_bytes;
      const Metadata& source = item.packet != nullptr ? item.packet->metadata() : item.metadata;
      Metadata redacted;
      fields.metadata = &source;
      if (!policy_.redact_metadata_keys.empty() && !source.empty()) {
        redacted = source;
        for (const std::string& key : policy_.redact_metadata_keys) {
          if (redacted.find(key) != nullptr) {
            (void)redacted.set_string(key, std::string(kRedacted));
          }
        }
        fields.metadata = &redacted;
      }
      fields.payloads = item.packet.get();
      encode_packet(writer_->chunk(), item.sequence, item.time_ns, fields);
      break;
    }
    case ItemType::Timeline:
      encode_timeline(writer_->chunk(), item.sequence, item.time_ns, *item.timeline);
      break;
    case ItemType::Loss:
      encode_loss(writer_->chunk(), item.sequence, item.time_ns, item.loss);
      break;
    case ItemType::Trigger:
      encode_trigger(writer_->chunk(), item.sequence, item.time_ns, *item.trigger);
      break;
    case ItemType::Artifact:
      encode_artifact(writer_->chunk(), item.sequence, item.time_ns, *item.artifact);
      break;
    case ItemType::LevelChange:
      encode_level_change(writer_->chunk(), item.sequence, item.time_ns, item.level_change);
      break;
    case ItemType::Debug:
      encode_debug(writer_->chunk(), item.sequence, item.time_ns, *item.debug);
      break;
  }
  writer_->note_entry(item.sequence, item.time_ns, item.channel, item.type == ItemType::Packet);
  if (writer_->chunk_bytes() >= policy_.limits.chunk_bytes) {
    return writer_->flush_chunk(failure);
  }
  return {};
}

RecorderCore::Lost RecorderCore::at_risk(const Item* item) const {
  Lost lost;
  lost.packets = writer_->chunk_packets();
  lost.entries = writer_->chunk_entries();
  lost.first = writer_->chunk_first_sequence();
  if (item != nullptr && !is_header(item->type)) {
    lost.first = lost.entries == 0 ? item->sequence : lost.first;
    lost.packets += item->type == ItemType::Packet ? 1 : 0;
    ++lost.entries;
  }
  return lost;
}

void RecorderCore::handle_failure_locked(const Status& status, WriteFailure failure,
                                         const Lost& at_risk_lost, std::vector<Notice>& notices) {
  if (failure == WriteFailure::None) {
    return;
  }
  // Only a discarded chunk loses packets (a failed segment roll or header record does not).
  const Lost lost = writer_->last_chunk_lost() ? at_risk_lost : Lost{};
  stats_.packets_recorded -= std::min<std::uint64_t>(stats_.packets_recorded, lost.packets);
  stats_.packets_dropped += lost.packets;
  if (failure == WriteFailure::Degrade) {
    disk_cap_ = RecordLevel::HeaderOnly;
    stats_.level_cap = RecordLevel::HeaderOnly;
    notices.push_back({EventKind::DiskPressure, LogLevel::Warn,
                       "recording degraded to HeaderOnly: " + status.to_string(), status});
    // Mark the loss where it happened, reusing the sequences of the lost entries (the writer
    // thread owns the chunk; it holds the lock here).
    const std::int64_t now = options_.clock();
    if (lost.entries >= 1) {
      encode_loss(writer_->chunk(), lost.first, now, {0, lost.packets, LossReason::DiskFull});
      writer_->note_entry(lost.first, now, 0, false);
    }
    if (lost.entries >= 2) {
      encode_level_change(writer_->chunk(), lost.first + 1, now,
                          {RecordLevel::HeaderOnly, "disk full"});
      writer_->note_entry(lost.first + 1, now, 0, false);
    }
    return;
  }
  stop_locked(status, EventKind::DiskPressure, notices);
  // Nothing more can be written: what is queued is lost.
  for (const Item& item : queue_) {
    if (item.type == ItemType::Packet) {
      ++stats_.packets_dropped;
    }
  }
  queue_.clear();
  queue_bytes_ = 0;
  queue_packets_ = 0;
}

void RecorderCore::after_write_locked(const Status& status, WriteFailure failure, const Lost& lost,
                                      std::unique_lock<std::mutex>& lock) {
  std::vector<Notice> notices;
  writer_stats_ = writer_->stats();
  handle_failure_locked(status, failure, lost, notices);
  broken_ = broken_ || failure == WriteFailure::Stop;
  if (!notices.empty()) {
    lock.unlock();
    publish(notices);
    lock.lock();
  }
}

bool RecorderCore::wait_for_work(std::unique_lock<std::mutex>& lock, std::int64_t chunk_started) {
  const auto ready = [this] { return !queue_.empty() || stopping_; };
  if (writer_->chunk_empty() || broken_) {
    writer_cv_.wait(lock, ready);
    return true;
  }
  const std::int64_t due = chunk_started + policy_.limits.chunk_interval_ns;
  const std::int64_t now = steady_now();
  if (now < due) {
    (void)writer_cv_.wait_for(lock, std::chrono::nanoseconds(due - now), ready);
    return true;  // re-evaluated by the caller
  }
  return ready();
}

void RecorderCore::write_item(std::unique_lock<std::mutex>& lock, std::int64_t& chunk_started) {
  Item item = std::move(queue_.front());
  queue_.pop_front();
  queue_bytes_ -= item.bytes;
  std::vector<Notice> notices;
  if (item.type == ItemType::Packet) {
    --queue_packets_;
    ++stats_.packets_recorded;
    apply_cap_locked(item, disk_cap_);  // queued before the disk filled up
  }
  update_cap_locked(notices);
  lock.unlock();
  publish(notices);
  if (broken_) {
    lock.lock();
    return;
  }
  if (writer_->chunk_empty()) {
    chunk_started = steady_now();
  }
  const Lost lost = at_risk(&item);
  WriteFailure failure = WriteFailure::None;
  const Status status = process(item, failure);
  item = Item();  // release the payload before waiting for the lock
  lock.lock();
  after_write_locked(status, failure, lost, lock);
}

void RecorderCore::writer_main() {
  std::unique_lock lock(mutex_);
  std::int64_t chunk_started = 0;
  while (true) {
    if (!queue_.empty()) {
      write_item(lock, chunk_started);
      continue;
    }
    if (stopping_) {
      break;
    }
    if (wait_for_work(lock, chunk_started)) {
      continue;
    }
    // The open chunk is due.
    lock.unlock();
    const Lost lost = at_risk(nullptr);
    WriteFailure failure = WriteFailure::None;
    const Status status = writer_->flush_chunk(failure);
    lock.lock();
    after_write_locked(status, failure, lost, lock);
  }
  if (broken_) {
    return;
  }
  lock.unlock();
  const Status closed = writer_->close();
  std::vector<Notice> notices;
  lock.lock();
  writer_stats_ = writer_->stats();
  if (!closed.ok() && stop_reason_.ok()) {
    stop_reason_ = closed;
    notices.push_back({EventKind::DiskPressure, LogLevel::Error,
                       "recording could not be closed: " + closed.to_string(), closed});
  }
  lock.unlock();
  publish(notices);
}

}  // namespace detail

// ---- Names, validation ----

std::string_view record_level_name(RecordLevel level) noexcept {
  switch (level) {
    case RecordLevel::HeaderOnly:
      return "HeaderOnly";
    case RecordLevel::HeaderMetadata:
      return "HeaderMetadata";
    case RecordLevel::FullPayload:
      return "FullPayload";
    case RecordLevel::ArtifactManifest:
      return "ArtifactManifest";
    case RecordLevel::Timeline:
      return "Timeline";
  }
  return "Unknown";
}

std::string_view point_kind_name(PointKind kind) noexcept {
  switch (kind) {
    case PointKind::OutputPort:
      return "OutputPort";
    case PointKind::InputPort:
      return "InputPort";
    case PointKind::Edge:
      return "Edge";
    case PointKind::Phase:
      return "Phase";
    case PointKind::Run:
      return "Run";
  }
  return "Unknown";
}

std::string_view overflow_policy_name(OverflowPolicy policy) noexcept {
  switch (policy) {
    case OverflowPolicy::DropNewest:
      return "DropNewest";
    case OverflowPolicy::DegradeLevel:
      return "DegradeLevel";
    case OverflowPolicy::StopRecording:
      return "StopRecording";
  }
  return "Unknown";
}

std::string_view disk_full_policy_name(DiskFullPolicy policy) noexcept {
  switch (policy) {
    case DiskFullPolicy::StopRecording:
      return "StopRecording";
    case DiskFullPolicy::DropOldestSegment:
      return "DropOldestSegment";
    case DiskFullPolicy::DegradeLevel:
      return "DegradeLevel";
  }
  return "Unknown";
}

namespace {

Status validate_point(const RecordingPoint& point, std::size_t index) {
  const std::string where = "recording point " + std::to_string(index) + ": ";
  if (point.level > RecordLevel::Timeline || point.kind > PointKind::Run ||
      static_cast<std::size_t>(point.phase) >= kPhaseCount) {
    return invalid_argument_error(where + "unknown kind, level or phase");
  }
  const bool port = point.kind == PointKind::OutputPort || point.kind == PointKind::InputPort;
  if ((port || point.kind == PointKind::Edge) && !is_packet_level(point.level)) {
    return invalid_argument_error(where + std::string(record_level_name(point.level)) +
                                  " needs a Phase or Run point");
  }
  if (port && (point.node.empty() || point.port.empty())) {
    return invalid_argument_error(where + "a port point needs a node and a port");
  }
  if (point.kind == PointKind::Edge && point.edge.empty()) {
    return invalid_argument_error(where + "an edge point needs an edge ID");
  }
  return {};
}

Status validate_limits(const RecordingPolicy& policy) {
  const TriggerOptions& trigger = policy.trigger;
  if (trigger.pre_window_ns < 0 || trigger.post_window_ns < 0 || trigger.ring_packets == 0 ||
      trigger.ring_bytes == 0) {
    return invalid_argument_error(
        "recording policy: trigger windows must be >= 0 and ring bounds >= 1");
  }
  const RecordingLimits& limits = policy.limits;
  if (limits.queue_records == 0 || limits.queue_bytes == 0 || limits.chunk_bytes == 0 ||
      limits.chunk_interval_ns <= 0 || limits.segment_bytes < 4096 || limits.retention_ns < 0) {
    return invalid_argument_error(
        "recording policy: queue and chunk bounds must be >= 1, segment_bytes >= 4096 and "
        "retention_ns >= 0");
  }
  if (limits.max_total_bytes == 0) {
    return invalid_argument_error(
        "recording policy: limits.max_total_bytes is not set: a recording needs an explicit "
        "capacity in bytes, or kUnboundedCapacity (FR-REC-005)");
  }
  for (const std::shared_ptr<RecordingCodec>& codec : {policy.compression, policy.encryption}) {
    if (codec != nullptr && codec->id() == 0) {
      return invalid_argument_error("recording policy: codec '" + std::string(codec->name()) +
                                    "' has id 0 (reserved for none)");
    }
    if (codec != nullptr && codec->version() == 0) {
      return invalid_argument_error("recording policy: codec '" + std::string(codec->name()) +
                                    "' has version 0");
    }
  }
  if (policy.compression != nullptr && policy.encryption != nullptr &&
      policy.compression->id() == policy.encryption->id()) {
    return invalid_argument_error("recording policy: compression and encryption share codec id " +
                                  std::to_string(policy.compression->id()));
  }
  return {};
}

}  // namespace

Status validate_policy(const RecordingPolicy& policy) {
  if (policy.directory.empty()) {
    return invalid_argument_error("recording policy: directory is empty");
  }
  if (policy.points.empty()) {
    return invalid_argument_error("recording policy: no recording point");
  }
  for (std::size_t i = 0; i < policy.points.size(); ++i) {
    FE_RETURN_IF_ERROR(validate_point(policy.points[i], i));
  }
  if (policy.filter.sample_every == 0) {
    return invalid_argument_error("recording policy: filter.sample_every must be >= 1");
  }
  FE_RETURN_IF_ERROR(validate_limits(policy));
  for (const auto& entry : policy.user_metadata) {
    if (entry.first.empty() || entry.first.rfind("fe.", 0) == 0) {
      return invalid_argument_error("recording policy: user metadata key '" + entry.first +
                                    "' is empty or starts with 'fe.'");
    }
  }
  return {};
}

// ---- Recorder ----

Recorder::Recorder(std::shared_ptr<detail::RecorderCore> core) noexcept : core_(std::move(core)) {}

// NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
Recorder::~Recorder() {
  if (core_ != nullptr) {
    (void)core_->stop();
  }
}

Result<std::unique_ptr<Recorder>> Recorder::create(RecordingPolicy policy,
                                                   RecorderOptions options) {
  FE_RETURN_IF_ERROR(validate_policy(policy));
  auto core = std::make_shared<detail::RecorderCore>(std::move(policy), std::move(options));
  FE_RETURN_IF_ERROR(core->start());
  return std::unique_ptr<Recorder>(new Recorder(std::move(core)));
}

PacketTap* Recorder::tap() noexcept {
  return core_.get();
}

LogSink* Recorder::log_sink() noexcept {
  return core_.get();
}

Status Recorder::attach(Engine& engine) {
  return core_->attach(engine);
}

Status Recorder::describe(const RunPlan& plan) {
  return core_->describe(plan);
}

Status Recorder::describe_source(const RecordedGraphSource& source) {
  return core_->describe_source(source);
}

Status Recorder::trigger(std::string reason) {
  return core_->trigger(std::move(reason));
}

Status Recorder::stop() {
  return core_->stop();
}

RecorderStats Recorder::stats() const {
  return core_->stats();
}

const std::string& Recorder::directory() const noexcept {
  return core_->directory();
}

}  // namespace fe::recording
