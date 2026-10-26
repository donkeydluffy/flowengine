// Version comparison over N graph revisions (flowengine/recording/compare.h): output
// comparators (exact digest, float tolerance, point cloud), packet pairing, memory peaks and
// cost deltas, declared non-determinism (NFR-DET-002) and the grid nearest-neighbour search
// against brute force.
#include "flowengine/recording/compare.h"

#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <limits>
#include <memory>
#include <optional>
#include <random>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/engine.h"
#include "flowengine/graph.h"
#include "flowengine/node.h"
#include "flowengine/node_registry.h"
#include "flowengine/packet.h"
#include "flowengine/recording/reader.h"
#include "flowengine/recording/replay.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "recording/point_distance.h"
#include "replay_support.h"

namespace {

namespace rec = fe::recording;

constexpr std::size_t kValues = 48;  // floats per packet: 16 xyz points

fe::BufferPool hooks_pool(const fe::LifecycleContext& ctx) {
  fe::BufferPoolOptions options;
  options.name = "compare_test";
  options.size_classes.push_back({kValues * sizeof(double), 64, 0});
  options.hooks = ctx.hooks();
  fe::Result<fe::BufferPool> pool = fe::BufferPool::create(std::move(options));
  REQUIRE(pool.ok());
  return std::move(pool).value();
}

fe::BufferHandle floats_buffer(const fe::BufferPool& pool, const std::vector<float>& values) {
  fe::Result<fe::WritableLease> lease = pool.acquire(values.size() * sizeof(float));
  REQUIRE(lease.ok());
  std::memcpy(lease->data(), values.data(), values.size() * sizeof(float));
  return std::move(lease).value().publish();
}

std::vector<float> floats_of(const fe::BufferView& view) {
  std::vector<float> values(view.length() / sizeof(float));
  std::memcpy(values.data(), view.data(), values.size() * sizeof(float));
  return values;
}

// "v.gen": param "count" packets (default 8) of kValues floats; packet i holds
// (i, 0, 0), (i, 1, 0), ... as xyz triples (points one unit apart), sequence i.
class FloatGen final : public fe::Node {
 public:
  fe::Status configure(const fe::NodeConfig& config) override {
    const std::int64_t* count = config.params.get<std::int64_t>("count");
    count_ = count != nullptr ? *count : 8;
    return {};
  }
  fe::Status prepare(fe::LifecycleContext& ctx) override {
    pool_ = hooks_pool(ctx);
    return {};
  }
  fe::Status start(fe::LifecycleContext& /*ctx*/) override {
    next_ = 0;
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    if (next_ >= count_) {
      ctx.source_done();
      return {};
    }
    const std::int64_t i = next_++;
    std::vector<float> values(kValues);
    for (std::size_t p = 0; p < kValues / 3; ++p) {
      values[3 * p] = static_cast<float>(i);
      values[(3 * p) + 1] = static_cast<float>(p);
      values[(3 * p) + 2] = 0.0F;
    }
    fe::Packet packet;
    packet.header().sequence = static_cast<std::uint64_t>(i);
    packet.header().event_time_ns = 1000 + (100 * i);
    FE_RETURN_IF_ERROR(packet.add_payload(fe::BufferView(floats_buffer(pool_, values))));
    return ctx.emit(0, std::move(packet));
  }

 private:
  std::int64_t count_ = 8;
  std::int64_t next_ = 0;
  fe::BufferPool pool_;
};

// "v.perturb": adds param "add" (double, default 0) to every value with an x coordinate
// (index % 3 == 0) and drops every param "drop_every"-th packet (0 = none), into a buffer of
// its own pool (RuntimeHooks::allocator). With param "swap" != 0 it emits each pair of packets
// in the other order (an even number of packets).
class Perturb final : public fe::Node {
 public:
  fe::Status configure(const fe::NodeConfig& config) override {
    const double* add = config.params.get<double>("add");
    add_ = add != nullptr ? *add : 0.0;
    const std::int64_t* drop = config.params.get<std::int64_t>("drop_every");
    drop_every_ = drop != nullptr ? *drop : 0;
    const std::int64_t* swap = config.params.get<std::int64_t>("swap");
    swap_ = swap != nullptr && *swap != 0;
    return {};
  }
  fe::Status prepare(fe::LifecycleContext& ctx) override {
    pool_ = hooks_pool(ctx);
    return {};
  }
  fe::Status process(fe::ProcessContext& ctx) override {
    const fe::Packet* in = ctx.input(0);
    ++seen_;
    if (drop_every_ > 0 && seen_ % drop_every_ == 0) {
      return {};
    }
    fe::Packet out;
    out.header() = in->header();
    std::vector<float> values = floats_of(in->payload(0));
    for (std::size_t v = 0; v < values.size(); v += 3) {
      values[v] = static_cast<float>(static_cast<double>(values[v]) + add_);
    }
    FE_RETURN_IF_ERROR(out.add_payload(fe::BufferView(floats_buffer(pool_, values))));
    if (swap_ && !held_.has_value()) {
      held_ = std::move(out);
      return {};
    }
    FE_RETURN_IF_ERROR(ctx.emit(0, std::move(out)));
    if (held_.has_value()) {
      fe::Packet later = std::move(*held_);
      held_.reset();
      return ctx.emit(0, std::move(later));
    }
    return {};
  }

 private:
  double add_ = 0.0;
  bool swap_ = false;
  std::optional<fe::Packet> held_;
  std::int64_t drop_every_ = 0;
  std::int64_t seen_ = 0;
  fe::BufferPool pool_;
};

fe::NodeDescriptor typed(std::string type_id, bool input, const std::string& data_type) {
  fe::NodeDescriptor descriptor = fe_test::describe(std::move(type_id), {}, {});
  if (input) {
    descriptor.inputs.push_back(fe::PortDescriptor::of("in", data_type));
  }
  descriptor.outputs.push_back(fe::PortDescriptor::of("out", data_type));
  return descriptor;
}

struct Revision {
  double add = 0.0;
  std::int64_t drop_every = 0;
  bool swap = false;
};

// What the "perturb" node type declares about its outputs.
struct Declaration {
  fe::Determinism determinism = fe::Determinism::Deterministic;
  fe::ComparisonTolerance tolerance;
};

// gen -> perturb -> output "out", of `data_type`.
fe::GraphRevision vector_graph(const fe::NodeRegistry& registry, const std::string& type_suffix,
                               Revision revision = {}) {
  fe::NodeOptions perturb;
  REQUIRE(perturb.params.set_double("add", revision.add).ok());
  REQUIRE(perturb.params.set_int("drop_every", revision.drop_every).ok());
  REQUIRE(perturb.params.set_int("swap", revision.swap ? 1 : 0).ok());
  fe::GraphBuilder builder("vec", registry);
  builder.add_node("gen", "v.gen" + type_suffix)
      .add_node("perturb", "v.perturb" + type_suffix, perturb)
      .connect({"gen", "out"}, {"perturb", "in"})
      .add_output("out", {"perturb", "out"});
  return fe_test::build(builder);
}

void register_vector_types(fe::NodeRegistry& registry, const Declaration& declared) {
  for (const auto& [suffix, data_type] :
       {std::pair<std::string, std::string>{"", std::string(rec::kFloat32ArrayType)},
        {".cloud", std::string(rec::kPointsXyzF32Type)},
        {".raw", "test.raw"}}) {
    fe_test::register_type<FloatGen>(registry, typed("v.gen" + suffix, false, data_type));
    fe::NodeDescriptor perturb = typed("v.perturb" + suffix, true, data_type);
    perturb.determinism = declared.determinism;
    perturb.tolerance = declared.tolerance;
    fe_test::register_type<Perturb>(registry, std::move(perturb));
  }
}

// A recording of the base revision of the "vec" graph with outputs of `suffix`'s data type.
struct VectorFixture {
  explicit VectorFixture(std::string type_suffix = "", const Declaration& declared = {})
      : suffix(std::move(type_suffix)) {
    register_vector_types(registry, declared);
    const fe::GraphRevision graph = vector_graph(registry, suffix);
    fe_test::record_line(graph, dir.path() + "/rec", clock);
    reader = fe_test::open_recording(dir.path() + "/rec");
  }

  fe::GraphRevision revision(Revision changes = {}) const {
    return vector_graph(registry, suffix, changes);
  }

  rec::RevisionComparison compare(const std::vector<fe::GraphRevision>& candidates,
                                  rec::CompareOptions options = {}) const {
    options.replay.time_mode = rec::ReplayTimeMode::DeterministicStep;
    fe::Result<rec::RevisionComparison> result =
        rec::compare_revisions(*reader, revision(), candidates, options);
    INFO(result.status().to_string());
    REQUIRE(result.ok());
    return std::move(result).value();
  }

  std::string suffix;
  fe::NodeRegistry registry;
  fe_test::ScratchDir dir;
  fe_test::FakeClock clock;
  std::unique_ptr<rec::RecordingReader> reader;
};

double metric(const rec::OutputDiff& diff, const std::string& name) {
  for (const rec::ComparisonMetric& entry : diff.metrics) {
    if (entry.name == name) {
      return entry.value;
    }
  }
  FAIL("no metric " << name);
  return 0.0;
}

}  // namespace

TEST_CASE("three revisions: identical, within and beyond the float tolerance") {
  const VectorFixture f;
  const std::vector<fe::GraphRevision> candidates = {f.revision(), f.revision({1e-4, 0}),
                                                     f.revision({0.5, 0})};

  // Default: exact digests. Only the identical revision passes.
  const rec::RevisionComparison exact = f.compare(candidates);
  REQUIRE(exact.candidates.size() == 3);
  CHECK_FALSE(exact.pass);
  CHECK(exact.candidates[0].pass);
  CHECK_FALSE(exact.candidates[1].pass);
  CHECK_FALSE(exact.candidates[2].pass);
  for (const rec::CandidateComparison& candidate : exact.candidates) {
    REQUIRE(candidate.outputs.size() == 1);
    CHECK(candidate.outputs[0].comparator == "exact");
    CHECK(candidate.outputs[0].pairing.base.packets == 8);
    CHECK(candidate.outputs[0].pairing.candidate.packets == 8);
  }
  CHECK(exact.candidates[1].outputs[0].detail == "digests differ");

  // Float tolerance 1e-3 on "out": the small perturbation passes, the large one fails.
  rec::CompareOptions options;
  rec::FloatToleranceOptions tolerance;
  tolerance.abs_tolerance = 1e-3;
  options.comparators.push_back(
      rec::ComparatorRule::for_output("out", rec::float_tolerance_comparator(tolerance)));
  const rec::RevisionComparison within = f.compare(candidates, options);
  CHECK_FALSE(within.pass);
  CHECK(within.candidates[0].pass);
  CHECK(within.candidates[1].pass);
  CHECK_FALSE(within.candidates[2].pass);
  const rec::OutputDiff& small = within.candidates[1].outputs[0];
  CHECK(small.comparator == "float");
  CHECK(small.pairing.pairs == 8);
  CHECK(metric(small, "elements") == 8 * kValues);
  CHECK(metric(small, "over_tolerance") == 0);
  CHECK(metric(small, "max_abs_error") > 0.0);
  CHECK(metric(small, "max_abs_error") < 2e-4);
  const rec::OutputDiff& large = within.candidates[2].outputs[0];
  CHECK(metric(large, "over_tolerance") == 8 * (kValues / 3));
  CHECK(metric(large, "max_abs_error") == doctest::Approx(0.5).epsilon(1e-6));
  CHECK(large.detail.find("outside the tolerance") != std::string::npos);
  CHECK(metric(within.candidates[0].outputs[0], "max_abs_error") == 0.0);

  // A relative tolerance alone: x values up to 7, so 0.5 is beyond 1% but 1e-4 within.
  rec::CompareOptions relative;
  rec::FloatToleranceOptions rel;
  rel.rel_tolerance = 0.01;
  relative.comparators.push_back(rec::ComparatorRule::for_data_type(
      std::string(rec::kFloat32ArrayType), rec::float_tolerance_comparator(rel)));
  const rec::RevisionComparison by_type = f.compare(candidates, relative);
  CHECK(by_type.candidates[0].pass);
  CHECK(by_type.candidates[2].outputs[0].comparator == "float");
  CHECK_FALSE(by_type.candidates[2].pass);
}

TEST_CASE("a node's declared tolerance applies to its outputs when no rule names them") {
  const std::vector<Revision> revisions = {{}, {1e-4, 0}, {0.5, 0}};

  // Declared numeric with an absolute tolerance of 1e-3: the small perturbation is within it,
  // the large one is not.
  const VectorFixture numeric("", {fe::Determinism::Numeric, {1e-3, 0.0}});
  const rec::RevisionComparison within =
      numeric.compare({numeric.revision(revisions[0]), numeric.revision(revisions[1]),
                       numeric.revision(revisions[2])});
  CHECK(within.candidates[0].pass);
  CHECK(within.candidates[1].pass);
  CHECK_FALSE(within.candidates[2].pass);
  CHECK_FALSE(within.pass);
  const rec::OutputDiff& small = within.candidates[1].outputs[0];
  CHECK(small.comparator == "float");
  CHECK(small.source == rec::ComparatorSource::Declared);
  CHECK(rec::comparator_source_name(small.source) == "declared");
  CHECK(small.declared_by == "v.perturb");
  CHECK(small.determinism == fe::Determinism::Numeric);
  CHECK(small.tolerance.abs == 1e-3);
  CHECK(small.tolerance.rel == 0.0);
  CHECK(small.pairing.pairs == 8);
  CHECK(metric(small, "over_tolerance") == 0);
  CHECK(metric(small, "max_abs_error") > 0.0);
  const rec::OutputDiff& large = within.candidates[2].outputs[0];
  CHECK(large.source == rec::ComparatorSource::Declared);
  CHECK(metric(large, "over_tolerance") == 8 * (kValues / 3));
  CHECK(large.detail.find("outside the tolerance") != std::string::npos);

  // The same revisions of a deterministic node: exact digests, nothing declared.
  const VectorFixture exact;
  const rec::RevisionComparison strict =
      exact.compare({exact.revision(revisions[0]), exact.revision(revisions[1])});
  CHECK(strict.candidates[0].pass);
  CHECK_FALSE(strict.candidates[1].pass);
  const rec::OutputDiff& undeclared = strict.candidates[1].outputs[0];
  CHECK(undeclared.comparator == "exact");
  CHECK(undeclared.source == rec::ComparatorSource::Default);
  CHECK(undeclared.declared_by.empty());
  CHECK(undeclared.determinism == fe::Determinism::Deterministic);
  CHECK(undeclared.tolerance.abs == 0.0);
}

TEST_CASE("an explicit comparator rule overrides the declared tolerance") {
  const VectorFixture f("", {fe::Determinism::Numeric, {1e-3, 0.0}});
  const std::vector<fe::GraphRevision> candidates = {f.revision({1e-4, 0}), f.revision({0.5, 0})};

  // A wider rule lets the large perturbation pass; the report names the rule, not the node.
  rec::CompareOptions wide;
  rec::FloatToleranceOptions tolerance;
  tolerance.abs_tolerance = 1.0;
  wide.comparators.push_back(
      rec::ComparatorRule::for_output("out", rec::float_tolerance_comparator(tolerance)));
  const rec::RevisionComparison wider = f.compare(candidates, wide);
  CHECK(wider.pass);
  for (const rec::CandidateComparison& candidate : wider.candidates) {
    CHECK(candidate.outputs[0].source == rec::ComparatorSource::Rule);
    CHECK(candidate.outputs[0].declared_by.empty());
    CHECK(candidate.outputs[0].tolerance.abs == 0.0);
  }

  // An exact rule makes the small perturbation differ although the node tolerates it.
  rec::CompareOptions strict;
  strict.comparators.push_back(rec::ComparatorRule::for_output("out", rec::exact_comparator()));
  const rec::RevisionComparison exact = f.compare(candidates, strict);
  CHECK_FALSE(exact.candidates[0].pass);
  CHECK(exact.candidates[0].outputs[0].comparator == "exact");
  CHECK(exact.candidates[0].outputs[0].source == rec::ComparatorSource::Rule);

  // Rules by data type win too.
  rec::CompareOptions by_type;
  by_type.comparators.push_back(rec::ComparatorRule::for_data_type(
      std::string(rec::kFloat32ArrayType), rec::exact_comparator()));
  CHECK_FALSE(f.compare(candidates, by_type).candidates[0].pass);

  // A rule for another output leaves the declaration in force.
  rec::CompareOptions other;
  other.comparators.push_back(
      rec::ComparatorRule::for_output("elsewhere", rec::exact_comparator()));
  const rec::RevisionComparison declared = f.compare(candidates, other);
  CHECK(declared.candidates[0].pass);
  CHECK(declared.candidates[0].outputs[0].source == rec::ComparatorSource::Declared);
}

TEST_CASE("an order-only node's outputs compare as a set") {
  const VectorFixture f("", {fe::Determinism::OrderOnly, {}});
  const rec::RevisionComparison swapped = f.compare(
      {f.revision({0.0, 0, true}), f.revision({1e-4, 0, true}), f.revision({0.0, 4, false})});
  const rec::OutputDiff& same = swapped.candidates[0].outputs[0];
  CHECK(same.comparator == "unordered");
  CHECK(same.source == rec::ComparatorSource::Declared);
  CHECK(same.determinism == fe::Determinism::OrderOnly);
  CHECK(same.pass);
  CHECK(same.pairing.pairs == 8);
  CHECK(metric(same, "packets") == 8);
  CHECK(metric(same, "unmatched") == 0);

  // Another packet content is not another order.
  const rec::OutputDiff& changed = swapped.candidates[1].outputs[0];
  CHECK_FALSE(changed.pass);
  CHECK(metric(changed, "unmatched") == 16);
  CHECK(changed.detail.find("not the same set") != std::string::npos);
  // Missing packets are unpaired, whatever the comparator says.
  const rec::OutputDiff& dropped = swapped.candidates[2].outputs[0];
  CHECK_FALSE(dropped.pass);
  CHECK(dropped.pairing.unpaired_base == 2);

  // The same reordering of a deterministic node differs: output order is part of the digest.
  const VectorFixture exact;
  const rec::RevisionComparison strict = exact.compare({exact.revision({0.0, 0, true})});
  CHECK_FALSE(strict.pass);
  CHECK(strict.candidates[0].outputs[0].comparator == "exact");
}

TEST_CASE("an arbitrary node's payload bytes are ignored, its packet count is not") {
  const VectorFixture f("", {fe::Determinism::Arbitrary, {}});
  const rec::RevisionComparison compared =
      f.compare({f.revision({0.5, 0}), f.revision({0.0, 4}), f.revision()});
  const rec::OutputDiff& changed = compared.candidates[0].outputs[0];
  CHECK(changed.comparator == "header-only");
  CHECK(changed.source == rec::ComparatorSource::Declared);
  CHECK(changed.pass);
  CHECK(metric(changed, "packets") == 8);
  CHECK(metric(changed, "mismatched_packets") == 0);
  CHECK_FALSE(compared.candidates[1].outputs[0].pass);
  CHECK(compared.candidates[1].outputs[0].pairing.unpaired_base == 2);
  CHECK(compared.candidates[2].pass);

  // The payload layout does not matter: no layout is read.
  const VectorFixture raw(".raw", {fe::Determinism::Arbitrary, {}});
  CHECK(raw.compare({raw.revision({0.5, 0})}).pass);
}

TEST_CASE(
    "a declared numeric tolerance on an unknown payload layout is refused before any replay") {
  const VectorFixture f(".raw", {fe::Determinism::Numeric, {1e-3, 0.0}});
  rec::CompareOptions options;
  options.replay.time_mode = rec::ReplayTimeMode::DeterministicStep;
  fe::Result<rec::RevisionComparison> refused =
      rec::compare_revisions(*f.reader, f.revision(), {f.revision()}, options);
  REQUIRE(refused.status().code() == fe::StatusCode::InvalidArgument);
  CHECK(refused.status().message().find("node type 'v.perturb.raw' declares Numeric output") !=
        std::string::npos);
  CHECK(refused.status().message().find("unknown payload layout") != std::string::npos);

  // A rule for the output is the way around it.
  rec::FloatToleranceOptions declared;
  declared.element = rec::FloatElement::Float32;
  declared.abs_tolerance = 1e-3;
  options.comparators.push_back(
      rec::ComparatorRule::for_output("out", rec::float_tolerance_comparator(declared)));
  fe::Result<rec::RevisionComparison> accepted =
      rec::compare_revisions(*f.reader, f.revision(), {f.revision({1e-4, 0})}, options);
  REQUIRE(accepted.ok());
  CHECK(accepted->pass);
}

TEST_CASE("memory peaks, copies and latency are reported with deltas against the base") {
  const VectorFixture f;
  // Kept packets are copies outside the replay's allocator: a packet comparator does not
  // change the replay's peak.
  rec::CompareOptions keeping;
  keeping.comparators.push_back(
      rec::ComparatorRule::for_output("out", rec::float_tolerance_comparator()));
  const rec::RevisionComparison digests = f.compare({f.revision()});
  const rec::RevisionComparison kept = f.compare({f.revision()}, keeping);
  CHECK(kept.base.cost.allocator_peak_bytes == digests.base.cost.allocator_peak_bytes);
  CHECK(kept.candidates[0].replay.cost.allocator_peak_bytes ==
        digests.candidates[0].replay.cost.allocator_peak_bytes);

  const rec::RevisionComparison comparison = f.compare({f.revision(), f.revision({0.0, 2})});
  const rec::ReplayCost& base = comparison.base.cost;
  CHECK(comparison.base.graph == "vec");
  CHECK(base.allocator_peak_bytes > 0);  // perturb's pool, through RuntimeHooks::allocator
  CHECK(base.queue_peak_bytes > 0);
  CHECK(base.latency_p99_sum_ns >= base.latency_p50_sum_ns);
  for (const rec::CandidateComparison& candidate : comparison.candidates) {
    const rec::ReplayCost& cost = candidate.replay.cost;
    CHECK(cost.allocator_peak_bytes > 0);
    CHECK(candidate.delta.allocator_peak_bytes ==
          static_cast<std::int64_t>(cost.allocator_peak_bytes) -
              static_cast<std::int64_t>(base.allocator_peak_bytes));
    CHECK(candidate.delta.queue_peak_bytes == static_cast<std::int64_t>(cost.queue_peak_bytes) -
                                                  static_cast<std::int64_t>(base.queue_peak_bytes));
    CHECK(candidate.delta.copies ==
          static_cast<std::int64_t>(cost.copies) - static_cast<std::int64_t>(base.copies));
    CHECK(candidate.delta.latency_p50_sum_ns ==
          static_cast<std::int64_t>(cost.latency_p50_sum_ns) -
              static_cast<std::int64_t>(base.latency_p50_sum_ns));
  }
}

TEST_CASE("packet count mismatches are reported per side and fail the output") {
  const VectorFixture f;
  // Every second packet dropped: 4 of 8.
  rec::CompareOptions options;
  options.comparators.push_back(
      rec::ComparatorRule::for_output("out", rec::float_tolerance_comparator()));
  const rec::RevisionComparison order = f.compare({f.revision({0.0, 2})}, options);
  const rec::OutputDiff& by_order = order.candidates[0].outputs[0];
  CHECK_FALSE(by_order.pass);
  CHECK(by_order.pairing.pairs == 4);
  CHECK(by_order.pairing.unpaired_base == 4);
  CHECK(by_order.pairing.unpaired_candidate == 0);
  // In order, packet 1 of the candidate is packet 3 of the base: the header differs.
  CHECK(metric(by_order, "mismatched_packets") > 0);

  // By stream and frame, the remaining packets pair with their originals.
  options.pairing = rec::PacketPairing::StreamFrame;
  const rec::RevisionComparison frames = f.compare({f.revision({0.0, 2})}, options);
  const rec::OutputDiff& by_frame = frames.candidates[0].outputs[0];
  CHECK_FALSE(by_frame.pass);
  CHECK(by_frame.pairing.pairs == 4);
  CHECK(by_frame.pairing.unpaired_base == 4);
  CHECK(metric(by_frame, "mismatched_packets") == 0);
  CHECK(metric(by_frame, "over_tolerance") == 0);
  CHECK(by_frame.detail.find("without a partner") != std::string::npos);

  // The exact comparator counts the difference too.
  const rec::RevisionComparison exact = f.compare({f.revision({0.0, 2})});
  CHECK(exact.candidates[0].outputs[0].pairing.unpaired_base == 4);
  CHECK_FALSE(exact.candidates[0].pass);

  // Beyond the bound on kept packets an output is compared by its digests only.
  rec::CompareOptions bounded;
  bounded.max_compared_packets = 3;
  bounded.comparators = options.comparators;
  const rec::RevisionComparison capped = f.compare({f.revision(), f.revision({1e-4, 0})}, bounded);
  CHECK(capped.candidates[0].pass);
  CHECK_FALSE(capped.candidates[1].pass);
  for (const rec::CandidateComparison& candidate : capped.candidates) {
    CHECK(candidate.outputs[0].pairing.pairs == 0);
    CHECK(candidate.outputs[0].detail.find("max_compared_packets") != std::string::npos);
  }
}

TEST_CASE("kept packets are bounded in bytes across the comparison") {
  const VectorFixture f;
  // Every packet is one payload of kValues floats (192 bytes): one 256-byte block of the
  // comparison's pool. 8 packets per replay.
  constexpr std::uint64_t kBlock = 256;
  rec::CompareOptions options;
  options.comparators.push_back(
      rec::ComparatorRule::for_output("out", rec::float_tolerance_comparator()));
  const std::vector<fe::GraphRevision> candidates = {f.revision(), f.revision({1e-4, 0})};

  // The base's 8 blocks plus one candidate's 8: each candidate's are released after its
  // comparison, so the second fits too.
  options.max_compared_bytes = 16 * kBlock;
  const rec::RevisionComparison fits = f.compare(candidates, options);
  for (const rec::CandidateComparison& candidate : fits.candidates) {
    CHECK(candidate.outputs[0].pairing.pairs == 8);
    CHECK(candidate.outputs[0].detail.find("max_compared_bytes") == std::string::npos);
  }
  CHECK(fits.candidates[0].pass);
  CHECK_FALSE(fits.candidates[1].pass);

  // One block less: each candidate's last packet would exceed it.
  options.max_compared_bytes = (16 * kBlock) - 1;
  const rec::RevisionComparison tight = f.compare(candidates, options);
  // A budget below the base's packets: every candidate is compared by digest.
  options.max_compared_bytes = 3 * kBlock;
  const rec::RevisionComparison small = f.compare(candidates, options);
  for (const rec::RevisionComparison* comparison : {&tight, &small}) {
    CHECK(comparison->candidates[0].pass);  // equal digests
    CHECK_FALSE(comparison->candidates[1].pass);
    for (const rec::CandidateComparison& candidate : comparison->candidates) {
      CHECK(candidate.outputs[0].pairing.pairs == 0);
      CHECK(candidate.outputs[0].detail.find(
                "bytes (max_compared_bytes): compared by digest only") != std::string::npos);
    }
  }

  options.max_compared_bytes = 0;
  options.replay.time_mode = rec::ReplayTimeMode::DeterministicStep;
  CHECK(rec::compare_revisions(*f.reader, f.revision(), candidates, options).status().code() ==
        fe::StatusCode::InvalidArgument);
}

TEST_CASE("comparators refuse unknown payload layouts before any replay") {
  const VectorFixture f(".raw");
  rec::CompareOptions options;
  options.replay.time_mode = rec::ReplayTimeMode::DeterministicStep;
  options.comparators.push_back(
      rec::ComparatorRule::for_output("out", rec::float_tolerance_comparator()));
  fe::Result<rec::RevisionComparison> refused =
      rec::compare_revisions(*f.reader, f.revision(), {f.revision()}, options);
  REQUIRE(refused.status().code() == fe::StatusCode::InvalidArgument);
  CHECK(refused.status().message().find("output 'out' (data type 'test.raw'") != std::string::npos);
  CHECK(refused.status().message().find("unknown payload layout") != std::string::npos);

  options.comparators[0] = rec::ComparatorRule::for_output("out", rec::point_cloud_comparator());
  CHECK(rec::compare_revisions(*f.reader, f.revision(), {f.revision()}, options).status().code() ==
        fe::StatusCode::InvalidArgument);

  // Declared layouts are accepted.
  rec::FloatToleranceOptions declared;
  declared.element = rec::FloatElement::Float32;
  options.comparators[0] =
      rec::ComparatorRule::for_output("out", rec::float_tolerance_comparator(declared));
  fe::Result<rec::RevisionComparison> accepted =
      rec::compare_revisions(*f.reader, f.revision(), {f.revision()}, options);
  REQUIRE(accepted.ok());
  CHECK(accepted->pass);

  // Declared as float64: the same bytes, read as 24 doubles per packet.
  declared.element = rec::FloatElement::Float64;
  options.comparators[0] =
      rec::ComparatorRule::for_output("out", rec::float_tolerance_comparator(declared));
  accepted = rec::compare_revisions(*f.reader, f.revision(), {f.revision()}, options);
  REQUIRE(accepted.ok());
  CHECK(accepted->pass);

  // Bad rules and options.
  options.comparators[0].output.clear();
  CHECK(rec::compare_revisions(*f.reader, f.revision(), {f.revision()}, options).status().code() ==
        fe::StatusCode::InvalidArgument);
  rec::CompareOptions none;
  CHECK(rec::compare_revisions(*f.reader, f.revision(), {}, none).status().code() ==
        fe::StatusCode::InvalidArgument);
  rec::FloatToleranceOptions negative;
  negative.abs_tolerance = -1.0;
  rec::CompareOptions bad_tolerance;
  bad_tolerance.comparators.push_back(
      rec::ComparatorRule::for_output("out", rec::float_tolerance_comparator(negative)));
  CHECK(rec::compare_revisions(*f.reader, f.revision(), {f.revision()}, bad_tolerance)
            .status()
            .code() == fe::StatusCode::InvalidArgument);
}

TEST_CASE("point cloud comparator: Chamfer and Hausdorff distance against thresholds") {
  const VectorFixture f(".cloud");
  const std::vector<fe::GraphRevision> candidates = {f.revision(), f.revision({0.01, 0})};
  rec::PointCloudOptions loose;
  loose.max_chamfer = 0.02;
  loose.max_hausdorff = 0.02;
  rec::CompareOptions options;
  options.comparators.push_back(
      rec::ComparatorRule::for_output("out", rec::point_cloud_comparator(loose)));
  // The shift changes the payload only: header and metadata stay equal.
  const rec::RevisionComparison passed = f.compare(candidates, options);
  CHECK(passed.pass);
  const rec::OutputDiff& same = passed.candidates[0].outputs[0];
  CHECK(same.comparator == "pointcloud");
  CHECK(metric(same, "max_chamfer") == 0.0);
  CHECK(metric(same, "max_hausdorff") == 0.0);
  CHECK(metric(same, "points") == 2 * 8 * (kValues / 3));
  // Points one unit apart shifted by 0.01 in x: every nearest neighbour is the point's
  // own shifted copy, so both distances are the shift.
  const rec::OutputDiff& shifted = passed.candidates[1].outputs[0];
  CHECK(metric(shifted, "max_chamfer") == doctest::Approx(0.01).epsilon(1e-3));
  CHECK(metric(shifted, "mean_chamfer") == doctest::Approx(0.01).epsilon(1e-3));
  CHECK(metric(shifted, "max_hausdorff") == doctest::Approx(0.01).epsilon(1e-3));

  rec::PointCloudOptions tight;
  tight.max_chamfer = 0.02;
  tight.max_hausdorff = 0.005;
  options.comparators[0] =
      rec::ComparatorRule::for_output("out", rec::point_cloud_comparator(tight));
  const rec::RevisionComparison failed = f.compare(candidates, options);
  CHECK(failed.candidates[0].pass);
  CHECK_FALSE(failed.candidates[1].pass);
  CHECK(metric(failed.candidates[1].outputs[0], "over_threshold") == 8);

  // Selected by data type as well.
  rec::CompareOptions by_type;
  by_type.comparators.push_back(rec::ComparatorRule::for_data_type(
      std::string(rec::kPointsXyzF32Type), rec::point_cloud_comparator(loose)));
  CHECK(f.compare(candidates, by_type).pass);
}

TEST_CASE("the grid nearest-neighbour search agrees with brute force") {
  using rec::detail::Point3;
  std::mt19937 random(7);
  std::uniform_real_distribution<float> unit(-5.0F, 5.0F);
  std::normal_distribution<float> cluster(0.0F, 0.05F);
  const auto cloud = [&](std::size_t n, int shape) {
    std::vector<Point3> points;
    points.reserve(n);
    for (std::size_t i = 0; i < n; ++i) {
      switch (shape) {
        case 0:  // uniform in a cube
          points.push_back({unit(random), unit(random), unit(random)});
          break;
        case 1:  // a plane (degenerate z)
          points.push_back({unit(random), unit(random), 0.0F});
          break;
        default:  // two tight clusters far apart
          points.push_back(
              {cluster(random) + (i % 2 == 0 ? 0.0F : 40.0F), cluster(random), cluster(random)});
          break;
      }
    }
    return points;
  };
  for (int shape_a = 0; shape_a < 3; ++shape_a) {
    for (int shape_b = 0; shape_b < 3; ++shape_b) {
      const std::vector<Point3> a = cloud(2500, shape_a);
      const std::vector<Point3> b = cloud(2100, shape_b);
      REQUIRE(a.size() * b.size() > rec::kPointCloudBruteForcePairs);
      const rec::detail::CloudDistance grid =
          rec::detail::cloud_distance(a, b, rec::kPointCloudBruteForcePairs);
      const rec::detail::CloudDistance brute =
          rec::detail::cloud_distance(a, b, std::uint64_t{1} << 40U);
      INFO("shapes " << shape_a << " / " << shape_b);
      CHECK(grid.chamfer == doctest::Approx(brute.chamfer).epsilon(1e-12));
      CHECK(grid.hausdorff == doctest::Approx(brute.hausdorff).epsilon(1e-12));
    }
  }
  // Identical clouds: 0; a single point against itself.
  const std::vector<Point3> same = cloud(3000, 0);
  CHECK(rec::detail::cloud_distance(same, same, 0).chamfer == 0.0);
  CHECK(rec::detail::cloud_distance(same, same, 0).hausdorff == 0.0);
  const std::vector<Point3> one = {{1.0F, 2.0F, 3.0F}};
  CHECK(rec::detail::cloud_distance(one, one, 0).hausdorff == 0.0);
  // Queries far outside the target cloud (finite, beyond any cell index) scan it.
  std::vector<Point3> outliers = cloud(3000, 0);
  outliers[0] = {1e30F, 0.0F, 0.0F};
  outliers[1] = {-3e38F, 3e38F, 1e20F};
  const rec::detail::CloudDistance far =
      rec::detail::cloud_distance(outliers, same, rec::kPointCloudBruteForcePairs);
  const rec::detail::CloudDistance far_brute =
      rec::detail::cloud_distance(outliers, same, std::uint64_t{1} << 40U);
  CHECK(std::isfinite(far.hausdorff));
  CHECK(far.hausdorff == doctest::Approx(far_brute.hausdorff).epsilon(1e-12));
  CHECK(far.chamfer == doctest::Approx(far_brute.chamfer).epsilon(1e-12));
  // A known shift through the grid path.
  std::vector<Point3> lattice;
  for (int x = 0; x < 20; ++x) {
    for (int y = 0; y < 20; ++y) {
      for (int z = 0; z < 10; ++z) {
        lattice.push_back({static_cast<float>(x), static_cast<float>(y), static_cast<float>(z)});
      }
    }
  }
  std::vector<Point3> moved = lattice;
  for (Point3& p : moved) {
    p.y += 0.25F;
  }
  const rec::detail::CloudDistance shift = rec::detail::cloud_distance(lattice, moved, 0);
  CHECK(shift.chamfer == doctest::Approx(0.25).epsilon(1e-6));
  CHECK(shift.hausdorff == doctest::Approx(0.25).epsilon(1e-6));
}

TEST_CASE("a comparison past its deadline fails with DeadlineExceeded") {
  const VectorFixture f;
  rec::CompareOptions options;
  options.replay.time_mode = rec::ReplayTimeMode::DeterministicStep;
  options.timeout_ns = 0;
  CHECK(rec::compare_revisions(*f.reader, f.revision(), {f.revision()}, options).status().code() ==
        fe::StatusCode::DeadlineExceeded);
  // A deadline too far to represent is no deadline.
  options.timeout_ns = std::numeric_limits<std::int64_t>::max();
  CHECK(rec::compare_revisions(*f.reader, f.revision(), {f.revision()}, options).ok());
}

TEST_CASE("the two-revision compare_replays forwards to compare_revisions") {
  const VectorFixture f;
  rec::ReplayOptions options;
  options.time_mode = rec::ReplayTimeMode::DeterministicStep;
  // The caller's output callback still sees both replays.
  std::atomic<int> seen{0};
  options.on_output = [&seen](std::string_view /*name*/, const fe::PacketRef& /*packet*/) {
    seen.fetch_add(1);
  };
  fe::Result<rec::ReplayComparison> same =
      rec::compare_replays(*f.reader, f.revision(), f.revision(), options);
  REQUIRE(same.ok());
  CHECK(same->equal);
  CHECK(seen.load() == 16);
  REQUIRE(same->outputs.size() == 1);
  CHECK(same->outputs[0].base == same->outputs[0].candidate);
  fe::Result<rec::ReplayComparison> differs =
      rec::compare_replays(*f.reader, f.revision(), f.revision({0.5, 0}), options);
  REQUIRE(differs.ok());
  CHECK_FALSE(differs->equal);
  CHECK(differs->candidate.outputs[0].digest.packets == 8);
}

TEST_CASE("replays that end only when stopped or resumed are refused up front") {
  const VectorFixture f;
  // Nothing in a comparison stops an endless loop or resumes a paused replay: with or without
  // a timeout they are InvalidArgument before any replay runs. (The bounded timeout comes
  // first so that a missing check fails here instead of hanging.)
  for (const std::int64_t timeout_ns : {std::int64_t{2'000'000'000}, fe::kWaitForever}) {
    rec::CompareOptions endless;
    endless.replay.time_mode = rec::ReplayTimeMode::DeterministicStep;
    endless.replay.loops = 0;
    endless.timeout_ns = timeout_ns;
    const fe::Status looped =
        rec::compare_revisions(*f.reader, f.revision(), {f.revision()}, endless).status();
    CHECK(looped.code() == fe::StatusCode::InvalidArgument);
    CHECK(looped.message().find("loops") != std::string::npos);

    rec::CompareOptions paused;
    paused.replay.time_mode = rec::ReplayTimeMode::DeterministicStep;
    paused.replay.start_paused = true;
    paused.timeout_ns = timeout_ns;
    const fe::Status held =
        rec::compare_revisions(*f.reader, f.revision(), {f.revision()}, paused).status();
    CHECK(held.code() == fe::StatusCode::InvalidArgument);
    CHECK(held.message().find("start_paused") != std::string::npos);
  }
  rec::ReplayOptions replay;
  replay.time_mode = rec::ReplayTimeMode::DeterministicStep;
  replay.loops = 0;
  CHECK(rec::compare_replays(*f.reader, f.revision(), f.revision(), replay).status().code() ==
        fe::StatusCode::InvalidArgument);
  replay.loops = 1;
  replay.start_paused = true;
  CHECK(rec::compare_replays(*f.reader, f.revision(), f.revision(), replay).status().code() ==
        fe::StatusCode::InvalidArgument);
}
