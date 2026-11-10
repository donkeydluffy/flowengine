// Bilinear image sampling with edge clamping. Internal to fe_scanner.
#pragma once

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>

#ifdef __ARM_NEON
#include <arm_neon.h>
#endif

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

#ifdef __ARM_NEON
// sample_bilinear() at c + u * r[i] and c + u * r[i + 1], two lanes at a time. The same IEEE
// operations in the same order (fe_scanner builds with -ffp-contract=off and this uses no
// fused multiply-add), so the results are bit-identical.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): ray origin, then direction.
inline void sample_pairs_neon(const GrayImageView& image, Vec2 c, Vec2 u, const double* r,
                              std::size_t pairs, double* out) noexcept {
  const float64x2_t cx = vdupq_n_f64(c.x);
  const float64x2_t cy = vdupq_n_f64(c.y);
  const float64x2_t ux = vdupq_n_f64(u.x);
  const float64x2_t uy = vdupq_n_f64(u.y);
  const float64x2_t zero = vdupq_n_f64(0.0);
  const float64x2_t one = vdupq_n_f64(1.0);
  const float64x2_t x_max = vdupq_n_f64(static_cast<double>(image.width - 1));
  const float64x2_t y_max = vdupq_n_f64(static_cast<double>(image.height - 1));
  const int last_x = image.width - 1;
  const int last_y = image.height - 1;
  for (std::size_t i = 0; i < pairs; ++i) {
    const float64x2_t rr = vld1q_f64(r + (2 * i));
    float64x2_t x = vaddq_f64(cx, vmulq_f64(ux, rr));
    float64x2_t y = vaddq_f64(cy, vmulq_f64(uy, rr));
    // std::clamp(v, lo, hi): v < lo ? lo : (hi < v ? hi : v), NaN passing through.
    x = vbslq_f64(vcltq_f64(x, zero), zero, x);
    x = vbslq_f64(vcltq_f64(x_max, x), x_max, x);
    y = vbslq_f64(vcltq_f64(y, zero), zero, y);
    y = vbslq_f64(vcltq_f64(y_max, y), y_max, y);
    // Truncation as static_cast<int>; already <= width - 1 (resp. height - 1) after the clamp.
    const int64x2_t xi = vcvtq_s64_f64(x);
    const int64x2_t yi = vcvtq_s64_f64(y);
    const float64x2_t fx = vsubq_f64(x, vcvtq_f64_s64(xi));
    const float64x2_t fy = vsubq_f64(y, vcvtq_f64_s64(yi));
    const int xa = static_cast<int>(vgetq_lane_s64(xi, 0));
    const int xb = static_cast<int>(vgetq_lane_s64(xi, 1));
    const int ya = static_cast<int>(vgetq_lane_s64(yi, 0));
    const int yb = static_cast<int>(vgetq_lane_s64(yi, 1));
    const int xa1 = std::min(xa + 1, last_x);
    const int xb1 = std::min(xb + 1, last_x);
    const std::uint8_t* a0 = image.row(ya);
    const std::uint8_t* a1 = image.row(std::min(ya + 1, last_y));
    const std::uint8_t* b0 = image.row(yb);
    const std::uint8_t* b1 = image.row(std::min(yb + 1, last_y));
    const std::array<double, 2> p00{static_cast<double>(a0[xa]), static_cast<double>(b0[xb])};
    const std::array<double, 2> p01{static_cast<double>(a0[xa1]), static_cast<double>(b0[xb1])};
    const std::array<double, 2> p10{static_cast<double>(a1[xa]), static_cast<double>(b1[xb])};
    const std::array<double, 2> p11{static_cast<double>(a1[xa1]), static_cast<double>(b1[xb1])};
    const float64x2_t gx = vsubq_f64(one, fx);
    const float64x2_t top =
        vaddq_f64(vmulq_f64(vld1q_f64(p00.data()), gx), vmulq_f64(vld1q_f64(p01.data()), fx));
    const float64x2_t bottom =
        vaddq_f64(vmulq_f64(vld1q_f64(p10.data()), gx), vmulq_f64(vld1q_f64(p11.data()), fx));
    vst1q_f64(out + (2 * i), vaddq_f64(vmulq_f64(top, vsubq_f64(one, fy)), vmulq_f64(bottom, fy)));
  }
}
#endif

// out[i] = sample_bilinear(image, c + (u * r[i])) for i < n; `simd` false forces the scalar
// path (tests compare the two). Precondition: the image is not empty.
// NOLINTNEXTLINE(bugprone-easily-swappable-parameters): ray origin, then direction.
inline void sample_ray(const GrayImageView& image, Vec2 c, Vec2 u, const double* r, std::size_t n,
                       double* out, bool simd) noexcept {
  std::size_t i = 0;
#ifdef __ARM_NEON
  if (simd) {
    sample_pairs_neon(image, c, u, r, n / 2, out);
    i = n - (n % 2);
  }
#else
  (void)simd;
#endif
  for (; i < n; ++i) {
    out[i] = sample_bilinear(image, c + (u * r[i]));
  }
}

}  // namespace fe::scanner::detail
