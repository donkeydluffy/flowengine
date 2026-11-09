// Bilinear image sampling with edge clamping. Internal to fe_scanner.
#pragma once

#include <algorithm>
#include <cmath>
#include <cstdint>

#include "flowengine_scanner/image.h"
#include "flowengine_scanner/math.h"

namespace fe::scanner::detail {

// Bilinear interpolation of the pixel values at `p` (pixel-centre convention); positions
// outside the image take the nearest edge pixel. Precondition: the image is not empty.
inline double sample_bilinear(const GrayImageView& image, Vec2 p) noexcept {
  const double x = std::clamp(p.x, 0.0, static_cast<double>(image.width - 1));
  const double y = std::clamp(p.y, 0.0, static_cast<double>(image.height - 1));
  const int x0 = std::min(static_cast<int>(x), image.width - 1);
  const int y0 = std::min(static_cast<int>(y), image.height - 1);
  const int x1 = std::min(x0 + 1, image.width - 1);
  const int y1 = std::min(y0 + 1, image.height - 1);
  const double fx = x - x0;
  const double fy = y - y0;
  const std::uint8_t* r0 = image.row(y0);
  const std::uint8_t* r1 = image.row(y1);
  const double top = (r0[x0] * (1.0 - fx)) + (r0[x1] * fx);
  const double bottom = (r1[x0] * (1.0 - fx)) + (r1[x1] * fx);
  return (top * (1.0 - fy)) + (bottom * fy);
}

}  // namespace fe::scanner::detail
