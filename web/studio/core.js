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

  // Events after which recording.status may read differently: a recording started, stopped
  // (recording.stop, or by itself on overflow or a write error), changed level or dropped
  // records (Recording), or stopped because its disk filled up (DiskPressure "recording").
  const recordingEvent = ev => !!ev && (ev.kind === 'Recording' || (ev.kind === 'DiskPressure' && ev.component === 'recording'));
  // What the views show of a recording.status beyond its counters: active or not, and which.
  const recordingKey = rec => rec ? `${!!rec.active}:${rec.name || ''}` : '';
  // What an event makes Studio read again beyond the event list: recording.status, the
  // deployments of a graph and the document list after a Cutover (it names the graph, not
  // the deployment; a membership change also published a revision), engine.info after a
  // DomainUpdated (workers and CPU sets changed).
  const liveRefresh = ev => ({
    recording: recordingEvent(ev),
    graph: ev && ev.kind === 'Cutover' ? ev.graph || '' : '',
    docs: !!ev && ev.kind === 'Cutover',
    info: !!ev && ev.kind === 'DomainUpdated',
  });

  // A graph a Run Plan document carries inline (graphs[] holds whole graph documents, or
  // {file} references to graph documents of the repository): the graph `name`, or null.
  function planGraph(plan, name) {
    const g = ((plan && plan.graphs) || []).find(e => e && !e.file && e.name === name && Array.isArray(e.nodes));
    return g || null;
  }

  /* ---------- cutover, membership and domain updates ---------- */

  // Why deployments.cutover / deployments.membership would be refused before asking ('' =
  // try it): the permission, the run's state (no active run, paused or stopping), an open debug
  // session, a cutover already under way; for a membership change also a deployment that
  // does not run its graph's current revision. The service still decides.
  const CUTOVER_STATES = ['Running', 'Starting', 'Draining'];
  function cutoverGate(o) {
    if (!o.canPublish) return '需要「发布」权限';
    if (o.busy) return '正在切换';
    if (!CUTOVER_STATES.includes(o.state)) return `部署没有进行中的运行（当前 ${o.state || '—'}）：暂停、停止中或已结束的运行不能切换`;
    if (o.debugOpen) return '部署上有打开的调试会话：先在调试器中关闭会话';
    if (o.membership && o.revision !== o.current) return `部署运行 r${o.revision}，不是当前版本 r${o.current || '—'}：先切换到当前版本`;
    return '';
  }
  // A cutover report (deployments.cutover, lastCutover, a membership change's `cutover`) as
  // what the views show: outcome, the step that failed, step durations and the lists.
  function cutoverView(r) {
    if (!r) return null;
    const c = r.compatibility || {};
    const steps = (r.steps || []).map(s => ({ step: s.step, ok: !s.status || s.status.code === 'Ok',
      error: s.status && s.status.code !== 'Ok' ? `${s.status.code}: ${s.status.message}` : '',
      ns: s.endedNs && s.startedNs ? s.endedNs - s.startedNs : 0 }));
    const failed = steps.find(s => !s.ok) || null;
    // A failed step that was undone (ResumeOld, RestartOld) leaves the old run going.
    return {
      ok: !failed && r.toRevision > 0, downgraded: r.mode === 'StopStart', mode: r.mode, from: r.fromRevision, to: r.toRevision,
      epoch: r.membershipEpoch, compatible: c.compatible !== false, issues: c.issues || [],
      carried: c.carried || [], migrated: c.migrated || [], dropped: c.dropped || [], fresh: c.fresh || [],
      steps, failed, gapNs: r.gapNs || 0, skipped: Object.entries(r.skippedInputs || {}).filter(([, n]) => n > 0),
      oldState: r.oldState || '', checkpoint: r.checkpoint || null,
    };
  }
  // Whether a refused cutover / membership change can be retried as a stop/start: the call
  // failed with FailedPrecondition and the deployment's lastCutover, read after it (and not
  // the one from before it), says the revisions cannot restore each other's state.
  function cutoverDowngradable(err, before, after) {
    if (!err || err.code !== 'FailedPrecondition' || !after) return false;
    if (before && JSON.stringify(before) === JSON.stringify(after)) return false;
    const c = after.compatibility || {};
    return c.compatible === false && (c.issues || []).length > 0 && after.mode !== 'StopStart';
  }
  // The device templates of a graph document: instances with an item list.
  function membershipTemplates(doc) {
    return ((doc && doc.instances) || []).filter(i => i && Array.isArray(i.items))
      .map(i => ({ id: i.id, subgraph: i.subgraph, version: i.version, items: i.items.map(x => ({ key: x.key, params: x.params || {} })) }));
  }
  // The device template choices of a Main phase (`deviceTemplate`): the templates of its graph
  // document, and the phase's current value when the graph has no such template.
  function deviceTemplateChoices(doc, current) {
    const ids = membershipTemplates(doc).map(t => t.id);
    return current && !ids.includes(current) ? [...ids, current] : ids;
  }
  // deployments.membership arguments from the form, or {error}: `template` the template's
  // items, `remove` the keys to remove, `add` rows of {key, params (JSON text)}.
  function membershipArgs(f, template) {
    if (!template) return { error: '选择设备模板' };
    const have = new Set(template.items.map(x => x.key));
    const remove = [...new Set(f.remove || [])];
    for (const k of remove) if (!have.has(k)) return { error: `模板 ${template.id} 没有成员 ${k}` };
    const add = [];
    const seen = new Set();
    for (const row of f.add || []) {
      const key = String(row.key || '').trim();
      const text = String(row.params || '').trim();
      if (!key && !text) continue;
      if (!key) return { error: '新成员需要 key' };
      if (seen.has(key)) return { error: `新成员 ${key} 重复` };
      if (have.has(key)) return { error: `模板 ${template.id} 已有成员 ${key}` };
      seen.add(key);
      const item = { key };
      if (text) {
        let params;
        try { params = JSON.parse(text); } catch (e) { return { error: `${key} 的参数不是 JSON：${e.message}` }; }
        if (!params || typeof params !== 'object' || Array.isArray(params)) return { error: `${key} 的参数必须是 JSON 对象` };
        if (Object.keys(params).length) item.params = params;
      }
      add.push(item);
    }
    if (!add.length && !remove.length) return { error: '没有要加入或移除的成员' };
    return { id: f.id, instance: template.id, add, remove, allowStopStart: !!f.allowStopStart };
  }
  // domains.update arguments from the form, or {error}. The domain is replaced as a whole
  // (fields left out take their defaults), so the form starts from the domain's current
  // values; lowLatency cannot change and is sent as it is; the default domain takes worker
  // count and QoS only.
  const PLACEMENTS = ['Automatic', 'Prefer', 'Restrict'];
  const QOS = ['Default', 'Background', 'Low', 'High'];
  const PLACEMENT_FAILURE = ['Fail', 'DegradeToPrefer', 'IgnoreWithWarning'];
  // The form's start from a domain of engine.info (an engine without onPlacementFailure in its
  // metrics has the default, Fail).
  function domainUpdateForm(d) {
    return { workers: String(d.workers), placement: d.placement, qos: d.qos, onPlacementFailure: d.onPlacementFailure || 'Fail',
      cpus: d.placement === 'Automatic' ? '' : d.cpu.requested.join(','), timeoutS: '30' };
  }
  function domainUpdateArgs(f, domain) {
    const workers = String(f.workers == null ? '' : f.workers).trim();
    if (!/^[1-9][0-9]*$/.test(workers) || Number(workers) > 1024) return { error: 'Worker 数须为 1–1024 的整数' };
    if (!QOS.includes(f.qos)) return { error: `未知 QoS ${f.qos}` };
    const out = { name: domain.name, workers: Number(workers), qos: f.qos };
    if (domain.lowLatency) out.lowLatency = true;
    // The memory hint cannot change in a live update: send the domain's own back.
    const m = domain.memory;
    if (m && m.numa !== 'Any') {
      out.memory = { numa: m.numa };
      if (m.numa === 'Node') out.memory.node = m.requested[0];
      if (m.onFailure !== 'Fail') out.memory.onFailure = m.onFailure;
    }
    if (domain.name !== 'default') {
      if (!PLACEMENTS.includes(f.placement)) return { error: `未知放置方式 ${f.placement}` };
      if (!PLACEMENT_FAILURE.includes(f.onPlacementFailure)) return { error: `未知失败策略 ${f.onPlacementFailure}` };
      out.placement = f.placement;
      out.onPlacementFailure = f.onPlacementFailure;
      const text = String(f.cpus || '').trim();
      if (text) {
        const cpus = text.split(',').map(x => x.trim()).filter(Boolean);
        if (!cpus.every(x => /^[0-9]+$/.test(x))) return { error: '逻辑 CPU 写成逗号分隔的编号，如 0,1,2' };
        out.cpus = { logicalCpus: [...new Set(cpus.map(Number))] };
      } else if (f.placement !== 'Automatic') return { error: `${f.placement} 放置需要逻辑 CPU` };
    } else if (f.placement && f.placement !== domain.placement) return { error: 'default Domain 只能调整 Worker 数与 QoS' };
    const seconds = Number(f.timeoutS || 30);
    if (!(seconds > 0 && seconds <= 30)) return { error: '超时须在 0–30 秒之间' };
    return { domain: out, timeoutNs: Math.round(seconds * 1e9) };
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

  /* ---------- debugger (FR-WEB-062, docs/debugging.md) ---------- */

  // Payload preview pages: the service returns at most 4096 bytes per payload (debug.inspect
  // maxBytes) as hex, the first bytes or (stride > 1) bytes sampled `stride` apart; the
  // browser pages over those. Rows of 16 bytes, `rowsPerPage` rows a page; `offset` is the
  // byte's position in the payload.
  const HEX_ROW = 16;
  function hexPage(hex, n, opts) {
    const o = opts || {};
    const stride = Math.max(1, Number(o.stride) || 1);
    const per = HEX_ROW * (o.rowsPerPage || 16);
    const text = /^[0-9a-fA-F]*$/.test(hex || '') ? String(hex || '') : '';
    const count = Math.floor(text.length / 2);
    const pages = Math.max(1, Math.ceil(count / per));
    const p = Math.min(Math.max(0, n || 0), pages - 1);
    const rows = [];
    for (let i = p * per; i < Math.min(count, (p + 1) * per); i += HEX_ROW) {
      const bytes = [];
      for (let j = i; j < Math.min(count, i + HEX_ROW); j++) bytes.push(parseInt(text.substr(j * 2, 2), 16));
      rows.push({
        offset: i * stride,
        hex: bytes.map(b => b.toString(16).padStart(2, '0')).join(' '),
        ascii: bytes.map(b => (b >= 0x20 && b < 0x7f ? String.fromCharCode(b) : '.')).join(''),
      });
    }
    return { rows, page: p, pages, count };
  }
  // Contiguous preview bytes read as little-endian numbers (a view the user picks: a packet
  // does not carry its element type). Trailing bytes that do not fill a word are left out.
  const WORDS = { u8: [1, 'getUint8'], i16: [2, 'getInt16'], u16: [2, 'getUint16'], i32: [4, 'getInt32'], u32: [4, 'getUint32'], f32: [4, 'getFloat32'], f64: [8, 'getFloat64'] };
  function hexWords(hex, kind, max) {
    const w = WORDS[kind];
    if (!w || !/^[0-9a-fA-F]*$/.test(hex || '')) return [];
    const count = Math.floor(String(hex).length / 2);
    const view = new DataView(new ArrayBuffer(count));
    for (let i = 0; i < count; i++) view.setUint8(i, parseInt(hex.substr(i * 2, 2), 16));
    const out = [];
    for (let i = 0; i + w[0] <= count && out.length < (max || Infinity); i += w[0]) out.push(view[w[1]](i, true));
    return out;
  }
  // User-typed payload bytes ("0a 0b", "0x0a0b", with spaces or line breaks) as plain hex;
  // throws a message naming the problem.
  function parseHex(text) {
    const clean = String(text || '').replace(/0x/gi, '').replace(/[\s,:]+/g, '');
    if (!/^[0-9a-fA-F]*$/.test(clean)) throw new Error('只能包含十六进制数字');
    if (clean.length % 2) throw new Error('十六进制位数必须为偶数（每字节两位）');
    if (clean.length / 2 > 1 << 20) throw new Error('Payload 超过 1 MiB（kMaxDebugPacketBytes）');
    return clean.toLowerCase();
  }

  const BREAK_KINDS = ['BeforeActivation', 'AfterActivation', 'Edge', 'PacketId', 'Phase'];
  // debug.break arguments (without the target) of a breakpoint form, or {error}. A field
  // the kind does not take is left out, so the server never sees a stale one.
  function breakArgs(f) {
    const kind = f.kind;
    if (!BREAK_KINDS.includes(kind)) return { error: `未知断点类型 ${kind}` };
    const out = { kind };
    const node = String(f.node || '').trim(), edge = String(f.edge || '').trim(), cond = String(f.condition || '').trim();
    if (kind === 'BeforeActivation' || kind === 'AfterActivation') {
      if (!node) return { error: '节点断点需要节点' };
      out.node = node;
    } else if (kind === 'Edge') {
      if (!edge) return { error: 'Edge 断点需要边' };
      out.edge = edge;
    } else if (kind === 'PacketId') {
      const id = String(f.packetId || '').trim();
      if (!/^[1-9][0-9]*$/.test(id) || !Number.isSafeInteger(Number(id))) return { error: 'Packet ID 必须是正整数（≤ 2^53）' };
      out.packetId = Number(id);
      if (edge) out.edge = edge; else if (node) out.node = node;
    } else if (f.phase) out.phase = f.phase;
    if (cond) {
      if (kind === 'Phase') return { error: 'Phase 断点不带条件' };
      if (cond.length > 1024) return { error: '条件最多 1024 个字符' };
      out.condition = cond;
    }
    return out;
  }
  // What the canvas marks for a session (debug.status): breakpoints per node and per edge
  // (a PacketId breakpoint where it is scoped), and the held nodes and edges of the stops
  // of `graph` (stops of another graph of a Run are not on this canvas).
  function debugMarks(session, graph) {
    const nodes = new Map(), edges = new Map(), stopNodes = new Set(), stopEdges = new Set();
    const add = (m, k, b) => { if (!m.has(k)) m.set(k, []); m.get(k).push(b); };
    if (!session || !session.open) return { nodes, edges, stopNodes, stopEdges };
    for (const b of session.breakpoints || []) {
      if (b.edge) add(edges, b.edge, b);
      else if (b.node) add(nodes, b.node, b);
    }
    for (const st of session.stops || []) {
      if (graph && st.graph && st.graph !== graph) continue;
      if (st.node) stopNodes.add(st.node);
      if (st.edge) stopEdges.add(st.edge);
    }
    return { nodes, edges, stopNodes, stopEdges };
  }
  // The stop the debugger shows: the one selected (`id`) while it exists, else the first stop
  // on the canvas graph `graph`, else the first stop (of another graph of a Run), else null.
  function pickStop(stops, id, graph) {
    const list = stops || [];
    return list.find(x => x.id === id) || list.find(x => !x.graph || x.graph === graph) || list[0] || null;
  }
  // The graph a Run stop is in when the canvas shows another one ('' = the canvas shows it).
  // A deployment runs one graph: its stops are always on the canvas.
  function stopGraph(stop, graph, isRun) {
    return isRun && stop && stop.graph && stop.graph !== graph ? stop.graph : '';
  }
  // The editor query that debugs `graph` of Run Plan run `run` ({id, plan, planRevision};
  // `plan` its plan document): a graph inline in the plan opens read-only from that plan
  // revision, a {file} graph as its graph document. `stop` selects that stop.
  function runGraphQuery(plan, run, graph, stop) {
    const q = { mode: 'debug', run: String(run.id) };
    if (planGraph(plan, graph)) { q.plan = run.plan; q.planRev = String(run.planRevision); }
    if (stop) q.stop = String(stop);
    return q;
  }
  // A domain's utilization between two engine.info samples ({busyNs, workers, atMs}): the busy
  // time added over wall time x workers, 0..1. The service's `utilization` averages over the
  // domain's whole life and barely moves, so a sparkline plots this instead. null without a
  // previous sample, a positive interval, or when the counter went back (domain recreated).
  function intervalUtilization(prev, cur) {
    if (!prev || !cur) return null;
    const busy = Number(cur.busyNs) - Number(prev.busyNs), ms = cur.atMs - prev.atMs, workers = Number(cur.workers);
    if (!(ms > 0) || !(workers > 0) || !(busy >= 0)) return null;
    return Math.min(1, busy / (ms * 1e6 * workers));
  }
  // The SVG path of a sparkline of `values` (0..1, clamped) in a w x h box: a fixed 0..1 scale
  // (a percentage is never autoscaled) and a fixed window of `capacity` samples with the
  // newest at the right edge, so the line grows leftwards as samples arrive. One sample is a
  // flat segment one sample wide. `area` closes the path down to the baseline for a fill.
  function sparkPath(values, capacity, w, h, area) {
    const n = Math.min((values || []).length, capacity);
    if (!n) return '';
    const vs = values.slice(-n).map(v => Math.max(0, Math.min(1, Number(v) || 0)));
    const dx = w / Math.max(1, capacity - 1);
    const y = v => +(h - v * h).toFixed(2);
    const pts = vs.map((v, i) => [+(w - (n - 1 - i) * dx).toFixed(2), y(v)]);
    if (n === 1) pts.unshift([+(w - dx).toFixed(2), pts[0][1]]);
    const line = pts.map(([x, yy], i) => `${i ? 'L' : 'M'}${x} ${yy}`).join('');
    return area ? `${line}L${w} ${h}L${pts[0][0]} ${h}Z` : line;
  }
  // Why each debugger action is unavailable ('' = available), from what the server said: the
  // caller's permissions, the session (intrusive is false in safe mode) and the stop's point.
  // `run`: the target is a Run Plan run (Phase breakpoints and steps). `unbuilt`: engine.info
  // capabilities.debugger is false (the engine was built with FE_WITH_DEBUG=OFF).
  function debugGate(o) {
    const s = o.session;
    let base = '';
    if (o.unbuilt) base = '此引擎构建不含调试器（FE_WITH_DEBUG=OFF）';
    else if (!o.canDebug) base = '需要「调试」权限';
    else if (!s || !s.open) base = '先打开调试会话';
    else if (!s.intrusive) base = '服务处于生产安全模式（--safe-mode）：断点、单步与 Packet 修改被禁用，只能只读检查节点';
    const st = o.stop;
    const noStop = base || (st ? '' : '没有停住的节点');
    const phaseStop = st && st.point === 'PhaseStart';
    const edgePush = !noStop && st.point !== 'EdgePush' ? `只能作用于停在边里的 Packet（Edge / Packet ID 断点）；当前停止点 ${st.point}` : '';
    return {
      breakpoint: base,
      resume: noStop,
      step: { Packet: noStop || (phaseStop ? 'Phase 停止点只能按阶段单步' : ''), Bundle: noStop || (phaseStop ? 'Phase 停止点只能按阶段单步' : ''),
        Activation: noStop || (phaseStop ? 'Phase 停止点只能按阶段单步' : ''), Phase: noStop || (o.run ? '' : '按阶段单步只适用于 Run Plan 运行') },
      inject: noStop || (phaseStop ? 'Phase 停止点不持有节点' : ''),
      replace: noStop || edgePush, drop: noStop || edgePush, duplicate: noStop || edgePush,
    };
  }
  // A debug packet (debug.inject / debug.replace) from a form: header numbers, metadata as a
  // JSON object of bool / number / string, payloads as hex. Throws a message naming the field.
  const PACKET_HEADER = ['packetId', 'streamKey', 'frame', 'eventTimeNs', 'ingestTimeNs', 'schemaId', 'schemaVersion', 'configEpoch'];
  function debugPacket(f, withHeader) {
    const out = {};
    if (withHeader) {
      const header = {};
      for (const k of PACKET_HEADER) {
        const v = String(f[k] == null ? '' : f[k]).trim();
        if (!v) continue;
        if (!/^-?[0-9]+$/.test(v) || !Number.isSafeInteger(Number(v))) throw new Error(`${k} 必须是整数（≤ 2^53）`);
        header[k] = Number(v);
      }
      if (Object.keys(header).length) out.header = header;
    }
    const metaText = String(f.metadata || '').trim();
    if (metaText) {
      let meta;
      try { meta = JSON.parse(metaText); } catch (e) { throw new Error(`Metadata 不是 JSON：${e.message}`); }
      if (!meta || typeof meta !== 'object' || Array.isArray(meta)) throw new Error('Metadata 必须是 JSON 对象');
      for (const [k, v] of Object.entries(meta)) {
        if (!['boolean', 'number', 'string'].includes(typeof v)) throw new Error(`Metadata ${k} 只能是布尔、数字或字符串`);
      }
      out.metadata = meta;
    }
    const payloads = (f.payloads || []).map(p => parseHex(p)).filter(p => p !== '');  // An empty row is no payload.
    let total = 0;
    for (const p of payloads) total += p.length / 2;
    if (total > 1 << 20) throw new Error('Payload 合计超过 1 MiB（kMaxDebugPacketBytes）');
    if (payloads.length) out.payloads = payloads.map(hex => ({ hex }));
    return out;
  }

  /* ---------- version comparison (replay.compare, shadow.start) ---------- */

  // A comparator rule from a form row, or {error}. Numbers left empty are not sent (the
  // service's defaults apply).
  function comparatorRule(r) {
    const output = String(r.output || '').trim();
    if (!output) return { error: '比较器需要输出名' };
    const out = { output, kind: r.kind || 'exact' };
    const num = (key, label) => {
      const v = String(r[key] == null ? '' : r[key]).trim();
      if (!v) return '';
      if (!Number.isFinite(Number(v)) || Number(v) < 0) return `${output}：${label}必须是非负数`;
      out[key] = Number(v);
      return '';
    };
    let error = '';
    if (out.kind === 'float') {
      error = num('absTolerance', '绝对容差') || num('relTolerance', '相对容差');
      if (r.element) out.element = r.element;
    } else if (out.kind === 'pointcloud') {
      error = num('maxChamfer', 'Chamfer 上限') || num('maxHausdorff', 'Hausdorff 上限');
      if (r.declaredLayout) out.declaredLayout = true;
    } else if (out.kind !== 'exact') error = `未知比较器 ${out.kind}`;
    return error ? { error } : out;
  }
  // replay.compare arguments from the form, or {error}.
  function compareArgs(f) {
    const rev = r => (r === '' || r == null ? undefined : Number(r));
    if (!f.graph) return { error: '选择 Graph' };
    const cands = (f.candidates || []).filter(c => c.graph);
    if (!cands.length) return { error: '至少一个候选版本' };
    if (cands.length > 8) return { error: '最多 8 个候选版本' };
    const comparators = [];
    for (const row of f.comparators || []) {
      if (!String(row.output || '').trim()) continue;
      const c = comparatorRule(row);
      if (c.error) return c;
      comparators.push(c);
    }
    if (comparators.length > 64) return { error: '最多 64 个比较器' };
    const seconds = Number(f.timeoutS || 0);
    if (!(seconds >= 0 && seconds <= 30)) return { error: '超时须在 0–30 秒之间（0 = 30 s）' };
    const out = {
      base: { graph: f.graph, revision: rev(f.baseRevision) },
      candidates: cands.map(c => ({ graph: c.graph, revision: rev(c.revision) })),
      comparators, pairing: f.pairing || 'order', timeMode: f.timeMode || 'deterministic',
      allowPartialPackets: !!f.allowPartialPackets, timeoutNs: Math.round(seconds * 1e9),
    };
    if (f.recording) out.recording = f.recording;
    return JSON.parse(JSON.stringify(out));  // Drops the undefined revisions (= current).
  }
  // Comparator metrics ({name: number}) as short text: "maxAbs=0.0012 · rms=3.1e-5".
  function fmtMetrics(m) {
    return Object.entries(m || {}).map(([k, v]) => {
      const x = Number(v);
      const t = typeof v !== 'number' ? String(v) : Number.isInteger(x) ? String(x) : Math.abs(x) >= 1e-3 && Math.abs(x) < 1e6 ? x.toPrecision(4) : x.toExponential(2);
      return `${k}=${t}`;
    }).join(' · ');
  }
  // A cost delta with its sign: "+1.2 KiB", "−3", "0".
  function fmtDelta(v, fmt) {
    const x = Number(v) || 0;
    const f = fmt || String;
    return x > 0 ? `+${f(x)}` : x < 0 ? `−${f(-x)}` : '0';
  }

  /* ---------- several engines (engine manager, docs/control-api.md "Engine manager") ---------- */

  // Commands a manager never forwards (400): the session, tokens and audit log stay with each
  // engine's operator, a peer binds its download tokens to the manager's principal; the
  // engines.* commands are the manager's own.
  const LOCAL_ONLY = new Set(['session', 'tokens.list', 'tokens.create', 'tokens.revoke', 'audit.list', 'artifacts.download', 'engines.list', 'engines.health']);
  const forwardable = command => !LOCAL_ONLY.has(command);
  // The arguments of `command` for the selected engine: `engine` added for a peer (null or
  // 'local' = the manager's own engine, sent as before: a service without --manage rejects
  // the member).
  function engineArgs(command, args, engine) {
    if (!engine || engine === 'local' || !forwardable(command)) return args || {};
    return Object.assign({}, args || {}, { engine });
  }
  const ENGINE_ID = /^[A-Za-z0-9._-]{1,64}$/;
  // The engine a page URL selects (`?engine=<id>`, kept outside the hash so every route and
  // link keeps it); null = the local engine.
  function engineFromSearch(search) {
    const id = new URLSearchParams(search || '').get('engine');
    return id && id !== 'local' && ENGINE_ID.test(id) ? id : null;
  }
  // `search` with the engine set (null or 'local' removes it); other parameters stay.
  function engineSearch(search, engine) {
    const p = new URLSearchParams(search || '');
    if (engine && engine !== 'local') p.set('engine', engine); else p.delete('engine');
    const q = p.toString();
    return q ? '?' + q : '';
  }
  // engines.list's answer, or null for a single engine: only a manager has the command, any
  // other service answers 404 and the Studio looks as it always did.
  function enginesFrom(err, result) {
    if (err) {
      if (err.status === 404) return null;
      throw err;
    }
    return (result && result.engines) || null;
  }
  // Whose problem a failed call is: 'engine' (502: the manager cannot reach the selected
  // peer or the peer refused the manager's token), 'auth' (401/403 for the caller),
  // 'network' (the browser cannot reach the service), else 'command'.
  function errorScope(status) {
    if (status === 502) return 'engine';
    if (status === 401 || status === 403) return 'auth';
    if (!status) return 'network';
    return 'command';
  }
  const ROLE_PERMS = {
    'read-only': ['read'], operate: ['read', 'operate'], configure: ['read', 'operate', 'configure'],
    publish: ['read', 'operate', 'configure', 'publish'], debug: ['read', 'debug', 'record'],
    admin: ['read', 'operate', 'configure', 'publish', 'debug', 'admin', 'record'],
  };
  // What the caller may do on a peer: what the manager allows the caller and the peer allows
  // the manager's token (`role`, from engines.list; unknown = the caller's own permissions,
  // the services still decide).
  function effectivePerms(perms, role) {
    const peer = ROLE_PERMS[role];
    return peer ? perms.filter(p => peer.includes(p)) : perms.slice();
  }
  const ENGINE_STATUS = {
    online: ['st-good', '在线'], offline: ['st-crit', '离线'], unauthorized: ['st-serious', '未授权'], unknown: ['st-idle', '未知'],
  };
  // Counts of a snapshot for the overview: deployments by state, Runs in progress.
  function engineSummary(snap) {
    const deps = (snap && snap.deployments) || [];
    const runs = (snap && snap.runs) || [];
    const states = {};
    for (const d of deps) {
      const st = (d.progress && d.progress.state) || 'Created';
      states[st] = (states[st] || 0) + 1;
    }
    return { deployments: deps.length, states, runs: runs.length, activeRuns: runs.filter(r => !r.done).length };
  }

  /* ---------- warmup (FR-NODE-014) ---------- */

  // A node's warmup report (the `warmup` member of a WarmupProgress event or of a node's
  // metrics) as the views show it: state label, percentage (null when the total is unknown) and
  // the elapsed / estimated times. A node that reported nothing is 'Unknown' (未上报).
  const WARMUP_ZH = { Unknown: '未上报', Running: '预热中', Done: '已完成', Failed: '失败' };
  function warmupView(w) {
    const state = (w && w.state) || 'Unknown';
    const pct = w && typeof w.fraction === 'number' ? Math.round(w.fraction * 100) : null;
    const parts = [];
    if (state !== 'Unknown') {
      if (pct !== null) parts.push(`${pct}%${w.total ? `（${w.done}/${w.total}）` : ''}`);
      else if (w.done) parts.push(`已完成 ${w.done} 项`);
      parts.push(`${state === 'Running' ? '已用' : '用时'} ${fmtNs(w.elapsedNs)}`);
      if (w.estimatedNs > 0) parts.push(`预计 ${fmtNs(w.estimatedNs)}`);
    }
    return { state, label: WARMUP_ZH[state] || state, pct, text: parts.join(' · ') };
  }
  // The nodes of `graph` warming up now: the latest WarmupProgress event of each node, if it
  // is still Running and newer than `afterSeq`. Returned in node order of first report.
  function runningWarmups(events, graph, afterSeq) {
    const latest = new Map();
    for (const e of events || []) {
      if (e.kind === 'WarmupProgress' && e.graph === graph && e.sequence > (afterSeq || 0) && e.warmup) latest.set(e.node, e);
    }
    return [...latest.values()].filter(e => e.warmup.state === 'Running').map(e => ({ node: e.node, sequence: e.sequence, ...warmupView(e.warmup) }));
  }

  /* ---------- status overview (FR-WEB-042, FR-WEB-050) ---------- */

  // A node's state as the overview shows it. `deployments.metrics` has no per-node state, so it
  // is derived from the counters and the rates between two polls, worst first: failing (errors
  // now, or a failed warmup), faulted (errors before), warming (inside warmup()), active
  // (Packets in flight or activations now), idle.
  const NODE_STATUS = {
    failing: { rank: 0, zh: '失败', cls: 'crit', problem: true },
    faulted: { rank: 1, zh: '曾出错', cls: 'warn', problem: true },
    warming: { rank: 2, zh: '预热中', cls: 'warn', problem: false },
    active: { rank: 3, zh: '处理中', cls: 'good', problem: false },
    idle: { rank: 4, zh: '空闲', cls: '', problem: false },
  };
  function nodeStatus(n) {
    const w = n.warmup && n.warmup.state;
    if (w === 'Failed' || n.errorsRate > 0) return 'failing';
    if (n.errors > 0) return 'faulted';
    if (w === 'Running') return 'warming';
    if (n.inFlight > 0 || n.activationsRate > 0) return 'active';
    return 'idle';
  }
  // An edge's health. `backpressureRate` is the nanoseconds blocked per second (1e9 = always); a
  // producer that waited for under 1% of the time is not reported (every busy Block queue waits
  // a little).
  const EDGE_STATUS = {
    dropping: { rank: 0, zh: '丢弃', cls: 'crit', problem: true },
    backpressured: { rank: 1, zh: '背压', cls: 'warn', problem: true },
    // Coalesce: arriving packets are merged into the newest queued one (`coalesced`).
    coalescing: { rank: 2, zh: '合并', cls: 'warn', problem: true },
    full: { rank: 3, zh: '队列将满', cls: 'warn', problem: true },
    ok: { rank: 4, zh: '正常', cls: 'good', problem: false },
  };
  const FULL_QUEUE = 0.8;
  const BACKPRESSURE_MIN = 1e7;
  function edgeStatus(e) {
    if (e.droppedRate > 0) return 'dropping';
    if (e.backpressureRate >= BACKPRESSURE_MIN) return 'backpressured';
    if (e.coalescedRate > 0) return 'coalescing';
    if (e.maxPackets > 0 && e.depth >= FULL_QUEUE * e.maxPackets) return 'full';
    return 'ok';
  }
  // One pass over a monitor sample ({nodes, edges}, each an object keyed by ID): the nodes and
  // edges with their status, worst first then by ID, and the counts the summary tiles show.
  function statusOverview(m) {
    const nodes = [], edges = [];
    const nodeCounts = {}, edgeCounts = {};
    for (const k of Object.keys(NODE_STATUS)) nodeCounts[k] = 0;
    for (const k of Object.keys(EDGE_STATUS)) edgeCounts[k] = 0;
    let threads = 0, pushedRate = 0, droppedRate = 0;
    for (const n of Object.values((m && m.nodes) || {})) {
      const status = nodeStatus(n);
      nodes.push({ id: n.id, status, rank: NODE_STATUS[status].rank, n });
      nodeCounts[status]++;
      threads += (n.threads || []).length;
    }
    for (const e of Object.values((m && m.edges) || {})) {
      const status = edgeStatus(e);
      edges.push({ id: e.id, status, rank: EDGE_STATUS[status].rank, e });
      edgeCounts[status]++;
      pushedRate += e.pushedRate || 0;
      droppedRate += e.droppedRate || 0;
    }
    const byId = (a, b) => (a.id < b.id ? -1 : a.id > b.id ? 1 : 0);
    nodes.sort((a, b) => a.rank - b.rank || byId(a, b));
    // Within one status the heavier back-pressure and drops first.
    edges.sort((a, b) => a.rank - b.rank || (b.e.backpressureRate + b.e.droppedRate * 1e9) - (a.e.backpressureRate + a.e.droppedRate * 1e9) || byId(a, b));
    return { nodes, edges, nodeCounts, edgeCounts, threads, pushedRate, droppedRate };
  }
  const NODE_FILTERS = [['all', '全部'], ['problem', '仅异常'], ['warming', '预热中']];
  // Graphs over this many nodes open on the problem nodes only (NFR-WEB-002): a healthy
  // 500-node graph is a row of counts and a state strip, not 500 cards.
  const OVERVIEW_BIG = 150;
  const defaultNodeFilter = total => (total > OVERVIEW_BIG ? 'problem' : 'all');
  // The entries of statusOverview().nodes that pass `filter` and whose ID contains `q`.
  function filterNodes(list, filter, q) {
    const needle = (q || '').trim().toLowerCase();
    return list.filter(x => {
      if (filter === 'problem' && !NODE_STATUS[x.status].problem) return false;
      if (filter === 'warming' && x.status !== 'warming') return false;
      return !needle || x.id.toLowerCase().includes(needle);
    });
  }
  // The entries of statusOverview().edges worth listing: only those with something to report
  // unless `all`.
  const filterEdges = (list, all) => (all ? list : list.filter(x => EDGE_STATUS[x.status].problem));

  // Alert events and warnings/errors of the event stream that belong to `scope` ({graph, runId,
  // planRunId}; a member left out matches nothing), newest first, at most `limit`.
  const isAlert = ev => ev.kind === 'Alert' || ev.severity === 'ERROR' || ev.severity === 'WARN';
  function recentAlerts(events, scope, limit) {
    const out = [];
    for (let i = events.length - 1; i >= 0 && out.length < limit; i--) {
      const e = events[i];
      if (!isAlert(e)) continue;
      if ((scope.graph && e.graph === scope.graph) || (scope.runId && e.runId === scope.runId) || (scope.planRunId && e.planRunId === scope.planRunId)) out.push(e);
    }
    return out;
  }
  // The phases of Run Plan run `run` ({id, currentPhase, done}) as the latest RunPlan event of
  // each one reports them; a phase without an event is Running when it is the current one.
  // `unseen`: no event, though the phase must have begun (the Run is over or past it): the
  // browser has only the events since the page loaded, so its state is not known.
  // `graph`: the graph the phase runs (runs.get `phases`; each phase runs its own graph
  // instance, not a deployment), or null when the plan omits the phase.
  const PHASE_ORDER = ['Prepare', 'Main', 'Finalize', 'Cleanup'];
  function runPhases(events, run) {
    const latest = new Map();
    for (const e of events) if (e.kind === 'RunPlan' && e.planRunId === run.id && e.runEvent && e.runEvent.phase) latest.set(e.runEvent.phase, e.runEvent);
    const graphs = new Map((run.phases || []).map(p => [p.phase, p.graph]));
    const at = PHASE_ORDER.indexOf(run.currentPhase);
    return PHASE_ORDER.map((kind, i) => {
      const ev = latest.get(kind) || null;
      return { kind, ev, graph: graphs.get(kind) || null, state: ev ? ev.state : (run.currentPhase === kind ? 'Running' : '—'), unseen: !ev && (run.done ? kind !== 'Cleanup' : i < at) };
    });
  }
  // Why phase `kind` of Run `run` cannot be rerun alone now (runs.rerun, FR-RUN-008), or null
  // when it can be tried: the server still checks the inputs (artifacts, snapshot, plan) and
  // answers with the reason, which the caller shows. Only the cases the Run itself shows are
  // decided here: a Run that has not finished, and Finalize after a Prepare or Main that failed.
  const RERUN_PHASES = ['Finalize', 'Cleanup'];
  function rerunGate(run, kind) {
    if (!RERUN_PHASES.includes(kind)) return `${kind} 不能单独重跑，只有 Finalize 和 Cleanup 可以`;
    if (!run || !run.done) return 'Run 尚未结束';
    if (kind === 'Finalize' && (run.outcome === 'PrepareFailed' || run.outcome === 'MainFailed')) return `${run.outcome === 'MainFailed' ? 'Main' : 'Prepare'} 未成功，Finalize 没有可用的输入`;
    return null;
  }
  // The Run the overview opens on: the newest one still running, else the newest.
  function pickRun(runs) {
    const all = [...runs].sort((a, b) => b.id - a.id);
    return all.find(r => !r.done) || all[0] || null;
  }
  // The deployment the overview opens on: the lowest ID running or starting, else the lowest.
  function pickDeployment(deployments) {
    const all = [...deployments].sort((a, b) => a.id - b.id);
    return all.find(d => d.progress && (d.progress.state === 'Running' || d.progress.state === 'Starting')) || all[0] || null;
  }
  // A metrics answer ({nodes, edges} lists of deployments.metrics or runs.metrics) as the
  // monitor sample the views draw: nodes and edges keyed by ID, with latency percentiles and
  // per-second rates from `rates` (a Rates) sampled at `tMs`.
  function metricsSample(m, rates, tMs) {
    const counters = {};
    for (const n of m.nodes) counters['n:' + n.id] = { activations: n.activations, errors: n.errors };
    for (const e of m.edges) counters['e:' + e.id] = { pushed: e.pushed, dropped: e.dropped, coalesced: e.coalesced || 0, backpressureNs: e.backpressureNs };
    const r = rates.sample(tMs, counters);
    const out = { nodes: {}, edges: {} };
    for (const n of m.nodes) {
      const q = r['n:' + n.id];
      out.nodes[n.id] = Object.assign({}, n, { p50Ns: n.latency.p50Ns, p95Ns: n.latency.p95Ns, p99Ns: n.latency.p99Ns, activationsRate: q.activations, errorsRate: q.errors });
    }
    for (const e of m.edges) {
      const q = r['e:' + e.id];
      out.edges[e.id] = Object.assign({}, e, { pushedRate: q.pushed, droppedRate: q.dropped, coalescedRate: q.coalesced, backpressureRate: q.backpressureNs });
    }
    return out;
  }
  // The Run whose current phase metrics (runs.metrics) the overview polls: the chosen Run while
  // it is not done (a done Run has no live phase instance), else none.
  const runMetricsTarget = run => (run && !run.done ? run.id : null);
  // What identifies the graph instance of a runs.metrics answer: each phase and attempt runs a
  // fresh one whose counters start from zero, so rates restart when this changes. Null when no
  // phase instance is live.
  const phaseInstanceKey = m => (m && m.phase ? `${m.phase}/${m.attempt}/${m.graphRevision}` : null);

  // Whether a sample taken at `at` (ms since the epoch) is too old at `now`: the Monitor polls
  // once a second, so three missed polls mean the service is unreachable or slow.
  const STALE_MS = 3000;
  const metricsStale = (at, now) => !at || now - at > STALE_MS;

  // Which run controls of a deployment the engine acts on in RunState `state` (engine.h
  // GraphInstance run control). start needs no active run; pause from Running, Draining or
  // Drained; resume from Pausing, Paused, Draining or Drained; drain from Running, Pausing or
  // Paused; stop in every active state (in Stopping only to escalate: Immediate or Abort). A
  // request already in effect is a no-op, so its button stays off.
  const ACTIVE_STATES = ['Starting', 'Running', 'Pausing', 'Paused', 'Draining', 'Drained', 'Stopping'];
  function runControls(state, stopMode) {
    const active = ACTIVE_STATES.includes(state);
    return {
      start: !active,
      pause: ['Running', 'Draining', 'Drained'].includes(state),
      resume: ['Pausing', 'Paused', 'Draining', 'Drained'].includes(state),
      drain: ['Running', 'Pausing', 'Paused'].includes(state),
      stop: active && (state !== 'Stopping' || (stopMode != null && stopMode !== 'Graceful')),
    };
  }

  // A document as text with object keys sorted: two reads of one document compare equal
  // whatever order the service or an editor wrote its keys in. Like JSON.stringify (what is
  // sent), a member whose value is undefined is left out.
  function canonicalJson(v) {
    if (Array.isArray(v)) return `[${v.map(canonicalJson).join(',')}]`;
    if (v && typeof v === 'object') return `{${Object.keys(v).filter(k => v[k] !== undefined).sort().map(k => `${JSON.stringify(k)}:${canonicalJson(v[k])}`).join(',')}}`;
    return JSON.stringify(v === undefined ? null : v);
  }

  // Milliseconds before the timeline reads recording `source` again after `err` (attempt 0 =
  // the first retry), or null for no retry: an active recording cannot be read until its first
  // segment is written, so a server-side failure (5xx) or a lost connection is retried with a
  // doubling back-off (250 ms .. 2 s, about 10 s in all) while `rec` (recording.status) says
  // that recording is active. A 4xx (no recording, no permission) is final.
  const TL_RETRIES = 8;
  function tlRetryDelay(err, attempt, rec, source) {
    if (!err || attempt >= TL_RETRIES) return null;
    const status = err.status || 0;
    if (status >= 400 && status < 500) return null;
    if (!rec || !rec.active || (source && source !== rec.name)) return null;
    return Math.min(2000, 250 * 2 ** attempt);
  }

  root.FECore = {
    NODE_STATUS, EDGE_STATUS, nodeStatus, edgeStatus, statusOverview, NODE_FILTERS, OVERVIEW_BIG, defaultNodeFilter, filterNodes, filterEdges, isAlert, recentAlerts, PHASE_ORDER, runPhases, RERUN_PHASES, rerunGate, pickRun, pickDeployment, metricsSample, runMetricsTarget, phaseInstanceKey, STALE_MS, metricsStale, ACTIVE_STATES, runControls, canonicalJson,
    LOCAL_ONLY, forwardable, engineArgs, engineFromSearch, engineSearch, enginesFrom, errorScope, ROLE_PERMS, effectivePerms, ENGINE_STATUS, engineSummary,
    warmupView, runningWarmups, SseParser, EventSync, recordingEvent, recordingKey, liveRefresh, planGraph, cutoverGate, cutoverView, cutoverDowngradable, membershipTemplates, deviceTemplateChoices, membershipArgs,
    PLACEMENTS, QOS, PLACEMENT_FAILURE, domainUpdateForm, domainUpdateArgs, splitRef, edgeKey, groupOf, groups, collapse, layout, cull, Rates, page, fmtNs, fmtRate, fmtBytes, fmtCount,
    TL_KINDS, tlClassify, tlFromEvent, tlWanted, tlZoom, tlPan, tlClamp, tlTicks, tlWallMs, tlNearest, tlOffset, TL_RETRIES, tlRetryDelay,
    hexPage, hexWords, parseHex, BREAK_KINDS, breakArgs, debugMarks, pickStop, stopGraph, runGraphQuery, intervalUtilization, sparkPath, debugGate, debugPacket, comparatorRule, compareArgs, fmtMetrics, fmtDelta,
  };
})(typeof window !== 'undefined' ? window : globalThis);
