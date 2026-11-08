/* FlowEngine Web Studio: recording timeline (FR-WEB-061). Lanes for phase and run-state
   transitions, Packets, errors, Barriers, Config Epochs, Operations and other entries of a
   recording (recording.timeline, docs/control-api.md "Recording timeline"), or of the live
   event stream. The browser never holds a whole recording: the Packet lane is the server's
   overview (bins estimated from the chunk index), and entries are fetched page by page for
   the visible window only (at most MAX_HELD). Wheel zooms, drag pans, a click selects the
   nearest entry and shows its header and metadata (no payloads: that is the debugger's). */
'use strict';

(function (root) {
  const { h, s, clear, replace, icon, toast, select, kv } = root.FEDom;
  const C = root.FECore;
  const App = root.FEApp;
  const { S, btn, call, report } = App;

  const LIVE = '@live';
  const PAGE = 300;
  const MAX_HELD = 5000;
  const MIN_SPAN = 1000;  // ns
  const LW = 92, H = 182;
  // Lanes: id, label, y (center), kinds drawn there.
  const LANES = [
    ['phase', '阶段 / Run', 14, ['phase']],
    ['packet', 'Packet', 46, ['packet']],
    ['error', '错误', 78, ['error']],
    ['barrier', 'Barrier', 100, ['barrier']],
    ['config', 'Config Epoch', 122, ['config']],
    ['operation', 'Operation', 144, ['operation']],
    ['other', '事件 / 标记', 166, ['event', 'marker']],
  ];
  const KIND_ZH = { phase: '阶段', packet: 'Packet', error: '错误', barrier: 'Barrier', config: 'Config Epoch', operation: 'Operation', event: '事件', marker: '标记' };
  const laneOf = e => e.kind === 'event' || e.kind === 'marker' ? 'other' : e.kind;

  const det = e => e.details || {};
  // One line describing an entry (lists and tooltips).
  function summary(e, header) {
    if (e.packet) {
      const p = e.packet;
      const ch = header && header.channels ? header.channels.find(c => c.id === p.channel) : null;
      const where = ch ? (ch.edge || `${ch.fromNode}.${ch.fromPort}`) : `通道 ${p.channel}`;
      return `${p.control && p.control !== 'None' ? p.control + ' ' : ''}frame ${p.frame} · stream ${p.streamKey} · ${where}`;
    }
    if (e.event) {
      const ev = e.event, d = det(e);
      const err = ev.error && ev.error.code !== 'Ok' ? ` · ${ev.error.code}` : '';
      switch (ev.kind) {
        case 'RunStateChanged': return `Run ${ev.runId} → ${ev.runState || d['run.state'] || ''}${err}`;
        case 'RunPlan': return `${d.run_event || (ev.runEvent && ev.runEvent.kind) || 'RunPlan'} ${d['run_event.phase'] || (ev.runEvent && ev.runEvent.phase) || ''}${err}`;
        case 'ConfigCommitted': return `Config Epoch ${d['config.epoch'] || (ev.config && ev.config.epoch) || ev.configEpoch}${ev.graph ? ' · ' + ev.graph : ''}`;
        case 'Operation': return `${d['operation.name'] || (ev.operation && ev.operation.operation) || ''} @ ${d['operation.node'] || ev.node} · ${d['operation.state'] || (ev.operation && ev.operation.state) || ''}${err}`;
        case 'Checkpoint': return `检查点 ${d['checkpoint.name'] || (ev.checkpoint && ev.checkpoint.name) || ''}${err}`;
        default: return `${e.log ? '日志' : ev.kind} ${ev.node ? ev.node + ' ' : ''}${ev.message || ''}${err}`;
      }
    }
    if (e.loss) return `丢失 ${e.loss.count} 条（${e.loss.reason}）`;
    if (e.trigger) return `触发：${e.trigger.reason}`;
    if (e.artifact) return `Artifact ${e.artifact.name}`;
    if (e.levelChange) return `级别 → ${e.levelChange.level}（${e.levelChange.reason}）`;
    return e.entry || e.kind;
  }
  // Short mark label on a lane.
  function tag(e) {
    if (e.kind === 'config') return `E${det(e)['config.epoch'] || (e.event.config && e.event.config.epoch) || e.event.configEpoch}`;
    if (e.kind === 'barrier') return e.packet ? `B${e.packet.frame}` : 'CP';
    if (e.kind === 'phase') {
      const ev = e.event, d = det(e);
      if (ev.kind === 'RunStateChanged') return ev.runState || d['run.state'] || '';
      return d['run_event.phase'] || (ev.runEvent && ev.runEvent.phase) || d.run_event || '';
    }
    return '';
  }

  class Timeline {
    // host: element; opts: {source: recording name ('' = active or last, LIVE = live events)}.
    constructor(host, opts) {
      this.host = host;
      this.source = (opts && opts.source) || '';
      this.kinds = new Set(['phase', 'error', 'barrier', 'config', 'operation', 'event', 'marker']);
      this.header = null; this.overview = null;
      this.bounds = null; this.win = null;
      this.entries = []; this.next = null; this.complete = true; this.scanned = 0;
      this.sel = null; this.req = 0; this.timer = 0; this.listPage = 0;
      this.ctl = h('div', { class: 'ctl' });
      this.svgHost = h('div', { class: 'tlsvg' });
      this.svg = s('svg', { role: 'img', 'aria-label': '录制时间线', height: H });
      this.svgHost.append(this.svg);
      this.status = h('div', { class: 'tlstat muted' });
      this.list = h('div', { class: 'tllist' });
      this.detail = h('aside', { class: 'tldet', 'aria-label': '条目详情' });
      replace(host, h('div', { class: 'tl tlv' }, h('div', { class: 'tlmain' }, this.ctl, this.svgHost, this.status, this.list), this.detail));
      this.bind();
      this.ro = new ResizeObserver(() => this.draw());
      this.ro.observe(this.svgHost);
      this.drawControls([]);
      this.drawDetail();
      this.load();
      App.Timeline.current = this;  // For diagnostics in the browser console.
    }
    dispose() {
      this.ro.disconnect(); clearTimeout(this.timer); this.req++;
      if (App.Timeline.current === this) App.Timeline.current = null;
    }

    /* ---------- data ---------- */

    width() { return Math.max(320, this.svgHost.clientWidth || 640); }
    bins() { return Math.max(20, Math.min(2000, Math.floor((this.width() - LW - 8) / 3))); }
    kindsArg() { return [...this.kinds]; }

    // attempt: retries so far of a recording that could not be read yet (C.tlRetryDelay).
    async load(source, attempt) {
      if (source !== undefined) this.source = source;
      clearTimeout(this.timer);
      // Responses to earlier requests (pages of another source) are dropped from here on.
      const req = ++this.req;
      this.header = null; this.overview = null; this.entries = []; this.sel = null; this.bounds = null; this.win = null;
      let names = [];
      try { names = await call('recordings.list', {}, null); } catch (_) { /* listed below as unavailable */ }
      if (req !== this.req) return;
      this.names = names;
      if (this.source === LIVE) { this.loadLive(); return; }
      let r;
      try {
        r = await call('recording.timeline', { recording: this.source, kinds: this.kindsArg(), limit: PAGE, buckets: this.bins() }, null);
      } catch (e) {
        if (req !== this.req) return;
        this.drawControls(names);
        // An active recording is unreadable until its first segment is written: try again.
        const n = attempt || 0;
        const delay = C.tlRetryDelay(e, n, S.recording, this.source);
        if (delay != null) {
          replace(this.status, `正在等待录制写入首个分段…（第 ${n + 1} 次重试）`);
          this.timer = setTimeout(() => { if (req === this.req) this.load(undefined, n + 1); }, delay);
          clear(this.list);
          this.draw();
          return;
        }
        replace(this.status, e.status === 404 ? '还没有录制。在图编辑器的“录制”模式中配置录制点并开始录制。' : `无法读取录制：${e.code || ''} ${e.message}`);
        clear(this.list);
        this.draw();
        return;
      }
      if (req !== this.req) return;
      this.header = r.recording;
      this.source = this.source || r.recording.name;
      const lo = r.recording.minTimeNs, hi = Math.max(r.recording.maxTimeNs, lo + MIN_SPAN);
      this.bounds = { t0: lo, t1: hi };
      this.win = { t0: lo, t1: hi };
      this.take(r, false);
      this.drawControls(names);
    }
    loadLive() {
      const evs = S.events.filter(e => e.sequence > 0 && e.timeNs);
      this.header = { name: '实时事件', live: true, channels: [], clockSync: null, entries: evs.length };
      this.entries = evs.map(C.tlFromEvent);
      const lo = evs.length ? Math.min(...evs.map(e => e.timeNs)) : 0;
      const hi = evs.length ? Math.max(...evs.map(e => e.timeNs)) : MIN_SPAN;
      const follow = !this.win || !this.bounds || this.win.t1 >= this.bounds.t1;
      const span = this.win ? this.win.t1 - this.win.t0 : 0;
      this.bounds = { t0: lo, t1: Math.max(hi, lo + MIN_SPAN) };
      this.win = follow || !this.win ? (span && span < this.bounds.t1 - this.bounds.t0 ? { t0: this.bounds.t1 - span, t1: this.bounds.t1 } : Object.assign({}, this.bounds)) : C.tlClamp(this.win, this.bounds);
      this.overview = null; this.complete = true; this.next = null;
      this.drawControls(this.names || []);
      this.drawAll();
    }
    // New events arrived (App.onLive): only the live source follows them.
    liveTick() { if (this.source === LIVE) this.loadLive(); }

    // Fetches the window's first page and overview (debounced while zooming or panning).
    refetch() {
      if (this.source === LIVE) { this.drawAll(); return; }
      // The cursor belongs to the old window: no 加载更多 until the new window's first page.
      this.next = null;
      this.complete = true;
      this.draw();
      this.drawStatus();
      clearTimeout(this.timer);
      this.timer = setTimeout(() => this.fetchWindow(), 160);
    }
    async fetchWindow() {
      if (!this.header || this.header.live) return;
      const req = ++this.req;
      try {
        const r = await call('recording.timeline', {
          recording: this.source, kinds: this.kindsArg(), limit: PAGE, buckets: this.bins(),
          fromTimeNs: Math.floor(this.win.t0), toTimeNs: Math.ceil(this.win.t1),
        }, null);
        if (req === this.req) this.take(r, false);
      } catch (e) { if (req === this.req) report(e, '读取时间线'); }
    }
    async more() {
      if (this.complete || this.next == null || !this.win) return;
      const req = ++this.req;
      try {
        const r = await call('recording.timeline', {
          recording: this.source, kinds: this.kindsArg(), limit: PAGE, after: this.next,
          fromTimeNs: Math.floor(this.win.t0), toTimeNs: Math.ceil(this.win.t1),
        }, null);
        if (req === this.req) this.take(r, true);
      } catch (e) { if (req === this.req) report(e, '读取时间线'); }
    }
    take(r, append) {
      this.header = r.recording;
      if (r.overview) this.overview = r.overview;
      this.entries = append ? this.entries.concat(r.entries) : r.entries;
      if (this.entries.length > MAX_HELD) this.entries.length = MAX_HELD;
      this.next = r.next; this.complete = r.complete; this.scanned = r.scanned;
      if (!append) this.listPage = 0;
      if (this.sel && !this.entries.some(e => e.sequence === this.sel.sequence)) this.sel = null;
      this.drawAll();
    }

    /* ---------- drawing ---------- */

    drawAll() { this.draw(); this.drawStatus(); this.drawList(); this.drawDetail(); }

    drawControls(names) {
      const opts = [];
      for (const n of names) opts.push([n.name, `${n.name}${n.active ? '（录制中）' : ''} · ${C.fmtBytes(n.bytes)}`]);
      if (this.source && this.source !== LIVE && !names.some(n => n.name === this.source)) opts.unshift([this.source, this.source]);
      if (!opts.length) opts.push(['', '最近的录制']);
      opts.push([LIVE, '实时事件（浏览器内最近 1000 条）']);
      const srcSel = select(opts, this.source, { 'aria-label': '时间线来源', class: 'inp' });
      srcSel.addEventListener('change', () => this.load(srcSel.value));
      const chips = h('div', { class: 'chips', role: 'group', 'aria-label': '类型过滤' }, C.TL_KINDS.map(k => h('button', {
        type: 'button', class: `chip k-${k}${this.kinds.has(k) ? ' on' : ''}`, 'aria-pressed': String(this.kinds.has(k)),
        title: k === 'packet' ? '在列表中逐条列出 Packet（泳道始终显示密度）' : `显示 ${KIND_ZH[k]}`,
        onclick: () => {
          if (this.kinds.has(k)) this.kinds.delete(k); else this.kinds.add(k);
          this.drawControls(this.names || names);
          if (this.source === LIVE) this.drawAll(); else this.refetch();
        },
      }, KIND_ZH[k])));
      replace(this.ctl, srcSel,
        btn('', { icon: 'plus', cls: 'sm icon', title: '放大', on: () => this.zoomBy(0.5, 0.5) }),
        btn('', { icon: 'minus', cls: 'sm icon', title: '缩小', on: () => this.zoomBy(2, 0.5) }),
        btn('', { icon: 'fit', cls: 'sm icon', title: '整个录制', on: () => { if (this.bounds) { this.win = Object.assign({}, this.bounds); this.refetch(); } } }),
        btn('', { icon: 'retry', cls: 'sm icon', title: '重新读取（录制中的录制会继续增长）', on: () => this.load() }),
        chips);
    }
    zoomBy(f, at) {
      if (!this.win) return;
      this.win = C.tlZoom(this.win, f, at, this.bounds, MIN_SPAN);
      this.refetch();
    }
    x(t) {
      const W = this.width();
      return LW + ((t - this.win.t0) / Math.max(1, this.win.t1 - this.win.t0)) * (W - LW - 8);
    }
    visible() { return this.entries.filter(e => C.tlWanted(e, this.kinds) && e.timeNs >= this.win.t0 && e.timeNs <= this.win.t1); }
    draw() {
      const W = this.width();
      const svg = this.svg;
      clear(svg);
      svg.setAttribute('viewBox', `0 0 ${W} ${H}`);
      svg.setAttribute('width', W);
      for (const [, label, y] of LANES) {
        svg.append(s('text', { class: 'trk', x: 0, y: y + 4 }, label), s('line', { class: 'grid', x1: LW, x2: W, y1: y + 10, y2: y + 10 }));
      }
      if (!this.win) return;
      const origin = this.header && !this.header.live ? this.header.minTimeNs : this.bounds.t0;
      const { ticks } = C.tlTicks(this.win.t0 - origin, this.win.t1 - origin, Math.max(2, Math.floor((W - LW) / 110)));
      for (const t of ticks) svg.append(s('text', { x: this.x(t + origin), y: H - 1, 'text-anchor': 'middle' }, C.tlOffset(t + origin, origin)));
      // Packet density (the server's overview of the window).
      const ov = this.overview;
      if (ov && ov.packets.length) {
        const n = ov.packets.length;
        const x0 = this.x(ov.fromNs), x1 = this.x(ov.toNs + 1);
        const bw = (x1 - x0) / n;
        const max = Math.max(1, ...ov.packets);
        ov.packets.forEach((v, i) => {
          if (!v || x0 + (i + 1) * bw < LW || x0 + i * bw > W - 8) return;  // A stale overview while zooming.

          const hgt = Math.max(1.5, (v / max) * 26);
          const t = ov.fromNs + ((ov.toNs - ov.fromNs) * i) / n;
          const bx = Math.max(LW, x0 + i * bw);
          svg.append(s('rect', { class: 'pk', x: bx, y: 56 - hgt, width: Math.max(1, Math.min(x0 + (i + 1) * bw, W - 8) - bx - 1), height: hgt, rx: 1 },
            s('title', null, `${C.tlOffset(t, origin)} · 约 ${v} 个 Packet`)));
        });
      } else if (this.header && this.header.live) {
        svg.append(s('text', { x: LW + 6, y: 50 }, '实时事件流不含 Packet；录制后在此显示密度'));
      }
      // Marks.
      let lastLabel = { phase: -1e9, config: -1e9, barrier: -1e9 };
      for (const e of this.visible()) {
        const lane = LANES.find(l => l[0] === laneOf(e));
        if (!lane || lane[0] === 'packet') continue;
        const x = this.x(e.timeNs), y = lane[2];
        const tip = s('title', null, `${C.tlOffset(e.timeNs, origin)} · ${summary(e, this.header)}`);
        let mark;
        if (lane[0] === 'error') mark = s('path', { class: 'err', d: `M${x} ${y - 6}l5 9h-10z` }, tip);
        else if (lane[0] === 'operation') mark = s('path', { class: `op${e.error ? ' bad' : ''}`, d: `M${x} ${y - 5}l5 5-5 5-5-5z` }, tip);
        else if (lane[0] === 'barrier') mark = s('g', null, s('line', { class: 'bar-line', x1: x, x2: x, y1: 28, y2: H - 12 }), s('rect', { class: 'bar', x: x - 3, y: y - 6, width: 6, height: 12, rx: 1 }), tip);
        else if (lane[0] === 'config') mark = s('g', null, s('rect', { class: 'epo', x: x - 1, y: y - 7, width: 3, height: 14, rx: 1 }), tip);
        else if (lane[0] === 'phase') mark = s('g', null, s('rect', { class: `ph${e.error ? ' bad' : ''}`, x: x - 1.5, y: y - 8, width: 3, height: 16, rx: 1 }), tip);
        else mark = s('circle', { class: `ev${e.kind === 'marker' ? ' mk' : ''}${e.error ? ' bad' : ''}`, cx: x, cy: y, r: 3 }, tip);
        svg.append(mark);
        const t = tag(e);
        if (t && lastLabel[lane[0]] !== undefined && x - lastLabel[lane[0]] > 46) {
          svg.append(s('text', { class: lane[0] === 'phase' ? 'ph-t' : 'ep-t', x: x + 4, y: y + 4 }, t));
          lastLabel[lane[0]] = x;
        }
      }
      if (this.sel && this.sel.timeNs >= this.win.t0 && this.sel.timeNs <= this.win.t1) {
        const x = this.x(this.sel.timeNs);
        svg.append(s('line', { class: 'head', x1: x, x2: x, y1: 0, y2: H - 10 }));
      }
    }
    drawStatus() {
      if (!this.header || !this.win) return;
      const hd = this.header;
      const shown = this.visible().length;
      const parts = hd.live
        ? [`实时事件 · ${this.entries.length} 条（浏览器保留最近 1000 条）`]
        : [`${hd.name}${hd.active ? ' · 录制中' : ''}${hd.truncated ? ' · 末段未关闭' : ''}`, `${C.fmtCount(hd.entries)} 条 · ${C.fmtCount(hd.packets)} Packet`,
          `窗口 ${C.fmtNs(this.win.t1 - this.win.t0)}`, `已取 ${this.entries.length} 条（显示 ${shown}）`];
      const more = !this.complete && this.next != null && this.entries.length < MAX_HELD
        ? btn('加载更多', { cls: 'sm', on: () => this.more() }) : null;
      replace(this.status, parts.join(' · '),
        !this.complete && !hd.live ? h('span', null, this.entries.length >= MAX_HELD ? ' · 已达上限，请放大窗口' : ` · 窗口内还有更多（已扫描 ${C.fmtCount(this.scanned)}）`) : null,
        more);
    }
    drawList() {
      const items = this.visible();
      const pg = C.page(items, this.listPage, 100);
      const origin = this.header && !this.header.live ? this.header.minTimeNs : (this.bounds ? this.bounds.t0 : 0);
      if (!items.length) { replace(this.list, h('p', { class: 'muted empty' }, this.header ? '窗口内没有符合过滤条件的条目。' : '')); return; }
      replace(this.list,
        pg.pages > 1 ? App.pager(pg, items.length, n => { this.listPage = n; this.drawList(); }) : null,
        h('table', { class: 't tlt' }, h('thead', null, h('tr', null, h('th', null, '时间'), h('th', null, '类型'), h('th', null, '摘要'), h('th', { class: 'r' }, '序号'))),
          h('tbody', null, pg.items.map(e => h('tr', {
            class: `click${this.sel && this.sel.sequence === e.sequence ? ' sel' : ''}`, tabindex: '0',
            onclick: () => this.select(e), onkeydown: ev => { if (ev.key === 'Enter') this.select(e); },
          }, h('td', { class: 'mono' }, C.tlOffset(e.timeNs, origin)),
          h('td', null, h('span', { class: `kd k-${e.kind}` }, KIND_ZH[e.kind] || e.kind), e.error && e.kind !== 'error' ? h('span', { class: 'ico-crit' }, ' · 错误') : null),
          h('td', { class: 'wrap' }, summary(e, this.header)), h('td', { class: 'r mono muted' }, String(e.sequence)))))));
    }
    select(e) {
      this.sel = e;
      if (e && this.win && (e.timeNs < this.win.t0 || e.timeNs > this.win.t1)) {
        const span = this.win.t1 - this.win.t0;
        this.win = C.tlClamp({ t0: e.timeNs - span / 2, t1: e.timeNs + span / 2 }, this.bounds);
        this.refetch();
      }
      this.draw(); this.drawList(); this.drawDetail();
    }
    drawDetail() {
      const e = this.sel;
      if (!e) {
        const hd = this.header;
        replace(this.detail, h('h3', null, '录制'), hd && !hd.live ? kv([
          ['名称', h('span', { class: 'mono' }, hd.name)], ['格式', hd.format], ['段 / 块', `${hd.segments} / ${hd.chunks}`],
          ['条目', C.fmtCount(hd.entries)], ['Packet', C.fmtCount(hd.packets)], ['时长', C.fmtNs(hd.maxTimeNs - hd.minTimeNs)],
          ['开始', hd.clockSync ? new Date(C.tlWallMs(hd.clockSync, hd.minTimeNs)).toLocaleString('zh-CN', { hour12: false }) : '—'],
          ['Graph', hd.graphs.map(g => `${g.name} r${g.revision}`).join(', ') || '—'], ['通道', String(hd.channels.length)],
          ['引擎', hd.metadata['fe.engine.version'] || '—'], ['平台', `${hd.metadata['fe.platform'] || ''} ${hd.metadata['fe.arch'] || ''}`],
          ['模式', hd.metadata['fe.policy.mode'] || '—'],
          ['压缩', (hd.codecs || []).filter(c => c.role === 'compression').map(c => `${c.name} v${c.version}`).join(', ') || hd.metadata['fe.policy.compression'] || '—'],
          ['加密', hd.metadata['fe.policy.encryption'] || '—'],
        ]) : h('p', { class: 'muted' }, '点击泳道或列表中的条目查看 Header 与 Metadata。'));
        return;
      }
      const hd = this.header || {};
      const origin = hd.live ? this.bounds.t0 : hd.minTimeNs;
      const wall = C.tlWallMs(hd.clockSync, e.timeNs);
      const rows = [['序号', String(e.sequence)], ['时间', `${C.tlOffset(e.timeNs, origin)}${wall ? ' · ' + new Date(wall).toLocaleTimeString('zh-CN', { hour12: false }) : ''}`],
        ['类型', `${KIND_ZH[e.kind] || e.kind}${e.error ? ' · 错误' : ''}`], ['记录', e.entry || '']];
      if (e.packet) {
        const p = e.packet;
        const ch = (hd.channels || []).find(c => c.id === p.channel);
        rows.push(['通道', ch ? `${ch.id} · ${ch.pointKind} · ${ch.edge || ch.fromNode + '.' + ch.fromPort}` : String(p.channel)],
          ['级别', `${p.level}${p.degraded ? '（已降级）' : ''}`], ['控制', p.control || 'None'], ['Packet ID', String(p.packetId)], ['Run', String(p.runId)],
          ['Stream Key', String(p.streamKey)], ['Frame', String(p.frame)], ['Event Time', String(p.eventTimeNs)], ['Config Epoch', String(p.configEpoch)],
          ['Schema', `${p.schemaId} v${p.schemaVersion}`], ['Payload', `${p.payloadCount} 个 · ${C.fmtBytes(p.payloadBytes)}（不在此显示）`]);
        for (const [k, v] of Object.entries(p.metadata || {})) rows.push([`meta · ${k}`, h('span', { class: 'mono' }, JSON.stringify(v))]);
      }
      if (e.event) {
        const ev = e.event;
        rows.push(['事件', `${ev.kind}${e.log ? '（日志）' : ''}`], ['级别', ev.severity], ['Graph / 节点', `${ev.graph || '—'} / ${ev.node || '—'}`],
          ['Run / Plan Run', `${ev.runId} / ${ev.planRunId}`], ['阶段', ev.phase || '—'], ['Config Epoch', String(ev.configEpoch)],
          ['组件', ev.component || '—'], ['消息', ev.message || '—'], ['错误', ev.error && ev.error.code !== 'Ok' ? `${ev.error.code}: ${ev.error.message}` : '—']);
        if (ev.runState) rows.push(['Run 状态', ev.runState]);
        for (const [k, v] of Object.entries(det(e))) rows.push([k, h('span', { class: 'mono' }, v)]);
        if (ev.config) rows.push(['Config', `Epoch ${ev.config.epoch} · ${ev.config.boundary}`]);
        if (ev.operation) rows.push(['Operation', `${ev.operation.operation} @ ${ev.operation.node} · ${ev.operation.state}`]);
        if (ev.runEvent) rows.push(['Run 事件', `${ev.runEvent.kind} ${ev.runEvent.phase || ''} ${ev.runEvent.state}`]);
      }
      if (e.loss) rows.push(['丢失', `${e.loss.count} 条 · ${e.loss.reason} · 通道 ${e.loss.channel}`]);
      if (e.trigger) rows.push(['触发原因', e.trigger.reason], ['窗口', `${C.tlOffset(e.trigger.windowFromNs, origin)} … ${C.tlOffset(e.trigger.windowToNs, origin)}`]);
      if (e.artifact) rows.push(['Artifact', `${e.artifact.name} · ${e.artifact.type}`], ['大小', C.fmtBytes(e.artifact.size)], ['生产者', `${e.artifact.producer} · ${e.artifact.phase}`]);
      if (e.levelChange) rows.push(['新级别', e.levelChange.level], ['原因', e.levelChange.reason]);
      replace(this.detail, h('div', { class: 'h' }, h('h3', null, '条目详情'), h('span', { class: 'grow' }),
        btn('', { icon: 'x', cls: 'sm icon ghost', title: '取消选择', on: () => this.select(null) })), kv(rows));
    }

    /* ---------- interaction ---------- */

    bind() {
      const svg = this.svg;
      let drag = null;
      svg.addEventListener('wheel', ev => {
        if (!this.win) return;
        ev.preventDefault();
        const r = svg.getBoundingClientRect();
        const at = (ev.clientX - r.left - LW) / Math.max(1, r.width - LW - 8);
        this.win = C.tlZoom(this.win, Math.exp(ev.deltaY * 0.0015), at, this.bounds, MIN_SPAN);
        this.refetch();
      }, { passive: false });
      svg.addEventListener('pointerdown', ev => {
        if (ev.button !== 0 || !this.win) return;
        drag = { x: ev.clientX, win: this.win, moved: false };
        try { svg.setPointerCapture(ev.pointerId); } catch (_) { /* synthetic event */ }
      });
      svg.addEventListener('pointermove', ev => {
        if (!drag) return;
        const r = svg.getBoundingClientRect();
        const dx = ev.clientX - drag.x;
        if (Math.abs(dx) < 3 && !drag.moved) return;
        drag.moved = true;
        this.win = C.tlPan(drag.win, -dx / Math.max(1, r.width - LW - 8), this.bounds);
        this.draw();
      });
      const end = ev => {
        if (!drag) return;
        const d = drag;
        drag = null;
        if (d.moved) { this.refetch(); return; }
        // A click: the nearest entry of the lane under the pointer.
        const r = svg.getBoundingClientRect();
        const px = ev.clientX - r.left, py = (ev.clientY - r.top) * (H / Math.max(1, r.height));
        if (px < LW) return;
        const t = this.win.t0 + ((px - LW) / Math.max(1, r.width - LW - 8)) * (this.win.t1 - this.win.t0);
        const lane = LANES.reduce((a, l) => (Math.abs(l[2] - py) < Math.abs(a[2] - py) ? l : a));
        const tol = (8 / Math.max(1, r.width - LW - 8)) * (this.win.t1 - this.win.t0);
        const hit = C.tlNearest(this.entries, t, tol, e => C.tlWanted(e, this.kinds) && laneOf(e) === lane[0]);
        if (hit) this.select(hit);
        else if (lane[0] === 'packet' && !this.kinds.has('packet')) toast('Packet 泳道显示密度；打开“Packet”过滤后可逐条选择', 'warn');
      };
      svg.addEventListener('pointerup', end);
      svg.addEventListener('pointercancel', () => { drag = null; });
    }
  }

  App.Timeline = { Timeline, LIVE, summary, current: null };

  /* ---------- recordings view ---------- */

  App.views.recordings = async function (el) {
    const listHost = h('div');
    const tlHost = h('div', { class: 'panel' });
    replace(el, h('div', { class: 'page' },
      h('div', { class: 'phead' }, h('div', null, h('h1', null, '录制'),
        h('div', { class: 'meta' }, h('span', null, '每份录制保存 Graph / Run Plan Revision、节点版本、Config Epoch、Schema、时钟映射与平台信息'))),
      h('div', { class: 'actions' }, btn('在图上配置录制', { icon: 'rec', on: () => App.go('graph', '', { mode: 'record' }) }))),
      h('div', { class: 'sect first' }, h('header', null, h('h2', null, '录制列表')), listHost),
      h('div', { class: 'sect' }, h('header', null, h('h2', null, '时间线'), h('span', { class: 'muted' }, 'Packet · 错误 · Barrier · Config Epoch · 阶段切换 · Operation')), tlHost)));
    let tl = null;
    const open = name => { if (tl) tl.dispose(); tl = new Timeline(tlHost, { source: name }); };
    let shown = null;  // C.recordingKey of S.recording when the list was drawn.
    const drawList = async () => {
      shown = C.recordingKey(S.recording);
      let names = [];
      try { names = await call('recordings.list', {}, '读取录制列表'); } catch (_) { return; }
      const rec = S.recording;
      // Just started: its writer may not have created the directory yet.
      if (rec && rec.active && rec.name && !names.some(n => n.name === rec.name)) names = [{ name: rec.name, active: true, segments: 0, bytes: 0 }, ...names];
      replace(listHost, names.length ? h('table', { class: 't' },
        h('thead', null, h('tr', null, h('th', null, '名称'), h('th', null, '状态'), h('th', { class: 'r' }, '段'), h('th', { class: 'r' }, '大小'), h('th', { class: 'r' }, ''))),
        h('tbody', null, names.map(n => h('tr', null, h('td', { class: 'mono' }, n.name),
          h('td', null, n.active ? h('span', { class: 'pill st-crit' }, h('i', { class: 'dot' }), '录制中') : rec && rec.name === n.name ? '最近一次' : '—'),
          h('td', { class: 'r mono' }, String(n.segments)), h('td', { class: 'r mono' }, C.fmtBytes(n.bytes)),
          h('td', { class: 'r' }, btn('时间线', { cls: 'sm', icon: 'tl', on: () => open(n.name) }))))))
        : App.empty('还没有录制。'));
    };
    await drawList();
    open(S.query.name || '');
    App.onLive = () => {
      // A recording started or stopped (recording.status after its event): its row changes.
      if (C.recordingKey(S.recording) !== shown) drawList();
      if (tl) tl.liveTick();
    };
    App.onLeave = () => { if (tl) tl.dispose(); };
  };
})(window);
