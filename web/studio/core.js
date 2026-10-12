/* FlowEngine Web Studio: logic without the DOM (event stream parsing, resynchronization,
   graph layout, collapsing, culling, metric rates). Loaded before studio.js; Node runs it
   too (tests/studio/core_test.js). */
'use strict';

(function (root) {
  /* ---------- Server-Sent Events (fetch stream) ---------- */

  // Incremental text/event-stream parser: push() decoded text, get complete events.
  // Comment lines (": keepalive") count as activity but produce no event.
  class SseParser {
    constructor() { this.buf = ''; this.reset(); this.retry = 0; }
    reset() { this.id = null; this.event = ''; this.data = []; }
    push(text) {
      this.buf += text;
      const out = [];
      for (;;) {
        const m = /\r\n|\r|\n/.exec(this.buf);
        // A CR at the end may be the first half of a CRLF split across chunks.
        if (!m || (m[0] === '\r' && m.index === this.buf.length - 1)) break;
        const line = this.buf.slice(0, m.index);
        this.buf = this.buf.slice(m.index + m[0].length);
        if (line === '') {
          if (this.data.length) out.push({ id: this.id, event: this.event || 'message', data: this.data.join('\n') });
          this.reset();
          continue;
        }
        if (line[0] === ':') continue;
        const colon = line.indexOf(':');
        const field = colon < 0 ? line : line.slice(0, colon);
        let value = colon < 0 ? '' : line.slice(colon + 1);
        if (value[0] === ' ') value = value.slice(1);
        if (field === 'data') this.data.push(value);
        else if (field === 'event') this.event = value;
        else if (field === 'id') this.id = value;
        else if (field === 'retry' && /^\d+$/.test(value)) this.retry = Number(value);
      }
      return out;
    }
  }

  // Event sequence bookkeeping of docs/control-api.md "Resynchronization": a snapshot sets
  // the sequence (assigned, never maxed: a restarted service counts from 0 again); events
  // at or below it are already reflected and skipped.
  class EventSync {
    constructor() { this.last = 0; this.synced = false; }
    snapshot(sequence) { this.last = sequence; this.synced = true; }
    lost() { this.synced = false; }
    accept(event) {
      if (!this.synced || !(event.sequence > this.last)) return false;
      this.last = event.sequence;
      return true;
    }
  }

  /* ---------- graph documents ---------- */

  // "node.port" -> ["node", "port"] (node IDs have no '.').
  function splitRef(ref) {
    const i = String(ref).indexOf('.');
    return i < 0 ? [String(ref), ''] : [ref.slice(0, i), ref.slice(i + 1)];
  }
  // The metric ID of an edge (deployments.metrics): "from->to".
  const edgeKey = e => `${e.from}->${e.to}`;

  // Collapse groups: node IDs sharing the part before the first '-' ("cam1-undistort",
  // "cam1-detect"). IDs without '-' are never grouped.
  function groupOf(id) {
    const i = id.indexOf('-');
    return i > 0 ? id.slice(0, i) : null;
  }
  function groups(nodes) {
    const by = new Map();
    for (const n of nodes) {
      const g = groupOf(n.id);
      if (g) (by.get(g) || by.set(g, []).get(g)).push(n.id);
    }
    for (const [g, ids] of by) if (ids.length < 2) by.delete(g);
    return by;
  }

  // The graph as drawn: nodes of a collapsed group become one node "group:<name>", edges
  // between visible items are kept once, edges inside a group are dropped.
  function collapse(doc, collapsed) {
    const gs = groups(doc.nodes || []);
    const owner = new Map();
    for (const [g, ids] of gs) if (collapsed.has(g)) for (const id of ids) owner.set(id, 'group:' + g);
    const nodes = [];
    const seen = new Set();
    for (const n of doc.nodes || []) {
      const o = owner.get(n.id);
      if (!o) { nodes.push({ id: n.id, node: n }); continue; }
      if (seen.has(o)) continue;
      seen.add(o);
      const g = o.slice(6);
      nodes.push({ id: o, group: g, members: gs.get(g) });
    }
    const edges = [];
    const keys = new Set();
    for (const e of doc.edges || []) {
      const [fn, fp] = splitRef(e.from);
      const [tn, tp] = splitRef(e.to);
      const a = owner.get(fn) || fn, b = owner.get(tn) || tn;
      if (a === b && owner.has(fn)) continue;
      const collapsedEnd = owner.has(fn) || owner.has(tn);
      const key = collapsedEnd ? `${a}->${b}` : edgeKey(e);
      if (keys.has(key)) continue;
      keys.add(key);
      edges.push({ key, from: a, fromPort: owner.has(fn) ? '' : fp, to: b, toPort: owner.has(tn) ? '' : tp, edge: collapsedEnd ? null : e });
    }
    return { nodes, edges, groups: gs };
  }

  // Layered layout: longest path from the sources (nodes in cycles go after their placed
  // predecessors), then barycenter ordering sweeps inside each layer. `height(id)` is the
  // node's drawn height. Returns Map id -> {x, y, layer}.
  function layout(nodes, edges, height, opts) {
    const o = Object.assign({ colW: 280, gapY: 28, sweeps: 4 }, opts || {});
    const ids = nodes.map(n => n.id);
    const preds = new Map(ids.map(id => [id, []]));
    const succs = new Map(ids.map(id => [id, []]));
    for (const e of edges) {
      if (!preds.has(e.to) || !succs.has(e.from) || e.from === e.to) continue;
      preds.get(e.to).push(e.from);
      succs.get(e.from).push(e.to);
    }
    const layer = new Map();
    const indeg = new Map(ids.map(id => [id, preds.get(id).length]));
    let queue = ids.filter(id => indeg.get(id) === 0);
    const placed = new Set();
    const visit = q => {
      for (let i = 0; i < q.length; i++) {
        const id = q[i];
        placed.add(id);
        if (!layer.has(id)) layer.set(id, 0);
        for (const s of succs.get(id)) {
          layer.set(s, Math.max(layer.get(s) || 0, layer.get(id) + 1));
          indeg.set(s, indeg.get(s) - 1);
          if (indeg.get(s) === 0) q.push(s);
        }
      }
    };
    visit(queue);
    // Cycles: start each remaining node after its placed predecessors.
    for (const id of ids) {
      if (placed.has(id)) continue;
      let l = 0;
      for (const p of preds.get(id)) if (placed.has(p)) l = Math.max(l, layer.get(p) + 1);
      layer.set(id, l);
      indeg.set(id, 0);
      queue = [id];
      visit(queue);
    }
    const layers = [];
    for (const id of ids) (layers[layer.get(id)] = layers[layer.get(id)] || []).push(id);
    for (let i = 0; i < layers.length; i++) if (!layers[i]) layers[i] = [];
    const pos = new Map();
    const index = () => layers.forEach(l => l.forEach((id, i) => pos.set(id, i)));
    index();
    const bary = (id, nb) => {
      const ns = nb.get(id).filter(x => pos.has(x));
      return ns.length ? ns.reduce((s, x) => s + pos.get(x), 0) / ns.length : pos.get(id);
    };
    for (let s = 0; s < o.sweeps; s++) {
      const down = s % 2 === 0;
      const order = down ? layers.slice(1) : layers.slice(0, -1).reverse();
      for (const l of order) {
        const b = new Map(l.map(id => [id, bary(id, down ? preds : succs)]));
        l.sort((x, y) => b.get(x) - b.get(y));
        l.forEach((id, i) => pos.set(id, i));
      }
    }
    // Rows: the first layer stacks; later nodes sit level with their predecessors' mean
    // where that does not overlap the node above.
    const out = new Map();
    layers.forEach((l, li) => {
      let cursor = 0;
      for (const id of l) {
        const ps = preds.get(id).map(p => out.get(p)).filter(p => p && p.layer < li);
        const want = ps.length ? ps.reduce((a, p) => a + p.y, 0) / ps.length : cursor;
        const y = Math.max(cursor, want);
        out.set(id, { x: li * o.colW, y, layer: li });
        cursor = y + height(id) + o.gapY;
      }
    });
    return out;
  }

  // Items whose box intersects the view rectangle (graph coordinates), with a margin.
  function cull(boxes, view, margin) {
    const m = margin || 0;
    const x0 = view.x - m, y0 = view.y - m, x1 = view.x + view.w + m, y1 = view.y + view.h + m;
    const out = [];
    for (const b of boxes) if (b.x < x1 && b.x + b.w > x0 && b.y < y1 && b.y + b.h > y0) out.push(b);
    return out;
  }

  /* ---------- metrics (FR-WEB-070) ---------- */

  // Turns polled counters into per-second rates and keeps a bounded history per key
  // (one point per poll: the browser holds aggregates, never per-packet data).
  class Rates {
    constructor(points) { this.points = points || 120; this.prev = new Map(); this.hist = new Map(); }
    clear() { this.prev.clear(); this.hist.clear(); }
    // counters: {key: {name: number}}; returns {key: {name: perSecond}}.
    sample(tMs, counters) {
      const out = {};
      for (const key of Object.keys(counters)) {
        const cur = counters[key];
        const p = this.prev.get(key);
        const r = {};
        for (const k of Object.keys(cur)) {
          const dt = p ? (tMs - p.t) / 1000 : 0;
          // A counter that went down was reset (a new run): no rate for this sample.
          r[k] = p && dt > 0 && cur[k] >= p.v[k] ? (cur[k] - p.v[k]) / dt : 0;
        }
        this.prev.set(key, { t: tMs, v: cur });
        let h = this.hist.get(key);
        if (!h) this.hist.set(key, (h = []));
        h.push(r);
        if (h.length > this.points) h.shift();
        out[key] = r;
      }
      return out;
    }
    history(key) { return this.hist.get(key) || []; }
  }

  // One page of `items`: {items, page, pages}.
  function page(items, n, size) {
    const pages = Math.max(1, Math.ceil(items.length / size));
    const p = Math.min(Math.max(0, n), pages - 1);
    return { items: items.slice(p * size, (p + 1) * size), page: p, pages };
  }

  /* ---------- formatting ---------- */

  function fmtNs(ns) {
    const v = Number(ns) || 0;
    if (v >= 1e9) return (v / 1e9).toFixed(2) + ' s';
    if (v >= 1e6) return (v / 1e6).toFixed(v >= 1e8 ? 0 : 1) + ' ms';
    if (v >= 1e3) return (v / 1e3).toFixed(0) + ' µs';
    return v.toFixed(0) + ' ns';
  }
  function fmtRate(v) {
    const x = Number(v) || 0;
    if (x >= 1e6) return (x / 1e6).toFixed(1) + 'M/s';
    if (x >= 1e3) return (x / 1e3).toFixed(1) + 'k/s';
    return x.toFixed(x >= 10 || x === 0 ? 0 : 1) + '/s';
  }
  function fmtBytes(v) {
    const x = Number(v) || 0;
    if (x >= 1 << 30) return (x / (1 << 30)).toFixed(1) + ' GiB';
    if (x >= 1 << 20) return (x / (1 << 20)).toFixed(1) + ' MiB';
    if (x >= 1 << 10) return (x / (1 << 10)).toFixed(1) + ' KiB';
    return x + ' B';
  }
  function fmtCount(v) {
    const x = Number(v) || 0;
    return x >= 1e6 ? (x / 1e6).toFixed(1) + 'M' : x >= 1e4 ? (x / 1e3).toFixed(1) + 'k' : String(x);
  }

  /* ---------- recording timeline (FR-WEB-061) ---------- */

  // Lanes and the entry kinds of recording.timeline (docs/control-api.md).
  const TL_KINDS = ['phase', 'packet', 'error', 'barrier', 'config', 'operation', 'event', 'marker'];

  // The timeline kind of a live event (as the service classifies recorded ones).
  function tlClassify(ev) {
    const error = !!(ev.error && ev.error.code && ev.error.code !== 'Ok') || ev.severity === 'ERROR';
    const kind = { ConfigCommitted: 'config', Operation: 'operation', RunPlan: 'phase', RunStateChanged: 'phase', Checkpoint: 'barrier' }[ev.kind];
    return { kind: kind || (error ? 'error' : 'event'), error };
  }
  // A live event as a timeline entry.
  function tlFromEvent(ev) {
    const c = tlClassify(ev);
    return { sequence: ev.sequence, timeNs: ev.timeNs, kind: c.kind, error: c.error, entry: 'Timeline', event: ev, live: true };
  }
  // Whether `entry` passes the kind filter (a Set; empty = all); errors match "error".
  const tlWanted = (entry, kinds) => !kinds.size || kinds.has(entry.kind) || (entry.error && kinds.has('error'));

  // Zooms window {t0, t1} by `factor` (< 1 zooms in) around the point at fraction `at` of
  // its width, kept inside `bounds` and no narrower than `minSpan`.
  function tlZoom(win, factor, at, bounds, minSpan) {
    const span = win.t1 - win.t0;
    const full = bounds.t1 - bounds.t0;
    const next = Math.min(full, Math.max(minSpan || 1, span * factor));
    const anchor = win.t0 + span * Math.min(1, Math.max(0, at));
    return tlClamp({ t0: anchor - (anchor - win.t0) * (next / span), t1: anchor + (win.t1 - anchor) * (next / span) }, bounds);
  }
  // Moves window {t0, t1} by `frac` of its width, inside `bounds`.
  function tlPan(win, frac, bounds) {
    const d = (win.t1 - win.t0) * frac;
    return tlClamp({ t0: win.t0 + d, t1: win.t1 + d }, bounds);
  }
  function tlClamp(win, bounds) {
    const span = Math.min(win.t1 - win.t0, bounds.t1 - bounds.t0);
    let t0 = Math.max(bounds.t0, Math.min(win.t0, bounds.t1 - span));
    if (!isFinite(t0)) t0 = bounds.t0;
    return { t0, t1: t0 + span };
  }
  // About `n` round tick positions in [t0, t1] (1-2-5 steps of nanoseconds).
  function tlTicks(t0, t1, n) {
    const span = Math.max(1, t1 - t0);
    const raw = span / Math.max(1, n);
    const p = Math.pow(10, Math.floor(Math.log10(raw)));
    const step = [1, 2, 5, 10].map(m => m * p).find(s => s >= raw) || 10 * p;
    const out = [];
    for (let t = Math.ceil(t0 / step) * step; t <= t1 && out.length < 1000; t += step) out.push(t);
    return { step, ticks: out };
  }
  // Record time (recorder steady clock) to wall time in ms, through the recording's ClockSync.
  const tlWallMs = (sync, t) => sync ? (sync.systemNs + (t - sync.steadyNs)) / 1e6 : null;
  // The entry drawn nearest to time `t` within `tol` ns (entries sorted by time or not).
  function tlNearest(entries, t, tol, filter) {
    let best = null, bestD = Infinity;
    for (const e of entries) {
      if (filter && !filter(e)) continue;
      const d = Math.abs(e.timeNs - t);
      if (d <= tol && d < bestD) { best = e; bestD = d; }
    }
    return best;
  }
  // Offset of record time `t` from the recording start, for axes and lists: "+12.345 s".
  function tlOffset(t, origin) {
    const d = (t - origin) / 1e9;
    const a = Math.abs(d);
    const sign = d < 0 ? '−' : '+';
    if (a < 1) return `${sign}${(a * 1e3).toFixed(3)} ms`;
    return `${sign}${a >= 100 ? a.toFixed(1) : a.toFixed(3)} s`;
  }

  root.FECore = {
    SseParser, EventSync, splitRef, edgeKey, groupOf, groups, collapse, layout, cull, Rates, page, fmtNs, fmtRate, fmtBytes, fmtCount,
    TL_KINDS, tlClassify, tlFromEvent, tlWanted, tlZoom, tlPan, tlClamp, tlTicks, tlWallMs, tlNearest, tlOffset,
  };
})(typeof window !== 'undefined' ? window : globalThis);
