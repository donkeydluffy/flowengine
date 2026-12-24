# scanner

The 3D laser scanner pipeline built on FlowEngine. The design is in
[docs/scanner-pipeline-design.md](../docs/scanner-pipeline-design.md); it lands in slices
(§9 of the design). This directory holds slices **P1** to **P5b**. P1: the math library, the
data types, the camera model, a stereo laser scanner simulator with ground truth, and the
`scan.sim_source` node that streams simulated frames into a graph. P2: laser stripe
extraction, marker detection, stereo reconstruction of both, their payloads, and the four
nodes `scan.laser_extract`, `scan.marker_detect`, `scan.laser_recon` and `scan.marker_recon`.
P3: marker tracking (`MarkerTracker`, node `scan.tracking`), the `PosedFrame` payload, the
real-time replay source `scan.frame_replay`, the Main graph up to tracking and the whole-graph
throughput tool `fe_scan_graph`. P4: preview fusion (`PreviewFusion`, node
`scan.preview_fusion`), the `PreviewDelta` payload and its Coalesce function, the `preview`
output of the Main graph, and a minimal macOS Metal viewer. P5a: fragment fusion and the
on-disk fragment store (`scan.fragment_fusion`, `scan.fragment_store`), the Freeze export of
the tracker (marker_map, marker_obs), the Run Plan `laser_scan` (Main with freeze, then
Finalize) and the Finalize graph: `scan.bundle_adjust`, `scan.fragment_merge`,
`scan.outlier_filter`, `scan.mesher` (TSDF and Marching Cubes) and `scan.quality`
(report.json), with the tool `fe_scan_run`. P5b: the bundle adjustment of the marker map and
keyframes (Levenberg-Marquardt, Schur complement, PCG) and the Kabsch correction of each
fragment.

Everything is portable C++17 with no third-party library. `fe_scanner` depends only on
`fe_core` and builds with `FE_NO_EXCEPTIONS=ON`. Errors are `fe::Status` / `fe::Result`.
`fe_core` does not depend on `scanner/`.

## Build

`FE_BUILD_SCANNER` (ON when FlowEngine is the top-level project) builds the `fe_scanner`
static library (alias `flowengine::scanner`) and the `fe_scan_sim`, `fe_scan_bench`,
`fe_scan_graph` and `fe_scan_run` tools. With `FE_BUILD_TESTS`, the `scanner_*` tests are registered with ctest:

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
| `include/flowengine_scanner/payloads.h` | `Stripes2D`, `Markers2D`, `Points3D`, `Markers3D`, `PosedFrame` and their versioned little-endian encodings |
| `include/flowengine_scanner/stripes.h` | Steger stripe extraction (`extract_stripes`) |
| `include/flowengine_scanner/markers.h` | marker detection and ellipse fitting (`detect_markers`) |
| `include/flowengine_scanner/recon.h` | laser and marker stereo reconstruction |
| `include/flowengine_scanner/parallel.h` | `TaskPool`: row bands on Thread Service threads |
| `include/flowengine_scanner/tracking.h` | `MarkerTracker`: pose from markers, relocalization, the marker map, keyframes |
| `include/flowengine_scanner/voxel_grid.h` | `BlockGrid` (sparse 8³ blocks in an open-addressing hash), voxel moments and the normal fit shared by preview, fragments and Finalize |
| `include/flowengine_scanner/preview.h` | `PreviewFusion` (voxel grid, normals), `PreviewDelta` encoding and merging, `PreviewMirror`, the PLY writer |
| `include/flowengine_scanner/fragments.h` | `FragmentFusion`, the fragment encoding (12-byte records), `FragmentStoreWriter` / `FragmentStoreReader` |
| `include/flowengine_scanner/bundle_adjust.h` | `bundle_adjust()` (LM, Schur complement, PCG), the problem of a tracker export, `fit_fragment_correction()` |
| `include/flowengine_scanner/finalize.h` | `FragmentCorrection`, `CloudMerger`, `filter_outliers()`, the TSDF mesher, `Cloud` and the PLY writers |
| `include/flowengine_scanner/evaluation.h` | ground-truth comparison used by the tests and `fe_scan_run evaluate` |
| `include/flowengine_scanner/nodes.h` | the node types, `register_all()` and `preview_delta_coalesce()` |
| `include/flowengine_scanner/main_graph.h` | `build_main_graph()` (implemented in `graphs/`) |
| `include/flowengine_scanner/scan_plan.h` | `build_finalize_graph()`, `build_scan_plan()` (Run Plan `laser_scan`) |
| `src/` | `math/`, `vision/`, `io/`, `recon/`, `sim/`, `track/`, `nodes/` |
| `graphs/main_graph.cpp` | the Main graph: source, recognition, reconstruction, tracking, preview fusion, fragments |
| `graphs/scan_plan.cpp` | the Finalize graph and the Run Plan |
| `tools/fe_scan_sim.cpp` | writes simulated frames to a directory |
| `tools/fe_scan_bench.cpp` | times the P2 functions, tracking and preview fusion per frame, and `bundle_adjust()` on a synthetic problem |
| `tools/fe_scan_graph.cpp` | whole-graph throughput and latency of the Main graph on replayed frames |
| `tools/fe_scan_run.cpp` | runs the `laser_scan` plan on replayed frames, reruns Finalize, evaluates against the truth |
| `tools/viewer_macos/` | `fe_scan_viewer`, a Metal point viewer of the `preview` output (macOS, opt-in) |
| `tests/` | doctest tests, including the simulator, the P2 to P5b accuracy checks, the graph and the plan tests |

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
trajectory is a smooth orbit around the scene; `TrajectoryKind::Loop` instead sweeps a
racetrack over a long object (the `strip` scene, see [Slow drift](#slow-drift)).
`Simulator::calibration()` returns the exact calibration that the images are rendered with.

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
`truth_NNNNNN.bin` (`frame_file_name()` in nodes.h). It also prints the render time of each
frame. `--start N` renders from frame N, so several processes can render one sequence in
parallel. `--trajectory loop`, `--loop-period S` and `--marker-spacing MM` select the loop
trajectory, its period and the minimum marker spacing.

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
in `prepare()`, that share an image's row bands (and, in `marker_detect`, chunks of 48 rays of
the candidate markers) with the activation's thread. The result does not depend on it.
Nodes whose `pool` parameter has the same non-empty value share one `TaskPool` in the process:
each still starts its own `workers` threads, but every thread helps whichever node has tasks
left, and each thread stops with its own node. An empty `pool` (the default) gives the node a
pool of its own.

On ARM (`__ARM_NEON`) the full-image passes and the bilinear sampling along the marker rays
use NEON; elsewhere the portable scalar code runs. The results are bit-identical:
`fe_scanner` builds with `-ffp-contract=off` and the NEON code does the same IEEE operations
in the same order. `detail::detect_markers()` and `detail::extract_stripes()` take a `simd`
flag so `scanner_simd_test` can compare the two paths.

Calibration (both reconstruction nodes): a `calibration` artifact bound to the Run Plan phase
is used when there is one. Otherwise the node reads the file named by `calibration_path`
(the format `fe_scan_sim` writes). `prepare()` fails with `FailedPrecondition` when neither
is available, and with the decoder's or `validate_calibration()`'s error when the content is
bad.

## Tracking

`MarkerTracker` ([tracking.h](include/flowengine_scanner/tracking.h)) turns each frame's 3D
markers (camera frame) into the camera pose in a world frame and grows a map of the markers.

- **World frame.** The first frame with at least 6 usable markers defines it (identity pose);
  its markers seed the map. `reset()` empties the map and increments the world epoch.
- **Fast path.** When the previous frame was posed at most 3 frames earlier, its pose
  predicts where the map markers are. A frame marker is matched when exactly one map marker
  is within 6 mm, one to one.
- **Relocalization.** Otherwise, or when the fast path fails: each map marker's signature is
  its sorted distances to the other map markers within 400 mm. A frame marker's 8 nearest
  distances vote for map markers (at least 2 votes, best 8 kept). Triangles of frame markers
  with distance-consistent candidate triples give 3-point Kabsch hypotheses, scored by the
  frame markers that land within 1 mm of exactly one map marker. The search enumerates, so it
  is deterministic.
- **Ambiguity.** Hypotheses that share 3 or more marker assignments and agree on every frame
  marker within 6 mm are the same pose (the second condition separates a flip about a line of
  collinear markers, which keeps the line's assignments). If a
  different pose scores more than 0.6 of the best, the frame is lost. Symmetric layouts
  (grids, rectangles) are therefore lost, never posed wrongly. A frame marker with more
  equally voted candidates than are kept is not used.
- **Refinement and loss.** Huber-weighted Kabsch on all matches (4 iterations). Fewer than 4
  inliers within 0.5 mm, or an RMS residual over 0.15 mm, makes the frame lost.
- **Pose only.** A relocalized pose whose residual is over 0.15 mm but at most 0.3 mm (twice
  `max_residual_mm`) is kept when it has at least 8 inliers (twice `min_markers`) and no other
  pose scores more than half of it: the frame is relocalized, but the map learns nothing from it
  (no observation, no candidate, no keyframe). This is the loop closure of a drifted map (see
  [Slow drift](#slow-drift)): old and new map markers disagree by the drift, so a correct pose
  fits them only to about 0.2 mm, and adding the frame to the map would spread the
  disagreement. The rules are fixed (no option or parameter): the evidence for them is one
  failure mode, and the inlier rms can never exceed the 0.5 mm inlier gate anyway.
- **Map.** Matched markers update by weighted mean, at most once per frame number and only
  from a newer frame (a repeated frame adds no observation). An unmatched marker is a further
  observation of a candidate within 0.5 mm, or a new candidate when no marker is within 6 mm.
  A marker within 6 mm of another marker of the same frame never starts a candidate (a
  duplicate or ghost pair would block each other's matches). A candidate is confirmed after 2
  observations. Keyframes are kept when the set of inlier
  markers overlaps the last keyframe's by less than 0.7 (Jaccard).

Every option is in `TrackingOptions`; `validate_tracking_options()` checks them.

## `scan.tracking`

InstanceSerial, Checkpointable: the map is private state and every run starts empty unless
a checkpoint restored it (records `marker_map` and `marker_obs`). Inputs
`points3d` and `markers3d` form Input Group `frame` (ExactKey on `sequence`, 500 ms timeout,
`DropIncomplete`: a frame missing one input is dropped and counted in
`input_group_metrics()`). The output `posed_frame` carries the pose, the status (ok,
relocalized or lost), the world epoch, the residual, the inlier count, the keyframe flag, the
map ID of each marker, and the frame's points and markers unchanged. Lost frames are emitted
too, so downstream sees every frame. Parameters: `min_markers`, `max_residual_mm`. Operation
`tracking.reset_map` empties the map and returns `markers` (the count cleared) and
`world_epoch`. At Freeze, `export_artifact()` publishes the map (`marker_map`, "FEMM") and the
keyframe observations (`marker_obs`, "FEMO") as File artifacts when the phase declares them.

## `scan.frame_replay`

A source node (DedicatedThread, `NotRecoverable`) that replays an `fe_scan_sim` directory
like a camera. `prepare()` loads the frames into a buffer pool. During the run a virtual
camera captures frame k at t0 + k / `fps` into a ring of `ring` frames; when the ring is full
the oldest waiting frame is overwritten and counted as dropped. The node emits one frame per
activation, with `sequence` = k and event time = its capture time, so end-to-end latency
includes queueing. Its out-edges are Block, so the ring is the only place it drops frames.
Parameters: `directory` (required), `fps`, `frames`, `loops`, `ring`. Operation
`frame_replay.stats` returns `captured`, `emitted` and `dropped`.

## Preview fusion

`PreviewFusion` ([preview.h](include/flowengine_scanner/preview.h)) averages the posed laser
points of every frame in a sparse voxel grid: 0.5 mm voxels (at least), 8³ voxels per block,
blocks in an open-addressing hash, a dense voxel index and occupancy bitmasks per block. Each
voxel keeps the mean of its points, the summed view directions, its weight, the number of
distinct frames and a normal. The normal is the smallest-eigenvalue eigenvector of the
covariance of the voxel means within `normal_radius` (default 1: 3x3x3), oriented towards the
sensor. It is refitted when a block is emitted, only for voxels that got points and whose
weight doubled since the last fit. Fewer than 4 means, or a line-like neighbourhood, keep the
previous normal (zero until the first fit).

`PreviewDelta` carries every block that changed since the previous delta with its full
contents, so applying a delta replaces blocks. `merge_preview_deltas()` merges two consecutive
deltas (union, newer contents win), so a consumer that applies whatever it receives ends with
exactly the producer's blocks. Deltas are numbered from 1; a merged delta covers
`[first_delta, last_delta]`, and `PreviewMirror::apply()` reports a gap. `reset` drops every
block first: the first delta of a run and the first after a world epoch change. The encoding
is versioned ("FEPV", version 1); the block digest (sum of FNV block hashes) does not depend
on block order.

## `scan.preview_fusion`

Input `posed_frame`, output `preview_delta`, InstanceSerial, RunScoped. Parameters `voxel_mm`
(0.5 to 100) and `normal_radius` (1 to 3). Lost frames are not fused; a frame of another
world epoch clears the grid. The node counts gaps in the input `sequence` (frames skipped by
the DropOldest edge in front of it).

`preview_fusion.export_snapshot` writes the current points as binary little-endian PLY
(`float x y z nx ny nz weight, ushort frames`) when `path` is not empty, and returns
`blocks`, `voxels`, `digest`, `world_epoch`, `frames_fused`, `frames_lost`, `deltas`,
`resets` and `sequence_gaps`.

## Main graph

`build_main_graph()` ([main_graph.h](include/flowengine_scanner/main_graph.h)) builds
source → `extract_left`, `extract_right`, `detect` → `laser_recon`, `marker_recon` →
`tracking`, with the graph output `posed_frame`. Every edge is Block (capacity 2 by default).
The source is `scan.frame_replay` by default. `workers` (default 3) goes to the three
recognition nodes, which share one task pool (9 helper threads; see "Shared worker pool"
under Timing). The pool is named per `build_main_graph()` call, so separately built graphs
never share it; instances of one revision (a Run Plan instantiates its Main revision for each
run) do, which is safe: `TaskPool::run()` takes several callers at once and each worker
stops with its own node. Under load frames are dropped in the source's ring. Back-pressure bounds
queue depth, not time: a branch that stalls for more than the 500 ms Input Group timeout of
`laser_recon` or `tracking` also drops that frame there (counted in `input_group_metrics()`).

The preview branch may degrade: `tracking` → `preview_fusion` is DropOldest (the edge's
`EdgeMetrics::dropped` counts the frames it skips), and the graph output `preview` is
Coalesce with capacity 1 and `preview_delta_coalesce()`. While `on_output` is busy, new
deltas merge into the queued one, so no block is lost. The capacity is 1 because a Coalesce
queue of two packets drops the older one when the merged one would exceed `max_bytes`, and a
Coalesce edge without a merge function replaces the queued packet. Merged deltas come from a
pool of 1 to 256 MiB buffers; a larger one (a long consumer stall) gets a buffer of its own
size rather than failing the run. Each merge copies the whole union, so a consumer that stays
slow makes merging cost grow with the backlog. `posed_frame` stays Block.

Limits of the tracker: frames with more than 1024 markers are lost (`kMaxFrameMarkers`). The
fast path has no ambiguity check; it assumes the motion between frames is well below the
marker spacing (with a regular grid of spacing s, more than about s/2 can snap to the
neighbours).

The fragment branch (`MainGraphOptions::fragments`): `tracking` → `fragment_fusion` →
`fragment_store`, both edges Block. Unlike the preview, the fragments feed the final result,
so this branch may not drop frames: when it falls behind, back-pressure reaches the source.
`build_scan_plan()` builds the Main graph with `outputs = false` (no `posed_frame` and
`preview` graph outputs): a Run Plan phase has no `on_output` callback, so graph outputs would
fill up and stall the run.

## Fragments

`FragmentFusion` ([fragments.h](include/flowengine_scanner/fragments.h)) fuses runs of posed
frames that see about the same markers into fragments, at the output resolution (0.5, 0.2 or
0.1 mm). A fragment closes when a frame's inlier markers overlap the fragment's first frame's
by less than `min_marker_overlap` (Jaccard, 0.5), after `max_duration_ms` (2 s), at
`max_voxels` (2^20) or on a world epoch change. Each voxel keeps the mean point, the mean view
direction and the weight. A fragment also keeps every marker its frames saw, with the mean
world position over those frames: the "old" coordinates of the Kabsch correction.

A record is 12 bytes: a 16-bit position in its 16³-voxel block (at most 0.06 µm off for
0.5 mm voxels; the test measures 0.105 µm round-trip with float rounding), an octahedral
view direction (0.0035° max error) and a 16-bit weight. Records keep the view direction, not
a normal: within one fragment the stripes are too sparse at 0.1 to 0.2 mm to fit normals,
so Finalize fits them on the merged grid. The store file ("FEFS") appends each fragment with
its own checksum and flushes it; `finish()` writes an index and a footer and syncs. A reader
trusts only a finished file; `recover()` keeps every complete fragment of an unfinished one.
Finalize reads the store by index: each fragment once when it is corrected, then once more for
every merge tile its box meets (`merge.fragment_reads` in the report).

## `scan.fragment_fusion` and `scan.fragment_store`

`scan.fragment_fusion`: input `posed_frame`, output `fragment`, InstanceSerial, RunScoped.
A closed fragment is encoded over the next input frames, `blocks_per_frame` (256) blocks per
frame, so that no activation pays for a whole fragment; `flush()` emits the rest.

`scan.fragment_store`: input `fragment`, Persistent, not repeatable. It writes to the temporary
file of the phase's `fragment_store` File artifact, or to the file `path` outside a plan.
Freeze: `prepare_freeze()` finishes the file, `snapshot()` records its fragment count, size
and last checksum, `export_artifact()` publishes it. Restoring a checkpoint fails: the file
belongs to the run that wrote it. Operation `fragment_store.stats` returns `fragments`,
`records` and `bytes`.

## Run Plan `laser_scan`

`build_scan_plan()` ([scan_plan.h](include/flowengine_scanner/scan_plan.h)) builds two phases:

- **Main**: ContinuousStream with freeze, not repeatable. It ends when the source ends; the
  freeze exports `marker_map`, `marker_obs` and `fragment_store` (File artifacts, required),
  which are bound to Finalize under the same names.
- **Finalize**: FiniteBatch. It declares `marker_map_final`, `final_cloud` (PLY),
  `final_mesh` (PLY) and `report` (JSON). The engine publishes them atomically when the
  phase commits.

```text
bundle_adjust ──correction──► fragment_merge ──cloud──► outlier_filter ──cloud──► mesher
      │                                                       │                     │
      └──────────────report──────────► quality ◄────stats─────┴──────stats──────────┘
```

Every Finalize edge is Block. Every output is deterministic, so `Engine::rerun_phase` of
Finalize gives byte-identical artifacts. A failed Finalize ends the run as
`MainSucceededFinalizeFailed`, and a rerun can complete it without scanning again.

## Finalize

- **`scan.bundle_adjust`** (source). `prepare()` reads and validates `marker_map`,
  `marker_obs`, the store index and the calibration (the phase's `calibration` artifact,
  else `calibration_path`; `build_scan_plan()` passes the Main graph's); errors name the
  artifact. The first activation solves, publishes `marker_map_final` (the adjusted map, same
  format) and the report; each later activation emits one `FragmentCorrection` for a fragment
  of the final world epoch. A final epoch without fragments (a reset near the end) is not an
  error: the report says `store.final_epoch_empty`, the cloud and the mesh are empty.
  - **Solver** (`solver` `lm`, [bundle_adjust.h](include/flowengine_scanner/bundle_adjust.h)):
    Levenberg-Marquardt over the keyframe poses (6-DoF) and the marker positions (3-DoF). The
    first keyframe is fixed (the gauge keeps the tracker's world frame); the stereo baseline
    fixes the scale. Residual: the stereo reprojection of each marker against the observed
    image of its centre in both cameras, with a Huber loss (`huber_px` 0.5). The ellipse
    centre of a tilted disc is biased, so the observation is the disc-centre correction
    `scan.marker_recon` triangulates from (ellipse centres only when an outline is
    degenerate). The poses are Schur-eliminated: markers are bounded by the object, keyframes
    grow with the scan, so the reduced system is on the markers. It is never formed:
    conjugate gradients with a block-Jacobi preconditioner (the 3x3 diagonal blocks of the
    Schur complement) apply it with one pass over the observations. Single-threaded, sums in
    a fixed order: the output is bit-identical between runs. `solver` `identity` keeps the
    P5a behaviour (copied map, identity corrections) for comparison.
  - **Corrections**: per fragment, the weighted Kabsch transform (weights: observations) from
    its stored marker positions to the adjusted ones. Fewer than 3 adjusted markers, or a
    layout whose spread across its best line is below `min_spread_mm` (5), gives the
    identity and counts in `ba.fragments_identity`.
  - The node writes the adjusted keyframes to `keyframes_final_path` (marker_obs format) when
    set. Its `activation_timeout_ns` is 30 min (`FinalizeGraphOptions`; the design's bound,
    50 times the measured solve of a 3 h scan, see [Timing](#fragments-and-finalize)).
    Cancel is checked in every LM iteration and every conjugate-gradient step.
- **`scan.fragment_merge`** reads each corrected fragment from the store and counts its
  voxels per block (the census). `flush()` merges tile by tile (weighted means of position and
  view direction per output voxel; normals fitted on the merged grid and oriented towards the
  merged view direction) into a scratch cloud file and passes a reference to it downstream.
- **`scan.outlier_filter`** groups the voxels into 1 mm cells, finds connected components
  (26-neighbourhood) and removes the components smaller than
  max(`min_component_voxels` (50), `min_component_fraction` (0.05) × the largest). The
  wrong-plane points of [Accuracy](#accuracy) form small separate islands, so they go. The
  limit: a real separate piece smaller than 5 % of the largest is removed too. The coarse
  cells keep a 0.2 mm cloud connected where its stripes leave gaps. The components are
  global: one table of the occupied cells (about 45 bytes per 1 mm cell, not per voxel), the
  merged cloud read twice. The second pass streams `final_cloud.ply` and writes a keep mask
  (one bit per voxel) instead of a filtered copy.
- **`scan.mesher`** builds a narrow-band TSDF (2 voxels each side) from the points with a
  normal, and runs Marching Cubes per 8³ block. Vertices on block boundaries are shared through
  a global edge key, so the mesh has no cracks. Ambiguous cube cases are triangulated so that no
  diagonal joins two edges of one face; the result has no non-manifold edge. It meshes tile
  by tile and streams `final_mesh.ply` (vertices and faces are staged in two scratch files
  because the PLY header needs their counts first).
- **`scan.quality`** writes report.json with sorted keys and no times or paths. It holds the
  merge counts, the dedup factor d (points per record), the overlap factor (records per voxel),
  the outlier counts, the mesh counts, the store size and the BA fields: `ba.rms_before_px` /
  `ba.rms_after_px` (reprojection RMS), `ba.rms_before_mm` / `ba.rms_after_mm` (RMS of
  |keyframe pose × triangulated marker − map marker| over the observations, mm),
  `ba.max_correction_mm` (the largest displacement a correction applies to a fragment
  marker), `ba.fragment_fit_rms_mm` / `ba.fragment_fit_max_mm` (Kabsch residual),
  `ba.iterations`, `ba.solver`, `ba.fragments_corrected` / `ba.fragments_identity`. With
  the identity solver the residual fields are null.

### Out of core

Finalize's memory is bounded by tile budgets, not by the scan
([finalize.h](include/flowengine_scanner/finalize.h)):

- **Tiles.** A tile is a run of consecutive blocks in (z, y, x) order, the order of the cloud
  and of the mesh. Each tile is processed with a halo: the blocks whose points it reads (the
  normal fit's 3 x 3 x 3 cells for the merge, 1 to 2 blocks; the TSDF band for the mesher, 1
  block). The planner cuts the tiles from a census so that a tile *with its halo* holds at
  most `tile_voxels` (merge, 4 M) or `tile_points` (mesher, 2 M); the count is exact, including
  the halo of the empty rows a tile spans. Every value inside a tile is computed from the same
  inputs in the same order as with one tile, and tiles are written in order, so the outputs do
  not depend on the tiling, byte for byte (one tile is the special case, budget 0).
- **Mesh across tiles.** An edge vertex stays in the edge table until no later tile can reach
  it (its block key is at or below the tile's last key), so vertex numbers and sharing are
  those of one tile: no crack, no duplicate, no renumbering.
- **Scratch files.** The merged cloud (32 bytes per voxel plus 16 per block), the keep mask
  and the mesh staging files go to `work_dir` (merge parameter), else the staging directory
  of the phase's optional `finalize_work` artifact, which the engine deletes with the attempt.
  They are removed on success, failure and cancel (rollback actions as well as the nodes).
  The merge checks the free disk before writing; a write error stops a stage at the next
  block with the path, byte count and OS reason. Cancel is checked per tile, per fragment
  read and every 4096 blocks.

Peak RSS bound (fitted on the runs below): about 30 MiB + 8 bytes x final voxels (the outlier
cell table, the census, the fragment boxes) + max(210 bytes x `tile_voxels`, 310 bytes x
`tile_points`). With the defaults that is about 0.8 GiB + 8 bytes per voxel: 1.2 GiB at 50 M
voxels, under 4 GiB up to about 400 M.

Scale test: `fe_scan_run synth` stores at 0.1 mm (a wavy surface, 512 x 512-voxel fragments
overlapping by 64), `finalize --solver identity --outputs 0` (sizes counted, no PLY written),
default budgets, M1 with 14.7 of 15 GB swap in use:

| Final voxels | 5 M | 20 M | 50 M |
|---|---|---|---|
| Store (fragments) | 91 MB (25) | 365 MB (81) | 922 MB (196) |
| Finalize wall time | 9.2 s | 76.3 s | 224.8 s |
| merge / outlier filter / mesher | 1.60 / 0.23 / 7.41 s | 25.6 / 1.05 / 49.7 s | 85.9 / 2.98 / 136.0 s |
| Peak RSS | 833 MiB | 776 MiB | 900 MiB |
| Tiles merge / mesher | 2 / 4 | 22 / 29 | 62 / 76 |
| Fragment reads | 49 | 1468 | 4964 |
| Merged cloud scratch | 162 MB | 647 MB | 1.62 GB |
| final_cloud.ply / final_mesh.ply | 150 MB / 267 MB | 600 MB / 1.06 GB | 1.50 GB / 2.66 GB |
| Mesh vertices / triangles | 7.0 M / 14.0 M | 28.0 M / 56.0 M | 70.0 M / 139.9 M |

The stage peaks on 20 M (`--tile-voxels` / `--tile-points` set so one stage dominates): merge at
4 M voxels 774 MiB, mesher at 2 M points 726 MiB, both at 0.2 M 145 MiB (the per-voxel part).
Before the halo was counted the tiles held 2.4 to 2.6 times their budget (20 M: 1848 MiB).

Disk with PLY output: merged cloud + keep mask + final_cloud.ply + the mesh staging files +
final_mesh.ply, at most about 8.4 GB at 50 M voxels (the store not included).

Time: about 4.5 µs per final voxel at 50 M, two thirds in the mesher. A 3 h scan with 50 M final
voxels needs about 4 min of Finalize plus the 35 s bundle adjustment. That is an estimate: the
merge also reads each fragment once per tile its box meets (25 times on average at 50 M here,
from the page cache), and a real 3 h store (about 5400 two-second fragments, 2 to 5 GB) has
other fragment shapes than this synthetic one.

## `fe_scan_run`

```sh
build/scanner/fe_scan_sim --out /tmp/frames --frames 400 --fps 15
build/scanner/fe_scan_run run --dir /tmp/frames --out /tmp/scan --voxel 0.5 --reruns 2 \
    [--marker-noise 0.2]
build/scanner/fe_scan_run finalize --out /tmp/scan --solver identity --prefix identity_
build/scanner/fe_scan_run finalize --out /tmp/scan --solver lm --prefix ba_
build/scanner/fe_scan_run finalize --out /tmp/scan --tile-voxels 20000 --tile-points 20000
build/scanner/fe_scan_run synth --out /tmp/syn --points 50000000 --voxel 0.1
build/scanner/fe_scan_run finalize --out /tmp/syn --solver identity --outputs 0
build/scanner/fe_scan_run evaluate --dir /tmp/frames --out /tmp/scan --prefix ba_ --solver lm
build/scanner/fe_scan_run run --dir /tmp/loop --out /tmp/l0 --fragment-ms 1000 --fragment-overlap 0.3
build/scanner/fe_scan_run evaluate --dir /tmp/loop --out /tmp/l0 --scene strip --marker-spacing 40
```

`run` executes the plan with the frames replayed at `--fps`, copies the artifacts and the
calibration to OUT, reruns Finalize N times and compares the SHA-256 of each artifact, then
prints report.json and the peak RSS. `--marker-noise PX` sets `scan.marker_recon`'s
diagnostic `test_noise_px`: seeded Gaussian noise on the ellipse centres before
triangulation, which the tracker turns into map and pose error (the bundle adjustment sees
the same noisy observations). `--fragment-ms` and `--fragment-overlap` set
`scan.fragment_fusion`'s `max_duration_ms` and `min_marker_overlap`. `finalize` runs the Finalize graph alone on the copied Main
artifacts with `--solver`, writes its outputs as OUT/P* and reports the time, the peak RSS
and each node's busy time; its scratch files go to OUT. `--tile-voxels` and `--tile-points` set
the tile budgets, `--outputs 0` writes no PLY file (the sizes are still reported). `synth` writes
a deterministic Finalize input of about N voxels for scale tests (empty marker files; use
`--solver identity`).
`evaluate` (`--scene` and `--marker-spacing` as the frames were rendered) prints the drift (the
keyframe positions after aligning on the keyframes of the first 2 s only, the largest error
per tenth of the frames), aligns the world frame with the truth on the keyframe poses of
P`keyframes_final.bin` and prints the keyframe pose error, the map error of
P`marker_map_final.bin`, the reprojection RMS of the true poses and markers on the
observations, the fragment approximation error (each fragment's markers moved by its
correction against the truth, and the corrected tracking poses of the keyframes inside a
fragment against the adjusted and the true ones; the frames each fragment spans, its markers
and the frames lost inside it), then compares P`final_cloud.ply` and the
mesh vertices with the scene mesh. Its last line splits the mesh vertices beyond 0.5 mm by
their distance in mesh edges to the mesh boundary (a vertex of an edge with one triangle): on
the boundary, 1 to 2 edges from it, and interior (more than 2). The open border of a scan is
a mesh boundary (so is the border of a hole in it), so the first two count fringe artifacts,
the interior count is the error inside the scanned surface.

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

### Tracking

`scanner_tracking_test` (suite `accuracy`) renders 240 frames of the `test_part` orbit at
1600x1200, σ = 2, runs marker detection and reconstruction, and tracks. The estimated
trajectory is compared with the truth after one rigid alignment (the world frame is frame 0's
camera). Measured on an M1:

| Quantity | Result | Checked |
|---|---|---|
| Frames posed / lost | 240 / 0 (18.0 markers per frame) | ≥ 90 % posed |
| Translation error rms / max | 0.0184 / 0.0522 mm | rms < 0.05 mm, max < 0.2 mm |
| Translation rms first / second half, drift slope | 0.0180 / 0.0188 mm, 2.2e-5 mm/frame | reported |
| Rotation error rms / max | 0.00407° / 0.01017° | rms < 0.01° |
| Map: confirmed markers, error rms / max | 43 of 45, 0.0270 / 0.136 mm | ≥ 30, rms < 0.05 mm, max < 0.5 mm |
| Keyframes | 8 | reported |
| Relocalization at frame 60 / 200 (map kept, no prediction) | 0.0133 mm, 0.0029° / 0.0196 mm, 0.0043° | posed, within the targets |
| `track()` median / p95 / max | 0.021 / 0.026 / 0.042 ms | reported (budget 0.5 ms) |

The synthetic cases in the same test check the two-observation rule, loss with fewer than 4
markers, jumps and gaps, garbage input, repeated frames, crowded (ghost) markers, frames with
too many markers, symmetric layouts (grid, rectangle, square, mirror about a marker line: lost,
never a wrong pose) and `reset()`. `scanner_graph_test` checks frame order, the replay drop
counter, the Input Group timeout and `tracking.reset_map` in graphs.

### Preview

`scanner_preview_test` (suite `accuracy`) runs the same 240 frames (σ = 2) through
recognition, reconstruction, tracking and `PreviewFusion`, aligns the trajectory with the
truth once, and compares every voxel with the `test_part` mesh. Measured on an M1 with
`normal_radius` 1:

| Quantity | Result | Checked |
|---|---|---|
| Voxels | 114006 | reported |
| Inlier (≤ 0.5 mm) distance rms / median / p95 / max | 0.0081 / 0.0036 / 0.0113 / 0.373 mm | rms < 0.03, p95 < 0.05 mm |
| Outliers (> 0.5 mm) | 1920 (1.68 %), nearest 17.05 mm | < 2.5 %, nearest > 5 mm |
| Outliers among voxels seen in ≥ 3 frames | 0.79 % | reported |
| Rms over all voxels (each capped at 50 mm) | 5.41 mm | reported |
| Inliers with a normal | 93.9 % | ≥ 90 % |
| Normal error median / p95 / > 30° | 0.26° / 1.96° / 0.57 % | median < 2°, p95 < 10° |
| Coverage (truth laser samples with an inlier voxel within 0.5 mm) | 92.77 % | > 90 % |
| `integrate` + `take_delta` median / p95 | 0.426 / 0.582 ms | reported (budget 2 ms) |

The target was an rms of about 0.1 mm. It holds for the inliers only: the outliers are the
wrong-plane laser points of [Accuracy](#accuracy), 17 mm or more off the surface, and they
repeat over frames, so neither the weight nor the frame count separates them. The preview
keeps them (it has no cross-frame check); the Finalize outlier filter (P5) is the place to
remove them. With `normal_radius` 2, 98.4 % of the inliers get a normal (median 0.19°, p95
2.46°) at about twice the cost (0.76 / 1.08 ms), so the default is 1.

The unit tests check the encoding (round trip, every rejection), merging (union, reset,
errors, a random walk of merges against the producer), plane normals, changed blocks, lost
frames and epoch resets. `scanner_graph_test` checks that deltas reach a prompt consumer in
frame order, and that a slow consumer (4 ms per delta, a frame every 300 µs) rebuilds exactly
the PLY that `export_snapshot` writes while both DropOldest (about 71 frames) and Coalesce
(about 63 deltas) trigger, across an epoch change and lost frames.

### Final cloud and mesh

`fe_scan_run` on 400 frames (`test_part`, 1600x1200, σ = 2, replayed at 15 fps so that no
frame is dropped), measured on an M1. Distances are to the `test_part` mesh after aligning
the trajectory with the truth on the 27 keyframes. Coverage: true laser samples with a final
point within 0.5 mm. Chamfer: mean distances, each capped at 1 mm.

| Quantity | 0.5 mm | 0.2 mm |
|---|---|---|
| Fragments / records / fused points | 16 / 448126 / 1214302 | 16 / 965544 / 1214302 |
| d (points per record) / records per voxel | 2.71 / 2.65 | 1.26 / 1.68 |
| Voxels before / after the outlier filter | 169397 / 165345 | 575381 / 567957 |
| Removed by the filter | 4052 (2.39 %), all of them > 0.5 mm off | 7424 (1.29 %), all of them > 0.5 mm off |
| Cloud rms / p95 / max | 0.0090 / 0.0136 / 0.471 mm | 0.0084 / 0.0143 / 0.471 mm |
| Cloud points beyond 0.5 mm | 0 (target < 0.1 %) | 0 (target < 0.1 %) |
| Coverage | 94.77 % | 95.14 % |
| Chamfer cloud→truth / truth→cloud / symmetric | 0.0062 / 0.2034 / 0.1048 mm | 0.0063 / 0.1216 / 0.0640 mm |
| Mesh vertices / triangles | 231672 / 451435 | 1307764 / 2512334 |
| Mesh vertex rms / p95 / max | 0.061 / 0.041 / 1.17 mm | 0.0153 / 0.0137 / 0.694 mm |
| Mesh vertices beyond 0.5 mm | 998 (0.43 %) | 10 (0.001 %) |
| of them on the mesh boundary / 1-2 edges from it / interior | 982 / 14 / 2 | 10 / 0 / 0 |
| Non-manifold edges | 0 | 0 |

The truth→cloud Chamfer term is the coverage gap (surface the trajectory never lit, capped at
1 mm), not an error of the points. At 0.5 mm the mesh rounds sharp edges and open borders by
up to about one band width (1 mm); the 0.2 mm mesh has a narrower band. The cloud's largest
removed component was 0.94 % (0.5 mm) and 0.55 % (0.2 mm) of the largest kept one, which is
why the fraction is 0.05. The table is the identity solver, so it measures fusion, merge,
filter and mesher; [Bundle adjustment](#bundle-adjustment) compares it with `lm`.

#### Merge normal gate

The merge fits each voxel's normal over the 3 x 3 x 3 normal cells around it and gives none
when the second eigenvalue is below `MergeOptions::normal_line_ratio` (0.1) times the
largest. With the preview fit's 0.01 a single laser stripe at the outer fringe of a scan
passed: its neighbourhood is nearly a line, the fitted normal turns freely about the stripe,
and the mesher's splat, d = n . (x - p), moves the zero crossing there 0.5 to 1.3 mm off the
surface. On the 0.2 px slow-drift loop the mesh had 1349 vertices beyond 0.5 mm while the
cloud had none: 1249 on the mesh boundary, 81 one or two edges from it, 19 inside. The ratio
applies to the merge only (internal, not a node param; the preview and `smallest_eigenvector`
keep 0.01). A voxel without a normal is kept in the cloud but adds nothing to the mesh, and
the halo does not depend on the ratio, so tiled and single-tile merges stay byte-identical.

Ratios against the previous 0.01, Main once per column, Finalize with each ratio on the same
artifacts, `lm` (beyond 0.5 mm: on the boundary / 1-2 edges / interior; vertex change against
0.01):

| Run | 0.01 (before) | 0.05 | **0.1** | 0.2 |
|---|---|---|---|---|
| Loop 0.2 px: beyond 0.5 mm | 1349 (1249 / 81 / 19) | 193 (178 / 13 / 2) | **17 (17 / 0 / 0)** | 1 (1 / 0 / 0) |
| Loop 0.2 px: mesh vertices, rms | 1903676, 0.0580 mm | −0.9 %, 0.0526 mm | **−1.8 %, 0.0510 mm** | −3.2 %, 0.0497 mm |
| Loop 0.1 px: beyond 0.5 mm, vertices | 87 (83 / 2 / 2), 1899223 | 4, −0.9 % | **4, −1.7 %** | 4, −3.0 % |
| Loop none: beyond 0.5 mm, vertices | 3, 1902975 | 3, −0.8 % | **3, −1.6 %** | 1, −2.9 % |
| test_part 0.5 mm: beyond 0.5 mm | 1145 (1122 / 20 / 3) | 1109 | **1026 (1012 / 12 / 2)** | 827 |
| test_part 0.5 mm: vertices, rms | 233474, 0.0644 mm | −0.4 %, 0.0636 mm | **−0.8 %, 0.0619 mm** | −1.7 %, 0.0578 mm |
| test_part 0.2 mm: beyond 0.5 mm, vertices | 10, 1319335 | 10, −0.4 % | **10, −0.8 %** | 10, −2.0 % |
| test_part 0.1 mm: beyond 0.5 mm, vertices | 7, 4210513 | | **7, −0.6 %** | |
| Voxels with a normal (loop 0.2 px / test_part 0.5, 0.2, 0.1 mm) | 95.4 / 97.6, 99.0, 99.3 % | 93.9 / 97.3, 98.8 % | **91.8 / 96.8, 98.5, 98.9 %** | 86.4 / 95.2, 97.4 % |

The cloud, its coverage and its distances do not change (only the normals do). 0.1 removes the
loop's fringe vertices (1349 → 17) for 1.8 % of the vertices (where they go was not isolated;
the boundary vertex count rises by 2 to 5 %, so the border presumably recedes); 0.05 leaves
ten times as many, 0.2 costs nearly twice the vertices for 16 more. On test_part the 0.5 mm
outliers are the rounded borders and edges described above, which the gate barely touches;
the denser grids lose 0.6 to 0.8 % of the vertices and no accuracy, so one ratio serves every
spacing. Identity at 0.2 px: 1475 → 218 (217 on the boundary).

`scanner_preview_test` (240 frames, 0.5 mm) also runs the fragments, the merge, the filter and
the mesher and checks: cloud points beyond 0.5 mm < 0.1 % (measured 0), cloud rms < 0.03 mm
(0.0080), coverage > 90 % (92.59 %), mesh vertex p95 < 0.1 mm (0.0385), no non-manifold edge.
`scanner_finalize_test` checks the record precision, the encodings, fragment splitting, store
recovery and corruption, the tracker export and restore, the merge, the merge's line gate (a
two-voxel stripe gets no normal at 0.1 and all at 0.01, a plane gets them at both), the
boundary hops of `fe_scan_run evaluate` (the rings of a grid, none on a sphere), the filter,
the Marching
Cubes table on random fields (every one of the 256 cases, no non-manifold edge), a closed
sphere (Euler characteristic 2, no boundary edge) and a plane across block boundaries (no
crack), and the tiles: a many-tile merge and mesh equal one tile (a plane, a sphere whose
centre is a block corner, an island 25 mm above the plane in four blocks), the island removed
across tiles, a component that is the largest only after its parts are joined, cancel in the
middle of the merge and of the mesher, and unsorted blocks refused. `scanner_plan_test` runs the
plan end to end with a byte-identical rerun, a Finalize
failure (`MainSucceededFinalizeFailed`) followed by a successful rerun, a corrupt store and a
missing marker_map (the error names the artifact), a cancel during Finalize (`Canceled`,
no Finalize artifact published), and the scratch files: none left after a run with small tiles
(same outputs as one tile), a failed mesh output, and a cancel during the merge.

The out-of-core Finalize gives the same bytes as the in-memory one: `fe_scan_run run` on these
400 frames writes `final_cloud.ply` and `final_mesh.ply` identical to the previous version at
0.5 and 0.2 mm, and `finalize` with tiles of 8000 to 60000 voxels and 15000 to 50000 points (up
to 254 tiles) gives the same files again.

### Bundle adjustment

The same 400 frames at 0.5 mm, Finalize run twice on the same Main artifacts
(`fe_scan_run finalize --solver identity` / `--solver lm`), each evaluated on its own
keyframes. Two cases: no added noise, and a drift case with `--marker-noise 0.2` (0.2 px
Gaussian noise on every ellipse centre before triangulation, seed 1). The noise is
deterministic, the tracker sees it the way it would see a worse detector, and BA sees the
same noisy observations, so neither side gets information the other does not. Measured on an
M1 (27 keyframes, 51 adjusted markers, 16 fragments; the swap was nearly full, 14.7 of
15 GB):

| Quantity | No noise: identity | No noise: lm | 0.2 px: identity | 0.2 px: lm |
|---|---|---|---|---|
| Keyframe position error rms / max | 0.0238 / 0.0451 mm | 0.0389 / 0.0888 mm | 0.1807 / 0.4414 mm | **0.1055 / 0.1931 mm** |
| Keyframe rotation error rms / max | 0.0057° / 0.0111° | 0.0083° / 0.0192° | 0.0421° / 0.1018° | **0.0242° / 0.0422°** |
| Map error rms / max (53 confirmed markers) | 0.0333 / 0.219 mm | 0.0329 / 0.216 mm | 0.0659 / 0.287 mm | **0.0582 / 0.286 mm** |
| Reprojection rms (lm report: before = tracker, after = BA) | 0.0920 px | 0.0760 px | 0.2967 px | 0.2664 px |
| Consistency rms (lm report: before, after) | 0.0295 mm | 0.0267 mm | 0.0724 mm | 0.0691 mm |
| Fragment markers vs truth rms / max | 0.0442 / 0.402 mm | 0.0428 / 0.391 mm | 0.0677 / 0.320 mm | **0.0568 / 0.312 mm** |
| Keyframes inside fragments, corrected pose vs truth rms | 0.0238 mm | 0.0366 mm | 0.1807 mm | 0.1692 mm |
| Cloud rms / p95 / max | 0.0090 / 0.0136 / 0.471 mm | 0.0087 / 0.0126 / 0.473 mm | 0.0304 / 0.0554 / 0.446 mm | **0.0236 / 0.0429 / 0.492 mm** |
| Cloud points beyond 0.5 mm | 0 | 0 | 0 | 0 |
| Mesh vertex rms / p95 | 0.0640 / 0.0434 mm | 0.0644 / 0.0431 mm | 0.0706 / 0.0688 mm | **0.0665 / 0.0615 mm** |
| Mesh vertices beyond 0.5 mm | 1130 (0.484 %) | 1145 (0.490 %) | 1225 (0.525 %) | **1067 (0.456 %)** |
| LM iterations / CG steps, converged | | 6 / 192, yes | | 8 / 255, yes |
| Fragments corrected / identity, max correction | | 16 / 0, 0.026 mm | | 16 / 0, 0.095 mm |

The mesh rows were measured before the merge's line gate
([Merge normal gate](#merge-normal-gate)); with it the no-noise columns have 998 and 1026 vertices beyond 0.5 mm, rms 0.0612 and
0.0619 mm (the 0.2 px columns were not re-measured).

With drift, BA lowers the keyframe error by 42 % (rms) and 56 % (max), the map error by
12 %, the cloud rms by 22 % and p95 by 23 %. Without noise, the cloud is not worse (rms
0.0090 → 0.0087, p95 0.0136 → 0.0126 mm) and the mesh is the same within 15 of 233k vertices
(0.484 → 0.490 % beyond 0.5 mm), but **the keyframe poses are**: 0.024 → 0.039 mm rms. This
is the observation model, not the solver: the true poses and markers reproject onto these
observations with 0.0889 px rms, more than BA's optimum (0.0760 px) and less than the
tracker's (0.0920 px). So BA reaches a lower cost than the truth; in the no-noise case the
remaining error of the observations (detector, disc-centre model on rendered images) is of
the size of the improvement there is to make, and BA fits it. With 0.2 px noise the truth
reprojects at 0.2947 px against BA's 0.2664 px, and BA's gain dominates.

Fragment approximation: a rigid correction per fragment cannot follow pose noise inside a
fragment, so the corrected poses of the keyframes inside fragments improve much less than
the BA poses (0.181 → 0.169 mm with noise, against 0.106 mm for the BA poses themselves);
the fragment markers improve from 0.068 to 0.057 mm and the cloud follows them. The Kabsch
residual of the corrections is 0.042 mm rms (no noise) and 0.052 mm rms (noise), maximum
0.39 / 0.35 mm on single markers that one fragment saw in only a few frames; their weight is
their observation count, so they move a correction little. The added noise is per-frame jitter,
not slow drift; [Slow drift](#slow-drift) measures drift that accumulates along a scan.

`scanner_ba_test` checks: exact recovery of a perturbed problem from noise-free observations
(60 markers, 30 poses; 9.8 px → 1e-11 px, markers and poses within 1e-6), Huber against least
squares with 62 gross outliers (0.0045 against 0.149 mm marker error), cancel inside the
first iteration's conjugate gradients (`Cancelled`, problem unchanged), bit-identical
repeated solves, option validation, the Kabsch correction (a known transform, two markers,
collinear and near-collinear layouts give the identity), the problem built from a tracker
export with the map format unchanged, and a Finalize whose final epoch has no fragment
(success, `store.final_epoch_empty`, empty cloud and mesh). `scanner_plan_test` checks that
the plan's `marker_map_final` keeps the IDs, flags and counts and that the solver converged.

### Slow drift

On the `test_part` orbit every frame sees most of the markers, so the map cannot drift. A
hand-held scan of a long object does: each frame sees only the markers near it, new markers
enter the map with the pose of the moment, and the error accumulates along the sweep until the
scan comes back over markers it saw at the start. The `strip` scene and the `loop` trajectory
reproduce that ([simulator.h](include/flowengine_scanner/simulator.h)): a 960 x 440 mm wavy
plate (z = 10 sin(2πx/150) sin(2πy/110) mm, so in-plane drift shows as a distance to the
surface), markers at least 40 mm apart (192, about 15 per frame), and a 1.83 m racetrack (two
600 mm rows 200 mm apart, which share no marker, joined by half circles) at 61 mm/s, looking
down with a ±12° tilt. 480 frames at 15 fps: one lap (450 frames) and 2 s back over the start.

```sh
build/scanner/fe_scan_sim --out /tmp/loop --frames 480 --fps 15 --scene strip \
    --trajectory loop --marker-spacing 40
build/scanner/fe_scan_run run --dir /tmp/loop --out /tmp/l0 --voxel 0.5 --reruns 0 \
    [--marker-noise 0.1] [--fragment-ms 2000] [--fragment-overlap 0.5]
build/scanner/fe_scan_run finalize --out /tmp/l0 --solver identity --prefix id_
build/scanner/fe_scan_run evaluate --dir /tmp/loop --out /tmp/l0 --scene strip \
    --marker-spacing 40 --prefix id_ --solver identity
```

The drift is real, not injected: with no added noise the tracker's own error (rendered
images, σ = 2 DN) drifts the map. `--marker-noise` (the per-frame jitter of
[Bundle adjustment](#bundle-adjustment)) makes it larger, because the jitter of each frame
that adds markers to the map stays in it. *Drift* is the keyframe position error after
aligning on the keyframes of the first 2 s only (the world frame is the first frame); the other
rows align each solver's keyframes as a whole, as before. Main once per column, Finalize with
both solvers on the same artifacts (0.5 mm, default fragments), measured on an M1 (the 0.2 px
columns with the pose-only relocalization of [Tracking](#tracking); the run without it is in
the failure mode below). The render has the simulator fix described after the failure mode;
the fragment-length table and the failure-mode tables below were measured before it, on a
render whose frames 170, 171, 192 and 193 were lost. The mesh rows have the merge's line gate
of [Merge normal gate](#merge-normal-gate) (before it: 5, 3, 129, 87, 1475 and 1349 vertices
beyond 0.5 mm, the other tables below were measured without it):

| Quantity | none: identity | none: lm | 0.1 px: identity | 0.1 px: lm | 0.2 px: identity | 0.2 px: lm |
|---|---|---|---|---|---|---|
| Drift max (keyframes, start-aligned) | 0.253 mm | 0.101 mm | 0.987 mm | 0.236 mm | 1.292 mm | 0.447 mm |
| Keyframe position rms / max | 0.089 / 0.209 mm | 0.038 / 0.064 mm | 0.289 / 0.783 mm | 0.082 / 0.154 mm | 0.406 / 0.962 mm | 0.158 / 0.299 mm |
| Keyframe rotation max | 0.034° | 0.011° | 0.136° | 0.027° | 0.161° | 0.058° |
| Map error rms / max (154 markers) | 0.074 / 0.249 mm | 0.021 / 0.096 mm | 0.218 / 0.436 mm | 0.039 / 0.086 mm | 0.267 / 0.430 mm | 0.083 / 0.347 mm |
| Fragment markers vs truth rms | 0.071 mm | 0.029 mm | 0.214 mm | 0.044 mm | 0.266 mm | 0.079 mm |
| Keyframes inside fragments, corrected pose rms | 0.089 mm | 0.041 mm | 0.289 mm | 0.107 mm | 0.406 mm | 0.193 mm |
| Cloud rms / p95 | 0.0341 / 0.0644 mm | **0.0145 / 0.0274 mm** | 0.1014 / 0.1905 mm | **0.0254 / 0.0502 mm** | 0.1325 / 0.2466 mm | **0.0503 / 0.0972 mm** |
| Cloud points beyond 0.5 mm | 0 | 0 | 0 | 0 | 0 | 0 |
| Mesh vertices | 1877339 | 1873428 | 1879346 | 1867639 | 1884059 | 1870070 |
| Mesh vertex rms / p95 | 0.034 / 0.065 mm | 0.015 / 0.028 mm | 0.101 / 0.191 mm | 0.026 / 0.051 mm | 0.132 / 0.247 mm | 0.051 / 0.097 mm |
| Mesh vertices beyond 0.5 mm | 5 | 3 | 5 | 4 | 218 | 17 |
| of them on the mesh boundary / 1-2 edges from it / interior | 5 / 0 / 0 | 3 / 0 / 0 | 5 / 0 / 0 | 4 / 0 / 0 | 217 / 1 / 0 | 17 / 0 / 0 |
| Coverage | 98.08 % | 98.05 % | 98.03 % | 98.01 % | 98.00 % | 98.01 % |
| Frames fused (of 480) / fragments | 480 / 26 | | 480 / 26 | | 480 / 26 | |
| LM iterations, reprojection rms | | 8, 0.073 → 0.052 px | | 8, 0.174 → 0.133 px | | 8, 0.312 → 0.250 px |
| Max correction, Kabsch residual rms | | 0.149, 0.020 mm | | 0.614, 0.031 mm | | 0.780, 0.047 mm |

BA with one rigid correction per fragment removes most of the drift: the cloud rms falls by
57 %, 75 % and 62 %, the map error by 72 %, 82 % and 69 %, and every fragment is fitted (no
identity fallback: at least 17 markers per fragment). The rigid correction follows slow drift
where it could not follow jitter: at no noise the corrected keyframes inside fragments are
0.017 mm rms (0.071 max) from the BA keyframes. Without noise the BA keyframes are better here
(0.089 → 0.038 mm), unlike on the orbit, because the drift is larger than the observation
model's bias.

**How much drift is left inside a fragment.** The rendered run has no per-frame poses, so
`scanner_ba_test` measures it on the same scene and trajectory without images (exact surface
points on a 16 x 12 pixel grid per frame, Gaussian noise on the projected marker centres before
triangulation, the real `MarkerTracker`, `FragmentFusion`, `bundle_adjust()` and
`fit_fragment_correction()`). *Per frame* fits each frame's own markers to the adjusted map:
what a correction inside fragments (interpolation, per-frame corrections) reaches with the same
data (a proxy, not a strict bound: each frame's fit has its own noise). Pose error at a point 300 mm in front of the camera (the surface), 2 s fragments:

| Noise | Drift max | Cloud rms identity / per fragment / per frame | Pose rms identity / per fragment / per frame |
|---|---|---|---|
| 0.1 px | 0.226 mm | 0.0635 / 0.0313 / 0.0305 mm | 0.125 / 0.027 / 0.027 mm |
| 0.15 px | 0.377 mm | 0.1108 / 0.0474 / 0.0457 mm | 0.223 / 0.041 / 0.041 mm |
| 0.2 px | 0.540 mm | 0.1637 / 0.0625 / 0.0601 mm | 0.332 / 0.054 / 0.054 mm |

The per-fragment correction is within 3 to 4 % of the per-frame correction: what is left is the
error of the adjusted map, not the fragment approximation. A correction inside fragments is not
worth building for drift of this kind.

**Fragment length.** On this sweep the Jaccard rule closes most fragments before 2 s (mean 18.5
frames, 1.2 s; the longest 24 frames), so 4 s gives the same store (same SHA-256). Main rerun per
setting on the same frames (storage from the no-noise runs; the 0.1 px runs differ by < 0.1 %):

| Setting | Fragments (mean frames) | Records | Store | d | Records per voxel | lm cloud rms / p95, none | lm cloud rms / p95, 0.1 px | Mesh beyond 0.5 mm, 0.1 px |
|---|---|---|---|---|---|---|---|---|
| 0.5 s | 60 (8.0) | 1 645 927 | 20.4 MB | 2.18 | 1.60 | 0.0141 / 0.0265 mm | 0.0257 / 0.0507 mm | 28 |
| 1 s | 31 (15.5) | 1 519 579 | 18.6 MB | 2.36 | 1.49 | 0.0141 / 0.0265 mm | 0.0260 / 0.0518 mm | 64 |
| **2 s** (default) | 26 (18.5) | 1 475 317 | 18.1 MB | 2.43 | 1.45 | 0.0142 / 0.0266 mm | 0.0265 / 0.0527 mm | 75 |
| 4 s | 26 (18.5) | 1 475 317 | 18.1 MB | 2.43 | 1.45 | 0.0142 / 0.0266 mm | 0.0265 / 0.0527 mm | 75 |
| 2 s, Jaccard 0.3 | 17 (28.2) | 1 385 262 | 16.9 MB | 2.59 | 1.37 | 0.0142 / 0.0264 mm | 0.0276 / 0.0551 mm | 76 |
| 2 s, Jaccard 0.7 | 47 (10.2) | 1 600 173 | 19.7 MB | 2.24 | 1.56 | 0.0141 / 0.0266 mm | | |

Shorter fragments buy at most 3 % of cloud rms (0.5 s: 0.0257 against 0.0265 mm at 0.1 px)
for 12 % more records; a looser Jaccard (0.3) saves 6 % of the records and costs 4 %. The
synthetic test agrees (0.2 px: 0.0618 mm at 0.5 s, 0.0625 mm at 2 s, for 2.3 times the
fragments). The defaults (2 s, Jaccard 0.5) stay.

**Loop closure beyond the tracker's gates (fixed by the pose-only relocalization).** When the
scan comes back over its start, the frame sees old markers and recent ones whose map positions
disagree by the accumulated drift. With no noise and with 0.1 px (drift up to 0.94 mm) the fit
absorbs it. At 0.2 px the disagreement plus the frame's own jitter takes the inlier RMS over
`max_residual_mm` (0.15), and before the pose-only rule the frame was lost. Probed on every lost
frame (pose against the truth, start-aligned): each was a relocalization that found the correct
pose and was rejected for its residual alone (path `RelocalizationFailed` after a converged
refinement). Synthetic: 33 frames from frame 394, 12 to 19 inliers, the next distinct
hypothesis at most 5 (0.33 of the best), residual 0.152 to 0.203 mm, pose error 0.04 to 0.52 mm
(the drift there). Rendered (the same pipeline in memory): 28 frames from 397 to 440, 12 to 18
inliers, the next hypothesis at most 0.4 of the best, residual 0.150 to 0.187 mm, pose error at
most 0.61 mm. At 0 and 0.1 px no frame reached refinement with a residual over the gate, so
those runs are unchanged. With the rule these frames are relocalized for the pose only: the
synthetic run loses no frame (29 pose-only frames, all matched to the right markers, the map
and the keyframes unchanged by them), the rendered one fuses 476 of 480 frames instead of 448
and the coverage returns from 95.70 to 97.85 % (identity) and 97.87 % (lm).

The recovered frames are not free. On the same render and build, without and with the rule:

| 0.2 px | identity without / with | lm without / with |
|---|---|---|
| Frames fused / fragments | 448 / 25, 476 / 26 | |
| Coverage | 95.70 / 97.85 % | 95.76 / 97.87 % |
| Cloud rms / p95 | 0.1365 / 0.2549, 0.1372 / 0.2554 mm | 0.0473 / 0.0891, 0.0505 / 0.0959 mm |
| Mesh vertices beyond 0.5 mm | 2106, 1635 | 361, 800 |
| Map error rms / max | 0.279 / 0.436, 0.276 / 0.438 mm | 0.075 / 0.233, 0.080 / 0.276 mm |
| Fragment markers vs truth rms | 0.277, 0.274 mm | 0.075, 0.079 mm |
| Keyframes inside fragments vs truth rms / max | 0.392 / 0.904, 0.394 / 0.894 mm | 0.186 / 0.357, 0.190 / 0.464 mm |

The lm cloud rms rises by 7 % (0.0473 → 0.0505 mm) for 2.1 points of coverage. Not isolated,
inferred from the rows above: the recovered frames lie where old and new map disagree, one rigid
correction per fragment fits them less well (the corrected keyframe max rises from 0.357 to
0.464 mm), and the keyframes chosen after the loop closure differ, which leaves the adjusted map
slightly worse (0.075 → 0.080 mm). Tracking never resets the map and nothing is posed wrongly.
Not seen: an identity fallback (every fragment had at least 17 markers), a map reset, BA not
converging.

**The 4 frames lost in the first turn (fixed in the simulator).** Before the fix every run
lost frames 170, 171, 192 and 193: their left image was uniformly about 250 DN, so no marker
was detected (`TooFewMarkers`). A strip marker facing the left camera about 89° off its axis
(2 to 5 mm in front of the camera's centre plane, about 820 mm away) passed the visibility
test, and `marker_ellipse()`, which linearizes the projection and the distortion at the disc
centre, turned it into an ellipse of 1e13 to 1e17 px that contained the whole image. The
simulator now skips a marker in a camera when no point of its disc lies inside the cone through
the image's corners (the lens does not image it, and the distortion model is not valid there).
Markers-only renders of every frame of the default orbit (2400 frames) and of this loop, and of
every 2nd or 4th frame of the other scenes on both trajectories, are byte-identical before and
after, except those frames and the strip scene on the orbit, where the right image was covered
in 335 of 600 sampled frames; no frame's truth marker count changes. With the fix all 480 frames are fused at every noise level
(table above). Against the render before the fix, at 0.2 px with the pose-only rule: coverage
97.85 → 98.00 % (identity) and 97.87 → 98.01 % (lm), lm cloud rms 0.0505 → 0.0503 mm, lm map
error 0.080 → 0.083 mm, mesh vertices beyond 0.5 mm 1635 → 1475 (identity) and 800 → 1349 (lm).
The lm mesh count rises although the cloud rms does not (still 0 cloud points beyond 0.5 mm);
not isolated: the 4 recovered frames change the keyframes and fragments of the first turn, and
everything after them. The 1349 were fringe artifacts (93 % on the mesh boundary), which
the merge's line gate removes ([Merge normal gate](#merge-normal-gate)).

`scanner_ba_test` keeps the finding at small scale (480 frames without images, about 1.5 s
each, RelWithDebInfo): at 0.15 px no frame is lost and none needs the pose-only rule, the drift
exceeds 0.25 mm, the identity cloud rms exceeds 0.08 mm, the lm cloud rms stays below 0.06 mm
and half the identity's, the corrected poses below 0.06 mm rms and 0.15 mm max, and the
per-fragment cloud within 10 % of the per-frame one; at 0.2 px no frame is lost, more than 20
are relocalized for the pose only, their poses are within 1.5 times the drift of the truth,
every marker they match stands for the right scene marker, they leave the map and the
keyframes unchanged, and the cloud stays corrected (below 0.08 mm). `scanner_tracking_test`
covers the rule's limits: a residual over twice `max_residual_mm`, fewer than twice
`min_markers` inliers, a second pose over half the best (a partial copy of the layout), a
jittered grid and a near copy of the layout all stay lost.

## Timing

`fe_scan_bench` renders the frames into memory first, then times each node's computation per
frame. Measured on an M1, `test_part`, 1600x1200, σ = 2, 24 frames (RelWithDebInfo):

| Step | Budget | workers = 0 median / p95 | workers = 2 median / p95 | workers = 3 median / p95 |
|---|---|---|---|---|
| `extract_stripes`, one camera | < 3 ms | 2.23 / 2.30 ms | 1.37 / 1.47 ms | 1.24 / 1.31 ms |
| `detect_markers`, both images | < 3 ms | 5.93 / 6.02 ms | 2.34 / 2.43 ms | 1.85 / 2.04 ms |
| `reconstruct_laser` | < 2 ms | 1.45 / 1.56 ms | (single thread) | (single thread) |
| `reconstruct_markers` | — | 0.03 ms | — | — |

Before the NEON and ray-chunk changes (same run, load average 3.5 to 4.5): `extract_stripes`
3.67 / 3.80 (workers 0), 1.84 / 1.89 (2), 1.59 / 1.77 ms (3); `detect_markers` 7.62 / 7.73,
3.02 / 3.19, 2.38 / 2.82 ms. Where `detect_markers` spends its time per image without helper
threads (instrumented build, so slightly inflated; load average about 5):

| Part | Before | After |
|---|---|---|
| block-minimum downsampling (full image) | 0.36 ms | 0.12 ms |
| connected components | 0.06 ms | 0.06 ms |
| ray walk and outside check (`probe_ray`), about 5500 rays | 0.81 ms | 0.74 ms |
| edge refinement (`refine_edge`, 75 bilinear samples per ray) | 2.19 ms | 1.61 ms |
| ellipse fits | 0.35 ms | 0.41 ms |

The fit dominates, not the full-image pass. The NEON bilinear sampler does two samples per
vector but still gathers four pixels per sample with scalar loads, so it saves about a quarter
of the sampling time. With helper threads the rays are split into tasks of 48 (a candidate's
last task fits its ellipse) instead of one task per candidate. In `extract_stripes` the seed
scan skips 16 pixels below `min_level` at a time, which removes 40 % of its time.

These are per node, one at a time. `tracking` (`MarkerTracker::track`) takes 0.025 ms median,
0.027 ms p95 (budget 0.5 ms). `preview_fusion` (integrate, take_delta and encode, about 2750
points per frame) takes 0.423 ms median, 0.453 ms p95, 0.508 ms max (budget 2 ms); a delta
holds about 280 blocks, 169 KiB.

```sh
build/scanner/fe_scan_bench --frames 24 --noise 2 --workers 3
```

### Whole graph

`fe_scan_graph` runs the Main graph on replayed frames for each frame rate and `workers`
value and prints the sustained rate, the drops, the end-to-end latency (output time minus
capture time) and each node's time under concurrency. Measured on an M1 (8 cores) with 200
frames (1600x1200, σ = 2, about 744 MB) replayed 3 times (600 frames), ring 4, edge
capacity 2:

| fps | workers | Sustained fps | Dropped at the source | Latency median / p95 / max |
|---|---|---|---|---|
| 120 | 0 | 119.3 | 0 | 25.5 / 43.3 / 44.3 ms |
| 120 | 2 | 119.9 | 0 | 9.1 / 10.0 / 15.9 ms |
| 120 | 3 | 119.9 | 0 | 8.7 / 10.2 / 27.3 ms |
| 180 | 0 | 120.9 | 191 (31.8 %) | 46.0 / 48.9 / 57.0 ms |
| 180 | 2 | 179.9 | 0 | 7.7 / 8.4 / 13.3 ms |
| 180 | 3 | 179.9 | 0 | 7.3 / 11.2 / 16.1 ms |

In every run, Input Group and edge drops are 0 and the output is in frame order (598 ok,
2 relocalized where the replay jumps from frame 199 back to 0). Node times at 180 fps,
median / p95 in ms (NodeMetrics buckets, within about 12.5 %):

| Node | workers 0 | workers 2 | workers 3 |
|---|---|---|---|
| extract_left | 3.93 / 4.19 | 2.88 / 3.41 | 2.88 / 3.93 |
| extract_right | 3.93 / 4.19 | 3.15 / 3.67 | 3.15 / 4.19 |
| detect | 8.39 / 9.44 | 4.19 / 4.72 | 3.67 / 5.77 |
| laser_recon | 1.84 / 1.97 | 1.70 / 1.97 | 1.70 / 3.41 |
| marker_recon | 0.07 / 0.16 | 0.03 / 0.04 | 0.04 / 0.05 |
| tracking | 0.05 / 0.05 | 0.05 / 0.12 | 0.05 / 0.15 |

180 fps holds with 2 or 3 workers. With 0, `detect` (8.4 ms) limits the graph to 120 fps
and the source drops a third of the frames. P3 chose 2 workers as the default (same rate as
3, a shorter tail, 6 helper threads instead of 9); P4 changed it to 3, see below. The margin
is small: `detect` p95 is 4.7 to 5.2 ms (two runs) against a 5.56 ms frame period. Latency
tails vary by several ms between runs (an earlier run had the same rates and drops).

With P4 the graph also runs `preview_fusion` and the `preview` output (the callback returns
at once). The preview latency is the `preview` callback time minus the capture time of the
newest frame in the delta. Same frames and settings:

| fps | workers | Sustained fps | Source drops | Preview edge drops / coalesced | Latency median / p95 / max | Preview latency median / p95 | `preview_fusion` median / p95 |
|---|---|---|---|---|---|---|---|
| 120 | 2 | 120.04 | 0 | 0 / 0 | 7.66 / 10.15 / 18.53 ms | 8.24 / 11.22 ms | 0.655 / 1.180 ms |
| 120 | 3 | 119.95 | 0 | 0 / 0 | 7.33 / 9.79 / 38.12 ms | 7.94 / 10.81 ms | 0.655 / 0.918 ms |
| 180 | 2 | 179.95 | 0 | 0 / 0 | 8.25 / 13.44 / 22.88 ms | 8.55 / 13.55 ms | 0.655 / 1.442 ms |
| 180 | 3 | 178.85 | 0 | 0 / 0 | 7.85 / 15.61 / 38.79 ms | 8.07 / 16.28 ms | 0.655 / 1.442 ms |

Every run delivered 600 deltas with no gap, and the consumer's mirror (67812 voxels) equals
the producer's snapshot. Node times at 180 fps with 2 workers (median / p95, ms):
extract_left 3.41 / 4.19, extract_right 3.67 / 4.72, detect 4.72 / 5.77, laser_recon
1.84 / 3.15, tracking 0.05 / 0.16, preview_fusion 0.66 / 1.44. 180 fps still holds with no
source drop in this run, without SIMD in `marker_detect`, but the margin is thinner:
`detect` p95 is now 5.2 to 6.3 ms against the 5.56 ms period, absorbed by the pipeline and the
4-frame ring. A run before the fusion was optimized, on a loaded machine (fusion p95 2.88 ms),
dropped 8 (2 workers) and 6 (3 workers) frames at the source at 180 fps; another such run
dropped none.

Re-runs of the final code at 180 fps, on the same M1 with ordinary background load (600 frames
each, source drops):

| Run | 2 workers | 3 workers |
|---|---|---|
| 1 | 11 (1.83 %) | 2 (0.33 %) |
| 2 | 15 (2.50 %) | 0 |
| 3 | 3 (0.50 %) | 0 |

`detect` p95 was 5.2 to 7.3 ms with 2 workers and 5.2 to 5.8 ms with 3. The Main graph
(`MainGraphOptions::workers`) and the viewer therefore default to 3 workers: 9 helper
threads on 8 cores, but the only setting that held 180 fps without drops. NEON in the
recognition nodes followed; see below.

```sh
build/scanner/fe_scan_sim --out /tmp/frames --frames 200 --fps 120
build/scanner/fe_scan_graph --dir /tmp/frames --fps 120,180 --workers 0,2,3 --loops 3
```

### Fragments and Finalize

`fe_scan_graph --fragments MM --store PATH` adds the fragment branch to the Main graph. Three
rounds at 180 fps, 3 workers, 400 frames replayed 3 times (1200 frames), on the same M1 with
ordinary background load (load average 2.5 to 4). Source drops; the target is 0:

| Round | 0.5 mm | 0.2 mm | No fragments (baseline) |
|---|---|---|---|
| 1 | 2 (0.17 %) | 25 (2.08 %) | 0 |
| 2 | 20 (1.67 %) | 29 (2.42 %) | 48 (4.00 %) |
| 3 | 19 (1.58 %) | 0 | 0 |

**The target is not met**: the 0.5 mm cell dropped in 3 of 3 rounds (up to 1.67 %), the 0.2 mm
cell in 2 of 3 (up to 2.42 %). The baseline without fragments also dropped 4 % in one round,
so the drops follow the machine load on top of the thin `detect` margin (p95 5.2 to 5.8 ms
against a 5.56 ms period) rather than the fragment nodes themselves: `fragment_fusion` takes
0.23 / 0.79 to 0.92 ms (median / p95) at 0.5 mm and 0.43 to 0.46 / 1.31 to 1.44 ms at 0.2 mm,
and `fragment_store` p95 2.9 to 6.4 ms per fragment, about 6 fragments a second. Input Group and edge
drops were 0 in every run. The branch still adds a thread's worth of work on 8 busy cores; SIMD
in `marker_detect` remains the next step for headroom.

With NEON in the recognition nodes (same frames and settings, rounds at load average 3.5 to
5.7), the recognition nodes got faster in the graph but the drops did not go away:

| Round | 0.5 mm | 0.2 mm |
|---|---|---|
| 1 | 0 | 0 |
| 2 | 2 (0.17 %) | 0 |
| 3 | 6 (0.50 %) | 11 (0.92 %) |

| Node (median / p95, ms) | Before | After |
|---|---|---|
| extract_left / right | 3.41–3.67 / 4.19–5.77 | 2.36–2.62 / 3.41–4.72 |
| detect | 4.72 / 5.77–7.34 | 3.15–3.41 / 3.93–5.77 |

**The 0-drop target is still not met.** The drops do not follow `detect`'s p95: in every round
with drops the maximum time of the source node itself (14 to 23 ms, normally 8.3 ms) and of
all three recognition nodes (21 to 35 ms) jump together, which is the whole process stalling,
not one node falling behind. In the same session the code before this change dropped 2, 0, 33
(0.5 mm) and 0, 2, 12 (0.2 mm) frames, so six rounds cannot show a change in the drop rate. The machine had 14.7 GB of its 15 GB swap in use and a full memory
compressor, and the replay holds the 1.5 GB of frames in memory: rounds that decompressed
100 000 to 180 000 pages dropped frames or stalled for 45 to 670 ms, while two rounds with 100
frames (375 MB, 300 frames, about 3 500 decompressions each) had no drop and a node maximum of
3.7 to 6.6 ms. A diagnostic round with an 8-frame ring (not the acceptance setting) also had no
drop. Other results with fragments at 0.5 mm: 120 fps with 2 or 3 workers, no drop; 180 fps
with 2 workers, 9, 4 and 125 drops (the last with a 667 ms stall), so the default stays 3.

The recognition nodes still run 12 compute threads on 4 performance and 4 efficiency cores;
in the graph `detect` takes about 1.8 times its time alone. The shared pool below lets those
threads move to the node that has work.

Store size and write rate (37 fragments per 1200 frames): 15.2 to 15.4 MB at 2.28 to 2.31 MB/s
(0.5 mm), 34.3 to 35.1 MB at 5.14 to 5.25 MB/s (0.2 mm), 12.25 to 12.48 bytes per record.

Finalize alone (`fe_scan_run finalize`, the 400-frame artifacts, one tile each): 0.34 to
0.35 s and 102 MiB peak RSS at 0.5 mm; 1.42 to 1.47 s and 252 MiB at 0.2 mm (in-memory
version: 0.31 s and 124 MiB, 1.27 s and 384 MiB; the scratch file and streamed PLY cost about
10 % time and save the in-memory copies). In the plan, Finalize takes 0.45 s (0.5 mm) and
1.69 s (0.2 mm); each rerun 0.41 s and 1.76 s. The plan's peak RSS (2.7 to 3.2 GB) is the replay source holding the
frames in memory.

With the `lm` solver (same artifacts, 0.5 mm) Finalize alone takes 0.35 to 0.39 s and 124 MiB,
as with `identity`: `bundle_adjust`'s longest activation is 2.8 to 9.2 ms over four runs (27
keyframes, 445 observations) against 0.42 ms. The plan runs Finalize in 0.42 to 0.47 s and each rerun is
byte-identical (`--reruns 1`, both noise settings).

A long scan, `fe_scan_bench --ba-keyframes K --ba-markers 2000`: 2000 markers 30 mm apart on a
plane, keyframes 300 mm above it on a back-and-forth sweep, 0.05 px noise, the start perturbed
by 0.05 mm per marker and 0.02 mm per pose plus a 0.002 mm per keyframe random walk. The
400-frame scan had 27 keyframes in 27 s, about one a second, so 10800 keyframes is a 3 h scan;
the synthetic problem has 44 observations per keyframe against 16 in the scan. Same M1, swap
nearly full:

| Keyframes | Observations | Iterations / CG steps | Reprojection rms | Marker error rms (aligned) | Time | Peak RSS |
|---|---|---|---|---|---|---|
| 300 (500 markers) | 12423 | 9 / 1207 | 0.602 → 0.068 px | 0.085 → 0.0040 mm | 0.14 s | 7.5 MiB |
| 1000 | 44015 | 10 / 4122 | 0.851 → 0.068 px | 0.086 → 0.0058 mm | 1.74 s | 17 MiB |
| 3000 | 131968 | 11 / 4696 | 1.082 → 0.069 px | 0.087 → 0.0041 mm | 10.1 s | 50 MiB |
| 10800 | 476074 | 12 / 5305 | 2.662 → 0.069 px | 0.087 → 0.0017 mm | 35.3 s | 151 MiB |

The reprojection RMS ends at the noise (0.05 px per axis is 0.071 px per camera). Marker
error is after a rigid alignment with the truth; unaligned it is 0.024, 0.042, 0.076 and 0.055 mm,
the uncertainty of the gauge (the first pose) carried across the plane. The CG steps per
iteration stay about 400 to 450 as the problem grows, so the time grows with the
observations (and the cache misses: 0.4 ms per CG step at 44k observations, 6.6 ms at 476k).
A 3 h scan solves in 35 s, 1/50 of the 30 min bound, which is why that bound only catches a
solve that does not end. Memory is one 6x3 block per observation and a 6x6 inverse per
keyframe: 151 MiB at 476k observations.

### Shared worker pool

The three recognition nodes run at the same time on each frame: the default domain has 8
workers and they are separate nodes fed by the same source. A probe on every frame (180 fps,
3 workers, 200 frames) found all three overlapping on all 200 frames, a mean span of 3.07 ms
for 7.59 ms of summed node time. So a shared pool does not hand one node's idle threads to the
other on a frame by taking turns; it lets every helper thread work for whichever node still
has tasks, instead of 3 private pools of 3 threads each.

`fe_scan_graph`, 200 frames replayed once per round (`--loops 1`), ring 4, edge capacity 2, the
same M1, main and the shared pool interleaved round by round. Source drops per round, node
median / p95 / p99 in ms (median over the rounds, NodeMetrics buckets), process CPU
(user + sys, which includes loading the 744 MB of frames, about 2 s). "Helpers" are the
recognition nodes' Thread Service threads. The load is the 1-minute load average sampled before
each round; it lags, so it understates the busy-loop rounds:

| Load | fps | Pools | Helpers | Drops | `detect` | `extract_left` | CPU s |
|---|---|---|---|---|---|---|---|
| load 1.7–3.1, 9 rounds | 180 | private, 3 each | 9 | 0 in all | 2.88 / 3.41–3.67 / 3.6–7.3 | 2.10 / 2.88–3.01 / 3.4 | 3.95 |
| | 180 | shared, 2 each | 6 | 0 in all | 2.62 / 3.15 / 3.4–5.8 | 2.36–2.49 / 2.88–3.15 / 3.4–3.7 | 4.31 |
| | 180 | shared, 3 each | 9 | 0 in all | 2.62 / 3.15–3.28 / 3.4–5.2 | 2.62 / 3.15 / 3.4–3.5 | 4.38 |
| load 1.9–2.5, 4 rounds | 120 | private, 3 each | 9 | 0 in all | 2.88 / 3.41 / 3.5–7.3 | 2.36 / 3.01 / 3.4 | 4.14 |
| | 120 | shared, 2 each | 6 | 0 in all | 2.62 / 3.15 / 3.4–5.8 | 2.36 / 3.15 / 3.7 | 4.54 |
| | 120 | shared, 3 each | 9 | 0 in all | 2.62 / 3.15 / 3.2–3.7 | 2.62 / 2.88 / 3.1 | 4.62 |
| 2 busy loops, 3 rounds | 180 | private, 3 each | 9 | 0, 0, 0 | 4.72 / 6.82 / 7.9 | 3.41 / 4.72 / 5.8 | 5.00 |
| | 180 | shared, 2 each | 6 | 0, 0, 0 | 4.19 / 5.77 / 7.3 | 3.41 / 4.72 / 5.8 | 5.12 |
| | 180 | shared, 3 each | 9 | 0, 0, 0 | 4.19 / 6.29 / 7.3 | 3.67 / 5.24 / 5.7 | 5.13 |
| 3 busy loops, 4 rounds | 180 | private, 3 each | 9 | 23, 25, 24, 18 | 6.82 / 8.13 / 10.5 | 4.19 / 6.29 / 6.9 | 5.15 |
| | 180 | shared, 2 each | 6 | 14, 11, 16, 14 | 6.29 / 8.13 / 10.0 | 4.72 / 7.60 / 10.8 | 5.37 |
| | 180 | shared, 3 each | 9 | 6, 6, 9, 8 | 6.29 / 7.60 / 8.9 | 4.19 / 7.86 / 11.5 | 5.58 |

At 120 fps with 3 busy loops (2 rounds, load average 14.7 to 15.5) no setting dropped a frame:
`detect` 5.77 / 7.86–8.39 ms (private, 3 each), 5.24–5.77 / 7.34–8.39 ms (shared, 2 each),
5.24 / 6.82–7.34 ms (shared, 3 each); CPU 5.67, 5.66 and 5.49 s.

Without extra load nothing drops either way. `detect`, the longest node, gets one bucket
faster (median 2.88 to 2.62 ms, p95 3.41 to 3.15 ms) and the extractions one bucket slower,
because a free helper takes the oldest call with tasks left. The end-to-end latency median
fell from 6.35–6.40 to 6.14–6.19 ms (3 rounds each). The busy loops are `yes > /dev/null`
processes, one core each; with three of them every setting drops, and the shared pool drops
about a third as many frames as the private pools with the same 9 threads (or about 60 % as
many with 6). This is CPU contention only: the drops reported above for the fragment runs came
from swap and memory-compressor stalls of the whole process, which these rounds did not
reproduce.

The cost is CPU: the shared pool uses 8 to 10 % more process CPU without extra load (4.3 vs
3.95 s per round, so about 1.8 ms more CPU time per frame) and from 3 % less to 8 % more under
load. The new `TaskPool` itself is not the cause: the same code with a pool per node used 3.92 s
(3 rounds, interleaved). Counting
the workers' wakeups on one round each, the shared pool woke them 5881 times against 4404,
about 7 more per frame, far too few to explain 1.8 ms. The cause is not established (probably
helpers moving between the three nodes' images and between the performance and efficiency
clusters, which costs cache misses; not measured).

The Main graph keeps 3 workers per node, now in one shared pool: the same 9 helper threads as
before, and the fewest drops under saturation. `MainGraphOptions::workers = 2` (6 helpers)
also held 180 fps without extra load and dropped fewer frames under saturation than the old
private pools with 9.

```sh
build/scanner/fe_scan_sim --out /tmp/frames --frames 200 --fps 120
build/scanner/fe_scan_graph --dir /tmp/frames --fps 180 --workers 3 --loops 1
```

## Viewer (macOS)

`tools/viewer_macos/fe_scan_viewer.mm` runs the Main graph on replayed frames in-process and
draws the `preview` output as Metal point sprites shaded by normal, one vertex buffer per
block. It uses only system frameworks (Cocoa, Metal, MetalKit, QuartzCore, ImageIO,
CoreGraphics). It is built only on Apple platforms with `-DFE_SCANNER_VIEWER=ON`; it is not
part of `fe_scanner` and not in the default tests.

```sh
cmake -S . -B build -DFE_SCANNER_VIEWER=ON
cmake --build build --target fe_scan_viewer
build/scanner/fe_scan_sim --out /tmp/frames --frames 200 --fps 120
# Window: drag to orbit, scroll to zoom.
build/scanner/fe_scan_viewer --dir /tmp/frames --fps 120 --loops 2
# Headless: render to PNG once the deltas cover frame N, then exit.
build/scanner/fe_scan_viewer --dir /tmp/frames --snapshot preview.png --after-frames 200
```

Other flags: `--workers`, `--frames`, `--min-frames`, `--size WxH`, `--quit-after SECONDS`.
At the end the viewer prints the deltas, gaps and voxels it drew, and whether its mirror's
digest equals `preview_fusion.export_snapshot`'s.
