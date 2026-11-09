// Web Studio logic without a browser (web/studio/core.js): event stream parsing,
// resynchronization bookkeeping, collapsing, layout, culling, rates and paging.
// Run: node tests/studio/core_test.js <path to web/studio/core.js>
'use strict';

const assert = require('assert');
const fs = require('fs');
const path = require('path');
const vm = require('vm');

const file = process.argv[2] || path.join(__dirname, '../../web/studio/core.js');
// URLSearchParams is a browser global core.js uses; a vm context has only the language's.
const context = { globalThis: {}, URLSearchParams };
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

test('The debugger follows a Run stop to the graph it is in', () => {
  const stops = [{ id: 6, graph: 'other', node: 'z' }, { id: 5, graph: 'g', node: 'b' }, { id: 7, graph: 'other', node: 'y' }];
  // The selected stop while it exists; else the first stop on the canvas; else the first one.
  assert.strictEqual(C.pickStop(stops, 7, 'g').id, 7);
  assert.strictEqual(C.pickStop(stops, 9, 'g').id, 5);
  assert.strictEqual(C.pickStop(stops, 0, 'g').id, 5);
  assert.strictEqual(C.pickStop(stops, 0, 'third').id, 6);
  assert.strictEqual(C.pickStop([{ id: 3, node: 'n' }], 0, 'g').id, 3);  // No graph: on the canvas.
  assert.strictEqual(C.pickStop([], 1, 'g'), null);
  assert.strictEqual(C.pickStop(null, 1, 'g'), null);
  // Only a Run stop in another graph moves the canvas.
  assert.strictEqual(C.stopGraph(stops[0], 'g', true), 'other');
  assert.strictEqual(C.stopGraph(stops[1], 'g', true), '');
  assert.strictEqual(C.stopGraph(stops[0], 'g', false), '');
  assert.strictEqual(C.stopGraph({ id: 1, graph: '' }, 'g', true), '');
  assert.strictEqual(C.stopGraph(null, 'g', true), '');
  // The route: an inline graph opens from the plan revision, a {file} graph as its document.
  const plan = { graphs: [{ name: 'prep', nodes: [] }, { file: 'batch.json' }] };
  const run = { id: 4, plan: 'p', planRevision: 3 };
  assert.deepStrictEqual(plain(C.runGraphQuery(plan, run, 'prep', 9)), { mode: 'debug', run: '4', plan: 'p', planRev: '3', stop: '9' });
  assert.deepStrictEqual(plain(C.runGraphQuery(plan, run, 'batch')), { mode: 'debug', run: '4' });
  assert.deepStrictEqual(plain(C.runGraphQuery(null, run, 'prep', 0)), { mode: 'debug', run: '4' });
});

test('Sparklines keep a fixed scale and window with the newest sample at the right', () => {
  assert.strictEqual(C.sparkPath([], 60, 120, 24), '');
  assert.strictEqual(C.sparkPath(null, 60, 120, 24), '');
  // One sample: a flat segment one sample wide at the right edge.
  assert.strictEqual(C.sparkPath([0.5], 5, 120, 24), 'M90 12L120 12');
  assert.strictEqual(C.sparkPath([0, 1], 5, 120, 24), 'M90 24L120 0');
  // Values are clamped to 0..1 (a percentage is never autoscaled).
  assert.strictEqual(C.sparkPath([-1, 2, 'x'], 3, 100, 10), 'M0 10L50 0L100 10');
  // A full window spans the box; older samples than the window are left out.
  assert.strictEqual(C.sparkPath([1, 0, 0, 0], 3, 100, 10), 'M0 10L50 10L100 10');
  // Utilization per interval from the busy-time counter, not the lifetime average.
  assert.strictEqual(C.intervalUtilization({ busyNs: 1e9, workers: 2, atMs: 0 }, { busyNs: 2e9, workers: 2, atMs: 2000 }), 0.25);
  assert.strictEqual(C.intervalUtilization({ busyNs: 0, workers: 1, atMs: 0 }, { busyNs: 9e9, workers: 1, atMs: 2000 }), 1);
  assert.strictEqual(C.intervalUtilization(null, { busyNs: 1, workers: 1, atMs: 1 }), null);
  assert.strictEqual(C.intervalUtilization({ busyNs: 5e9, workers: 1, atMs: 0 }, { busyNs: 1e9, workers: 1, atMs: 2000 }), null);
  assert.strictEqual(C.intervalUtilization({ busyNs: 0, workers: 1, atMs: 5 }, { busyNs: 1, workers: 1, atMs: 5 }), null);
  assert.strictEqual(C.intervalUtilization({ busyNs: 0, workers: 0, atMs: 0 }, { busyNs: 1, workers: 0, atMs: 5 }), null);
  // The area closes down to the baseline.
  assert.strictEqual(C.sparkPath([0.5], 5, 120, 24, true), 'M90 12L120 12L120 24L90 24Z');
});

test('Debugger actions are gated by permission, safe mode and the stop point', () => {
  const open = { open: true, intrusive: true };
  const edgeStop = { id: 1, point: 'EdgePush', node: 'b' };
  const nodeStop = { id: 2, point: 'BeforeActivation', node: 'b' };
  const phaseStop = { id: 3, point: 'PhaseStart', node: '' };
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

test('Cutover and DomainUpdated events refresh deployments, documents and engine.info', () => {
  assert.deepStrictEqual(plain(C.liveRefresh({ kind: 'Cutover', graph: 'scan' })), { recording: false, graph: 'scan', docs: true, info: false });
  assert.deepStrictEqual(plain(C.liveRefresh({ kind: 'DomainUpdated', domain: 'capture' })), { recording: false, graph: '', docs: false, info: true });
  assert.deepStrictEqual(plain(C.liveRefresh({ kind: 'Recording' })), { recording: true, graph: '', docs: false, info: false });
  assert.deepStrictEqual(plain(C.liveRefresh(null)), { recording: false, graph: '', docs: false, info: false });
});

test('Run Plan debugging finds a graph inline in the plan, not a referenced one', () => {
  const inline = { schemaVersion: 1, kind: 'flowengine.graph', name: 'batch', nodes: [{ id: 'a', type: 't' }], edges: [] };
  const plan = { graphs: [{ file: 'chain.json' }, inline], phases: [{ kind: 'Main', graph: 'batch' }] };
  assert.strictEqual(C.planGraph(plan, 'batch'), inline);
  assert.strictEqual(C.planGraph(plan, 'chain'), null, 'a file reference is a graph document');
  assert.strictEqual(C.planGraph(plan, 'other'), null);
  assert.strictEqual(C.planGraph({}, 'batch'), null);
  assert.strictEqual(C.planGraph(null, 'batch'), null);
});

test('Cutover gate names what the service would refuse', () => {
  const ok = { canPublish: true, state: 'Running' };
  assert.strictEqual(C.cutoverGate(ok), '');
  assert.match(C.cutoverGate({ ...ok, canPublish: false }), /发布/);
  assert.match(C.cutoverGate({ ...ok, state: 'Paused' }), /Paused/);
  assert.match(C.cutoverGate({ ...ok, state: 'Completed' }), /没有进行中的运行/);
  assert.match(C.cutoverGate({ ...ok, debugOpen: true }), /调试会话/);
  assert.match(C.cutoverGate({ ...ok, busy: true }), /正在切换/);
  // A membership change needs the graph's current revision.
  assert.strictEqual(C.cutoverGate({ ...ok, membership: true, revision: 3, current: 3 }), '');
  assert.match(C.cutoverGate({ ...ok, membership: true, revision: 2, current: 3 }), /r2.*r3/);
  assert.strictEqual(C.cutoverGate({ ...ok, revision: 2, current: 3 }), '', 'a cutover may target any revision');
});

const report = (o) => Object.assign({
  mode: 'Warm', graph: 'g', fromRevision: 2, toRevision: 3, membershipEpoch: 1,
  compatibility: { compatible: true, issues: [], carried: ['acc'], migrated: [], dropped: [], fresh: [] },
  steps: [{ step: 'Check', status: { code: 'Ok', message: '' }, startedNs: 10, endedNs: 30 },
    { step: 'Checkpoint', status: { code: 'Ok', message: '' }, startedNs: 30, endedNs: 130 }],
  checkpoint: { id: 4, barrierId: 9, configEpoch: 1, exactlyOnce: false }, gapNs: 5000, skippedInputs: { in: 3, other: 0 }, oldState: 'Stopped',
}, o);

test('Cutover reports read as outcome, failed step, durations and node lists', () => {
  const v = C.cutoverView(report());
  assert.strictEqual(v.ok, true);
  assert.strictEqual(v.downgraded, false);
  assert.deepStrictEqual(plain(v.steps.map(s => [s.step, s.ok, s.ns])), [['Check', true, 20], ['Checkpoint', true, 100]]);
  assert.deepStrictEqual(plain(v.skipped), [['in', 3]]);
  assert.deepStrictEqual(plain(v.carried), ['acc']);
  // Refused at Check: the issues, the failed step, not ok.
  const refused = C.cutoverView(report({
    compatibility: { compatible: false, issues: [{ node: 'acc', message: 'state schema 2 has no migration' }], carried: [], migrated: [], dropped: [], fresh: [] },
    steps: [{ step: 'Check', status: { code: 'FailedPrecondition', message: 'cannot restore' }, startedNs: 1, endedNs: 2 }], checkpoint: null, gapNs: 0, oldState: 'Running',
  }));
  assert.strictEqual(refused.ok, false);
  assert.strictEqual(refused.compatible, false);
  assert.strictEqual(refused.failed.step, 'Check');
  assert.match(refused.failed.error, /FailedPrecondition: cannot restore/);
  // A failed membership change has toRevision 0; a downgraded one mode StopStart.
  assert.strictEqual(C.cutoverView(report({ toRevision: 0 })).ok, false);
  assert.strictEqual(C.cutoverView(report({ mode: 'StopStart' })).downgraded, true);
  assert.strictEqual(C.cutoverView(null), null);
  const membership = C.cutoverView(report({ compatibility: { compatible: true, issues: [], carried: [], migrated: [], dropped: ['cams[d0].count'], fresh: ['cams[d2].count'] } }));
  assert.deepStrictEqual(plain([membership.dropped, membership.fresh]), [['cams[d0].count'], ['cams[d2].count']]);
});

test('A refusal over state compatibility offers the stop/start retry, nothing else does', () => {
  const err = { code: 'FailedPrecondition', message: 'cannot restore' };
  const before = report();
  const after = report({ compatibility: { compatible: false, issues: [{ node: 'acc', message: 'x' }] }, steps: [{ step: 'Check', status: err, startedNs: 50, endedNs: 60 }] });
  assert.strictEqual(C.cutoverDowngradable(err, before, after), true);
  assert.strictEqual(C.cutoverDowngradable(err, null, after), true);
  // The report did not change: refused before the check (an open debug session).
  assert.strictEqual(C.cutoverDowngradable(err, after, plain(after)), false);
  assert.strictEqual(C.cutoverDowngradable({ code: 'NotFound' }, before, after), false);
  assert.strictEqual(C.cutoverDowngradable(err, before, report()), false, 'compatible');
  assert.strictEqual(C.cutoverDowngradable(err, before, { ...after, mode: 'StopStart' }), false, 'already downgraded');
  assert.strictEqual(C.cutoverDowngradable(err, before, null), false);
});

test('Membership forms become deployments.membership arguments', () => {
  const doc = { instances: [{ id: 'plain', subgraph: 's', version: 1 }, { id: 'cams', subgraph: 'chain', version: 2, items: [{ key: 'd0' }, { key: 'd1', params: { count: 5 } }] }] };
  const tpls = C.membershipTemplates(doc);
  assert.deepStrictEqual(plain(tpls), [{ id: 'cams', subgraph: 'chain', version: 2, items: [{ key: 'd0', params: {} }, { key: 'd1', params: { count: 5 } }] }]);
  assert.deepStrictEqual(plain(C.membershipTemplates({ nodes: [] })), []);
  const t = tpls[0];
  assert.deepStrictEqual(plain(C.membershipArgs({ id: 3, remove: ['d0'], add: [{ key: ' d2 ', params: '{"count": 7}' }, { key: '', params: '' }, { key: 'd3', params: '{}' }] }, t)),
    { id: 3, instance: 'cams', add: [{ key: 'd2', params: { count: 7 } }, { key: 'd3' }], remove: ['d0'], allowStopStart: false });
  assert.strictEqual(C.membershipArgs({ id: 3, remove: [], add: [{ key: 'd2' }], allowStopStart: true }, t).allowStopStart, true);
  assert.match(C.membershipArgs({ id: 3, remove: [], add: [] }, t).error, /没有/);
  assert.match(C.membershipArgs({ id: 3, remove: ['zz'] }, t).error, /zz/);
  assert.match(C.membershipArgs({ id: 3, add: [{ key: 'd1' }] }, t).error, /已有/);
  assert.match(C.membershipArgs({ id: 3, add: [{ key: 'x' }, { key: 'x' }] }, t).error, /重复/);
  assert.match(C.membershipArgs({ id: 3, add: [{ key: '', params: '{"a":1}' }] }, t).error, /key/);
  assert.match(C.membershipArgs({ id: 3, add: [{ key: 'x', params: '{' }] }, t).error, /JSON/);
  assert.match(C.membershipArgs({ id: 3, add: [{ key: 'x', params: '[1]' }] }, t).error, /对象/);
  assert.match(C.membershipArgs({ id: 3 }, null).error, /模板/);
});

test('A Main phase offers the device templates of its graph', () => {
  const doc = { instances: [{ id: 'cams', subgraph: 'cam', version: 1, items: [] }, { id: 'one', subgraph: 'x', version: 1 }] };
  assert.deepStrictEqual(plain(C.deviceTemplateChoices(doc, undefined)), ['cams']);
  assert.deepStrictEqual(plain(C.deviceTemplateChoices(doc, 'cams')), ['cams']);
  // A value the graph lacks stays visible (validation reports it); no graph yet: just the value.
  assert.deepStrictEqual(plain(C.deviceTemplateChoices(doc, 'gone')), ['cams', 'gone']);
  assert.deepStrictEqual(plain(C.deviceTemplateChoices(null, 'cams')), ['cams']);
  assert.deepStrictEqual(plain(C.deviceTemplateChoices(null, '')), []);
});

test('A domain update form starts from the current settings of the domain', () => {
  const prefer = { name: 'capture', workers: 2, placement: 'Prefer', qos: 'High', onPlacementFailure: 'DegradeToPrefer', cpu: { requested: [0, 1] } };
  assert.deepStrictEqual(plain(C.domainUpdateForm(prefer)),
    { workers: '2', placement: 'Prefer', qos: 'High', onPlacementFailure: 'DegradeToPrefer', cpus: '0,1', timeoutS: '30' });
  // The form as it starts is a valid update: nothing to change before submitting.
  assert.strictEqual(C.domainUpdateArgs(C.domainUpdateForm(prefer), prefer).domain.onPlacementFailure, 'DegradeToPrefer');
  // An engine without the field in its metrics: the default policy; Automatic: no CPUs.
  const auto = { name: 'work', workers: 1, placement: 'Automatic', qos: 'Default', cpu: { requested: [] } };
  assert.strictEqual(C.domainUpdateForm(auto).onPlacementFailure, 'Fail');
  assert.strictEqual(C.domainUpdateForm(auto).cpus, '');
});

test('Domain update forms become domains.update arguments', () => {
  const capture = { name: 'capture', workers: 1, placement: 'Automatic', qos: 'Default', lowLatency: false };
  assert.deepStrictEqual(plain(C.domainUpdateArgs({ workers: '2', qos: 'High', placement: 'Restrict', onPlacementFailure: 'Fail', cpus: '6, 7,6' }, capture)),
    { domain: { name: 'capture', workers: 2, qos: 'High', placement: 'Restrict', onPlacementFailure: 'Fail', cpus: { logicalCpus: [6, 7] } }, timeoutNs: 30e9 });
  assert.deepStrictEqual(plain(C.domainUpdateArgs({ workers: 3, qos: 'Default', placement: 'Automatic', onPlacementFailure: 'Fail', cpus: '', timeoutS: '5' }, capture)),
    { domain: { name: 'capture', workers: 3, qos: 'Default', placement: 'Automatic', onPlacementFailure: 'Fail' }, timeoutNs: 5e9 });
  // lowLatency cannot change: it is sent as the domain has it.
  assert.strictEqual(C.domainUpdateArgs({ workers: '1', qos: 'Default', placement: 'Automatic', onPlacementFailure: 'Fail' }, { ...capture, lowLatency: true }).domain.lowLatency, true);
  // So is the memory hint (engine.info reports it as `memory`).
  const follow = { numa: 'FollowDomain', onFailure: 'DegradeToPrefer', requested: [0], effectiveBinding: 'Preferred', reasons: [] };
  assert.deepStrictEqual(plain(C.domainUpdateArgs({ workers: '1', qos: 'Default', placement: 'Prefer', onPlacementFailure: 'Fail', cpus: '0' }, { ...capture, memory: follow }).domain.memory),
    { numa: 'FollowDomain', onFailure: 'DegradeToPrefer' });
  assert.deepStrictEqual(plain(C.domainUpdateArgs({ workers: '1', qos: 'Default', placement: 'Automatic', onPlacementFailure: 'Fail' }, { ...capture, memory: { ...follow, numa: 'Node', onFailure: 'Fail', requested: [1] } }).domain.memory),
    { numa: 'Node', node: 1 });
  assert.strictEqual(C.domainUpdateArgs({ workers: '1', qos: 'Default', placement: 'Automatic', onPlacementFailure: 'Fail' }, { ...capture, memory: { ...follow, numa: 'Any' } }).domain.memory, undefined);
  // The default domain takes worker count and QoS only.
  const def = { name: 'default', workers: 4, placement: 'Automatic', qos: 'Default' };
  assert.deepStrictEqual(plain(C.domainUpdateArgs({ workers: '2', qos: 'Low', placement: 'Automatic' }, def)), { domain: { name: 'default', workers: 2, qos: 'Low' }, timeoutNs: 30e9 });
  assert.match(C.domainUpdateArgs({ workers: '2', qos: 'Low', placement: 'Restrict' }, def).error, /default/);
  assert.match(C.domainUpdateArgs({ workers: '0', qos: 'Default' }, capture).error, /Worker/);
  assert.match(C.domainUpdateArgs({ workers: '1.5', qos: 'Default' }, capture).error, /Worker/);
  assert.match(C.domainUpdateArgs({ workers: '1', qos: 'Turbo' }, capture).error, /QoS/);
  assert.match(C.domainUpdateArgs({ workers: '1', qos: 'Default', placement: 'Restrict', onPlacementFailure: 'Fail', cpus: '' }, capture).error, /逻辑 CPU/);
  assert.match(C.domainUpdateArgs({ workers: '1', qos: 'Default', placement: 'Prefer', onPlacementFailure: 'Fail', cpus: 'a' }, capture).error, /逗号/);
  assert.match(C.domainUpdateArgs({ workers: '1', qos: 'Default', placement: 'Automatic', onPlacementFailure: 'Fail', timeoutS: '31' }, capture).error, /超时/);
});

test('Commands for a peer engine carry `engine`, except those a manager never forwards', () => {
  assert.deepStrictEqual(plain(C.engineArgs('deployments.list', {}, 'b')), { engine: 'b' });
  assert.deepStrictEqual(plain(C.engineArgs('deployments.get', { id: 3 }, 'b')), { id: 3, engine: 'b' });
  assert.deepStrictEqual(plain(C.engineArgs('snapshot', undefined, 'b')), { engine: 'b' });
  const args = { id: 3 };
  C.engineArgs('deployments.get', args, 'b');
  assert.deepStrictEqual(args, { id: 3 }, 'the caller\'s object is not changed');
  // The local engine and a single engine: arguments as before (a service without --manage
  // rejects an `engine` member).
  assert.deepStrictEqual(plain(C.engineArgs('deployments.get', { id: 3 }, null)), { id: 3 });
  assert.deepStrictEqual(plain(C.engineArgs('deployments.get', { id: 3 }, 'local')), { id: 3 });
  for (const cmd of ['session', 'tokens.list', 'tokens.create', 'tokens.revoke', 'audit.list', 'artifacts.download', 'engines.list', 'engines.health']) {
    assert.strictEqual(C.forwardable(cmd), false, cmd);
    assert.strictEqual(C.engineArgs(cmd, {}, 'b').engine, undefined, cmd);
  }
  assert.strictEqual(C.forwardable('artifacts.list'), true);
  assert.strictEqual(C.forwardable('events.list'), true);
});

test('engines.list 404 means a single engine; other failures are not swallowed', () => {
  assert.strictEqual(C.enginesFrom({ status: 404 }), null);
  const list = [{ id: 'local', local: true }, { id: 'b' }];
  assert.strictEqual(C.enginesFrom(null, { engines: list }), list);
  assert.throws(() => C.enginesFrom(Object.assign(new Error('x'), { status: 500 })), /x/);
  assert.throws(() => C.enginesFrom(Object.assign(new Error('denied'), { status: 401 })), /denied/);
});

test('502 is the engine\'s problem, 401/403 the caller\'s', () => {
  assert.strictEqual(C.errorScope(502), 'engine');
  assert.strictEqual(C.errorScope(401), 'auth');
  assert.strictEqual(C.errorScope(403), 'auth');
  assert.strictEqual(C.errorScope(0), 'network');
  assert.strictEqual(C.errorScope(503), 'command', 'a peer\'s own Unavailable stays its answer');
  assert.strictEqual(C.errorScope(409), 'command');
});

test('Deep links select an engine with ?engine= and keep other parameters', () => {
  assert.strictEqual(C.engineFromSearch('?engine=b'), 'b');
  assert.strictEqual(C.engineFromSearch('engine=line_B.2-x'), 'line_B.2-x');
  assert.strictEqual(C.engineFromSearch(''), null);
  assert.strictEqual(C.engineFromSearch('?engine=local'), null);
  assert.strictEqual(C.engineFromSearch('?engine='), null);
  assert.strictEqual(C.engineFromSearch('?engine=a%20b'), null, 'not a manifest ID');
  assert.strictEqual(C.engineFromSearch('?engine=' + 'x'.repeat(65)), null);
  assert.strictEqual(C.engineSearch('', 'b'), '?engine=b');
  assert.strictEqual(C.engineSearch('?engine=b', 'c'), '?engine=c');
  assert.strictEqual(C.engineSearch('?engine=b', 'local'), '');
  assert.strictEqual(C.engineSearch('?x=1&engine=b', null), '?x=1');
});

test('A peer allows what both the manager and the manager\'s token there allow', () => {
  const admin = ['read', 'operate', 'configure', 'publish', 'debug', 'admin', 'record'];
  assert.deepStrictEqual(plain(C.effectivePerms(admin, 'operate')), ['read', 'operate']);
  // The debug role holds record, split from debug (E14).
  assert.deepStrictEqual(plain(C.effectivePerms(admin, 'debug')), ['read', 'debug', 'record']);
  assert.deepStrictEqual(plain(C.effectivePerms(['read', 'record'], 'debug')), ['read', 'record']);
  assert.deepStrictEqual(plain(C.effectivePerms(['read', 'operate'], 'admin')), ['read', 'operate']);
  assert.deepStrictEqual(plain(C.effectivePerms(['read', 'debug'], 'publish')), ['read']);
  assert.deepStrictEqual(plain(C.effectivePerms(admin, null)), admin, 'unknown role: the services decide');
});

test('Overview counts deployments by state and Runs in progress', () => {
  const s = C.engineSummary({ deployments: [{ progress: { state: 'Running' } }, { progress: { state: 'Running' } }, { progress: { state: 'Stopped' } }], runs: [{ done: true }, { done: false }] });
  assert.deepStrictEqual(plain(s), { deployments: 3, states: { Running: 2, Stopped: 1 }, runs: 2, activeRuns: 1 });
  assert.deepStrictEqual(plain(C.engineSummary(null)), { deployments: 0, states: {}, runs: 0, activeRuns: 0 });
});

test('Warmup reports show state, percentage and times; no report is Unknown', () => {
  assert.deepStrictEqual(plain(C.warmupView({ state: 'Running', estimatedNs: 2e9, done: 1, total: 4, fraction: 0.25, elapsedNs: 5e8 })),
    { state: 'Running', label: '预热中', pct: 25, text: '25%（1/4） · 已用 500 ms · 预计 2.00 s' });
  assert.deepStrictEqual(plain(C.warmupView({ state: 'Running', estimatedNs: 0, done: 3, total: 0, fraction: null, elapsedNs: 1e9 })),
    { state: 'Running', label: '预热中', pct: null, text: '已完成 3 项 · 已用 1.00 s' });
  assert.strictEqual(C.warmupView({ state: 'Done', estimatedNs: 0, done: 4, total: 4, fraction: 1, elapsedNs: 2e9 }).text, '100%（4/4） · 用时 2.00 s');
  assert.deepStrictEqual(plain(C.warmupView({ state: 'Unknown', estimatedNs: 0, done: 0, total: 0, fraction: null, elapsedNs: 0 })),
    { state: 'Unknown', label: '未上报', pct: null, text: '' });
  assert.strictEqual(C.warmupView(undefined).state, 'Unknown');
});

test('Running warmups: the latest report of each node of the graph, newer than the deploy started', () => {
  const ev = (sequence, node, state, graph = 'scan') => ({ kind: 'WarmupProgress', sequence, graph, node, warmup: { state, done: sequence, total: 10, fraction: sequence / 10, estimatedNs: 0, elapsedNs: 1e6 } });
  const events = [ev(1, 'old', 'Running'), ev(5, 'a', 'Running'), ev(6, 'b', 'Running'), ev(7, 'a', 'Done'), ev(8, 'c', 'Running', 'other'), ev(9, 'b', 'Running'), { kind: 'Alert', sequence: 10, graph: 'scan' }];
  assert.deepStrictEqual(plain(C.runningWarmups(events, 'scan', 4).map(r => [r.node, r.sequence, r.pct])), [['b', 9, 90]]);
  assert.deepStrictEqual(plain(C.runningWarmups(events, 'scan', 0).map(r => r.node)), ['old', 'b']);
  assert.deepStrictEqual(plain(C.runningWarmups([], 'scan', 0)), []);
});

// ---- status overview (FR-WEB-042) ----
const mnode = (id, o = {}) => Object.assign({ id, typeId: 'fe.x', domain: 'default', errors: 0, errorsRate: 0, inFlight: 0, activationsRate: 0, p95Ns: 0, threads: [], warmup: { state: 'Unknown' } }, o);
const medge = (id, o = {}) => Object.assign({ id, policy: 'Block', maxPackets: 10, depth: 0, pushedRate: 0, droppedRate: 0, backpressureRate: 0 }, o);
const sample = (nodes, edges) => ({ nodes: Object.fromEntries(nodes.map(n => [n.id, n])), edges: Object.fromEntries(edges.map(e => [e.id, e])) });

test('node status: failing beats faulted beats warming beats active beats idle', () => {
  assert.strictEqual(C.nodeStatus(mnode('a')), 'idle');
  assert.strictEqual(C.nodeStatus(mnode('a', { inFlight: 1 })), 'active');
  assert.strictEqual(C.nodeStatus(mnode('a', { activationsRate: 30 })), 'active');
  assert.strictEqual(C.nodeStatus(mnode('a', { warmup: { state: 'Running' }, activationsRate: 30 })), 'warming');
  assert.strictEqual(C.nodeStatus(mnode('a', { warmup: { state: 'Done' } })), 'idle');
  assert.strictEqual(C.nodeStatus(mnode('a', { errors: 3, activationsRate: 30, warmup: { state: 'Running' } })), 'faulted');
  assert.strictEqual(C.nodeStatus(mnode('a', { errors: 3, errorsRate: 0.5 })), 'failing');
  assert.strictEqual(C.nodeStatus(mnode('a', { warmup: { state: 'Failed' } })), 'failing');
  assert.strictEqual(C.nodeStatus({ id: 'bare' }), 'idle');
});

test('edge status: drops, back-pressure, near-full queue, else ok', () => {
  assert.strictEqual(C.edgeStatus(medge('e')), 'ok');
  assert.strictEqual(C.edgeStatus(medge('e', { depth: 7 })), 'ok');
  assert.strictEqual(C.edgeStatus(medge('e', { depth: 8 })), 'full');
  assert.strictEqual(C.edgeStatus(medge('e', { maxPackets: 0, depth: 8 })), 'ok');
  assert.strictEqual(C.edgeStatus(medge('e', { depth: 10, backpressureRate: 1e8 })), 'backpressured');
  assert.strictEqual(C.edgeStatus(medge('e', { backpressureRate: 9.9e6 })), 'ok');
  assert.strictEqual(C.edgeStatus(medge('e', { backpressureRate: 1e7 })), 'backpressured');
  assert.strictEqual(C.edgeStatus(medge('e', { backpressureRate: 1e8, droppedRate: 2 })), 'dropping');
  // Coalesce merges are not drops, but the edge is no longer "ok" (B3-D1).
  assert.strictEqual(C.edgeStatus(medge('e', { policy: 'Coalesce', depth: 2, coalescedRate: 136 })), 'coalescing');
  assert.strictEqual(C.edgeStatus(medge('e', { depth: 10, coalescedRate: 136 })), 'coalescing');
  assert.strictEqual(C.edgeStatus(medge('e', { backpressureRate: 1e8, coalescedRate: 1 })), 'backpressured');
  assert.strictEqual(C.edgeStatus(medge('e', { droppedRate: 1, coalescedRate: 1 })), 'dropping');
});

test('status overview counts, sorts worst first and totals threads and rates', () => {
  const m = sample([mnode('c'), mnode('b', { activationsRate: 5, threads: [{ name: 't' }, { name: 'u' }] }), mnode('a', { errors: 1 }), mnode('d', { errorsRate: 1 }), mnode('w', { warmup: { state: 'Running' } })],
    [medge('e1', { pushedRate: 10 }), medge('e2', { backpressureRate: 5e8, pushedRate: 20 }), medge('e3', { backpressureRate: 1e8 }), medge('e4', { droppedRate: 4, pushedRate: 1 }), medge('e5', { depth: 9 })]);
  const ov = C.statusOverview(m);
  assert.deepStrictEqual(plain(ov.nodes.map(x => x.id)), ['d', 'a', 'w', 'b', 'c']);
  assert.deepStrictEqual(plain(ov.nodeCounts), { failing: 1, faulted: 1, warming: 1, active: 1, idle: 1 });
  assert.deepStrictEqual(plain(ov.edges.map(x => x.id)), ['e4', 'e2', 'e3', 'e5', 'e1']);
  assert.deepStrictEqual(plain(ov.edgeCounts), { dropping: 1, backpressured: 2, coalescing: 0, full: 1, ok: 1 });
  assert.strictEqual(ov.threads, 2);
  assert.strictEqual(ov.pushedRate, 31);
  assert.strictEqual(ov.droppedRate, 4);
});

test('status overview of no metrics is empty with zero counts', () => {
  for (const m of [null, undefined, {}, { nodes: {}, edges: {} }]) {
    const ov = C.statusOverview(m);
    assert.deepStrictEqual(plain([ov.nodes, ov.edges, ov.threads]), [[], [], 0]);
    assert.strictEqual(Object.values(ov.nodeCounts).reduce((a, b) => a + b, 0), 0);
  }
});

test('node filter: problems only, warming only, ID search, and big graphs open on problems', () => {
  const ov = C.statusOverview(sample([mnode('cam-1'), mnode('cam-2', { errors: 2 }), mnode('Fuse', { warmup: { state: 'Running' } }), mnode('z', { errorsRate: 3 })], []));
  const ids = f => plain(C.filterNodes(ov.nodes, f.filter, f.q).map(x => x.id));
  assert.deepStrictEqual(ids({ filter: 'all' }), ['z', 'cam-2', 'Fuse', 'cam-1']);
  assert.deepStrictEqual(ids({ filter: 'problem' }), ['z', 'cam-2']);
  assert.deepStrictEqual(ids({ filter: 'warming' }), ['Fuse']);
  assert.deepStrictEqual(ids({ filter: 'all', q: ' CAM' }), ['cam-2', 'cam-1']);
  assert.deepStrictEqual(ids({ filter: 'problem', q: 'cam-1' }), []);
  assert.strictEqual(C.defaultNodeFilter(C.OVERVIEW_BIG), 'all');
  assert.strictEqual(C.defaultNodeFilter(C.OVERVIEW_BIG + 1), 'problem');
});

test('edge filter keeps the edges with something to report', () => {
  const ov = C.statusOverview(sample([], [medge('ok'), medge('bp', { backpressureRate: 1e7 }), medge('full', { depth: 10 })]));
  assert.deepStrictEqual(plain(C.filterEdges(ov.edges, false).map(x => x.id)), ['bp', 'full']);
  assert.deepStrictEqual(plain(C.filterEdges(ov.edges, true).map(x => x.id)), ['bp', 'full', 'ok']);
});

test('500 nodes: healthy graph summarises to counts, the problem filter lists only the bad few', () => {
  const nodes = [], edges = [];
  for (let i = 0; i < 500; i++) nodes.push(mnode(`n${i}`, { activationsRate: i % 7 ? 10 : 0, errors: i === 42 ? 1 : 0, errorsRate: i === 7 ? 1 : 0 }));
  for (let i = 1; i < 500; i++) edges.push(medge(`n${i - 1}->n${i}`, { pushedRate: 10, backpressureRate: i === 100 ? 1e7 : 0 }));
  const ov = C.statusOverview(sample(nodes, edges));
  assert.strictEqual(ov.nodes.length, 500);
  assert.strictEqual(C.defaultNodeFilter(ov.nodes.length), 'problem');
  assert.deepStrictEqual(plain(C.filterNodes(ov.nodes, 'problem').map(x => x.id)), ['n7', 'n42']);
  assert.deepStrictEqual(plain(C.filterEdges(ov.edges, false).map(x => x.id)), ['n99->n100']);
  assert.strictEqual(ov.pushedRate, 4990);
});

test('recent alerts: warnings and errors of the scope, newest first, limited', () => {
  const ev = (sequence, o) => Object.assign({ sequence, kind: 'Alert', severity: 'WARN' }, o);
  const events = [ev(1, { graph: 'g' }), ev(2, { graph: 'other' }), ev(3, { kind: 'RunStateChanged', severity: 'INFO', graph: 'g' }), ev(4, { kind: 'WarmupProgress', graph: 'g' }),
    ev(5, { kind: 'RunPlan', severity: 'ERROR', planRunId: 7 }), ev(6, { runId: 9, severity: 'ERROR' }), ev(7, { graph: 'g' })];
  assert.deepStrictEqual(plain(C.recentAlerts(events, { graph: 'g', runId: 9, planRunId: 7 }, 10).map(e => e.sequence)), [7, 6, 5, 4, 1]);
  assert.deepStrictEqual(plain(C.recentAlerts(events, { graph: 'g' }, 2).map(e => e.sequence)), [7, 4]);
  assert.deepStrictEqual(plain(C.recentAlerts(events, {}, 10)), []);
  assert.deepStrictEqual(plain(C.recentAlerts([], { graph: 'g' }, 8)), []);
  assert.strictEqual(C.isAlert({ kind: 'RunStateChanged', severity: 'INFO' }), false);
});

test('run phases: the latest report of each phase; the current phase without one is Running', () => {
  const rp = (sequence, planRunId, phase, state, attempt = 1) => ({ kind: 'RunPlan', sequence, planRunId, runEvent: { phase, state, attempt, kind: 'PhaseState' } });
  const events = [rp(1, 3, 'Prepare', 'Running'), rp(2, 3, 'Prepare', 'Succeeded'), rp(3, 4, 'Prepare', 'Failed'), rp(4, 3, 'Main', 'Running', 2), { kind: 'RunPlan', sequence: 5, planRunId: 3 }];
  const ph = C.runPhases(events, { id: 3, currentPhase: 'Main' });
  assert.deepStrictEqual(plain(ph.map(p => [p.kind, p.state])), [['Prepare', 'Succeeded'], ['Main', 'Running'], ['Finalize', '—'], ['Cleanup', '—']]);
  assert.strictEqual(ph[1].ev.attempt, 2);
  assert.deepStrictEqual(plain(C.runPhases([], { id: 3, currentPhase: 'Finalize' }).map(p => p.state)), ['—', '—', 'Running', '—']);
  // Phases that began before the page loaded have no event: flagged, not shown as not started.
  assert.deepStrictEqual(plain(C.runPhases([], { id: 3, currentPhase: 'Finalize' }).map(p => p.unseen)), [true, true, false, false]);
  assert.deepStrictEqual(plain(C.runPhases([], { id: 3, currentPhase: null, done: true }).map(p => p.unseen)), [true, true, true, false]);
  assert.deepStrictEqual(plain(C.runPhases([], { id: 3, currentPhase: 'Prepare' }).map(p => p.unseen)), [false, false, false, false]);
  assert.deepStrictEqual(plain(ph.map(p => p.unseen)), [false, false, false, false]);
  // The graph of each planned phase (runs.get `phases`); none for a phase the plan omits.
  assert.deepStrictEqual(plain(ph.map(p => p.graph)), [null, null, null, null]);
  const planned = C.runPhases([], { id: 3, currentPhase: 'Main', phases: [{ phase: 'Main', graph: 'scan', graphRevision: 4 }, { phase: 'Finalize', graph: 'counting', graphRevision: 5 }] });
  assert.deepStrictEqual(plain(planned.map(p => p.graph)), [null, 'scan', 'counting', null]);
});

test('the overview opens on the newest running Run and the first running deployment', () => {
  assert.strictEqual(C.pickRun([]), null);
  assert.strictEqual(C.pickRun([{ id: 1, done: false }, { id: 3, done: true }, { id: 2, done: false }]).id, 2);
  assert.strictEqual(C.pickRun(new Map([[1, { id: 1, done: true }], [4, { id: 4, done: true }]]).values()).id, 4);
  const dep = (id, state) => ({ id, progress: { state } });
  assert.strictEqual(C.pickDeployment([]), null);
  assert.strictEqual(C.pickDeployment([dep(5, 'Paused'), dep(3, 'Stopped'), dep(4, 'Running')]).id, 4);
  assert.strictEqual(C.pickDeployment([dep(5, 'Paused'), dep(3, 'Stopped')]).id, 3);
});

test('Finalize and Cleanup of a finished Run can be rerun, the rest is refused with a reason', () => {
  const done = outcome => ({ id: 7, done: true, outcome });
  assert.strictEqual(C.rerunGate(done('Succeeded'), 'Finalize'), null);
  assert.strictEqual(C.rerunGate(done('MainSucceededFinalizeFailed'), 'Finalize'), null);
  assert.strictEqual(C.rerunGate(done('Canceled'), 'Finalize'), null);
  assert.strictEqual(C.rerunGate(done('MainFailed'), 'Cleanup'), null);
  assert.match(C.rerunGate(done('MainFailed'), 'Finalize'), /Main 未成功/);
  assert.match(C.rerunGate(done('PrepareFailed'), 'Finalize'), /Prepare 未成功/);
  assert.match(C.rerunGate({ id: 7, done: false, outcome: 'Running' }, 'Cleanup'), /尚未结束/);
  assert.match(C.rerunGate(null, 'Finalize'), /尚未结束/);
  assert.match(C.rerunGate(done('Succeeded'), 'Main'), /不能单独重跑/);
  assert.deepStrictEqual(Array.from(C.RERUN_PHASES), ['Finalize', 'Cleanup']);
});

test('metrics are stale after three missed polls', () => {
  assert.strictEqual(C.metricsStale(10000, 12999), false);
  assert.strictEqual(C.metricsStale(10000, 13001), true);
  assert.strictEqual(C.metricsStale(0, 5), true);
});

test('A metrics answer becomes a sample keyed by ID with per-second rates', () => {
  const rates = new C.Rates(10);
  const answer = (activations, pushed) => ({
    nodes: [{ id: 'a', activations, errors: 0, latency: { p50Ns: 1, p95Ns: 2, p99Ns: 3 } }],
    edges: [{ id: 'a.out->b.in', pushed, dropped: 0, coalesced: pushed * 2, backpressureNs: 0 }],
  });
  const first = C.metricsSample(answer(10, 4), rates, 1000);
  assert.strictEqual(first.nodes.a.p95Ns, 2);
  assert.strictEqual(first.nodes.a.activationsRate, 0);
  const second = C.metricsSample(answer(30, 14), rates, 3000);
  assert.strictEqual(second.nodes.a.activationsRate, 10);
  assert.strictEqual(second.edges['a.out->b.in'].pushedRate, 5);
  assert.strictEqual(second.edges['a.out->b.in'].pushed, 14);
  assert.strictEqual(second.edges['a.out->b.in'].coalescedRate, 10);
  assert.strictEqual(second.edges['a.out->b.in'].coalesced, 28);
  const empty = C.metricsSample({ nodes: [], edges: [] }, rates, 4000);
  assert.deepStrictEqual([Object.keys(empty.nodes), Object.keys(empty.edges)], [[], []]);
});

test('Run phase metrics are polled while the Run runs, and restart with each phase instance', () => {
  assert.strictEqual(C.runMetricsTarget(null), null);
  assert.strictEqual(C.runMetricsTarget({ id: 4, done: true }), null);
  assert.strictEqual(C.runMetricsTarget({ id: 4, done: false }), 4);
  assert.strictEqual(C.phaseInstanceKey(null), null);
  assert.strictEqual(C.phaseInstanceKey({ phase: null, attempt: null, graphRevision: null, nodes: [], edges: [] }), null);
  const main = C.phaseInstanceKey({ phase: 'Main', attempt: 1, graphRevision: 9 });
  assert.notStrictEqual(main, C.phaseInstanceKey({ phase: 'Main', attempt: 2, graphRevision: 9 }));
  assert.notStrictEqual(main, C.phaseInstanceKey({ phase: 'Finalize', attempt: 1, graphRevision: 9 }));
  assert.strictEqual(main, C.phaseInstanceKey({ phase: 'Main', attempt: 1, graphRevision: 9 }));
});

test('Run controls follow the engine run state machine in every RunState', () => {
  // [state, start, pause, resume, drain, stop (Graceful)] from engine.h GraphInstance run control.
  const rows = [
    ['Idle', 1, 0, 0, 0, 0],
    ['Starting', 0, 0, 0, 0, 1],
    ['Running', 0, 1, 0, 1, 1],
    ['Pausing', 0, 0, 1, 1, 1],
    ['Paused', 0, 0, 1, 1, 1],
    ['Draining', 0, 1, 1, 0, 1],
    ['Drained', 0, 1, 1, 0, 1],
    ['Stopping', 0, 0, 0, 0, 0],
    ['Completed', 1, 0, 0, 0, 0],
    ['Cancelled', 1, 0, 0, 0, 0],
    ['Aborted', 1, 0, 0, 0, 0],
    ['Failed', 1, 0, 0, 0, 0],
  ];
  for (const [state, start, pause, resume, drain, stop] of rows) {
    assert.deepStrictEqual(JSON.parse(JSON.stringify(C.runControls(state, 'Graceful'))),
      { start: !!start, pause: !!pause, resume: !!resume, drain: !!drain, stop: !!stop }, state);
  }
  // A stop in Stopping may only escalate.
  assert.strictEqual(C.runControls('Stopping', 'Immediate').stop, true);
  assert.strictEqual(C.runControls('Stopping', 'Abort').stop, true);
  assert.strictEqual(C.runControls('Drained', 'Abort').stop, true);
  assert.strictEqual(C.runControls('Idle', 'Abort').stop, false);
});

test('Documents compare equal whatever their key order', () => {
  assert.strictEqual(C.canonicalJson({ b: 1, a: [{ y: 2, x: null }] }), C.canonicalJson({ a: [{ x: null, y: 2 }], b: 1 }));
  assert.notStrictEqual(C.canonicalJson({ nodes: [{ id: 'a' }, { id: 'b' }] }), C.canonicalJson({ nodes: [{ id: 'null_sink1' }] }));
  assert.notStrictEqual(C.canonicalJson({ a: 1 }), C.canonicalJson({ a: '1' }));
  assert.strictEqual(C.canonicalJson('x'), '"x"');
  // What JSON.stringify sends (and the service stores) for a member left undefined by an editor.
  const edited = { nodes: [{ id: 'a', config: undefined }] };
  assert.strictEqual(C.canonicalJson(edited), C.canonicalJson(JSON.parse(JSON.stringify(edited))));
});

test('The timeline retries an active recording it cannot read yet, with a bounded back-off', () => {
  const rec = { active: true, name: 'r1' };
  const dataLoss = { status: 500, code: 'DataLoss' };
  assert.deepStrictEqual([0, 1, 2, 3, 4].map(n => C.tlRetryDelay(dataLoss, n, rec, 'r1')), [250, 500, 1000, 2000, 2000]);
  assert.strictEqual(C.tlRetryDelay(dataLoss, 0, rec, ''), 250);  // the active or last recording
  assert.strictEqual(C.tlRetryDelay({ status: 0 }, 0, rec, 'r1'), 250);  // connection lost
  assert.strictEqual(C.tlRetryDelay(dataLoss, C.TL_RETRIES, rec, 'r1'), null);
  assert.strictEqual(C.tlRetryDelay({ status: 404 }, 0, rec, 'r1'), null);
  assert.strictEqual(C.tlRetryDelay({ status: 403 }, 0, rec, 'r1'), null);
  assert.strictEqual(C.tlRetryDelay(dataLoss, 0, { active: false, name: 'r1' }, 'r1'), null);
  assert.strictEqual(C.tlRetryDelay(dataLoss, 0, null, 'r1'), null);
  assert.strictEqual(C.tlRetryDelay(dataLoss, 0, rec, 'older'), null);  // a finished recording
  let total = 0;
  for (let n = 0; C.tlRetryDelay(dataLoss, n, rec, 'r1') != null; n++) total += C.tlRetryDelay(dataLoss, n, rec, 'r1');
  assert.ok(total >= 5000 && total <= 15000, String(total));
});

if (failures) { console.log(`${failures} failed`); process.exit(1); }
console.log('all passed');
