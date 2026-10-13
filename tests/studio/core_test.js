// Web Studio logic without a browser (web/studio/core.js): event stream parsing,
// resynchronization bookkeeping, collapsing, layout, culling, rates and paging.
// Run: node tests/studio/core_test.js <path to web/studio/core.js>
'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const file = process.argv[2] || path.join(__dirname, '../../web/studio/core.js');
const context = { globalThis: {} };
context.globalThis = context;
vm.runInNewContext(fs.readFileSync(file, 'utf8'), context, { filename: file });
const C = context.FECore;

let failures = 0;
function test(name, fn) {
  try { fn(); console.log(`ok   ${name}`); } catch (e) { failures++; console.log(`FAIL ${name}\n     ${e.stack}`); }
}

test('SSE frames parse across any chunking, with CRLF, comments and retry', () => {
  const raw = 'retry: 3000\n\nid: 7\nevent: RunStateChanged\ndata: {"sequence":7}\n\n: keepalive\n\r\nevent: gap\r\ndata: {"dropped":3}\r\n\r\nid: 8\ndata: a\ndata: b\n\n';
  for (let size = 1; size <= raw.length; size++) {
    const p = new C.SseParser();
    const got = [];
    for (let i = 0; i < raw.length; i += size) got.push(...p.push(raw.slice(i, i + size)));
    assert.strictEqual(got.length, 3, `chunk ${size}`);
    assert.deepStrictEqual(JSON.parse(JSON.stringify(got[0])), { id: '7', event: 'RunStateChanged', data: '{"sequence":7}' });
    assert.strictEqual(got[1].event, 'gap');
    assert.strictEqual(got[1].id, null);
    assert.strictEqual(got[2].data, 'a\nb');
    assert.strictEqual(got[2].event, 'message');
    assert.strictEqual(p.retry, 3000);
  }
});

test('Resync applies each sequence once and resets on a restarted service', () => {
  const s = new C.EventSync();
  assert.strictEqual(s.accept({ sequence: 1 }), false, 'nothing before a snapshot');
  s.snapshot(10);
  assert.strictEqual(s.accept({ sequence: 9 }), false);
  assert.strictEqual(s.accept({ sequence: 10 }), false);
  assert.strictEqual(s.accept({ sequence: 11 }), true);
  assert.strictEqual(s.accept({ sequence: 11 }), false, 'replayed twice');
  s.lost();
  assert.strictEqual(s.accept({ sequence: 12 }), false, 'not while resynchronizing');
  // The service restarted: its sequence starts over; the snapshot's is taken as is.
  s.snapshot(2);
  assert.strictEqual(s.accept({ sequence: 3 }), true);
});

test('Recording events, and only they, call for recording.status', () => {
  assert.strictEqual(C.recordingEvent({ kind: 'Recording', component: 'recording', message: "recording to 'rec'" }), true);
  assert.strictEqual(C.recordingEvent({ kind: 'Recording', component: 'recording', message: 'recording stopped' }), true);
  // Disk full stops a recording with a DiskPressure event of its own component.
  assert.strictEqual(C.recordingEvent({ kind: 'DiskPressure', component: 'recording' }), true);
  assert.strictEqual(C.recordingEvent({ kind: 'DiskPressure', component: 'spill' }), false);
  assert.strictEqual(C.recordingEvent({ kind: 'Alert', component: 'recording' }), false);
  assert.strictEqual(C.recordingEvent(null), false);
  // The views redraw a recording's row or form when it starts, stops or another one starts.
  const active = { active: true, name: 'a', packetsRecorded: 1 };
  assert.strictEqual(C.recordingKey(active), C.recordingKey({ ...active, packetsRecorded: 9 }));
  assert.notStrictEqual(C.recordingKey(active), C.recordingKey({ ...active, active: false }));
  assert.notStrictEqual(C.recordingKey(active), C.recordingKey({ ...active, name: 'b' }));
  assert.strictEqual(C.recordingKey(null), '');
  assert.notStrictEqual(C.recordingKey({ active: false, name: '' }), '');
});

function chain(n, groups) {
  const nodes = [], edges = [];
  for (let i = 0; i < n; i++) nodes.push({ id: groups ? `g${Math.floor(i / 10)}-n${i}` : `n${i}`, type: 't' });
  for (let i = 1; i < n; i++) edges.push({ from: `${nodes[i - 1].id}.out`, to: `${nodes[i].id}.in` });
  return { nodes, edges };
}

test('Collapsed groups become one node; inner edges vanish, outer edges merge', () => {
  const doc = chain(30, true);
  assert.strictEqual(C.groups(doc.nodes).size, 3);
  const open = C.collapse(doc, new Set());
  assert.strictEqual(open.nodes.length, 30);
  assert.strictEqual(open.edges.length, 29);
  assert.strictEqual(open.edges[0].key, 'g0-n0.out->g0-n1.in');
  const shut = C.collapse(doc, new Set(['g1']));
  assert.strictEqual(shut.nodes.length, 21);
  assert.ok(shut.nodes.some(n => n.id === 'group:g1' && n.members.length === 10));
  assert.ok(shut.edges.some(e => e.from === 'g0-n9' && e.to === 'group:g1'));
  assert.ok(shut.edges.some(e => e.from === 'group:g1' && e.to === 'g2-n20'));
  assert.ok(!shut.edges.some(e => e.from === 'group:g1' && e.to === 'group:g1'));
  assert.strictEqual(C.groupOf('plain'), null);
  assert.strictEqual(C.groupOf('-x'), null);
});

test('Layered layout orders by longest path and survives cycles', () => {
  const nodes = ['a', 'b', 'c', 'd'].map(id => ({ id }));
  const edges = [{ from: 'a', to: 'b' }, { from: 'b', to: 'c' }, { from: 'a', to: 'c' }, { from: 'c', to: 'b' }, { from: 'd', to: 'd' }];
  const pos = C.layout(nodes, edges, () => 50);
  assert.strictEqual(pos.size, 4);
  assert.strictEqual(pos.get('a').layer, 0);
  assert.ok(pos.get('b').layer >= 1 && pos.get('c').layer >= 1);
  const dag = C.layout(nodes.slice(0, 3), [{ from: 'a', to: 'b' }, { from: 'b', to: 'c' }, { from: 'a', to: 'c' }], () => 50);
  assert.deepStrictEqual([dag.get('a').layer, dag.get('b').layer, dag.get('c').layer], [0, 1, 2]);
});

test('500 nodes lay out quickly and culling keeps only what is in view', () => {
  const doc = { nodes: [], edges: [] };
  // 50 lanes of 10 nodes with cross links: 500 nodes.
  for (let lane = 0; lane < 50; lane++) {
    for (let i = 0; i < 10; i++) doc.nodes.push({ id: `l${lane}-n${i}` });
    for (let i = 1; i < 10; i++) doc.edges.push({ from: `l${lane}-n${i - 1}.out`, to: `l${lane}-n${i}.in` });
    if (lane) doc.edges.push({ from: `l${lane - 1}-n3.out`, to: `l${lane}-n5.in` });
  }
  const drawn = C.collapse(doc, new Set());
  const t0 = Date.now();
  const pos = C.layout(drawn.nodes, drawn.edges, () => 80);
  const ms = Date.now() - t0;
  assert.strictEqual(pos.size, 500);
  assert.ok(ms < 500, `layout took ${ms} ms`);
  const boxes = [...pos].map(([id, p]) => ({ id, x: p.x, y: p.y, w: 200, h: 80 }));
  const seen = C.cull(boxes, { x: 0, y: 0, w: 800, h: 600 }, 0);
  assert.ok(seen.length > 0 && seen.length < 100, `${seen.length} visible`);
  const collapsed = C.collapse(doc, new Set(C.groups(doc.nodes).keys()));
  assert.strictEqual(collapsed.nodes.length, 50);
});

test('Rates come from counter deltas; a reset counter yields no rate; history is bounded', () => {
  const r = new C.Rates(3);
  assert.strictEqual(r.sample(0, { a: { n: 10 } }).a.n, 0);
  assert.strictEqual(r.sample(1000, { a: { n: 30 } }).a.n, 20);
  assert.strictEqual(r.sample(1500, { a: { n: 40 } }).a.n, 20);
  assert.strictEqual(r.sample(2500, { a: { n: 5 } }).a.n, 0, 'new run');
  assert.strictEqual(r.history('a').length, 3);
});

test('Paging clamps the page number', () => {
  const items = Array.from({ length: 45 }, (_, i) => i);
  assert.deepStrictEqual(C.page(items, 0, 20).items.length, 20);
  const last = C.page(items, 9, 20);
  assert.strictEqual(last.page, 2);
  assert.strictEqual(last.items.length, 5);
  assert.strictEqual(C.page([], 3, 20).pages, 1);
  assert.strictEqual(C.fmtNs(1500000), '1.5 ms');
  assert.strictEqual(C.fmtRate(1500), '1.5k/s');
});

test('Timeline zoom keeps the anchor, stays inside the recording and above the minimum span', () => {
  const bounds = { t0: 1000, t1: 11000 };
  const z = C.tlZoom({ t0: 1000, t1: 11000 }, 0.5, 0.5, bounds, 10);
  assert.deepStrictEqual(JSON.parse(JSON.stringify(z)), { t0: 3500, t1: 8500 });
  const left = C.tlZoom({ t0: 1000, t1: 11000 }, 0.1, 0, bounds, 10);
  assert.strictEqual(left.t0, 1000);
  assert.strictEqual(left.t1, 2000);
  const tiny = C.tlZoom({ t0: 1000, t1: 2000 }, 0.0001, 0.5, bounds, 10);
  assert.strictEqual(tiny.t1 - tiny.t0, 10);
  const out = C.tlZoom({ t0: 3000, t1: 4000 }, 100, 0.5, bounds, 10);
  assert.deepStrictEqual(JSON.parse(JSON.stringify(out)), bounds, 'never wider than the recording');
  const panned = C.tlPan({ t0: 9000, t1: 10000 }, 5, bounds);
  assert.deepStrictEqual(JSON.parse(JSON.stringify(panned)), { t0: 10000, t1: 11000 });
  assert.strictEqual(C.tlPan({ t0: 2000, t1: 3000 }, -5, bounds).t0, 1000);
});

test('Timeline ticks are round; offsets, wall times and picking', () => {
  const { step, ticks } = C.tlTicks(0, 1e9, 5);
  assert.strictEqual(step, 2e8);
  assert.deepStrictEqual(JSON.parse(JSON.stringify(ticks)), [0, 2e8, 4e8, 6e8, 8e8, 1e9]);
  assert.ok(C.tlTicks(5, 5, 4).ticks.length <= 1);
  assert.strictEqual(C.tlOffset(1.5e9 + 100, 100), '+1.500 s');
  assert.strictEqual(C.tlOffset(100 + 2.5e6, 100), '+2.500 ms');
  assert.strictEqual(C.tlWallMs({ steadyNs: 1000, systemNs: 5e12 }, 1000 + 2e6), 5000002);
  assert.strictEqual(C.tlWallMs(null, 5), null);
  const entries = [{ timeNs: 10, kind: 'packet' }, { timeNs: 50, kind: 'error' }, { timeNs: 54, kind: 'config' }];
  assert.strictEqual(C.tlNearest(entries, 52, 5).kind, 'error');
  assert.strictEqual(C.tlNearest(entries, 52, 5, e => e.kind === 'config').kind, 'config');
  assert.strictEqual(C.tlNearest(entries, 30, 5), null);
});

test('Live events are classified like recorded timeline entries', () => {
  assert.strictEqual(C.tlClassify({ kind: 'ConfigCommitted' }).kind, 'config');
  assert.strictEqual(C.tlClassify({ kind: 'RunStateChanged', error: { code: 'Ok' } }).kind, 'phase');
  assert.deepStrictEqual(JSON.parse(JSON.stringify(C.tlClassify({ kind: 'Alert', severity: 'ERROR' }))), { kind: 'error', error: true });
  assert.strictEqual(C.tlClassify({ kind: 'Operation', error: { code: 'Internal' } }).error, true);
  assert.strictEqual(C.tlClassify({ kind: 'Alert', severity: 'WARN', error: { code: 'Ok' } }).kind, 'event');
  const e = C.tlFromEvent({ sequence: 4, timeNs: 9, kind: 'Checkpoint' });
  assert.strictEqual(e.kind, 'barrier');
  const kinds = new Set(['error']);
  assert.ok(C.tlWanted({ kind: 'operation', error: true }, kinds));
  assert.ok(!C.tlWanted({ kind: 'operation', error: false }, kinds));
  assert.ok(C.tlWanted({ kind: 'packet' }, new Set()));
});

const plain = v => JSON.parse(JSON.stringify(v));

test('Payload previews page over the returned bytes with payload offsets', () => {
  const hex = Array.from({ length: 600 }, (_, i) => (i & 0xff).toString(16).padStart(2, '0')).join('');
  const p0 = C.hexPage(hex, 0);
  assert.strictEqual(p0.count, 600);
  assert.strictEqual(p0.pages, 3);
  assert.strictEqual(p0.rows.length, 16);
  assert.strictEqual(p0.rows[0].offset, 0);
  assert.strictEqual(p0.rows[0].hex, '00 01 02 03 04 05 06 07 08 09 0a 0b 0c 0d 0e 0f');
  assert.strictEqual(p0.rows[2].ascii, ' !"#$%&\'()*+,-./');
  assert.strictEqual(p0.rows[0].ascii, '................');
  const last = C.hexPage(hex, 99);  // Clamped to the last page.
  assert.strictEqual(last.page, 2);
  assert.strictEqual(last.rows.length, 6);  // 88 bytes: 5 full rows and 8 bytes.
  assert.strictEqual(last.rows[5].hex.split(' ').length, 8);
  assert.strictEqual(last.rows[0].offset, 512);
  // Sampled previews: offsets are positions in the payload.
  assert.strictEqual(C.hexPage(hex, 1, { stride: 10, rowsPerPage: 1 }).rows[0].offset, 160);
  assert.deepStrictEqual(plain(C.hexPage('', 0)), { rows: [], page: 0, pages: 1, count: 0 });
  assert.strictEqual(C.hexPage('zz', 0).count, 0);  // Not hex: nothing shown.
});

test('Payload bytes read as little-endian words, typed hex input is normalized', () => {
  assert.deepStrictEqual(plain(C.hexWords('0000803f000000c0ff', 'f32')), [1, -2]);
  assert.deepStrictEqual(plain(C.hexWords('0100ffff', 'i16')), [1, -1]);
  assert.deepStrictEqual(plain(C.hexWords('0102', 'u8', 1)), [1]);
  assert.deepStrictEqual(plain(C.hexWords('0102', 'nope')), []);
  assert.strictEqual(C.parseHex('0x0A 0b\n0C:0d'), '0a0b0c0d');
  assert.strictEqual(C.parseHex(''), '');
  assert.throws(() => C.parseHex('abc'), /偶数/);
  assert.throws(() => C.parseHex('zz'), /十六进制/);
});

test('Breakpoint forms become debug.break arguments of their kind only', () => {
  assert.deepStrictEqual(plain(C.breakArgs({ kind: 'BeforeActivation', node: ' detector ', edge: 'x', condition: 'frame >= 100' })),
    { kind: 'BeforeActivation', node: 'detector', condition: 'frame >= 100' });
  assert.deepStrictEqual(plain(C.breakArgs({ kind: 'Edge', edge: 'a.out->b.in', node: 'b' })), { kind: 'Edge', edge: 'a.out->b.in' });
  assert.deepStrictEqual(plain(C.breakArgs({ kind: 'PacketId', packetId: '42', node: 'b' })), { kind: 'PacketId', packetId: 42, node: 'b' });
  assert.deepStrictEqual(plain(C.breakArgs({ kind: 'PacketId', packetId: '42', node: 'b', edge: 'a.out->b.in' })), { kind: 'PacketId', packetId: 42, edge: 'a.out->b.in' });
  assert.deepStrictEqual(plain(C.breakArgs({ kind: 'Phase', phase: 'Main' })), { kind: 'Phase', phase: 'Main' });
  assert.deepStrictEqual(plain(C.breakArgs({ kind: 'Phase' })), { kind: 'Phase' });
  assert.ok(C.breakArgs({ kind: 'AfterActivation' }).error);
  assert.ok(C.breakArgs({ kind: 'Edge' }).error);
  assert.ok(C.breakArgs({ kind: 'PacketId', packetId: '0' }).error);
  assert.ok(C.breakArgs({ kind: 'PacketId', packetId: '1e3' }).error);
  assert.ok(C.breakArgs({ kind: 'PacketId', packetId: '9007199254740993' }).error);
  assert.ok(C.breakArgs({ kind: 'Phase', condition: 'frame > 1' }).error);
  assert.ok(C.breakArgs({ kind: 'Bogus' }).error);
  assert.ok(C.breakArgs({ kind: 'BeforeActivation', node: 'n', condition: 'x'.repeat(1025) }).error);
});

test('Debug sessions mark breakpoints and held nodes and edges of this graph', () => {
  const session = {
    open: true, intrusive: true, tainted: true,
    breakpoints: [{ id: 1, kind: 'BeforeActivation', node: 'a', edge: '' }, { id: 2, kind: 'Edge', node: '', edge: 'a.out->b.in' },
      { id: 3, kind: 'PacketId', node: 'b', edge: '', packetId: 7 }, { id: 4, kind: 'PacketId', node: '', edge: '', packetId: 8 }],
    stops: [{ id: 5, graph: 'g', node: 'b', edge: 'a.out->b.in', point: 'EdgePush' }, { id: 6, graph: 'other', node: 'z', edge: '', point: 'BeforeActivation' }],
  };
  const m = C.debugMarks(session, 'g');
  assert.deepStrictEqual([...m.nodes.keys()], ['a', 'b']);
  assert.deepStrictEqual(plain(m.edges.get('a.out->b.in').map(b => b.id)), [2]);
  assert.deepStrictEqual([...m.stopNodes], ['b']);
  assert.deepStrictEqual([...m.stopEdges], ['a.out->b.in']);
  assert.strictEqual(C.debugMarks({ open: false, breakpoints: session.breakpoints }, 'g').nodes.size, 0);
  assert.strictEqual(C.debugMarks(null).stopNodes.size, 0);
});

test('Debugger actions are gated by permission, safe mode and the stop point', () => {
  const open = { open: true, intrusive: true };
  const edgeStop = { id: 1, point: 'EdgePush', node: 'b' };
  const nodeStop = { id: 2, point: 'BeforeActivation', node: 'b' };
  const phaseStop = { id: 3, point: 'Phase', node: '' };
  let g = C.debugGate({ canDebug: false, session: open, stop: edgeStop });
  assert.match(g.breakpoint, /调试/);
  assert.match(g.drop, /调试/);
  g = C.debugGate({ canDebug: true, session: null });
  assert.match(g.breakpoint, /打开/);
  g = C.debugGate({ canDebug: true, session: { open: true, intrusive: false }, stop: null });
  assert.match(g.breakpoint, /安全模式/);
  assert.match(g.inject, /安全模式/);
  g = C.debugGate({ canDebug: true, session: open, stop: null });
  assert.strictEqual(g.breakpoint, '');
  assert.match(g.resume, /没有停住/);
  g = C.debugGate({ canDebug: true, session: open, stop: edgeStop });
  assert.deepStrictEqual([g.resume, g.inject, g.replace, g.drop, g.duplicate, g.step.Packet, g.step.Activation], ['', '', '', '', '', '', '']);
  assert.match(g.step.Phase, /Run Plan/);
  g = C.debugGate({ canDebug: true, session: open, stop: nodeStop });
  assert.strictEqual(g.inject, '');
  assert.match(g.replace, /BeforeActivation/);
  assert.match(g.duplicate, /边里/);
  g = C.debugGate({ canDebug: true, session: open, stop: phaseStop, run: true });
  assert.strictEqual(g.step.Phase, '');
  assert.match(g.step.Bundle, /阶段/);
  assert.match(g.inject, /Phase/);
});

test('Debug packets are built from forms and checked like the service checks them', () => {
  assert.deepStrictEqual(plain(C.debugPacket({ packetId: '9001', frame: '100', streamKey: '', metadata: '{"label":"probe","gain":2.5,"ok":true}', payloads: ['0a 0b 0c', ''] }, true)),
    { header: { packetId: 9001, frame: 100 }, metadata: { label: 'probe', gain: 2.5, ok: true }, payloads: [{ hex: '0a0b0c' }] });
  // Replace: the header is the held packet's, so a header in the form is ignored.
  assert.deepStrictEqual(plain(C.debugPacket({ packetId: '5', metadata: '', payloads: [] }, false)), {});
  assert.throws(() => C.debugPacket({ frame: '1.5' }, true), /frame/);
  assert.throws(() => C.debugPacket({ metadata: '[1]' }), /对象/);
  assert.throws(() => C.debugPacket({ metadata: '{"a":{"b":1}}' }), /a 只能/);
  assert.throws(() => C.debugPacket({ metadata: '{' }), /JSON/);
  assert.throws(() => C.debugPacket({ payloads: ['abc'] }), /偶数/);
});

test('Version comparison forms become replay.compare arguments', () => {
  const args = C.compareArgs({
    recording: 'scan-0412', graph: 'scan', baseRevision: '3', candidates: [{ graph: 'scan', revision: '4' }, { graph: 'scan', revision: '' }, { graph: '' }],
    comparators: [{ output: 'depth', kind: 'float', absTolerance: '1e-4', relTolerance: '' }, { output: '', kind: 'float' },
      { output: 'cloud', kind: 'pointcloud', maxChamfer: '0.002', maxHausdorff: '0.01', declaredLayout: true }],
    pairing: 'frame', timeMode: 'deterministic', timeoutS: '10',
  });
  assert.deepStrictEqual(plain(args), {
    base: { graph: 'scan', revision: 3 }, candidates: [{ graph: 'scan', revision: 4 }, { graph: 'scan' }],
    comparators: [{ output: 'depth', kind: 'float', absTolerance: 1e-4 }, { output: 'cloud', kind: 'pointcloud', maxChamfer: 0.002, maxHausdorff: 0.01, declaredLayout: true }],
    pairing: 'frame', timeMode: 'deterministic', allowPartialPackets: false, timeoutNs: 10e9, recording: 'scan-0412',
  });
  assert.ok(!('recording' in C.compareArgs({ graph: 'g', candidates: [{ graph: 'g' }] })));
  assert.ok(C.compareArgs({ graph: 'g', candidates: [] }).error);
  assert.ok(C.compareArgs({ graph: 'g', candidates: Array(9).fill({ graph: 'g' }) }).error);
  assert.ok(C.compareArgs({ graph: 'g', candidates: [{ graph: 'g' }], timeoutS: '31' }).error);
  assert.match(C.compareArgs({ graph: 'g', candidates: [{ graph: 'g' }], comparators: [{ output: 'o', kind: 'float', absTolerance: '-1' }] }).error, /非负/);
  assert.deepStrictEqual(plain(C.comparatorRule({ output: 'o', kind: 'float', element: 'f64' })), { output: 'o', kind: 'float', element: 'f64' });
  assert.ok(C.comparatorRule({ output: 'o', kind: 'fuzzy' }).error);
  assert.strictEqual(C.fmtMetrics({ maxAbsError: 0.00123456, pairs: 12, rms: 3.1e-7 }), 'maxAbsError=0.001235 · pairs=12 · rms=3.10e-7');
  assert.strictEqual(C.fmtDelta(-2048, C.fmtBytes), '−2.0 KiB');
  assert.strictEqual(C.fmtDelta(3), '+3');
  assert.strictEqual(C.fmtDelta(0), '0');
});

if (failures) { console.log(`${failures} failed`); process.exit(1); }
console.log('all passed');
