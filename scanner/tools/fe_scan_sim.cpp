// fe_scan_sim: renders simulator frames to a directory for inspection.
//
//   fe_scan_sim --out DIR [--frames N] [--width W] [--height H] [--planes P] [--fps F]
//               [--seed S] [--noise SIGMA] [--scene plane|sphere|box|test_part|strip]
//               [--ply FILE] [--start FRAME] [--trajectory orbit|loop] [--loop-period S]
//               [--marker-spacing MM]
//
// --trajectory loop sweeps a racetrack over the scene (TrajectoryKind::Loop, for --scene
// strip), once every --loop-period seconds (default 30). --marker-spacing sets the minimum
// distance between markers (default 20 mm).
//
// Writes DIR/calibration.bin (encode_calibration), and per frame DIR/left_NNNNNN.pgm,
// DIR/right_NNNNNN.pgm (binary PGM) and DIR/truth_NNNNNN.bin (encode_ground_truth), and
// prints the render time of each stereo frame.
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <filesystem>
#include <iomanip>
#include <iostream>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/ground_truth.h"
#include "flowengine_scanner/image.h"
#include "flowengine_scanner/nodes.h"
#include "flowengine_scanner/scene.h"
#include "flowengine_scanner/simulator.h"

namespace {

constexpr int kUsageError = 2;

void usage() {
  std::cerr << "usage: fe_scan_sim --out DIR [--frames N] [--width W] [--height H] [--planes P]\n"
               "                   [--fps F] [--seed S] [--noise SIGMA] [--start FRAME]\n"
               "                   [--scene plane|sphere|box|test_part|strip] [--ply FILE]\n"
               "                   [--trajectory orbit|loop] [--loop-period S] "
               "[--marker-spacing MM]\n";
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

bool parse_double(const std::string& text, double& out) {
  char* end = nullptr;
  const double v = std::strtod(text.c_str(), &end);
  if (end == text.c_str() || *end != '\0') {
    return false;
  }
  out = v;
  return true;
}

struct Options {
  fe::scanner::SimulatorConfig config;
  std::string out_dir;
  long long start = 0;
};

// Integer options: flag, range and destination.
bool apply_int_option(std::string_view flag, const std::string& value, Options& o, bool& ok) {
  long long n = 0;
  fe::scanner::SimulatorConfig& c = o.config;
  if (flag == "--frames") {
    ok = parse_int(value, 0, 1000000000, n);
    c.frames = static_cast<std::uint64_t>(n);
  } else if (flag == "--start") {
    ok = parse_int(value, 0, 1000000000000, o.start);
  } else if (flag == "--width") {
    ok = parse_int(value, 16, 16384, n);
    c.width = static_cast<int>(n);
  } else if (flag == "--height") {
    ok = parse_int(value, 16, 16384, n);
    c.height = static_cast<int>(n);
  } else if (flag == "--planes") {
    ok = parse_int(value, 1, 64, n);
    c.laser_planes = static_cast<int>(n);
  } else if (flag == "--seed") {
    ok = parse_int(value, 0, 9007199254740992LL, n);
    c.seed = static_cast<std::uint64_t>(n);
  } else {
    return false;
  }
  return true;
}

// Applies one `flag value` pair; false for an unknown flag or a bad value.
bool apply_option(std::string_view flag, const std::string& value, Options& o) {
  bool ok = true;
  if (apply_int_option(flag, value, o, ok)) {
    return ok;
  }
  if (flag == "--out") {
    o.out_dir = value;
  } else if (flag == "--fps") {
    ok = parse_double(value, o.config.fps);
  } else if (flag == "--noise") {
    ok = parse_double(value, o.config.noise_sigma);
  } else if (flag == "--scene") {
    const fe::Result<fe::scanner::ScenePreset> scene = fe::scanner::parse_scene_preset(value);
    ok = scene.ok();
    if (ok) {
      o.config.scene = *scene;
    }
  } else if (flag == "--ply") {
    o.config.ply_path = value;
  } else if (flag == "--trajectory") {
    ok = value == "orbit" || value == "loop";
    o.config.trajectory.kind =
        value == "loop" ? fe::scanner::TrajectoryKind::Loop : fe::scanner::TrajectoryKind::Orbit;
  } else if (flag == "--loop-period") {
    ok = parse_double(value, o.config.trajectory.loop_period_s);
  } else if (flag == "--marker-spacing") {
    ok = parse_double(value, o.config.markers.min_spacing_mm);
  } else {
    ok = false;
  }
  return ok;
}

bool parse_args(const std::vector<std::string_view>& args, Options& o) {
  o.config.frames = 10;
  for (std::size_t i = 0; i + 1 < args.size(); i += 2) {
    const std::string value(args[i + 1]);
    if (!apply_option(args[i], value, o)) {
      std::cerr << "fe_scan_sim: bad option " << args[i] << " " << value << "\n";
      return false;
    }
  }
  return args.size() % 2 == 0 && !o.out_dir.empty();
}

int fail(const fe::Status& status) {
  std::cerr << "fe_scan_sim: " << status.to_string() << "\n";
  return 1;
}

fe::Status write_frame(const std::string& dir, std::uint64_t index,
                       const fe::scanner::StereoFrame& frame) {
  using fe::scanner::frame_file_name;
  FE_RETURN_IF_ERROR(fe::scanner::write_pgm(frame_file_name(dir, "left", index), frame.left));
  FE_RETURN_IF_ERROR(fe::scanner::write_pgm(frame_file_name(dir, "right", index), frame.right));
  return fe::scanner::write_file(frame_file_name(dir, "truth", index),
                                 fe::scanner::encode_ground_truth(frame.truth));
}

}  // namespace

// NOLINTNEXTLINE(bugprone-exception-escape): an allocation failure may terminate the tool.
int main(int argc, char** argv) {
  Options o;
  if (!parse_args(std::vector<std::string_view>(argv + 1, argv + argc), o)) {
    usage();
    return kUsageError;
  }
  const fe::scanner::SimulatorConfig& config = o.config;
  std::error_code ec;
  std::filesystem::create_directories(o.out_dir, ec);
  if (ec) {
    std::cerr << "fe_scan_sim: cannot create " << o.out_dir << ": " << ec.message() << "\n";
    return 1;
  }
  fe::Result<fe::scanner::Simulator> sim = fe::scanner::Simulator::create(config);
  if (!sim.ok()) {
    return fail(sim.status());
  }
  const fe::Status calibration = fe::scanner::write_file(
      o.out_dir + "/calibration.bin", fe::scanner::encode_calibration(sim->calibration()));
  if (!calibration.ok()) {
    return fail(calibration);
  }
  std::cout << "scene: " << sim->mesh().triangles.size() << " triangles, " << sim->markers().size()
            << " markers; " << config.width << " x " << config.height << ", " << config.laser_planes
            << " laser planes\n"
            << std::fixed << std::setprecision(1);
  fe::scanner::StereoFrame frame;
  double total_ms = 0;
  for (std::uint64_t i = 0; i < config.frames; ++i) {
    const std::uint64_t index = static_cast<std::uint64_t>(o.start) + i;
    const auto t0 = std::chrono::steady_clock::now();
    const fe::Status rendered = sim->render(index, frame);
    const auto t1 = std::chrono::steady_clock::now();
    if (!rendered.ok()) {
      return fail(rendered);
    }
    const double ms = std::chrono::duration<double, std::milli>(t1 - t0).count();
    total_ms += ms;
    const fe::Status written = write_frame(o.out_dir, index, frame);
    if (!written.ok()) {
      return fail(written);
    }
    std::cout << "frame " << index << ": " << ms << " ms, " << frame.truth.markers.size()
              << " markers, " << frame.truth.laser_points.size() << " laser truth points\n";
  }
  if (config.frames > 0) {
    std::cout << "mean render time per stereo frame: "
              << total_ms / static_cast<double>(config.frames) << " ms\n";
  }
  return 0;
}
