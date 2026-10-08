// Graph instance runtime: node lifecycle, admission control and SingleShot runs.
//
// Concurrency: one scheduling lock (`mutex_`) guards every edge queue and all per-node
// scheduling state of the instance. Node code (process, flush, on_cancel, lifecycle) never
// runs with it held. Lock order: instance lock -> domain lock (domains never call back
// into an instance while holding their lock).
#pragma once

#include <atomic>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/hooks.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/status.h"

#include "internal/domain.h"
#include "internal/edge_queue.h"
#include "internal/input_coordinator.h"

namespace fe::detail {

class InstanceCore;

enum class ActivationKind : std::uint8_t { Process = 0, Flush = 1 };

// One activation: node + consumed inputs. Shared by the ready queue, the executing worker
// and (for deferred activations) the AsyncCompletion handle.
class ActivationState : public std::enable_shared_from_this<ActivationState> {
 public:
  std::shared_ptr<InstanceCore> instance;
  std::size_t node = 0;
  ActivationKind kind = ActivationKind::Process;
  std::uint64_t run_id = 0;
  bool keyed = false;
  std::uint64_t key = 0;
  // Per input port; immutable from enqueue until the activation finishes.
  std::vector<std::vector<PacketRef>> inputs;

  // Guarded by the instance lock.
  bool deferred = false;
  bool process_returned = false;
  bool completed = false;
  bool finished = false;
  Status completion_status;
};

// Runs a dequeued activation on the calling worker.
void execute_activation(const std::shared_ptr<ActivationState>& state);

// Builds the private-constructor context objects.
struct ContextAccess {
  static ProcessContext process_context(ActivationState* state) noexcept {
    return ProcessContext(state);
  }
  static AsyncCompletion completion(std::shared_ptr<ActivationState> state) noexcept {
    return AsyncCompletion(std::move(state));
  }
};

// What a graph instance takes from its engine.
struct EngineEnvironment {
  RuntimeHooks hooks;
  std::map<std::string, std::shared_ptr<Domain>, std::less<>> domains;
  // Path prefix for spill files (directory + engine-unique stem).
  std::string spill_prefix;
  BufferPool spill_pool;
};

class GraphInputNode;
class GraphOutputNode;

enum class NodeRole : std::uint8_t { User = 0, GraphInput = 1, GraphOutput = 2 };

struct NodeRuntime {
  std::string id;
  NodeDescriptor descriptor;
  NodeOptions options;
  NodeRole role = NodeRole::User;
  NodeFactory factory;
  std::unique_ptr<Node> node;
  // Typed views of `node` for internal graph input/output nodes.
  GraphInputNode* graph_input = nullptr;
  GraphOutputNode* graph_output = nullptr;
  std::shared_ptr<Domain> domain;
  bool dedicated = false;
  std::uint32_t slot_limit = 1;
  bool key_serial = false;
  bool external_async = false;
  bool is_source = false;
  // Edge indices per input / output port.
  std::vector<std::vector<std::size_t>> input_edges;
  std::vector<std::vector<std::size_t>> output_edges;
  std::unique_ptr<InputCoordinator> coordinator;
  std::uint64_t arrival_counter = 0;

  // Scheduling state, guarded by the instance lock.
  std::uint32_t in_flight = 0;
  std::vector<std::uint64_t> busy_keys;
  bool source_done = false;
  bool flush_pending = false;
  bool dirty = false;
  bool started = false;
};

class InstanceCore : public std::enable_shared_from_this<InstanceCore> {
 public:
  // Creates the nodes and runs Configure..Warmup. On failure every created node has been
  // destroyed (reverse creation order).
  static Result<std::shared_ptr<InstanceCore>> create(const GraphRevision& graph,
                                                      EngineEnvironment environment);

  InstanceCore(const InstanceCore&) = delete;
  InstanceCore& operator=(const InstanceCore&) = delete;
  InstanceCore(InstanceCore&&) = delete;
  InstanceCore& operator=(InstanceCore&&) = delete;
  // May run on any thread (including a domain worker); joins nothing.
  ~InstanceCore();

  Result<SingleShotResult> run_single_shot(SingleShotRequest request);
  void cancel() noexcept;
  // Engine destruction: no new runs; cancels the active run and waits until no activation
  // of this instance is queued or running.
  void shutdown_for_engine() noexcept;
  // Stops dedicated threads and destroys the nodes. No run may be active.
  void destroy_nodes() noexcept;

  const GraphRevision& revision() const noexcept { return graph_; }
  std::vector<EdgeMetrics> edge_metrics() const;
  std::vector<DomainMetrics> dedicated_domain_metrics() const;

  // Activation callbacks (from contexts and workers).
  void execute(const std::shared_ptr<ActivationState>& state);
  Status emit(ActivationState& state, std::size_t port, const PacketRef& packet);
  AsyncCompletion defer(ActivationState& state);
  void complete(ActivationState& state, Status status);
  // Completion of a handle destroyed or overwritten while pending.
  void abandon(ActivationState& state);
  void source_done(const ActivationState& state) noexcept;
  bool cancelled() const noexcept { return terminated_.load(std::memory_order_acquire); }
  const RuntimeHooks& hooks() const noexcept { return environment_.hooks; }
  std::string_view instance_id(std::size_t node) const noexcept { return nodes_[node]->id; }

 private:
  InstanceCore(GraphRevision graph, EngineEnvironment environment);

  // Construction.
  Status add_user_node(const GraphNode& node, NodeFactory factory);
  void add_internal_node(NodeRole role, const std::string& name);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): private, called with named indices.
  void add_edge(std::string id, std::size_t from, std::size_t from_port, std::size_t to,
                std::size_t to_port, const EdgeOptions& options);
  Status run_lifecycle_setup();
  Status lifecycle_error(std::size_t node, std::string_view step, const Status& status) const;
  void destroy_nodes_reverse() noexcept;

  // Run control (controller thread).
  Status start_nodes();
  Status stop_nodes(StopMode mode);
  void wait_idle(std::unique_lock<std::mutex>& lock);
  void detect_stall_locked();
  void flush_nodes(std::unique_lock<std::mutex>& lock);
  void notify_cancel() noexcept;

  // Scheduling (instance lock held).
  void mark_dirty_locked(std::size_t node);
  void drain_locked();
  enum class Readiness : std::uint8_t { None, Source, Inputs, Flush };
  Readiness readiness_locked(std::size_t node);
  void schedule_locked(std::size_t node);
  bool dispatch_locked(std::size_t node, Readiness readiness, std::int64_t now);
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters): node index, then time.
  bool outputs_accept_locked(std::size_t node, std::int64_t now);
  bool take_inputs_locked(ActivationState& state, const InputPlan& plan, std::int64_t now);
  void finalize_locked(ActivationState& state, const Status& status);
  void fail_locked(Status status);
  void release_slot_locked(const ActivationState& state);
  Status annotate(std::size_t node, std::string_view what, const Status& status) const;

  GraphRevision graph_;
  EngineEnvironment environment_;
  std::uint64_t serial_;

  std::vector<std::unique_ptr<NodeRuntime>> nodes_;
  std::vector<std::unique_ptr<EdgeQueue>> edges_;
  std::vector<std::size_t> edge_producer_;
  std::vector<std::size_t> edge_consumer_;
  // Execution order for lifecycle calls and flush: graph inputs, graph topological
  // order, graph outputs.
  std::vector<std::size_t> order_;
  std::vector<std::size_t> input_nodes_;
  std::vector<std::size_t> output_nodes_;
  std::vector<std::shared_ptr<Domain>> domains_used_;
  // Number of nodes created by run_lifecycle_setup (destroyed in reverse order).
  std::vector<std::size_t> created_;

  mutable std::mutex mutex_;
  std::condition_variable idle_;
  std::deque<std::size_t> worklist_;
  InputPlan plan_;
  // Admissions are open (between start and wind-down of a run).
  bool run_active_ = false;
  // A run_single_shot() call owns the instance, from reservation until its nodes stopped.
  bool busy_ = false;
  bool shutdown_ = false;
  std::atomic<bool> terminated_{false};
  bool cancel_notified_ = false;
  // The run ended because of cancel() or engine shutdown (not a failure).
  bool cancel_requested_ = false;
  Status run_status_;
  std::uint64_t run_id_ = 0;
  std::uint64_t in_flight_ = 0;
  std::uint64_t activations_ = 0;
  std::uint64_t unconsumed_ = 0;
};

}  // namespace fe::detail
