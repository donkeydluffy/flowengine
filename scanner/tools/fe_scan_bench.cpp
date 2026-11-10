// fe_scan_bench: per-frame time of the recognition, reconstruction and tracking functions.
//
//   fe_scan_bench [--frames N] [--repeat R] [--workers W] [--width W] [--height H]
//                 [--noise SIGMA] [--scene plane|sphere|box|test_part] [--seed S]
//
// Renders N stereo frames into memory first (the simulator is never timed), then times, per
// frame, what each node's process() computes: extract_stripes() of one camera
// (scan.laser_extract), detect_markers() of both images (scan.marker_detect),
// reconstruct_laser() (scan.laser_recon), reconstruct_markers() (scan.marker_recon) and
// MarkerTracker::track() over the frames in order (scan.tracking; once per frame) and
// PreviewFusion::integrate() + take_delta() + encode_preview_delta() of each posed frame in
// order (scan.preview_fusion; once per frame, with the tracked pose). The
// recognition functions run once without helper threads and once with W helper threads in a
// TaskPool (the node's "workers" parameter). Every step runs R times per frame, each run one
// sample. Prints median, p95 and max in milliseconds.
#include <algorithm>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <functional>
#include <iomanip>
#include <iostream>
#include <string>
#include <string_view>
#include <thread>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/markers.h"
#include "flowengine_scanner/parallel.h"
#include "flowengine_scanner/payloads.h"
#include "flowengine_scanner/preview.h"
#include "flowengine_scanner/recon.h"
#include "flowengine_scanner/scene.h"
#include "flowengine_scanner/simulator.h"
#include "flowengine_scanner/stripes.h"
#include "flowengine_scanner/tracking.h"

namespace {

constexpr int kUsageError = 2;
constexpr double kP95 = 0.95;

void usage() {
  std::cerr << "usage: fe_scan_bench [--frames N] [--repeat R] [--workers W] [--width W]\n"
               "                     [--height H] [--noise SIGMA] [--seed S]\n"
               "                     [--scene plane|sphere|box|test_part]\n";
}

bool parse_int(const std::string& text, long long min, long long max, long long& out) {
  char* end = nullptr;
  const long long v = std::strtoll(text.c_str(), &end, 10);
  if (end == text.c_str() || *end != '\0' || v < min || v > max) {
    return false;
  }
  out = v;
  return true;
}

struct Options {
  fe::scanner::SimulatorConfig config;
  long long workers = 3;
  long long repeat = 1;
};

bool apply_option(std::string_view flag, const std::string& value, Options& o) {
  long long n = 0;
  fe::scanner::SimulatorConfig& c = o.config;
  bool ok = true;
  if (flag == "--frames") {
    ok = parse_int(value, 1, 100000, n);
    c.frames = static_cast<std::uint64_t>(n);
  } else if (flag == "--repeat") {
    ok = parse_int(value, 1, 100000, o.repeat);
  } else if (flag == "--workers") {
    ok = parse_int(value, 0, 64, o.workers);
  } else if (flag == "--width") {
    ok = parse_int(value, 16, 16384, n);
    c.width = static_cast<int>(n);
  } else if (flag == "--height") {
    ok = parse_int(value, 16, 16384, n);
    c.height = static_cast<int>(n);
  } else if (flag == "--seed") {
    ok = parse_int(value, 0, 9007199254740992LL, n);
    c.seed = static_cast<std::uint64_t>(n);
  } else if (flag == "--noise") {
    char* end = nullptr;
    c.noise_sigma = std::strtod(value.c_str(), &end);
    ok = end != value.c_str() && *end == '\0';
  } else if (flag == "--scene") {
    const fe::Result<fe::scanner::ScenePreset> scene = fe::scanner::parse_scene_preset(value);
    ok = scene.ok();
    if (ok) {
      c.scene = *scene;
    }
  } else {
    ok = false;
  }
  return ok;
}

bool parse_args(const std::vector<std::string_view>& args, Options& o) {
  o.config.frames = 16;
  o.config.scene = fe::scanner::ScenePreset::TestPart;
  for (std::size_t i = 0; i + 1 < args.size(); i += 2) {
    const std::string value(args[i + 1]);
    if (!apply_option(args[i], value, o)) {
      std::cerr << "fe_scan_bench: bad option " << args[i] << " " << value << "\n";
      return false;
    }
  }
  return args.size() % 2 == 0;
}

int fail(const fe::Status& status) {
  std::cerr << "fe_scan_bench: " << status.to_string() << "\n";
  return 1;
}

// Appends the milliseconds of `repeat` calls of `f` to `ms`; the first error goes to `status`.
void time_ms(std::vector<double>& ms, long long repeat, const std::function<fe::Status()>& f,
             fe::Status& status) {
  for (long long r = 0; r < repeat; ++r) {
    const auto t0 = std::chrono::steady_clock::now();
    const fe::Status s = f();
    const auto t1 = std::chrono::steady_clock::now();
    if (!s.ok() && status.ok()) {
      status = s;
    }
    ms.push_back(std::chrono::duration<double, std::milli>(t1 - t0).count());
  }
}

void print_row(const std::string& name, std::vector<double> ms) {
  std::sort(ms.begin(), ms.end());
  const double median = ms[ms.size() / 2];
  const auto p95_index = static_cast<std::size_t>(kP95 * static_cast<double>(ms.size() - 1));
  std::cout << std::left << std::setw(36) << name << std::right << std::setw(9) << median
            << std::setw(9) << ms[p95_index] << std::setw(9) << ms.back() << "\n";
}

struct Frame {
  fe::scanner::StereoFrame images;
  fe::scanner::Stripes2D left;
  fe::scanner::Stripes2D right;
  fe::scanner::Markers2D markers;
};

// Times the recognition functions over every frame with `pool` (null: no helper threads) and
// leaves their results in the frames.
fe::Status time_recognition(std::vector<Frame>& frames, fe::scanner::TaskPool* pool,
                            long long repeat, const std::string& label) {
  std::vector<double> left_ms;
  std::vector<double> right_ms;
  std::vector<double> markers_ms;
  fe::Status status;
  for (Frame& f : frames) {
    f.left.camera = fe::scanner::kLeftCamera;
    f.right.camera = fe::scanner::kRightCamera;
    time_ms(
        left_ms, repeat,
        [&] { return fe::scanner::extract_stripes(f.images.left.view(), {}, f.left, pool); },
        status);
    time_ms(
        right_ms, repeat,
        [&] { return fe::scanner::extract_stripes(f.images.right.view(), {}, f.right, pool); },
        status);
    f.markers.width = f.images.left.width();
    f.markers.height = f.images.left.height();
    time_ms(
        markers_ms, repeat,
        [&] {
          FE_RETURN_IF_ERROR(
              fe::scanner::detect_markers(f.images.left.view(), {}, f.markers.left, pool));
          return fe::scanner::detect_markers(f.images.right.view(), {}, f.markers.right, pool);
        },
        status);
  }
  print_row("laser_extract left  " + label, left_ms);
  print_row("laser_extract right " + label, right_ms);
  print_row("marker_detect (2 images) " + label, markers_ms);
  return status;
}

}  // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): an allocation failure may terminate the tool.
int main(int argc, char** argv) {
  Options o;
  if (!parse_args(std::vector<std::string_view>(argv + 1, argv + argc), o)) {
    usage();
    return kUsageError;
  }
  fe::Result<fe::scanner::Simulator> sim = fe::scanner::Simulator::create(o.config);
  if (!sim.ok()) {
    return fail(sim.status());
  }
  std::vector<Frame> frames(o.config.frames);
  for (std::size_t i = 0; i < frames.size(); ++i) {
    const fe::Status rendered = sim->render(i, frames[i].images);
    if (!rendered.ok()) {
      return fail(rendered);
    }
    frames[i].left.frame = i;
    frames[i].right.frame = i;
    frames[i].markers.frame = i;
  }
  std::cout << o.config.width << " x " << o.config.height << ", " << frames.size()
            << " frames, noise " << o.config.noise_sigma << "; ms per frame\n"
            << std::fixed << std::setprecision(3) << std::left << std::setw(36) << "step"
            << std::right << std::setw(9) << "median" << std::setw(9) << "p95" << std::setw(9)
            << "max" << "\n";

  // Warm-up pass (caches, allocations of the reused outputs), not reported.
  for (Frame& f : frames) {
    (void)fe::scanner::extract_stripes(f.images.left.view(), {}, f.left);
  }
  fe::Status status = time_recognition(frames, nullptr, o.repeat, "(workers 0)");
  if (!status.ok()) {
    return fail(status);
  }
  if (o.workers > 0) {
    fe::scanner::TaskPool pool;
    std::vector<std::thread> threads;
    threads.reserve(static_cast<std::size_t>(o.workers));
    for (long long i = 0; i < o.workers; ++i) {
      threads.emplace_back([&pool] { pool.worker_loop(); });
    }
    status =
        time_recognition(frames, &pool, o.repeat, "(workers " + std::to_string(o.workers) + ")");
    pool.request_stop();
    for (std::thread& t : threads) {
      t.join();
    }
    if (!status.ok()) {
      return fail(status);
    }
  }

  std::vector<double> laser_ms;
  std::vector<double> marker_ms;
  std::vector<double> tracking_ms;
  std::vector<double> preview_ms;
  fe::scanner::PreviewFusion fusion;
  fe::scanner::PreviewDelta delta;
  std::size_t delta_blocks = 0;
  std::size_t delta_bytes = 0;
  fe::scanner::Points3D points;
  fe::scanner::Markers3D markers;
  fe::scanner::MarkerTracker tracker;
  fe::scanner::FramePose pose;
  std::size_t lost = 0;
  std::size_t point_count = 0;
  std::size_t marker_count = 0;
  for (const Frame& f : frames) {
    time_ms(
        laser_ms, o.repeat,
        [&] {
          return fe::scanner::reconstruct_laser(sim->calibration(), f.left, f.right, f.markers, {},
                                                points);
        },
        status);
    point_count += points.points.size();
    time_ms(
        marker_ms, o.repeat,
        [&] {
          return fe::scanner::reconstruct_markers(sim->calibration(), f.markers, {}, markers);
        },
        status);
    marker_count += markers.markers.size();
    time_ms(
        tracking_ms, 1,
        [&] {
          tracker.track(markers, pose);
          return fe::Status{};
        },
        status);
    lost += pose.status == fe::scanner::TrackingStatus::Lost ? 1 : 0;
    time_ms(
        preview_ms, 1,
        [&] {
          fusion.integrate(pose, points);
          if (fusion.take_delta(delta)) {
            delta_blocks += delta.blocks.size();
            delta_bytes += fe::scanner::encode_preview_delta(delta).size();
          }
          return fe::Status{};
        },
        status);
  }
  if (!status.ok()) {
    return fail(status);
  }
  print_row("laser_recon", laser_ms);
  print_row("marker_recon", marker_ms);
  print_row("tracking", tracking_ms);
  print_row("preview_fusion", preview_ms);
  std::cout << "points per frame " << point_count / frames.size() << ", markers per frame "
            << marker_count / frames.size() << ", lost frames " << lost << "\n"
            << "preview: " << fusion.voxel_count() << " voxels in " << fusion.block_count()
            << " blocks; per delta " << delta_blocks / frames.size() << " blocks, "
            << delta_bytes / frames.size() / 1024 << " KiB\n";
  return 0;
}
