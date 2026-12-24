// Retro-reflective marker detection (design §2.4, S-3): threshold, connected components,
// shape filter, sub-pixel edge points, least-squares ellipse fit.
//
//   1. Candidates on a block x block downsampled map: a cell is set when every pixel of its
//      block reaches `threshold` (a block minimum, i.e. an erosion). Laser stripes are
//      narrower than a block and leave no cells (at most an isolated cell where two cross),
//      so a stripe that touches a marker does not merge with it.
//   2. 8-connected components of cells, kept when their cell count, bounding box fill and
//      aspect ratio fit a disc seen at up to the minimum axis ratio.
//   3. Edge points at full resolution: rays from the component centre; on each ray the
//      50 % crossing between the local inner and outer levels (bilinear samples). A ray is
//      dropped when its edge contrast is weak or the outside does not stay at the marker's
//      background level for `clear_distance` px (a stripe or another bright structure
//      touching the rim); such a ray also drops its neighbours within reject_spread px.
//   4. Ellipse fit: algebraic conic fit with A + C = 1 on normalised coordinates, refined by
//      Sampson-weighted iterations with outlier rejection. Accepted when enough rays gave
//      edge points, the RMS edge residual is small and the axes are plausible.
//
// Markers too oblique to contain a block x block square (minor diameter below ~1.5 blocks)
// are not detected. Rays that would leave the image give no edge point.
#pragma once

#include <cstddef>
#include <vector>

#include "flowengine/status.h"

#include "flowengine_scanner/image.h"
#include "flowengine_scanner/math.h"
#include "flowengine_scanner/parallel.h"
#include "flowengine_scanner/payloads.h"

namespace fe::scanner {

struct MarkerDetectorOptions {
  // Pixels at or above this value are marker candidates (DN).
  int threshold = 128;
  // Downsampling block (px), 1..16.
  int block = 4;
  // Accepted component size in cells.
  std::size_t min_cells = 2;
  std::size_t max_cells = 20000;
  // Minimum cells / bounding-box cells of a component.
  double min_fill = 0.3;
  // Minimum fitted semi-minor / semi-major axis.
  double min_axis_ratio = 0.15;
  // Minimum fitted semi-minor axis (px).
  double min_semi_minor = 1.5;
  // Maximum RMS distance of the edge points from the fitted ellipse (px).
  double max_residual = 0.3;
  // Minimum fraction of the rays that give an edge point used by the final fit.
  double min_coverage = 0.25;
  // An edge must drop by at least this fraction of the marker's height above the background.
  double min_edge_contrast = 0.5;
  // Past the edge the outside must be flat background for clear_distance px: its samples
  // within flatness_tolerance of each other and at most background_tolerance above the
  // marker's background (the median outer level of all rays), both relative to the
  // marker's height above that background. This drops rays next to stripes and to other
  // edges (silhouettes, shading steps), which would bias the edge.
  double clear_distance = 6.0;
  double background_tolerance = 0.05;
  double flatness_tolerance = 0.05;
  // A ray's edge profile must look like the marker's other edges: the intensity drop across
  // the edge window at least min_drop_fraction of the ray's inside-outside difference, and
  // its spread along the ray at most max_spread_ratio times the median over the rays. A
  // stripe running along the rim widens and shifts the drop without reaching the outside.
  double min_drop_fraction = 0.9;
  double max_spread_ratio = 1.3;
  // A ray that fails the background checks also drops the rays within this distance along
  // the rim (px): the structure that failed it reaches their edges too.
  double reject_spread = 4.0;
  // Row bands of the downsampling (tasks).
  std::size_t bands = 8;
};

// InvalidArgument for out-of-range options.
Status validate_marker_options(const MarkerDetectorOptions& options);

// Detects the markers of `image` (out is replaced; raster order of the components).
// validate_marker_options()'s errors; InvalidArgument for an empty image.
Status detect_markers(const GrayImageView& image, const MarkerDetectorOptions& options,
                      std::vector<Ellipse2D>& out, TaskPool* pool = nullptr);

namespace detail {
// detect_markers() with the SIMD kernels off (`simd` false: the portable scalar code) or on
// where the target has them (tests: both give the same ellipses).
Status detect_markers(const GrayImageView& image, const MarkerDetectorOptions& options,
                      std::vector<Ellipse2D>& out, TaskPool* pool, bool simd);
}  // namespace detail

// Least-squares ellipse through `points` (at least 6, not all on a line or conic other than
// an ellipse): algebraic fit with A + C = 1 on normalised coordinates, then `iterations`
// Sampson-weighted refits; points farther than max(3 robust sigma, 0.05 px) from the
// previous fit are dropped from later iterations. Sets every field of `out` (edge_points =
// points used). False when the points do not determine an ellipse.
bool fit_ellipse(const std::vector<Vec2>& points, Ellipse2D& out, int iterations = 3);

// Whether `p` lies inside `e` grown by `margin` px along both axes.
bool inside_ellipse(const Ellipse2D& e, Vec2 p, double margin) noexcept;

}  // namespace fe::scanner
