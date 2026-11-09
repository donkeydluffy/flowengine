// fe_scan_sim: renders simulator frames to a directory for inspection.
//
//   fe_scan_sim --out DIR [--frames N] [--width W] [--height H] [--planes P] [--fps F]
//               [--seed S] [--noise SIGMA] [--scene plane|sphere|box|test_part] [--ply FILE]
//               [--start FRAME]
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
#include "flowengine_scanner/scene.h"
#include "flowengine_scanner/simulator.h"

namespace {

constexpr int kUsageError = 2;

void usage() {
  std::cerr << "usage: fe_scan_sim --out DIR [--frames N] [--width W] [--height H] [--planes P]\n"
               "                   [--fps F] [--seed S] [--noise SIGMA] [--start FRAME]\n"
               "                   [--scene plane|sphere|box|test_part] [--ply FILE]\n";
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

std::vector<std::uint8_t> pgm(const fe::scanner::GrayImage& image) {
  const std::string header =
      "P5\n" + std::to_string(image.width()) + " " + std::to_string(image.height()) + "\n255\n";
  std::vector<std::uint8_t> bytes(header.begin(), header.end());
  bytes.insert(bytes.end(), image.pixels().begin(), image.pixels().end());
  return bytes;
}

std::string frame_name(const std::string& dir, std::string_view prefix, std::uint64_t frame,
                       std::string_view extension) {
  std::string number = std::to_string(frame);
  if (number.size() < 6) {
    number.insert(0, 6 - number.size(), '0');
  }
  return dir + "/" + std::string(prefix) + "_" + number + std::string(extension);
}

int fail(const fe::Status& status) {
  std::cerr << "fe_scan_sim: " << status.to_string() << "\n";
  return 1;
}

fe::Status write_frame(const std::string& dir, std::uint64_t index,
                       const fe::scanner::StereoFrame& frame) {
  FE_RETURN_IF_ERROR(
      fe::scanner::write_file(frame_name(dir, "left", index, ".pgm"), pgm(frame.left)));
  FE_RETURN_IF_ERROR(
      fe::scanner::write_file(frame_name(dir, "right", index, ".pgm"), pgm(frame.right)));
  return fe::scanner::write_file(frame_name(dir, "truth", index, ".bin"),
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
