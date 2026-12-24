// 8-bit grayscale images: a non-owning view (width, height, stride) and an owning buffer.
//
// Pixel coordinate convention used throughout the scanner: (u, v) = (column, row) with the
// integer coordinates at pixel centres. Pixel (i, j) covers [i - 0.5, i + 0.5) x
// [j - 0.5, j + 0.5); the image spans [-0.5, width - 0.5) x [-0.5, height - 0.5).
#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "flowengine/status.h"

namespace fe::scanner {

struct GrayImageView {
  const std::uint8_t* data = nullptr;
  int width = 0;
  int height = 0;
  // Bytes between the starts of consecutive rows (>= width).
  std::size_t stride = 0;

  // Precondition: 0 <= x < width, 0 <= y < height.
  std::uint8_t at(int x, int y) const noexcept {
    return data[(static_cast<std::size_t>(y) * stride) + static_cast<std::size_t>(x)];
  }
  const std::uint8_t* row(int y) const noexcept {
    return data + (static_cast<std::size_t>(y) * stride);
  }
  bool empty() const noexcept { return data == nullptr || width <= 0 || height <= 0; }
};

class GrayImage {
 public:
  GrayImage() = default;
  // A width x height image with stride == width, every pixel `fill`.
  // NOLINTNEXTLINE(bugprone-easily-swappable-parameters)
  GrayImage(int width, int height, std::uint8_t fill = 0)
      : width_(width > 0 ? width : 0),
        height_(height > 0 ? height : 0),
        pixels_(static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_), fill) {}

  int width() const noexcept { return width_; }
  int height() const noexcept { return height_; }
  std::size_t stride() const noexcept { return static_cast<std::size_t>(width_); }
  std::size_t size_bytes() const noexcept { return pixels_.size(); }
  std::uint8_t* data() noexcept { return pixels_.data(); }
  const std::uint8_t* data() const noexcept { return pixels_.data(); }

  // Precondition: 0 <= x < width, 0 <= y < height.
  std::uint8_t at(int x, int y) const noexcept { return pixels_[index(x, y)]; }
  std::uint8_t& at(int x, int y) noexcept { return pixels_[index(x, y)]; }

  GrayImageView view() const noexcept { return {pixels_.data(), width_, height_, stride()}; }
  const std::vector<std::uint8_t>& pixels() const noexcept { return pixels_; }

 private:
  std::size_t index(int x, int y) const noexcept {
    return (static_cast<std::size_t>(y) * static_cast<std::size_t>(width_)) +
           static_cast<std::size_t>(x);
  }

  int width_ = 0;
  int height_ = 0;
  std::vector<std::uint8_t> pixels_;
};

// Binary 8-bit PGM ("P5", maxval 255) files, as fe_scan_sim writes them. read_pgm accepts
// comments in the header; InvalidArgument for another format, Unavailable when the file cannot
// be read or written.
Status write_pgm(const std::string& path, const GrayImage& image);
Result<GrayImage> read_pgm(const std::string& path);

}  // namespace fe::scanner
