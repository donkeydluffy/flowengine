// Preview fusion (flowengine_scanner/preview.h): the delta encoding and merging, the voxel
// grid, its normals and deltas, the consumer mirror, and scan.preview_fusion as a node; the
// accuracy of the preview against the truth mesh through the image pipeline (doctest test
// suite "accuracy").
#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include "flowengine/buffer.h"
#include "flowengine/buffer_view.h"
#include "flowengine/node_registry.h"
#include "flowengine/node_test_harness.h"
#include "flowengine/packet.h"
#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/markers.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/preview.h"
#include "flowengine_scanner/random.h"
#include "flowengine_scanner/recon.h"
#include "flowengine_scanner/simulator.h"
#include "flowengine_scanner/stripes.h"
#include "flowengine_scanner/tracking.h"
#include "scanner_eval.h"

namespace {

using fe::scanner::FramePose;
using fe::scanner::Mat3;
using fe::scanner::Points3D;
using fe::scanner::PreviewBlock;
using fe::scanner::PreviewDelta;
using fe::scanner::PreviewFusion;
using fe::scanner::PreviewMirror;
using fe::scanner::PreviewVoxel;
using fe::scanner::RigidTransform;
using fe::scanner::TrackingStatus;
using fe::scanner::Vec3;

PreviewBlock make_block(std::int32_t x, std::int32_t y, std::int32_t z,
                        std::vector<std::uint16_t> indices, float tag) {
  PreviewBlock b;
  b.coord = {x, y, z};
  for (const std::uint16_t i : indices) {
    PreviewVoxel v;
    v.index = i;
    v.position = {static_cast<float>(i), tag, -tag};
    v.normal = {0, 0, 1};
    v.weight = tag;
    b.voxels.push_back(v);
  }
  return b;
}

PreviewDelta make_delta(std::uint64_t number, std::vector<PreviewBlock> blocks, bool reset = false,
                        std::uint32_t epoch = 0) {
  PreviewDelta d;
  d.frame = number * 10;
  d.world_epoch = epoch;
  d.reset = reset;
  d.first_delta = number;
  d.last_delta = number;
  d.blocks = std::move(blocks);
  return d;
}

PreviewDelta decode(const std::vector<std::uint8_t>& bytes) {
  fe::Result<PreviewDelta> d = fe::scanner::decode_preview_delta(bytes.data(), bytes.size());
  REQUIRE_MESSAGE(d.ok(), d.status().to_string());
  return std::move(d).value();
}

std::vector<std::uint8_t> merge(const std::vector<std::uint8_t>& a,
                                const std::vector<std::uint8_t>& b) {
  fe::Result<std::vector<std::uint8_t>> m =
      fe::scanner::merge_preview_deltas(a.data(), a.size(), b.data(), b.size());
  REQUIRE_MESSAGE(m.ok(), m.status().to_string());
  return std::move(m).value();
}

// Points of a flat patch facing the camera: the camera looks along +z at a plane at depth
// `depth`, `n` x `n` points `spacing` mm apart, centred on (cx, cy).
Points3D patch(double cx, double cy, double depth, int n, double spacing) {
  Points3D p;
  for (int i = 0; i < n; ++i) {
    for (int j = 0; j < n; ++j) {
      p.points.push_back(
          {{cx + ((i - (n / 2)) * spacing), cy + ((j - (n / 2)) * spacing), depth}, 0, 0.0});
    }
  }
  return p;
}

FramePose pose_at(std::uint64_t frame, Vec3 translation, TrackingStatus status = TrackingStatus::Ok,
                  std::uint32_t epoch = 0) {
  FramePose pose;
  pose.frame = frame;
  pose.status = status;
  pose.world_epoch = epoch;
  pose.world_from_camera.translation = translation;
  return pose;
}

std::vector<PreviewBlock> snapshot(const PreviewFusion& fusion) {
  std::vector<PreviewBlock> blocks;
  fusion.snapshot(blocks);
  return blocks;
}

}  // namespace

TEST_CASE("preview deltas round-trip and reject malformed input") {
  PreviewDelta d = make_delta(
      3, {make_block(1, -2, 3, {0, 7, 511}, 2.5F), make_block(-1048575, 0, 1048575, {9}, 1.0F)},
      true, 4);
  d.voxel_mm = 0.75;
  d.last_delta = 5;
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_preview_delta(d);
  CHECK(bytes.size() == 52 + (2 * 16) + (4 * 32));
  const PreviewDelta back = decode(bytes);
  CHECK(back.frame == 30);
  CHECK(back.world_epoch == 4);
  CHECK(back.reset);
  CHECK(back.voxel_mm == 0.75);
  CHECK(back.first_delta == 3);
  CHECK(back.last_delta == 5);
  REQUIRE(back.blocks.size() == 2);
  CHECK(back.blocks[0] == d.blocks[0]);
  CHECK(back.blocks[1] == d.blocks[1]);

  const auto rejects = [](std::vector<std::uint8_t> b, const char* what) {
    CAPTURE(what);
    CHECK(fe::scanner::decode_preview_delta(b.data(), b.size()).status().code() ==
          fe::StatusCode::InvalidArgument);
  };
  rejects({}, "empty");
  rejects(std::vector<std::uint8_t>(bytes.begin(), bytes.end() - 1), "truncated");
  std::vector<std::uint8_t> b = bytes;
  b.push_back(0);
  rejects(b, "trailing byte");
  b = bytes;
  b[0] = 'X';
  rejects(b, "magic");
  b = bytes;
  b[4] = 2;
  rejects(b, "version");
  b = bytes;
  b[20] = 3;
  rejects(b, "flags");
  rejects(fe::scanner::encode_preview_delta(make_delta(0, {})), "delta number 0");
  PreviewDelta range = make_delta(4, {});
  range.last_delta = 3;
  rejects(fe::scanner::encode_preview_delta(range), "first > last");
  PreviewDelta voxel = make_delta(1, {});
  voxel.voxel_mm = 0;
  rejects(fe::scanner::encode_preview_delta(voxel), "voxel size");
  rejects(fe::scanner::encode_preview_delta(make_delta(1, {make_block(0, 0, 0, {}, 1)})),
          "empty block");
  rejects(fe::scanner::encode_preview_delta(make_delta(1, {make_block(0, 0, 0, {5, 5}, 1)})),
          "repeated voxel");
  rejects(fe::scanner::encode_preview_delta(make_delta(1, {make_block(0, 0, 0, {6, 5}, 1)})),
          "unsorted voxels");
  rejects(fe::scanner::encode_preview_delta(make_delta(1, {make_block(0, 0, 0, {512}, 1)})),
          "voxel index");
  rejects(fe::scanner::encode_preview_delta(
              make_delta(1, {make_block(0, 0, 0, {1}, 1), make_block(0, 0, 0, {2}, 1)})),
          "repeated block");
  rejects(fe::scanner::encode_preview_delta(make_delta(1, {make_block(1048576, 0, 0, {1}, 1)})),
          "block coordinate");
  b = fe::scanner::encode_preview_delta(make_delta(1, {make_block(0, 0, 0, {1}, 1)}));
  b[52 + 16 + 2] = 0;
  rejects(b, "voxel without frames");
  b = fe::scanner::encode_preview_delta(make_delta(1, {make_block(0, 0, 0, {1}, 1)}));
  b[48] = 0xFF;
  rejects(b, "block count");
}

TEST_CASE("merging deltas keeps every block, the newer contents winning") {
  const PreviewBlock a1 = make_block(0, 0, 0, {1, 2}, 1);
  const PreviewBlock b1 = make_block(1, 0, 0, {3}, 1);
  const PreviewBlock b2 = make_block(1, 0, 0, {3, 4}, 2);
  const PreviewBlock c2 = make_block(0, 1, 0, {5}, 2);
  const auto d1 = fe::scanner::encode_preview_delta(make_delta(1, {a1, b1}, true));
  const auto d2 = fe::scanner::encode_preview_delta(make_delta(2, {b2, c2}));

  SUBCASE("union") {
    const PreviewDelta m = decode(merge(d1, d2));
    CHECK(m.reset);
    CHECK(m.first_delta == 1);
    CHECK(m.last_delta == 2);
    CHECK(m.frame == 20);
    REQUIRE(m.blocks.size() == 3);
    CHECK(m.blocks[0] == a1);
    CHECK(m.blocks[1] == b2);
    CHECK(m.blocks[2] == c2);
  }
  SUBCASE("an incoming reset drops the queued blocks") {
    const auto r2 = fe::scanner::encode_preview_delta(make_delta(2, {c2}, true, 1));
    const PreviewDelta m = decode(merge(d1, r2));
    CHECK(m.reset);
    CHECK(m.world_epoch == 1);
    CHECK(m.first_delta == 1);
    REQUIRE(m.blocks.size() == 1);
    CHECK(m.blocks[0] == c2);
  }
  SUBCASE("deltas that do not follow each other, or change epoch without a reset, fail") {
    const auto d3 = fe::scanner::encode_preview_delta(make_delta(3, {c2}));
    CHECK_FALSE(fe::scanner::merge_preview_deltas(d1.data(), d1.size(), d3.data(), d3.size()).ok());
    const auto e2 = fe::scanner::encode_preview_delta(make_delta(2, {c2}, false, 1));
    CHECK_FALSE(fe::scanner::merge_preview_deltas(d1.data(), d1.size(), e2.data(), e2.size()).ok());
    CHECK_FALSE(fe::scanner::merge_preview_deltas(d1.data(), 3, d2.data(), d2.size()).ok());
  }
  SUBCASE("the mirror of merged deltas equals the mirror of every delta") {
    PreviewMirror each;
    PreviewMirror merged;
    REQUIRE(each.apply(decode(d1)).ok());
    REQUIRE(each.apply(decode(d2)).ok());
    REQUIRE(merged.apply(decode(merge(d1, d2))).ok());
    CHECK(each.digest() == merged.digest());
    CHECK(each.voxel_count() == 5);
    CHECK(merged.voxel_count() == 5);
    CHECK(merged.last_delta() == 2);
    // A gap is reported (and the delta still applied).
    const auto d4 = fe::scanner::encode_preview_delta(make_delta(4, {a1}));
    CHECK(merged.apply(decode(d4)).code() == fe::StatusCode::FailedPrecondition);
    CHECK(merged.last_delta() == 4);
  }
}

TEST_CASE("validate_preview_fusion_options") {
  fe::scanner::PreviewFusionOptions o;
  CHECK(fe::scanner::validate_preview_fusion_options(o).ok());
  o.voxel_mm = 0.4;
  CHECK_FALSE(fe::scanner::validate_preview_fusion_options(o).ok());
  o.voxel_mm = 1.0;
  o.normal_radius = 0;
  CHECK_FALSE(fe::scanner::validate_preview_fusion_options(o).ok());
  o.normal_radius = 4;
  CHECK_FALSE(fe::scanner::validate_preview_fusion_options(o).ok());
}

TEST_CASE("preview fusion averages points into voxels with normals towards the camera") {
  PreviewFusion fusion;
  PreviewDelta delta;
  // Nothing fused yet: only the pending reset.
  REQUIRE(fusion.take_delta(delta));
  CHECK(delta.reset);
  CHECK(delta.blocks.empty());
  fusion = PreviewFusion();
  // A tilted camera: rotation of 30 degrees about x; the patch normal in the world is the
  // camera's -z axis.
  FramePose pose = pose_at(7, {10, -20, 5});
  pose.world_from_camera.rotation = fe::scanner::so3_exp({0.5235987755982988, 0, 0});
  const Points3D points = patch(0.13, -0.07, 300, 40, 0.1);
  REQUIRE(fusion.integrate(pose, points));
  REQUIRE(fusion.take_delta(delta));
  CHECK(delta.reset);
  CHECK(delta.frame == 7);
  CHECK(delta.first_delta == 1);
  CHECK(delta.last_delta == 1);
  CHECK(delta.voxel_mm == 0.5);
  // A 4 x 4 mm patch, 0.5 mm voxels: 8 x 8 to 9 x 9 voxels (on the tilted plane, a voxel
  // column may hold two).
  std::size_t voxels = 0;
  double weight = 0;
  const Vec3 expected_normal = pose.world_from_camera.rotation * Vec3{0, 0, -1};
  std::size_t fitted = 0;
  for (const PreviewBlock& b : delta.blocks) {
    for (const PreviewVoxel& v : b.voxels) {
      ++voxels;
      weight += v.weight;
      const Vec3 p{v.position[0], v.position[1], v.position[2]};
      // On the plane: the camera-frame depth of the mean is 300.
      const Vec3 camera =
          transpose(pose.world_from_camera.rotation) * (p - pose.world_from_camera.translation);
      CHECK(std::fabs(camera.z - 300) < 1e-3);
      const Vec3 n{v.normal[0], v.normal[1], v.normal[2]};
      if (norm(n) > 0) {
        ++fitted;
        CHECK(dot(n, expected_normal) > 0.9999);
      }
    }
  }
  CHECK(weight == 1600);
  CHECK(voxels >= 64);
  CHECK(voxels <= 200);
  CHECK(fitted == voxels);
  CHECK(fusion.voxel_count() == voxels);
  // Nothing changed: no delta.
  CHECK_FALSE(fusion.take_delta(delta));
  CHECK(delta.first_delta == 1);
}

TEST_CASE("preview fusion sends only changed blocks, skips lost frames and resets on a new epoch") {
  PreviewFusion fusion;
  PreviewDelta delta;
  PreviewMirror mirror;
  REQUIRE(fusion.integrate(pose_at(0, {0, 0, 0}), patch(0, 0, 300, 20, 0.2)));
  REQUIRE(fusion.take_delta(delta));
  REQUIRE(mirror.apply(delta).ok());
  const std::size_t first_blocks = fusion.block_count();

  // Far away: new blocks only.
  REQUIRE(fusion.integrate(pose_at(1, {100, 0, 0}), patch(0, 0, 300, 20, 0.2)));
  REQUIRE(fusion.take_delta(delta));
  CHECK_FALSE(delta.reset);
  CHECK(delta.first_delta == 2);
  CHECK(delta.blocks.size() == fusion.block_count() - first_blocks);
  REQUIRE(mirror.apply(delta).ok());

  // A lost frame is not fused and produces no delta.
  CHECK_FALSE(
      fusion.integrate(pose_at(2, {300, 0, 0}, TrackingStatus::Lost), patch(0, 0, 300, 20, 0.2)));
  CHECK_FALSE(fusion.take_delta(delta));
  CHECK(fusion.stats().frames_lost == 1);
  CHECK(fusion.stats().frames_fused == 2);

  // A relocalized frame is fused; the mirror follows the producer exactly.
  REQUIRE(fusion.integrate(pose_at(3, {0.3, 0.1, 0}, TrackingStatus::Relocalized),
                           patch(0, 0, 300, 20, 0.2)));
  REQUIRE(fusion.take_delta(delta));
  REQUIRE(mirror.apply(delta).ok());
  CHECK(mirror.digest() == fe::scanner::preview_digest(snapshot(fusion)));
  CHECK(mirror.voxel_count() == fusion.voxel_count());

  // A new world epoch, even on a lost frame, clears the grid and resets the consumer.
  CHECK_FALSE(
      fusion.integrate(pose_at(4, {0, 0, 0}, TrackingStatus::Lost, 1), patch(0, 0, 300, 20, 0.2)));
  CHECK(fusion.voxel_count() == 0);
  CHECK(fusion.world_epoch() == 1);
  REQUIRE(fusion.take_delta(delta));
  CHECK(delta.reset);
  CHECK(delta.blocks.empty());
  CHECK(delta.world_epoch == 1);
  REQUIRE(mirror.apply(delta).ok());
  CHECK(mirror.voxel_count() == 0);
  REQUIRE(
      fusion.integrate(pose_at(5, {50, 0, 0}, TrackingStatus::Ok, 1), patch(0, 0, 300, 20, 0.2)));
  REQUIRE(fusion.take_delta(delta));
  CHECK_FALSE(delta.reset);
  REQUIRE(mirror.apply(delta).ok());
  CHECK(mirror.digest() == fe::scanner::preview_digest(snapshot(fusion)));
  CHECK(fusion.stats().resets == 1);
}

TEST_CASE("a mirror fed coalesced deltas ends with the producer's state") {
  // Random walk of a patch; deltas are merged in random runs as a Coalesce edge would.
  PreviewFusion fusion;
  fe::scanner::Rng rng(11);
  PreviewMirror every;
  PreviewMirror coalesced;
  std::vector<std::uint8_t> pending;
  Vec3 at{0, 0, 0};
  for (std::uint64_t f = 0; f < 200; ++f) {
    at += Vec3{rng.uniform(-1.5, 2), rng.uniform(-1.5, 1.5), rng.uniform(-0.2, 0.2)};
    const std::uint32_t epoch = f < 120 ? 0 : 1;
    const TrackingStatus status =
        rng.uniform(0, 1) < 0.1 ? TrackingStatus::Lost : TrackingStatus::Ok;
    fusion.integrate(pose_at(f, at, status, epoch), patch(0, 0, 300, 15, 0.3));
    PreviewDelta delta;
    if (!fusion.take_delta(delta)) {
      continue;
    }
    REQUIRE(every.apply(delta).ok());
    const std::vector<std::uint8_t> bytes = fe::scanner::encode_preview_delta(delta);
    pending = pending.empty() ? bytes : merge(pending, bytes);
    if (rng.uniform(0, 1) < 0.3) {
      REQUIRE(coalesced.apply(decode(pending)).ok());
      pending.clear();
    }
  }
  if (!pending.empty()) {
    REQUIRE(coalesced.apply(decode(pending)).ok());
  }
  const std::vector<PreviewBlock> blocks = snapshot(fusion);
  CHECK(every.digest() == fe::scanner::preview_digest(blocks));
  CHECK(coalesced.digest() == every.digest());
  CHECK(coalesced.voxel_count() == fusion.voxel_count());
  CHECK(coalesced.blocks().size() == blocks.size());
  for (const PreviewBlock& b : blocks) {
    const auto found = coalesced.blocks().find(fe::scanner::preview_block_key(b.coord));
    REQUIRE(found != coalesced.blocks().end());
    CHECK(found->second == b);
  }
}

namespace {

fe::Packet bytes_packet(std::uint64_t sequence, const std::vector<std::uint8_t>& bytes) {
  static const fe::BufferPool pool = [] {
    fe::BufferPoolOptions options;
    options.name = "preview-test";
    options.size_classes.push_back({std::size_t{1} << 20U, 1024, 0});
    fe::Result<fe::BufferPool> p = fe::BufferPool::create(std::move(options));
    REQUIRE(p.ok());
    return std::move(p).value();
  }();
  fe::Result<fe::WritableLease> lease = pool.acquire(bytes.size());
  REQUIRE(lease.ok());
  std::copy(bytes.begin(), bytes.end(), reinterpret_cast<std::uint8_t*>(lease->data()));
  fe::Packet packet;
  packet.header().sequence = sequence;
  packet.header().event_time_ns = static_cast<std::int64_t>(sequence) * 1000;
  REQUIRE(packet.add_payload(fe::BufferView(std::move(lease).value().publish())).ok());
  return packet;
}

fe::Packet posed_packet(const FramePose& pose, const Points3D& points) {
  fe::scanner::PosedFrame frame;
  frame.pose = pose;
  frame.points = points;
  frame.points.frame = pose.frame;
  frame.markers.frame = pose.frame;
  return bytes_packet(pose.frame, fe::scanner::encode_posed_frame(frame));
}

}  // namespace

TEST_CASE("scan.preview_fusion emits a delta per fused frame") {
  fe::NodeRegistry registry;
  REQUIRE(fe::scanner::register_all(registry).ok());
  fe::Result<fe::NodeTestHarness> harness =
      fe::NodeTestHarness::of(registry, fe::scanner::kPreviewFusionType);
  REQUIRE(harness.ok());
  fe::NodeTestCase test;
  std::vector<fe::Packet>& in = test.inputs["posed_frame"];
  in.push_back(posed_packet(pose_at(0, {0, 0, 0}), patch(0, 0, 300, 10, 0.2)));
  in.push_back(
      posed_packet(pose_at(1, {50, 0, 0}, TrackingStatus::Lost), patch(0, 0, 300, 10, 0.2)));
  in.push_back(posed_packet(pose_at(2, {0.2, 0, 0}), patch(0, 0, 300, 10, 0.2)));
  in.push_back(posed_packet(pose_at(3, {0, 0, 0}, TrackingStatus::Ok, 1), Points3D{}));
  in.push_back(
      posed_packet(pose_at(5, {20, 0, 0}, TrackingStatus::Ok, 1), patch(0, 0, 300, 10, 0.2)));

  SUBCASE("deltas") {
    const fe::Result<fe::NodeTestResult> result = harness->run(test);
    REQUIRE_MESSAGE(result.ok(), result.status().to_string());
    const std::vector<fe::PacketRef>& out = result->output("preview_delta");
    // Frame 1 is lost (no delta); frame 3 has no points but a new epoch (a reset delta).
    REQUIRE(out.size() == 4);
    const std::vector<std::uint64_t> sequences = {0, 2, 3, 5};
    PreviewMirror mirror;
    for (std::size_t i = 0; i < out.size(); ++i) {
      CHECK(out[i]->header().sequence == sequences[i]);
      CHECK(out[i]->header().event_time_ns == static_cast<std::int64_t>(sequences[i]) * 1000);
      REQUIRE(out[i]->payload_count() == 1);
      const auto* data = reinterpret_cast<const std::uint8_t*>(out[i]->payload(0).data());
      fe::Result<PreviewDelta> d =
          fe::scanner::decode_preview_delta(data, out[i]->payload(0).length());
      REQUIRE(d.ok());
      CHECK(d->frame == sequences[i]);
      CHECK(d->first_delta == i + 1);
      CHECK(d->reset == (i == 0 || i == 2));
      CHECK(d->blocks.empty() == (i == 2));
      CHECK(mirror.apply(*d).ok());
    }
    // Only the epoch-1 frame remains: a 2 x 2 mm patch at x = 20.
    for (const auto& [key, block] : mirror.blocks()) {
      for (const PreviewVoxel& v : block.voxels) {
        CHECK(std::fabs(v.position[0] - 20) < 1.5);
      }
    }
  }
  SUBCASE("parameters") {
    test.options.config.set("voxel_mm", 0.25);
    CHECK_FALSE(harness->run(test).ok());
    test.options.config.set("voxel_mm", 1.0);
    const fe::Result<fe::NodeTestResult> result = harness->run(test);
    REQUIRE_MESSAGE(result.ok(), result.status().to_string());
    const auto& out = result->output("preview_delta");
    REQUIRE_FALSE(out.empty());
    const auto* data = reinterpret_cast<const std::uint8_t*>(out[0]->payload(0).data());
    CHECK(fe::scanner::decode_preview_delta(data, out[0]->payload(0).length())->voxel_mm == 1.0);
  }
  SUBCASE("a malformed posed frame fails the run") {
    in[2] = bytes_packet(2, {1, 2, 3});
    CHECK_FALSE(harness->run(test).ok());
  }
}

namespace {

// Closest points on a triangle mesh through a uniform grid of triangle bounding boxes.
class MeshDistance {
 public:
  explicit MeshDistance(const fe::scanner::TriangleMesh& mesh, double cell = 4.0)
      : mesh_(mesh), cell_(cell) {
    for (std::uint32_t t = 0; t < mesh.triangles.size(); ++t) {
      Vec3 lo{1e300, 1e300, 1e300};
      Vec3 hi{-1e300, -1e300, -1e300};
      for (const std::uint32_t v : mesh.triangles[t]) {
        const Vec3 p = mesh.vertices[v];
        lo = {std::min(lo.x, p.x), std::min(lo.y, p.y), std::min(lo.z, p.z)};
        hi = {std::max(hi.x, p.x), std::max(hi.y, p.y), std::max(hi.z, p.z)};
      }
      const std::array<long, 3> a = cell_of(lo);
      const std::array<long, 3> b = cell_of(hi);
      for (long z = a[2]; z <= b[2]; ++z) {
        for (long y = a[1]; y <= b[1]; ++y) {
          for (long x = a[0]; x <= b[0]; ++x) {
            grid_[key({x, y, z})].push_back(t);
          }
        }
      }
    }
  }

  // Distance from p to the mesh and the outward normal of the closest triangle (searches up to
  // `max_rings` cells away; distance 1e300 when nothing is that close).
  double distance(Vec3 p, Vec3& normal, int max_rings = 3) const {
    const std::array<long, 3> c = cell_of(p);
    double best = 1e300;
    for (int ring = 0; ring <= max_rings; ++ring) {
      for (long z = c[2] - ring; z <= c[2] + ring; ++z) {
        for (long y = c[1] - ring; y <= c[1] + ring; ++y) {
          for (long x = c[0] - ring; x <= c[0] + ring; ++x) {
            if (std::max({std::labs(x - c[0]), std::labs(y - c[1]), std::labs(z - c[2])}) != ring) {
              continue;
            }
            const auto found = grid_.find(key({x, y, z}));
            if (found == grid_.end()) {
              continue;
            }
            for (const std::uint32_t t : found->second) {
              const auto& tri = mesh_.triangles[t];
              const Vec3 a = mesh_.vertices[tri[0]];
              const Vec3 b = mesh_.vertices[tri[1]];
              const Vec3 cc = mesh_.vertices[tri[2]];
              const double d = norm(p - closest_on_triangle(p, a, b, cc));
              if (d < best) {
                best = d;
                normal = fe::scanner::normalized(cross(b - a, cc - a));
              }
            }
          }
        }
      }
      // Every triangle within ring * cell has been seen.
      if (best <= static_cast<double>(ring) * cell_) {
        break;
      }
    }
    return best;
  }

 private:
  std::array<long, 3> cell_of(Vec3 p) const {
    return {static_cast<long>(std::floor(p.x / cell_)), static_cast<long>(std::floor(p.y / cell_)),
            static_cast<long>(std::floor(p.z / cell_))};
  }
  static std::uint64_t key(const std::array<long, 3>& c) {
    constexpr long kBias = 1 << 20;
    return static_cast<std::uint64_t>(c[0] + kBias) |
           (static_cast<std::uint64_t>(c[1] + kBias) << 21U) |
           (static_cast<std::uint64_t>(c[2] + kBias) << 42U);
  }
  // Ericson, Real-Time Collision Detection, 5.1.5.
  static Vec3 closest_on_triangle(Vec3 p, Vec3 a, Vec3 b, Vec3 c) {
    const Vec3 ab = b - a;
    const Vec3 ac = c - a;
    const Vec3 ap = p - a;
    const double d1 = dot(ab, ap);
    const double d2 = dot(ac, ap);
    if (d1 <= 0 && d2 <= 0) {
      return a;
    }
    const Vec3 bp = p - b;
    const double d3 = dot(ab, bp);
    const double d4 = dot(ac, bp);
    if (d3 >= 0 && d4 <= d3) {
      return b;
    }
    const double vc = (d1 * d4) - (d3 * d2);
    if (vc <= 0 && d1 >= 0 && d3 <= 0) {
      return a + (ab * (d1 / (d1 - d3)));
    }
    const Vec3 cp = p - c;
    const double d5 = dot(ab, cp);
    const double d6 = dot(ac, cp);
    if (d6 >= 0 && d5 <= d6) {
      return c;
    }
    const double vb = (d5 * d2) - (d1 * d6);
    if (vb <= 0 && d2 >= 0 && d6 <= 0) {
      return a + (ac * (d2 / (d2 - d6)));
    }
    const double va = (d3 * d6) - (d5 * d4);
    if (va <= 0 && (d4 - d3) >= 0 && (d5 - d6) >= 0) {
      return b + ((c - b) * ((d4 - d3) / ((d4 - d3) + (d5 - d6))));
    }
    const double denom = 1.0 / (va + vb + vc);
    return a + (ab * (vb * denom)) + (ac * (vc * denom));
  }

  const fe::scanner::TriangleMesh& mesh_;
  double cell_;
  std::unordered_map<std::uint64_t, std::vector<std::uint32_t>> grid_;
};

// One frame through the P2 functions: laser points and markers in the left camera frame, the
// truth pose and the truth laser points (left camera frame).
struct PipelineFrame {
  Points3D points;
  fe::scanner::Markers3D markers;
  RigidTransform truth;
  std::vector<Vec3> truth_points;
};

std::vector<PipelineFrame> pipeline_frames(const fe::scanner::Simulator& sim, std::size_t count) {
  std::vector<PipelineFrame> frames(count);
  const unsigned threads = std::max(1U, std::thread::hardware_concurrency());
  std::vector<std::thread> pool;
  std::vector<fe::Status> errors(threads);
  for (unsigned t = 0; t < threads; ++t) {
    pool.emplace_back([&, t] {
      fe::scanner::StereoFrame image;
      for (std::size_t i = t; i < count; i += threads) {
        fe::Status s = sim.render(i, image);
        fe::scanner::Stripes2D left;
        fe::scanner::Stripes2D right;
        left.frame = i;
        right.frame = i;
        left.camera = fe::scanner::kLeftCamera;
        right.camera = fe::scanner::kRightCamera;
        fe::scanner::Markers2D m2;
        m2.frame = i;
        m2.width = image.left.width();
        m2.height = image.left.height();
        if (s.ok()) {
          s = fe::scanner::extract_stripes(image.left.view(), {}, left);
        }
        if (s.ok()) {
          s = fe::scanner::extract_stripes(image.right.view(), {}, right);
        }
        if (s.ok()) {
          s = fe::scanner::detect_markers(image.left.view(), {}, m2.left);
        }
        if (s.ok()) {
          s = fe::scanner::detect_markers(image.right.view(), {}, m2.right);
        }
        if (s.ok()) {
          s = fe::scanner::reconstruct_laser(sim.calibration(), left, right, m2, {},
                                             frames[i].points);
        }
        if (s.ok()) {
          s = fe::scanner::reconstruct_markers(sim.calibration(), m2, {}, frames[i].markers);
        }
        frames[i].truth = image.truth.world_from_left;
        for (const fe::scanner::LaserPointTruth& p : image.truth.laser_points) {
          frames[i].truth_points.push_back(p.point_left);
        }
        if (!s.ok() && errors[t].ok()) {
          errors[t] = s;
        }
      }
    });
  }
  for (std::thread& t : pool) {
    t.join();
  }
  for (const fe::Status& s : errors) {
    REQUIRE_MESSAGE(s.ok(), s.to_string());
  }
  return frames;
}

// The rigid transform that best maps the estimated camera poses onto the truth (as in
// scanner_tracking_test): Kabsch over each camera centre and three points 100 mm along its axes.
RigidTransform align_trajectory(const std::vector<RigidTransform>& estimates,
                                const std::vector<RigidTransform>& truths) {
  std::vector<Vec3> source;
  std::vector<Vec3> target;
  const std::array<Vec3, 4> axes = {Vec3{0, 0, 0}, Vec3{100, 0, 0}, Vec3{0, 100, 0},
                                    Vec3{0, 0, 100}};
  for (std::size_t i = 0; i < estimates.size(); ++i) {
    for (const Vec3& a : axes) {
      source.push_back(estimates[i].apply(a));
      target.push_back(truths[i].apply(a));
    }
  }
  const fe::Result<RigidTransform> t = fe::scanner::kabsch(source, target);
  REQUIRE(t.ok());
  return *t;
}

// Voxel means within this distance of the mesh are inliers; distances are capped at kFar.
constexpr double kInlierMm = 0.5;
constexpr double kFar = 50.0;

struct PreviewAccuracy {
  std::size_t voxels = 0;
  // Distance of every voxel mean to the mesh (capped at kFar), and of the inliers (<= 0.5 mm).
  scan_eval::Distribution distance;
  scan_eval::Distribution inlier_distance;
  std::size_t outliers = 0;
  double nearest_outlier = 1e300;
  // Voxels seen in at least 3 frames, and their outliers.
  std::size_t multi_frame = 0;
  std::size_t multi_frame_outliers = 0;
  // Normal error of the inliers that have a normal.
  std::size_t with_normal = 0;
  scan_eval::Distribution normal_deg;
  double coverage = 0;
  double fuse_ms_median = 0;
  double fuse_ms_p95 = 0;
};

PreviewAccuracy evaluate_preview(const std::vector<PipelineFrame>& frames,
                                 const std::vector<FramePose>& poses,
                                 const RigidTransform& truth_from_world, const MeshDistance& mesh,
                                 int normal_radius) {
  fe::scanner::PreviewFusionOptions options;
  options.normal_radius = normal_radius;
  PreviewFusion fusion(options);
  PreviewDelta delta;
  scan_eval::Distribution fuse_ms;
  for (std::size_t i = 0; i < frames.size(); ++i) {
    const auto t0 = std::chrono::steady_clock::now();
    fusion.integrate(poses[i], frames[i].points);
    fusion.take_delta(delta);
    fuse_ms.add(
        std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count());
  }
  PreviewAccuracy a;
  a.fuse_ms_median = fuse_ms.median();
  a.fuse_ms_p95 = fuse_ms.quantile(0.95);
  // Voxel positions in the truth frame, hashed at 0.5 mm for the coverage lookup.
  std::unordered_map<std::uint64_t, std::vector<Vec3>> cells;
  const auto cell_key = [](Vec3 p) {
    constexpr long kBias = 1 << 20;
    return static_cast<std::uint64_t>(static_cast<long>(std::floor(p.x / 0.5)) + kBias) |
           (static_cast<std::uint64_t>(static_cast<long>(std::floor(p.y / 0.5)) + kBias) << 21U) |
           (static_cast<std::uint64_t>(static_cast<long>(std::floor(p.z / 0.5)) + kBias) << 42U);
  };
  for (const PreviewBlock& b : snapshot(fusion)) {
    for (const PreviewVoxel& v : b.voxels) {
      const Vec3 p = truth_from_world.apply(Vec3{v.position[0], v.position[1], v.position[2]});
      Vec3 surface_normal;
      const double d = std::min(mesh.distance(p, surface_normal, 12), kFar);
      ++a.voxels;
      a.distance.add(d);
      const bool outlier = d > kInlierMm;
      a.multi_frame += v.frames >= 3 ? 1 : 0;
      if (outlier) {
        ++a.outliers;
        a.nearest_outlier = std::min(a.nearest_outlier, d);
        a.multi_frame_outliers += v.frames >= 3 ? 1 : 0;
        continue;
      }
      a.inlier_distance.add(d);
      const Vec3 n{v.normal[0], v.normal[1], v.normal[2]};
      if (norm(n) > 0) {
        ++a.with_normal;
        const Vec3 nt = truth_from_world.rotation * n;
        a.normal_deg.add(std::acos(std::clamp(dot(nt, surface_normal), -1.0, 1.0)) * 180.0 /
                         scan_eval::kPi);
      }
      cells[cell_key(p)].push_back(p);
    }
  }
  // Coverage: truth laser samples of the posed frames (every 4th) with a voxel mean within
  // 0.5 mm.
  std::size_t samples = 0;
  std::size_t covered = 0;
  for (std::size_t i = 0; i < frames.size(); ++i) {
    if (poses[i].status == TrackingStatus::Lost) {
      continue;
    }
    for (std::size_t k = 0; k < frames[i].truth_points.size(); k += 4) {
      const Vec3 p = frames[i].truth.apply(frames[i].truth_points[k]);
      ++samples;
      bool hit = false;
      for (int dz = -1; dz <= 1 && !hit; ++dz) {
        for (int dy = -1; dy <= 1 && !hit; ++dy) {
          for (int dx = -1; dx <= 1 && !hit; ++dx) {
            const auto found = cells.find(cell_key(p + Vec3{dx * 0.5, dy * 0.5, dz * 0.5}));
            if (found == cells.end()) {
              continue;
            }
            for (const Vec3& q : found->second) {
              if (norm(q - p) <= 0.5) {
                hit = true;
                break;
              }
            }
          }
        }
      }
      covered += hit ? 1 : 0;
    }
  }
  a.coverage = samples > 0 ? static_cast<double>(covered) / static_cast<double>(samples) : 0;
  return a;
}

void print_accuracy(const char* label, const PreviewAccuracy& a) {
  const auto percent = [](std::size_t part, std::size_t whole) {
    return 100.0 * static_cast<double>(part) / static_cast<double>(std::max<std::size_t>(1, whole));
  };
  std::printf(
      "  %s: %zu voxels\n"
      "    inliers (<= 0.5 mm): rms %.4f median %.4f p95 %.4f max %.4f mm\n"
      "    outliers: %zu (%.2f %%), nearest %.2f mm; all voxels rms %.3f mm (distance capped at "
      "%.0f mm); seen in >= 3 frames: %zu voxels, %zu outliers (%.2f %%)\n"
      "    normals: %zu of %zu inliers (%.1f %%), error median %.2f p95 %.2f deg, > 30 deg "
      "%.2f %%\n"
      "    coverage %.2f %%; fusion median %.3f p95 %.3f ms\n",
      label, a.voxels, a.inlier_distance.rms(), a.inlier_distance.median(),
      a.inlier_distance.quantile(0.95), a.inlier_distance.max(), a.outliers,
      percent(a.outliers, a.voxels), a.nearest_outlier, a.distance.rms(), kFar, a.multi_frame,
      a.multi_frame_outliers, percent(a.multi_frame_outliers, a.multi_frame), a.with_normal,
      a.inlier_distance.size(), percent(a.with_normal, a.inlier_distance.size()),
      a.normal_deg.median(), a.normal_deg.quantile(0.95),
      percent(a.normal_deg.count_above(30), a.normal_deg.size()), 100.0 * a.coverage,
      a.fuse_ms_median, a.fuse_ms_p95);
}

}  // namespace

TEST_CASE("preview accuracy through the image pipeline" * doctest::test_suite("accuracy")) {
  // As scanner_tracking_test: test_part, 1600 x 1200, sigma 2, 240 frames at 30 fps (144 degrees
  // of the orbit).
  constexpr std::size_t kFrames = 240;
  fe::scanner::SimulatorConfig config;
  config.scene = fe::scanner::ScenePreset::TestPart;
  config.fps = 30;
  config.noise_sigma = 2;
  fe::Result<fe::scanner::Simulator> sim = fe::scanner::Simulator::create(config);
  REQUIRE(sim.ok());
  const std::vector<PipelineFrame> frames = pipeline_frames(*sim, kFrames);

  fe::scanner::MarkerTracker tracker;
  std::vector<FramePose> poses(kFrames);
  std::vector<RigidTransform> estimates;
  std::vector<RigidTransform> truths;
  std::size_t points = 0;
  for (std::size_t i = 0; i < kFrames; ++i) {
    tracker.track(frames[i].markers, poses[i]);
    points += frames[i].points.points.size();
    if (poses[i].status != TrackingStatus::Lost) {
      estimates.push_back(poses[i].world_from_camera);
      truths.push_back(frames[i].truth);
    }
  }
  REQUIRE(estimates.size() >= kFrames * 9 / 10);
  const RigidTransform truth_from_world = align_trajectory(estimates, truths);
  const MeshDistance mesh(sim->mesh());
  std::printf(
      "preview accuracy (test_part, 1600x1200, sigma 2, %zu frames, %zu posed, %zu points "
      "per frame, 0.5 mm voxels)\n",
      kFrames, estimates.size(), points / kFrames);
  const PreviewAccuracy r1 = evaluate_preview(frames, poses, truth_from_world, mesh, 1);
  print_accuracy("normal_radius 1 (3x3x3)", r1);
  const PreviewAccuracy r2 = evaluate_preview(frames, poses, truth_from_world, mesh, 2);
  print_accuracy("normal_radius 2 (5x5x5)", r2);

  // Thresholds from the measured values (scanner/README.md): inlier rms 0.0081 mm, p95
  // 0.0113 mm; 1.68 % outliers, all 17 mm or more off the surface (wrong laser planes at
  // occlusions, design §2.4 S-2: consistent over several frames, so neither the weight nor the
  // frame count separates them; the outlier filter of Finalize removes them); normals on 93.9 %
  // of the inliers, median 0.25 deg, p95 1.94 deg; coverage 92.8 %.
  CHECK(r1.inlier_distance.rms() < 0.03);
  CHECK(r1.inlier_distance.quantile(0.95) < 0.05);
  CHECK(r1.outliers < r1.voxels * 25 / 1000);
  CHECK(r1.nearest_outlier > 5.0);
  CHECK(r1.with_normal >= r1.inlier_distance.size() * 9 / 10);
  CHECK(r1.normal_deg.median() < 2.0);
  CHECK(r1.normal_deg.quantile(0.95) < 10.0);
  CHECK(r1.coverage > 0.9);
}
