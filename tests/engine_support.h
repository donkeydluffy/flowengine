// Helpers for engine/graph tests: configurable test nodes, gates and packet builders.
#pragma once

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"

namespace fe_test {

#if defined(__SANITIZE_THREAD__) || defined(__SANITIZE_ADDRESS__)
inline constexpr bool kSanitized = true;
#elif defined(__has_feature)
#if __has_feature(thread_sanitizer) || __has_feature(address_sanitizer)
inline constexpr bool kSanitized = true;
#else
inline constexpr bool kSanitized = false;
#endif
#else
inline constexpr bool kSanitized = false;
#endif

// Behaviour of a LambdaNode; unset hooks use the Node defaults.
struct NodeHooks {
  std::function<fe::Status(fe::ProcessContext&)> process;
  std::function<fe::Status(fe::ProcessContext&)> flush;
  std::function<fe::Status(const fe::NodeConfig&)> configure;
  std::function<fe::Status(fe::LifecycleContext&)> prepare;
  std::function<fe::Status(fe::LifecycleContext&)> warmup;
  std::function<fe::Status(fe::LifecycleContext&)> start;
  std::function<fe::Status(fe::LifecycleContext&, fe::StopMode)> stop;
  std::function<void()> on_cancel;
  std::function<void()> on_destroy;
};

class LambdaNode final : public fe::Node {
 public:
  explicit LambdaNode(NodeHooks hooks) : hooks_(std::move(hooks)) {}
  LambdaNode(const LambdaNode&) = delete;
  LambdaNode& operator=(const LambdaNode&) = delete;
  LambdaNode(LambdaNode&&) = delete;
  LambdaNode& operator=(LambdaNode&&) = delete;
  ~LambdaNode() override {
    if (hooks_.on_destroy) {
      hooks_.on_destroy();
    }
  }

  fe::Status configure(const fe::NodeConfig& config) override {
    return hooks_.configure ? hooks_.configure(config) : fe::Status();
  }
  fe::Status prepare(fe::LifecycleContext& ctx) override {
    return hooks_.prepare ? hooks_.prepare(ctx) : fe::Status();
  }
  fe::Status warmup(fe::LifecycleContext& ctx) override {
    return hooks_.warmup ? hooks_.warmup(ctx) : fe::Status();
  }
  fe::Status start(fe::LifecycleContext& ctx) override {
    return hooks_.start ? hooks_.start(ctx) : fe::Status();
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    return hooks_.process ? hooks_.process(ctx) : fe::Status();
  }
  fe::Status flush(fe::ProcessContext& ctx) override {
    return hooks_.flush ? hooks_.flush(ctx) : fe::Status();
  }
  void on_cancel() noexcept override {
    if (hooks_.on_cancel) {
      hooks_.on_cancel();
    }
  }
  fe::Status stop(fe::LifecycleContext& ctx, fe::StopMode mode) override {
    return hooks_.stop ? hooks_.stop(ctx, mode) : fe::Status();
  }

 private:
  NodeHooks hooks_;
};

inline fe::NodeDescriptor describe(
    std::string type_id, const std::vector<std::string>& inputs,
    const std::vector<std::string>& outputs,
    fe::Concurrency concurrency = fe::Concurrency::instance_serial()) {
  fe::NodeDescriptor descriptor;
  descriptor.type_id = std::move(type_id);
  descriptor.version = {1, 0, 0};
  descriptor.implementation_version = "test";
  for (const std::string& id : inputs) {
    descriptor.inputs.push_back(fe::PortDescriptor::of(id, "test.frame"));
  }
  for (const std::string& id : outputs) {
    descriptor.outputs.push_back(fe::PortDescriptor::of(id, "test.frame"));
  }
  descriptor.concurrency = concurrency;
  return descriptor;
}

// Registers `descriptor` whose instances run `hooks` (copied into every instance).
inline void add_type(fe::NodeRegistry& registry, const fe::NodeDescriptor& descriptor,
                     const NodeHooks& hooks) {
  const fe::Status status = registry.register_node(
      descriptor, [hooks] { return std::unique_ptr<fe::Node>(new LambdaNode(hooks)); });
  REQUIRE(status.ok());
}

// Packet without payload carrying a sequence number and stream key.
inline fe::Packet seq_packet(std::uint64_t sequence, std::uint64_t stream_key = 0) {
  fe::Packet packet;
  packet.header().sequence = sequence;
  packet.header().stream_key = stream_key;
  return packet;
}

inline std::vector<fe::Packet> seq_packets(std::uint64_t count, std::uint64_t first = 0) {
  std::vector<fe::Packet> packets;
  for (std::uint64_t i = 0; i < count; ++i) {
    packets.push_back(seq_packet(first + i));
  }
  return packets;
}

inline std::vector<std::uint64_t> sequences(const std::vector<fe::PacketRef>& packets) {
  std::vector<std::uint64_t> result;
  result.reserve(packets.size());
  for (const fe::PacketRef& packet : packets) {
    result.push_back(packet->header().sequence);
  }
  return result;
}

inline std::unique_ptr<fe::Engine> make_engine(fe::EngineOptions options = {}) {
  fe::Result<std::unique_ptr<fe::Engine>> engine = fe::Engine::create(std::move(options));
  REQUIRE(engine.ok());
  return std::move(engine).value();
}

inline fe::GraphRevision build(const fe::GraphBuilder& builder) {
  fe::Result<fe::GraphRevision> graph = builder.build();
  INFO(graph.status().to_string());
  REQUIRE(graph.ok());
  return std::move(graph).value();
}

inline fe::ExecutionDomainOptions domain(std::string name, std::uint32_t workers,
                                         std::uint32_t max_inflight_per_node = 0) {
  fe::ExecutionDomainOptions options;
  options.name = std::move(name);
  options.workers = workers;
  options.max_inflight_per_node = max_inflight_per_node;
  return options;
}

inline fe::NodeOptions on_domain(std::string name) {
  fe::NodeOptions options;
  options.domain = std::move(name);
  return options;
}

// One-shot latch.
class Gate {
 public:
  void open() {
    {
      const std::scoped_lock lock(mutex_);
      open_ = true;
    }
    cv_.notify_all();
  }
  void wait() {
    std::unique_lock lock(mutex_);
    cv_.wait(lock, [this] { return open_; });
  }
  void reset() {
    const std::scoped_lock lock(mutex_);
    open_ = false;
  }
  bool is_open() const {
    const std::scoped_lock lock(mutex_);
    return open_;
  }

 private:
  mutable std::mutex mutex_;
  std::condition_variable cv_;
  bool open_ = false;
};

// Spins (yielding) until `condition` holds; false after a generous deadline so a broken
// engine fails the test instead of hanging it.
template <typename Condition>
bool eventually(Condition condition) {
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(30);
  while (!condition()) {
    if (std::chrono::steady_clock::now() > deadline) {
      return false;
    }
    std::this_thread::yield();
  }
  return true;
}

// Thread-safe record of values.
template <typename T>
class Recorder {
 public:
  void add(T value) {
    const std::scoped_lock lock(mutex_);
    values_.push_back(std::move(value));
  }
  std::vector<T> values() const {
    const std::scoped_lock lock(mutex_);
    return values_;
  }
  std::size_t size() const {
    const std::scoped_lock lock(mutex_);
    return values_.size();
  }
  void clear() {
    const std::scoped_lock lock(mutex_);
    values_.clear();
  }

 private:
  mutable std::mutex mutex_;
  std::vector<T> values_;
};

// Tracks the current and peak number of concurrent calls.
class ConcurrencyProbe {
 public:
  void enter() {
    const int now = active_.fetch_add(1) + 1;
    int peak = peak_.load();
    while (now > peak && !peak_.compare_exchange_weak(peak, now)) {
    }
  }
  void leave() { active_.fetch_sub(1); }
  int active() const { return active_.load(); }
  int peak() const { return peak_.load(); }

 private:
  std::atomic<int> active_{0};
  std::atomic<int> peak_{0};
};

// Metrics of edge `id` (a default EdgeMetrics with an empty id if absent).
inline fe::EdgeMetrics edge_metrics(const fe::GraphInstance& instance, const std::string& id) {
  for (fe::EdgeMetrics& edge : instance.edge_metrics()) {
    if (edge.id == id) {
      return edge;
    }
  }
  return {};
}

}  // namespace fe_test
