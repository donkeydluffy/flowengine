// Fragments (record precision, encoding, store, fusion), the tracker's freeze exports, and the
// Finalize functions: merge, outlier filter, Marching Cubes table and mesher.
#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <map>
#include <string>
#include <utility>
#include <vector>

#include "flowengine/status.h"

#include "doctest/doctest.h"
#include "flowengine_scanner/evaluation.h"
#include "flowengine_scanner/finalize.h"
#include "flowengine_scanner/fragments.h"
#include "flowengine_scanner/geometry.h"
#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/mesh.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/random.h"
#include "flowengine_scanner/simulator.h"
#include "flowengine_scanner/tracking.h"
#include "scanner_eval.h"

namespace {

using fe::scanner::Cloud;
using fe::scanner::Fragment;
using fe::scanner::FragmentFusion;
using fe::scanner::FragmentOptions;
using fe::scanner::PosedFrame;
using fe::scanner::RigidTransform;
using fe::scanner::TrackingStatus;
using fe::scanner::TriangleMesh;
using fe::scanner::Vec3;

std::string temp_path(const std::string& name) {
  return (std::filesystem::temp_directory_path() / ("fe-scan-finalize-" + name)).string();
}

// A posed frame: `points` (camera frame = world frame with an identity pose) seen with markers
// `ids`.
PosedFrame posed(std::uint64_t frame, const std::vector<Vec3>& points,
                 const std::vector<std::uint32_t>& ids, std::uint32_t epoch = 0,
                 TrackingStatus status = TrackingStatus::Ok) {
  PosedFrame f;
  f.pose.frame = frame;
  f.pose.status = status;
  f.pose.world_epoch = epoch;
  f.pose.marker_ids = ids;
  f.pose.inliers = static_cast<std::uint32_t>(ids.size());
  f.points.frame = frame;
  for (const Vec3& p : points) {
    f.points.points.push_back({p, 0, 0.001});
  }
  f.markers.frame = frame;
  f.markers.markers.resize(ids.size());
  for (std::size_t i = 0; i < ids.size(); ++i) {
    f.markers.markers[i].center = Vec3{10.0 * static_cast<double>(ids[i]), 0, 300};
  }
  return f;
}

// Points on the plane z = 300 in [0, size) x [0, size), `step` apart.
std::vector<Vec3> plane_points(double size, double step, double x0 = 0) {
  std::vector<Vec3> points;
  for (double y = 0; y < size; y += step) {
    for (double x = x0; x < x0 + size; x += step) {
      points.push_back({x, y, 300});
    }
  }
  return points;
}

std::vector<Fragment> drain(FragmentFusion& fusion, std::size_t max_blocks = 1U << 30U) {
  std::vector<Fragment> out;
  Fragment f;
  for (;;) {
    if (fusion.finish_step(max_blocks, f)) {
      out.push_back(f);
    } else if (!fusion.has_pending()) {
      return out;
    }
  }
}

}  // namespace

TEST_CASE("fragment records: position and view precision") {
  // Measured precision loss of the 12-byte record (scanner/README.md).
  fe::scanner::Rng rng(7);
  for (const double voxel : {0.5, 0.2, 0.1}) {
    const double extent = fe::scanner::kRecordBlockSide * voxel;
    double worst = 0;
    double worst_view = 0;
    for (int i = 0; i < 20000; ++i) {
      const std::array<std::int32_t, 3> coord = {static_cast<std::int32_t>(rng.uniform(-50, 50)),
                                                 -3, 7};
      const Vec3 p{(coord[0] + rng.uniform()) * extent, (coord[1] + rng.uniform()) * extent,
                   (coord[2] + rng.uniform()) * extent};
      const Vec3 view = fe::scanner::normalized(Vec3{rng.normal(), rng.normal(), rng.normal()});
      const fe::scanner::FragmentRecord r = fe::scanner::make_record(p, view, 12.6, coord, voxel);
      const fe::scanner::DecodedRecord d = fe::scanner::decode_record(r, coord, voxel);
      worst = std::max(worst, norm(d.position - p));
      worst_view = std::max(worst_view, std::acos(std::clamp(dot(d.view, view), -1.0, 1.0)));
      CHECK(d.weight == doctest::Approx(13));
    }
    // Quantisation step extent / 65536 per axis: half of it, times sqrt(3), at most.
    CHECK(worst <= 0.5 * std::sqrt(3.0) * extent / 65536.0 * 1.0001);
    CHECK(worst_view * 180 / scan_eval::kPi < 0.01);
    MESSAGE("voxel " << voxel << " mm: position error max " << worst * 1000 << " um, view "
                     << worst_view * 180 / scan_eval::kPi << " deg");
  }
  // A point outside its block is clamped to the block's boundary.
  const fe::scanner::FragmentRecord r =
      fe::scanner::make_record({100, 0, 0}, {0, 0, 1}, 1, {0, 0, 0}, 0.5);
  CHECK(fe::scanner::decode_record(r, {0, 0, 0}, 0.5).position.x <= 8.0);
}

TEST_CASE("fragments encode, decode and reject damage") {
  FragmentFusion fusion;
  fusion.add(posed(3, plane_points(20, 0.25), {1, 2, 3, 4}), 0);
  fusion.add(posed(4, plane_points(20, 0.25), {1, 2, 3, 4}), 1000);
  REQUIRE(fusion.close());
  const std::vector<Fragment> fragments = drain(fusion);
  REQUIRE(fragments.size() == 1);
  const Fragment& f = fragments[0];
  CHECK(f.first_frame == 3);
  CHECK(f.last_frame == 4);
  CHECK(f.frames == 2);
  REQUIRE(f.markers.size() == 4);
  CHECK(f.markers[0].id == 1);
  CHECK(f.markers[0].observations == 2);
  CHECK(f.markers[0].position.x == doctest::Approx(10));
  // 20 x 20 mm at 0.5 mm: 1600 voxels, four points per frame each.
  CHECK(f.record_count() == 1600);
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_fragment(f);
  const fe::Result<Fragment> back = fe::scanner::decode_fragment(bytes.data(), bytes.size());
  REQUIRE_MESSAGE(back.ok(), back.status().to_string());
  CHECK(fe::scanner::encode_fragment(*back) == bytes);
  for (const std::size_t cut : {std::size_t{0}, std::size_t{10}, bytes.size() - 1}) {
    CHECK_FALSE(fe::scanner::decode_fragment(bytes.data(), cut).ok());
  }
  std::vector<std::uint8_t> bad = bytes;
  bad[0] ^= 0xFFU;
  CHECK_FALSE(fe::scanner::decode_fragment(bad.data(), bad.size()).ok());
}

TEST_CASE("fragment fusion splits by marker set, time, voxel count and epoch") {
  const std::vector<Vec3> patch = plane_points(10, 0.5);
  SUBCASE("marker set") {
    FragmentFusion fusion;
    CHECK_FALSE(fusion.add(posed(0, patch, {1, 2, 3, 4}), 0));
    // Jaccard {1,2,3,4} vs {1,2,3,5}: 3 / 5 >= 0.5, same fragment.
    CHECK_FALSE(fusion.add(posed(1, patch, {1, 2, 3, 5}), 1));
    // {1,2,3,4} vs {3,5,6,7}: 1 / 7, a new fragment.
    CHECK(fusion.add(posed(2, patch, {3, 5, 6, 7}), 2));
    CHECK(fusion.stats().closed_by_markers == 1);
  }
  SUBCASE("time") {
    FragmentOptions options;
    options.max_duration_ns = 100;
    FragmentFusion fusion(options);
    fusion.add(posed(0, patch, {1, 2, 3}), 0);
    CHECK_FALSE(fusion.add(posed(1, patch, {1, 2, 3}), 100));
    CHECK(fusion.add(posed(2, patch, {1, 2, 3}), 101));
    CHECK(fusion.stats().closed_by_time == 1);
  }
  SUBCASE("voxel count") {
    FragmentOptions options;
    options.max_voxels = 300;
    FragmentFusion fusion(options);
    CHECK(fusion.add(posed(0, plane_points(10, 0.5), {1, 2, 3}), 0));  // 400 voxels
    CHECK(fusion.stats().closed_by_voxels == 1);
  }
  SUBCASE("world epoch and lost frames") {
    FragmentFusion fusion;
    fusion.add(posed(0, patch, {1, 2, 3}), 0);
    CHECK_FALSE(fusion.add(posed(1, patch, {}, 0, TrackingStatus::Lost), 1));
    CHECK(fusion.add(posed(2, patch, {1, 2, 3}, 1), 2));
    CHECK(fusion.stats().frames_lost == 1);
    CHECK(fusion.stats().closed_by_epoch == 1);
    REQUIRE(fusion.close());
    const std::vector<Fragment> fragments = drain(fusion);
    REQUIRE(fragments.size() == 2);
    CHECK(fragments[0].world_epoch == 0);
    CHECK(fragments[0].frames == 1);
    CHECK(fragments[1].world_epoch == 1);
    CHECK(fragments[1].id == 1);
  }
  SUBCASE("incremental finishing equals finishing at once") {
    FragmentFusion a;
    FragmentFusion b;
    for (FragmentFusion* f : {&a, &b}) {
      f->add(posed(0, plane_points(40, 0.3), {1, 2, 3}), 0);
      f->close();
    }
    const std::vector<Fragment> whole = drain(a);
    std::vector<Fragment> steps = drain(b, 1);
    REQUIRE(whole.size() == 1);
    REQUIRE(steps.size() == 1);
    CHECK(fe::scanner::encode_fragment(whole[0]) == fe::scanner::encode_fragment(steps[0]));
    // A second close while one is pending finishes the first synchronously.
    FragmentFusion c;
    c.add(posed(0, patch, {1, 2, 3}), 0);
    c.add(posed(1, patch, {7, 8, 9}), 1);
    c.add(posed(2, patch, {4, 5, 6}), 2);
    c.close();
    const std::vector<Fragment> three = drain(c, 1);
    REQUIRE(three.size() == 3);
    for (std::uint32_t i = 0; i < 3; ++i) {
      CHECK(three[i].id == i);
      CHECK(three[i].first_frame == i);
    }
  }
}

TEST_CASE("the fragment store appends, indexes, recovers and detects corruption") {
  const std::string path = temp_path("store.bin");
  std::vector<std::vector<std::uint8_t>> payloads;
  FragmentFusion fusion;
  for (std::uint64_t i = 0; i < 3; ++i) {
    const auto id = static_cast<std::uint32_t>(10 * i);
    fusion.add(
        posed(i, plane_points(8, 0.5, 20.0 * static_cast<double>(i)), {id + 1, id + 2, id + 3}),
        static_cast<std::int64_t>(i));
  }
  fusion.close();
  for (const Fragment& f : drain(fusion)) {
    payloads.push_back(fe::scanner::encode_fragment(f));
  }
  REQUIRE(payloads.size() == 3);
  {
    fe::scanner::FragmentStoreWriter writer;
    REQUIRE(writer.open(path).ok());
    for (const auto& p : payloads) {
      REQUIRE(writer.append(p.data(), p.size()).ok());
    }
    CHECK_FALSE(writer.append(payloads[0].data(), 5).ok());  // not a fragment
    // Unfinished: open() needs the footer, recover() finds every entry.
    CHECK(fe::scanner::FragmentStoreReader::open(path).status().code() == fe::StatusCode::DataLoss);
    const fe::Result<fe::scanner::FragmentStoreReader> partial =
        fe::scanner::FragmentStoreReader::recover(path);
    REQUIRE(partial.ok());
    CHECK(partial->index().size() == 3);
    REQUIRE(writer.finish().ok());
  }
  fe::Result<fe::scanner::FragmentStoreReader> reader =
      fe::scanner::FragmentStoreReader::open(path);
  REQUIRE_MESSAGE(reader.ok(), reader.status().to_string());
  REQUIRE(reader->index().size() == 3);
  for (std::size_t i = 0; i < 3; ++i) {
    const fe::Result<std::vector<std::uint8_t>> bytes = reader->read(i);
    REQUIRE(bytes.ok());
    CHECK(*bytes == payloads[i]);
    CHECK(reader->index()[i].id == i);
  }
  fe::Result<std::vector<std::uint8_t>> file = fe::scanner::read_file(path);
  REQUIRE(file.ok());
  // A crash in the middle of the third entry: recover() keeps the first two.
  const std::size_t cut = reader->index()[2].offset + 10;
  REQUIRE(fe::scanner::write_file(path, std::vector<std::uint8_t>(
                                            file->begin(), file->begin() + static_cast<long>(cut)))
              .ok());
  const fe::Result<fe::scanner::FragmentStoreReader> recovered =
      fe::scanner::FragmentStoreReader::recover(path);
  REQUIRE(recovered.ok());
  CHECK(recovered->index().size() == 2);
  // A flipped payload byte fails the checksum; a damaged footer fails open().
  std::vector<std::uint8_t> damaged = *file;
  damaged[reader->index()[1].offset + 20] ^= 0x01U;
  REQUIRE(fe::scanner::write_file(path, damaged).ok());
  fe::Result<fe::scanner::FragmentStoreReader> again = fe::scanner::FragmentStoreReader::open(path);
  REQUIRE(again.ok());
  CHECK(again->read(1).status().code() == fe::StatusCode::DataLoss);
  CHECK(fe::scanner::FragmentStoreReader::recover(path)->index().size() == 1);
  damaged = *file;
  damaged[damaged.size() - 3] ^= 0x01U;
  REQUIRE(fe::scanner::write_file(path, damaged).ok());
  CHECK(fe::scanner::FragmentStoreReader::open(path).status().code() == fe::StatusCode::DataLoss);
  std::filesystem::remove(path);
  CHECK(fe::scanner::FragmentStoreReader::open(path).status().code() == fe::StatusCode::NotFound);
}

TEST_CASE("the tracker's freeze exports round-trip and restore its state") {
  fe::scanner::SimulatorConfig config;
  config.fps = 30;
  const fe::Result<fe::scanner::Simulator> sim = fe::scanner::Simulator::create(config);
  REQUIRE(sim.ok());
  fe::scanner::MarkerTracker tracker;
  fe::scanner::FramePose pose;
  for (std::uint64_t i = 0; i < 30; ++i) {
    tracker.track(scan_eval::synthetic_markers(*sim, i, i, 0.005, nullptr), pose);
  }
  REQUIRE(!tracker.keyframes().empty());
  const std::vector<std::uint8_t> map =
      fe::scanner::encode_marker_map({tracker.world_epoch(), tracker.markers()});
  const std::vector<std::uint8_t> obs =
      fe::scanner::encode_marker_obs({tracker.world_epoch(), tracker.keyframes()});
  fe::Result<fe::scanner::MarkerMapExport> m =
      fe::scanner::decode_marker_map(map.data(), map.size());
  fe::Result<fe::scanner::MarkerObsExport> o =
      fe::scanner::decode_marker_obs(obs.data(), obs.size());
  REQUIRE(m.ok());
  REQUIRE(o.ok());
  CHECK(fe::scanner::encode_marker_map(*m) == map);
  CHECK(fe::scanner::encode_marker_obs(*o) == obs);
  CHECK_FALSE(fe::scanner::decode_marker_map(map.data(), map.size() - 1).ok());
  CHECK_FALSE(fe::scanner::decode_marker_obs(obs.data(), obs.size() - 1).ok());
  fe::scanner::MarkerTracker restored;
  REQUIRE(restored.restore(m->world_epoch, m->markers, o->keyframes).ok());
  CHECK(restored.confirmed_count() == tracker.confirmed_count());
  // Both continue with the same pose.
  fe::scanner::FramePose a;
  fe::scanner::FramePose b;
  const fe::scanner::Markers3D next = scan_eval::synthetic_markers(*sim, 30, 30, 0.005, nullptr);
  tracker.track(next, a);
  restored.track(next, b);
  CHECK(b.status != TrackingStatus::Lost);
  CHECK(norm(a.world_from_camera.translation - b.world_from_camera.translation) < 0.05);
  // Marker IDs must be 0, 1, 2, ...
  std::vector<fe::scanner::MapMarker> gap = m->markers;
  gap[0].id = 5;
  CHECK_FALSE(restored.restore(0, gap, {}).ok());
}

TEST_CASE("merge: corrections move records, overlapping fragments share voxels") {
  FragmentFusion fusion;
  fusion.add(posed(0, plane_points(10, 0.25), {1, 2, 3}), 0);
  fusion.add(posed(1, plane_points(10, 0.25), {7, 8, 9}), 1);
  fusion.close();
  const std::vector<Fragment> fragments = drain(fusion);
  REQUIRE(fragments.size() == 2);
  fe::scanner::CloudMerger merger(0.5);
  for (const Fragment& f : fragments) {
    merger.add(f, RigidTransform{});
  }
  const Cloud cloud = merger.finish();
  CHECK(merger.stats().fragments == 2);
  CHECK(merger.stats().records == 800);
  CHECK(cloud.voxel_count() == 400);
  std::size_t with_normal = 0;
  for (const auto& b : cloud.blocks) {
    for (const auto& v : b.voxels) {
      CHECK(v.frames == 2);  // support: both fragments
      CHECK(v.weight == doctest::Approx(8));
      CHECK(v.position[2] == doctest::Approx(300).epsilon(1e-6));
      // Normals towards the sensor (view direction from the origin: -z).
      if (v.normal[2] != 0) {
        ++with_normal;
        CHECK(v.normal[2] < -0.99);
      }
    }
  }
  CHECK(with_normal > 350);
  // A translation correction moves the cloud.
  fe::scanner::CloudMerger shifted(0.5);
  RigidTransform t;
  t.translation = {0, 0, 5};
  shifted.add(fragments[0], t);
  const Cloud moved = shifted.finish();
  CHECK(moved.blocks.front().voxels.front().position[2] == doctest::Approx(305).epsilon(1e-6));
  // The cloud encoding round-trips.
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_cloud(cloud);
  const fe::Result<Cloud> back = fe::scanner::decode_cloud(bytes.data(), bytes.size());
  REQUIRE(back.ok());
  CHECK(fe::scanner::encode_cloud(*back) == bytes);
  fe::scanner::FragmentCorrection c;
  c.fragment_id = 4;
  c.index = 2;
  c.world_epoch = 1;
  c.corrected_from_world.translation = {1, 2, 3};
  const std::vector<std::uint8_t> cb = fe::scanner::encode_fragment_correction(c);
  const fe::Result<fe::scanner::FragmentCorrection> cd =
      fe::scanner::decode_fragment_correction(cb.data(), cb.size());
  REQUIRE(cd.ok());
  CHECK(cd->fragment_id == 4);
  CHECK(cd->corrected_from_world.translation.z == 3);
}

TEST_CASE("merge: a nearly linear stripe gets no normal, a plane does") {
  // One voxel per point at 0.5 mm. The stripe: two rows of voxels along x whose means are
  // 0.1 mm apart across it; a voxel's 3 x 3 x 3 normal cells hold up to 6 of them, a second
  // eigenvalue 0.015 (inside) to 0.04 (ends) times the largest.
  std::vector<Vec3> stripe;
  for (int i = 0; i < 8; ++i) {
    const double x = 0.25 + (0.5 * i);
    stripe.push_back({x, 0.45, 300});
    stripe.push_back({x, 0.55, 300});
  }
  const auto merged = [](const std::vector<Vec3>& points, const fe::scanner::MergeOptions& o) {
    FragmentFusion fusion;
    fusion.add(posed(0, points, {1, 2, 3}), 0);
    fusion.close();
    fe::scanner::CloudMerger merger(0.5);
    for (const Fragment& f : drain(fusion)) {
      merger.add(f, RigidTransform{});
    }
    merger.finish(o);
    CHECK(merger.stats().voxels == points.size());
    return merger.stats().with_normal;
  };
  const fe::scanner::MergeOptions strict{0};
  fe::scanner::MergeOptions preview_gate{0};
  preview_gate.normal_line_ratio = 0.01;
  CHECK(strict.normal_line_ratio == 0.1);
  CHECK(merged(stripe, strict) == 0);
  CHECK(merged(stripe, preview_gate) == stripe.size());
  const std::vector<Vec3> plane = plane_points(4, 0.5, 0.25);
  CHECK(merged(plane, strict) == plane.size());
  CHECK(merged(plane, preview_gate) == plane.size());
}

TEST_CASE("boundary hops: rings of an open grid, none on a closed sphere") {
  // 8 x 8 cells: rings of 32, 24, 16 and 8 vertices around the centre one.
  const TriangleMesh plane = fe::scanner::make_plane(8, 8, 8);
  const std::vector<std::uint32_t> hops = fe::scanner::boundary_hops(plane, 2);
  REQUIRE(hops.size() == 81);
  std::array<std::size_t, 4> count{};
  for (const std::uint32_t h : hops) {
    REQUIRE(h <= 3);
    ++count[h];
  }
  CHECK(count == std::array<std::size_t, 4>{32, 24, 16, 9});
  const TriangleMesh sphere = fe::scanner::make_sphere({0, 0, 0}, 10, 8, 12);
  for (const std::uint32_t h : fe::scanner::boundary_hops(sphere, 2)) {
    CHECK(h == 3);
  }
}

namespace {

// A cloud of the voxels of `points` (normal +z).
Cloud cloud_of(const std::vector<Vec3>& points, double voxel) {
  std::map<std::array<std::int64_t, 3>, Vec3> voxels;
  for (const Vec3& p : points) {
    voxels[{static_cast<std::int64_t>(std::floor(p.x / voxel)),
            static_cast<std::int64_t>(std::floor(p.y / voxel)),
            static_cast<std::int64_t>(std::floor(p.z / voxel))}] = p;
  }
  // By (z, y, x).
  std::map<std::array<std::int32_t, 3>, fe::scanner::PreviewBlock> blocks;
  for (const auto& [c, p] : voxels) {
    const std::array<std::int32_t, 3> bc = {
        static_cast<std::int32_t>(fe::scanner::floor_div(c[0], 8)),
        static_cast<std::int32_t>(fe::scanner::floor_div(c[1], 8)),
        static_cast<std::int32_t>(fe::scanner::floor_div(c[2], 8))};
    fe::scanner::PreviewBlock& b = blocks[{bc[2], bc[1], bc[0]}];
    b.coord = bc;
    fe::scanner::PreviewVoxel v;
    v.index = static_cast<std::uint16_t>((c[0] - (bc[0] * 8)) + (8 * (c[1] - (bc[1] * 8))) +
                                         (64 * (c[2] - (bc[2] * 8))));
    v.position = {static_cast<float>(p.x), static_cast<float>(p.y), static_cast<float>(p.z)};
    v.normal = {0, 0, 1};
    v.weight = 4;
    b.voxels.push_back(v);
  }
  Cloud cloud;
  cloud.voxel_mm = voxel;
  for (auto& [c, b] : blocks) {
    std::sort(b.voxels.begin(), b.voxels.end(),
              [](const auto& x, const auto& y) { return x.index < y.index; });
    cloud.blocks.push_back(std::move(b));
  }
  return cloud;
}

// Sorts a cloud's blocks by (z, y, x).
void sort_blocks(Cloud& cloud) {
  std::sort(cloud.blocks.begin(), cloud.blocks.end(), [](const auto& a, const auto& b) {
    return std::array<std::int32_t, 3>{a.coord[2], a.coord[1], a.coord[0]} <
           std::array<std::int32_t, 3>{b.coord[2], b.coord[1], b.coord[0]};
  });
}

}  // namespace

TEST_CASE("the outlier filter removes small sheets off the surface at any resolution") {
  for (const double voxel : {0.5, 0.2}) {
    std::vector<Vec3> points = plane_points(60, voxel / 2);
    // A ghost sheet 17 mm above the surface (3 x 3 mm), and a sparse line of stripes on the
    // surface (stripes 1 mm apart must stay linked to it).
    for (const Vec3& p : plane_points(3, voxel / 2)) {
      points.push_back(p + Vec3{20, 20, 17});
    }
    for (double x = 0; x < 30; x += 1.0) {
      for (double y = 60; y < 70; y += voxel / 2) {
        points.push_back({x, y, 300});
      }
    }
    const Cloud in = cloud_of(points, voxel);
    std::uint64_t ghost = 0;
    for (const auto& b : in.blocks) {
      for (const auto& v : b.voxels) {
        ghost += v.position[2] > 301 ? 1 : 0;
      }
    }
    REQUIRE(ghost > 0);
    fe::scanner::OutlierStats stats;
    const Cloud out = fe::scanner::filter_outliers(in, {}, stats);
    CHECK(stats.removed == ghost);
    CHECK(stats.kept + stats.removed == stats.input);
    CHECK(stats.components == 2);
    for (const auto& b : out.blocks) {
      for (const auto& v : b.voxels) {
        CHECK(v.position[2] < 301);
      }
    }
  }
  fe::scanner::OutlierOptions bad;
  bad.cell_mm = 0;
  CHECK_FALSE(fe::scanner::validate_outlier_options(bad).ok());
}

namespace {

struct EdgeCounts {
  std::size_t edges = 0;
  std::size_t boundary = 0;
  std::size_t non_manifold = 0;
  // Interior edges whose two triangles traverse it in the same direction.
  std::size_t misoriented = 0;
};

EdgeCounts edge_counts(const TriangleMesh& mesh) {
  std::map<std::pair<std::uint32_t, std::uint32_t>, std::pair<int, int>> edges;
  for (const auto& t : mesh.triangles) {
    for (int e = 0; e < 3; ++e) {
      const std::uint32_t a = t[static_cast<std::size_t>(e)];
      const std::uint32_t b = t[static_cast<std::size_t>((e + 1) % 3)];
      auto& count = edges[{std::min(a, b), std::max(a, b)}];
      (a < b ? count.first : count.second) += 1;
    }
  }
  EdgeCounts c;
  c.edges = edges.size();
  for (const auto& [key, count] : edges) {
    const int n = count.first + count.second;
    c.boundary += n == 1 ? 1 : 0;
    c.non_manifold += n > 2 ? 1 : 0;
    c.misoriented += n == 2 && (count.first != 1) ? 1 : 0;
  }
  return c;
}

}  // namespace

TEST_CASE("Marching Cubes table: crossed edges only, consistent across shared faces") {
  const fe::scanner::MarchingCubesTable& table = fe::scanner::marching_cubes_table();
  for (int config = 0; config < 256; ++config) {
    const auto& row = table[static_cast<std::size_t>(config)];
    std::array<int, 12> used{};
    std::size_t k = 0;
    for (; k < row.size() && row[k] >= 0; ++k) {
      ++used[static_cast<std::size_t>(row[k])];
    }
    CHECK(k % 3 == 0);
    CHECK(k < row.size());  // room for the terminator
    for (std::size_t e = 0; e < 12; ++e) {
      const bool a = ((config >> fe::scanner::kCubeEdges[e][0]) & 1) != 0;
      const bool b = ((config >> fe::scanner::kCubeEdges[e][1]) & 1) != 0;
      CHECK((used[e] > 0) == (a != b));
    }
  }
  // Random fields on a grid: every interior edge has two triangles of opposite direction;
  // only edges on the grid's outer faces have one.
  fe::scanner::Rng rng(3);
  std::array<bool, 256> seen{};
  for (int trial = 0; trial < 100; ++trial) {
    constexpr int kN = 9;
    std::vector<double> value(kN * kN * kN);
    for (double& v : value) {
      v = rng.uniform(-1, 1);
    }
    const auto at = [&](int x, int y, int z) {
      return value[static_cast<std::size_t>(x + (kN * (y + (kN * z))))];
    };
    TriangleMesh mesh;
    std::map<std::array<int, 4>, std::uint32_t> vertex_of_edge;
    std::size_t boundary_vertex_edges = 0;
    for (int z = 0; z + 1 < kN; ++z) {
      for (int y = 0; y + 1 < kN; ++y) {
        for (int x = 0; x + 1 < kN; ++x) {
          int config = 0;
          for (int i = 0; i < 8; ++i) {
            config |= at(x + (i & 1), y + ((i >> 1) & 1), z + ((i >> 2) & 1)) < 0 ? 1 << i : 0;
          }
          seen[static_cast<std::size_t>(config)] = true;
          const auto& row = table[static_cast<std::size_t>(config)];
          std::array<std::uint32_t, 3> tri{};
          for (std::size_t k = 0; k < row.size() && row[k] >= 0; ++k) {
            const auto& e = fe::scanner::kCubeEdges[static_cast<std::size_t>(row[k])];
            const int lo = std::min(e[0], e[1]);
            const int axis = (e[0] ^ e[1]) == 1 ? 0 : ((e[0] ^ e[1]) == 2 ? 1 : 2);
            const std::array<int, 4> key = {x + (lo & 1), y + ((lo >> 1) & 1), z + ((lo >> 2) & 1),
                                            axis};
            auto found = vertex_of_edge.find(key);
            if (found == vertex_of_edge.end()) {
              found = vertex_of_edge.emplace(key, static_cast<std::uint32_t>(mesh.vertices.size()))
                          .first;
              mesh.vertices.push_back({static_cast<double>(key[0]), static_cast<double>(key[1]),
                                       static_cast<double>(key[2])});
            }
            tri[k % 3] = found->second;
            if (k % 3 == 2) {
              mesh.triangles.push_back(tri);
            }
          }
        }
      }
    }
    for (const auto& [key, v] : vertex_of_edge) {
      boundary_vertex_edges += key[0] == 0 || key[1] == 0 || key[2] == 0 || key[0] == kN - 1 ||
                                       key[1] == kN - 1 || key[2] == kN - 1
                                   ? 1
                                   : 0;
    }
    const EdgeCounts c = edge_counts(mesh);
    CHECK(c.non_manifold == 0);
    CHECK(c.misoriented == 0);
    CHECK(c.boundary <= 2 * boundary_vertex_edges);
  }
  // Every configuration occurred.
  CHECK(std::count(seen.begin(), seen.end(), true) == 256);
}

TEST_CASE("the mesher closes a sphere: no boundary, manifold, Euler characteristic 2") {
  // Oriented points on a sphere of radius 6 mm (outward normals), spanning several 8^3 blocks.
  const Vec3 centre{1.3, -2.1, 0.7};
  constexpr double kRadius = 6.0;
  for (const double voxel : {0.5, 0.25}) {
    std::vector<Vec3> points;
    const int rings = static_cast<int>(kRadius * scan_eval::kPi / (voxel / 2));
    for (int i = 0; i <= rings; ++i) {
      const double theta = scan_eval::kPi * i / rings;
      const int segments = std::max(1, static_cast<int>(2 * rings * std::sin(theta)));
      for (int j = 0; j < segments; ++j) {
        const double phi = 2 * scan_eval::kPi * j / segments;
        points.push_back(centre + Vec3{kRadius * std::sin(theta) * std::cos(phi),
                                       kRadius * std::sin(theta) * std::sin(phi),
                                       kRadius * std::cos(theta)});
      }
    }
    Cloud cloud = cloud_of(points, voxel);
    for (auto& b : cloud.blocks) {
      for (auto& v : b.voxels) {
        const Vec3 n =
            fe::scanner::normalized(Vec3{v.position[0], v.position[1], v.position[2]} - centre);
        v.normal = {static_cast<float>(n.x), static_cast<float>(n.y), static_cast<float>(n.z)};
      }
    }
    fe::scanner::MeshStats stats;
    const TriangleMesh mesh = fe::scanner::mesh_cloud(cloud, {}, stats);
    REQUIRE(!mesh.triangles.empty());
    const EdgeCounts c = edge_counts(mesh);
    CHECK(c.boundary == 0);
    CHECK(c.non_manifold == 0);
    CHECK(c.misoriented == 0);
    CHECK(static_cast<long>(mesh.vertices.size()) - static_cast<long>(c.edges) +
              static_cast<long>(mesh.triangles.size()) ==
          2);
    CHECK(stats.blocks > 8);
    CHECK(stats.shared_boundary_vertices > 0);
    // Vertices near the sphere; triangles wound outwards (positive volume).
    double worst = 0;
    double volume = 0;
    for (const Vec3& v : mesh.vertices) {
      worst = std::max(worst, std::fabs(norm(v - centre) - kRadius));
    }
    for (const auto& t : mesh.triangles) {
      volume += dot(mesh.vertices[t[0]] - centre,
                    cross(mesh.vertices[t[1]] - centre, mesh.vertices[t[2]] - centre)) /
                6;
    }
    CHECK(worst < voxel / 2);
    CHECK(volume ==
          doctest::Approx(4.0 / 3.0 * scan_eval::kPi * kRadius * kRadius * kRadius).epsilon(0.03));
    MESSAGE("sphere at " << voxel << " mm: " << mesh.vertices.size() << " vertices, worst radial "
                         << worst << " mm");
  }
}

TEST_CASE("the mesher shares vertices across block boundaries: an open plane has no cracks") {
  // A plane crossing many blocks: the only boundary edges are on its outer rim, and no two
  // vertices coincide (each cell edge's vertex is created once).
  Cloud cloud = cloud_of(plane_points(20, 0.25, -10), 0.5);
  fe::scanner::MeshStats stats;
  const TriangleMesh mesh = fe::scanner::mesh_cloud(cloud, {}, stats);
  REQUIRE(!mesh.triangles.empty());
  const EdgeCounts c = edge_counts(mesh);
  CHECK(c.non_manifold == 0);
  CHECK(c.misoriented == 0);
  CHECK(stats.shared_boundary_vertices > 0);
  std::map<std::array<double, 3>, int> positions;
  for (const Vec3& v : mesh.vertices) {
    ++positions[{v.x, v.y, v.z}];
  }
  CHECK(positions.size() == mesh.vertices.size());
  // Boundary edges lie within a band of the plane's rim (x, y in [-10, 10)).
  std::map<std::pair<std::uint32_t, std::uint32_t>, int> edges;
  for (const auto& t : mesh.triangles) {
    for (int e = 0; e < 3; ++e) {
      const std::uint32_t a = t[static_cast<std::size_t>(e)];
      const std::uint32_t b = t[static_cast<std::size_t>((e + 1) % 3)];
      ++edges[{std::min(a, b), std::max(a, b)}];
    }
  }
  for (const auto& [key, n] : edges) {
    if (n != 1) {
      continue;
    }
    const Vec3 m = (mesh.vertices[key.first] + mesh.vertices[key.second]) * 0.5;
    const bool rim = m.x < -9 || m.x > 9 || m.y < 1 || m.y > 19;
    CHECK(rim);
  }
  // Vertices on the plane z = 300.
  for (const Vec3& v : mesh.vertices) {
    CHECK(std::fabs(v.z - 300) < 0.05);
  }
  const std::string path = temp_path("mesh.ply");
  REQUIRE(fe::scanner::write_mesh_ply(path, mesh).ok());
  const fe::Result<TriangleMesh> back = fe::scanner::load_ply(path);
  REQUIRE(back.ok());
  CHECK(back->triangles.size() == mesh.triangles.size());
  std::filesystem::remove(path);
}

TEST_CASE("decoders accept every block coordinate the grid produces") {
  // The lowest voxel voxel_of() returns is -(2^20 - 1): record block -2^16, grid block -2^17.
  Fragment f;
  f.voxel_mm = 0.5;
  fe::scanner::FragmentBlock block;
  block.coord = {-(1 << 16), (1 << 16) - 1, 0};
  block.records.resize(1);
  f.blocks.push_back(block);
  const std::vector<std::uint8_t> bytes = fe::scanner::encode_fragment(f);
  const fe::Result<Fragment> back = fe::scanner::decode_fragment(bytes.data(), bytes.size());
  REQUIRE_MESSAGE(back.ok(), back.status().to_string());
  CHECK(back->blocks[0].coord == block.coord);

  Cloud cloud;
  cloud.voxel_mm = 0.5;
  fe::scanner::PreviewBlock cloud_block;
  cloud_block.coord = {-(1 << 17), (1 << 17) - 1, 0};
  cloud_block.voxels.resize(1);
  cloud.blocks.push_back(cloud_block);
  const std::vector<std::uint8_t> cloud_bytes = fe::scanner::encode_cloud(cloud);
  const fe::Result<Cloud> cloud_back =
      fe::scanner::decode_cloud(cloud_bytes.data(), cloud_bytes.size());
  REQUIRE_MESSAGE(cloud_back.ok(), cloud_back.status().to_string());
  CHECK(cloud_back->blocks[0].coord == cloud_block.coord);
}

TEST_CASE("the mesher keeps edges 2^20 cells apart distinct") {
  // Two patches whose TSDF cells differ by exactly 2^20 along x (0.5 mm cells): a narrower
  // edge key would map the edges of one patch onto the other's vertices.
  const double offset = 262144.0;
  const Cloud left = cloud_of(plane_points(4, 0.25, -offset), 0.5);
  const Cloud right = cloud_of(plane_points(4, 0.25, offset), 0.5);
  Cloud both = left;
  both.blocks.insert(both.blocks.end(), right.blocks.begin(), right.blocks.end());
  sort_blocks(both);
  fe::scanner::MeshStats stats;
  const TriangleMesh mesh_left = fe::scanner::mesh_cloud(left, {}, stats);
  const TriangleMesh mesh_right = fe::scanner::mesh_cloud(right, {}, stats);
  const TriangleMesh mesh = fe::scanner::mesh_cloud(both, {}, stats);
  REQUIRE(!mesh_left.triangles.empty());
  CHECK(mesh.vertices.size() == mesh_left.vertices.size() + mesh_right.vertices.size());
  CHECK(mesh.triangles.size() == mesh_left.triangles.size() + mesh_right.triangles.size());
  std::size_t long_edges = 0;
  for (const auto& t : mesh.triangles) {
    long_edges += norm(mesh.vertices[t[0]] - mesh.vertices[t[1]]) > 5.0 ? 1 : 0;
    long_edges += norm(mesh.vertices[t[0]] - mesh.vertices[t[2]]) > 5.0 ? 1 : 0;
  }
  CHECK(long_edges == 0);
}

namespace {

// Points on a sphere about `step` apart.
std::vector<Vec3> sphere_points(const Vec3& centre, double radius, double step) {
  std::vector<Vec3> points;
  const int rings = static_cast<int>(radius * scan_eval::kPi / step);
  for (int i = 0; i <= rings; ++i) {
    const double theta = scan_eval::kPi * i / rings;
    const int segments = std::max(1, static_cast<int>(2 * rings * std::sin(theta)));
    for (int j = 0; j < segments; ++j) {
      const double phi = 2 * scan_eval::kPi * j / segments;
      points.push_back(centre + Vec3{radius * std::sin(theta) * std::cos(phi),
                                     radius * std::sin(theta) * std::sin(phi),
                                     radius * std::cos(theta)});
    }
  }
  return points;
}

// Two overlapping fragments of a 40 mm plane (z = 300), a sphere above it and a 3 x 3 mm
// island 25 mm above the plane whose centre is a block corner (0.5 mm voxels: 4 mm blocks).
std::vector<Fragment> tile_scene() {
  std::vector<Vec3> points = plane_points(40, 0.25, -20);
  for (const Vec3& p : sphere_points({-8, 28, 306}, 5, 0.25)) {
    points.push_back(p);
  }
  for (const Vec3& p : plane_points(3, 0.25)) {
    points.push_back(p + Vec3{6.5, 6.5, 25});
  }
  FragmentFusion fusion;
  fusion.add(posed(0, points, {1, 2, 3}), 0);
  fusion.add(posed(1, points, {7, 8, 9}), 1);
  fusion.close();
  return drain(fusion);
}

// A mesh as a sink that stops after `limit` vertices.
class CountingSink final : public fe::scanner::MeshSink {
 public:
  fe::Status vertex(const Vec3& /*v*/) override {
    ++vertices;
    return fe::Status{};
  }
  fe::Status triangle(const std::array<std::uint32_t, 3>& /*t*/) override {
    ++triangles;
    return fe::Status{};
  }
  std::uint64_t vertices = 0;
  std::uint64_t triangles = 0;
};

}  // namespace

TEST_CASE("tiles: a many-tile merge equals one tile; an island across tiles is removed") {
  const std::vector<Fragment> fragments = tile_scene();
  REQUIRE(fragments.size() == 2);
  fe::scanner::CloudMerger one(0.5);
  fe::scanner::CloudMerger many(0.5);
  for (const Fragment& f : fragments) {
    one.add(f, RigidTransform{});
    many.add(f, RigidTransform{});
  }
  const Cloud a = one.finish();
  constexpr std::uint64_t kBudget = 2000;
  const Cloud b = many.finish(fe::scanner::MergeOptions{kBudget});
  CHECK(one.stats().tiles == 1);
  CHECK(many.stats().tiles >= 4);
  CHECK(many.stats().max_tile_voxels <= kBudget);
  CHECK(many.stats().fragment_reads > 2);
  CHECK(fe::scanner::encode_cloud(a) == fe::scanner::encode_cloud(b));
  // The island (in four blocks, so in more than one tile's halo) is its own component.
  std::uint64_t island = 0;
  for (const auto& block : b.blocks) {
    for (const auto& v : block.voxels) {
      island += v.position[2] > 320 ? 1 : 0;
    }
  }
  REQUIRE(island > 0);
  fe::scanner::OutlierStats stats;
  const Cloud filtered = fe::scanner::filter_outliers(b, {}, stats);
  CHECK(stats.removed == island);
  CHECK(stats.components == 2);
  for (const auto& block : filtered.blocks) {
    for (const auto& v : block.voxels) {
      CHECK(v.position[2] < 320);
    }
  }
}

TEST_CASE("the outlier filter's largest component is the union of parts linked late") {
  // A U of two 10 x 40 mm arms joined by a base at the far end, and a 40 x 22 mm sheet
  // larger than either arm but smaller than the U; in (z, y, x) order the arms meet last.
  std::vector<Vec3> points;
  const auto rect = [&points](double x0, double x1, double y0, double y1) {
    for (double y = y0; y < y1; y += 0.25) {
      for (double x = x0; x < x1; x += 0.25) {
        points.push_back({x, y, 300});
      }
    }
  };
  rect(0, 10, 0, 40);
  rect(30, 40, 0, 40);
  rect(0, 40, 40, 46);
  rect(100, 140, 0, 22);
  const Cloud in = cloud_of(points, 0.5);
  fe::scanner::OutlierOptions options;
  options.min_component_fraction = 0.9;
  fe::scanner::OutlierStats stats;
  const Cloud out = fe::scanner::filter_outliers(in, options, stats);
  CHECK(stats.components == 2);
  CHECK(stats.largest_component == 1600 + 1600 + 960);
  CHECK(stats.removed == 3520);
  CHECK(stats.largest_removed_component == 3520);
  for (const auto& block : out.blocks) {
    for (const auto& v : block.voxels) {
      CHECK(v.position[0] < 50);
    }
  }
}

TEST_CASE("tiles: a many-tile mesh equals one tile and stays closed across tile corners") {
  // A closed sphere whose centre is a block corner, and an open plane below it.
  const Vec3 centre{4, 4, 316};
  std::vector<Vec3> points = sphere_points(centre, 6, 0.25);
  const std::size_t sphere = points.size();
  for (const Vec3& p : plane_points(20, 0.25, -10)) {
    points.push_back(p);
  }
  Cloud cloud = cloud_of(points, 0.5);
  for (auto& b : cloud.blocks) {
    for (auto& v : b.voxels) {
      const Vec3 p{v.position[0], v.position[1], v.position[2]};
      const Vec3 n = p.z > 305 ? fe::scanner::normalized(p - centre) : Vec3{0, 0, 1};
      v.normal = {static_cast<float>(n.x), static_cast<float>(n.y), static_cast<float>(n.z)};
    }
  }
  REQUIRE(sphere > 0);
  fe::scanner::MeshOptions one;
  one.tile_points = 0;
  fe::scanner::MeshOptions many;
  many.tile_points = 1500;
  fe::scanner::MeshStats one_stats;
  fe::scanner::MeshStats many_stats;
  const TriangleMesh a = fe::scanner::mesh_cloud(cloud, one, one_stats);
  const TriangleMesh b = fe::scanner::mesh_cloud(cloud, many, many_stats);
  CHECK(one_stats.tiles == 1);
  CHECK(many_stats.tiles >= 3);
  CHECK(many_stats.max_tile_points <= 1500);
  CHECK(many_stats.max_carried_edges > 0);
  REQUIRE(!a.triangles.empty());
  REQUIRE(a.vertices.size() == b.vertices.size());
  std::size_t moved = 0;
  for (std::size_t i = 0; i < a.vertices.size(); ++i) {
    const Vec3 d = a.vertices[i] - b.vertices[i];
    moved += d.x != 0 || d.y != 0 || d.z != 0 ? 1 : 0;
  }
  CHECK(moved == 0);
  CHECK(a.triangles == b.triangles);
  CHECK(many_stats.shared_boundary_vertices == one_stats.shared_boundary_vertices);
  const EdgeCounts c = edge_counts(b);
  CHECK(c.non_manifold == 0);
  CHECK(c.misoriented == 0);
  // The sphere's edges are all interior (the only boundary is the plane's rim).
  std::size_t sphere_boundary = 0;
  std::map<std::pair<std::uint32_t, std::uint32_t>, int> edges;
  for (const auto& t : b.triangles) {
    for (int e = 0; e < 3; ++e) {
      const std::uint32_t u = t[static_cast<std::size_t>(e)];
      const std::uint32_t w = t[static_cast<std::size_t>((e + 1) % 3)];
      ++edges[{std::min(u, w), std::max(u, w)}];
    }
  }
  for (const auto& [key, n] : edges) {
    sphere_boundary += n == 1 && b.vertices[key.first].z > 305 ? 1 : 0;
  }
  CHECK(sphere_boundary == 0);
  // Blocks out of (z, y, x) order are refused.
  Cloud unsorted = cloud;
  std::reverse(unsorted.blocks.begin(), unsorted.blocks.end());
  fe::scanner::CloudView view(unsorted);
  CountingSink sink;
  fe::scanner::MeshStats stats;
  const fe::Status refused = fe::scanner::mesh_cloud(view, many, sink, stats);
  CHECK(refused.code() == fe::StatusCode::InvalidArgument);
}

TEST_CASE("tiles: the merge and the mesher stop mid-run when cancelled") {
  const std::vector<Fragment> fragments = tile_scene();
  fe::scanner::TiledMerge merge(0.5);
  for (const Fragment& f : fragments) {
    merge.add(f, RigidTransform{});
  }
  int calls = 0;
  const fe::scanner::CancelCheck after_three = [&calls] { return ++calls > 3; };
  fe::scanner::CloudCollector merged(0.5);
  const fe::Status merge_status =
      merge.run([&fragments](std::size_t i) { return fe::Result<Fragment>(fragments[i]); },
                fe::scanner::MergeOptions{2000}, merged, after_three);
  CHECK(merge_status.code() == fe::StatusCode::Cancelled);
  CHECK(merge.stats().tiles >= 1);
  CHECK(merged.cloud.voxel_count() < merge.voxel_count());

  fe::scanner::CloudMerger full(0.5);
  for (const Fragment& f : fragments) {
    full.add(f, RigidTransform{});
  }
  const Cloud cloud = full.finish();
  fe::scanner::CloudView view(cloud);
  fe::scanner::MeshOptions options;
  options.tile_points = 800;
  CountingSink all;
  fe::scanner::MeshStats all_stats;
  REQUIRE(fe::scanner::mesh_cloud(view, options, all, all_stats).ok());
  REQUIRE(all_stats.tiles > 3);
  calls = 0;
  CountingSink part;
  fe::scanner::MeshStats part_stats;
  const fe::Status mesh_status =
      fe::scanner::mesh_cloud(view, options, part, part_stats, after_three);
  CHECK(mesh_status.code() == fe::StatusCode::Cancelled);
  CHECK(part_stats.tiles < all_stats.tiles);
  CHECK(part.vertices < all.vertices);
}
