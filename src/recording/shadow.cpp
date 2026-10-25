// Shadow runs (flowengine/recording/shadow.h). The production instance's runtime tap
// (InstanceCore::attach_tap) queues packets under the shadow's lock and returns; the driver
// thread feeds them to the shadow source, an ExternalAsync source whose activations defer
// and hand their completion handle to the driver (as the replay source does), and compares
// the pairs of graph outputs. Lock order: production instance lock -> ShadowCore::mutex_
// (on_packet); the driver and stop() never take a production lock while holding mutex_.
#include "flowengine/recording/shadow.h"

#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/log.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/packet_tap.h"
#include "flowengine/recording/compare.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/recording.h"
#include "flowengine/recording/replay.h"
#include "flowengine/status.h"

#include "internal/clock.h"
#include "internal/edge_queue.h"
#include "internal/engine_access.h"
#include "internal/event_bus.h"
#include "internal/instance.h"
#include "internal/log_context.h"
#include "recording/compare_rules.h"
#include "recording/replay_graph.h"

namespace fe::recording {

namespace detail {

namespace {

constexpr std::string_view kShadowSourceType = "fe.shadow.source";
constexpr std::string_view kShadowSourceId = "fe-shadow";
constexpr std::string_view kComponent = "shadow";
constexpr std::string_view kGraphInputPrefix = "input:";
constexpr std::string_view kGraphOutputPrefix = "output:";
// Difference alerts per output, at most one per this period.
constexpr std::int64_t kAlertPeriodNs = 1'000'000'000;
// How often the driver looks for queued packets (the tap never wakes it: a wake-up would be a
// system call on the production thread), and at the shadow run's state while it ends.
constexpr std::chrono::milliseconds kFeedPoll{1};
constexpr std::chrono::milliseconds kEndPoll{10};

bool starts_with(std::string_view text, std::string_view prefix) {
  return text.substr(0, prefix.size()) == prefix;
}

std::string port_name(std::string_view node, std::string_view port) {
  return std::string(node) + "." + std::string(port);
}

std::uint64_t bytes_of(const Packet& packet) noexcept {
  return static_cast<std::uint64_t>(fe::detail::payload_bytes(packet));
}

RecordedPort recorded_port(const PortDescriptor& port) {
  return RecordedPort{port.id, port.data_type, port.schema_id, port.schema_version};
}

// The production graph described as a recording with one OutputPort channel per output port
// (graph inputs included), so the replay derivation can resolve injections against it. The
// channels carry the shadow graph's name (the derivation only looks at channels of the
// derived graph's name). `ports` receives each channel's production port, by channel ID - 1.
RecordingInfo describe_production(const GraphRevision& production, const std::string& name,
                                  std::vector<OutputPortRef>& ports) {
  RecordingInfo info;
  RecordedGraph graph;
  graph.name = name;
  graph.revision = production.revision();
  const auto add_channel = [&](const std::string& node, const std::string& port,
                               const InputPortRef* consumer) {
    RecordedChannel channel;
    channel.id = static_cast<std::uint32_t>(info.channels.size() + 1);
    channel.point_kind = PointKind::OutputPort;
    channel.level = RecordLevel::FullPayload;
    channel.graph = name;
    channel.graph_revision = graph.revision;
    channel.from_node = node;
    channel.from_port = port;
    if (consumer != nullptr) {
      channel.to_node = consumer->node;
      channel.to_port = consumer->port;
    }
    info.channels.push_back(std::move(channel));
    ports.push_back(OutputPortRef{node, port});
  };
  for (const GraphNode& node : production.nodes()) {
    RecordedNode recorded;
    recorded.id = node.id;
    recorded.type_id = node.type_id;
    for (const PortDescriptor& port : node.descriptor.inputs) {
      recorded.inputs.push_back(recorded_port(port));
    }
    for (const PortDescriptor& port : node.descriptor.outputs) {
      recorded.outputs.push_back(recorded_port(port));
      add_channel(node.id, port.id, nullptr);
    }
    graph.nodes.push_back(std::move(recorded));
  }
  for (const GraphPortBinding& binding : production.inputs()) {
    // A graph input's packets have the type of the port it is bound to (the "consumer").
    const InputPortRef consumer{binding.node, binding.port};
    add_channel(std::string(kGraphInputPrefix) + binding.name, "out", &consumer);
  }
  info.graphs.push_back(std::move(graph));
  return info;
}

// The type of the port graph output `binding` is bound to.
OutputDescription describe_output(const GraphRevision& graph, const GraphPortBinding& binding) {
  OutputDescription out;
  out.name = binding.name;
  const GraphNode* node = graph.find_node(binding.node);
  const std::size_t port =
      node != nullptr ? node->descriptor.output_index(binding.port) : NodeDescriptor::kNoPort;
  if (port != NodeDescriptor::kNoPort) {
    const PortDescriptor& descriptor = node->descriptor.outputs[port];
    out.data_type = descriptor.data_type;
    out.schema_id = descriptor.schema_id;
    out.schema_version = descriptor.schema_version;
  }
  return out;
}

Status check_options(const ShadowOptions& options) {
  if (options.queue_packets == 0) {
    return invalid_argument_error("shadow: queue_packets must be at least 1");
  }
  if (options.max_pending == 0) {
    return invalid_argument_error("shadow: max_pending must be at least 1");
  }
  if (options.max_held_bytes == 0) {
    return invalid_argument_error("shadow: max_held_bytes must be at least 1");
  }
  if (options.stop_timeout_ns < 0) {
    return invalid_argument_error("shadow: stop_timeout_ns must be >= 0");
  }
  for (const ShadowInjection& injection : options.injections) {
    if (injection.from_node.empty() || injection.from_port.empty()) {
      return invalid_argument_error("shadow: an injection names no production port");
    }
    if (injection.node.empty() != injection.port.empty()) {
      return invalid_argument_error("shadow: injection of '" +
                                    port_name(injection.from_node, injection.from_port) +
                                    "' names a shadow node without a port, or a port without "
                                    "a node");
    }
  }
  return check_comparator_rules(options.comparators, "shadow");
}

// The verdict of one pair, from a fresh comparator (header comment of shadow.h).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): production side first.
ComparatorVerdict compare_pair(const ComparatorFactory& factory,
                               const OutputDescription& production, const OutputDescription& shadow,
                               const Packet& left, const Packet& right) {
  const std::unique_ptr<OutputComparator> comparator = factory();
  const Status began = comparator->begin(production, shadow);
  if (!began.ok()) {
    ComparatorVerdict verdict;
    verdict.detail = began.message();
    return verdict;
  }
  OutputPairing pairing;
  pairing.base.add(left);
  pairing.candidate.add(right);
  if (comparator->needs_packets()) {
    comparator->compare(left, right);
    pairing.pairs = 1;
  }
  return comparator->finish(pairing);
}

}  // namespace

class ShadowCore final : public PacketTap, public std::enable_shared_from_this<ShadowCore> {
 public:
  explicit ShadowCore(ShadowOptions options) : options_(std::move(options)) {}
  ShadowCore(const ShadowCore&) = delete;
  ShadowCore& operator=(const ShadowCore&) = delete;
  ShadowCore(ShadowCore&&) = delete;
  ShadowCore& operator=(ShadowCore&&) = delete;
  ~ShadowCore() override = default;

  // ---- creation ----

  Status setup(GraphInstance& production, const GraphRevision& graph) {
    const std::shared_ptr<fe::detail::InstanceCore> core =
        fe::detail::EngineAccess::instance(production);
    // A shadow covers one production run: the active one, or the first one of an instance
    // that never ran.
    const RunState state = core->state();
    if (is_terminal(state)) {
      return failed_precondition_error("shadow: the run of graph '" + production.revision().name() +
                                       "' already ended (" + std::string(run_state_name(state)) +
                                       ")");
    }
    production_ = core;
    production_graph_ = production.revision().name();
    bus_ = core->environment().events;
    hooks_ = core->environment().hooks;
    FE_RETURN_IF_ERROR(derive(production.revision(), graph));
    FE_RETURN_IF_ERROR(plan_outputs(production.revision()));
    FE_RETURN_IF_ERROR(create_instance());
    RunOptions run;
    run.mode = RunMode::ContinuousStream;
    run.on_output = [this](std::string_view name, const PacketRef& packet) {
      on_shadow_output(name, packet);
    };
    FE_RETURN_IF_ERROR(instance_->start(std::move(run)));
    driver_ = std::thread([this] { drive(); });
    Status attached = core->attach_tap(shared_from_this());
    if (!attached.ok()) {
      shutdown();
      return attached;
    }
    bool done = false;
    {
      const std::scoped_lock lock(mutex_);
      // A port without an edge never carries a packet, nor its End-of-Stream.
      for (Feed& feed : feeds_) {
        if (!feed.tapped && !feed.ended) {
          feed.ended = true;
          ++ended_feeds_;
        }
      }
      done = done_;
    }
    if (done) {
      detach();  // the shadow run already ended (finish() ran before the tap was attached)
    }
    return {};
  }

  const ShadowInfo& info() const noexcept { return *info_; }

  // ---- production side (the tap; production instance lock held) ----

  TapToken wants(const TapPoint& point) override {
    const std::scoped_lock lock(mutex_);
    std::vector<Site> sites;
    for (std::size_t f = 0; f < feeds_.size(); ++f) {
      if (point.from_port_edge == 0 && point.from_node == feeds_[f].from.node &&
          point.from_port == feeds_[f].from.port) {
        sites.push_back(Site{true, f});
        feeds_[f].tapped = true;
      }
    }
    if (starts_with(point.to_node, kGraphOutputPrefix)) {
      const auto it = output_index_.find(point.to_node.substr(kGraphOutputPrefix.size()));
      if (it != output_index_.end()) {
        sites.push_back(Site{false, it->second});
      }
    }
    if (sites.empty()) {
      return kNoTap;
    }
    sites_.push_back(std::move(sites));
    return static_cast<TapToken>(sites_.size());
  }

  // Queues and returns: the driver finds the packet at its next poll (kFeedPoll).
  // NOLINTNEXTLINE(bugprone-exception-escape): allocation failure terminates (no exceptions).
  void on_packet(TapToken token, const PacketRef& packet) noexcept override {
    const std::scoped_lock lock(mutex_);
    if (token == kNoTap || token > sites_.size()) {
      return;
    }
    for (const Site& site : sites_[token - 1]) {
      if (site.input) {
        on_input_locked(site.index, packet);
      } else {
        on_production_output_locked(site.index, packet);
      }
    }
  }

  // ---- shadow side ----

  Status on_activation(ProcessContext& ctx) {
    {
      const std::scoped_lock lock(mutex_);
      if (source_finished_) {
        ctx.source_done();
        return {};
      }
    }
    AsyncCompletion handle = ctx.defer();
    std::unique_lock lock(mutex_);
    if (source_finished_ || run_cancelled_) {
      lock.unlock();
      handle.complete();
      return {};
    }
    handle_ = std::move(handle);
    lock.unlock();
    wake_.notify_one();
    return {};
  }

  // The shadow run was cancelled or failed: it waits for the deferred activation the driver
  // may hold.
  void on_cancel() noexcept {
    AsyncCompletion handle;
    {
      const std::scoped_lock lock(mutex_);
      run_cancelled_ = true;
      handle = std::move(handle_);
    }
    wake_.notify_one();
    if (handle.valid()) {
      handle.complete();
    }
  }

  // ---- control ----

  ShadowReport report() const {
    {
      const std::scoped_lock lock(mutex_);
      if (final_ != nullptr) {
        return *final_;
      }
    }
    // The run's progress first: instance calls are made without the shadow's lock.
    const RunProgress run = instance_->progress();
    const std::scoped_lock lock(mutex_);
    ShadowReport report = report_locked();
    report.run = run;
    return report;
  }

  Result<ShadowReport> stop() {
    const std::scoped_lock stopping(stop_mutex_);
    detach();
    std::unique_lock lock(mutex_);
    if (!done_) {
      if (state_ == ShadowState::Running) {
        state_ = ShadowState::Stopping;
      }
      input_closed_ = true;
      wake_.notify_one();
      const bool ended = done_cv_.wait_for(lock, std::chrono::nanoseconds(options_.stop_timeout_ns),
                                           [this] { return done_; });
      if (!ended) {
        lock.unlock();
        instance_->cancel();
        lock.lock();
        done_cv_.wait(lock, [this] { return done_; });
      }
    }
    lock.unlock();
    join();
    lock.lock();
    return *final_;
  }

  // Destruction: detaches, cancels the shadow run and waits for the driver.
  void shutdown() noexcept {
    const std::scoped_lock stopping(stop_mutex_);
    detach();
    {
      const std::scoped_lock lock(mutex_);
      input_closed_ = true;
    }
    wake_.notify_one();
    if (instance_ != nullptr) {
      instance_->cancel();
    }
    join();
  }

 private:
  struct Site {
    bool input = false;
    // feeds_ index (input) or outputs_ index.
    std::size_t index = 0;
  };

  // One production output port fed to the shadow.
  struct Feed {
    OutputPortRef from;
    // Output ports of the shadow source it is emitted on.
    std::vector<std::size_t> ports;
    bool ended = false;
    // A production edge carries it (wants()).
    bool tapped = false;
  };

  struct Held {
    PacketRef packet;
    std::uint64_t bytes = 0;
  };

  struct Queued {
    std::size_t feed = 0;
    PacketRef packet;
    std::uint64_t bytes = 0;
  };

  struct OutputState {
    ShadowOutputReport report;
    bool compared = false;
    ComparatorFactory factory;
    OutputDescription production;
    OutputDescription shadow;
    std::deque<Held> production_pending;
    // Payload bytes of production_pending (part of held_bytes_).
    std::uint64_t pending_bytes = 0;
    std::deque<Held> shadow_pending;
    bool dirty = false;
    std::int64_t last_alert_ns = 0;
  };

  struct Pair {
    std::size_t output = 0;
    PacketRef production;
    PacketRef shadow;
  };

  // ---- creation ----

  Status derive(const GraphRevision& production, const GraphRevision& graph) {
    std::vector<OutputPortRef> ports;
    const RecordingInfo described = describe_production(production, graph.name(), ports);
    ReplayOptions replay;
    replay.allow_side_effects = options_.allow_side_effects;
    for (const ShadowInjection& injection : options_.injections) {
      const auto it = std::find_if(ports.begin(), ports.end(), [&](const OutputPortRef& port) {
        return port.node == injection.from_node && port.port == injection.from_port;
      });
      if (it == ports.end()) {
        return not_found_error("shadow: production graph '" + production.name() +
                               "' has no output port '" +
                               port_name(injection.from_node, injection.from_port) + "'");
      }
      replay.injections.push_back(ReplayInjection{
          static_cast<std::uint32_t>(it - ports.begin() + 1), injection.node, injection.port});
    }
    DeriveSettings settings;
    settings.source_type = kShadowSourceType;
    settings.source_id = kShadowSourceId;
    settings.display_name = "Shadow";
    settings.label = "shadow";
    settings.domain = &options_.domain;
    const std::weak_ptr<ShadowCore> weak = weak_from_this();
    Result<ReplayInfo> derived = derive_replay_graph(
        described, graph, replay,
        [weak] { return std::unique_ptr<Node>(new ShadowSourceNode(weak)); }, settings);
    if (!derived.ok() && derived.status().code() == StatusCode::NotFound &&
        options_.injections.empty()) {
      return not_found_error("shadow: no source of production graph '" + production.name() +
                             "' is in graph '" + graph.name() + "'; name the injections");
    }
    FE_RETURN_IF_ERROR(derived.status());
    adopt(std::move(derived).value(), ports);
    return {};
  }

  // Takes over the derived graph: the feeds per production port and the shadow's info.
  void adopt(ReplayInfo derived, const std::vector<OutputPortRef>& ports) {
    info_ = std::make_unique<ShadowInfo>(ShadowInfo{std::move(derived.graph),
                                                    std::move(derived.source_node),
                                                    {},
                                                    std::move(derived.removed_nodes),
                                                    std::move(derived.stubbed_nodes),
                                                    {}});
    std::map<std::uint32_t, std::size_t> feed_of;
    for (std::size_t port = 0; port < derived.injections.size(); ++port) {
      ReplayInjectionInfo& injection = derived.injections[port];
      const OutputPortRef& from = ports[injection.channel - 1];
      const auto [it, added] = feed_of.emplace(injection.channel, feeds_.size());
      if (added) {
        feeds_.push_back(Feed{from, {}, false});
      }
      feeds_[it->second].ports.push_back(port);
      info_->injections.push_back(
          ShadowInjectionInfo{from.node, from.port, std::move(injection.port),
                              std::move(injection.targets), std::move(injection.outputs)});
    }
  }

  // Every graph output of either graph; the comparator of those both have (begin() checks it).
  Status plan_outputs(const GraphRevision& production) {
    std::map<std::string, OutputState> outputs;
    for (const GraphPortBinding& binding : production.outputs()) {
      OutputState& state = outputs[binding.name];
      state.report.in_production = true;
      state.production = describe_output(production, binding);
    }
    for (const GraphPortBinding& binding : info_->graph.outputs()) {
      OutputState& state = outputs[binding.name];
      state.report.in_shadow = true;
      state.shadow = describe_output(info_->graph, binding);
    }
    for (auto& [name, state] : outputs) {
      state.report.name = name;
      state.compared = state.report.in_production && state.report.in_shadow;
      if (state.compared) {
        const ComparatorRule* rule = find_comparator_rule(options_.comparators, state.production);
        state.factory = rule != nullptr ? rule->factory : exact_comparator();
        const std::unique_ptr<OutputComparator> comparator = state.factory();
        const Status began = comparator->begin(state.production, state.shadow);
        if (!began.ok()) {
          return {began.code(), "shadow: output '" + name + "': " + began.message()};
        }
        state.report.comparator = std::string(comparator->name());
        info_->compared_outputs.push_back(name);
      }
      output_index_.emplace(name, outputs_.size());
      outputs_.push_back(std::move(state));
    }
    return {};
  }

  Status create_instance() {
    EngineOptions engine = options_.engine;
    RuntimeHooks& hooks = engine.hooks;
    hooks.packet_tap = nullptr;
    hooks.allocator = hooks.allocator != nullptr ? hooks.allocator : hooks_.allocator;
    hooks.log_sink = hooks.log_sink != nullptr ? hooks.log_sink : hooks_.log_sink;
    hooks.copy_stats = hooks.copy_stats != nullptr ? hooks.copy_stats : hooks_.copy_stats;
    FE_ASSIGN_OR_RETURN(engine_, Engine::create(std::move(engine)));
    // Overrides of removed nodes no longer apply.
    InstanceOptions instance = options_.instance;
    for (const std::string& removed : info_->removed_nodes) {
      instance.deployment.params.erase(removed);
      instance.run_config.erase(removed);
    }
    FE_ASSIGN_OR_RETURN(instance_, engine_->instantiate(info_->graph, std::move(instance)));
    return {};
  }

  // ---- production side ----

  // A packet of feed `f`.
  void on_input_locked(std::size_t f, const PacketRef& packet) {
    const ControlKind kind = control_kind(*packet);
    if (kind == ControlKind::EndOfStream) {
      if (!feeds_[f].ended) {
        feeds_[f].ended = true;
        ++ended_feeds_;
      }
      return;
    }
    if (kind == ControlKind::Barrier || source_finished_ || input_closed_ || done_) {
      return;
    }
    ++offered_;
    const std::uint64_t bytes = bytes_of(*packet);
    if (queue_.size() >= options_.queue_packets || held_bytes_ + bytes > options_.max_held_bytes) {
      ++dropped_;
      dropped_bytes_ += bytes;
      return;
    }
    queue_.push_back(Queued{f, packet, bytes});
    queue_peak_ = std::max(queue_peak_, queue_.size());
    hold_locked(bytes);
  }

  void on_production_output_locked(std::size_t o, const PacketRef& packet) {
    if (is_control(*packet)) {
      return;
    }
    OutputState& output = outputs_[o];
    ++output.report.production_packets;
    if (!output.compared || done_) {
      return;
    }
    const std::uint64_t bytes = bytes_of(*packet);
    std::deque<Held>& pending = output.production_pending;
    // Giving up this output's pending packets cannot make room when the rest (queued inputs,
    // other outputs) already leaves none: then the arriving packet is not kept.
    if (held_bytes_ - output.pending_bytes + bytes > options_.max_held_bytes) {
      ++output.report.unpaired_production;
      return;
    }
    while (!pending.empty() && (pending.size() >= options_.max_pending ||
                                held_bytes_ + bytes > options_.max_held_bytes)) {
      held_bytes_ -= pending.front().bytes;
      output.pending_bytes -= pending.front().bytes;
      pending.pop_front();
      ++output.report.unpaired_production;
    }
    pending.push_back(Held{packet, bytes});
    output.pending_bytes += bytes;
    hold_locked(bytes);
    output.dirty = true;
  }

  void hold_locked(std::uint64_t bytes) {
    held_bytes_ += bytes;
    held_peak_bytes_ = std::max(held_peak_bytes_, held_bytes_);
  }

  void on_shadow_output(std::string_view name, const PacketRef& packet) {
    {
      const std::scoped_lock lock(mutex_);
      const auto it = output_index_.find(name);
      if (it == output_index_.end() || is_control(*packet)) {
        return;
      }
      OutputState& output = outputs_[it->second];
      ++output.report.shadow_packets;
      if (!output.compared) {
        return;
      }
      while (output.shadow_pending.size() >= options_.max_pending) {
        output.shadow_pending.pop_front();
        ++output.report.unpaired_shadow;
      }
      output.shadow_pending.push_back(Held{packet, 0});
      output.dirty = true;
    }
    wake_.notify_one();
  }

  // ---- driver ----

  void drive() {
    std::chrono::steady_clock::time_point next_production_check{};
    std::unique_lock lock(mutex_);
    while (true) {
      // Neither the tap nor the shadow run reaching a terminal state (a node failure at start,
      // the end of a drain) wakes the driver: it polls for both.
      if (source_finished_ || run_cancelled_) {
        wake_.wait_for(lock, kEndPoll, [this] { return any_dirty_locked(); });
      } else {
        wake_.wait_for(lock, kFeedPoll, [this] { return run_cancelled_ || has_work_locked(); });
      }
      feed_locked(lock);
      compare_locked(lock);
      // Production is watched after the source ended too: its outputs downstream of the fed
      // ports may still be on their way when the fed ports end.
      const bool watch = !input_closed_;
      lock.unlock();
      const bool production_ended = watch && check_production_ended(next_production_check);
      const RunState state = instance_->state();
      lock.lock();
      if (production_ended) {
        // Its run ended (without an End-of-Stream on every fed port when it was stopped,
        // cancelled or failed): nothing more comes; the source ends once the queue is empty.
        input_closed_ = true;
      }
      // A completed shadow run waits for the production outputs until nothing more comes
      // (the production run ended, or stop()); a failed or cancelled one ends at once.
      if (is_terminal(state) && (input_closed_ || state != RunState::Completed)) {
        break;
      }
    }
    lock.unlock();
    finish();
  }

  // The production run ended (or the instance is gone), checked at most every kEndPoll:
  // state() takes the production instance's lock. Called without the shadow's lock.
  bool check_production_ended(std::chrono::steady_clock::time_point& next_check) const {
    const auto now = std::chrono::steady_clock::now();
    if (now < next_check) {
      return false;
    }
    next_check = now + kEndPoll;
    const std::shared_ptr<fe::detail::InstanceCore> core = production_.lock();
    return core == nullptr || is_terminal(core->state());
  }

  // Something to feed (or the source to end), or outputs to pair.
  bool has_work_locked() const {
    if (!source_finished_ && handle_.valid() &&
        (!queue_.empty() || input_closed_ || ended_feeds_ == feeds_.size())) {
      return true;
    }
    return any_dirty_locked();
  }

  bool any_dirty_locked() const {
    return std::any_of(outputs_.begin(), outputs_.end(),
                       [](const OutputState& output) { return output.dirty; });
  }

  // Emits the next queued packet through the held activation, or ends the source once the
  // production ports ended (or the tap was detached) and the queue is empty.
  void feed_locked(std::unique_lock<std::mutex>& lock) {
    if (source_finished_ || run_cancelled_ || !handle_.valid()) {
      return;
    }
    if (queue_.empty()) {
      if (input_closed_ || ended_feeds_ == feeds_.size()) {
        source_finished_ = true;
        AsyncCompletion handle = std::move(handle_);
        lock.unlock();
        handle.complete();
        lock.lock();
      }
      return;
    }
    Queued item = std::move(queue_.front());
    queue_.pop_front();
    held_bytes_ -= item.bytes;
    AsyncCompletion handle = std::move(handle_);
    const std::vector<std::size_t>& ports = feeds_[item.feed].ports;
    lock.unlock();
    Status status;
    for (const std::size_t port : ports) {
      status = handle.emit(port, item.packet);
      if (!status.ok()) {
        break;
      }
    }
    handle.complete(status.code() == StatusCode::Cancelled ? Status() : status);
    lock.lock();
    ++(status.ok() ? fed_ : dropped_);
    dropped_bytes_ += status.ok() ? 0 : item.bytes;
  }

  // Pairs the pending outputs and compares the pairs without the lock.
  void compare_locked(std::unique_lock<std::mutex>& lock) {
    std::vector<Pair> pairs;
    for (std::size_t o = 0; o < outputs_.size(); ++o) {
      if (outputs_[o].dirty) {
        outputs_[o].dirty = false;
        pair_locked(o, pairs);
      }
    }
    if (pairs.empty()) {
      return;
    }
    lock.unlock();
    for (const Pair& pair : pairs) {
      const OutputState& output = outputs_[pair.output];  // factory and types never change
      ComparatorVerdict verdict = compare_pair(output.factory, output.production, output.shadow,
                                               *pair.production, *pair.shadow);
      record(pair, std::move(verdict));
    }
    lock.lock();
  }

  void pair_locked(std::size_t o, std::vector<Pair>& pairs) {
    OutputState& output = outputs_[o];
    std::deque<Held>& left = output.production_pending;
    std::deque<Held>& right = output.shadow_pending;
    if (options_.pairing == PacketPairing::Order) {
      while (!left.empty() && !right.empty()) {
        take_pair_locked(o, left.begin(), right.begin(), pairs);
      }
      return;
    }
    // Indexed by key (O(n log n) under the lock the tap also takes, never O(n^2)): the k-th
    // shadow packet with a key pairs with the k-th production packet with that key.
    std::map<std::pair<std::uint64_t, std::uint64_t>, std::deque<std::size_t>> waiting;
    for (std::size_t i = 0; i < left.size(); ++i) {
      const PacketHeader& header = left[i].packet->header();
      waiting[{header.stream_key, header.sequence}].push_back(i);
    }
    std::vector<bool> paired(left.size(), false);
    std::deque<Held> unmatched;
    for (Held& shadow : right) {
      const PacketHeader& header = shadow.packet->header();
      const auto it = waiting.find({header.stream_key, header.sequence});
      if (it == waiting.end() || it->second.empty()) {
        unmatched.push_back(std::move(shadow));
        continue;
      }
      const std::size_t i = it->second.front();
      it->second.pop_front();
      paired[i] = true;
      pairs.push_back(Pair{o, left[i].packet, shadow.packet});
      held_bytes_ -= left[i].bytes;
      output.pending_bytes -= left[i].bytes;
    }
    std::deque<Held> rest;
    for (std::size_t i = 0; i < left.size(); ++i) {
      if (!paired[i]) {
        rest.push_back(std::move(left[i]));
      }
    }
    left.swap(rest);
    right.swap(unmatched);
  }

  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): output, production, then shadow.
  void take_pair_locked(std::size_t o, const std::deque<Held>::iterator& left,
                        const std::deque<Held>::iterator& right, std::vector<Pair>& pairs) {
    OutputState& output = outputs_[o];
    pairs.push_back(Pair{o, left->packet, right->packet});
    held_bytes_ -= left->bytes;
    output.pending_bytes -= left->bytes;
    output.production_pending.erase(left);
    output.shadow_pending.erase(right);
  }

  void record(const Pair& pair, ComparatorVerdict verdict) {
    const std::int64_t now = fe::detail::monotonic_ns();
    std::string alert;
    {
      const std::scoped_lock lock(mutex_);
      OutputState& output = outputs_[pair.output];
      ++output.report.pairs;
      ++pairs_;
      if (verdict.pass) {
        return;
      }
      ++output.report.differences;
      ++differences_;
      ShadowDifference difference;
      difference.id = differences_;
      difference.output = output.report.name;
      difference.time_ns = now;
      const PacketHeader& header = pair.production->header();
      difference.stream_key = header.stream_key;
      difference.sequence = header.sequence;
      difference.production_packet_id = header.packet_id;
      difference.shadow_packet_id = pair.shadow->header().packet_id;
      difference.comparator = output.report.comparator;
      difference.metrics = std::move(verdict.metrics);
      difference.detail = std::move(verdict.detail);
      if (output.last_alert_ns == 0 || now - output.last_alert_ns >= kAlertPeriodNs) {
        output.last_alert_ns = now;
        alert = "shadow output '" + output.report.name + "' differs (frame " +
                std::to_string(header.sequence) + ", stream " + std::to_string(header.stream_key) +
                ", " + std::to_string(output.report.differences) +
                " difference(s) so far): " + difference.detail;
      }
      if (options_.max_differences > 0) {
        if (recent_.size() >= options_.max_differences) {
          recent_.pop_front();
        }
        recent_.push_back(std::move(difference));
      }
    }
    if (!alert.empty()) {
      publish(LogLevel::Warn, alert, StatusCode::Ok, pair.production.get());
    }
  }

  void publish(LogLevel level, const std::string& message, StatusCode code,
               const Packet* packet) const {
    LogRecord record;
    record.level = level;
    record.component = kComponent;
    record.message = message;
    record.code = code;
    fe::detail::LogContext context;
    context.graph = production_graph_;
    context.packet = packet;
    fe::detail::report(hooks_.log_sink_or_default(), bus_.get(), record, context);
  }

  // The shadow run ended: its result, the last pairs, and what is left unpaired.
  void finish() {
    detach();  // nothing more to feed: the production instance no longer pays for the tap
    Result<RunResult> result = instance_->wait();
    {
      std::unique_lock lock(mutex_);
      for (OutputState& output : outputs_) {
        output.dirty = true;
      }
      compare_locked(lock);
    }
    const RunProgress run = instance_->progress();
    Status failure;
    {
      const std::scoped_lock lock(mutex_);
      const Status status = result.ok() ? result->status : result.status();
      const bool stopped = status.ok() || state_ == ShadowState::Stopping ||
                           (status.code() == StatusCode::Cancelled && input_closed_);
      state_ = stopped ? ShadowState::Finished : ShadowState::Failed;
      status_ = stopped ? Status() : status;
      failure = status_;
      for (OutputState& output : outputs_) {
        output.report.unpaired_production += output.production_pending.size();
        output.report.unpaired_shadow += output.shadow_pending.size();
        output.production_pending.clear();
        output.pending_bytes = 0;
        output.shadow_pending.clear();
      }
      // Never fed: dropped for the shadow.
      for (const Queued& item : queue_) {
        ++dropped_;
        dropped_bytes_ += item.bytes;
      }
      queue_.clear();
      held_bytes_ = 0;
      final_ = std::make_unique<ShadowReport>(report_locked());
      final_->run = run;
      done_ = true;
    }
    done_cv_.notify_all();
    if (!failure.ok()) {
      publish(LogLevel::Error,
              "shadow run of graph '" + info_->graph.name() + "' failed: " + failure.message(),
              failure.code(), nullptr);
    }
  }

  ShadowReport report_locked() const {
    ShadowReport report;
    report.state = state_;
    report.status = status_;
    report.offered = offered_;
    report.fed = fed_;
    report.dropped = dropped_;
    report.dropped_bytes = dropped_bytes_;
    report.queued = queue_.size();
    report.queue_peak = queue_peak_;
    report.held_bytes = held_bytes_;
    report.held_peak_bytes = held_peak_bytes_;
    report.pairs = pairs_;
    report.differences = differences_;
    for (const OutputState& output : outputs_) {
      ShadowOutputReport out = output.report;
      out.pending_production = output.production_pending.size();
      out.pending_shadow = output.shadow_pending.size();
      report.outputs.push_back(std::move(out));
    }
    report.recent_differences.assign(recent_.begin(), recent_.end());
    return report;
  }

  void detach() noexcept {
    if (const std::shared_ptr<fe::detail::InstanceCore> core = production_.lock()) {
      core->detach_tap(this);
    }
  }

  void join() noexcept {
    if (driver_.joinable()) {
      driver_.join();
    }
  }

  // The shadow source node: forwards to the core while it exists.
  class ShadowSourceNode final : public Node {
   public:
    explicit ShadowSourceNode(std::weak_ptr<ShadowCore> core) noexcept : core_(std::move(core)) {}

    Status process(ProcessContext& ctx) override {
      const std::shared_ptr<ShadowCore> core = core_.lock();
      if (core == nullptr) {
        ctx.source_done();
        return {};
      }
      return core->on_activation(ctx);
    }
    void on_cancel() noexcept override {
      if (const std::shared_ptr<ShadowCore> core = core_.lock()) {
        core->on_cancel();
      }
    }

   private:
    std::weak_ptr<ShadowCore> core_;
  };

  const ShadowOptions options_;
  std::weak_ptr<fe::detail::InstanceCore> production_;
  std::string production_graph_;
  std::shared_ptr<fe::detail::EventBus> bus_;
  RuntimeHooks hooks_;
  std::unique_ptr<ShadowInfo> info_;
  // Fixed after setup.
  std::vector<Feed> feeds_;
  std::map<std::string, std::size_t, std::less<>> output_index_;
  // The engine outlives its instance.
  std::unique_ptr<Engine> engine_;
  std::unique_ptr<GraphInstance> instance_;
  std::thread driver_;
  std::mutex stop_mutex_;

  mutable std::mutex mutex_;
  std::condition_variable wake_;
  std::condition_variable done_cv_;
  // Tap tokens (index + 1) and what each edge feeds.
  std::vector<std::vector<Site>> sites_;
  std::vector<OutputState> outputs_;
  std::deque<Queued> queue_;
  std::size_t ended_feeds_ = 0;
  // stop(): no more input; the source ends once the queue is empty.
  bool input_closed_ = false;
  bool source_finished_ = false;
  bool run_cancelled_ = false;
  // The deferred activation of the shadow source, when it waits for a packet.
  AsyncCompletion handle_;
  bool done_ = false;
  ShadowState state_ = ShadowState::Running;
  Status status_;
  std::unique_ptr<ShadowReport> final_;
  std::uint64_t offered_ = 0;
  std::uint64_t fed_ = 0;
  std::uint64_t dropped_ = 0;
  std::uint64_t dropped_bytes_ = 0;
  std::size_t queue_peak_ = 0;
  std::uint64_t held_bytes_ = 0;
  std::uint64_t held_peak_bytes_ = 0;
  std::uint64_t pairs_ = 0;
  std::uint64_t differences_ = 0;
  std::deque<ShadowDifference> recent_;
};

}  // namespace detail

std::string_view shadow_state_name(ShadowState state) noexcept {
  switch (state) {
    case ShadowState::Running:
      return "Running";
    case ShadowState::Stopping:
      return "Stopping";
    case ShadowState::Finished:
      return "Finished";
    case ShadowState::Failed:
      return "Failed";
  }
  return "Unknown";
}

ShadowRun::ShadowRun(std::shared_ptr<detail::ShadowCore> core) noexcept : core_(std::move(core)) {}

ShadowRun::~ShadowRun() {
  core_->shutdown();
}

Result<std::unique_ptr<ShadowRun>> ShadowRun::start(GraphInstance& production,
                                                    const GraphRevision& graph,
                                                    ShadowOptions options) {
  FE_RETURN_IF_ERROR(detail::check_options(options));
  auto core = std::make_shared<detail::ShadowCore>(std::move(options));
  FE_RETURN_IF_ERROR(core->setup(production, graph));
  return std::unique_ptr<ShadowRun>(new ShadowRun(std::move(core)));
}

const ShadowInfo& ShadowRun::info() const noexcept {
  return core_->info();
}

ShadowReport ShadowRun::report() const {
  return core_->report();
}

Result<ShadowReport> ShadowRun::stop() {
  return core_->stop();
}

}  // namespace fe::recording
