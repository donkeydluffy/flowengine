// Laser stripe centre extraction (design §2.4, S-1): a narrow-band ROI search, Steger's
// sub-pixel ridge detector inside it, and linking into segments.
//
//   1. ROI: every pixel at least min_level that is a local maximum along its row or column
//      and stands min_contrast above the pixels `probe` px away on both sides seeds a search.
//      Flat bright areas (markers) and their edges fail the two-sided contrast test.
//   2. Steger at the seed: derivatives from separable Gaussian-weighted local quadratic fits
//      (scale `sigma`); the stripe normal is the eigenvector of the most negative Hessian
//      eigenvalue, the centre the extremum of the second-order Taylor expansion along it.
//      When the centre leaves the pixel the search moves to the pixel that contains it (at
//      most twice). Each pixel yields at most one point.
//   3. Shape checks: ridge strength, no blob or saddle (second eigenvalue small against the
//      first), a symmetric profile (marker rims and stripes running into a marker have one
//      bright side) and a plausible width.
//   4. Points closer than crossing_radius to a point whose normal differs by more than
//      crossing_angle_deg are dropped: at line crossings neither centre is reliable.
//   5. Linking: points closer than link_distance with similar normals and a small offset
//      across the stripe join one segment; segments shorter than min_segment_points are
//      dropped. Points are ordered along each segment.
//
// Rows are processed in `bands` independent tasks (TaskPool); the result does not depend on
// the pool or the number of workers.
#pragma once

#include <cstddef>

#include "flowengine/status.h"

#include "flowengine_scanner/image.h"
#include "flowengine_scanner/parallel.h"
#include "flowengine_scanner/payloads.h"

namespace fe::scanner {

struct StripeExtractorOptions {
  // Scale of the derivative estimates (px); the window radius is ceil(3 sigma).
  double sigma = 1.2;
  // Seeds: minimum value, and minimum height above both pixels `probe` px away (DN).
  int min_level = 60;
  int min_contrast = 30;
  int probe = 3;
  // Minimum ridge strength (minus the second derivative across the stripe, DN / px^2).
  double min_strength = 8.0;
  // Maximum |second eigenvalue| / |first eigenvalue| (blobs and crossings are near 1).
  double max_eigen_ratio = 0.35;
  // Profile: samples `profile_distance` px either side along the normal must differ by at
  // most max_asymmetry times the peak's height above them.
  double profile_distance = 3.0;
  double max_asymmetry = 0.3;
  // Accepted width estimate sqrt(height / strength) (px; the stripe sigma broadened by the
  // smoothing).
  double min_width = 0.5;
  double max_width = 4.0;
  double crossing_radius = 4.0;
  double crossing_angle_deg = 20.0;
  double link_distance = 2.5;
  double link_angle_deg = 20.0;
  // Maximum offset across the stripe between linked points (px).
  double link_offset = 1.0;
  std::size_t min_segment_points = 8;
  // Row bands processed as independent tasks.
  std::size_t bands = 16;
};

// InvalidArgument for out-of-range options (sigma not in [0.5, 4], probe < 1, a non-positive
// distance or angle, bands == 0).
Status validate_stripe_options(const StripeExtractorOptions& options);

// Extracts the stripes of `image` into out.points / out.segment_count and sets out.width and
// out.height (out.frame and out.camera are left to the caller). validate_stripe_options()'s
// errors; InvalidArgument for an empty image.
Status extract_stripes(const GrayImageView& image, const StripeExtractorOptions& options,
                       Stripes2D& out, TaskPool* pool = nullptr);

namespace detail {
// extract_stripes() with the SIMD seed scan off (`simd` false: the portable scalar code) or on
// where the target has it (tests: both give the same stripes).
Status extract_stripes(const GrayImageView& image, const StripeExtractorOptions& options,
                       Stripes2D& out, TaskPool* pool, bool simd);
}  // namespace detail

}  // namespace fe::scanner
