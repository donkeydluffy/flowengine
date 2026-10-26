// Version comparison (flowengine/recording/compare.h, docs/replay.md "Version comparison"):
// replays of one recording into a base and N candidate revisions, built-in output
// comparators, and the two-revision compare_replays() of replay.h on top of it.
#include "flowengine/recording/compare.h"

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <limits>
#include <map>
#include <memory>
#include <mutex>
#include <set>
#include <string>
#include <string_view>
#include <utility>
#include <variant>
#include <vector>

#include "flowengine/allocator.h"
#include "flowengine/copy_stats.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/packet.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/replay.h"
#include "flowengine/status.h"

#include "recording/compare_rules.h"
#include "recording/point_distance.h"
#include "recording/replay_graph.h"

namespace fe::recording {

namespace {

// ---- Shared helpers ----

using Clock = std::chrono::steady_clock;

// The deadline of the comparison running on this thread, read by the point cloud comparator
// so that one large pair cannot overrun it (comparators run on the caller's thread).
// NOLINTNEXTLINE(cppcoreguidelines-avoid-non-const-global-variables): set per comparison.
thread_local Clock::time_point t_compare_deadline = Clock::time_point::max();

// Equal header content and metadata, as packet_hash() covers them (payloads aside).
bool same_header_and_metadata(const Packet& a, const Packet& b) {
  const PacketHeader& x = a.header();
  const PacketHeader& y = b.header();
  const auto flags = [](const PacketHeader& header) {
    return static_cast<std::uint32_t>(header.flags) &
           ~static_cast<std::uint32_t>(PacketFlags::Replay);
  };
  if (x.stream_key != y.stream_key || x.sequence != y.sequence ||
      x.event_time_ns != y.event_time_ns || x.schema_id != y.schema_id ||
      x.schema_version != y.schema_version || flags(x) != flags(y)) {
    return false;
  }
  const auto& left = a.metadata().entries();
  const auto& right = b.metadata().entries();
  if (left.size() != right.size()) {
    return false;
  }
  for (std::size_t i = 0; i < left.size(); ++i) {
    if (left[i].first != right[i].first || left[i].second.index() != right[i].second.index()) {
      return false;
    }
    const auto* d = std::get_if<double>(&left[i].second);
    if (d != nullptr) {
      // Bitwise, as packet_hash() does (NaN equals the same NaN).
      std::uint64_t a_bits = 0;
      std::uint64_t b_bits = 0;
      std::memcpy(&a_bits, d, sizeof(double));
      std::memcpy(&b_bits, &std::get<double>(right[i].second), sizeof(double));
      if (a_bits != b_bits) {
        return false;
      }
    } else if (left[i].second != right[i].second) {
      return false;
    }
  }
  return true;
}

std::string describe(const OutputDescription& output) {
  return "output '" + output.name + "' (data type '" + output.data_type + "', schema " +
         std::to_string(output.schema_id) + " v" + std::to_string(output.schema_version) + ")";
}

Status check_limit(std::string_view what, double value) {
  if (!std::isfinite(value) || value < 0.0) {
    return invalid_argument_error(std::string(what) + " must be finite and >= 0");
  }
  return {};
}

// ---- Exact digest ----

class ExactComparator final : public OutputComparator {
 public:
  std::string_view name() const noexcept override { return "exact"; }
  bool needs_packets() const noexcept override { return false; }
  Status begin(const OutputDescription& /*base*/, const OutputDescription& /*candidate*/) override {
    return {};
  }
  void compare(const Packet& /*base*/, const Packet& /*candidate*/) override {}
  ComparatorVerdict finish(const OutputPairing& pairing) override {
    ComparatorVerdict verdict;
    verdict.pass = pairing.base == pairing.candidate;
    if (!verdict.pass) {
      verdict.detail = "digests differ";
    }
    return verdict;
  }
};

// ---- Unordered ----

class UnorderedComparator final : public OutputComparator {
 public:
  std::string_view name() const noexcept override { return "unordered"; }
  Status begin(const OutputDescription& /*base*/, const OutputDescription& /*candidate*/) override {
    return {};
  }
  void compare(const Packet& base, const Packet& candidate) override {
    ++packets_;
    ++balance_[packet_hash(base)];
    --balance_[packet_hash(candidate)];
  }
  ComparatorVerdict finish(const OutputPairing& /*pairing*/) override {
    std::uint64_t unmatched = 0;
    for (const auto& [hash, count] : balance_) {
      unmatched += static_cast<std::uint64_t>(count < 0 ? -count : count);
    }
    ComparatorVerdict verdict;
    verdict.pass = unmatched == 0;
    verdict.metrics = {{"packets", static_cast<double>(packets_)},
                       {"unmatched", static_cast<double>(unmatched)}};
    if (!verdict.pass) {
      verdict.detail = "the packets are not the same set: " + std::to_string(unmatched) +
                       " without an equal packet on the other side";
    }
    return verdict;
  }

 private:
  std::uint64_t packets_ = 0;
  // Base packets seen minus candidate packets seen, per packet hash.
  std::map<std::uint64_t, std::int64_t> balance_;
};

// ---- Header only ----

class HeaderOnlyComparator final : public OutputComparator {
 public:
  std::string_view name() const noexcept override { return "header-only"; }
  Status begin(const OutputDescription& /*base*/, const OutputDescription& /*candidate*/) override {
    return {};
  }
  void compare(const Packet& base, const Packet& candidate) override {
    ++packets_;
    if (!same_header_and_metadata(base, candidate) && mismatched_++ == 0) {
      detail_ = "pair " + std::to_string(packets_) + ": header or metadata differ";
    }
  }
  ComparatorVerdict finish(const OutputPairing& /*pairing*/) override {
    ComparatorVerdict verdict;
    verdict.pass = mismatched_ == 0;
    verdict.metrics = {{"packets", static_cast<double>(packets_)},
                       {"mismatched_packets", static_cast<double>(mismatched_)}};
    verdict.detail = detail_;
    return verdict;
  }

 private:
  std::uint64_t packets_ = 0;
  std::uint64_t mismatched_ = 0;
  std::string detail_;
};

// ---- Float tolerance ----

class FloatComparator final : public OutputComparator {
 public:
  explicit FloatComparator(FloatToleranceOptions options) : options_(options) {}

  std::string_view name() const noexcept override { return "float"; }

  Status begin(const OutputDescription& base, const OutputDescription& candidate) override {
    FE_RETURN_IF_ERROR(check_limit("float comparator: abs_tolerance", options_.abs_tolerance));
    FE_RETURN_IF_ERROR(check_limit("float comparator: rel_tolerance", options_.rel_tolerance));
    if (options_.element != FloatElement::FromDataType) {
      element_ = options_.element;
      return {};
    }
    if (base.data_type == kFloat32ArrayType) {
      element_ = FloatElement::Float32;
    } else if (base.data_type == kFloat64ArrayType) {
      element_ = FloatElement::Float64;
    } else {
      return invalid_argument_error(
          "float comparator: " + describe(base) +
          " has an unknown payload layout; give it data type '" + std::string(kFloat32ArrayType) +
          "' or '" + std::string(kFloat64ArrayType) +
          "', or declare the element type (FloatToleranceOptions::element)");
    }
    if (candidate.data_type != base.data_type) {
      return invalid_argument_error("float comparator: " + describe(candidate) +
                                    " of the candidate has another data type than the base's '" +
                                    base.data_type + "'");
    }
    return {};
  }

  void compare(const Packet& base, const Packet& candidate) override {
    ++pair_;
    if (options_.compare_header_and_metadata && !same_header_and_metadata(base, candidate)) {
      mismatch("header or metadata differ");
      return;
    }
    if (base.payload_count() != candidate.payload_count()) {
      mismatch(std::to_string(base.payload_count()) + " payloads against " +
               std::to_string(candidate.payload_count()));
      return;
    }
    const std::size_t size = element_ == FloatElement::Float64 ? sizeof(double) : sizeof(float);
    for (std::size_t p = 0; p < base.payload_count(); ++p) {
      const BufferView& a = base.payload(p);
      const BufferView& b = candidate.payload(p);
      if (a.length() % size != 0 || b.length() % size != 0) {
        mismatch("payload " + std::to_string(p) + " is not a whole number of " +
                 (size == sizeof(double) ? "float64" : "float32") + " values (" +
                 std::to_string(a.length()) + " / " + std::to_string(b.length()) + " bytes)");
        return;
      }
      if (a.length() != b.length()) {
        mismatch("payload " + std::to_string(p) + " has " + std::to_string(a.length() / size) +
                 " elements against " + std::to_string(b.length() / size));
        return;
      }
    }
    for (std::size_t p = 0; p < base.payload_count(); ++p) {
      const std::byte* a = base.payload(p).data();
      const std::byte* b = candidate.payload(p).data();
      const std::size_t count = base.payload(p).length() / size;
      for (std::size_t i = 0; i < count; ++i) {
        element(read(a, i), read(b, i), p, i);
      }
    }
  }

  ComparatorVerdict finish(const OutputPairing& /*pairing*/) override {
    ComparatorVerdict verdict;
    verdict.pass = over_ == 0 && mismatched_ == 0;
    verdict.metrics = {{"elements", static_cast<double>(elements_)},
                       {"max_abs_error", max_abs_},
                       {"max_rel_error", max_rel_},
                       {"over_tolerance", static_cast<double>(over_)},
                       {"mismatched_packets", static_cast<double>(mismatched_)}};
    verdict.detail = detail_;
    return verdict;
  }

 private:
  double read(const std::byte* bytes, std::size_t i) const noexcept {
    if (element_ == FloatElement::Float64) {
      double value = 0.0;
      std::memcpy(&value, bytes + (i * sizeof(double)), sizeof(double));
      return value;
    }
    float value = 0.0F;
    std::memcpy(&value, bytes + (i * sizeof(float)), sizeof(float));
    return static_cast<double>(value);
  }

  void element(double a, double b, std::size_t payload, std::size_t index) {
    ++elements_;
    bool within = false;
    if (std::isnan(a) || std::isnan(b)) {
      within = std::isnan(a) && std::isnan(b);
    } else if (std::isinf(a) || std::isinf(b)) {
      within = a == b;
    } else {
      const double diff = std::fabs(a - b);
      const double scale = std::max(std::fabs(a), std::fabs(b));
      const double rel = scale > 0.0 ? diff / scale : 0.0;
      max_abs_ = std::max(max_abs_, diff);
      max_rel_ = std::max(max_rel_, rel);
      within = diff <= options_.abs_tolerance || diff <= options_.rel_tolerance * scale;
    }
    if (!within) {
      if (over_++ == 0 && detail_.empty()) {
        detail_ = "pair " + std::to_string(pair_) + " payload " + std::to_string(payload) +
                  " element " + std::to_string(index) + ": " + std::to_string(a) + " against " +
                  std::to_string(b) + " is outside the tolerance";
      }
    }
  }

  void mismatch(const std::string& why) {
    if (mismatched_++ == 0 && detail_.empty()) {
      detail_ = "pair " + std::to_string(pair_) + ": " + why;
    }
  }

  FloatToleranceOptions options_;
  FloatElement element_ = FloatElement::Float32;
  std::uint64_t pair_ = 0;
  std::uint64_t elements_ = 0;
  std::uint64_t over_ = 0;
  std::uint64_t mismatched_ = 0;
  double max_abs_ = 0.0;
  double max_rel_ = 0.0;
  std::string detail_;
};

// ---- Point cloud ----

class PointCloudComparator final : public OutputComparator {
 public:
  explicit PointCloudComparator(PointCloudOptions options) : options_(options) {}

  std::string_view name() const noexcept override { return "pointcloud"; }

  Status begin(const OutputDescription& base, const OutputDescription& candidate) override {
    FE_RETURN_IF_ERROR(check_limit("point cloud comparator: max_chamfer", options_.max_chamfer));
    FE_RETURN_IF_ERROR(
        check_limit("point cloud comparator: max_hausdorff", options_.max_hausdorff));
    if (options_.declared_layout) {
      return {};
    }
    for (const OutputDescription* side : {&base, &candidate}) {
      if (side->data_type != kPointsXyzF32Type) {
        return invalid_argument_error(
            "point cloud comparator: " + describe(*side) +
            " has an unknown payload layout; give it data type '" + std::string(kPointsXyzF32Type) +
            "' or declare xyz float32 points (PointCloudOptions::declared_layout)");
      }
    }
    return {};
  }

  void compare(const Packet& base, const Packet& candidate) override {
    ++pair_;
    if (options_.compare_header_and_metadata && !same_header_and_metadata(base, candidate)) {
      mismatch("header or metadata differ");
      return;
    }
    std::vector<detail::Point3> a;
    std::vector<detail::Point3> b;
    std::string error;
    if (!cloud(base, a, error) || !cloud(candidate, b, error)) {
      mismatch(error);
      return;
    }
    points_ += a.size() + b.size();
    if (a.empty() != b.empty()) {
      mismatch(std::to_string(a.size()) + " points against " + std::to_string(b.size()));
      return;
    }
    const detail::CloudDistance distance =
        detail::cloud_distance(a, b, kPointCloudBruteForcePairs, t_compare_deadline);
    if (distance.timed_out) {
      return;  // compare_output() reports DeadlineExceeded.
    }
    ++measured_;
    sum_chamfer_ += distance.chamfer;
    max_chamfer_ = std::max(max_chamfer_, distance.chamfer);
    max_hausdorff_ = std::max(max_hausdorff_, distance.hausdorff);
    if (distance.chamfer > options_.max_chamfer || distance.hausdorff > options_.max_hausdorff) {
      if (over_++ == 0 && detail_.empty()) {
        detail_ = "pair " + std::to_string(pair_) + ": Chamfer " +
                  std::to_string(distance.chamfer) + ", Hausdorff " +
                  std::to_string(distance.hausdorff) + " beyond the thresholds";
      }
    }
  }

  ComparatorVerdict finish(const OutputPairing& /*pairing*/) override {
    ComparatorVerdict verdict;
    verdict.pass = over_ == 0 && mismatched_ == 0;
    verdict.metrics = {
        {"points", static_cast<double>(points_)},
        {"max_chamfer", max_chamfer_},
        {"mean_chamfer", measured_ > 0 ? sum_chamfer_ / static_cast<double>(measured_) : 0.0},
        {"max_hausdorff", max_hausdorff_},
        {"over_threshold", static_cast<double>(over_)},
        {"mismatched_packets", static_cast<double>(mismatched_)}};
    verdict.detail = detail_;
    return verdict;
  }

 private:
  static bool cloud(const Packet& packet, std::vector<detail::Point3>& out, std::string& error) {
    constexpr std::size_t kPoint = 3 * sizeof(float);
    for (std::size_t p = 0; p < packet.payload_count(); ++p) {
      const BufferView& view = packet.payload(p);
      if (view.length() % kPoint != 0) {
        error = "payload " + std::to_string(p) + " (" + std::to_string(view.length()) +
                " bytes) is not a whole number of xyz float32 points";
        return false;
      }
      const auto* bytes = view.data();
      const std::size_t count = view.length() / kPoint;
      for (std::size_t i = 0; i < count; ++i) {
        std::array<float, 3> xyz{};
        std::memcpy(xyz.data(), bytes + (i * kPoint), kPoint);
        if (!std::isfinite(xyz[0]) || !std::isfinite(xyz[1]) || !std::isfinite(xyz[2])) {
          error = "payload " + std::to_string(p) + " point " + std::to_string(i) +
                  " has a non-finite coordinate";
          return false;
        }
        out.push_back({xyz[0], xyz[1], xyz[2]});
      }
    }
    return true;
  }

  void mismatch(const std::string& why) {
    if (mismatched_++ == 0 && detail_.empty()) {
      detail_ = "pair " + std::to_string(pair_) + ": " + why;
    }
  }

  PointCloudOptions options_;
  std::uint64_t pair_ = 0;
  std::uint64_t points_ = 0;
  std::uint64_t measured_ = 0;
  std::uint64_t over_ = 0;
  std::uint64_t mismatched_ = 0;
  double sum_chamfer_ = 0.0;
  double max_chamfer_ = 0.0;
  double max_hausdorff_ = 0.0;
  std::string detail_;
};

// ---- Replays ----

// Counts the bytes held from the wrapped allocator and their high-water mark.
class PeakAllocator final : public Allocator {
 public:
  explicit PeakAllocator(Allocator& wrapped) : wrapped_(wrapped) {}

  void* allocate(std::size_t size, std::size_t alignment) noexcept override {
    void* ptr = wrapped_.allocate(size, alignment);
    if (ptr != nullptr) {
      const std::uint64_t now = live_.fetch_add(size, std::memory_order_relaxed) + size;
      std::uint64_t peak = peak_.load(std::memory_order_relaxed);
      while (now > peak && !peak_.compare_exchange_weak(peak, now, std::memory_order_relaxed)) {
      }
    }
    return ptr;
  }
  void deallocate(void* ptr, std::size_t size, std::size_t alignment) noexcept override {
    live_.fetch_sub(size, std::memory_order_relaxed);
    wrapped_.deallocate(ptr, size, alignment);
  }

  std::uint64_t peak() const noexcept { return peak_.load(std::memory_order_relaxed); }

 private:
  Allocator& wrapped_;
  std::atomic<std::uint64_t> live_{0};
  std::atomic<std::uint64_t> peak_{0};
};

// The services of one replay's engine. They outlive every packet the comparison keeps: pools
// release their blocks through the allocator and count copies into the CopyStats.
struct ReplayHooks {
  explicit ReplayHooks(Allocator& wrapped) : allocator(wrapped) {}

  PeakAllocator allocator;
  CopyStats copies;
};

// Bytes of the blocks that hold kept packets, across every output and replay of a comparison
// (CompareOptions::max_compared_bytes). Outputs of one replay take from it concurrently.
class ByteBudget {
 public:
  explicit ByteBudget(std::uint64_t limit) : limit_(limit) {}

  // False, taking nothing, when `bytes` more would exceed the limit.
  bool take(std::uint64_t bytes) {
    std::uint64_t used = used_.load(std::memory_order_relaxed);
    while (bytes <= limit_ - used) {
      if (used_.compare_exchange_weak(used, used + bytes, std::memory_order_relaxed)) {
        return true;
      }
    }
    return false;
  }
  void give(std::uint64_t bytes) { used_.fetch_sub(bytes, std::memory_order_relaxed); }

 private:
  const std::uint64_t limit_;
  std::atomic<std::uint64_t> used_{0};
};

// Packets kept for packet comparators, per output name. Calls for one output are serialized;
// the map itself is filled before the replay starts. Gives its bytes back to the budget when
// destroyed (the budget outlives it).
struct Kept {
  explicit Kept(ByteBudget& from) : budget(&from) {}
  ~Kept() { budget->give(bytes); }
  Kept(const Kept&) = delete;
  Kept& operator=(const Kept&) = delete;
  Kept(Kept&&) = delete;
  Kept& operator=(Kept&&) = delete;

  ByteBudget* budget;
  std::mutex mutex;
  std::vector<PacketRef> packets;
  // Block bytes of `packets`, taken from the budget.
  std::uint64_t bytes = 0;
  // More than max_compared_packets.
  bool overflow = false;
  // The budget was exhausted: the packets were released and no more are kept.
  bool over_budget = false;
  // Keep nothing: the base's packets of this output are not compared (digest only).
  bool skip = false;
  // A payload could not be copied (larger than the store's largest block).
  Status error;
};
using KeptOutputs = std::map<std::string, std::unique_ptr<Kept>, std::less<>>;

// Copies of kept packets, in a pool of the comparison's own (default allocator, own copy
// counter): holding the replay's buffers instead would pin blocks of bounded pools (the
// reader's restore pool, node pools) across the replays and count them in the replay's
// allocator peak.
class PacketStore {
 public:
  // Block sizes: kSmallestBlock, then kBlockGrowth times the previous one, up to kLargestBlock.
  static constexpr std::size_t kSmallestBlock = 256;
  static constexpr std::size_t kLargestBlock = std::size_t{256} << 20U;
  static constexpr std::size_t kBlockGrowth = 16;

  static Result<PacketStore> create(std::size_t max_packets) {
    BufferPoolOptions options;
    options.name = "replay_comparison";
    const auto blocks = static_cast<std::uint32_t>(
        std::min<std::uint64_t>(std::uint64_t{max_packets} * Packet::kMaxPayloads, 0xFFFFFFFFU));
    for (std::size_t size = kSmallestBlock; size <= kLargestBlock; size *= kBlockGrowth) {
      options.size_classes.push_back({size, blocks, 0});
    }
    PacketStore store;
    options.hooks.copy_stats = store.copies_.get();
    FE_ASSIGN_OR_RETURN(store.pool_, BufferPool::create(std::move(options)));
    return store;
  }

  Result<PacketRef> copy(const Packet& packet) const {
    auto out = std::make_shared<Packet>(packet);
    out->clear_payloads();
    for (std::size_t i = 0; i < packet.payload_count(); ++i) {
      const BufferView& view = packet.payload(i);
      if (!host_accessible(view.memory_domain())) {
        return failed_precondition_error(
            "payload " + std::to_string(i) + " is in " +
            std::string(memory_domain_name(view.memory_domain())) +
            " memory, which the comparison cannot read; compare an output on the host side of a "
            "transfer");
      }
      FE_ASSIGN_OR_RETURN(WritableLease lease, pool_.acquire(view.length()));
      std::memcpy(lease.data(), view.data(), view.length());
      FE_RETURN_IF_ERROR(out->add_payload(BufferView(std::move(lease).publish())));
    }
    return PacketRef(std::move(out));
  }

  // Bytes of the blocks a copy of `packet` takes (a payload larger than the largest block,
  // which copy() refuses, counts its length).
  static std::uint64_t block_bytes(const Packet& packet) {
    std::uint64_t total = 0;
    for (std::size_t i = 0; i < packet.payload_count(); ++i) {
      const std::size_t length = packet.payload(i).length();
      std::size_t block = kSmallestBlock;
      while (block < length && block < kLargestBlock) {
        block *= kBlockGrowth;
      }
      total += std::max(block, length);
    }
    return total;
  }

 private:
  // Outlives the pool's buffers: the pool counts into it (the store outlives every copy).
  std::shared_ptr<CopyStats> copies_ = std::make_shared<CopyStats>();
  BufferPool pool_;
};

std::string revision_name(const GraphRevision& graph) {
  return "graph '" + graph.name() + "' revision " + std::to_string(graph.revision());
}

struct Deadline {
  bool bounded = false;
  Clock::time_point at;

  bool passed() const { return bounded && Clock::now() >= at; }

  // Nanoseconds left (kWaitForever when unbounded, 0 once passed).
  std::int64_t remaining() const {
    if (!bounded) {
      return kWaitForever;
    }
    const auto left =
        std::chrono::duration_cast<std::chrono::nanoseconds>(at - Clock::now()).count();
    return std::max<std::int64_t>(0, left);
  }
};

// A copy of an output packet into `outputs`, within max_compared_packets (`limit`) and the
// byte budget.
void keep_packet(Kept& outputs, const Packet& packet, const PacketStore& store, ByteBudget& budget,
                 std::size_t limit) {
  const std::scoped_lock lock(outputs.mutex);
  if (outputs.over_budget || outputs.skip) {
    return;
  }
  if (outputs.packets.size() >= limit) {
    outputs.overflow = true;
    return;
  }
  const std::uint64_t bytes = PacketStore::block_bytes(packet);
  if (!budget.take(bytes)) {
    // Compared by digest only from now on: what it kept goes back to the budget.
    outputs.over_budget = true;
    outputs.packets.clear();
    budget.give(outputs.bytes);
    outputs.bytes = 0;
    return;
  }
  Result<PacketRef> copy = store.copy(packet);
  if (copy.ok()) {
    outputs.packets.push_back(std::move(copy).value());
    outputs.bytes += bytes;
  } else {
    budget.give(bytes);
    if (outputs.error.ok()) {
      outputs.error = copy.status();
    }
  }
}

Result<RevisionReplay> run_replay(const RecordingReader& reader, const GraphRevision& graph,
                                  const CompareOptions& options, ReplayHooks& hooks,
                                  const PacketStore& store, ByteBudget& budget, KeptOutputs& kept,
                                  const Deadline& deadline) {
  const auto failed = [&graph](const Status& status) {
    return Status(status.code(), "replay of " + revision_name(graph) + ": " + status.message());
  };
  if (deadline.bounded && deadline.remaining() == 0) {
    return Status(StatusCode::DeadlineExceeded,
                  "replay comparison: timed out before " + revision_name(graph));
  }
  EngineOptions engine_options = options.engine;
  engine_options.hooks.allocator = &hooks.allocator;
  engine_options.hooks.copy_stats = &hooks.copies;
  Result<std::unique_ptr<Engine>> engine = Engine::create(std::move(engine_options));
  if (!engine.ok()) {
    return failed(engine.status());
  }
  ReplayOptions replay_options = options.replay;
  replay_options.max_output_packets = 0;
  const std::size_t limit = options.max_compared_packets;
  replay_options.on_output = [&kept, &store, &budget, limit, forward = options.replay.on_output](
                                 std::string_view name, const PacketRef& packet) {
    if (forward) {
      forward(name, packet);
    }
    const auto found = kept.find(name);
    if (found == kept.end()) {
      return;
    }
    keep_packet(*found->second, *packet, store, budget, limit);
  };
  Result<std::unique_ptr<Replay>> session =
      Replay::create(reader, **engine, graph, std::move(replay_options));
  if (!session.ok()) {
    return failed(session.status());
  }
  Status started = (*session)->start();
  if (!started.ok()) {
    return failed(started);
  }
  Result<ReplayResult> result = (*session)->wait(deadline.remaining());
  if (result.status().code() == StatusCode::DeadlineExceeded) {
    (*session)->cancel();
    (void)(*session)->wait();
    return Status(StatusCode::DeadlineExceeded,
                  "replay comparison: timed out during " + revision_name(graph));
  }
  if (!result.ok()) {
    return failed(result.status());
  }
  if (!result->status.ok()) {
    return failed(result->status);
  }
  RevisionReplay out;
  out.graph = graph.name();
  out.revision = graph.revision();
  for (const NodeMetrics& node : result->nodes) {
    out.cost.latency_p50_sum_ns += node.latency.p50_ns;
    out.cost.latency_p99_sum_ns += node.latency.p99_ns;
  }
  out.cost.copies = result->copies.copies;
  out.cost.copied_bytes = result->copies.bytes_copied;
  for (const EdgeMetrics& edge : (*session)->instance().edge_metrics()) {
    out.cost.queue_peak_bytes += edge.peak_bytes;
  }
  out.result = std::move(result).value();
  session->reset();
  engine->reset();
  // After the engine: what it held at the end counts too.
  out.cost.allocator_peak_bytes = hooks.allocator.peak();
  return out;
}

std::int64_t delta(std::uint64_t candidate, std::uint64_t base) {
  return candidate >= base ? static_cast<std::int64_t>(candidate - base)
                           : -static_cast<std::int64_t>(base - candidate);
}

ReplayCostDelta cost_delta(const ReplayCost& candidate, const ReplayCost& base) {
  ReplayCostDelta out;
  out.latency_p50_sum_ns = delta(candidate.latency_p50_sum_ns, base.latency_p50_sum_ns);
  out.latency_p99_sum_ns = delta(candidate.latency_p99_sum_ns, base.latency_p99_sum_ns);
  out.copies = delta(candidate.copies, base.copies);
  out.copied_bytes = delta(candidate.copied_bytes, base.copied_bytes);
  out.allocator_peak_bytes = delta(candidate.allocator_peak_bytes, base.allocator_peak_bytes);
  out.queue_peak_bytes = delta(candidate.queue_peak_bytes, base.queue_peak_bytes);
  return out;
}

// The graph outputs of the replayed revision of `graph`, by name.
Result<std::map<std::string, OutputDescription>> describe_outputs(const RecordingReader& reader,
                                                                  const GraphRevision& graph,
                                                                  const ReplayOptions& options) {
  const NodeFactory unused = [] { return std::unique_ptr<Node>(); };
  Result<ReplayInfo> info = detail::derive_replay_graph(reader.info(), graph, options, unused);
  if (!info.ok()) {
    return Status(info.status().code(),
                  "replay of " + revision_name(graph) + ": " + info.status().message());
  }
  std::map<std::string, OutputDescription> out;
  for (const GraphPortBinding& binding : info->graph.outputs()) {
    OutputDescription& description = out[binding.name];
    description.name = binding.name;
    const GraphNode* node = info->graph.find_node(binding.node);
    if (node == nullptr) {
      continue;
    }
    description.node_type = node->type_id;
    description.determinism = node->descriptor.determinism;
    description.tolerance = node->descriptor.tolerance;
    for (const PortDescriptor& port : node->descriptor.outputs) {
      if (port.id == binding.port) {
        description.data_type = port.data_type;
        description.schema_id = port.schema_id;
        description.schema_version = port.schema_version;
      }
    }
  }
  return out;
}

Status check_compare_options(const CompareOptions& options, std::size_t candidates) {
  if (candidates == 0) {
    return invalid_argument_error("replay comparison: no candidate revision");
  }
  if (options.replay.time_mode == ReplayTimeMode::RemapToNow) {
    return invalid_argument_error(
        "replay comparison: RemapToNow gives each replay other event times; use "
        "DeterministicStep, OriginalEventTime or VirtualClock");
  }
  // Nothing in a comparison stops a loop or resumes a paused replay: either would only end at
  // the deadline, without a result.
  if (options.replay.loops == 0) {
    return invalid_argument_error(
        "replay comparison: loops 0 (until stopped) never completes; give a number of passes");
  }
  if (options.replay.start_paused) {
    return invalid_argument_error(
        "replay comparison: start_paused never completes (nothing resumes the replays)");
  }
  if (options.max_compared_packets == 0) {
    return invalid_argument_error("replay comparison: max_compared_packets must be at least 1");
  }
  if (options.max_compared_bytes == 0) {
    return invalid_argument_error("replay comparison: max_compared_bytes must be at least 1");
  }
  if (options.timeout_ns < 0 && options.timeout_ns != kWaitForever) {
    return invalid_argument_error("replay comparison: timeout_ns must be >= 0 or kWaitForever");
  }
  return detail::check_comparator_rules(options.comparators, "replay comparison");
}

// One output of one candidate: its comparator (null when only one side has it).
struct Planned {
  std::string name;
  bool in_base = false;
  bool in_candidate = false;
  std::unique_ptr<OutputComparator> comparator;
  ComparatorSource source = ComparatorSource::Default;
  // The declaration that picked the comparator (source Declared).
  std::string declared_by;
  Determinism determinism = Determinism::Deterministic;
  ComparisonTolerance tolerance;
};

// The comparator for a node type's declaration; exact for Deterministic.
ComparatorFactory declared_comparator(const OutputDescription& declared) {
  switch (declared.determinism) {
    case Determinism::Deterministic:
      return exact_comparator();
    case Determinism::OrderOnly:
      return unordered_comparator();
    case Determinism::Numeric: {
      FloatToleranceOptions options;
      options.abs_tolerance = declared.tolerance.abs;
      options.rel_tolerance = declared.tolerance.rel;
      return float_tolerance_comparator(options);
    }
    case Determinism::Arbitrary:
      return header_only_comparator();
  }
  return exact_comparator();
}

// The i-th base packet with the i-th candidate packet.
// False once the deadline passed (the pairing is incomplete).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): base, then candidate.
bool pair_by_order(OutputComparator& comparator, const std::vector<PacketRef>& base,
                   const std::vector<PacketRef>& candidate, const Deadline& deadline,
                   OutputPairing& pairing) {
  const std::size_t paired = std::min(base.size(), candidate.size());
  for (std::size_t i = 0; i < paired; ++i) {
    if (deadline.passed()) {
      return false;
    }
    comparator.compare(*base[i], *candidate[i]);
  }
  pairing.pairs = paired;
  pairing.unpaired_base = base.size() - paired;
  pairing.unpaired_candidate = candidate.size() - paired;
  return true;
}

// The k-th base packet of a (stream key, frame) with the k-th candidate packet of it.
// False once the deadline passed (the pairing is incomplete).
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): base, then candidate.
bool pair_by_frame(OutputComparator& comparator, const std::vector<PacketRef>& base,
                   const std::vector<PacketRef>& candidate, const Deadline& deadline,
                   OutputPairing& pairing) {
  using Key = std::pair<std::uint64_t, std::uint64_t>;
  std::map<Key, std::deque<const Packet*>> waiting;
  for (const PacketRef& packet : candidate) {
    waiting[{packet->header().stream_key, packet->header().sequence}].push_back(packet.get());
  }
  for (const PacketRef& packet : base) {
    if (deadline.passed()) {
      return false;
    }
    const auto found = waiting.find({packet->header().stream_key, packet->header().sequence});
    if (found == waiting.end() || found->second.empty()) {
      ++pairing.unpaired_base;
      continue;
    }
    comparator.compare(*packet, *found->second.front());
    found->second.pop_front();
    ++pairing.pairs;
  }
  for (const auto& [key, rest] : waiting) {
    pairing.unpaired_candidate += rest.size();
  }
  return true;
}

// The comparator of an output both sides have, begun: a rule's, else the one the base's node
// type declares, else the candidate's, else the exact one (see the header comment).
Status choose_comparator(const OutputDescription& base, const OutputDescription& candidate,
                         const CompareOptions& options, Planned& planned) {
  const ComparatorRule* rule = detail::find_comparator_rule(options.comparators, base);
  const OutputDescription* declared = nullptr;
  if (rule != nullptr) {
    planned.source = ComparatorSource::Rule;
    planned.comparator = rule->factory();
  } else {
    for (const OutputDescription* side : {&base, &candidate}) {
      if (declared == nullptr && side->determinism != Determinism::Deterministic) {
        declared = side;
      }
    }
    if (declared != nullptr) {
      planned.source = ComparatorSource::Declared;
      planned.declared_by = declared->node_type;
      planned.determinism = declared->determinism;
      planned.tolerance = declared->tolerance;
      planned.comparator = declared_comparator(*declared)();
    } else {
      planned.comparator = exact_comparator()();
    }
  }
  if (planned.comparator == nullptr) {
    return invalid_argument_error("the comparator factory for output '" + planned.name +
                                  "' returned nothing");
  }
  Status begun = planned.comparator->begin(base, candidate);
  if (!begun.ok() && declared != nullptr) {
    return {begun.code(), "node type '" + declared->node_type + "' declares " +
                              std::string(determinism_name(declared->determinism)) +
                              " output: " + begun.message()};
  }
  return begun;
}

// The comparators of a candidate's outputs (every output of either side, by name), begun.
Result<std::vector<Planned>> plan_outputs(const std::map<std::string, OutputDescription>& base,
                                          const std::map<std::string, OutputDescription>& candidate,
                                          const CompareOptions& options) {
  std::set<std::string> names;
  for (const auto& [name, description] : base) {
    names.insert(name);
  }
  for (const auto& [name, description] : candidate) {
    names.insert(name);
  }
  std::vector<Planned> out;
  for (const std::string& name : names) {
    Planned planned;
    planned.name = name;
    const auto in_base = base.find(name);
    const auto in_candidate = candidate.find(name);
    planned.in_base = in_base != base.end();
    planned.in_candidate = in_candidate != candidate.end();
    if (planned.in_base && planned.in_candidate) {
      FE_RETURN_IF_ERROR(
          choose_comparator(in_base->second, in_candidate->second, options, planned));
    }
    out.push_back(std::move(planned));
  }
  return out;
}

// Kept packets of one output that cannot be compared: why (empty = they can).
std::string not_comparable(const Kept& base, const Kept& candidate, const CompareOptions& options) {
  for (const Kept* side : {&base, &candidate}) {
    if (!side->error.ok()) {
      return "packets not kept: " + side->error.message();
    }
  }
  if (base.overflow || candidate.overflow) {
    return "more than " + std::to_string(options.max_compared_packets) +
           " packets (max_compared_packets): compared by digest only";
  }
  if (base.over_budget || candidate.over_budget) {
    return "kept packets would exceed " + std::to_string(options.max_compared_bytes) +
           " bytes (max_compared_bytes): compared by digest only";
  }
  return {};
}

// Pairs the kept packets of one output and runs the comparator over them; DeadlineExceeded
// once the deadline passed.
Result<OutputDiff> compare_output(Planned& planned, const ReplayOutput* base,
                                  const ReplayOutput* candidate, const Kept* base_kept,
                                  const Kept* candidate_kept, const CompareOptions& options,
                                  const Deadline& deadline) {
  OutputDiff diff;
  diff.name = planned.name;
  diff.in_base = planned.in_base;
  diff.in_candidate = planned.in_candidate;
  diff.source = planned.source;
  diff.declared_by = planned.declared_by;
  diff.determinism = planned.determinism;
  diff.tolerance = planned.tolerance;
  diff.pairing.base = base != nullptr ? base->digest : PacketDigest{};
  diff.pairing.candidate = candidate != nullptr ? candidate->digest : PacketDigest{};
  if (planned.comparator == nullptr) {
    diff.comparator = "missing";
    diff.detail = std::string("only in the ") + (planned.in_base ? "base" : "candidate");
    diff.pairing.unpaired_base = diff.pairing.base.packets;
    diff.pairing.unpaired_candidate = diff.pairing.candidate.packets;
    return diff;
  }
  OutputComparator& comparator = *planned.comparator;
  diff.comparator = std::string(comparator.name());
  const std::uint64_t nb = diff.pairing.base.packets;
  const std::uint64_t nc = diff.pairing.candidate.packets;
  const std::string skipped = comparator.needs_packets()
                                  ? not_comparable(*base_kept, *candidate_kept, options)
                                  : std::string();
  if (!comparator.needs_packets() || !skipped.empty()) {
    const std::uint64_t paired = std::min(nb, nc);
    diff.pairing.unpaired_base = nb - paired;
    diff.pairing.unpaired_candidate = nc - paired;
  }
  if (!skipped.empty()) {
    // Equal digests still mean equal outputs.
    diff.pass = diff.pairing.base == diff.pairing.candidate;
    diff.detail = skipped;
    return diff;
  }
  if (comparator.needs_packets()) {
    t_compare_deadline = deadline.bounded ? deadline.at : Clock::time_point::max();
    const bool finished = options.pairing == PacketPairing::Order
                              ? pair_by_order(comparator, base_kept->packets,
                                              candidate_kept->packets, deadline, diff.pairing)
                              : pair_by_frame(comparator, base_kept->packets,
                                              candidate_kept->packets, deadline, diff.pairing);
    t_compare_deadline = Clock::time_point::max();
    if (!finished || deadline.passed()) {
      return Status(StatusCode::DeadlineExceeded,
                    "replay comparison: timed out comparing output '" + planned.name + "'");
    }
  }
  ComparatorVerdict verdict = comparator.finish(diff.pairing);
  diff.metrics = std::move(verdict.metrics);
  const bool unpaired = diff.pairing.unpaired_base != 0 || diff.pairing.unpaired_candidate != 0;
  diff.pass = verdict.pass && !unpaired;
  diff.detail = std::move(verdict.detail);
  if (unpaired && diff.detail.empty()) {
    diff.detail = std::to_string(diff.pairing.unpaired_base) + " base and " +
                  std::to_string(diff.pairing.unpaired_candidate) +
                  " candidate packets without a partner";
  }
  return diff;
}

// The outputs whose comparator needs packets.
std::set<std::string> packet_outputs(const std::vector<Planned>& plans) {
  std::set<std::string> out;
  for (const Planned& planned : plans) {
    if (planned.comparator != nullptr && planned.comparator->needs_packets()) {
      out.insert(planned.name);
    }
  }
  return out;
}

KeptOutputs keep_outputs(const std::set<std::string>& names, ByteBudget& budget) {
  KeptOutputs out;
  for (const std::string& name : names) {
    out.emplace(name, std::make_unique<Kept>(budget));
  }
  return out;
}

const Kept* kept_of(const KeptOutputs& kept, const std::string& name) {
  const auto found = kept.find(name);
  return found != kept.end() ? found->second.get() : nullptr;
}

// Outputs the base could not keep are compared by digest: the candidate keeps none of their
// packets, which would only take budget from its other outputs.
void skip_uncompared(KeptOutputs& candidate, const KeptOutputs& base) {
  for (auto& [name, kept] : candidate) {
    const Kept* base_side = kept_of(base, name);
    kept->skip = base_side != nullptr &&
                 (base_side->over_budget || base_side->overflow || !base_side->error.ok());
  }
}

// Every output of `candidate` (replayed already) against the base's; its pass and delta.
Status compare_outputs(std::vector<Planned>& plans, const RevisionReplay& base,
                       const KeptOutputs& base_kept, const KeptOutputs& candidate_kept,
                       const CompareOptions& options, const Deadline& deadline,
                       CandidateComparison& candidate) {
  candidate.pass = true;
  for (Planned& planned : plans) {
    FE_ASSIGN_OR_RETURN(OutputDiff diff,
                        compare_output(planned, base.result.output(planned.name),
                                       candidate.replay.result.output(planned.name),
                                       kept_of(base_kept, planned.name),
                                       kept_of(candidate_kept, planned.name), options, deadline));
    candidate.pass = candidate.pass && diff.pass;
    candidate.outputs.push_back(std::move(diff));
  }
  candidate.delta = cost_delta(candidate.replay.cost, base.cost);
  return {};
}

}  // namespace

namespace detail {

const ComparatorRule* find_comparator_rule(const std::vector<ComparatorRule>& rules,
                                           const OutputDescription& output) {
  for (const ComparatorRule& rule : rules) {
    if (!rule.output.empty() && rule.output == output.name) {
      return &rule;
    }
  }
  for (const ComparatorRule& rule : rules) {
    if (rule.schema_id != 0 && rule.schema_id == output.schema_id) {
      return &rule;
    }
  }
  for (const ComparatorRule& rule : rules) {
    if (!rule.data_type.empty() && rule.data_type == output.data_type) {
      return &rule;
    }
  }
  return nullptr;
}

Status check_comparator_rules(const std::vector<ComparatorRule>& rules, std::string_view what) {
  for (const ComparatorRule& rule : rules) {
    const int keys = static_cast<int>(!rule.output.empty()) +
                     static_cast<int>(rule.schema_id != 0) +
                     static_cast<int>(!rule.data_type.empty());
    if (keys != 1) {
      return invalid_argument_error(std::string(what) +
                                    ": a comparator rule names exactly one of an output, a schema "
                                    "ID and a data type");
    }
    if (!rule.factory) {
      return invalid_argument_error(std::string(what) + ": a comparator rule has no factory");
    }
  }
  return {};
}

}  // namespace detail

ComparatorRule ComparatorRule::for_output(std::string name, ComparatorFactory factory) {
  ComparatorRule rule;
  rule.output = std::move(name);
  rule.factory = std::move(factory);
  return rule;
}

ComparatorRule ComparatorRule::for_schema(std::uint32_t schema_id, ComparatorFactory factory) {
  ComparatorRule rule;
  rule.schema_id = schema_id;
  rule.factory = std::move(factory);
  return rule;
}

ComparatorRule ComparatorRule::for_data_type(std::string data_type, ComparatorFactory factory) {
  ComparatorRule rule;
  rule.data_type = std::move(data_type);
  rule.factory = std::move(factory);
  return rule;
}

ComparatorFactory unordered_comparator() {
  return [] { return std::make_unique<UnorderedComparator>(); };
}

ComparatorFactory header_only_comparator() {
  return [] { return std::make_unique<HeaderOnlyComparator>(); };
}

std::string_view comparator_source_name(ComparatorSource source) noexcept {
  switch (source) {
    case ComparatorSource::Default:
      return "default";
    case ComparatorSource::Rule:
      return "rule";
    case ComparatorSource::Declared:
      return "declared";
  }
  return "unknown";
}

ComparatorFactory exact_comparator() {
  return [] { return std::unique_ptr<OutputComparator>(new ExactComparator()); };
}

ComparatorFactory float_tolerance_comparator(FloatToleranceOptions options) {
  return [options] { return std::unique_ptr<OutputComparator>(new FloatComparator(options)); };
}

ComparatorFactory point_cloud_comparator(PointCloudOptions options) {
  return [options] { return std::unique_ptr<OutputComparator>(new PointCloudComparator(options)); };
}

std::string_view packet_pairing_name(PacketPairing pairing) noexcept {
  switch (pairing) {
    case PacketPairing::Order:
      return "Order";
    case PacketPairing::StreamFrame:
      return "StreamFrame";
  }
  return "Unknown";
}

Result<RevisionComparison> compare_revisions(const RecordingReader& reader,
                                             const GraphRevision& base,
                                             const std::vector<GraphRevision>& candidates,
                                             const CompareOptions& options) {
  FE_RETURN_IF_ERROR(check_compare_options(options, candidates.size()));
  Deadline deadline;
  const Clock::time_point now = Clock::now();
  if (options.timeout_ns != kWaitForever &&
      std::chrono::nanoseconds(options.timeout_ns) < Clock::time_point::max() - now) {
    deadline.bounded = true;
    deadline.at = now + std::chrono::nanoseconds(options.timeout_ns);
  }

  // Comparators per candidate and output, checked against both port types before any replay.
  FE_ASSIGN_OR_RETURN(const auto base_outputs, describe_outputs(reader, base, options.replay));
  std::vector<std::vector<Planned>> plans(candidates.size());
  std::set<std::string> base_keep;
  for (std::size_t c = 0; c < candidates.size(); ++c) {
    FE_ASSIGN_OR_RETURN(const auto outputs,
                        describe_outputs(reader, candidates[c], options.replay));
    Result<std::vector<Planned>> planned = plan_outputs(base_outputs, outputs, options);
    if (!planned.ok()) {
      return Status(planned.status().code(), "candidate " + std::to_string(c + 1) + " (" +
                                                 revision_name(candidates[c]) +
                                                 "): " + planned.status().message());
    }
    plans[c] = std::move(planned).value();
    const std::set<std::string> keep = packet_outputs(plans[c]);
    base_keep.insert(keep.begin(), keep.end());
  }

  // Declared first: every kept packet is released before the store and the hooks.
  FE_ASSIGN_OR_RETURN(const PacketStore store, PacketStore::create(options.max_compared_packets));
  ByteBudget budget(options.max_compared_bytes);
  std::vector<std::unique_ptr<ReplayHooks>> hooks;
  Allocator& wrapped = options.engine.hooks.allocator_or_default();
  for (std::size_t i = 0; i <= candidates.size(); ++i) {
    hooks.push_back(std::make_unique<ReplayHooks>(wrapped));
  }
  KeptOutputs base_kept = keep_outputs(base_keep, budget);
  RevisionComparison comparison;
  FE_ASSIGN_OR_RETURN(comparison.base, run_replay(reader, base, options, *hooks[0], store, budget,
                                                  base_kept, deadline));
  comparison.pass = true;
  for (std::size_t c = 0; c < candidates.size(); ++c) {
    KeptOutputs candidate_kept = keep_outputs(packet_outputs(plans[c]), budget);
    skip_uncompared(candidate_kept, base_kept);
    CandidateComparison candidate;
    FE_ASSIGN_OR_RETURN(candidate.replay, run_replay(reader, candidates[c], options, *hooks[c + 1],
                                                     store, budget, candidate_kept, deadline));
    FE_RETURN_IF_ERROR(compare_outputs(plans[c], comparison.base, base_kept, candidate_kept,
                                       options, deadline, candidate));
    comparison.pass = comparison.pass && candidate.pass;
    comparison.candidates.push_back(std::move(candidate));
  }
  return comparison;
}

Result<ReplayComparison> compare_replays(const RecordingReader& reader, const GraphRevision& base,
                                         const GraphRevision& candidate,
                                         const ReplayOptions& options, EngineOptions engine) {
  CompareOptions compare;
  compare.replay = options;
  compare.engine = std::move(engine);
  FE_ASSIGN_OR_RETURN(RevisionComparison revisions,
                      compare_revisions(reader, base, {candidate}, compare));
  CandidateComparison& only = revisions.candidates.front();
  ReplayComparison out;
  out.equal = revisions.pass;
  for (const OutputDiff& diff : only.outputs) {
    OutputComparison entry;
    entry.name = diff.name;
    entry.in_base = diff.in_base;
    entry.in_candidate = diff.in_candidate;
    entry.base = diff.pairing.base;
    entry.candidate = diff.pairing.candidate;
    entry.equal = diff.pass;
    out.outputs.push_back(std::move(entry));
  }
  out.base = std::move(revisions.base.result);
  out.candidate = std::move(only.replay.result);
  return out;
}

}  // namespace fe::recording
