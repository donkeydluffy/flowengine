/* FlowEngine Web Studio prototype. Vanilla JS, no build.
   Sample data follows PRD scenario A (multi-camera real-time 3D scanning).
   Replace the static data block below (GRAPHS, PHASES, NM/EM, PARAMS, DOMCFG ...) with Control API responses. */
(() => {
'use strict';

const $ = (s, r = document) => r.querySelector(s);
const $$ = (s, r = document) => Array.from(r.querySelectorAll(s));
const esc = s => String(s).replace(/[&<>"]/g, c => ({ '&': '&amp;', '<': '&lt;', '>': '&gt;', '"': '&quot;' }[c]));
const fmt = (v, d = 1) => Number(v).toFixed(d);
function rng(seed) { return () => { seed |= 0; seed = seed + 0x6D2B79F5 | 0; let t = Math.imul(seed ^ seed >>> 15, 1 | seed); t = t + Math.imul(t ^ t >>> 7, 61 | t) ^ t; return ((t ^ t >>> 14) >>> 0) / 4294967296; }; }

/* ---------- icons (16px, 1.5 stroke) ---------- */
const P = d => `<svg viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.5" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">${d}</svg>`;
const I = {
  ws: P('<rect x="2" y="2" width="5" height="5" rx="1"/><rect x="9" y="2" width="5" height="5" rx="1"/><rect x="2" y="9" width="5" height="5" rx="1"/><rect x="9" y="9" width="5" height="5" rx="1"/>'),
  plan: P('<rect x="1.5" y="5" width="3.5" height="6" rx="1"/><rect x="6.25" y="5" width="3.5" height="6" rx="1"/><rect x="11" y="5" width="3.5" height="6" rx="1"/>'),
  graph: P('<circle cx="3.5" cy="4" r="1.8"/><circle cx="3.5" cy="12" r="1.8"/><circle cx="12.5" cy="8" r="1.8"/><path d="M5.3 4.4c3 .4 3.5 3 5.4 3.4M5.3 11.6c3-.4 3.5-3 5.4-3.4"/>'),
  cpu: P('<rect x="4" y="4" width="8" height="8" rx="1"/><path d="M6 1.5v2M10 1.5v2M6 12.5v2M10 12.5v2M1.5 6h2M1.5 10h2M12.5 6h2M12.5 10h2"/>'),
  pub: P('<path d="M8 10.5V2.5M5 5.5l3-3 3 3"/><path d="M2.5 10v2.5a1 1 0 0 0 1 1h9a1 1 0 0 0 1-1V10"/>'),
  run: P('<circle cx="8" cy="8" r="6.2"/><path d="M6.7 5.6v4.8L10.4 8z"/>'),
  rec: P('<circle cx="8" cy="8" r="6.2"/><circle cx="8" cy="8" r="2.4" fill="currentColor" stroke="none"/>'),
  shield: P('<path d="M8 1.8l5 2v4c0 3.1-2.2 5.2-5 6.4-2.8-1.2-5-3.3-5-6.4v-4z"/>'),
  play: P('<path d="M5 3.2v9.6L12.6 8z" fill="currentColor"/>'),
  pause: P('<path d="M5.2 3.5v9M10.8 3.5v9"/>'),
  stop: P('<rect x="4" y="4" width="8" height="8" rx="1"/>'),
  stepf: P('<path d="M4 3.5v9L10 8zM12 3.5v9"/>'),
  stepb: P('<path d="M12 3.5v9L6 8zM4 3.5v9"/>'),
  drain: P('<path d="M3 3h10l-4 5v4.5l-2 1V8z"/>'),
  x: P('<path d="M4 4l8 8M12 4l-8 8"/>'),
  retry: P('<path d="M13 8a5 5 0 1 1-1.5-3.6M13 2.5v3h-3"/>'),
  back: P('<path d="M6.5 4L3 7.5 6.5 11M3.5 7.5H10a3 3 0 0 1 0 6H8"/>'),
  warn: P('<path d="M8 2.2l6.2 11H1.8z"/><path d="M8 6.5v3M8 11.3v.2"/>'),
  crit: P('<circle cx="8" cy="8" r="6.2"/><path d="M5.8 5.8l4.4 4.4M10.2 5.8l-4.4 4.4"/>'),
  ok: P('<circle cx="8" cy="8" r="6.2"/><path d="M5.3 8.2l1.9 1.9 3.6-3.8"/>'),
  info: P('<circle cx="8" cy="8" r="6.2"/><path d="M8 7.3v4M8 4.9v.2"/>'),
  search: P('<circle cx="7" cy="7" r="4.3"/><path d="M10.2 10.2l3.3 3.3"/>'),
  plus: P('<path d="M8 3v10M3 8h10"/>'),
  minus: P('<path d="M3 8h10"/>'),
  fit: P('<path d="M2.5 6V2.5H6M10 2.5h3.5V6M13.5 10v3.5H10M6 13.5H2.5V10"/>'),
  layout: P('<rect x="1.5" y="2" width="4" height="3" rx=".6"/><rect x="1.5" y="11" width="4" height="3" rx=".6"/><rect x="10.5" y="6.5" width="4" height="3" rx=".6"/><path d="M5.5 3.5h2.5v9H5.5M8 8h2.5"/>'),
  lib: P('<path d="M2.5 2.5v11M5.5 2.5v11M8.5 3l3.5 10.2"/>'),
  lock: P('<rect x="3.5" y="7" width="9" height="6.5" rx="1"/><path d="M5.5 7V5a2.5 2.5 0 0 1 5 0v2"/>'),
  link: P('<path d="M6.8 9.2a2.6 2.6 0 0 0 3.7 0l2-2a2.6 2.6 0 0 0-3.7-3.7l-.7.7M9.2 6.8a2.6 2.6 0 0 0-3.7 0l-2 2a2.6 2.6 0 0 0 3.7 3.7l.7-.7"/>'),
  wifi: P('<path d="M2 6.2a8.6 8.6 0 0 1 12 0M4.2 8.6a5.4 5.4 0 0 1 7.6 0M6.4 11a2.2 2.2 0 0 1 3.2 0"/>'),
  pkg: P('<path d="M8 1.8l5.5 3v6.4L8 14.2l-5.5-3V4.8z"/><path d="M2.5 4.8L8 7.8l5.5-3M8 7.8v6.4"/>'),
  down: P('<path d="M8 2.5v8M5 7.5l3 3 3-3M2.5 13.5h11"/>'),
  bug: P('<rect x="4.5" y="5" width="7" height="8.5" rx="3.5"/><path d="M6 5V4a2 2 0 0 1 4 0v1M2 8.5h2.5M11.5 8.5H14M2.5 12.5l2-1M13.5 12.5l-2-1M2.5 4.5l2 1.5M13.5 4.5l-2 1.5"/>'),
};

/* ---------- static data ---------- */
const PERMS = ['view', 'operate', 'config', 'publish', 'debug', 'admin'];
const PERM_LABEL = { view: '只读', operate: '操作', config: '配置', publish: '发布', debug: '调试', admin: '管理员' };
const MEMBERS = [
  { id: 'lars', name: 'Lars Eriksson', ini: 'LE', title: '图设计者', perms: ['view', 'operate', 'config', 'debug'] },
  { id: 'chen', name: '陈思远', ini: '陈', title: '系统架构师', perms: ['view', 'operate', 'config', 'publish'] },
  { id: 'priya', name: 'Priya Mehta', ini: 'PM', title: '平台管理员', perms: PERMS.slice() },
  { id: 'nia', name: 'Nia Okafor', ini: 'NO', title: '现场运维', perms: ['view', 'operate'] },
  { id: 'sato', name: '佐藤 美咲', ini: '佐', title: '测试工程师', perms: ['view', 'debug'] },
];
const DOMAINS = {
  capture_realtime: { code: 'CR', c: 'var(--c1)' },
  feature_feed: { code: 'FF', c: 'var(--c2)' },
  mapping: { code: 'MP', c: 'var(--c3)' },
  recorder_io: { code: 'IO', c: 'var(--c4)' },
  finalize_opt: { code: 'FO', c: 'var(--c5)' },
  default: { code: 'DF', c: 'oklch(0.56 0.008 85)' },
};
const DEPLOYMENTS = {
  'lab-bench-02': { env: 'staging', label: 'lab-bench-02', host: 'lab-bench-02.lan:7443', os: 'Linux' },
  'line3-ipc': { env: 'production', label: 'line3-ipc', host: 'line3-ipc.factory:7443', os: 'Linux' },
};

function N(id, type, ver, x, y, o = {}) { return Object.assign({ id, type, ver, x, y, kind: 'proc', domain: 'default', host: null, groups: [], outs: [] }, o); }
const G1 = (name, matcher, ports, extra) => Object.assign({ name, matcher, ports }, extra || {});

const GRAPHS = {
  prepare: { rev: 'scan_prepare r9', nodes: [
    N('device_discover', 'device.discover', '1.2.0', 40, 60, { kind: 'source', outs: [['devices', 'DeviceList']] }),
    N('capability_check', 'device.capability', '1.2.0', 320, 60, { groups: [G1('in', 'AnyInput', [['devices', 'DeviceList']])], outs: [['devices', 'DeviceList']] }),
    N('calib_select', 'calib.select', '3.0.1', 600, 30, { groups: [G1('in', 'AnyInput', [['devices', 'DeviceList']])], outs: [['calib', 'CalibBundle']] }),
    N('clock_sync', 'clock.ptp_sync', '2.1.0', 600, 170, { groups: [G1('in', 'AnyInput', [['devices', 'DeviceList']])], outs: [['clock_map', 'ClockMap']] }),
    N('auto_exposure', 'camera.auto_exposure', '2.3.1', 600, 310, { domain: 'capture_realtime', groups: [G1('in', 'AnyInput', [['devices', 'DeviceList']])], outs: [['exposure', 'ExposureState']] }),
    N('commit_context', 'run.commit_context', '1.0.0', 900, 140, { kind: 'sink', groups: [G1('commit', 'BarrierAll', [['calib', 'CalibBundle'], ['clock_map', 'ClockMap'], ['exposure', 'ExposureState']])], outs: [['context', 'PreparedRunContext']] }),
  ], edges: [
    ['p1', 'device_discover.devices', 'capability_check.devices'], ['p2', 'capability_check.devices', 'calib_select.devices'],
    ['p3', 'capability_check.devices', 'clock_sync.devices'], ['p4', 'capability_check.devices', 'auto_exposure.devices'],
    ['p5', 'calib_select.calib', 'commit_context.calib'], ['p6', 'clock_sync.clock_map', 'commit_context.clock_map'], ['p7', 'auto_exposure.exposure', 'commit_context.exposure'],
  ] },
  main: { rev: 'scan_main r18 · 草稿', nodes: [
    N('cam_left', 'camera.capture', '2.3.1', 40, 50, { kind: 'source', domain: 'capture_realtime', outs: [['image', 'Image<mono8>']] }),
    N('cam_right', 'camera.capture', '2.3.1', 40, 190, { kind: 'source', domain: 'capture_realtime', outs: [['image', 'Image<mono8>']] }),
    N('bind_calib', 'Prepare → calib_bundle', '', 40, 330, { kind: 'binding', outs: [['calib', 'CalibBundle@4']] }),
    N('imu_0', 'imu.stream', '1.4.0', 40, 440, { kind: 'source', domain: 'capture_realtime', outs: [['imu', 'ImuSample']] }),
    N('operator_cmd', 'control.command', '1.0.2', 40, 560, { kind: 'source', outs: [['command', 'Command']] }),
    N('stereo_rectify', 'vision.rectify', '4.1.0', 380, 60, { domain: 'capture_realtime', groups: [G1('stereo_pair', 'ExactKey(frame_id)', [['left', 'Image'], ['right', 'Image']]), G1('calibration', 'LatestBefore(ts)', [['calib', 'CalibBundle', 'side']])], outs: [['rect', 'StereoPair']] }),
    N('raw_recorder', 'io.raw_recorder', '1.6.2', 380, 330, { kind: 'sink', domain: 'recorder_io', groups: [G1('raw', 'AnyInput', [['left', 'Image'], ['right', 'Image']])], outs: [] }),
    N('feature_extract', 'vision.orb_gpu', '2.0.3', 720, 60, { domain: 'feature_feed', host: 'vision-host', mem: 'CUDA', groups: [G1('main', 'AnyInput', [['pair', 'StereoPair']])], outs: [['features', 'FeatureSet']] }),
    N('icp_register', 'mapping.icp_register', '5.2.0', 1060, 110, { domain: 'mapping', groups: [G1('frame_pose', 'NearestTimestamp(±5 ms)', [['features', 'FeatureSet'], ['imu_pose', 'ImuSample', 'side']])], outs: [['pose', 'Pose6D'], ['cloud', 'PointCloud']] }),
    N('local_mapper', 'mapping.local_map', '5.2.0', 1400, 150, { domain: 'mapping', groups: [G1('frame', 'ExactKey(frame_id)', [['cloud', 'PointCloud'], ['pose', 'Pose6D']]), G1('control', 'AnyInput', [['command', 'Command', 'event']])], outs: [['local_map', 'LocalMap'], ['keyframe', 'Keyframe']] }),
    N('preview_render', 'viz.preview', '1.3.0', 1740, 30, { groups: [G1('map', 'LatestValue', [['map', 'LocalMap']])], outs: [['frame', 'PreviewFrame']] }),
    N('dense_fusion', 'gpu.tsdf_fusion', '0.9.4', 1740, 300, { host: 'remote:gpu-rack-02', groups: [G1('kf', 'AnyInput', [['keyframe', 'Keyframe']])], outs: [['tsdf', 'TsdfBlock']] }),
    N('preview_out', 'io.ws_publisher', '1.1.0', 2080, 30, { kind: 'sink', groups: [G1('in', 'AnyInput', [['frame', 'PreviewFrame']])], outs: [] }),
    N('quality_gate', 'subgraph · qc_inline', 'r4', 2080, 280, { kind: 'subgraph', sub: 6, groups: [G1('in', 'WindowJoin(1 s)', [['tsdf', 'TsdfBlock'], ['local_map', 'LocalMap']])], outs: [['report', 'QualityReport']] }),
  ], edges: [
    ['e1', 'cam_left.image', 'stereo_rectify.left', { q: [4, 'Block'] }],
    ['e2', 'cam_right.image', 'stereo_rectify.right', { q: [4, 'Block'] }],
    ['e3', 'bind_calib.calib', 'stereo_rectify.calib', { b: 'bind' }],
    ['e4', 'cam_left.image', 'raw_recorder.left', { q: [8, 'SpillToDisk'] }],
    ['e5', 'cam_right.image', 'raw_recorder.right', { q: [8, 'SpillToDisk'] }],
    ['e6', 'stereo_rectify.rect', 'feature_extract.pair', { b: 'shm', conv: 'CPU→CUDA', q: [4, 'Block'] }],
    ['e7', 'imu_0.imu', 'icp_register.imu_pose', { q: [512, 'Block'] }],
    ['e8', 'feature_extract.features', 'icp_register.features', { b: 'shm', conv: 'CUDA→CPU', q: [4, 'Block'] }],
    ['e9', 'icp_register.cloud', 'local_mapper.cloud', { q: [4, 'Block'] }],
    ['e10', 'icp_register.pose', 'local_mapper.pose', { q: [4, 'Block'] }],
    ['e11', 'operator_cmd.command', 'local_mapper.command', { q: [32, 'Block'] }],
    ['e12', 'local_mapper.local_map', 'preview_render.map', { q: [1, 'LatestOnly'] }],
    ['e13', 'local_mapper.keyframe', 'dense_fusion.keyframe', { b: 'net', ser: 'LZ4', budget: '186 MB/s', q: [16, 'Block'] }],
    ['e14', 'preview_render.frame', 'preview_out.frame', { q: [2, 'DropOldest'] }],
    ['e15', 'dense_fusion.tsdf', 'quality_gate.tsdf', { b: 'net', ser: 'LZ4', q: [16, 'Block'] }],
    ['e16', 'local_mapper.local_map', 'quality_gate.local_map', { q: [4, 'Coalesce'] }],
  ] },
  finalize: { rev: 'scan_finalize r12', nodes: [
    N('bind_snap', 'Main → Snapshot B121', '', 40, 60, { kind: 'binding', outs: [['keyframes', 'KeyframeSet@2'], ['pose_graph', 'PoseGraph@2'], ['local_map', 'LocalMap@5']] }),
    N('loop_closure', 'mapping.loop_closure', '5.2.0', 320, 40, { domain: 'finalize_opt', groups: [G1('in', 'BarrierAll', [['keyframes', 'KeyframeSet'], ['pose_graph', 'PoseGraph@3']])], outs: [['pose_graph', 'PoseGraph@3']] }),
    N('global_opt', 'mapping.bundle_adjust', '5.2.0', 600, 40, { domain: 'finalize_opt', groups: [G1('in', 'AnyInput', [['pose_graph', 'PoseGraph@3']])], outs: [['poses', 'PoseSet']] }),
    N('reintegrate', 'gpu.tsdf_reintegrate', '0.9.4', 880, 80, { domain: 'finalize_opt', groups: [G1('in', 'BarrierAll', [['poses', 'PoseSet'], ['local_map', 'LocalMap']])], outs: [['tsdf', 'TsdfVolume']] }),
    N('mesh_extract', 'mesh.marching_cubes', '3.4.0', 1160, 80, { domain: 'finalize_opt', groups: [G1('in', 'AnyInput', [['tsdf', 'TsdfVolume']])], outs: [['mesh', 'Mesh']] }),
    N('quality_eval', 'qc.mesh_quality', '2.2.1', 1440, 80, { groups: [G1('in', 'AnyInput', [['mesh', 'Mesh']])], outs: [['mesh', 'Mesh'], ['report', 'QualityReport']] }),
    N('atomic_publish', 'artifact.atomic_publish', '1.0.0', 1720, 80, { kind: 'sink', groups: [G1('commit', 'BarrierAll', [['mesh', 'Mesh'], ['report', 'QualityReport']])], outs: [] }),
  ], edges: [
    ['f1', 'bind_snap.keyframes', 'loop_closure.keyframes', { b: 'bind' }], ['f2', 'bind_snap.pose_graph', 'loop_closure.pose_graph', { b: 'bind', err: true }],
    ['f3', 'loop_closure.pose_graph', 'global_opt.pose_graph'], ['f4', 'global_opt.poses', 'reintegrate.poses'], ['f5', 'bind_snap.local_map', 'reintegrate.local_map', { b: 'bind' }],
    ['f6', 'reintegrate.tsdf', 'mesh_extract.tsdf', { conv: 'CUDA→CPU' }], ['f7', 'mesh_extract.mesh', 'quality_eval.mesh'],
    ['f8', 'quality_eval.mesh', 'atomic_publish.mesh'], ['f9', 'quality_eval.report', 'atomic_publish.report'],
  ] },
  cleanup: { rev: 'scan_cleanup r3', nodes: [
    N('bind_fail', 'Any → FailureContext', '', 40, 120, { kind: 'binding', outs: [['failure', 'FailureContext@1']] }),
    N('release_devices', 'device.release_lease', '1.2.0', 330, 30, { kind: 'sink', groups: [G1('in', 'AnyInput', [['failure', 'FailureContext']])] }),
    N('purge_temp', 'io.purge_staging', '1.0.4', 330, 150, { kind: 'sink', groups: [G1('in', 'AnyInput', [['failure', 'FailureContext']])] }),
    N('cancel_remote', 'remote.cancel_jobs', '0.9.4', 330, 270, { kind: 'sink', host: 'remote:gpu-rack-02', groups: [G1('in', 'AnyInput', [['failure', 'FailureContext']])] }),
  ], edges: [
    ['c1', 'bind_fail.failure', 'release_devices.failure', { b: 'bind' }], ['c2', 'bind_fail.failure', 'purge_temp.failure', { b: 'bind' }],
    ['c3', 'bind_fail.failure', 'cancel_remote.failure', { b: 'net', ser: 'Proto' }],
  ] },
};
// normalize edges to objects
for (const g of Object.values(GRAPHS)) g.edges = g.edges.map(([id, from, to, o]) => Object.assign({ id, from, to, b: 'inproc', q: [4, 'Block'] }, o || {}));

const PHASES = [
  { id: 'prepare', name: 'Prepare', state: 'Succeeded', dur: '18.4 s', timeout: '120 s', retry: '2 次 · 退避 5 s', skip: 'run.reuse_context == true', onFail: 'Cleanup', domains: ['capture_realtime', 'default'], mem: '1.0 GiB', mode: 'SingleShot' },
  { id: 'main', name: 'Main', state: 'Running', dur: '06:42', timeout: '无（ContinuousStream）', retry: '不重试', skip: '—', onFail: 'Cleanup', domains: ['capture_realtime', 'feature_feed', 'mapping', 'recorder_io'], mem: '6.0 GiB', mode: 'ContinuousStream' },
  { id: 'finalize', name: 'Finalize', state: 'Created', dur: '—', timeout: '30 min', retry: '3 次 · 可单独重跑', skip: 'run.preview_only == true', onFail: 'Cleanup', domains: ['finalize_opt'], mem: '12.0 GiB', mode: 'FiniteBatch', async: true },
  { id: 'cleanup', name: 'Cleanup', state: 'Skipped', dur: '—', timeout: '60 s', retry: '幂等 · 3 次', skip: '仅在失败/取消时进入', onFail: '记录，不覆盖根因', domains: ['default'], mem: '256 MiB', mode: 'SingleShot' },
];

const BINDINGS = [
  { from: 'Prepare.context', to: 'Main.run_context', kind: 'Context', out: 'PreparedRunContext@1', inp: 'PreparedRunContext@1', ret: 'Run 内', cross: false, enc: false },
  { from: 'Prepare.calib_bundle', to: 'Main.bind_calib', kind: 'Artifact', out: 'CalibBundle@4', inp: 'CalibBundle@4', ret: '90 天', cross: true, enc: true },
  { from: 'Prepare.exposure', to: 'Main.cam_left / cam_right', kind: '初始 Packet', out: 'ExposureState@1', inp: 'ExposureState@1', ret: 'Run 内', cross: false, enc: false },
  { from: 'Main.keyframes', to: 'Finalize.bind_snap.keyframes', kind: 'Snapshot', out: 'KeyframeSet@2', inp: 'KeyframeSet@2', ret: '7 天', cross: false, enc: false },
  { from: 'Main.pose_graph', to: 'Finalize.loop_closure.pose_graph', kind: 'Snapshot', out: 'PoseGraph@2', inp: 'PoseGraph@3', ret: '7 天', cross: false, enc: false, fixable: true },
  { from: 'Main.local_map', to: 'Finalize.reintegrate.local_map', kind: 'Artifact · shm', out: 'LocalMap@5', inp: 'LocalMap@5', ret: 'Run 内', cross: false, enc: false },
  { from: '任意阶段.failure', to: 'Cleanup.bind_fail', kind: 'Context', out: 'FailureContext@1', inp: 'FailureContext@1', ret: '30 天', cross: false, enc: false },
];

/* node metrics: state, p50, p95, p99 (ms), in/s, out/s, err */
const NM = {
  cam_left: ['Running', 0.6, 0.9, 1.4, 0, 30.0, 0], cam_right: ['Running', 0.6, 0.9, 1.5, 0, 30.0, 0],
  imu_0: ['Running', 0.02, 0.04, 0.07, 0, 400.0, 0], operator_cmd: ['Running', 0.01, 0.02, 0.03, 0, 0.2, 0],
  stereo_rectify: ['Running', 3.1, 4.6, 5.9, 60.0, 30.0, 0], raw_recorder: ['Running', 1.1, 2.0, 3.8, 60.0, 0, 0],
  feature_extract: ['Running', 14.8, 21.4, 24.9, 29.9, 29.9, 0], icp_register: ['Running', 19.6, 27.8, 31.2, 29.9, 29.8, 3],
  local_mapper: ['Running', 8.2, 12.1, 18.4, 30.0, 33.9, 0], preview_render: ['Running', 4.4, 6.0, 7.3, 12.2, 12.2, 0],
  dense_fusion: ['Degraded', 182, 241, 266, 4.1, 3.7, 0], preview_out: ['Running', 0.3, 0.5, 0.9, 12.2, 0, 0],
  quality_gate: ['Running', 6.7, 9.3, 12.8, 33.8, 1.0, 0], bind_calib: ['Ready', 0, 0, 0, 0, 0, 0],
};
/* edge metrics: rate/s, MiB/s, depth, drops/s, backpressure seconds */
const EM = {
  e1: [30.0, 143.4, 1, 0, 0], e2: [30.0, 143.4, 1, 0, 0], e4: [30.0, 143.4, 3, 0, 0], e5: [30.0, 143.4, 3, 0, 0],
  e6: [29.9, 286.6, 2, 0, 0], e7: [400.0, 0.05, 37, 0, 0], e8: [29.9, 3.1, 1, 0, 0], e9: [29.8, 42.7, 1, 0, 0],
  e10: [29.8, 0.01, 1, 0, 0], e11: [0.2, 0.0, 0, 0, 0], e12: [12.2, 18.3, 1, 17.6, 0], e13: [4.1, 61.3, 16, 0, 4.2],
  e14: [12.2, 9.1, 1, 0.4, 0], e15: [3.7, 13.6, 2, 0, 0], e16: [29.8, 44.9, 2, 0, 0],
};

const PARAMS = {
  icp_register: [
    { k: 'max_iterations', mode: 'Hot', at: 'NextFrameBarrier', chain: { def: 50, graph: 30 } },
    { k: 'fitness_threshold', mode: 'Hot', at: 'NextFrameBarrier', chain: { def: 0.5, graph: 0.6, ovr: 0.62 }, ep: 13 },
    { k: 'correspondence_dist', unit: 'mm', mode: 'Hot', at: 'NextPacket', chain: { def: 2.0, graph: 1.5, run: 1.2 } },
    { k: 'voxel_size', unit: 'mm', mode: 'Warm', at: 'NamedBarrier', chain: { def: 1.0, profile: 0.8 } },
    { k: 'device', mode: 'Cold', chain: { def: 'cpu', graph: 'cuda:0' } },
  ],
  cam_left: [
    { k: 'exposure_us', unit: 'µs', mode: 'Hot', at: 'NextFrameBarrier', chain: { def: 8000, profile: 6500, ovr: 5200 }, ep: 12 },
    { k: 'gain_db', unit: 'dB', mode: 'Hot', at: 'NextFrameBarrier', chain: { def: 0, graph: 2.5 } },
    { k: 'serial', mode: 'Cold', chain: { run: 'SN-24A1187' } },
    { k: 'trigger_mode', mode: 'Cold', chain: { def: 'free_run', graph: 'hardware' } },
  ],
  stereo_rectify: [
    { k: 'roi_margin', unit: 'px', mode: 'Hot', at: 'NextPacket', chain: { def: 0, graph: 16 } },
    { k: 'interpolation', mode: 'Warm', at: 'NamedBarrier', chain: { def: 'linear' } },
  ],
  local_mapper: [
    { k: 'keyframe_interval', unit: 'frm', mode: 'Hot', at: 'NextFrameBarrier', chain: { def: 10, graph: 6 } },
    { k: 'map_extent', unit: 'm', mode: 'Warm', at: 'NamedBarrier', chain: { def: 2.0, run: 1.4 } },
  ],
  dense_fusion: [
    { k: 'truncation', unit: 'mm', mode: 'Hot', at: 'NextPacket', chain: { def: 4.0, graph: 3.0 } },
    { k: 'compression', mode: 'Warm', at: 'NamedBarrier', chain: { def: 'none', profile: 'lz4' } },
    { k: 'endpoint', mode: 'Cold', chain: { profile: 'gpu-rack-02.lan:7443' } },
    { k: 'api_token', mode: 'Cold', secret: true, chain: { profile: 'secret://vault/scan/gpu-rack-02' } },
  ],
};
const OPS = {
  icp_register: ['重置参考帧', '导出位姿图快照'], local_mapper: ['强制关键帧', '清空局部地图缓存', '触发检查点'],
  cam_left: ['触发自动曝光', '软件触发一帧'], cam_right: ['触发自动曝光', '软件触发一帧'], dense_fusion: ['清空远端缓存'],
  raw_recorder: ['切分文件'], feature_extract: ['重新加载模型'],
};

const MACHINES = {
  'lab-bench-02': { os: 'Linux 6.8 · cgroup v2', cpu: '2 × Xeon Silver 4310 · 2 × 12C/24T', env: 'staging', numa: 2, cores: 12, smt: true, pe: false, excluded: [10, 11], osres: [0, 24] },
  'line3-ipc': { os: 'Linux 6.6 RT', cpu: 'Core i9-13900E · 8P(HT) + 16E', env: 'production', numa: 1, cores: 24, smt: true, pe: true, excluded: [], osres: [0, 1] },
  'dev-mbp': { os: 'macOS 15', cpu: 'Apple M3 Pro · 6P + 6E', env: 'local', numa: 1, cores: 12, smt: false, pe: true, mac: true, excluded: [], osres: [] },
};
const DOMCFG = {
  capture_realtime: { mode: 'Restrict', sel: '逻辑 CPU 7–10 · 避开 SMT', numa: 'NUMA 0', workers: 4, qos: 'High（请求 Realtime）', fb: 'DegradeToPrefer', phases: 'Prepare · Main', req: [7, 8, 9, 10], res: [7, 8, 9], eff: [7, 8, 9], diff: 'CPU 10 不在进程允许集合（cgroup cpuset 0–9,12–47）。按失败策略 DegradeToPrefer 以 Prefer 运行，第 4 个 Worker 交由系统调度。实时优先级需要 CAP_SYS_NICE，已降级为 High。' },
  feature_feed: { mode: 'Prefer', sel: '逻辑 CPU 2–5', numa: 'NUMA 0', workers: 2, qos: 'High', fb: 'IgnoreWithWarning', phases: 'Main', req: [2, 3, 4, 5], res: [2, 3, 4, 5], eff: [2, 3, 4, 5], host: 'vision-host（PID 4182）由宿主进程应用 CPU Policy' },
  mapping: { mode: 'Prefer', sel: '物理核 × 3 · NUMA 1', numa: 'NUMA 1', workers: 3, qos: 'Normal', fb: 'IgnoreWithWarning', phases: 'Main', req: [12, 13, 14], res: [12, 13, 14], eff: [12, 13, 14] },
  recorder_io: { mode: 'Automatic', sel: '—', numa: 'NUMA 1 Hint', workers: 2, qos: 'Utility', fb: '—', phases: 'Main', req: [], res: [], eff: [], float: [19, 20, 21, 22, 23] },
  finalize_opt: { mode: 'Prefer', sel: '释放的 Main CPU + NUMA 1', numa: '任意', workers: 12, qos: 'Normal', fb: 'IgnoreWithWarning', phases: 'Finalize', req: [7, 8, 9, 12, 13, 14, 15, 16, 17, 18, 19, 20], res: [], eff: [], inactive: true },
  default: { mode: 'Automatic', sel: '—', numa: '—', workers: 8, qos: 'Normal', fb: '—', phases: '全部', req: [], res: [], eff: [] },
};
const WORKERS = {
  capture_realtime: [['cr-0', 7, 71.4, 0.4, 1.6, 0, 0], ['cr-1', 8, 68.0, 0.4, 1.5, 0, 0], ['cr-2', 9, 66.9, 0.5, 1.7, 0, 0], ['cr-3', 5, 22.3, 2.9, 1.9, 14, 1]],
  feature_feed: [['ff-0', 2, 54.1, 0.9, 21.4, 0, 0], ['ff-1', 3, 51.7, 1.0, 21.0, 0, 0]],
  mapping: [['mp-0', 12, 83.6, 3.8, 27.8, 0, 0], ['mp-1', 13, 61.2, 1.2, 12.1, 0, 0], ['mp-2', 14, 18.9, 0.3, 9.3, 1, 0]],
  recorder_io: [['io-0', 21, 36.0, 0.8, 2.0, 41, 0], ['io-1', 19, 33.4, 0.9, 2.1, 38, 0]],
  finalize_opt: [],
  default: [['df-0', 27, 12.0, 0.2, 0.5, 9, 0], ['df-1', 30, 8.7, 0.2, 0.4, 12, 0]],
};

/* ---------- state ---------- */
const S = {
  route: 'graph', mode: 'edit', phase: 'main', sel: null, itab: null,
  drawer: 'issues', drawerOpen: innerHeight >= 820, libTab: 'lib', libOpen: false, q: '',
  view: null, user: 'lars', dep: 'lab-bench-02', online: true,
  tx: [], epoch: 13, txAt: 'NextFrameBarrier',
  rec: new Set(['e1', 'e2', 'e13']), recLevel: { e1: 'Header + Metadata', e2: 'Header + Metadata', e13: '完整 Payload' }, recOn: false, recT0: 0,
  bps: new Set(['icp_register']), paused: 'icp_register', taint: false, stepped: 0,
  rp: { t: 377.2, playing: false, speed: '1×', tmode: '虚拟时钟', loop: false, compare: true },
  run: { state: 'Running', t0: Date.now() - 402000, phase: 'main' },
  wsTab: 'runplans', rpSel: 'main', machine: 'lab-bench-02', dom: 'capture_realtime', domEdit: null, warm: -1,
  pub: 1, bindFix: false, legend: innerHeight >= 820,
};
const me = () => MEMBERS.find(m => m.id === S.user);
const can = p => me().perms.includes(p) || me().perms.includes('admin');
const isProd = () => DEPLOYMENTS[S.dep].env === 'production';
const gate = (p, extra) => can(p) && extra !== false ? '' : `disabled data-tip="${esc(`需要「${PERM_LABEL[p]}」权限`)}"`;
const curGraph = () => GRAPHS[S.phase];
const nodeById = id => curGraph().nodes.find(n => n.id === id);

/* ---------- graph geometry ---------- */
const NW = 200, BW = 176, HH = 44, PR = 20, GL = 16;
function layoutNode(n) {
  const w = n.kind === 'binding' ? BW : NW;
  let y = HH + 6; const ins = [];
  n.groups.forEach(g => {
    g._ly = y; y += GL;
    g.ports.forEach(p => { ins.push({ g, id: p[0], type: p[1], role: p[2] || 'req', y: y + PR / 2 }); y += PR; });
    g._ey = y; y += 4;
  });
  let oy = HH + 6 + (n.groups.length ? GL : 0);
  const outs = n.outs.map(o => { const t = n.id === 'bind_snap' && o[0] === 'pose_graph' && S.bindFix ? 'PoseGraph@3' : o[1]; const r = { id: o[0], type: t, y: oy + PR / 2 }; oy += PR; return r; });
  n._w = w; n._ins = ins; n._outs = outs;
  n._h = Math.max(y, oy) + (n.kind === 'subgraph' ? 22 : 6);
}
function portXY(ref, dir) {
  const [nid, pid] = ref.split('.');
  const n = nodeById(nid); if (!n) return null;
  if (dir === 'out') { const p = n._outs.find(o => o.id === pid); return p && { x: n.x + n._w, y: n.y + p.y }; }
  const p = n._ins.find(o => o.id === pid); return p && { x: n.x, y: n.y + p.y };
}
function edgePath(a, b) { const dx = Math.max(40, Math.abs(b.x - a.x) * 0.45); return `M${a.x} ${a.y}C${a.x + dx} ${a.y} ${b.x - dx} ${b.y} ${b.x} ${b.y}`; }
const stCls = s => ({ Running: 'st-run', Succeeded: 'st-good', Failed: 'st-crit', Degraded: 'st-warn', Paused: 'st-warn', Draining: 'st-warn', Ready: 'st-idle', Created: 'st-idle', Skipped: 'st-idle', Canceled: 'st-idle', Stopped: 'st-idle' }[s] || 'st-idle');
const stColor = s => ({ Running: 'var(--good)', Succeeded: 'var(--good)', Failed: 'var(--crit)', Degraded: 'var(--warn)', Paused: 'var(--warn)' }[s] || 'var(--ink-3)');
const STATE_ZH = { Running: '运行中', Succeeded: '已成功', Failed: '失败', Degraded: '降级', Paused: '已暂停', Draining: '排空中', Ready: '就绪', Created: '待启动', Skipped: '已跳过', Canceled: '已取消', Stopped: '已停止' };
const pill = s => `<span class="pill ${stCls(s)}"><i class="dot"></i>${STATE_ZH[s] || s}</span>`;

/* ---------- validation ---------- */
function issues() {
  const list = [];
  if (!S.bindFix) list.push({ sev: 'crit', code: 'E-BIND-014', msg: 'Finalize 输入 loop_closure.pose_graph 需要 PoseGraph@3，Main 导出为 PoseGraph@2', where: 'Run Plan · Binding 5', fix: '在 Run Plan 中把 Main 导出升级为 PoseGraph@3' });
  list.push({ sev: 'warn', code: 'W-CPU-021', msg: 'capture_realtime 请求 CPU 7–10（Restrict），lab-bench-02 只允许 7–9 → DegradeToPrefer', where: 'Deployment Profile · lab-bench-02' });
  list.push({ sev: 'warn', code: 'W-NET-003', msg: 'e13 local_mapper → dense_fusion 峰值 212 MB/s 超出 Profile 带宽预算 186 MB/s', where: 'Edge e13' });
  list.push({ sev: 'warn', code: 'W-MATCH-007', msg: 'raw_recorder · raw 未设置最大缓存字节数，继承 Graph 上限 512 MiB', where: 'raw_recorder · Input Group raw' });
  list.push({ sev: 'info', code: 'I-PLAT-002', msg: 'dev-mbp（macOS）中 Restrict 将映射为 Affinity Hint + QoS', where: 'Deployment Profile · dev-mbp' });
  return list;
}
const sevIcon = s => s === 'crit' ? `<span class="ico-crit">${I.crit}</span>` : s === 'warn' ? `<span class="ico-warn">${I.warn}</span>` : `<span class="muted">${I.info}</span>`;

/* ---------- shell ---------- */
const NAV = [
  ['workspace', '工作空间', I.ws], ['runplan', 'Run Plan', I.plan], ['graph', '图编辑', I.graph], ['deploy', '部署与 CPU', I.cpu],
  ['publish', '发布', I.pub], ['run', '运行', I.run], ['recordings', '录制', I.rec], ['access', '权限与审计', I.shield],
];
function shell(inner) {
  const u = me(); const dep = DEPLOYMENTS[S.dep];
  return `<div class="shell">
  <header class="top">
    <div class="brand"><b>Fe</b><span>FlowEngine Studio</span></div>
    <nav class="crumbs" aria-label="上下文">
      <span>turntable-scan</span><span class="sep">/</span>
      <span class="mono">scan_session r18</span><span class="sep">/</span>
      <label class="sr" hidden for="depSel">Deployment</label>
      <select id="depSel" data-a="dep" aria-label="Deployment">${Object.keys(DEPLOYMENTS).map(k => `<option value="${k}" ${k === S.dep ? 'selected' : ''}>${k} · ${DEPLOYMENTS[k].env}</option>`).join('')}</select>
    </nav>
    <div class="grow"></div>
    <span class="sample" data-tip="浏览器只接收聚合指标与采样 Trace，不接收逐帧事件（FR-WEB-070）">聚合 1 s · Trace 1/200</span>
    <span class="pill ${stCls(S.run.state)}" data-tip="当前 Run"><i class="dot"></i><span class="mono">run-1432-07</span> · Epoch <span class="mono" data-live="epoch">${S.epoch}</span></span>
    <button class="conn ${S.online ? '' : 'off'}" data-a="conn" data-tip="${S.online ? '点击模拟断线（FR-WEB-071）' : '点击恢复连接'}">
      <span class="dot ${S.online ? 'good' : 'warn'}"></span>${esc(dep.host)} · TLS · ${S.online ? '38 ms' : '重连中'}
    </button>
    <div class="who"><span class="av" aria-hidden="true">${esc(u.ini)}</span><span class="nm">${esc(u.name)}<span class="muted"> · ${u.perms.filter(p => p !== 'view').map(p => PERM_LABEL[p]).join(' / ') || '只读'}</span></span></div>
  </header>
  <nav class="nav" aria-label="主导航">
    ${NAV.map(([id, label, ic]) => `<a href="#/${id}" ${S.route === id ? 'aria-current="page"' : ''}>${ic}<span>${label}</span>${id === 'publish' && issues().some(i => i.sev === 'crit') ? '<span class="badge"><span class="dot crit"></span></span>' : ''}</a>`).join('')}
    <div class="foot">Engine 1.0.3 · Studio 1.0.0<br>Web 断开不影响引擎运行</div>
  </nav>
  <main id="main">${S.online ? '' : `<div class="banner warn" role="status"><span class="ico-warn">${I.wifi}</span><span>与 ${esc(dep.host)} 的连接中断。<b>引擎继续运行</b>，界面显示的是 14:39:02 的快照。重连后将同步 Run 快照与增量事件（自 seq 48211）。</span><span class="grow"></span><button class="btn sm" data-a="conn">立即重连</button></div>`}${inner}</main>
  </div>`;
}

/* ---------- graph view ---------- */
const MODES = [['edit', '编辑', I.graph], ['monitor', '监控', I.run], ['record', '录制', I.rec], ['replay', '回放', I.back], ['debug', '调试', I.bug]];
function graphView() {
  const g = curGraph(); g.nodes.forEach(layoutNode);
  const ph = PHASES.find(p => p.id === S.phase);
  const live = S.mode === 'monitor' || S.mode === 'debug';
  let banner = '';
  if (S.mode === 'replay') banner = `<div class="banner iso" role="status">${I.lock}<span>回放隔离：真实设备写入、生产 Sink（preview_out、atomic_publish）与不可逆 Operation 已禁用。</span><span class="grow"></span><span class="muted">录制 rec-0412-a · 虚拟时钟</span></div>`;
  if (S.mode === 'debug') banner = isProd()
    ? `<div class="banner warn" role="status"><span class="ico-warn">${I.lock}</span><span>生产 Deployment（line3-ipc）默认禁用断点、单步与数据修改，调试器为只读。</span></div>`
    : `<div class="banner ${S.taint ? 'taint' : 'warn'}" role="status"><span class="ico-warn">${I.warn}</span><span>${S.taint ? '<b>Run 已进入调试污染状态</b>：已修改 Packet，本次 Run 的输出不可作为正式结果。' : '断点和单步会改变实时行为：上游将按队列策略背压或丢弃。'}</span></div>`;
  return `${banner}<div class="gv ${S.libOpen ? 'libopen' : ''}">
    <div class="gbar">
      <div class="phtabs" role="tablist" aria-label="阶段">
        ${PHASES.map((p, i) => `${i === 3 ? '<span class="arrow" aria-hidden="true">失败 ⤳</span>' : i ? '<span class="arrow" aria-hidden="true">→</span>' : ''}<button role="tab" aria-selected="${S.phase === p.id}" data-a="phase" data-v="${p.id}">${live || S.mode === 'replay' ? `<span class="dot" style="background:${stColor(p.state)}"></span>` : ''}${p.name}</button>`).join('')}
      </div>
      <span class="rev">${esc(g.rev)}</span>
      <div class="grow"></div>
      ${S.mode === 'record' && S.recOn ? `<span class="pill st-crit"><i class="dot"></i>REC <span class="mono" data-live="rec">00:00</span></span>` : ''}
      <div class="seg modes" role="group" aria-label="画布模式">${MODES.map(([id, l, ic]) => `<button aria-pressed="${S.mode === id}" aria-label="${l}" data-a="mode" data-v="${id}">${ic}<span>${l}</span></button>`).join('')}</div>
    </div>
    <aside class="lib" aria-label="节点库与大纲">${libPanel()}</aside>
    <section class="cv" id="cv" aria-label="图画布 ${ph.name}">
      <div class="cvtools">
        <button class="btn sm lib-toggle" data-a="libtoggle" aria-label="节点库">${I.lib}</button>
        <div class="box">
          <label class="unit" style="width:180px"><input class="inp" style="height:24px;border:0;background:transparent" placeholder="搜索节点 / 端口" data-a="q" value="${esc(S.q)}" aria-label="搜索节点"></label>
        </div>
        <div class="box">
          <button class="btn sm icon" data-a="zoom" data-v="1.2" aria-label="放大">${I.plus}</button>
          <button class="btn sm icon" data-a="zoom" data-v="0.83" aria-label="缩小">${I.minus}</button>
          <button class="btn sm icon" data-a="fit" aria-label="适应窗口">${I.fit}</button>
          <button class="btn sm icon" data-a="legend" aria-pressed="${S.legend}" aria-label="图例" data-tip="边界图例">${I.info}</button>
          <button class="btn sm icon" data-a="autolayout" aria-label="自动布局" data-tip="自动布局（按层排列）" ${S.mode === 'edit' ? '' : 'disabled'}>${I.layout}</button>
        </div>
      </div>
      <div class="vstat"><span class="mono">${g.nodes.length}</span> 节点 · 视口内 <span class="mono">${g.nodes.length}</span> · 虚拟化渲染</div>
      <svg class="g" id="gsvg" role="img" aria-label="${ph.name} 数据流图"><defs></defs><g id="vp"><g id="L-hull"></g><g id="L-edge"></g><g id="L-flow"></g><g id="L-node"></g><g id="L-ov"></g><path id="L-drag" class="e" style="display:none"/></g></svg>
      ${S.legend ? legend() : ''}
      <div class="mini"><svg id="mini" aria-hidden="true"></svg></div>
      ${S.tx.length ? txBar() : ''}
    </section>
    <aside class="insp" id="insp" aria-label="检查器">${inspector()}</aside>
    ${S.mode === 'replay' ? `<div class="drawer"><div class="tl" id="tl-host">${timelineCtl()}<div id="tl"></div></div></div>` : drawer()}
  </div>`;
}
function legend() {
  const ln = extra => `<svg viewBox="0 0 28 10"><path d="M1 5H27" style="fill:none;stroke:var(--ink-2);stroke-width:1.5;${extra}"/></svg>`;
  return `<div class="legend" aria-label="边界图例">
    <span>${ln('')}进程内 · 零拷贝</span>
    <span><svg viewBox="0 0 28 10"><path d="M1 5H27" style="stroke:var(--ink-2);stroke-width:4.5"/><path d="M1 5H27" style="stroke:var(--s1);stroke-width:1.5"/></svg>共享内存</span>
    <span>${ln('stroke-dasharray:5 4')}IPC · 序列化</span>
    <span>${ln('stroke-dasharray:10 3 2 3')}网络 · TLS</span>
    <span>${ln('stroke-dasharray:1 3;stroke:var(--ink-3)')}Phase Binding</span>
    <span><svg viewBox="0 0 28 10" style="width:12px"><path d="M6 1l4 4-4 4-4-4z" style="fill:var(--s1);stroke:var(--ink-2)"/></svg>Memory Domain 转换</span>
  </div>`;
}
const LIB = [
  ['采集', [['camera.capture', ['2.3.1', '2.2.0'], '动态库 · 已签名', 'source'], ['imu.stream', ['1.4.0'], '静态库', 'source'], ['device.discover', ['1.2.0'], '本地类', 'source']]],
  ['视觉', [['vision.rectify', ['4.1.0', '4.0.2'], '动态库 · 已签名'], ['vision.orb_gpu', ['2.0.3'], '进程插件 · vision-host'], ['vision.undistort', ['4.1.0'], '动态库']]],
  ['建图', [['mapping.icp_register', ['5.2.0', '5.1.4'], '本地类'], ['mapping.local_map', ['5.2.0'], '本地类'], ['gpu.tsdf_fusion', ['0.9.4'], '远程 · gpu-rack-02']]],
  ['流控', [['flow.merge', ['1.0.0'], '内置 · Merge'], ['flow.priority', ['1.0.0'], '内置 · Priority'], ['flow.delay', ['1.0.0'], '内置 · Delay/Initial Token']]],
  ['输出', [['io.raw_recorder', ['1.6.2'], '动态库', 'sink'], ['io.ws_publisher', ['1.1.0'], '动态库', 'sink'], ['qc.custom_metrics', ['0.3.0'], '动态库 · 未签名', 'proc', true]]],
];
function libPanel() {
  const tabs = `<div class="tabs"><div class="seg"><button aria-pressed="${S.libTab === 'lib'}" data-a="libtab" data-v="lib">节点库</button><button aria-pressed="${S.libTab === 'tree'}" data-a="libtab" data-v="tree">大纲</button></div></div>`;
  if (S.libTab === 'tree') {
    const g = curGraph();
    const byDom = {};
    g.nodes.forEach(n => (byDom[n.host || '主进程 · engine'] = byDom[n.host || '主进程 · engine'] || []).push(n));
    return tabs + `<div class="tree" role="tree">${Object.entries(byDom).map(([h, ns]) => `<div class="row" role="treeitem" aria-expanded="true"><span class="ind">▾</span><span class="dim">${esc(h)}</span><span class="ct">${ns.length}</span></div>` +
      ns.map(n => `<div class="row ${S.sel && S.sel.id === n.id ? 'sel' : ''}" role="treeitem" data-a="selnode" data-v="${n.id}"><span class="ind"></span><span class="ind">${n.kind === 'subgraph' ? '▸' : ''}</span><span class="mono">${n.id}</span>${n.kind === 'subgraph' ? `<span class="ct">${n.sub} 节点</span>` : `<span class="ct">${DOMAINS[n.domain] ? DOMAINS[n.domain].code : ''}</span>`}</div>`).join('')).join('')}
      <p class="muted" style="padding:10px 6px;font-size:11.5px;line-height:1.7">大图（≥ 500 节点）时按进程/子图分层折叠，画布只渲染视口内节点。</p></div>`;
  }
  return tabs + `<div class="search"><input class="inp" placeholder="搜索节点类型" aria-label="搜索节点类型"></div>` +
    LIB.map(([grp, items]) => `<div class="libgrp"><div class="lbl"><span>${grp}</span><span class="mono">${items.length}</span></div>${items.map(([t, vers, d, kind, unsigned]) => `<div class="libitem" draggable="true" data-type="${t}" data-kind="${kind || 'proc'}" ${S.mode !== 'edit' ? 'aria-disabled="true"' : ''}><span class="n">${t}</span><select aria-label="版本" onclick="event.stopPropagation()">${vers.map(v => `<option>${v}</option>`).join('')}</select><span class="d">${unsigned ? `<span class="ico-warn" style="display:inline-flex;vertical-align:-2px;width:13px">${I.warn}</span> ` : ''}${d}</span></div>`).join('')}</div>`).join('') +
    `<p class="muted" style="padding:6px 16px 16px;font-size:11.5px;line-height:1.7">拖入画布创建节点实例；从输出端口拖到输入端口连线。</p>`;
}

function renderGraph() {
  const svg = $('#gsvg'); if (!svg) return;
  const g = curGraph(); g.nodes.forEach(layoutNode);
  const q = S.q.trim().toLowerCase();
  const match = n => !q || n.id.includes(q) || n.type.toLowerCase().includes(q);
  const monitorish = S.mode === 'monitor' || S.mode === 'replay' || S.mode === 'debug';
  // hulls for process / remote hosts
  const hosts = {};
  g.nodes.forEach(n => { if (n.host) (hosts[n.host] = hosts[n.host] || []).push(n); });
  $('#L-hull').innerHTML = Object.entries(hosts).map(([h, ns]) => {
    const x0 = Math.min(...ns.map(n => n.x)) - 14, y0 = Math.min(...ns.map(n => n.y)) - 46, x1 = Math.max(...ns.map(n => n.x + n._w)) + 14, y1 = Math.max(...ns.map(n => n.y + n._h)) + 14;
    const remote = h.startsWith('remote:');
    const sers = [...new Set(g.edges.filter(e => e.b === 'net' && ns.some(n => e.to.startsWith(n.id + '.') || e.from.startsWith(n.id + '.'))).map(e => e.ser))].join('/');
    const label = remote ? `远程 ${h.slice(7)} · TLS${sers ? ' · ' + sers : ''} · 资源意图远端解析` : `进程插件 ${h} · PID 4182 · 共享内存通道`;
    return `<rect class="hull" x="${x0}" y="${y0}" width="${x1 - x0}" height="${y1 - y0}" rx="8"/><text class="hull-l" x="${x0 + 10}" y="${y0 + 14}">${label}</text>`;
  }).join('');
  // edges
  let eh = '', fh = '';
  g.edges.forEach(e => {
    const a = portXY(e.from, 'out'), b = portXY(e.to, 'in'); if (!a || !b) return;
    e._a = a; e._b = b;
    const d = edgePath(a, b);
    const sel = S.sel && S.sel.kind === 'edge' && S.sel.id === e.id ? ' sel' : '';
    const m = EM[e.id];
    const bp = monitorish && m && m[4] > 0 && S.phase === 'main';
    const dim = q && !(match(nodeById(e.from.split('.')[0])) || match(nodeById(e.to.split('.')[0]))) ? ' dimmed' : '';
    const cls = `${e.b === 'ipc' ? 'ipc' : e.b === 'net' ? 'net' : e.b === 'bind' ? 'bind' : ''}${sel}${bp ? ' bp' : ''}${e.err && !S.bindFix ? ' bp' : ''}`;
    if (e.b === 'shm') eh += `<g class="${dim}"><path class="e rail-o${sel}${bp ? ' bp' : ''}" d="${d}"/><path class="e rail-i" d="${d}"/></g>`;
    else eh += `<path class="e ${cls}${dim}" d="${d}" ${e.err && !S.bindFix ? 'style="stroke:var(--crit)"' : ''}/>`;
    eh += `<path class="ehit" d="${d}" data-a="seledge" data-v="${e.id}" data-tip="${esc(edgeTip(e))}"/>`;
    if (monitorish && m && S.phase === 'main' && e.b !== 'bind') {
      const spd = Math.max(0.35, 2.2 - Math.log10(1 + m[1]) * 0.75);
      fh += `<path class="flow${bp ? ' bp' : ''}" d="${d}" style="--spd:${fmt(spd, 2)}s"/>`;
    }
  });
  $('#L-edge').innerHTML = eh;
  $('#L-flow').innerHTML = fh;
  // nodes
  $('#L-node').innerHTML = g.nodes.map(n => nodeSvg(n, match(n))).join('');
  renderOverlay();
  renderMini();
  applyView();
}
function edgeTip(e) {
  const kind = { inproc: '进程内 · BufferHandle 共享，零拷贝', shm: '共享内存 · 跨进程零拷贝', ipc: 'IPC · 序列化', net: `网络 · TLS · ${e.ser || ''} 序列化`, bind: 'Phase Binding（非实时 Edge）' }[e.b];
  return `${e.id}  ${e.from} → ${e.to}\n${kind}${e.conv ? `\nMemory Domain 转换 ${e.conv}` : ''}${e.b !== 'bind' ? `\n队列 ${e.q[0]} · ${e.q[1]}` : ''}`;
}
function nodeSvg(n, matched) {
  const sel = S.sel && S.sel.kind === 'node' && S.sel.id === n.id;
  const dom = DOMAINS[n.domain];
  const paused = S.mode === 'debug' && S.paused === n.id && S.phase === 'main' && !isProd();
  let s = `<g class="node${sel ? ' sel' : ''}${matched ? '' : ' dimmed'}${paused ? ' paused' : ''}" data-node="${n.id}" transform="translate(${n.x},${n.y})">`;
  s += `<rect class="nbody" width="${n._w}" height="${n._h}" rx="6" ${n.kind === 'binding' ? 'style="stroke-dasharray:3 3;fill:var(--s1)"' : ''}/>`;
  s += `<path class="nhead" d="M0 6a6 6 0 0 1 6-6h${n._w - 12}a6 6 0 0 1 6 6v${HH - 6}H0z"/>`;
  s += `<line x1="0" x2="${n._w}" y1="${HH}" y2="${HH}" stroke="var(--line)"/>`;
  const kindTag = { source: 'SRC', sink: 'SINK', binding: 'BINDING', subgraph: 'SUB' }[n.kind];
  s += `<text class="nt" x="12" y="19">${n.id}</text>`;
  s += `<text class="ns" x="12" y="34">${esc(n.type)}${n.ver ? '@' + n.ver : ''}</text>`;
  if (n.kind !== 'binding' && dom) s += `<g transform="translate(${n._w - 34},10)"><rect width="24" height="16" rx="3" fill="${dom.c}" opacity="0.22"/><text x="12" y="11.5" text-anchor="middle" style="font-family:var(--mono);font-size:9px;font-weight:600;fill:var(--ink)">${dom.code}</text></g>`;
  if (kindTag && n.kind !== 'binding') s += `<text class="ns" x="${n._w - 40}" y="19" text-anchor="end">${kindTag}</text>`;
  if (n.kind === 'binding') s += `<text class="ns" x="${n._w - 10}" y="19" text-anchor="end">BINDING</text>`;
  if (n.mem) s += `<text class="ns" x="${n._w - 10}" y="34" text-anchor="end">${n.mem}</text>`;
  // input groups
  n.groups.forEach(g => {
    s += `<text class="grpl" x="14" y="${g._ly + 11}">${esc(g.name)} · ${esc(g.matcher)}</text>`;
    if (g.ports.length > 1) s += `<path class="brk" d="M7 ${g._ly + GL + 3}h-2v${g._ey - g._ly - GL - 6}h2"/>`;
  });
  n._ins.forEach(p => {
    s += `<circle class="port${p.role !== 'req' ? ' side' : ''}" cx="0" cy="${p.y}" r="4" data-port="${n.id}.${p.id}" data-dir="in"/>`;
    s += `<text class="pt" x="14" y="${p.y + 4}">${p.id}${p.role === 'side' ? ' <tspan class="pty">side</tspan>' : p.role === 'event' ? ' <tspan class="pty">event</tspan>' : ''}</text>`;
  });
  n._outs.forEach(p => {
    s += `<text class="pt" x="${n._w - 14}" y="${p.y + 4}" text-anchor="end">${p.id} <tspan class="pty">${esc(p.type)}</tspan></text>`;
    s += `<circle class="port" cx="${n._w}" cy="${p.y}" r="4" data-port="${n.id}.${p.id}" data-dir="out"/>`;
  });
  if (n.kind === 'subgraph') s += `<text class="ns" x="12" y="${n._h - 9}">▸ 折叠子图 · ${n.sub} 节点 · 暴露 2 入 1 出</text>`;
  s += '</g>';
  return s;
}
function renderOverlay() {
  const ov = $('#L-ov'); if (!ov) return;
  const g = curGraph(); let s = '';
  const monitorish = S.mode === 'monitor' || S.mode === 'replay' || S.mode === 'debug';
  const isMain = S.phase === 'main';
  const seenSrc = new Set();
  g.edges.forEach(e => {
    if (!e._a) return;
    // Fan-out edges share one BufferHandle and one rate: label the first, keep the rest quiet.
    const dupSrc = seenSrc.has(e.from); seenSrc.add(e.from);
    const mx = (e._a.x + e._b.x) / 2, my = (e._a.y + e._b.y) / 2;
    const m = EM[e.id];
    if (S.mode === 'record' && e.b !== 'bind' && isMain) {
      const on = S.rec.has(e.id);
      s += `<g class="rec${on ? ' on' : ''}" data-a="recpt" data-v="${e.id}" data-tip="${on ? '取消录制点' : '设为录制点'} ${e.id}" transform="translate(${mx},${my})"><circle class="o" r="7"/><circle class="i" r="3.5"/></g>`;
      if (on) s += label(mx + 11, my, LEVEL_SHORT[S.recLevel[e.id] || 'Header + Metadata'], false, 'start');
      return;
    }
    if (S.mode === 'debug' && e.b !== 'bind' && isMain) {
      const on = S.bps.has(e.id);
      s += `<g class="bpk${on ? ' on' : ''}" data-a="bp" data-v="${e.id}" data-tip="Edge 断点 ${e.id}" transform="translate(${mx},${my})"><circle r="5"/></g>`;
    }
    if (monitorish && m && isMain && e.b !== 'bind') {
      const bp = m[4] > 0;
      const txt = bp ? `背压 ${fmt(m[4])} s · ${fmt(m[2], 0)}/${e.q[0]}` : `${fmt(m[0])}/s · ${fmtMiB(m[1])}${m[3] ? ` · 丢 ${fmt(m[3])}/s` : ''}`;
      // Anchor at the source port so short hops stay readable; backpressure sits mid-edge where the stall is.
      if (bp) s += elabel(e.id, mx, my, txt, true);
      else if (S.mode !== 'debug' && !dupSrc) s += elabel(e.id, e._a.x + 10, e._a.y - 11, txt, false, 'start');
      return;
    }
    if (S.mode === 'edit' || !isMain) {
      const parts = [];
      if (e.b === 'net') parts.push(`NET · ${e.ser || 'TLS'}${e.budget ? ` · ≤${e.budget}` : ''}`);
      else if (e.b === 'ipc') parts.push('IPC · S');
      else if (e.b === 'shm') parts.push('SHM');
      if (e.b !== 'bind' && e.q[1] !== 'Block') parts.push(`Q${e.q[0]} ${e.q[1]}`);
      if (e.err && !S.bindFix) parts.push('类型不匹配 @2→@3');
      const lt = parts.join(' · ');
      if (parts.length) s += elabel(e.id, mx, my, lt, !!(e.err && !S.bindFix));
      if (e.conv) s += `<g transform="translate(${mx - (e.b === 'shm' ? 34 : 0)},${my - 16})" data-tip="Memory Domain 转换 ${e.conv}"><path class="glyph" d="M0 -6l6 6-6 6-6-6z"/></g><text class="glyph-t" x="${mx - (e.b === 'shm' ? 34 : 0) + 9}" y="${my - 13}">${e.conv}</text>`;
      if (e.ser) s += `<g transform="translate(${mx + (parts.length ? textW(lt) / 2 + 12 : 0)},${my})" data-tip="跨边界序列化 · ${e.ser}"><rect class="glyph" x="-6" y="-6" width="12" height="12" rx="2"/><text class="glyph-t" x="0" y="3" text-anchor="middle">S</text></g>`;
    }
  });
  if (monitorish && isMain) g.nodes.forEach(n => {
    const m = NM[n.id]; if (!m || n.kind === 'binding') return;
    const warn = m[2] > 26 && m[2] < 100;
    const paused = S.mode === 'debug' && S.paused === n.id && !isProd();
    s += `<g transform="translate(${n.x},${n.y - 8})"><circle cx="5" cy="-3.5" r="3.5" fill="${paused ? 'var(--warn)' : stColor(m[0])}"/><text class="metric${warn ? ' w' : ''}" x="14" y="0">${paused ? '已在断点暂停 · Packet #18842' : `${STATE_ZH[m[0]]} · p95 ${fmt(m[2])} ms${m[5] ? ` · ${fmt(m[5])}/s` : ''}${m[6] ? ` · 错误 ${m[6]}` : ''}`}</text></g>`;
  });
  if (S.mode === 'debug' && isMain) g.nodes.forEach(n => {
    if (n.kind === 'binding') return;
    const on = S.bps.has(n.id);
    s += `<g class="bpk${on ? ' on' : ''}" data-a="bp" data-v="${n.id}" data-tip="节点前断点 ${n.id}" transform="translate(${n.x - 14},${n.y + 22})"><circle r="5"/></g>`;
  });
  ov.innerHTML = s;
}
const fmtMiB = v => v >= 1 ? `${fmt(v)} MiB/s` : v > 0 ? `${fmt(v * 1024, 0)} KiB/s` : '0 B/s';
const elabel = (id, ...a) => `<g data-a="seledge" data-v="${id}" style="cursor:pointer">${label(...a)}</g>`;
const textW = t => [...t].reduce((s, c) => s + (c.charCodeAt(0) > 255 ? 9.6 : 5.3), 0) + 12;
function label(x, y, text, warn, anchor = 'middle') {
  const w = textW(text);
  const x0 = anchor === 'start' ? x : x - w / 2;
  return `<g class="elab${warn ? ' bp' : ''}"><rect x="${x0}" y="${y - 8}" width="${w}" height="16" rx="3"/><text x="${x0 + w / 2}" y="${y + 3.5}" text-anchor="middle" ${warn ? 'style="fill:var(--warn)"' : ''}>${esc(text)}</text></g>`;
}
function renderMini() {
  const m = $('#mini'); if (!m) return;
  const g = curGraph();
  const xs = g.nodes.map(n => n.x), ys = g.nodes.map(n => n.y);
  const x0 = Math.min(...xs) - 20, y0 = Math.min(...ys) - 40, x1 = Math.max(...g.nodes.map(n => n.x + n._w)) + 20, y1 = Math.max(...g.nodes.map(n => n.y + n._h)) + 20;
  m.setAttribute('viewBox', `${x0} ${y0} ${x1 - x0} ${y1 - y0}`);
  m.innerHTML = g.nodes.map(n => `<rect x="${n.x}" y="${n.y}" width="${n._w}" height="${n._h}" rx="8" fill="${S.sel && S.sel.id === n.id ? 'var(--ink)' : 'var(--s3)'}"/>`).join('') + `<rect id="mini-vp" fill="none" stroke="var(--ink-2)" stroke-width="${(x1 - x0) / 120}"/>`;
  m._bb = [x0, y0, x1, y1];
}
function applyView() {
  const vp = $('#vp'); if (!vp || !S.view) return;
  vp.setAttribute('transform', `translate(${S.view.x},${S.view.y}) scale(${S.view.k})`);
  const cv = $('#cv'), r = $('#mini-vp');
  if (cv && r) {
    const k = S.view.k;
    r.setAttribute('x', -S.view.x / k); r.setAttribute('y', -S.view.y / k);
    r.setAttribute('width', cv.clientWidth / k); r.setAttribute('height', cv.clientHeight / k);
  }
}
function fit() {
  const cv = $('#cv'); if (!cv) return;
  const g = curGraph(); g.nodes.forEach(layoutNode);
  const x0 = Math.min(...g.nodes.map(n => n.x)) - 30, y0 = Math.min(...g.nodes.map(n => n.y)) - 50;
  const x1 = Math.max(...g.nodes.map(n => n.x + n._w)) + 30, y1 = Math.max(...g.nodes.map(n => n.y + n._h)) + 30;
  const W = cv.clientWidth, H = cv.clientHeight - 60;
  const fitK = Math.min(W / (x1 - x0), H / (y1 - y0));
  const k = Math.min(1.1, Math.max(0.62, fitK));
  // Below a readable zoom, anchor top-left and let the user pan instead of shrinking text.
  S.view = fitK >= 0.62
    ? { k, x: (W - (x1 - x0) * k) / 2 - x0 * k, y: 52 + (H - (y1 - y0) * k) / 2 - y0 * k }
    : { k, x: 12 - x0 * k, y: 52 - y0 * k };
  applyView();
}
function autoLayout() {
  const g = curGraph(); const layer = {};
  const incoming = id => g.edges.filter(e => e.to.split('.')[0] === id).map(e => e.from.split('.')[0]);
  const L = id => { if (layer[id] != null) return layer[id]; layer[id] = 0; const ins = incoming(id); layer[id] = ins.length ? Math.max(...ins.map(L)) + 1 : 0; return layer[id]; };
  g.nodes.forEach(n => L(n.id));
  const cols = {};
  g.nodes.forEach(n => (cols[layer[n.id]] = cols[layer[n.id]] || []).push(n));
  Object.entries(cols).forEach(([c, ns]) => { let y = 40; ns.forEach(n => { layoutNode(n); n.x = 40 + c * 290; n.y = y; y += n._h + 60; }); });
  renderGraph(); fit();
}

/* ---------- inspector ---------- */
function inspector() {
  if (S.mode === 'record') return recordPanel();
  if (S.mode === 'replay') return replayPanel();
  if (S.mode === 'debug') return debugPanel();
  if (S.sel && S.sel.kind === 'edge') return edgeInspector(curGraph().edges.find(e => e.id === S.sel.id));
  if (S.sel && S.sel.kind === 'node') return nodeInspector(nodeById(S.sel.id));
  return graphSummary();
}
function graphSummary() {
  const g = curGraph(); const ph = PHASES.find(p => p.id === S.phase);
  const iss = issues();
  return `<header><div class="lbl">${ph.name} 阶段图</div><h2 class="mono" style="font-size:13px;margin-top:4px">${esc(g.rev)}</h2></header>
  <div class="ibody">
    <dl class="kv"><dt>节点</dt><dd class="num">${g.nodes.length}</dd><dt>边</dt><dd class="num">${g.edges.length}</dd><dt>执行模式</dt><dd>${ph.mode}</dd><dt>Execution Domain</dt><dd>${ph.domains.map(d => `<span class="dom"><i style="background:${DOMAINS[d].c}"></i>${d}</span>`).join('<br>')}</dd><dt>阶段内存预算</dt><dd class="num">${ph.mem}</dd><dt>时钟域</dt><dd>PTP · cam/imu 已映射</dd></dl>
    <div class="blk sub"><div class="h"><h3>校验</h3><span class="grow"></span><span class="cnt ${iss.some(i => i.sev === 'crit') ? 'crit' : 'warn'}">${iss.length}</span></div>
      ${iss.slice(0, 3).map(i => `<div class="warnline">${sevIcon(i.sev)}<span>${esc(i.msg)}</span></div>`).join('')}
    </div>
    <p class="muted" style="font-size:12px;line-height:1.7">选择节点查看参数来源与 Input Group，选择边查看传输边界与队列策略。</p>
  </div>`;
}
function nodeInspector(n) {
  if (!n) return graphSummary();
  const live = S.mode === 'monitor';
  const tabs = live ? [['run', '运行'], ['params', '参数'], ['groups', 'Input Groups']] : [['params', '参数'], ['groups', 'Input Groups'], ['deploy', '实现与部署']];
  if (!S.itab || !tabs.some(t => t[0] === S.itab)) S.itab = tabs[0][0];
  const m = NM[n.id];
  const head = `<header><div style="display:flex;align-items:center;gap:8px"><span class="lbl">${{ source: 'Source', sink: 'Sink', binding: 'Phase Binding', subgraph: '子图', proc: '节点实例' }[n.kind]}</span><span class="grow" style="flex:1"></span>${live && m ? pill(m[0]) : ''}</div>
    <h2 class="mono" style="font-size:14px;margin-top:6px">${n.id}</h2>
    <div class="muted mono" style="margin-top:2px">${esc(n.type)}${n.ver ? '@' + n.ver : ''}</div></header>`;
  const tabBar = `<div class="itabs" role="tablist">${tabs.map(([id, l]) => `<button role="tab" aria-selected="${S.itab === id}" data-a="itab" data-v="${id}">${l}</button>`).join('')}</div>`;
  let body = '';
  if (S.itab === 'params') body = paramsTab(n);
  else if (S.itab === 'groups') body = groupsTab(n);
  else if (S.itab === 'deploy') body = deployTab(n);
  else body = runTab(n);
  return head + tabBar + `<div class="ibody">${body}</div>`;
}
const LAYERS = [['def', 'Default'], ['graph', 'Graph'], ['profile', 'Profile'], ['run', 'Run'], ['ovr', 'Override']];
function paramsTab(n) {
  const ps = PARAMS[n.id];
  if (!ps) return `<p class="muted">此节点没有可配置参数。</p>`;
  return `<div class="lbl">覆盖链：Default → Graph → Profile → Run → Runtime Override</div>` + ps.map(p => {
    const win = [...LAYERS].reverse().find(([k]) => p.chain[k] !== undefined)[0];
    const pend = S.tx.find(t => t.node === n.id && t.k === p.k);
    const val = pend ? pend.v : p.chain[win];
    const editable = p.mode !== 'Cold' && !p.secret && can('config');
    const input = p.secret ? `<span class="chip">${I.lock}secret ref</span>`
      : `<span class="unit val"><input class="inp num ${pend ? 'changed' : ''}" value="${esc(val)}" data-a="param" data-node="${n.id}" data-k="${p.k}" ${editable ? '' : 'disabled'} aria-label="${p.k}">${p.unit ? `<span>${p.unit}</span>` : ''}</span>`;
    return `<div class="prm"><div class="top1"><span class="name">${p.k}</span><span class="mode ${p.mode}" data-tip="${esc(p.mode === 'Hot' ? `Hot · 生效边界 ${p.at}` : p.mode === 'Warm' ? 'Warm · 需 PrepareUpdate → Barrier → Drain → Apply → Warmup → Resume' : 'Cold · 需要新的 Graph Revision（RequiresNewGraphRevision）')}">${p.mode}</span><span class="grow"></span>${input}</div>
      <div class="chain">${LAYERS.map(([k, l]) => `<span class="${p.chain[k] !== undefined ? 'set' : 'na'} ${k === win && !pend ? 'win' : ''}" data-tip="${l}${k === 'ovr' && p.ep ? ` · 生效 Epoch ${p.ep}` : ''}">${l}<b>${p.chain[k] !== undefined ? esc(p.secret ? 'vault://…' : p.chain[k]) : '—'}</b></span>`).join('')}</div>
      ${p.ep ? `<div class="muted" style="font-size:11px">Runtime Override 自 Epoch ${p.ep} 生效 · 由 Lars Eriksson 提交</div>` : ''}${p.mode === 'Cold' ? `<div class="lock">${p.secret ? 'Secret Reference 不参与普通覆盖链，不以明文显示' : '修改需要发布新 Graph Revision'}</div>` : ''}</div>`;
  }).join('') + (can('config') ? '' : `<div class="warnline">${I.lock}<span>你没有「配置」权限，参数为只读。</span></div>`);
}
function groupsTab(n) {
  if (!n.groups.length) return `<p class="muted">此节点没有输入端口。</p>`;
  const live = S.mode === 'monitor';
  const MS = { stereo_pair: [42, 99.7, 1.8, 0, 0, 3, '9.6 MiB'], calibration: [1, 100, 0, 0, 0, 0, '18.2 MiB'], frame_pose: [118, 98.9, 3.2, 12, 4, 0, '1.4 MiB'], frame: [6, 100, 0.4, 0, 0, 0, '2.1 MiB'] };
  return n.groups.map(g => {
    const st = MS[g.name] || [3, 100, 0.1, 0, 0, 0, '0.3 MiB'];
    const tol = /Nearest/.test(g.matcher);
    const key = /ExactKey/.test(g.matcher);
    const dis = can('config') ? '' : 'disabled';
    return `<div class="ig"><div class="h"><span class="mono" style="font-weight:600">${g.name}</span><span class="grow"></span><span class="chip">${esc(g.matcher.split('(')[0])}</span></div>
      <div class="ports">${g.ports.map(p => `<span class="chip">${p[0]}<span class="muted">${p[2] === 'side' ? ' · Side' : p[2] === 'event' ? ' · Event' : ' · 必需'}</span></span>`).join('')}</div>
      ${live ? `<div class="mstats"><div><b>${st[0]}</b><span>候选数</span></div><div><b>${fmt(st[1])}%</b><span>匹配成功率</span></div><div><b>${fmt(st[2])} ms</b><span>等待 p95</span></div><div><b>${st[3]}</b><span>超时</span></div><div><b>${st[4]}</b><span>迟到</span></div><div><b>${st[6]}</b><span>缓存字节</span></div></div>` : ''}
      <div class="fields">
        <label class="field"><span class="lbl">Matcher</span><select class="inp" ${dis}>${['ExactKey', 'NearestTimestamp', 'ZipByOrder', 'LatestValue', 'LatestBefore', 'WindowJoin', 'AnyInput', 'BarrierAll', 'CustomMatcher'].map(x => `<option ${g.matcher.startsWith(x) ? 'selected' : ''}>${x}</option>`).join('')}</select></label>
        <label class="field"><span class="lbl">${key ? 'Key 字段' : '时间戳字段'}</span><input class="inp mono" value="${key ? 'frame_id' : 'event_time'}" ${dis}></label>
        ${tol ? `<label class="field"><span class="lbl">容差</span><span class="unit"><input class="inp num" value="5" ${dis}><span>ms</span></span></label><label class="field"><span class="lbl">主触发端口</span><select class="inp" ${dis}><option>${g.ports[0][0]}</option></select></label>` : ''}
        <label class="field"><span class="lbl">超时</span><span class="unit"><input class="inp num" value="${tol ? 40 : 100}" ${dis}><span>ms</span></span></label>
        <label class="field"><span class="lbl">最大乱序</span><span class="unit"><input class="inp num" value="${tol ? 8 : 4}" ${dis}><span>pkt</span></span></label>
        <label class="field"><span class="lbl">缺失策略</span><select class="inp" ${dis}>${['Wait', 'DropIncomplete', 'EmitPartial', 'UseDefault', 'FailRun'].map(x => `<option ${x === (tol ? 'EmitPartial' : 'DropIncomplete') ? 'selected' : ''}>${x}</option>`).join('')}</select></label>
        <label class="field"><span class="lbl">迟到策略</span><select class="inp" ${dis}>${['Drop', 'SideOutput', 'ReopenWindow', 'Fail'].map(x => `<option ${x === 'SideOutput' && tol ? 'selected' : ''}>${x}</option>`).join('')}</select></label>
        <label class="field"><span class="lbl">缓存上限</span><span class="unit"><input class="inp num" value="${g.name === 'raw' ? '' : 64}" placeholder="继承 512" ${dis}><span>MiB</span></span></label>
        <label class="field"><span class="lbl">Epoch 规则</span><select class="inp" ${dis}><option ${g.ports.some(p => p[2] === 'side') ? '' : 'selected'}>同一 Epoch</option><option ${g.ports.some(p => p[2] === 'side') ? 'selected' : ''}>Side 跨 Epoch</option></select></label>
        <label class="chk full"><input type="checkbox" ${g.ports.some(p => p[2] === 'side') ? 'checked' : ''} ${dis}>Packet 可参与多次匹配</label>
      </div>
      ${g.name === 'raw' ? `<div class="warnline"><span class="ico-warn">${I.warn}</span><span>未设置缓存字节上限，将继承 Graph 上限 512 MiB（W-MATCH-007）。</span></div>` : ''}
    </div>`;
  }).join('') + `<p class="muted" style="font-size:11.5px;line-height:1.7">可选 Matcher 与范围由节点类型声明；缓存上限服从 Node / Graph / Engine 三级资源上限。</p>`;
}
function deployTab(n) {
  const host = n.host ? (n.host.startsWith('remote:') ? `远程服务 ${n.host.slice(7)}` : `进程插件宿主 ${n.host}`) : '主进程 · 本地类/动态库';
  const trust = n.host ? (n.host.startsWith('remote:') ? '隔离 · 远程' : '隔离 · 进程') : '高信任 · 进程内';
  return `<dl class="kv"><dt>实现形态</dt><dd>${host}</dd><dt>信任级别</dt><dd>${trust}</dd><dt>插件签名</dt><dd><span class="ico-good" style="display:inline-flex;width:13px;vertical-align:-2px">${I.ok}</span> 已签名 · 允许列表</dd><dt>Memory Domain</dt><dd>${n.mem || 'CPU'}</dd>
    <dt>并发声明</dt><dd>${n.id === 'local_mapper' ? 'Serial（单线程瓶颈）' : n.id === 'icp_register' ? 'Keyed(stream_key)' : 'Reentrant'}</dd><dt>状态</dt><dd>${n.id.includes('mapper') ? '可检查点 · 412 MiB' : n.id === 'icp_register' ? 'Run 内 · 38 MiB' : '无状态'}</dd></dl>
    <div class="blk sub"><span class="lbl">Execution Domain</span><select class="inp" ${can('config') ? '' : 'disabled'}>${Object.keys(DOMAINS).map(d => `<option ${d === n.domain ? 'selected' : ''}>${d}</option>`).join('')}</select>
    <p class="muted" style="font-size:11.5px;line-height:1.7">图中只引用抽象 Domain；具体 CPU 在 Deployment Profile 中解析。</p></div>
    <div class="blk"><span class="lbl">插件版本</span><select class="inp">${[n.ver, '5.1.4'].filter(Boolean).map(v => `<option>${v}</option>`).join('')}</select></div>`;
}
function runTab(n) {
  const m = NM[n.id] || ['Ready', 0, 0, 0, 0, 0, 0];
  const ops = OPS[n.id] || [];
  return `<div class="blk"><div class="h"><h3>执行时延</h3><span class="grow"></span><span class="muted" style="font-size:11px">近 60 s · 1 s 聚合</span></div>
      <div class="lgd"><span><i style="background:var(--c1)"></i>p50</span><span><i style="background:var(--c2)"></i>p95</span><span><i style="background:var(--c3)"></i>p99</span><span><i style="background:var(--serious);height:0;border-top:1.5px dashed var(--serious)"></i>帧预算 33.3 ms</span></div>
      <div class="chart" data-chart="lat" data-node="${n.id}"></div></div>
    <div class="mstats"><div><b>${fmt(m[4])}/s</b><span>输入</span></div><div><b>${fmt(m[5])}/s</b><span>输出</span></div><div><b>${m[6]}</b><span>错误 · 1 min</span></div><div><b>${n.id === 'icp_register' ? 2 : 1}</b><span>并发</span></div><div><b>${n.id === 'icp_register' ? 0 : 0}</b><span>超时</span></div><div><b>${n.id.includes('mapper') ? '412 MiB' : '38 MiB'}</b><span>状态大小</span></div></div>
    <div class="blk sub"><h3>Operation</h3><div style="display:flex;gap:6px;flex-wrap:wrap">${ops.length ? ops.map(o => `<button class="btn sm" data-a="op" data-v="${esc(o)}" ${gate('operate')}>${o}</button>`).join('') : '<span class="muted">此节点未声明 Operation</span>'}</div></div>
    <div class="blk sub"><h3>资源</h3>
      <div class="mrow"><span>CPU · ${n.domain}</span><span class="num">${n.id === 'icp_register' ? '83.6' : '41.2'}%</span><div class="meter ${n.id === 'icp_register' ? 'warn' : ''}"><i style="width:${n.id === 'icp_register' ? 83.6 : 41.2}%"></i></div></div>
      <div class="mrow"><span>Pool 内存</span><span class="num">212 / 512 MiB</span><div class="meter"><i style="width:41%"></i></div></div>
      <dl class="kv"><dt>Payload 拷贝</dt><dd class="num">0 B/s</dd><dt>COW 写租约</dt><dd class="num">0.4/s</dd><dt>线程保证范围</dt><dd>${n.id === 'feature_extract' ? '仅入口线程（node-managed CUDA 流）' : '引擎 Thread Service · 继承 Domain'}</dd></dl></div>
    <div class="blk sub"><h3>日志</h3><div class="log">${nodeLog(n)}</div></div>
    <div class="blk sub"><h3>Trace 样本</h3><div class="log">trace 7f3a…c1  frame 18840   总计 41.8 ms
├ cam_left           0.8 ms
├ stereo_rectify     4.1 ms
├ ⇄ shm vision-host  0.2 ms
├ feature_extract   20.9 ms
└ icp_register      15.8 ms  ✕ E-ICP-004${n.id === 'icp_register' ? '' : `\n（经过 ${n.id} 的采样 Trace 见 Trace 视图）`}</div></div>`;
}
function nodeLog(n) {
  const L = {
    icp_register: ['14:38:51.204 <span class="w">WARN</span>  fitness 0.58 &lt; 0.62 frame=18831 epoch=13', '14:38:52.309 <span class="e">ERROR</span> E-ICP-004 diverged frame=18840 trace=7f3a…c1', '14:38:52.340 INFO  fallback to imu pose frame=18840'],
    local_mapper: ['14:38:49.017 INFO  keyframe accepted frame=18806 kf=611', '14:38:51.871 INFO  keyframe accepted frame=18836 kf=612', '14:38:58.402 <span class="w">WARN</span>  keyframe output blocked 4.2 s (e13 full)'],
    dense_fusion: ['14:38:54.660 <span class="w">WARN</span>  remote queue 16/16, RTT 2.8 ms', '14:38:57.118 INFO  integrated kf=609 in 247 ms', '14:38:58.390 <span class="w">WARN</span>  backpressure upstream local_mapper.keyframe'],
  };
  return (L[n.id] || [`14:38:50.112 INFO  ${n.id} healthy · epoch=13`, `14:38:55.430 INFO  ${n.id} stats flushed · 1 s window`]).join('\n');
}
function edgeInspector(e) {
  if (!e) return graphSummary();
  const m = EM[e.id];
  const live = S.mode === 'monitor' && m;
  const kind = { inproc: '进程内', shm: '共享内存', ipc: 'IPC', net: '网络', bind: 'Phase Binding' }[e.b];
  return `<header><div class="lbl">Edge</div><h2 class="mono" style="font-size:13px;margin-top:6px">${e.id}</h2><div class="muted mono" style="margin-top:2px;font-size:11px">${e.from} → ${e.to}</div></header>
  <div class="ibody">
    <dl class="kv"><dt>边界</dt><dd>${kind}</dd><dt>Payload</dt><dd>${e.b === 'inproc' ? 'BufferHandle 共享 · 零拷贝' : e.b === 'shm' ? '共享内存句柄 · 零拷贝' : e.b === 'net' ? `序列化 + ${e.ser} 压缩 · 每帧 1 次复制` : '绑定句柄'}</dd>${e.conv ? `<dt>Memory Domain</dt><dd>${e.conv} · 每帧 9.6 MiB</dd>` : ''}${e.b === 'net' ? '<dt>传输</dt><dd>TLS 1.3 · mTLS</dd><dt>带宽预算</dt><dd class="num">186 MB/s</dd>' : ''}</dl>
    ${e.b !== 'bind' ? `<div class="fields">
      <label class="field"><span class="lbl">容量</span><span class="unit"><input class="inp num" value="${e.q[0]}" ${can('config') ? '' : 'disabled'}><span>pkt</span></span></label>
      <label class="field"><span class="lbl">字节上限</span><span class="unit"><input class="inp num" value="${e.q[0] * 10}" ${can('config') ? '' : 'disabled'}><span>MiB</span></span></label>
      <label class="field full"><span class="lbl">队列满策略</span><select class="inp" ${can('config') ? '' : 'disabled'}>${['Block', 'DropOldest', 'DropNewest', 'LatestOnly', 'Sample', 'Coalesce', 'SpillToDisk', 'Fail'].map(x => `<option ${x === e.q[1] ? 'selected' : ''}>${x}</option>`).join('')}</select></label>
    </div>` : ''}
    ${live ? `<div class="blk sub"><h3>运行指标</h3>
      <div class="mrow"><span>队列深度</span><span class="num">${fmt(m[2], 0)} / ${e.q[0]}</span><div class="meter ${m[2] >= e.q[0] ? 'warn' : ''}"><i style="width:${Math.min(100, m[2] / e.q[0] * 100)}%"></i></div></div>
      <dl class="kv"><dt>吞吐</dt><dd class="num">${fmt(m[0])}/s</dd><dt>带宽</dt><dd class="num">${fmtMiB(m[1])}</dd><dt>丢弃</dt><dd class="num">${fmt(m[3])}/s</dd><dt>背压持续</dt><dd class="num">${fmt(m[4])} s</dd>${e.b === 'net' ? '<dt>RTT</dt><dd class="num">2.8 ms</dd><dt>在途字节</dt><dd class="num">48.6 MiB</dd><dt>重连</dt><dd class="num">0</dd>' : ''}</dl>
      ${m[4] ? `<div class="warnline"><span class="ico-warn">${I.warn}</span><span>dense_fusion 处理速度 3.7/s 低于关键帧产出 4.1/s，队列已满，背压正传播到 local_mapper.keyframe。</span></div>` : ''}</div>` : ''}
  </div>`;
}
let txId = 0;
function txBar() {
  return `<div class="txbar" role="region" aria-label="配置事务">
    <span><b>配置事务草稿</b> · ${S.tx.length} 项变更</span>
    <span class="muted mono">${S.tx.map(t => `${t.node}.${t.k}=${t.v}`).join('  ')}</span>
    <span class="muted">expected Epoch <span class="mono">${S.epoch}</span></span>
    <select class="inp" style="height:26px" data-a="txat" aria-label="生效边界">${['Immediate', 'NextPacket', 'NextFrameBarrier', 'NextWatermark', 'NamedBarrier', 'Timestamp'].map(x => `<option ${x === S.txAt ? 'selected' : ''}>${x}</option>`).join('')}</select>
    <button class="btn sm ghost" data-a="txabort">放弃</button>
    <button class="btn sm primary" data-a="txcommit" ${gate('config')}>校验并提交</button>
  </div>`;
}

/* ---------- drawer (issues / compile report / events) ---------- */
function drawer() {
  const iss = issues();
  const tabs = S.mode === 'monitor' ? [['events', '事件'], ['issues', '校验']] : [['issues', '校验'], ['report', '编译报告']];
  if (!tabs.some(t => t[0] === S.drawer)) S.drawer = tabs[0][0];
  let body = '';
  if (S.drawer === 'issues') body = `<table class="t"><thead><tr><th style="width:28px"></th><th>代码</th><th>说明</th><th>位置</th><th></th></tr></thead><tbody>${iss.map(i => `<tr><td>${sevIcon(i.sev)}</td><td class="mono">${i.code}</td><td>${esc(i.msg)}</td><td class="muted">${esc(i.where)}</td><td class="r">${i.fix ? `<a class="btn sm" href="#/runplan">去修复</a>` : ''}</td></tr>`).join('')}</tbody></table>`;
  else if (S.drawer === 'report') body = `<table class="t"><thead><tr><th>检查项</th><th>结果</th><th class="r">数值</th></tr></thead><tbody>
    <tr><td>执行边界</td><td>3 个进程：engine · vision-host · gpu-rack-02</td><td class="r num">2 跨界</td></tr>
    <tr><td>潜在复制</td><td>e13 / e15 序列化各 1 次/帧；e6 CPU→CUDA 上传</td><td class="r num">15.2 MiB/帧</td></tr>
    <tr><td>Memory Domain 转换</td><td>e6 CPU→CUDA · e8 CUDA→CPU</td><td class="r num">2</td></tr>
    <tr><td>队列预算</td><td>全部 Edge 有界 · Matcher 缓存计入</td><td class="r num">1.82 / 4.00 GiB</td></tr>
    <tr><td>单线程瓶颈</td><td>local_mapper 声明 Serial 并发</td><td class="r num">p95 12.1 ms</td></tr>
    <tr><td>CPU 冲突</td><td>capture_realtime 请求 CPU 10 不可用</td><td class="r num">1 降级</td></tr>
    <tr><td>远程带宽</td><td>e13 + e15，峰值超出 Profile 预算</td><td class="r num">212 / 186 MB/s</td></tr>
    <tr><td>不可热更新项</td><td>icp_register.device · cam_*.trigger_mode · dense_fusion.endpoint</td><td class="r num">4</td></tr></tbody></table>`;
  else body = `<table class="t"><thead><tr><th>时间</th><th>类型</th><th>事件</th><th>来源</th></tr></thead><tbody>
    <tr><td class="mono">14:38:58</td><td><span class="ico-warn" style="display:inline-flex;width:14px">${I.warn}</span> 背压</td><td>e13 背压持续 4.2 s，队列 16/16</td><td class="mono">dense_fusion</td></tr>
    <tr><td class="mono">14:38:52</td><td><span class="ico-crit" style="display:inline-flex;width:14px">${I.crit}</span> 错误</td><td>E-ICP-004 配准发散，已回退 IMU 位姿</td><td class="mono">icp_register</td></tr>
    <tr><td class="mono">14:37:41</td><td>配置</td><td>Epoch 12 → 13 · fitness_threshold 0.60 → 0.62 · NextFrameBarrier B120</td><td>Lars Eriksson</td></tr>
    <tr><td class="mono">14:36:02</td><td>Operation</td><td>强制关键帧 · 成功</td><td>Nia Okafor</td></tr>
    <tr><td class="mono">14:33:15</td><td><span class="ico-warn" style="display:inline-flex;width:14px">${I.warn}</span> CPU 降级</td><td>capture_realtime Restrict → Prefer（CPU 10 不可用）</td><td class="mono">engine</td></tr>
    <tr><td class="mono">14:32:25</td><td>阶段</td><td>Prepare 成功 18.4 s → Main 启动</td><td class="mono">engine</td></tr></tbody></table>`;
  return `<div class="drawer ${S.drawerOpen ? '' : 'closed'}"><div class="dbar" role="tablist">${tabs.map(([id, l]) => `<button class="tab" role="tab" aria-selected="${S.drawer === id}" data-a="drawer" data-v="${id}">${l}${id === 'issues' ? ` <span class="cnt ${iss.some(i => i.sev === 'crit') ? 'crit' : 'warn'}">${iss.length}</span>` : ''}</button>`).join('')}<span class="grow"></span><button class="btn sm ghost" data-a="drawertoggle" aria-expanded="${S.drawerOpen}">${S.drawerOpen ? '收起' : '展开'}</button></div><div class="dbody">${body}</div></div>`;
}

/* ---------- record / replay / debug panels ---------- */
const LEVELS = ['Header only', 'Header + Metadata', '完整 Payload', 'Artifact Manifest'];
const LEVEL_SHORT = { 'Header only': 'H', 'Header + Metadata': 'H+M', '完整 Payload': 'FULL', 'Artifact Manifest': 'MANIFEST' };
function recordPanel() {
  const g = GRAPHS.main;
  const rate = [...S.rec].reduce((s, id) => { const m = EM[id]; if (!m) return s; const lv = S.recLevel[id] || 'Header + Metadata'; return s + (lv === '完整 Payload' ? m[1] * 0.62 : lv === 'Header only' ? 0.02 : 0.08); }, 0);
  const budget = 120;
  const dis = can('config') ? '' : 'disabled';
  return `<header><div class="lbl">录制策略</div><h2 style="margin-top:4px">现场异常录制</h2></header><div class="ibody">
    <div class="blk"><div class="h"><h3>录制点</h3><span class="grow"></span><span class="cnt">${S.rec.size}</span></div>
      ${S.rec.size ? [...S.rec].map(id => { const e = g.edges.find(x => x.id === id); return `<div style="display:grid;grid-template-columns:minmax(0,1fr) 150px;gap:8px;align-items:center"><span style="min-width:0"><span class="mono" style="font-weight:600">${id}</span><br><span class="mono muted" style="font-size:10.5px">${e.from.split('.')[0]} → ${e.to.split('.')[0]}</span></span><select class="inp" style="height:26px" data-a="reclevel" data-v="${id}" ${dis}>${LEVELS.map(l => `<option ${l === (S.recLevel[id] || 'Header + Metadata') ? 'selected' : ''}>${l}</option>`).join('')}</select></div>`; }).join('') : '<p class="muted">在画布上点击边中点的圆点添加录制点。</p>'}
      <label class="chk"><input type="checkbox" checked ${dis}>同时录制 Config / Operation / Event / Log 时间线</label>
      <label class="chk"><input type="checkbox" ${dis}>录制整个 Main 阶段的全部端口</label></div>
    <div class="blk sub"><h3>触发与过滤</h3><div class="fields">
      <label class="field"><span class="lbl">设备</span><select class="inp" ${dis}><option>全部</option><option>cam_left</option><option>cam_right</option></select></label>
      <label class="field"><span class="lbl">采样率</span><span class="unit"><input class="inp num" value="1" ${dis}><span>/1</span></span></label>
      <label class="field full"><span class="lbl">触发表达式</span><input class="inp mono" value="error.code == 'E-ICP-004' || fitness &lt; 0.55" ${dis}></label>
      <label class="field"><span class="lbl">异常前保留</span><span class="unit"><input class="inp num" value="30" ${dis}><span>s</span></span></label>
      <label class="field"><span class="lbl">异常后保留</span><span class="unit"><input class="inp num" value="10" ${dis}><span>s</span></span></label></div></div>
    <div class="blk sub"><h3>资源与安全</h3><div class="fields">
      <label class="field"><span class="lbl">容量</span><span class="unit"><input class="inp num" value="64" ${dis}><span>GiB</span></span></label>
      <label class="field"><span class="lbl">写入带宽</span><span class="unit"><input class="inp num" value="${budget}" ${dis}><span>MiB/s</span></span></label>
      <label class="field"><span class="lbl">压缩</span><select class="inp" ${dis}><option>zstd-3</option><option>lz4</option><option>无</option></select></label>
      <label class="field"><span class="lbl">保留期</span><span class="unit"><input class="inp num" value="14" ${dis}><span>天</span></span></label>
      <label class="field"><span class="lbl">加密</span><select class="inp" ${dis}><option>AES-256 · secret://vault/rec</option><option>不加密</option></select></label>
      <label class="field"><span class="lbl">磁盘不足</span><select class="inp" ${dis}><option>降级为 Header only</option><option>停止录制</option><option>覆盖最旧</option></select></label></div>
      <div class="mrow"><span>预计写入 · 独立 recorder_io Domain</span><span class="num">${fmt(rate)} / ${budget} MiB/s</span><div class="meter ${rate > budget ? 'crit' : rate > budget * 0.8 ? 'warn' : ''}"><i style="width:${Math.min(100, rate / budget * 100)}%"></i></div></div>
      ${rate > budget ? `<div class="warnline"><span class="ico-crit">${I.crit}</span><span>超过写入预算。录制使用独立有界队列，不会阻塞实时主路，但写盘跟不上时将按“降级为 Header only”处理。</span></div>` : ''}</div>
    <div style="display:flex;gap:8px">${S.recOn ? `<button class="btn danger" data-a="recstop" ${gate('operate')}>${I.stop}停止录制</button>` : `<button class="btn primary" data-a="recstart" ${gate('operate')}>${I.rec}开始录制</button>`}<button class="btn" ${gate('config')}>保存为策略</button></div>
  </div>`;
}
function replayPanel() {
  return `<header><div class="lbl">回放</div><h2 class="mono" style="font-size:13px;margin-top:6px">rec-0412-a</h2><div class="muted" style="margin-top:2px">line3-ipc · 2026-10-07 21:14 · 异常前 30 s + 后 10 s</div></header><div class="ibody">
    <dl class="kv"><dt>录制版本</dt><dd class="mono">scan_main r17</dd><dt>Config Epoch</dt><dd class="mono">41 → 42</dd><dt>插件</dt><dd class="mono">icp_register@5.1.4</dd><dt>时钟映射</dt><dd>PTP · 已保存</dd><dt>大小</dt><dd class="num">5.82 GiB · zstd</dd><dt>加密</dt><dd>AES-256</dd></dl>
    <div class="blk sub"><h3>注入点</h3><select class="inp"><option>Source（cam_left / cam_right / imu_0）</option><option>stereo_rectify.rect → feature_extract.pair</option><option>icp_register.features</option></select>
      <p class="muted" style="font-size:11.5px;line-height:1.7">可从 Source 或任一类型兼容的输入端口开始回放。</p></div>
    <div class="blk sub"><div class="h"><h3>版本对比</h3><span class="grow"></span><label class="chk"><input type="checkbox" data-a="cmp" ${S.rp.compare ? 'checked' : ''}>同时运行</label></div>
      ${S.rp.compare ? `<table class="t"><thead><tr><th></th><th class="r">r17</th><th class="r">r18 草稿</th><th class="r">变化</th></tr></thead><tbody>
        <tr><td>输出 Hash 一致</td><td class="r num">—</td><td class="r num">1,129/1,204</td><td class="r num">93.8%</td></tr>
        <tr><td>点云距离 RMS</td><td class="r num">—</td><td class="r num">0.041 mm</td><td class="r num">—</td></tr>
        <tr><td>icp p95</td><td class="r num">31.9 ms</td><td class="r num">27.8 ms</td><td class="r num ico-good">−12.9%</td></tr>
        <tr><td>E-ICP-004 次数</td><td class="r num">7</td><td class="r num">1</td><td class="r num ico-good">−6</td></tr>
        <tr><td>峰值内存</td><td class="r num">2.31 GiB</td><td class="r num">2.12 GiB</td><td class="r num ico-good">−8.2%</td></tr>
        <tr><td>Payload 拷贝</td><td class="r num">186 MiB</td><td class="r num">0 B</td><td class="r num ico-good">−186 MiB</td></tr></tbody></table>
        <button class="btn sm" style="justify-self:start">${I.down}导出对比报告</button>` : '<p class="muted">勾选后同一录制会在 r17 与 r18 上同时回放。</p>'}</div>
  </div>`;
}
function debugPanel() {
  const ro = isProd() || !can('debug');
  const dis = ro ? `disabled data-tip="${isProd() ? '生产 Deployment 中调试器只读' : '需要「调试」权限'}"` : '';
  return `<header><div class="lbl">调试器</div><div style="display:flex;align-items:center;gap:8px;margin-top:6px"><h2 class="mono" style="font-size:13px">${S.paused && !ro ? `暂停于 ${S.paused}` : '运行中'}</h2><span class="grow" style="flex:1"></span>${S.taint ? '<span class="pill st-warn"><i class="dot"></i>debug-tainted</span>' : ''}</div></header><div class="ibody">
    <div class="blk"><span class="lbl">单步</span><div style="display:flex;gap:6px;flex-wrap:wrap">
      <button class="btn sm" data-a="step" ${dis}>${I.stepf}单 Packet</button><button class="btn sm" data-a="step" ${dis}>单 MatchBundle</button><button class="btn sm" data-a="step" ${dis}>单节点</button><button class="btn sm" data-a="step" ${dis}>单阶段</button><button class="btn sm primary" data-a="continue" ${dis}>${I.play}继续</button></div></div>
    <div class="blk sub"><div class="h"><h3>断点</h3><span class="grow"></span><span class="cnt">${S.bps.size}</span></div>
      ${[...S.bps].map(b => `<div style="display:flex;align-items:center;gap:8px;font-size:12px"><span class="dot crit"></span><span class="mono">${b}</span><span class="muted">${b.startsWith('e') ? 'Edge · Packet ID' : b === 'icp_register' ? '节点前 · 条件 fitness &lt; 0.55' : '节点前'}</span></div>`).join('') || '<p class="muted">点击画布上节点左侧或边中点的圆点添加断点。</p>'}</div>
    <div class="blk sub"><h3>Packet #18842</h3>
      <dl class="kv"><dt>frame_id</dt><dd class="mono">18842</dd><dt>stream_key</dt><dd class="mono">turntable/A</dd><dt>event_time</dt><dd class="mono">14:38:58.412 331</dd><dt>Config Epoch</dt><dd class="mono">13</dd><dt>trace</dt><dd class="mono">9b0e…44</dd><dt>Payload</dt><dd>FeatureSet · 2,318 点 · 182 KiB</dd></dl>
      <span class="lbl">MatchBundle 候选 · frame_pose · NearestTimestamp ±5 ms</span>
      <table class="t"><thead><tr><th>端口</th><th class="r">Δt</th><th>结果</th></tr></thead><tbody>
        <tr><td class="mono">features</td><td class="r num">0.0 ms</td><td>主触发</td></tr>
        <tr><td class="mono">imu_pose #73112</td><td class="r num">−1.2 ms</td><td><span class="ico-good">选中</span></td></tr>
        <tr><td class="mono">imu_pose #73113</td><td class="r num">+3.8 ms</td><td class="muted">保留</td></tr>
        <tr><td class="mono">imu_pose #73109</td><td class="r num">−6.1 ms</td><td class="muted">超出容差</td></tr></tbody></table>
      <div style="height:88px;border-radius:var(--r2);background:var(--s2);display:grid;place-items:center;color:var(--ink-3);font-size:11.5px;border:1px dashed var(--line-2)">Payload 预览占位 · 采样缩略图（接入 Viewer 后替换）</div>
      <div style="display:flex;gap:6px;flex-wrap:wrap"><button class="btn sm" data-a="taint" ${dis}>丢弃</button><button class="btn sm" data-a="taint" ${dis}>替换</button><button class="btn sm" data-a="taint" ${dis}>复制</button><button class="btn sm" data-a="taint" ${dis}>注入</button></div>
      <p class="muted" style="font-size:11.5px;line-height:1.7">修改 Packet 会把本次 Run 标记为调试污染。</p></div>
    <div class="blk sub"><button class="btn" style="justify-self:start">${I.pkg}生成最小复现包</button><p class="muted" style="font-size:11.5px;line-height:1.7">包含问题 Packet、相关配置、上游 3 帧数据与 Node Test Harness 用例。</p></div>
  </div>`;
}

/* ---------- timeline ---------- */
const TL = { T: 430, phases: [['Prepare', 0, 18.4], ['Main', 18.4, 430]], errors: [212.4, 377.2], barriers: [[120, 'B119 检查点'], [260.4, 'B120 配置'], [377.9, 'B121 Flush']], epochs: [[18.4, 'E12'], [260.4, 'E13']], ops: [[150.2, '强制关键帧'], [301.7, '导出位姿图快照']] };
function timelineCtl() {
  return `<div class="ctl">
    <button class="btn sm icon" data-a="rpstep" data-v="-1" aria-label="上一帧">${I.stepb}</button>
    <button class="btn sm icon primary" data-a="rpplay" aria-label="${S.rp.playing ? '暂停' : '播放'}">${S.rp.playing ? I.pause : I.play}</button>
    <button class="btn sm icon" data-a="rpstep" data-v="1" aria-label="下一帧">${I.stepf}</button>
    <span class="mono" data-live="rpt" style="min-width:150px">${fmtT(S.rp.t)} · frame ${Math.round(S.rp.t * 30)}</span>
    <div class="seg">${['0.25×', '1×', '4×', '最快'].map(s => `<button aria-pressed="${S.rp.speed === s}" data-a="rpspeed" data-v="${s}">${s}</button>`).join('')}</div>
    <select class="inp" style="width:auto;height:26px" data-a="rptmode" aria-label="时间模式">${['保留原 Event Time', '重映射到当前时间', '虚拟时钟', '确定性单步'].map(x => `<option ${x === S.rp.tmode ? 'selected' : ''}>${x}</option>`).join('')}</select>
    <label class="chk"><input type="checkbox" data-a="rploop" ${S.rp.loop ? 'checked' : ''}>循环区间 347–387 s</label>
    <span class="grow"></span>
    <label class="chk muted">Seek 到 Frame ID <input class="inp num" style="width:80px;height:26px" value="${Math.round(S.rp.t * 30)}" data-a="rpseek" aria-label="Frame ID"></label>
  </div>`;
}
const fmtT = t => { const m = Math.floor(t / 60), s = t - m * 60; return `${String(m).padStart(2, '0')}:${s.toFixed(1).padStart(4, '0')}`; };
function mountTimeline(el, opts = {}) {
  if (!el) return;
  const W = Math.max(320, el.clientWidth), lw = 92, H = 150;
  const x = t => lw + (t / TL.T) * (W - lw - 8);
  const rows = [['阶段', 14], ['Packet', 44], ['错误', 74], ['Barrier', 94], ['Config Epoch', 114], ['Operation', 136]];
  let s = `<svg viewBox="0 0 ${W} ${H}" height="${H}" role="img" aria-label="运行时间线">`;
  rows.forEach(([l, y]) => { s += `<text class="trk" x="0" y="${y + 4}">${l}</text><line class="grid" x1="${lw}" x2="${W}" y1="${y + 10}" y2="${y + 10}"/>`; });
  for (let t = 0; t <= TL.T; t += 60) s += `<text x="${x(t)}" y="${H - 1}" text-anchor="middle">${fmtT(t).slice(0, 5)}</text>`;
  TL.phases.forEach(([n, a, b]) => { s += `<rect class="ph" x="${x(a)}" y="4" width="${x(b) - x(a) - 2}" height="18" rx="3"/><text class="ph-t" x="${x(a) + 6}" y="17">${n}</text>`; });
  // ring window around last error
  s += `<rect class="win" x="${x(347.2)}" y="28" width="${x(387.2) - x(347.2)}" height="${H - 42}" rx="2" data-tip="环形预录窗口：异常前 30 s + 后 10 s"/>`;
  const r = rng(7); const bins = 140; const bw = (W - lw - 8) / bins;
  for (let i = 0; i < bins; i++) {
    const t = i / bins * TL.T; if (t < 18.4) continue;
    const v = 0.55 + 0.25 * Math.sin(i / 9) + r() * 0.2 - (Math.abs(t - 377) < 4 ? 0.4 : 0);
    const h = Math.max(1, v * 26);
    s += `<rect class="pk" x="${lw + i * bw}" y="${54 - h}" width="${Math.max(1, bw - 2)}" height="${h}" rx="1" data-tip="${fmtT(t)} · ${Math.round(2900 + v * 380).toLocaleString()} packets/s"/>`;
  }
  TL.errors.forEach(t => { s += `<path class="err" d="M${x(t)} ${68}l5 9h-10z" data-tip="${fmtT(t)} · E-ICP-004 配准发散"/>`; });
  TL.barriers.forEach(([t, l]) => { s += `<line class="bar-line" x1="${x(t)}" x2="${x(t)}" y1="28" y2="${H - 12}"/><text x="${x(t) + 3}" y="98">${l.split(' ')[0]}</text><rect x="${x(t) - 4}" y="84" width="8" height="18" fill="transparent" data-tip="${l} · ${fmtT(t)}"/>`; });
  TL.epochs.forEach(([t, l], i) => { const e = TL.epochs[i + 1] ? TL.epochs[i + 1][0] : TL.T; s += `<rect class="epo" x="${x(t)}" y="108" width="${x(e) - x(t) - 2}" height="14" rx="2" data-tip="${l} 自 ${fmtT(t)}"/><text class="ep-t" x="${x(t) + 5}" y="118">${l}</text>`; });
  TL.ops.forEach(([t, l]) => { s += `<path class="op" d="M${x(t)} 131l5 5-5 5-5-5z" data-tip="${fmtT(t)} · Operation：${l}"/>`; });
  const ph = opts.static ? TL.T : S.rp.t;
  s += `<line class="head" id="tl-head" x1="${x(ph)}" x2="${x(ph)}" y1="0" y2="${H - 10}"/>`;
  s += '</svg>';
  el.innerHTML = s; el._x = x; el._lw = lw; el._W = W;
}

/* ---------- line chart (latency) ---------- */
function mountCharts() {
  $$('[data-chart="lat"]').forEach(el => {
    const nid = el.dataset.node; const m = NM[nid] || ['', 1, 2, 3];
    const W = Math.max(240, el.clientWidth), H = 120, pl = 30, pr = 30, pt = 8, pb = 18;
    const r = rng(nid.length * 31);
    const ser = [[m[1], 'var(--c1)', 'p50'], [m[2], 'var(--c2)', 'p95'], [m[3], 'var(--c3)', 'p99']].map(([base, c, l]) => ({ c, l, v: Array.from({ length: 60 }, (_, i) => base * (0.88 + r() * 0.2 + (i > 48 && i < 52 ? 0.12 : 0))) }));
    const max = Math.max(36, ...ser.flatMap(s => s.v)) * 1.08;
    const x = i => pl + i / 59 * (W - pl - pr), y = v => pt + (1 - v / max) * (H - pt - pb);
    let s = `<svg viewBox="0 0 ${W} ${H}" height="${H}">`;
    [0, 0.5, 1].forEach(f => { const v = max * f; s += `<line class="ax" x1="${pl}" x2="${W - pr}" y1="${y(v)}" y2="${y(v)}"/><text x="${pl - 4}" y="${y(v) + 3}" text-anchor="end">${fmt(v, 0)}</text>`; });
    s += `<text x="${pl}" y="${H - 3}">−60 s</text><text x="${W - pr}" y="${H - 3}" text-anchor="end">现在</text>`;
    if (max > 33.3) s += `<line class="budget" x1="${pl}" x2="${W - pr}" y1="${y(33.3)}" y2="${y(33.3)}"/>`;
    ser.forEach(sr => { s += `<path d="${sr.v.map((v, i) => `${i ? 'L' : 'M'}${x(i).toFixed(1)} ${y(v).toFixed(1)}`).join('')}" fill="none" stroke="${sr.c}" stroke-width="2" stroke-linejoin="round"/>`; s += `<text class="lab" x="${W - pr + 4}" y="${y(sr.v[59]) + 3}">${sr.l}</text>`; });
    s += `<line class="xh" id="xh-${nid}" x1="0" x2="0" y1="${pt}" y2="${H - pb}" style="display:none"/><rect x="${pl}" y="0" width="${W - pl - pr}" height="${H}" fill="transparent" data-lat="${nid}"/></svg>`;
    el.innerHTML = s; el._ser = ser; el._x = x; el._pl = pl; el._w = W - pl - pr;
  });
  $$('[data-chart="util"]').forEach(el => {
    const W = Math.max(200, el.clientWidth), H = 44; const r = rng(3);
    const v = Array.from({ length: 60 }, (_, i) => 62 + Math.sin(i / 6) * 6 + r() * 8);
    const x = i => i / 59 * (W - 36), y = u => 4 + (1 - u / 100) * (H - 8);
    el.innerHTML = `<svg viewBox="0 0 ${W} ${H}" height="${H}"><line class="ax" x1="0" x2="${W - 36}" y1="${y(100)}" y2="${y(100)}"/><path d="${v.map((u, i) => `${i ? 'L' : 'M'}${x(i).toFixed(1)} ${y(u).toFixed(1)}`).join('')}" fill="none" stroke="var(--c1)" stroke-width="2"/><text class="lab" x="${W - 32}" y="${y(v[59]) + 3}">${fmt(v[59])}%</text></svg>`;
  });
}

/* ---------- run plan view ---------- */
function runPlanView() {
  const ph = PHASES.find(p => p.id === S.rpSel);
  const phaseCard = p => `<button class="phase ${S.rpSel === p.id ? 'sel' : ''}" data-a="rpsel" data-v="${p.id}">
    <div class="ph-h"><span class="ph-name">${p.name}</span><span class="grow"></span><span class="mono muted" style="font-size:11px">${GRAPHS[p.id].rev.split(' · ')[0]}</span></div>
    <dl class="kv"><dt>模式</dt><dd>${p.mode}</dd><dt>超时</dt><dd>${p.timeout}</dd><dt>重试</dt><dd>${p.retry}</dd><dt>失败转移</dt><dd>${p.onFail}</dd></dl>
    <div style="display:flex;gap:6px;flex-wrap:wrap">${p.domains.map(d => `<span class="dom"><i style="background:${DOMAINS[d].c}"></i>${d}</span>`).join('')}</div>
    ${p.async ? '<span class="chip" style="justify-self:start">异步 Finalize · Main 后释放采集设备</span>' : ''}
  </button>`;
  const bindRows = BINDINGS.map((b, i) => {
    const out = b.fixable && S.bindFix ? 'PoseGraph@3' : b.out;
    const ok = out === b.inp;
    return `<tr><td class="num muted">${i + 1}</td><td><div class="mono">${b.from}</div><div class="mono muted" style="font-size:11px">→ ${b.to}</div></td><td style="white-space:nowrap">${b.kind}</td>
      <td style="white-space:nowrap">${b.fixable ? `<select class="inp mono" style="height:26px;width:auto" data-a="bindtype" aria-label="导出类型" ${gate('config')}><option ${!S.bindFix ? 'selected' : ''}>PoseGraph@2</option><option ${S.bindFix ? 'selected' : ''}>PoseGraph@3</option></select>` : `<span class="mono">${out}</span>`}<div class="mono muted" style="font-size:11px">输入 ${b.inp}</div></td>
      <td class="dim">${b.ret}${b.cross ? ' · 跨 Run' : ''}${b.enc ? ' · 加密' : ''}</td>
      <td style="white-space:nowrap">${ok ? `<span class="ico-good" style="display:inline-flex;gap:4px;align-items:center"><span style="width:14px;display:inline-flex">${I.ok}</span>通过</span>` : `<span class="ico-crit" style="display:inline-flex;gap:4px;align-items:center"><span style="width:14px;display:inline-flex">${I.crit}</span>Schema 不兼容</span>`}</td></tr>`;
  }).join('');
  return `<div class="rp"><div class="page">
    <div class="phead"><div><h1>Run Plan <span class="mono" style="font-size:16px">scan_session</span></h1><div class="meta"><span class="mono">r18 草稿</span><span>基于 r17（已发布 2026-10-06）</span><span>编辑者 Lars Eriksson</span></div></div>
      <div class="actions"><a class="btn" href="#/graph">打开阶段图</a><a class="btn primary" href="#/publish">校验并发布</a></div></div>
    <div class="pflow">${PHASES.slice(0, 3).map((p, i) => phaseCard(p) + (i < 2 ? `<span class="arr" style="left:calc(${(i + 1) * 33.333}% - ${i ? 13 : 27}px)"></span>` : '')).join('')}</div>
    <div class="cleanup-lane"><div class="lane-note">任一阶段失败、取消或强制中止时进入 · 失败单独记录，不覆盖根因</div><div style="max-width:calc(33.333% - 27px);min-width:260px">${phaseCard(PHASES[3])}</div></div>
    <section class="sect"><header><h2>Phase Binding</h2><span class="muted">跨阶段只通过显式 Binding 传递 Context、Artifact、Snapshot 或初始 Packet</span><span class="grow"></span><button class="btn sm" ${gate('config')}>${I.plus}添加 Binding</button></header>
      <div class="panel tscroll"><table class="t"><thead><tr><th>#</th><th>来源 → 目标</th><th>形式</th><th>导出类型</th><th>保留策略</th><th>校验</th></tr></thead><tbody>${bindRows}</tbody></table></div>
      ${!S.bindFix ? `<div class="warnline" style="margin-top:10px"><span class="ico-crit">${I.crit}</span><span>Binding 5 阻止发布：Main 导出 PoseGraph@2，Finalize 的 loop_closure 需要 PoseGraph@3。把导出类型改为 @3（需要 icp_register@5.2.0 已在 r18 中使用）。</span></div>` : `<div class="warnline" style="margin-top:10px"><span class="ico-good">${I.ok}</span><span>所有 Binding 的类型、Schema、版本、生命周期与存储域校验通过。</span></div>`}
    </section>
  </div>
  <aside class="insp"><header><div class="lbl">阶段策略</div><h2 style="margin-top:4px">${ph.name}</h2></header><div class="ibody">
    <div class="fields">
      <label class="field"><span class="lbl">执行模式</span><select class="inp" ${gate('config')}>${['SingleShot', 'FiniteBatch', 'ContinuousStream'].map(m => `<option ${m === ph.mode ? 'selected' : ''}>${m}</option>`).join('')}</select></label>
      <label class="field"><span class="lbl">超时</span><input class="inp" value="${esc(ph.timeout)}" ${gate('config')}></label>
      <label class="field"><span class="lbl">重试次数</span><input class="inp num" value="${ph.id === 'finalize' ? 3 : ph.id === 'prepare' ? 2 : 0}" ${gate('config')}></label>
      <label class="field"><span class="lbl">重试退避</span><span class="unit"><input class="inp num" value="5" ${gate('config')}><span>s</span></span></label>
      <label class="field full"><span class="lbl">跳过条件</span><input class="inp mono" value="${esc(ph.skip)}" ${gate('config')}></label>
      <label class="field full"><span class="lbl">失败转移</span><select class="inp" ${gate('config')}><option>Cleanup</option><option>直接失败</option></select></label>
      <label class="field"><span class="lbl">内存预算</span><input class="inp" value="${ph.mem}" ${gate('config')}></label>
      <label class="field"><span class="lbl">插件实例</span><select class="inp"><option>阶段独享</option><option>与 Main 共享</option></select></label>
    </div>
    ${ph.id === 'finalize' ? `<div class="blk sub"><label class="chk"><input type="checkbox" checked ${gate('config')}>异步 Finalize：Main 固化快照后释放采集设备与实时资源</label><label class="chk"><input type="checkbox" checked ${gate('config')}>允许单独重跑（输入 Artifact 与 Snapshot 有效期内）</label><label class="chk"><input type="checkbox" checked ${gate('config')}>临时区 → 校验 → 原子提交</label></div>` : ''}
    ${ph.id === 'prepare' ? `<div class="blk sub"><span class="lbl">Prepare 提交语义</span><p class="dim" style="line-height:1.7">Prepare → Validate → Commit。只有所有必要结果与 Main 可部署性验证成功，才提交 PreparedRunContext；失败时释放设备租约、临时文件和候选 Artifact。</p></div>` : ''}
    ${ph.id === 'cleanup' ? `<div class="blk sub"><span class="lbl">重复安全</span><p class="dim" style="line-height:1.7">release_devices、purge_temp 声明幂等，失败时最多重试 3 次；cancel_remote 声明不可重复，只执行一次。</p></div>` : ''}
    <div class="blk sub"><span class="lbl">阶段激活的 Execution Domain</span>${ph.domains.map(d => `<div style="display:flex;justify-content:space-between"><span class="dom"><i style="background:${DOMAINS[d].c}"></i>${d}</span><span class="muted">${DOMCFG[d].mode}</span></div>`).join('')}</div>
  </div></aside></div>`;
}

/* ---------- deploy view ---------- */
function topoCells() {
  const mc = MACHINES[S.machine]; const cfg = cfgFor(S.dom);
  const effOf = {}; Object.keys(DOMCFG).forEach(d => { const c = cfgFor(d); if (!c.inactive) c.eff.forEach(cpu => { effOf[cpu] = d; }); (c.float || []).forEach(cpu => { effOf[cpu] = effOf[cpu] || d; }); });
  const r = rng(11);
  const cell = id => {
    const d = effOf[id]; const util = d ? 40 + r() * 45 : r() * 25;
    const req = cfg.req.includes(id) && !cfg.inactive, eff = cfg.eff.includes(id), miss = req && !cfg.res.includes(id);
    const excl = mc.excluded.includes(id), os = mc.osres.includes(id);
    const cls = ['lp', excl ? 'excl' : '', os ? 'os' : '', miss ? 'miss' : eff ? 'eff' : req ? 'req' : ''].join(' ');
    const tip = `CPU ${id}${d ? ` · ${d}` : ''} · 占用 ${fmt(util)}%${excl ? ' · 不在 cgroup cpuset' : ''}${os ? ' · 系统/中断保留' : ''}`;
    return `<div class="${cls}" data-tip="${esc(tip)}" data-a="cpu" data-v="${id}"><span class="u" style="height:${util}%"></span><span class="id">${id}</span><span class="code" style="color:${d ? DOMAINS[d].c : 'var(--ink-3)'}">${d ? DOMAINS[d].code : ''}</span></div>`;
  };
  if (mc.mac) {
    return `<div class="numa"><div class="h"><h3>Performance cluster</h3><span class="muted">6 核 · 无 SMT</span></div><div class="cores">${[0, 1, 2, 3, 4, 5].map(c => `<div class="core single"><span class="lbl"><span>P${c}</span></span><div class="lps">${cell(c)}</div></div>`).join('')}</div></div>
      <div class="numa"><div class="h"><h3>Efficiency cluster</h3><span class="muted">6 核</span></div><div class="cores">${[6, 7, 8, 9, 10, 11].map(c => `<div class="core single"><span class="lbl"><span>E${c - 6}</span></span><div class="lps">${cell(c)}</div></div>`).join('')}</div></div>`;
  }
  if (mc.pe) {
    return `<div class="numa"><div class="h"><h3>P-core</h3><span class="muted">8 物理核 · SMT</span></div><div class="cores">${Array.from({ length: 8 }, (_, c) => `<div class="core"><span class="lbl"><span>P${c}</span></span><div class="lps">${cell(c * 2)}${cell(c * 2 + 1)}</div></div>`).join('')}</div></div>
      <div class="numa"><div class="h"><h3>E-core</h3><span class="muted">16 物理核 · 4 簇共享 L2</span></div><div class="cores">${Array.from({ length: 16 }, (_, c) => `<div class="core single"><span class="lbl"><span>E${c}</span></span><div class="lps">${cell(16 + c)}</div></div>`).join('')}</div></div>`;
  }
  return [0, 1].map(nn => `<div class="numa"><div class="h"><h3>NUMA ${nn}</h3><span class="muted">Socket ${nn} · 12 物理核 · 末级缓存 18 MiB</span><span class="grow" style="flex:1"></span>${nn === 0 ? '<span class="chip">GPU 0 · NIC 0 本地</span>' : ''}</div>
    <div class="cores">${Array.from({ length: 12 }, (_, c) => { const core = nn * 12 + c; return `<div class="core"><span class="lbl"><span>C${core}</span></span><div class="lps">${cell(core)}${cell(core + 24)}</div></div>`; }).join('')}</div></div>`).join('');
}
function triState(cfg) {
  if (cfg.inactive) return `<p class="dim" style="line-height:1.7">此 Domain 只在 Finalize 中激活。Main 结束后，将复用 capture_realtime 与 mapping 释放的 CPU：<span class="mono">${cfg.req.join(', ')}</span>。</p>`;
  if (!cfg.req.length) return `<p class="dim">Automatic：由系统调度，不绑定 CPU。${cfg.float ? `近 60 s 主要运行于 <span class="mono">${cfg.float.join(', ')}</span>。` : ''}</p>`;
  const chips = (arr, ref, cls) => arr.map(c => `<span class="chip ${ref && !ref.includes(c) ? 'x' : ''} ${cls || ''}">${c}</span>`).join('');
  const mac = MACHINES[S.machine].mac;
  return `<div class="tri"><span class="lbl">Requested</span><div class="chips">${chips(cfg.req)}<span class="muted" style="font-size:11px;margin-left:4px">${cfg.mode}</span></div>
    <span class="lbl">Resolved</span><div class="chips">${mac ? '<span class="muted">macOS：映射为 Affinity Hint + QoS</span>' : chips(cfg.req, cfg.res)}</div>
    <span class="lbl">Effective</span><div class="chips">${mac ? '<span class="muted">由系统决定 · 查询结果不可用</span>' : chips(cfg.eff, null, 'on')}<span class="muted" style="font-size:11px;margin-left:4px">${cfg.req.length !== cfg.eff.length ? 'Prefer（已降级）' : cfg.mode}</span></div></div>
    ${cfg.diff && !mac ? `<div class="warnline"><span class="ico-warn">${I.warn}</span><span>${cfg.diff}</span></div>` : ''}${cfg.host ? `<div class="warnline"><span class="muted">${I.info}</span><span>${cfg.host}</span></div>` : ''}`;
}
// The cgroup restriction only exists on lab-bench-02; other machines resolve the request as written.
function cfgFor(d) {
  const c = DOMCFG[d];
  if (S.machine === 'lab-bench-02' || !c.req.length || c.inactive) return c;
  return Object.assign({}, c, { res: c.req.slice(), eff: c.req.slice(), diff: null });
}
const WARM_STEPS = ['提交 Domain Update', '校验目标 CPU 与权限', '建立 Barrier', '停止新 Activation 派发', 'Drain Domain', '重绑持久 Worker', '查询 Effective CPU Set', '恢复派发'];
function deployView() {
  const mc = MACHINES[S.machine]; const cfg = cfgFor(S.dom);
  const rows = Object.keys(DOMCFG).map(d => [d, cfgFor(d)]).map(([d, c]) => `<tr class="click ${S.dom === d ? 'sel' : ''}" data-a="dom" data-v="${d}">
    <td><span class="dom"><i style="background:${DOMAINS[d].c}"></i>${d}</span></td>
    <td><select class="inp" style="height:26px;width:auto" ${mc.mac ? '' : ''} ${gate('config')} aria-label="放置模式">${['Automatic', 'Prefer', 'Restrict'].map(m => `<option ${m === c.mode ? 'selected' : ''} ${mc.mac && m === 'Restrict' ? 'disabled' : ''}>${m}</option>`).join('')}</select></td>
    <td class="dim" style="white-space:nowrap">${c.sel}</td><td class="r num">${c.workers}</td><td style="white-space:nowrap">${c.qos}</td><td style="white-space:nowrap">${c.numa}</td><td class="mono" style="font-size:11px">${c.fb}</td><td style="white-space:nowrap">${c.phases}</td>
    <td>${c.inactive ? '<span class="pill st-idle"><i class="dot"></i>未激活</span>' : c.req.length && c.req.length !== c.eff.length ? '<span class="pill st-warn"><i class="dot"></i>已降级</span>' : '<span class="pill st-good"><i class="dot"></i>生效</span>'}</td></tr>`).join('');
  const ws = WORKERS[S.dom] || [];
  return `<div class="dp"><div class="page">
    <div class="phead"><div><h1>Deployment Profile</h1><div class="meta"><span>把 Graph 中的抽象 Execution Domain 映射到具体机器</span></div></div>
      <div class="actions"><div class="seg" role="group" aria-label="机器">${Object.keys(MACHINES).map(k => `<button aria-pressed="${S.machine === k}" data-a="machine" data-v="${k}">${k}</button>`).join('')}</div></div></div>
    <div class="panel pad" style="display:flex;gap:24px;flex-wrap:wrap;align-items:center"><span><span class="lbl">系统</span><br>${mc.os}</span><span><span class="lbl">CPU</span><br>${mc.cpu}</span><span><span class="lbl">环境</span><br>${mc.env}</span><span><span class="lbl">进程允许集合</span><br><span class="mono">${mc.excluded.length ? '0–9, 12–47' : '全部'}</span></span>
      ${mc.mac ? `<div class="warnline" style="flex-basis:100%"><span class="ico-warn">${I.warn}</span><span>macOS 不承诺精确核号绑定。Restrict 不可用；Prefer 映射为 Affinity Hint，并用 QoS 与并发数表达意图。</span></div>` : ''}</div>
    <section class="sect"><header><h2>资源域映射</h2><span class="grow"></span><span class="muted">CPU Placement、QoS、内存局部性是独立维度</span></header>
      <div class="panel tscroll"><table class="t"><thead><tr><th>Execution Domain</th><th>放置模式</th><th>Selector</th><th class="r">Worker</th><th>QoS</th><th>NUMA</th><th>失败策略</th><th>激活阶段</th><th>状态</th></tr></thead><tbody>${rows}</tbody></table></div></section>
    <section class="sect"><header><h2>CPU 拓扑</h2><span class="grow"></span>
      <span class="lgd"><span><span class="lp eff" style="width:14px;height:12px;display:inline-block"></span>Effective</span><span><span class="lp req" style="width:14px;height:12px;display:inline-block"></span>Requested</span><span><span class="lp miss" style="width:14px;height:12px;display:inline-block"></span>请求但不可用</span><span><span class="lp os" style="width:14px;height:12px;display:inline-block"></span>系统保留</span><span><span class="lp excl" style="width:14px;height:12px;display:inline-block"></span>cgroup 排除</span><span>格内灰色高度 = 占用</span></span></header>
      <div class="topo">${topoCells()}</div></section>
  </div>
  <aside class="insp"><header><div class="lbl">Execution Domain 检查器</div><h2 class="mono" style="font-size:14px;margin-top:6px"><span class="dom" style="font-size:14px"><i style="background:${DOMAINS[S.dom].c};width:10px;height:10px"></i>${S.dom}</span></h2></header><div class="ibody">
    <div class="blk"><h3>CPU 三态</h3>${triState(cfg)}</div>
    ${ws.length ? `<div class="blk sub"><div class="h"><h3>Worker 利用率</h3><span class="grow"></span><span class="muted" style="font-size:11px">Domain 平均 · 近 60 s</span></div><div class="chart" data-chart="util"></div>
      <table class="t"><thead><tr><th>Worker</th><th class="r">CPU</th><th class="r">利用率</th><th class="r">排队 p95</th><th class="r">执行 p95</th><th class="r">迁移</th></tr></thead><tbody>${ws.map(w => `<tr><td class="mono">${w[0]}</td><td class="r num">${w[1]}</td><td class="r num">${fmt(w[2])}%</td><td class="r num">${fmt(w[3])} ms</td><td class="r num">${fmt(w[4])} ms</td><td class="r num ${w[5] > 5 && cfg.mode !== 'Automatic' ? 'ico-warn' : ''}">${w[5]}</td></tr>`).join('')}</tbody></table>
      ${ws.some(w => w[6]) ? `<div class="warnline"><span class="ico-warn">${I.warn}</span><span>cr-3 Affinity 设置失败 1 次，按 DegradeToPrefer 运行。</span></div>` : ''}</div>` : ''}
    <div class="blk sub"><h3>阶段资源变化</h3><table class="t"><tbody>
      <tr><td>Prepare</td><td class="dim">${S.dom === 'capture_realtime' ? '2 Worker · 自动曝光' : '未激活'}</td></tr>
      <tr><td>Main</td><td class="dim">${cfg.inactive ? '未激活' : `${cfg.workers} Worker${cfg.eff.length ? ` · CPU ${cfg.eff.join(',')}` : ''}`}</td></tr>
      <tr><td>Finalize</td><td class="dim">${cfg.inactive ? `${cfg.workers} Worker · 复用释放的 CPU` : S.dom === 'capture_realtime' || S.dom === 'mapping' ? '释放 → finalize_opt' : '释放'}</td></tr></tbody></table></div>
    <div class="blk sub"><h3>运行时变更 · Warm</h3>
      <div class="fields"><label class="field"><span class="lbl">Worker 数</span><input class="inp num" value="${cfg.workers}" data-a="domw" ${gate('config')}></label><label class="field"><span class="lbl">失败策略</span><select class="inp" ${gate('config')}>${['Fail', 'DegradeToPrefer', 'IgnoreWithWarning'].map(f => `<option ${f === cfg.fb ? 'selected' : ''}>${f}</option>`).join('')}</select></label></div>
      ${S.warm >= 0 ? `<ol style="margin:0;padding-left:18px;display:grid;gap:4px;font-size:12px">${WARM_STEPS.map((s, i) => `<li class="${i < S.warm ? '' : i === S.warm ? '' : 'muted'}">${i < S.warm ? '✓ ' : i === S.warm ? '… ' : ''}${s}</li>`).join('')}</ol>${S.warm >= WARM_STEPS.length ? `<div class="warnline"><span class="ico-good">${I.ok}</span><span>已恢复。Effective CPU 集合已验证，Drain 用时 41 ms。</span></div>` : ''}` : ''}
      <button class="btn primary" style="justify-self:start" data-a="warm" ${cfg.inactive ? 'disabled data-tip="此 Domain 在当前阶段未激活"' : gate('config')}>应用 Domain 变更</button>
      <p class="muted" style="font-size:11.5px;line-height:1.7">需要 Barrier → 停止派发 → Drain → 重绑 → 验证；失败按失败策略降级或回滚。</p></div>
  </div></aside></div>`;
}

/* ---------- publish view ---------- */
const PUB = ['Draft', 'Validate', 'Publish', 'Deploy', 'Start'];
function publishView() {
  const iss = issues(); const blocked = iss.some(i => i.sev === 'crit');
  const stepState = i => i < S.pub ? 'done' : i === S.pub ? (blocked && i === 1 ? 'cur err' : 'cur') : '';
  const desc = ['r18 草稿 · 14 处变更', blocked ? '1 个错误阻止发布' : `通过 · ${iss.length} 个警告`, '生成不可变 Revision', '预加载插件到 lab-bench-02', '创建 Run 并执行 Prepare'];
  const next = [null, blocked ? `<button class="btn primary" disabled data-tip="先修复 E-BIND-014">发布 r18</button>` : `<button class="btn primary" data-a="pubnext" ${gate('publish')}>发布 r18</button>`, null, `<button class="btn primary" data-a="pubnext" ${gate('publish')}>部署到 ${S.dep}</button>`, `<button class="btn primary" data-a="pubnext" ${gate('operate')}>创建 Run 并启动</button>`, `<a class="btn primary" href="#/run">查看运行</a>`][S.pub];
  return `<div class="page">
    <div class="phead"><div><h1>发布 <span class="mono" style="font-size:16px">scan_session r18</span></h1><div class="meta"><span>Draft → Validate → Publish → Deploy → Start</span><span>每一步的结果写入审计日志</span></div></div>
      <div class="actions">${next || ''}</div></div>
    <div class="steps">${PUB.map((p, i) => `<div class="step ${stepState(i)}"><span class="n"><i>${i < S.pub ? '✓' : blocked && i === 1 && S.pub === 1 ? '!' : i + 1}</i>${p}</span><span class="d">${desc[i]}</span></div>`).join('')}</div>
    ${!can('publish') ? `<div class="warnline" style="margin-top:12px">${I.lock}<span>${esc(me().name)} 没有「发布」权限。可完成校验，发布与部署需由具有发布权限的成员（如 陈思远）执行。可在「权限与审计」中切换预览身份。</span></div>` : ''}
    <div class="two sect">
      <section><header style="display:flex;align-items:center;gap:10px;margin-bottom:10px"><h2>校验结果</h2><span class="cnt ${blocked ? 'crit' : 'warn'}">${iss.length}</span></header>
        <div class="panel">${iss.map(i => `<div class="alerts"><div class="a" style="padding:10px 14px">${sevIcon(i.sev)}<div><div>${esc(i.msg)}</div><div class="muted" style="font-size:11.5px;margin-top:2px">${i.code} · ${esc(i.where)}</div></div>${i.fix ? '<a class="btn sm" href="#/runplan">修复</a>' : '<span></span>'}</div></div>`).join('')}</div>
        <header style="display:flex;align-items:center;gap:10px;margin:24px 0 10px"><h2>资源检查</h2></header>
        <div class="panel pad" style="display:grid;gap:12px">
          <div class="mrow"><span>队列与 Matcher 内存</span><span class="num">1.82 / 4.00 GiB</span><div class="meter"><i style="width:45.5%"></i></div></div>
          <div class="mrow"><span>远程带宽峰值 · gpu-rack-02</span><span class="num">212 / 186 MB/s</span><div class="meter crit"><i style="width:100%"></i></div></div>
          <div class="mrow"><span>共享内存 · vision-host</span><span class="num">288 / 1024 MiB</span><div class="meter"><i style="width:28%"></i></div></div>
          <div class="mrow"><span>CPU Domain 冲突</span><span class="num">0 冲突 · 1 降级</span><div class="meter warn"><i style="width:25%"></i></div></div>
          <dl class="kv"><dt>插件能力</dt><dd>5 / 5 满足 · 全部已签名</dd><dt>平台降级</dt><dd>dev-mbp：Restrict → Affinity Hint</dd><dt>录制</dt><dd>独立 recorder_io Domain · 有界</dd></dl>
        </div></section>
      <section><header style="display:flex;align-items:center;gap:10px;margin-bottom:10px"><h2>语义 Diff</h2><span class="muted mono">r17 → r18</span></header>
        <div class="panel diff">
          ${[['m', '节点', 'icp_register 插件 <del>5.1.4</del> → 5.2.0'], ['a', '节点', 'quality_gate（子图 qc_inline r4）'], ['a', '边', 'e16 local_mapper.local_map → quality_gate.local_map · Coalesce'], ['m', '边', 'e12 队列策略 <del>DropOldest</del> → LatestOnly'], ['m', '参数', 'icp_register.max_iterations <del>50</del> → 30'], ['m', '参数', 'local_mapper.keyframe_interval <del>10</del> → 6'], ['m', 'Matcher', 'icp_register.frame_pose 容差 <del>±8 ms</del> → ±5 ms'], ['a', 'Matcher', 'local_mapper.control · AnyInput'], ['m', '资源域', 'mapping Worker <del>2</del> → 3'], ['r', '插件', 'vision.sift_cpu 3.2.0（不再使用）'], ['m', 'Binding', 'Main.pose_graph 导出 PoseGraph@2 → ' + (S.bindFix ? '@3' : '<span class="ico-crit">未更新</span>')]].map(([op, k, t]) => `<div class="row"><span class="op ${op}">${op === 'a' ? '+' : op === 'r' ? '−' : '~'}</span><span class="muted">${k}</span><span>${t}</span></div>`).join('')}
        </div></section>
    </div></div>`;
}

/* ---------- run view ---------- */
function runView() {
  const r = S.run; const ro = !can('operate');
  const st = r.state;
  const btn = (a, label, ic, ok, cls = '') => `<button class="btn ${cls}" data-a="run" data-v="${a}" ${ro ? gate('operate') : ok ? '' : 'disabled'}>${ic || ''}${label}</button>`;
  const phs = PHASES.map(p => {
    const state = p.id === 'main' ? (st === 'Running' ? 'Running' : st) : p.state;
    const prog = p.id === 'prepare' ? 100 : p.id === 'main' ? 64 : 0;
    return `<div class="phs ${state === 'Running' ? 'run' : ''} ${state === 'Skipped' ? 'skipped' : ''}"><div class="h"><b>${p.name}</b><span class="grow" style="flex:1"></span>${pill(state)}</div><div class="bar"><i style="width:${prog}%"></i></div><div class="muted" style="font-size:11.5px">${p.id === 'main' ? `<span data-live="clock">${clock()}</span> · ContinuousStream` : p.id === 'prepare' ? '18.4 s · PreparedRunContext 已提交' : p.id === 'finalize' ? '等待 Stop → Barrier → Freeze' : '仅在失败/取消时进入'}</div></div>`;
  }).join('');
  const nodes = GRAPHS.main.nodes.filter(n => n.kind !== 'binding').map(n => { const m = NM[n.id]; return `<a class="c" href="#/graph/monitor" data-a="gonode" data-v="${n.id}" style="text-decoration:none;color:inherit"><span class="top1"><span class="dot" style="background:${stColor(m[0])}"></span><span class="mono">${n.id}</span></span><span class="muted mono" style="font-size:10.5px">p95 ${fmt(m[2])} ms · ${fmt(m[5] || m[4])}/s</span></a>`; }).join('');
  const edges = Object.entries(EM).sort((a, b) => b[1][1] - a[1][1]).slice(0, 6).map(([id, m]) => { const e = GRAPHS.main.edges.find(x => x.id === id); return `<tr><td class="mono">${id}</td><td class="mono muted" style="font-size:11px">${e.from.split('.')[0]} → ${e.to.split('.')[0]}</td><td class="r num">${fmt(m[0])}/s</td><td class="r num">${fmtMiB(m[1])}</td><td style="width:90px"><div class="meter ${m[2] >= e.q[0] ? 'warn' : ''}"><i style="width:${Math.min(100, m[2] / e.q[0] * 100)}%"></i></div></td></tr>`; }).join('');
  return `<div class="page">
    <div class="phead"><div><h1>Run <span class="mono" style="font-size:16px">run-20261008-1432-07</span></h1><div class="meta"><span>${pill(st)}</span><span>Deployment ${S.dep}</span><span class="mono">scan_session r17</span><span>Config Epoch <span class="mono" data-live="epoch">${S.epoch}</span></span><span>Membership Epoch <span class="mono">3</span></span></div></div></div>
    <div class="runbar">
      ${btn('Running', '启动', I.play, st === 'Stopped' || st === 'Canceled')}
      ${btn('Paused', '暂停', I.pause, st === 'Running')}
      ${btn('Running', '恢复', I.play, st === 'Paused')}
      ${btn('Draining', '排空', I.drain, st === 'Running' || st === 'Paused')}
      ${btn('Stopped', '停止', I.stop, st !== 'Stopped' && st !== 'Canceled')}
      ${btn('Canceled', '取消', I.x, st !== 'Stopped' && st !== 'Canceled', 'danger')}
      <span style="width:12px"></span>
      ${btn('retry', '重试阶段', I.retry, true)}
      <button class="btn" ${gate('publish')}>${I.back}回滚到 r16</button>
    </div>
    <div class="sect"><div class="phstrip">${phs}</div></div>
    <div class="two sect">
      <section><header style="display:flex;align-items:center;gap:10px;margin-bottom:10px"><h2>Main 节点</h2><span class="grow"></span><a class="btn sm" href="#/graph/monitor">在图上监控</a></header><div class="nodegrid">${nodes}</div>
        <header style="display:flex;align-items:center;gap:10px;margin:24px 0 10px"><h2>Edge 速率</h2><span class="muted">按带宽排序</span></header>
        <div class="panel tscroll"><table class="t"><thead><tr><th>Edge</th><th>路径</th><th class="r">吞吐</th><th class="r">带宽</th><th>队列</th></tr></thead><tbody>${edges}</tbody></table></div></section>
      <section><header style="display:flex;align-items:center;gap:10px;margin-bottom:10px"><h2>关键告警</h2><span class="cnt warn">3</span></header>
        <div class="alerts">
          <div class="a"><span class="ico-warn">${I.warn}</span><div>e13 local_mapper → dense_fusion 背压 4.2 s，队列 16/16<div class="muted" style="font-size:11.5px">远端处理 3.7/s，低于关键帧产出 4.1/s</div></div><span class="t">14:38:58</span></div>
          <div class="a"><span class="ico-crit">${I.crit}</span><div>icp_register E-ICP-004 配准发散 3 次 / 1 min<div class="muted" style="font-size:11.5px">已按节点策略回退 IMU 位姿</div></div><span class="t">14:38:52</span></div>
          <div class="a"><span class="ico-warn">${I.warn}</span><div>capture_realtime Restrict 降级为 Prefer<div class="muted" style="font-size:11.5px">CPU 10 不在 cgroup cpuset</div></div><span class="t">14:33:15</span></div>
        </div>
        <header style="display:flex;align-items:center;gap:10px;margin:24px 0 10px"><h2>近期 Run</h2></header>
        <div class="panel tscroll"><table class="t"><thead><tr><th>Run</th><th>结果</th><th class="r">时长</th><th></th></tr></thead><tbody>
          <tr><td class="mono">run-1408-03</td><td><span class="pill st-warn"><i class="dot"></i>MainSucceededFinalizeFailed</span></td><td class="r num">11:52</td><td class="r"><button class="btn sm" ${gate('operate')}>仅重跑 Finalize</button></td></tr>
          <tr><td class="mono">run-1351-11</td><td>${pill('Succeeded')}</td><td class="r num">09:17</td><td></td></tr>
          <tr><td class="mono">run-1320-02</td><td><span class="pill st-crit"><i class="dot"></i>PrepareFailed · Cleanup 成功</span></td><td class="r num">00:41</td><td></td></tr></tbody></table></div>
      </section></div>
    <section class="sect"><header><h2>时间线</h2><span class="muted">Packet · 错误 · Barrier · Config Epoch · 阶段切换 · Operation</span></header><div class="panel pad"><div id="tl-run"></div></div></section>
  </div>`;
}
const clock = () => { const s = Math.floor((Date.now() - S.run.t0) / 1000); return `${String(Math.floor(s / 60)).padStart(2, '0')}:${String(s % 60).padStart(2, '0')}`; };

/* ---------- workspace ---------- */
const WS = {
  runplans: ['Run Plan', ['名称', '最新', '已发布', '阶段', '更新'], [['scan_session', 'r18 草稿', 'r17', 'P · M · F · C', 'Lars Eriksson · 今天 14:12'], ['calibration_session', 'r6', 'r6', 'P · M · F', '陈思远 · 10-03'], ['inline_measure', 'r11', 'r11', 'M · C', '陈思远 · 09-28']]],
  graphs: ['Graph', ['名称', 'Revision', '节点', '阶段', '状态'], [['scan_main', 'r18', '14', 'Main', '草稿'], ['scan_prepare', 'r9', '6', 'Prepare', '已发布'], ['scan_finalize', 'r12', '7', 'Finalize', '已发布'], ['scan_cleanup', 'r3', '4', 'Cleanup', '已发布'], ['calib_solve', 'r6', '9', 'Main', '已发布']]],
  profiles: ['Deployment Profile', ['名称', '平台', '机器', '环境', 'CPU 能力'], [['lab-bench-02', 'Linux', '2 × Xeon Silver 4310', 'staging', 'Prefer · Restrict · cgroup'], ['line3-ipc', 'Linux RT', 'Core i9-13900E', 'production', 'Prefer · Restrict · P/E'], ['dev-mbp', 'macOS', 'Apple M3 Pro', 'local', 'Affinity Hint · QoS'], ['tablet-field', 'Android', 'Snapdragon 8 Gen 3', 'field', 'Best-effort']]],
  plugins: ['插件', ['包', '版本', '形态', '签名', '信任级别'], [['camera.capture', '2.3.1', '动态库', '已签名', '进程内 · 高信任'], ['vision-host', '1.8.0', '进程插件宿主', '已签名', '隔离 · 进程'], ['gpu.tsdf_fusion', '0.9.4', '远程服务 · sha256:4be1…9c', '已签名', '隔离 · 远程'], ['mapping.*', '5.2.0', '本地类（静态链接）', '—', '进程内 · 高信任'], ['qc.custom_metrics', '0.3.0', '动态库', '未签名', '生产环境禁止加载']]],
  recordings: ['录制', ['名称', '来源', '时长', '大小', '保留'], [['rec-0412-a', 'line3-ipc · r17 · 异常触发', '40 s', '5.82 GiB', '14 天 · 加密'], ['rec-0409-c', 'lab-bench-02 · r17', '6:12', '38.4 GiB', '30 天 · 加密'], ['rec-0331-b', 'line3-ipc · r16 · 抽样 1/10', '2:00:00', '11.7 GiB', '90 天']]],
  artifacts: ['Artifact', ['名称', '类型', '大小', '来源', '保留'], [['calib_bundle@4', 'CalibBundle', '18.2 MiB', 'calibration_session r6', '90 天 · 跨 Run · 加密'], ['FinalModel · run-1351-11', 'Mesh + QualityReport', '412 MiB', 'scan_session r17', '永久'], ['pose_graph · run-1408-03', 'PoseGraph@2', '96.3 MiB', 'Snapshot B98', '7 天']]],
};
function workspaceView() {
  const [title, cols, rows] = WS[S.wsTab];
  return `<div class="page">
    <div class="phead"><div><h1>turntable-scan</h1><div class="meta"><span>转台三维扫描 · 5 名成员</span><span>事实来源：<span class="mono">git@lab:scan/flows.git</span> · YAML schemaVersion 1</span></div></div>
      <div class="actions"><button class="btn" ${gate('config')}>${I.plus}新建 Run Plan</button></div></div>
    <section class="sect" style="margin-top:0"><header><h2>引擎端点</h2><span class="grow"></span><button class="btn sm" ${gate('admin')}>${I.plus}添加端点</button></header>
      <div class="eps">
        ${[['本机 Engine', 'localhost:7443', 'macOS 15 · Engine 1.0.3', '本地信任模式', 'good'], ['lab-bench-02', 'lab-bench-02.lan:7443', 'Linux · Engine 1.0.3', 'mTLS · 企业身份', 'good'], ['line3-ipc', 'line3-ipc.factory:7443', 'Linux RT · Engine 1.0.2', '可信网关终止 TLS', 'good'], ['tablet-field-07', '10.4.12.37:7443', 'Android 15 · Engine 1.0.3', 'mTLS', 'warn']].map(([n, h, os, auth, st]) => `<div class="endp"><div class="h"><span class="dot ${st}"></span><b>${n}</b><span class="grow"></span><span class="muted" style="font-size:11px">${st === 'good' ? '在线' : '离线 2 h'}</span></div><span class="mono muted">${h}</span><span class="dim" style="font-size:12px">${os} · ${auth}</span></div>`).join('')}
      </div></section>
    <section class="sect"><div class="ws">
      <div class="side" role="tablist">${Object.entries(WS).map(([k, [t, , r]]) => `<button role="tab" aria-selected="${S.wsTab === k}" data-a="wstab" data-v="${k}"><span>${t}</span><span class="num">${r.length}</span></button>`).join('')}<button data-a="go" data-v="access"><span>权限</span><span class="num">5</span></button></div>
      <div><div class="panel tscroll"><table class="t"><thead><tr>${cols.map((c, i) => `<th>${c}</th>`).join('')}</tr></thead><tbody>${rows.map(r => `<tr class="click" data-a="wsrow" data-v="${S.wsTab}">${r.map((c, i) => `<td class="${i === 0 ? 'mono' : ''}">${c === '未签名' ? `<span class="ico-warn">未签名</span>` : c === '草稿' ? '<span class="pill"><i class="dot"></i>草稿</span>' : esc(c)}</td>`).join('')}</tr>`).join('')}</tbody></table></div></div>
    </div></section></div>`;
}

/* ---------- recordings view ---------- */
function recordingsView() {
  const recs = [['rec-0412-a', 'line3-ipc', 'scan_main r17', 'E41 → E42', '异常触发 E-ICP-004 · 前 30 s + 后 10 s', '40 s', '5.82 GiB', 'AES-256', '14 天'], ['rec-0409-c', 'lab-bench-02', 'scan_main r17', 'E12', '手动 · cam_*、e13 完整 Payload', '6:12', '38.4 GiB', 'AES-256', '30 天'], ['rec-0331-b', 'line3-ipc', 'scan_main r16', 'E37 → E39', '抽样 1/10 · Header + Metadata', '2:00:00', '11.7 GiB', '无', '90 天'], ['rec-0322-a', 'lab-bench-02', 'calib_solve r6', 'E4', '全 Run · Artifact Manifest', '3:41', '640 MiB', 'AES-256', '永久']];
  return `<div class="page"><div class="phead"><div><h1>录制</h1><div class="meta"><span>每份录制保存 Graph/Run Plan Revision、插件版本、Config/Membership Epoch、Schema、时钟映射与平台信息</span></div></div>
    <div class="actions"><a class="btn" href="#/graph/record">${I.rec}在图上配置录制</a></div></div>
    <div class="panel tscroll"><table class="t"><thead><tr><th>名称</th><th>来源</th><th>Revision</th><th>Epoch</th><th>触发</th><th class="r">时长</th><th class="r">大小</th><th>加密</th><th>保留</th><th></th></tr></thead><tbody>
    ${recs.map(r => `<tr><td class="mono">${r[0]}</td><td>${r[1]}</td><td class="mono">${r[2]}</td><td class="mono">${r[3]}</td><td class="dim">${r[4]}</td><td class="r num">${r[5]}</td><td class="r num">${r[6]}</td><td>${r[7]}</td><td>${r[8]}</td><td class="r" style="white-space:nowrap"><a class="btn sm" href="#/graph/replay">回放</a> <button class="btn sm" ${gate('admin')}>安全删除</button></td></tr>`).join('')}
    </tbody></table></div>
    <section class="sect"><header><h2>磁盘与带宽</h2></header><div class="three">
      <div class="panel pad mrow"><span>录制存储 · lab-bench-02</span><span class="num">412 / 2048 GiB</span><div class="meter"><i style="width:20%"></i></div></div>
      <div class="panel pad mrow"><span>当前写入带宽</span><span class="num">38.6 / 120 MiB/s</span><div class="meter"><i style="width:32%"></i></div></div>
      <div class="panel pad mrow"><span>即将过期（7 天内）</span><span class="num">3 份 · 52.1 GiB</span><div class="meter"><i style="width:12%"></i></div></div>
    </div></section></div>`;
}

/* ---------- access view ---------- */
function accessView() {
  const caps = [['查看图、Run、指标', 'view'], ['启停 Run、调用 Operation、录制', 'operate'], ['编辑图、参数、Matcher、Profile', 'config'], ['发布 Revision、部署、回滚', 'publish'], ['断点、单步、注入 Packet', 'debug'], ['成员、端点、安全模式', 'admin']];
  return `<div class="page"><div class="phead"><div><h1>权限与审计</h1><div class="meta"><span>只读、操作、配置、发布、调试、管理员权限分离</span></div></div></div>
    <div class="two">
      <section><header style="display:flex;align-items:center;gap:10px;margin-bottom:10px"><h2>成员</h2><span class="grow"></span><span class="muted" style="font-size:11.5px">原型：点击“以此身份预览”查看权限对界面的影响</span></header>
        <div class="panel tscroll"><table class="t"><thead><tr><th>成员</th><th>角色</th><th>权限</th><th></th></tr></thead><tbody>
        ${MEMBERS.map(m => `<tr class="${m.id === S.user ? 'sel' : ''}"><td><span style="display:inline-flex;align-items:center;gap:8px"><span class="av">${esc(m.ini)}</span>${esc(m.name)}</span></td><td class="dim">${m.title}</td><td><span style="display:inline-flex;gap:3px;flex-wrap:wrap">${m.perms.map(p => `<span class="chip">${PERM_LABEL[p]}</span>`).join('')}</span></td><td class="r">${m.id === S.user ? '<span class="muted">当前</span>' : `<button class="btn sm" data-a="user" data-v="${m.id}">以此身份预览</button>`}</td></tr>`).join('')}
        </tbody></table></div>
        <header style="display:flex;align-items:center;gap:10px;margin:24px 0 10px"><h2>权限矩阵</h2></header>
        <div class="panel tscroll"><table class="t matrix"><thead><tr><th>能力</th>${PERMS.map(p => `<th class="r" style="text-align:center">${PERM_LABEL[p]}</th>`).join('')}</tr></thead><tbody>
        ${caps.map(([c, p], i) => `<tr><td>${c}</td>${PERMS.map((q, j) => `<td class="c">${j === i || q === 'admin' || (p === 'view') ? '<span class="tick">●</span>' : '<span class="no">·</span>'}</td>`).join('')}</tr>`).join('')}
        </tbody></table></div>
        <header style="display:flex;align-items:center;gap:10px;margin:24px 0 10px"><h2>安全模式 · line3-ipc</h2><span class="pill st-good"><i class="dot"></i>已启用</span></header>
        <div class="panel pad" style="display:grid;gap:8px">${['禁用动态库运行时加载', '禁用侵入式调试（断点、单步、注入）', '禁止任意文件 URI', '禁止未签名插件', '远程控制面强制 TLS'].map(x => `<label class="chk"><input type="checkbox" checked ${gate('admin')}>${x}</label>`).join('')}</div>
      </section>
      <section><header style="display:flex;align-items:center;gap:10px;margin-bottom:10px"><h2>审计日志</h2><span class="grow"></span><button class="btn sm">${I.down}导出</button></header>
        <div class="panel tscroll"><table class="t"><thead><tr><th>时间</th><th>成员</th><th>动作</th></tr></thead><tbody>
        ${[['14:37:41', 'Lars Eriksson', '配置事务 Epoch 12 → 13 · icp_register.fitness_threshold'], ['14:36:02', 'Nia Okafor', 'Operation 强制关键帧 · local_mapper'], ['14:32:07', 'Nia Okafor', '启动 Run run-1432-07 · lab-bench-02'], ['13:58:44', '陈思远', '部署 scan_session r17 → lab-bench-02'], ['11:20:19', 'Priya Mehta', '授予 佐藤 美咲「调试」权限'], ['10-07 21:15', 'engine', '异常触发录制 rec-0412-a · line3-ipc'], ['10-07 18:03', 'Priya Mehta', '安全模式启用 · line3-ipc'], ['10-06 16:40', '陈思远', '发布 scan_session r17']].map(([t, u, a]) => `<tr><td class="mono" style="white-space:nowrap">${t}</td><td style="white-space:nowrap">${u}</td><td class="dim">${a}</td></tr>`).join('')}
        </tbody></table></div></section>
    </div></div>`;
}

/* ---------- render & routing ---------- */
const VIEWS = { workspace: workspaceView, runplan: runPlanView, graph: graphView, deploy: deployView, publish: publishView, run: runView, recordings: recordingsView, access: accessView };
let freshRoute = false;
function render() {
  const keepScroll = freshRoute ? 0 : $('.page') ? $('.page').scrollTop : 0;
  const inspScroll = $('#insp') ? $('#insp').scrollTop : 0;
  $('#app').innerHTML = shell(VIEWS[S.route]());
  if (S.route === 'graph') {
    renderGraph();
    if (!S.view) fit(); else applyView();
    mountTimeline($('#tl'));
  }
  if (S.route === 'run') mountTimeline($('#tl-run'), { static: true });
  mountCharts();
  if ($('.page')) $('.page').scrollTop = keepScroll;
  if ($('#insp')) $('#insp').scrollTop = freshRoute ? 0 : inspScroll;
  freshRoute = false;
}
function renderInspector() {
  const el = $('#insp'); if (!el) return;
  const st = el.scrollTop; el.innerHTML = inspector(); el.scrollTop = st; mountCharts();
}
function route() {
  const [, r, m] = (location.hash || '#/graph').split('/');
  S.route = VIEWS[r] ? r : 'graph';
  if (S.route === 'graph' && m && MODES.some(x => x[0] === m)) { S.mode = m; S.phase = 'main'; }
  S.rp.playing = false;
  freshRoute = true;
  render();
}
window.addEventListener('hashchange', route);

/* ---------- interactions ---------- */
const act = {
  dep: v => { S.dep = v; render(); },
  conn: () => { S.online = !S.online; render(); },
  phase: v => { S.phase = v; S.sel = null; S.view = null; render(); },
  mode: v => { S.mode = v; S.itab = null; history.replaceState(null, '', `#/graph/${v}`); if (v !== 'edit' && v !== 'monitor') S.phase = 'main'; render(); },
  libtab: v => { S.libTab = v; $('.lib').innerHTML = libPanel(); },
  libtoggle: () => { S.libOpen = !S.libOpen; $('.gv').classList.toggle('libopen', S.libOpen); },
  selnode: v => { S.sel = { kind: 'node', id: v }; renderGraph(); renderInspector(); if (S.libTab === 'tree') $('.lib').innerHTML = libPanel(); },
  seledge: v => { if (S.mode === 'record') return act.recpt(v); S.sel = { kind: 'edge', id: v }; renderGraph(); renderInspector(); },
  itab: v => { S.itab = v; renderInspector(); },
  zoom: v => { const cv = $('#cv'); const k = Math.min(2.5, Math.max(0.25, S.view.k * +v)); const cx = cv.clientWidth / 2, cy = cv.clientHeight / 2; S.view.x = cx - (cx - S.view.x) * k / S.view.k; S.view.y = cy - (cy - S.view.y) * k / S.view.k; S.view.k = k; applyView(); },
  fit: () => fit(),
  legend: () => { S.legend = !S.legend; render(); },
  autolayout: () => autoLayout(),
  drawer: v => { S.drawer = v; S.drawerOpen = true; $('.drawer').outerHTML = drawer(); },
  drawertoggle: () => { S.drawerOpen = !S.drawerOpen; $('.drawer').outerHTML = drawer(); },
  txabort: () => { S.tx = []; render(); },
  txcommit: () => {
    S.tx.forEach(t => { const p = PARAMS[t.node].find(x => x.k === t.k); p.chain.ovr = isNaN(+t.v) ? t.v : +t.v; p.ep = S.epoch + 1; });
    S.epoch++; S.tx = []; render(); toast(`已提交 · Config Epoch ${S.epoch - 1} → ${S.epoch} · 生效边界 ${S.txAt}`);
  },
  recpt: v => { if (S.rec.has(v)) S.rec.delete(v); else { S.rec.add(v); S.recLevel[v] = S.recLevel[v] || 'Header + Metadata'; } renderOverlay(); renderInspector(); },
  recstart: () => { S.recOn = true; S.recT0 = Date.now(); render(); },
  recstop: () => { S.recOn = false; render(); toast('录制已停止 · rec-1008-a 已写入索引'); },
  bp: v => { if (isProd() || !can('debug')) return; S.bps.has(v) ? S.bps.delete(v) : S.bps.add(v); renderOverlay(); renderInspector(); },
  step: () => { S.stepped++; toast(`单步 · 已推进到 Packet #${18842 + S.stepped}`); },
  continue: () => { S.paused = null; renderGraph(); renderInspector(); },
  taint: () => { S.taint = true; render(); },
  rpplay: () => { S.rp.playing = !S.rp.playing; $('#tl-host').firstElementChild.outerHTML = timelineCtl(); },
  rpstep: v => { S.rp.t = Math.max(0, Math.min(TL.T, S.rp.t + v / 30)); updHead(); },
  rpspeed: v => { S.rp.speed = v; $('#tl-host').firstElementChild.outerHTML = timelineCtl(); },
  rpsel: v => { S.rpSel = v; render(); },
  dom: v => { S.dom = v; S.warm = -1; render(); },
  machine: v => { S.machine = v; render(); },
  warm: () => { S.warm = 0; render(); const tick = () => { S.warm++; if (S.route !== 'deploy') return; render(); if (S.warm < WARM_STEPS.length) setTimeout(tick, 380); }; setTimeout(tick, 380); },
  pubnext: () => { S.pub = S.pub === 1 ? 3 : Math.min(5, S.pub + 1); render(); toast(['', '', '', 'scan_session r18 已发布为不可变 Revision', '已部署并预加载插件到 ' + S.dep, '已创建 Run · Prepare 执行中'][S.pub]); },
  run: v => { if (v === 'retry') { toast('Retry Phase：Main 运行中，不可重试；可对失败的 Finalize 单独重试'); return; } S.run.state = v; render(); },
  wstab: v => { S.wsTab = v; render(); },
  wsrow: v => { const map = { runplans: 'runplan', graphs: 'graph', profiles: 'deploy', recordings: 'recordings', plugins: null, artifacts: null }; if (map[v]) location.hash = `#/${map[v]}`; },
  go: v => { location.hash = `#/${v}`; },
  user: v => { S.user = v; render(); toast(`以 ${me().name} 身份预览`); },
  gonode: v => { S.sel = { kind: 'node', id: v }; S.itab = 'run'; },
  cpu: () => {},
  seek: () => {},
};
document.addEventListener('click', e => {
  const tls = e.target.closest('#tl svg');
  if (tls) { const el = $('#tl'); const r = el.getBoundingClientRect(); const px = (e.clientX - r.left) / r.width * el._W; S.rp.t = Math.max(0, Math.min(TL.T, (px - el._lw) / (el._W - el._lw - 8) * TL.T)); updHead(); return; }
  const t = e.target.closest('[data-a]'); if (!t) return;
  const ctl = e.target.closest('select, input, label');
  if (ctl && ctl !== t && t.contains(ctl)) return;
  const a = t.dataset.a;
  if (['q', 'param', 'txat', 'reclevel', 'rptmode', 'rploop', 'rpseek', 'cmp', 'dep', 'bindtype', 'domw'].includes(a)) return;
  if (t.disabled) return;
  if (act[a]) { if (t.tagName === 'A' && a !== 'gonode') e.preventDefault(); act[a](t.dataset.v, t, e); }
});
document.addEventListener('change', e => {
  const t = e.target; const a = t.dataset && t.dataset.a; if (!a) return;
  if (a === 'dep') act.dep(t.value);
  if (a === 'param') {
    const i = S.tx.findIndex(x => x.node === t.dataset.node && x.k === t.dataset.k);
    const item = { id: ++txId, node: t.dataset.node, k: t.dataset.k, v: t.value };
    if (i >= 0) S.tx[i] = item; else S.tx.push(item);
    const cv = $('#cv'); const old = $('.txbar', cv); if (old) old.remove(); cv.insertAdjacentHTML('beforeend', txBar());
    t.classList.add('changed');
    $$('.chain .win', t.closest('.prm')).forEach(x => x.classList.remove('win'));
  }
  if (a === 'txat') S.txAt = t.value;
  if (a === 'reclevel') { S.recLevel[t.dataset.v] = t.value; renderOverlay(); renderInspector(); }
  if (a === 'rptmode') S.rp.tmode = t.value;
  if (a === 'rploop') S.rp.loop = t.checked;
  if (a === 'cmp') { S.rp.compare = t.checked; renderInspector(); }
  if (a === 'rpseek') { S.rp.t = Math.max(0, Math.min(TL.T, (+t.value || 0) / 30)); updHead(); }
  if (a === 'bindtype') { S.bindFix = t.value === 'PoseGraph@3'; render(); toast(S.bindFix ? 'Binding 5 校验通过 · E-BIND-014 已解决' : 'Binding 5：Schema 不兼容'); }
});
document.addEventListener('input', e => {
  if (e.target.dataset && e.target.dataset.a === 'q') { S.q = e.target.value; renderGraph(); }
});
document.addEventListener('keydown', e => {
  if (e.target.dataset && e.target.dataset.a === 'q' && e.key === 'Enter') {
    const n = curGraph().nodes.find(n => n.id.includes(S.q.trim().toLowerCase()));
    if (n) { const cv = $('#cv'); S.view.x = cv.clientWidth / 2 - (n.x + n._w / 2) * S.view.k; S.view.y = cv.clientHeight / 2 - (n.y + n._h / 2) * S.view.k; act.selnode(n.id); applyView(); }
  }
  if (e.key === 'Escape' && S.route === 'graph' && S.sel) { S.sel = null; renderGraph(); renderInspector(); }
});

function updHead() {
  const el = $('#tl'); if (!el || !el._x) return;
  const h = $('#tl-head'); const x = el._x(S.rp.t); h.setAttribute('x1', x); h.setAttribute('x2', x);
  const l = $('[data-live="rpt"]'); if (l) l.textContent = `${fmtT(S.rp.t)} · frame ${Math.round(S.rp.t * 30)}`;
}
let toastT;
function toast(msg) {
  let t = $('#toast');
  if (!t) { t = document.createElement('div'); t.id = 'toast'; t.setAttribute('role', 'status'); t.style.cssText = 'position:fixed;left:50%;top:56px;transform:translateX(-50%);z-index:60;background:var(--ink);color:var(--bg);padding:7px 14px;border-radius:var(--r2);font-size:12.5px;font-weight:540;box-shadow:var(--pop);max-width:calc(100% - 32px)'; document.body.appendChild(t); }
  t.textContent = msg; t.hidden = false; clearTimeout(toastT); toastT = setTimeout(() => { t.hidden = true; }, 2600);
}

/* canvas: pan, zoom, node drag, connect, drop from library */
let drag = null;
const capture = (el, e) => { try { el.setPointerCapture(e.pointerId); } catch (_) { /* synthetic events have no active pointer */ } };
document.addEventListener('pointerdown', e => {
  const cv = e.target.closest('#cv'); if (!cv || e.button !== 0) return;
  if (e.target.closest('.cvtools, .legend, .mini, .txbar, .vstat')) return;
  const port = e.target.closest('[data-port]');
  const node = e.target.closest('[data-node]');
  if (port && port.dataset.dir === 'out' && S.mode === 'edit') { drag = { type: 'wire', from: port.dataset.port }; capture(cv, e); return; }
  if (node) {
    if (e.target.closest('[data-a]')) return;
    drag = { type: S.mode === 'edit' ? 'node' : 'click', id: node.dataset.node, sx: e.clientX, sy: e.clientY, moved: false };
    const n = nodeById(node.dataset.node); drag.ox = n.x; drag.oy = n.y;
    capture(cv, e); return;
  }
  if (e.target.closest('[data-a]')) return;
  drag = { type: 'pan', sx: e.clientX, sy: e.clientY, vx: S.view.x, vy: S.view.y, moved: false };
  cv.classList.add('panning'); capture(cv, e);
});
document.addEventListener('pointermove', e => {
  if (!drag) return;
  const dx = e.clientX - (drag.sx || 0), dy = e.clientY - (drag.sy || 0);
  if (Math.abs(dx) + Math.abs(dy) > 3) drag.moved = true;
  if (drag.type === 'pan') { S.view.x = drag.vx + dx; S.view.y = drag.vy + dy; applyView(); }
  if (drag.type === 'node' && drag.moved) { const n = nodeById(drag.id); n.x = Math.round((drag.ox + dx / S.view.k) / 10) * 10; n.y = Math.round((drag.oy + dy / S.view.k) / 10) * 10; renderGraph(); }
  if (drag.type === 'wire') {
    const a = portXY(drag.from, 'out'); const r = $('#cv').getBoundingClientRect();
    const b = { x: (e.clientX - r.left - S.view.x) / S.view.k, y: (e.clientY - r.top - S.view.y) / S.view.k };
    const p = $('#L-drag'); p.style.display = ''; p.setAttribute('d', edgePath(a, b)); p.style.strokeDasharray = '4 3';
  }
});
document.addEventListener('pointerup', e => {
  if (!drag) return;
  const d = drag; drag = null;
  const cv = $('#cv'); if (cv) cv.classList.remove('panning');
  if (d.type === 'pan' && !d.moved && S.sel) { S.sel = null; renderGraph(); renderInspector(); }
  if ((d.type === 'node' || d.type === 'click') && !d.moved) act.selnode(d.id);
  if (d.type === 'wire') {
    $('#L-drag').style.display = 'none';
    const el = document.elementFromPoint(e.clientX, e.clientY);
    const tp = el && el.closest('[data-port][data-dir="in"]');
    if (tp) {
      const g = curGraph();
      const outT = typeOf(d.from, 'out'), inT = typeOf(tp.dataset.port, 'in');
      const ok = outT.split('@')[0].split('<')[0] === inT.split('@')[0].split('<')[0];
      if (!ok) { toast(`类型不兼容：${outT} → ${inT}`); return; }
      if (g.edges.some(x => x.to === tp.dataset.port)) { toast('该输入端口已连接；多上游需要显式 Merge / Join / Any / Priority 语义'); return; }
      const id = 'e' + (g.edges.length + 1);
      g.edges.push({ id, from: d.from, to: tp.dataset.port, b: 'inproc', q: [4, 'Block'] });
      S.sel = { kind: 'edge', id }; renderGraph(); renderInspector(); toast(`已连接 ${d.from} → ${tp.dataset.port}`);
    }
  }
});
function typeOf(ref, dir) {
  const [nid, pid] = ref.split('.'); const n = nodeById(nid);
  const p = dir === 'out' ? n._outs.find(o => o.id === pid) : n._ins.find(o => o.id === pid);
  return p ? p.type : '';
}
document.addEventListener('wheel', e => {
  const cv = e.target.closest && e.target.closest('#cv'); if (!cv || !S.view) return;
  e.preventDefault();
  const r = cv.getBoundingClientRect(); const mx = e.clientX - r.left, my = e.clientY - r.top;
  const k = Math.min(2.5, Math.max(0.25, S.view.k * (e.deltaY < 0 ? 1.1 : 0.91)));
  S.view.x = mx - (mx - S.view.x) * k / S.view.k; S.view.y = my - (my - S.view.y) * k / S.view.k; S.view.k = k; applyView();
}, { passive: false });
document.addEventListener('dragstart', e => {
  const it = e.target.closest && e.target.closest('.libitem'); if (!it) return;
  if (S.mode !== 'edit') { e.preventDefault(); toast('切换到「编辑」模式后可添加节点'); return; }
  e.dataTransfer.setData('text/plain', JSON.stringify({ type: it.dataset.type, kind: it.dataset.kind, ver: $('select', it).value }));
});
document.addEventListener('dragover', e => { if (e.target.closest && e.target.closest('#cv')) e.preventDefault(); });
document.addEventListener('drop', e => {
  const cv = e.target.closest && e.target.closest('#cv'); if (!cv) return; e.preventDefault();
  let spec; try { spec = JSON.parse(e.dataTransfer.getData('text/plain')); } catch (_) { return; }
  const r = cv.getBoundingClientRect(); const g = curGraph();
  const base = spec.type.split('.').pop(); let id = base, i = 2; while (g.nodes.some(n => n.id === id)) id = `${base}_${i++}`;
  const n = N(id, spec.type, spec.ver, Math.round((e.clientX - r.left - S.view.x) / S.view.k / 10) * 10, Math.round((e.clientY - r.top - S.view.y) / S.view.k / 10) * 10, {
    kind: spec.kind, groups: spec.kind === 'source' ? [] : [G1('in', 'AnyInput', [['in', 'Any']])], outs: spec.kind === 'sink' ? [] : [['out', 'Any']] });
  g.nodes.push(n); S.sel = { kind: 'node', id }; renderGraph(); renderInspector(); toast(`已添加 ${id}（${spec.type}@${spec.ver}）`);
});

/* tooltip & chart hover */
const tip = $('#tip');
document.addEventListener('mousemove', e => {
  const lat = e.target.closest && e.target.closest('[data-lat]');
  if (lat) {
    const el = lat.closest('.chart'); const r = el.getBoundingClientRect(); const scale = el.clientWidth / r.width;
    const px = (e.clientX - r.left) * scale; const i = Math.max(0, Math.min(59, Math.round((px - el._pl) / el._w * 59)));
    const xh = $(`#xh-${lat.dataset.lat}`); xh.style.display = ''; xh.setAttribute('x1', el._x(i)); xh.setAttribute('x2', el._x(i));
    tip.innerHTML = `<div class="muted">−${59 - i} s</div>${el._ser.map(s => `<div><span class="sw" style="background:${s.c}"></span>${s.l} <span class="mono">${fmt(s.v[i])} ms</span></div>`).join('')}`;
    showTip(e); return;
  }
  $$('.xh').forEach(x => { x.style.display = 'none'; });
  const t = e.target.closest && e.target.closest('[data-tip]');
  if (!t || drag) { tip.hidden = true; return; }
  tip.innerHTML = esc(t.dataset.tip).replace(/\n/g, '<br>');
  showTip(e);
});
function showTip(e) {
  tip.hidden = false;
  const w = tip.offsetWidth, h = tip.offsetHeight;
  let x = e.clientX + 14, y = e.clientY + 14;
  if (x + w > innerWidth - 8) x = e.clientX - w - 14;
  if (y + h > innerHeight - 8) y = e.clientY - h - 14;
  tip.style.left = x + 'px'; tip.style.top = y + 'px';
}
document.addEventListener('mouseleave', () => { tip.hidden = true; });

/* live updates: ≤ 2 s refresh target (NFR-WEB-001) */
setInterval(() => {
  if (!S.online) return;
  const r = rng(Date.now() & 0xffff);
  Object.values(EM).forEach(m => { if (m[0] > 1) m[0] = +(m[0] * (0.995 + r() * 0.01)).toFixed(1); });
  Object.values(NM).forEach(m => { if (m[2] > 0) { const f = 0.97 + r() * 0.06; m[1] *= f; m[2] *= f; m[3] *= f; } });
  EM.e13[4] = +(EM.e13[4] + 1).toFixed(1);
  if (S.route === 'graph' && (S.mode === 'monitor' || S.mode === 'debug') && S.phase === 'main' && !drag) renderOverlay();
  const c = $('[data-live="clock"]'); if (c) c.textContent = clock();
  const rc = $('[data-live="rec"]'); if (rc) { const s = Math.floor((Date.now() - S.recT0) / 1000); rc.textContent = `${String(Math.floor(s / 60)).padStart(2, '0')}:${String(s % 60).padStart(2, '0')}`; }
}, 1000);
setInterval(() => {
  if (!S.rp.playing || S.route !== 'graph' || S.mode !== 'replay') return;
  const sp = { '0.25×': 0.25, '1×': 1, '4×': 4, '最快': 12 }[S.rp.speed];
  S.rp.t += 0.1 * sp;
  if (S.rp.loop && S.rp.t > 387.2) S.rp.t = 347.2;
  if (S.rp.t >= TL.T) { S.rp.t = TL.T; S.rp.playing = false; $('#tl-host').firstElementChild.outerHTML = timelineCtl(); }
  updHead();
}, 100);
let rz; window.addEventListener('resize', () => { clearTimeout(rz); rz = setTimeout(() => { if (S.route === 'graph') { mountTimeline($('#tl')); fit(); } if (S.route === 'run') mountTimeline($('#tl-run'), { static: true }); mountCharts(); }, 150); });

route();
})();
