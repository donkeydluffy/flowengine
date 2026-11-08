/* FlowEngine Web Studio: the graph canvas (FR-WEB-020..022, FR-WEB-050). Layered layout,
   collapsible groups, search, and virtualized rendering: only nodes and edges that intersect
   the viewport are in the DOM, and below 50% zoom nodes are drawn without text or ports.
   Process, network, serialization and trust boundaries (FR-PLUGIN-003) come from the compile
   report (documents.report): nodes served by a plugin, a plugin host or a remote host carry a
   tag and an outline, and edges that cross into or out of them are drawn as IPC or network
   edges with a serialization glyph. In record mode (FR-WEB-060) every port and edge carries
   a recording-point toggle; in debug mode (FR-WEB-062) every node and edge carries a
   breakpoint mark, and the nodes and edges a debug stop holds are highlighted. An edge the
   compiler runs through an inserted memory domain transfer node (FR-DATA-011) is labelled
   with the conversion; the node itself is not part of the document and cannot be edited. */
'use strict';

(function (root) {
  const { s, clear } = root.FEDom;
  const C = root.FECore;
  const NW = 200, HH = 44, PR = 20, GL = 14, GROUP_H = 64, LOD = 0.5;

  // Node shape: height, input/output port rows and Input Group brackets.
  function shapeOf(node, type) {
    const inputs = type ? type.inputs.map(p => p.id) : [];
    const outputs = type ? type.outputs.map(p => p.id) : [];
    const declared = type ? type.inputGroups : [];
    const configured = node.inputGroups || {};
    const ins = [], groups = [];
    let y = HH + 4;
    const seen = new Set();
    for (const g of declared) {
      const cfg = configured[g.id] || {};
      groups.push({ id: g.id, label: `${g.id} · ${cfg.matcher || g.matcher}`, y0: y, y1: y + GL + g.ports.length * PR });
      y += GL;
      for (const p of g.ports) { ins.push({ id: p, y: y + PR / 2 }); seen.add(p); y += PR; }
    }
    for (const p of inputs) if (!seen.has(p)) { ins.push({ id: p, y: y + PR / 2 }); y += PR; }
    const outs = outputs.map((p, i) => ({ id: p, y: HH + 4 + i * PR + PR / 2 }));
    const h = Math.max(y, HH + 4 + outputs.length * PR) + 8;
    return { h: Math.max(h, HH + 20), ins, outs, groups };
  }

  // Boundaries of the compile report (ReportBoundary).
  const HOSTING_ZH = { remote: '远程节点', process: '进程插件', plugin: '动态库插件' };
  const CROSS_ZH = { process: '进程', network: '网络', serialization: '序列化', trust: '信任' };
  const baseName = path => String(path || '').split(/[\\/]/).pop();
  // Short tag text: where the node's code runs.
  function boundaryTag(b) {
    if (b.hosting === 'remote') return `远程 · ${b.location}`;
    if (b.hosting === 'process') return `进程 · ${baseName(b.location)}`;
    return '插件 · 进程内';
  }
  // Full description: who serves the node, the boundaries it crosses, the network and rate.
  function boundaryText(b) {
    const parts = [`${HOSTING_ZH[b.hosting] || b.hosting}：${b.location}`,
      `跨越：${(b.crosses || []).map(c => CROSS_ZH[c] || c).join('、')}边界`];
    if (b.network) parts.push(`网络：${b.network === 'loopback' ? '回环' : '可信网络'}`);
    if (b.bandwidth) parts.push(`带宽：${b.bandwidth}`);
    return parts.join('\n');
  }

  const STATE_COLOR = { Running: 'var(--good)', Starting: 'var(--good)', Completed: 'var(--good)', Failed: 'var(--crit)', Aborted: 'var(--crit)', Paused: 'var(--warn)', Pausing: 'var(--warn)', Draining: 'var(--warn)', Stopping: 'var(--warn)' };

  class GraphCanvas {
    // cb: select(sel), connect(fromRef, toRef), dropType(type, x, y), moved(), toggleGroup(g)
    constructor(host, cb) {
      this.host = host;
      this.cb = cb;
      this.svg = s('svg', { class: 'g', role: 'img', 'aria-label': '数据流图' });
      this.vp = s('g');
      this.lEdge = s('g');
      this.lNode = s('g');
      this.dragLine = s('path', { class: 'e drag', d: '' });
      this.vp.append(this.lEdge, this.lNode, this.dragLine);
      this.svg.append(this.vp);
      this.mini = s('svg', { 'aria-hidden': 'true' });
      this.miniNodes = s('g');
      this.miniView = s('rect', { class: 'mview' });
      this.mini.append(this.miniNodes, this.miniView);
      host.append(this.svg);
      this.view = { x: 0, y: 0, k: 1 };
      this.pos = new Map();
      this.shapes = new Map();
      this.collapsed = new Set();
      this.nodeEls = new Map();
      this.edgeEls = new Map();
      this.contentVer = 0;
      this.metrics = null;
      this.boundaries = new Map();
      this.crossing = new Map();
      this.transfers = new Map();
      this.search = '';
      // Record mode: the set of recording-point keys ("edge:<key>", "out:<node>.<port>",
      // "in:<node>.<port>"); null outside record mode.
      this.rec = null;
      // Debug mode: C.debugMarks() of the session (breakpoints, held nodes and edges); null
      // outside debug mode.
      this.dbg = null;
      this.sel = null;
      this.readonly = true;
      this.stats = { nodes: 0, edges: 0, visibleNodes: 0, visibleEdges: 0, ms: 0 };
      this.raf = 0;
      this.bind();
      new ResizeObserver(() => this.render()).observe(host);
    }

    /* ---------- model ---------- */

    // doc: graph document; types: Map type -> nodeType (engine.info).
    setGraph(doc, types, opts) {
      const o = opts || {};
      this.doc = doc;
      this.types = types;
      this.readonly = !!o.readonly;
      if (o.resetLayout) this.pos.clear();
      this.rebuild();
    }
    rebuild() {
      this.drawn = C.collapse(this.doc, this.collapsed);
      this.byId = new Map(this.drawn.nodes.map(n => [n.id, n]));
      this.shapes.clear();
      for (const n of this.drawn.nodes) {
        this.shapes.set(n.id, n.group ? { h: GROUP_H, ins: [{ id: '', y: GROUP_H / 2 }], outs: [{ id: '', y: GROUP_H / 2 }], groups: [] }
          : shapeOf(n.node, this.types.get(n.node.type)));
      }
      const missing = this.drawn.nodes.filter(n => !this.pos.has(n.id));
      if (missing.length > 1 || this.pos.size === 0) this.autoLayout(false);
      else for (const n of missing) this.pos.set(n.id, this.spawnPoint || this.freeSpot());
      this.spawnPoint = null;
      this.flush();
    }
    // A point near the view's center that no node occupies (for nodes added by click).
    freeSpot() {
      const r = this.host.getBoundingClientRect();
      const p = { x: (r.width / 2 - this.view.x) / this.view.k - NW / 2, y: (r.height / 3 - this.view.y) / this.view.k };
      const taken = (x, y) => [...this.pos.values()].some(q => Math.abs(q.x - x) < NW && Math.abs(q.y - y) < 60);
      for (let i = 0; i < 40 && taken(p.x, p.y); i++) p.x += NW + 60;
      return p;
    }
    autoLayout(fitAfter) {
      const p = C.layout(this.drawn.nodes, this.drawn.edges, id => this.shapes.get(id).h, { colW: NW + 90 });
      this.pos = p;
      this.flush();
      if (fitAfter) this.fit();
    }
    flush() {
      clear(this.lNode); clear(this.lEdge);
      this.nodeEls.clear(); this.edgeEls.clear();
      this.contentVer++;
      this.miniDirty = true;
      this.render();
    }
    setMetrics(m) { this.metrics = m; this.contentVer++; this.render(); }
    // The boundaries of a compile report's graph (null: none known): node id -> boundary,
    // and edge key -> the boundary it crosses (a remote one wins).
    // The transfer nodes the compile report says were inserted (memoryDomainTransitions):
    // edge key -> transfer. They are not in the document, so they are drawn as an edge label.
    setTransfers(list) {
      this.transfers = new Map((list || []).filter(t => t.inserted).map(t => [t.edge, t]));
      this.contentVer++;
      this.render();
    }
    setBoundaries(list) {
      this.boundaries = new Map((list || []).map(b => [b.node, b]));
      this.crossing = new Map();
      for (const b of list || []) {
        for (const k of b.crossings || []) {
          const prev = this.crossing.get(k);
          if (!prev || b.hosting === 'remote') this.crossing.set(k, b);
        }
      }
      this.contentVer++;
      this.render();
    }
    setRecord(rec) { this.rec = rec; this.contentVer++; this.render(); }
    setDebug(marks) { this.dbg = marks; this.contentVer++; this.render(); }
    setSearch(q) { this.search = q.trim().toLowerCase(); this.contentVer++; this.render(); }
    setSelected(sel) { this.sel = sel; this.contentVer++; this.render(); }
    toggleGroup(g, open) {
      const center = this.pos.get('group:' + g);
      if (open === undefined) open = this.collapsed.has(g);
      if (open) this.collapsed.delete(g); else this.collapsed.add(g);
      // Members open where the group was, the group closes on its first member.
      if (!open) {
        const ids = (C.groups(this.doc.nodes).get(g) || []);
        const first = ids.map(id => this.pos.get(id)).find(Boolean);
        if (first) this.pos.set('group:' + g, { x: first.x, y: first.y });
      } else if (center) {
        const ids = C.groups(this.doc.nodes).get(g) || [];
        ids.forEach((id, i) => { if (!this.pos.has(id)) this.pos.set(id, { x: center.x, y: center.y + i * 90 }); });
      }
      this.rebuild();
    }
    collapseAll(on) {
      this.collapsed = on ? new Set(C.groups(this.doc.nodes || []).keys()) : new Set();
      this.pos.clear();
      this.rebuild();
      this.fit();
    }
    matches(n) {
      if (!this.search) return true;
      if (n.group) return n.members.some(id => id.toLowerCase().includes(this.search));
      return n.id.toLowerCase().includes(this.search) || String(n.node.type).toLowerCase().includes(this.search);
    }
    // Centers the first match of the search (opening its group).
    focusSearch() {
      if (!this.search) return false;
      const node = (this.doc.nodes || []).find(n => n.id.toLowerCase().includes(this.search) || String(n.type).toLowerCase().includes(this.search));
      if (!node) return false;
      const g = C.groupOf(node.id);
      if (g && this.collapsed.has(g)) this.toggleGroup(g, true);
      this.center(node.id);
      this.cb.select({ kind: 'node', id: node.id });
      return true;
    }
    center(id) {
      const p = this.pos.get(id);
      if (!p) return;
      const r = this.host.getBoundingClientRect();
      this.view.k = Math.max(this.view.k, 0.8);
      this.view.x = r.width / 2 - (p.x + NW / 2) * this.view.k;
      this.view.y = r.height / 2 - (p.y + 30) * this.view.k;
      this.render();
    }
    bounds() {
      let x0 = Infinity, y0 = Infinity, x1 = -Infinity, y1 = -Infinity;
      for (const n of this.drawn.nodes) {
        const p = this.pos.get(n.id), h = this.shapes.get(n.id).h;
        x0 = Math.min(x0, p.x); y0 = Math.min(y0, p.y); x1 = Math.max(x1, p.x + NW); y1 = Math.max(y1, p.y + h);
      }
      return x0 === Infinity ? { x: 0, y: 0, w: 1, h: 1 } : { x: x0, y: y0, w: x1 - x0, h: y1 - y0 };
    }
    fit() {
      const r = this.host.getBoundingClientRect();
      const b = this.bounds();
      const k = Math.min(1.2, Math.max(0.05, Math.min((r.width - 80) / b.w, (r.height - 100) / b.h)));
      this.view = { k, x: (r.width - b.w * k) / 2 - b.x * k, y: (r.height - b.h * k) / 2 - b.y * k + 20 };
      this.render();
    }
    zoom(f, cx, cy) {
      const r = this.host.getBoundingClientRect();
      const px = cx === undefined ? r.width / 2 : cx, py = cy === undefined ? r.height / 2 : cy;
      const k = Math.min(3, Math.max(0.03, this.view.k * f));
      this.view.x = px - (px - this.view.x) * (k / this.view.k);
      this.view.y = py - (py - this.view.y) * (k / this.view.k);
      this.view.k = k;
      this.render();
    }
    toGraph(clientX, clientY) {
      const r = this.svg.getBoundingClientRect();
      return { x: (clientX - r.left - this.view.x) / this.view.k, y: (clientY - r.top - this.view.y) / this.view.k };
    }

    /* ---------- rendering ---------- */

    render() {
      if (!this.raf) this.raf = requestAnimationFrame(() => { this.raf = 0; this.draw(); });
    }
    portPoint(id, port, dir) {
      const p = this.pos.get(id), sh = this.shapes.get(id);
      if (!p || !sh) return null;
      const list = dir === 'out' ? sh.outs : sh.ins;
      const row = list.find(r => r.id === port) || list[0] || { y: HH / 2 };
      return { x: p.x + (dir === 'out' ? NW : 0), y: p.y + row.y };
    }
    draw() {
      if (!this.drawn) return;
      const t0 = performance.now();
      const { x, y, k } = this.view;
      this.vp.setAttribute('transform', `translate(${x} ${y}) scale(${k})`);
      const r = this.host.getBoundingClientRect();
      const view = { x: -x / k, y: -y / k, w: r.width / k, h: r.height / k };
      const lod = k < LOD;
      if (lod !== this.lod) { this.lod = lod; this.contentVer++; this.svg.classList.toggle('lod', lod); }
      // Nodes.
      const boxes = [];
      for (const n of this.drawn.nodes) {
        const p = this.pos.get(n.id);
        boxes.push({ id: n.id, x: p.x, y: p.y, w: NW, h: this.shapes.get(n.id).h });
      }
      const visible = C.cull(boxes, view, 60 / k);
      const keep = new Set();
      for (const b of visible) {
        keep.add(b.id);
        let el = this.nodeEls.get(b.id);
        if (!el || el._ver !== this.contentVer) {
          const fresh = this.nodeEl(this.byId.get(b.id));
          fresh._ver = this.contentVer;
          if (el) el.replaceWith(fresh); else this.lNode.appendChild(fresh);
          el = fresh;
          this.nodeEls.set(b.id, el);
        }
        if (el._x !== b.x || el._y !== b.y) {
          el.setAttribute('transform', `translate(${b.x} ${b.y})`);
          el._x = b.x; el._y = b.y;
        }
      }
      for (const [id, el] of this.nodeEls) if (!keep.has(id)) { el.remove(); this.nodeEls.delete(id); }
      // Edges: drawn when their bounding box meets the view.
      const ekeep = new Set();
      let ve = 0;
      for (const e of this.drawn.edges) {
        const a = this.portPoint(e.from, e.fromPort, 'out'), b = this.portPoint(e.to, e.toPort, 'in');
        if (!a || !b) continue;
        const bx = Math.min(a.x, b.x), by = Math.min(a.y, b.y);
        if (!C.cull([{ x: bx, y: by, w: Math.abs(a.x - b.x) + 1, h: Math.abs(a.y - b.y) + 1 }], view, 20 / k).length) continue;
        ve++;
        ekeep.add(e.key);
        const d = lod ? `M${a.x} ${a.y}L${b.x} ${b.y}` : (() => {
          const dx = Math.max(40, Math.abs(b.x - a.x) * 0.45);
          return `M${a.x} ${a.y}C${a.x + dx} ${a.y} ${b.x - dx} ${b.y} ${b.x} ${b.y}`;
        })();
        let el = this.edgeEls.get(e.key);
        if (!el || el._ver !== this.contentVer) {
          const fresh = this.edgeEl(e);
          fresh._ver = this.contentVer;
          if (el) el.replaceWith(fresh); else this.lEdge.appendChild(fresh);
          el = fresh;
          this.edgeEls.set(e.key, el);
          el._d = null;
        }
        if (el._d !== d) {
          for (const p of el.querySelectorAll('path')) p.setAttribute('d', d);
          const lab = el.querySelector('.elab');
          if (lab) lab.setAttribute('transform', `translate(${(a.x + b.x) / 2} ${(a.y + b.y) / 2})`);
          el._d = d;
        }
      }
      for (const [key, el] of this.edgeEls) if (!ekeep.has(key)) { el.remove(); this.edgeEls.delete(key); }
      this.drawMini(view);
      this.stats = { nodes: this.drawn.nodes.length, edges: this.drawn.edges.length, visibleNodes: visible.length, visibleEdges: ve, ms: performance.now() - t0 };
      if (this.cb.drawn) this.cb.drawn(this.stats);
    }
    drawMini(view) {
      const b = this.bounds();
      const pad = 40;
      if (this.miniDirty) {
        this.miniDirty = false;
        clear(this.miniNodes);
        this.mini.setAttribute('viewBox', `${b.x - pad} ${b.y - pad} ${b.w + 2 * pad} ${b.h + 2 * pad}`);
        for (const n of this.drawn.nodes) {
          const p = this.pos.get(n.id);
          this.miniNodes.appendChild(s('rect', { x: p.x, y: p.y, width: NW, height: this.shapes.get(n.id).h, class: n.group ? 'mgroup' : '' }));
        }
      }
      this.miniView.setAttribute('x', view.x); this.miniView.setAttribute('y', view.y);
      this.miniView.setAttribute('width', view.w); this.miniView.setAttribute('height', view.h);
    }

    nodeMetrics(id) { return this.metrics && this.metrics.nodes ? this.metrics.nodes[id] : null; }

    nodeEl(n) {
      const sh = this.shapes.get(n.id);
      const selected = this.sel && this.sel.kind === 'node' && this.sel.id === n.id;
      const held = this.dbg && (n.group ? n.members.some(id => this.dbg.stopNodes.has(id)) : this.dbg.stopNodes.has(n.id));
      const cls = ['node', selected ? 'sel' : '', this.matches(n) ? '' : 'dimmed', n.group ? 'grp' : '', held ? 'paused' : ''].join(' ');
      const g = s('g', { class: cls, 'data-id': n.id });
      const m = n.group ? null : this.nodeMetrics(n.id);
      const st = this.metrics && this.metrics.state;
      const b = n.group ? null : this.boundaries.get(n.id);
      if (b) g.classList.add('bnd', `bnd-${b.hosting}`);
      if (this.lod) {
        g.append(s('rect', { class: 'nbody', width: NW, height: sh.h, rx: 6 }));
        if (m) g.append(s('rect', { class: 'stbar', width: NW, height: 6, style: { fill: m.errors ? 'var(--crit)' : STATE_COLOR[st] || 'var(--ink-3)' } }));
        return g;
      }
      g.append(s('rect', { class: 'nbody', width: NW, height: sh.h, rx: 6 }), s('rect', { class: 'nhead', width: NW, height: HH, rx: 6 }));
      if (n.group) {
        g.append(s('text', { class: 'nt', x: 12, y: 22 }, `${n.group}-*`),
          s('text', { class: 'ns', x: 12, y: 40 }, `${n.members.length} 个节点 · 双击展开`),
          s('circle', { class: 'port', cx: 0, cy: GROUP_H / 2, r: 4.5 }), s('circle', { class: 'port', cx: NW, cy: GROUP_H / 2, r: 4.5 }));
        return g;
      }
      const node = n.node;
      const type = this.types.get(node.type);
      if (m) g.append(s('rect', { class: 'stbar', x: 0, y: 6, width: 3, height: sh.h - 12, style: { fill: m.errors ? 'var(--crit)' : STATE_COLOR[st] || 'var(--ink-3)' } }));
      g.append(s('text', { class: 'nt', x: 12, y: 19 }, node.id),
        s('text', { class: 'ns', x: 12, y: 34 }, type ? `${node.type}@${type.version}` : `${node.type} · 未注册`));
      if (node.domain) g.append(s('text', { class: 'ns dom-t', x: NW - 10, y: 19, 'text-anchor': 'end' }, node.domain));
      for (const gr of sh.groups) {
        g.append(s('path', { class: 'brk', d: `M8 ${gr.y0 + GL - 2}V${gr.y1 - 3}` }),
          s('text', { class: 'grpl', x: 12, y: gr.y0 + 10 }, gr.label));
      }
      for (const p of sh.ins) {
        g.append(s('circle', { class: 'port in', cx: 0, cy: p.y, r: 4.5, 'data-port': `in:${p.id}` }), s('text', { class: 'pt', x: 14, y: p.y + 4 }, p.id));
      }
      for (const p of sh.outs) {
        g.append(s('circle', { class: 'port out', cx: NW, cy: p.y, r: 4.5, 'data-port': `out:${p.id}` }), s('text', { class: 'pt', x: NW - 14, y: p.y + 4, 'text-anchor': 'end' }, p.id));
      }
      if (this.rec) {
        for (const p of sh.ins) g.append(recMark(`in:${node.id}.${p.id}`, this.rec, -14, p.y, `输入端口 ${node.id}.${p.id}`));
        for (const p of sh.outs) g.append(recMark(`out:${node.id}.${p.id}`, this.rec, NW + 14, p.y, `输出端口 ${node.id}.${p.id}`));
      }
      if (this.dbg) {
        const list = this.dbg.nodes.get(node.id) || [];
        g.append(bpkMark(`node:${node.id}`, list, -14, 22, `节点 ${node.id}`, '节点前断点'));
        if (held) g.append(s('text', { class: 'held-t', x: NW - 10, y: 34, 'text-anchor': 'end' }, '已停住'));
      }
      if (m) {
        const txt = `p95 ${C.fmtNs(m.p95Ns)} · ${C.fmtRate(m.activationsRate)}${m.errors ? ` · ${m.errors} 错误` : ''}`;
        g.append(s('text', { class: `metric${m.errors ? ' w' : ''}`, x: NW - 10, y: sh.h - 6, 'text-anchor': 'end' }, txt));
      }
      if (b) {
        const text = boundaryTag(b);
        const w = Math.min(NW, text.length * 6.2 + 12);
        g.append(s('g', { class: 'btag', transform: 'translate(0 -18)' },
          s('title', null, boundaryText(b)), s('rect', { width: w, height: 14, rx: 3 }), s('text', { x: 6, y: 10.5 }, text)));
      }
      if (type === undefined) g.classList.add('unknown');
      return g;
    }
    edgeEl(e) {
      const sel = this.sel && this.sel.kind === 'edge' && this.sel.id === e.key;
      const em = e.edge && this.metrics && this.metrics.edges ? this.metrics.edges[e.key] : null;
      const bp = em && (em.backpressureRate > 0 || em.droppedRate > 0);
      const fromNode = this.byId.get(e.from), toNode = this.byId.get(e.to);
      const dim = this.search && !((fromNode && this.matches(fromNode)) || (toNode && this.matches(toNode)));
      // Memory Domain conversion (FR-WEB-022): the ports' memory domains differ.
      let conv = null;
      if (e.edge && fromNode && toNode && fromNode.node && toNode.node) {
        const ft = this.types.get(fromNode.node.type), tt = this.types.get(toNode.node.type);
        const fp = ft && ft.outputs.find(p => p.id === e.fromPort), tp = tt && tt.inputs.find(p => p.id === e.toPort);
        if (fp && tp && fp.memoryDomain !== tp.memoryDomain) conv = `${fp.memoryDomain}→${tp.memoryDomain}`;
      }
      // The compiler runs it through an inserted fe.transfer node (read-only, not in the document).
      const transfer = e.edge ? this.transfers.get(e.key) : null;
      if (transfer) conv = `${transfer.from}→${transfer.to} · 自动转换`;
      // Packets crossing a process or network boundary are serialized and copied.
      const cross = e.edge ? this.crossing.get(e.key) : null;
      const kind = cross ? (cross.hosting === 'remote' ? 'net' : 'ipc') : '';
      const g = s('g', { class: `edge${dim ? ' dimmed' : ''}`, 'data-edge': e.key });
      const held = this.dbg && e.edge && this.dbg.stopEdges.has(e.key);
      g.append(s('path', { class: `e${sel ? ' sel' : ''}${bp ? ' bp' : ''}${e.edge ? '' : ' agg'}${kind ? ' ' + kind : ''}${held ? ' held' : ''}` }));
      if (!this.lod) {
        g.append(s('path', { class: 'ehit', 'data-edge': e.key }));
        if (this.rec && e.edge) {
          const mark = recMark(`edge:${e.key}`, this.rec, 0, 0, `边 ${e.key}`);
          mark.classList.add('elab');
          g.append(mark);
        } else if (this.dbg && e.edge) {
          const mark = bpkMark(`edge:${e.key}`, this.dbg.edges.get(e.key) || [], 0, 0, `边 ${e.key}`, 'Edge 断点');
          mark.classList.add('elab');
          g.append(mark);
        } else if (cross && !em) {
          const text = kind === 'net' ? '网络 · 序列化' : 'IPC · 序列化';
          const w = text.length * 9 + 26;
          g.append(s('g', { class: `elab xb ${kind}` }, s('title', null, boundaryText(cross)),
            s('rect', { x: -w / 2, y: -8, width: w, height: 16, rx: 3 }),
            s('rect', { class: 'glyph', x: -w / 2 + 5, y: -5, width: 10, height: 10, rx: 2 }),
            s('text', { class: 'glyph-t', x: -w / 2 + 10, y: 3, 'text-anchor': 'middle' }, 'S'),
            s('text', { x: 8, y: 3.5, 'text-anchor': 'middle' }, text)));
        } else if (em) {
          const text = `${C.fmtRate(em.pushedRate)} · 队列 ${em.depth}/${em.maxPackets}${em.droppedRate > 0 ? ` · 丢弃 ${C.fmtRate(em.droppedRate)}` : ''}${em.coalescedRate > 0 ? ` · 合并 ${C.fmtRate(em.coalescedRate)}` : ''}`;
          const w = text.length * 5.6 + 12;
          g.append(s('g', { class: `elab${bp ? ' bp' : ''}` }, s('rect', { x: -w / 2, y: -8, width: w, height: 16, rx: 3 }), s('text', { x: 0, y: 3.5, 'text-anchor': 'middle' }, text)));
        } else if (conv) {
          g.append(s('g', { class: `elab conv${transfer ? ' auto' : ''}` },
            transfer ? s('title', null, `编译时插入的转换节点 ${transfer.node}（${transfer.from} → ${transfer.to}，只读）`) : null,
            s('path', { class: 'glyph', d: 'M0 -6L6 0L0 6L-6 0Z' }), s('text', { x: 10, y: 3.5 }, conv)));
        }
      }
      return g;
    }

    /* ---------- interaction ---------- */

    bind() {
      const svg = this.svg;
      let drag = null;
      svg.addEventListener('pointerdown', e => {
        if (e.button !== 0) return;
        const recEl = this.rec && e.target.closest('[data-rec]');
        if (recEl) {
          if (this.cb.toggleRecord) this.cb.toggleRecord(recEl.dataset.rec);
          return;
        }
        const bpkEl = this.dbg && e.target.closest('[data-bpk]');
        if (bpkEl) {
          if (this.cb.breakMark) this.cb.breakMark(bpkEl.dataset.bpk);
          return;
        }
        const port = e.target.closest('[data-port]');
        const nodeEl = e.target.closest('.node');
        const edgeEl = e.target.closest('[data-edge]');
        const p = this.toGraph(e.clientX, e.clientY);
        if (port && nodeEl && port.dataset.port.startsWith('out:') && !this.readonly) {
          drag = { kind: 'connect', from: `${nodeEl.dataset.id}.${port.dataset.port.slice(4)}`, a: this.portPoint(nodeEl.dataset.id, port.dataset.port.slice(4), 'out') };
        } else if (nodeEl) {
          const id = nodeEl.dataset.id;
          const n = this.byId.get(id);
          this.cb.select(n.group ? { kind: 'group', id: n.group } : { kind: 'node', id });
          const q = this.pos.get(id);
          drag = { kind: 'node', id, dx: p.x - q.x, dy: p.y - q.y, moved: false };
        } else if (edgeEl) {
          const e2 = this.drawn.edges.find(x => x.key === edgeEl.dataset.edge);
          this.cb.select(e2 && e2.edge ? { kind: 'edge', id: e2.key } : null);
          return;
        } else {
          drag = { kind: 'pan', x: e.clientX - this.view.x, y: e.clientY - this.view.y, moved: false };
          this.host.classList.add('panning');
        }
        try { svg.setPointerCapture(e.pointerId); } catch (_) { /* synthetic event */ }
      });
      svg.addEventListener('pointermove', e => {
        if (!drag) return;
        if (drag.kind === 'pan') {
          this.view.x = e.clientX - drag.x; this.view.y = e.clientY - drag.y; drag.moved = true;
          this.render();
        } else if (drag.kind === 'node') {
          const p = this.toGraph(e.clientX, e.clientY);
          this.pos.set(drag.id, { x: p.x - drag.dx, y: p.y - drag.dy, layer: 0 });
          drag.moved = true;
          this.miniDirty = true;
          this.render();
        } else if (drag.kind === 'connect') {
          const b = this.toGraph(e.clientX, e.clientY);
          const dx = Math.max(40, Math.abs(b.x - drag.a.x) * 0.45);
          this.dragLine.setAttribute('d', `M${drag.a.x} ${drag.a.y}C${drag.a.x + dx} ${drag.a.y} ${b.x - dx} ${b.y} ${b.x} ${b.y}`);
        }
      });
      const end = e => {
        if (!drag) return;
        const d = drag;
        drag = null;
        this.host.classList.remove('panning');
        if (d.kind === 'pan' && !d.moved) this.cb.select(null);
        if (d.kind === 'node' && d.moved && this.cb.moved) this.cb.moved();
        if (d.kind === 'connect') {
          this.dragLine.setAttribute('d', '');
          const under = document.elementFromPoint(e.clientX, e.clientY);
          const port = under && under.closest('[data-port^="in:"]');
          const nodeEl = under && under.closest('.node');
          if (port && nodeEl) this.cb.connect(d.from, `${nodeEl.dataset.id}.${port.dataset.port.slice(3)}`);
        }
      };
      svg.addEventListener('pointerup', end);
      svg.addEventListener('pointercancel', end);
      svg.addEventListener('dblclick', e => {
        const nodeEl = e.target.closest('.node');
        const n = nodeEl && this.byId.get(nodeEl.dataset.id);
        if (n && n.group) this.toggleGroup(n.group, true);
      });
      svg.addEventListener('wheel', e => {
        e.preventDefault();
        const r = svg.getBoundingClientRect();
        this.zoom(Math.exp(-e.deltaY * 0.0015), e.clientX - r.left, e.clientY - r.top);
      }, { passive: false });
      this.host.addEventListener('dragover', e => { if (!this.readonly) e.preventDefault(); });
      this.host.addEventListener('drop', e => {
        const type = e.dataTransfer.getData('text/x-fe-type');
        if (!type || this.readonly) return;
        e.preventDefault();
        const p = this.toGraph(e.clientX, e.clientY);
        this.spawnPoint = { x: p.x - NW / 2, y: p.y - 20 };
        this.cb.dropType(type);
      });
    }
  }

  // A recording-point toggle (FR-WEB-060) at (x, y): a ring, filled while `key` is in `rec`.
  function recMark(key, rec, x, y, what) {
    const on = rec.has(key);
    return s('g', { class: `rec${on ? ' on' : ''}`, 'data-rec': key, transform: `translate(${x} ${y})`, role: 'switch', 'aria-checked': String(on) },
      s('title', null, `${on ? '取消录制点' : '设为录制点'}：${what}`),
      s('circle', { class: 'o', r: 6.5 }), s('circle', { class: 'i', r: 3.2 }));
  }

  // A breakpoint mark (FR-WEB-062) at (x, y): filled while breakpoints are set there.
  // Clicking an empty mark adds a plain breakpoint (`plain`); a filled one selects the node
  // or edge, whose inspector lists its breakpoints.
  function bpkMark(key, list, x, y, what, plain) {
    const on = list.length > 0;
    const hits = list.reduce((a, b) => a + (Number(b.hits) || 0), 0);
    return s('g', { class: `bpk${on ? ' on' : ''}`, 'data-bpk': key, transform: `translate(${x} ${y})`, role: 'button' },
      s('title', null, on ? `${what}：${list.length} 个断点（命中 ${hits} 次），点击查看` : `添加${plain}：${what}`),
      s('circle', { r: 5.5 }));
  }

  // The boundary legend shown on the canvas when the graph has boundaries.
  function legend() {
    const { h } = root.FEDom;
    const line = cls => s('svg', { viewBox: '0 0 28 10' }, s('path', { class: `e ${cls}`, d: 'M1 5H27' }));
    const box = cls => s('svg', { viewBox: '0 0 28 10' }, s('rect', { class: `nb ${cls}`, x: 2, y: 1, width: 24, height: 8, rx: 2 }));
    return h('div', { class: 'legend', 'aria-label': '边界图例' },
      h('span', null, line(''), '进程内 · 零拷贝'),
      h('span', null, line('ipc'), 'IPC · 序列化'),
      h('span', null, line('net'), '网络 · 序列化'),
      h('span', null, box('remote'), '远程节点'),
      h('span', null, box('process'), '进程插件'),
      h('span', null, box('plugin'), '动态库插件（信任边界）'));
  }

  root.FEGraph = { GraphCanvas, shapeOf, NW, boundaryTag, boundaryText, legend, HOSTING_ZH, CROSS_ZH };
})(window);
