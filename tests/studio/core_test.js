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

if (failures) { console.log(`${failures} failed`); process.exit(1); }
console.log('all passed');
