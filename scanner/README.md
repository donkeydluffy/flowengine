# scanner

The 3D laser scanner pipeline built on FlowEngine. The design is in
[docs/scanner-pipeline-design.md](../docs/scanner-pipeline-design.md); it lands in slices
(§9 of the design). This directory holds slices **P1** and **P2**. P1: the math library, the
data types, the camera model, a stereo laser scanner simulator with ground truth, and the
`scan.sim_source` node that streams simulated frames into a graph. P2: laser stripe
extraction, marker detection, stereo reconstruction of both, their payloads, and the four
nodes `scan.laser_extract`, `scan.marker_detect`, `scan.laser_recon` and `scan.marker_recon`.

Everything is portable C++17 with no third-party library. `fe_scanner` depends only on
`fe_core` and builds with `FE_NO_EXCEPTIONS=ON`. Errors are `fe::Status` / `fe::Result`.
`fe_core` does not depend on `scanner/`.

## Build

`FE_BUILD_SCANNER` (ON when FlowEngine is the top-level project) builds the `fe_scanner`
static library (alias `flowengine::scanner`) and the `fe_scan_sim` and `fe_scan_bench`
tools. With
`FE_BUILD_TESTS`, the `scanner_*` tests are registered with ctest:

```sh
cmake -S . -B build -G Ninja -DFE_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build -R scanner --output-on-failure
```

The 1600x1200 accuracy cases (doctest test suite `accuracy`, ctest entries
`scanner_*_accuracy`) are registered only for optimized builds (`Release`, `RelWithDebInfo`,
`MinSizeRel`): they take about a minute each optimized and 9 to 17 minutes at `-O0`. Pass
`-DCMAKE_BUILD_TYPE=RelWithDebInfo` to run them.

## Layout

| Path | Contents |
|---|---|
| `include/flowengine_scanner/math.h` | `Vec2/3/4`, `Mat3`, `Mat4` |
| `include/flowengine_scanner/geometry.h` | SO(3) exp/log, quaternions, `RigidTransform` (`Pose`), 3x3 symmetric eigen and SVD (Jacobi), weighted Kabsch |
| `include/flowengine_scanner/random.h` | xoshiro256** seeded by SplitMix64, Box-Muller normals |
| `include/flowengine_scanner/image.h` | 8-bit `GrayImage` / `GrayImageView`, the pixel convention |
| `include/flowengine_scanner/camera.h` | Brown-Conrady distortion, project / unproject, laser planes, `StereoCalibration` |
| `include/flowengine_scanner/ground_truth.h` | per-frame ground truth; versioned little-endian encoding of the calibration and the ground truth |
| `include/flowengine_scanner/mesh.h` | triangle mesh, BVH, procedural shapes, PLY loader (ASCII and binary little-endian) |
| `include/flowengine_scanner/scene.h` | scene presets, marker placement with a minimum spacing |
| `include/flowengine_scanner/simulator.h` | the rig, the trajectory and the renderer |
| `include/flowengine_scanner/payloads.h` | `Stripes2D`, `Markers2D`, `Points3D`, `Markers3D` and their versioned little-endian encodings |
| `include/flowengine_scanner/stripes.h` | Steger stripe extraction (`extract_stripes`) |
| `include/flowengine_scanner/markers.h` | marker detection and ellipse fitting (`detect_markers`) |
| `include/flowengine_scanner/recon.h` | laser and marker stereo reconstruction |
| `include/flowengine_scanner/parallel.h` | `TaskPool`: row bands on Thread Service threads |
| `include/flowengine_scanner/nodes.h` | the node types and `register_all()` |
| `src/` | `math/`, `vision/`, `io/`, `recon/`, `sim/`, `nodes/` |
| `tools/fe_scan_sim.cpp` | writes simulated frames to a directory |
| `tools/fe_scan_bench.cpp` | times the P2 functions per frame |
| `tests/` | doctest tests, including the simulator and the P2 accuracy checks |

## Conventions

- Units are millimetres and radians; poses are `target_from_source` rigid transforms.
- Pixel `(u, v)` = (column, row), with integer coordinates at pixel centres.
- A marker's image position is the centre of its outline ellipse, not the projection of its
  3D centre. Both are in the ground truth: they differ by up to about 0.06 px.
- Marker ground truth is in world coordinates. Laser ground truth is in the left camera
  frame, with its pixels and stripe tangents in both images.
- Output is deterministic for a given configuration and seed. The integer streams are
  bit-identical on every platform. Floating-point results also depend on libm, and
  bit-identity across platforms has not been tested.

## Simulator

The default rig is two convergent cameras with a 200 mm baseline that look at a point 300 mm
away. The laser emitter sits at the rig centre and projects 7 planes in two crossed families
(±30°, 20 mm apart at the working distance, 70° fan). Images are 1600x1200. Stripes have a
Gaussian profile (σ = 1.2 px). Retro-reflective markers are near-saturated anti-aliased
ellipses in the same exposure. Sensor noise is additive Gaussian (σ = 2 DN by default). The
trajectory is a smooth orbit around the scene. `Simulator::calibration()` returns the exact
calibration that the images are rendered with.

## `scan.sim_source`

A source node (DedicatedThread, `SourceRecovery::Offset`) with one output, `frames`. It
emits one packet per frame and then ends its stream. Each packet has:

- `sequence` = frame index and event time = index / fps;
- payload 0: the left image, payload 1: the right image, payload 2: the encoded ground truth;
- metadata `scan.width`, `scan.height` and `scan.stride`.

Parameters: `scene`, `ply_path`, `width`, `height`, `laser_planes`, `frames`, `fps`, `seed`
and `noise`. [nodes.h](include/flowengine_scanner/nodes.h) lists their types and defaults.

## `fe_scan_sim`

```sh
build/scanner/fe_scan_sim --out /tmp/scan --frames 3 --scene test_part
```

It writes `calibration.bin`, and for each frame `left_NNNNNN.pgm`, `right_NNNNNN.pgm` and
`truth_NNNNNN.bin`. It also prints the render time of each frame.

## Recognition and reconstruction nodes

All four are InstanceSerial and Stateless, with `TrafficClass::Data` ports. Each output packet
keeps the sequence, event time and stream key of its input and carries one payload, the
encoding from [payloads.h](include/flowengine_scanner/payloads.h).

| Node | Inputs | Output |
|---|---|---|
| `scan.laser_extract` | `frames`; parameter `camera` picks payload 0 (left) or 1 (right) | `stripes2d` |
| `scan.marker_detect` | `frames` (both images) | `markers2d` |
| `scan.laser_recon` | `stripes_left`, `stripes_right`, `markers` in Input Group `frame` (ExactKey on `sequence`, 500 ms timeout, `DropIncomplete`) | `points3d` |
| `scan.marker_recon` | `markers` | `markers3d` (3D centre and both 2D observations) |

The recognition nodes take a `workers` parameter (default 3): Thread Service threads, started
in `prepare()`, that share an image's row bands with the activation's thread. The result does
not depend on it.

Calibration (both reconstruction nodes): a `calibration` artifact bound to the Run Plan phase
is used when there is one. Otherwise the node reads the file named by `calibration_path`
(the format `fe_scan_sim` writes). `prepare()` fails with `FailedPrecondition` when neither
is available, and with the decoder's or `validate_calibration()`'s error when the content is
bad.

## Accuracy

`scanner_stripes_test`, `scanner_markers_test` and `scanner_recon_test` run the `test_part`
scene at 1600x1200 over 8 frames, with sensor noise σ = 0 and σ = 2 DN. Measured on an M1:

| Quantity | σ = 0 | σ = 2 | Checked |
|---|---|---|---|
| Stripe centre recall (error ≤ 0.3 px) | 99.47 % | 99.44 % | ≥ 95 % |
| Stripe centre error median / p95 | 0.0024 / 0.023 px | 0.0054 / 0.026 px | median < 0.1 px |
| Extracted stripe points off any stripe | 0.56 % | 0.86 % | reported |
| Clean markers found | 146 / 146 | 146 / 146 | all |
| Clean marker centre error rms / max | 0.0036 / 0.015 px | 0.0048 / 0.024 px | max < 0.05 / 0.1 px |
| Touched markers found, error rms / max | 128 / 129, 0.062 / 0.54 px | 128 / 129, 0.080 / 0.80 px | ≥ 98 % found |
| False marker detections | 0 | 0 | 0 |
| 3D laser points, inlier (≤ 0.5 mm) rms / median | 0.0048 / 0.0015 mm | 0.0050 / 0.0019 mm | rms < 0.03 mm |
| 3D laser outliers / wrong plane | 0.23 % / 0.22 % | 0.23 % / 0.22 % | each < 0.3 % |
| Truth stripe samples covered | 76.7 % | 76.9 % | reported |
| Clean 3D markers matched, error rms / max | 59 / 59, 0.0009 / 0.0027 mm | 59 / 59, 0.0011 / 0.0036 mm | all, rms < 0.02 mm |
| Wrong marker pairs | 0 | 0 | 0 |

Definitions and limits:

- A marker is *detectable* when its image has a semi-minor axis ≥ 3 px and its normal is
  within acos(0.35) ≈ 70° of the viewing direction. It is *touched* when a laser stripe or a
  shading edge of the surface passes within 3 px of its rim. Light next to the rim biases the
  rim, so touched markers are reported and only their detection rate is checked.
- The remaining laser outliers are occlusions: the left camera sees plane j on a near surface
  where the right camera, along the same epipolar line, sees plane k on a surface behind it.
  Both hypotheses are exactly consistent in one frame (residual about 0.0002 mm), so a single
  frame cannot reject them; the 0.3 % limit is the measured rate with margin. Multi-frame
  consistency (tracking, fusion) is the place to remove them.
- The marker centre is triangulated from the projections of the disc centre, not from the
  ellipse centres: the ellipse centre of a tilted disc is biased (0.019 mm rms in 3D here
  without the correction).

## Timing

`fe_scan_bench` renders the frames into memory first, then times each node's computation per
frame. Measured on an M1, `test_part`, 1600x1200, σ = 2, 24 frames (RelWithDebInfo):

| Step | Budget | workers = 0 median / p95 | workers = 3 median / p95 |
|---|---|---|---|
| `extract_stripes`, one camera | < 3 ms | 3.66 / 3.78 ms | 1.58 / 1.84 ms |
| `detect_markers`, both images | < 3 ms | 7.56 / 7.80 ms | 2.33 / 2.62 ms |
| `reconstruct_laser` | < 2 ms | 1.45 / 1.56 ms | (single thread) |
| `reconstruct_markers` | — | 0.03 ms | — |

These are per node, one at a time. In a graph the three recognition nodes run at once with
3 helper threads each, 12 threads on the M1's 8 cores; that case is not measured yet.

```sh
build/scanner/fe_scan_bench --frames 24 --noise 2 --workers 3
```
