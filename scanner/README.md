# scanner

The 3D laser scanner pipeline built on FlowEngine. The design is in
[docs/scanner-pipeline-design.md](../docs/scanner-pipeline-design.md); it lands in slices
(§9 of the design). This directory holds slice **P1**: the math library, the data types, the
camera model, a stereo laser scanner simulator with ground truth, and the `scan.sim_source`
node that streams simulated frames into a graph.

Everything is portable C++17 with no third-party library. `fe_scanner` depends only on
`fe_core` and builds with `FE_NO_EXCEPTIONS=ON`. Errors are `fe::Status` / `fe::Result`.
`fe_core` does not depend on `scanner/`.

## Build

`FE_BUILD_SCANNER` (ON when FlowEngine is the top-level project) builds the `fe_scanner`
static library (alias `flowengine::scanner`) and the `fe_scan_sim` tool. With
`FE_BUILD_TESTS`, the `scanner_*` tests are registered with ctest:

```sh
cmake -S . -B build -G Ninja -DFE_BUILD_TESTS=ON
cmake --build build
ctest --test-dir build -R scanner --output-on-failure
```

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
| `include/flowengine_scanner/nodes.h` | `scan.sim_source` and `register_all()` |
| `src/` | `math/`, `vision/`, `io/`, `recon/`, `sim/`, `nodes/` |
| `tools/fe_scan_sim.cpp` | writes simulated frames to a directory |
| `tests/` | doctest tests, including the simulator accuracy checks |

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
