/* FlowEngine Web Studio: debugger (FR-WEB-062, FR-DEBUG-002..007). The graph editor's debug
   mode: a debug session on a deployment or a Run Plan run (debug.open / debug.status), the
   breakpoints (marks on the canvas, a form for every kind and conditions), the stops (held
   node and edge highlighted on the canvas), continue and step, inspection of what a stop
   holds with a Payload Viewer in the drawer, packet intervention and repro bundles
   (docs/control-api.md "Debugging"). What the controls allow comes from the server: the
   caller's permissions (session), `intrusive` of the session (false in safe mode) and the
   errors of debug.open (--no-debug). Breakpoints, steps and interventions change live
   behaviour: they ask for confirmation, and a tainted run is marked wherever it is shown. */
'use strict';

(function (root) {
  const { h, replace, icon, toast, select, confirmDialog, kv } = root.FEDom;
  const C = root.FECore;
  const App = root.FEApp;
  const { S, btn, call, can, empty } = App;

  const POINT_ZH = { BeforeActivation: '激活前', AfterActivation: '激活后', EdgePush: 'Packet 推入边', PacketEmitted: '节点输出 Packet', PhaseStart: '阶段开始前' };
  const KIND_ZH = { BeforeActivation: '节点前', AfterActivation: '节点后', Edge: 'Edge', PacketId: 'Packet ID', Phase: '阶段' };
  const STEPS = [['Packet', '单 Packet'], ['Bundle', '单 MatchBundle'], ['Activation', '单次激活'], ['Phase', '单阶段']];
  const PHASES = ['Prepare', 'Main', 'Finalize', 'Cleanup'];
  const WORDS = [['', '十六进制'], ['u8', 'u8'], ['i16', 'i16 LE'], ['u16', 'u16 LE'], ['i32', 'i32 LE'], ['u32', 'u32 LE'], ['f32', 'f32 LE'], ['f64', 'f64 LE']];

  const targetArgs = t => (t.deployment ? { deployment: t.deployment } : { run: t.run });
  const targetKey = t => (t ? (t.deployment ? `dep:${t.deployment}` : `run:${t.run}`) : '');
  const targetName = t => (t.deployment ? `部署 #${t.deployment}` : `Run #${t.run}`);
  // Targets whose intrusive-debugging notice was confirmed while the page lives.
  const acked = new Set();
  // Run stops the debugger has shown: the canvas follows a stop to its graph only the first
  // time, so going to another graph by hand is not undone by the next poll. Keyed with the
  // stop's time: a session opened again on the Run numbers its stops from 1 again.
  const seen = new Set();
  const seenKey = (t, st) => `${t.run}:${st.id}:${st.timeNs}`;
  // Targets are IDs of the selected engine.
  App.resets.push(() => { acked.clear(); seen.clear(); });

  // Whether the target's current run is debug-tainted (session, deployment progress or Run).
  function tainted(t, session) {
    if (session && session.tainted) return true;
    if (!t) return false;
    if (t.deployment) {
      const d = S.deployments.get(t.deployment);
      return !!(d && d.progress && d.progress.debugTainted);
    }
    const r = S.runs.get(t.run);
    return !!(r && r.debugTainted);
  }
  // The persistent mark of a tainted run (FR-DEBUG-005/006).
  const taintPill = () => h('span', { class: 'pill st-warn taint', title: '断点命中、单步或 Packet 修改改变了这次运行的实时行为；其输出不可作为正式结果。下一次运行清除标记。' },
    h('i', { class: 'dot' }), '调试污染');
  App.debugTainted = tainted;
  App.taintPill = taintPill;

  // What a poll redraws for: not the breakpoints' hit counts, which grow with every push into a
  // held node's edges (a redraw would collapse what the user expanded every 2 s).
  const shape = (s, error, dirty) => JSON.stringify([error, dirty, s && [s.open, s.intrusive, s.tainted,
    s.breakpoints.map(b => [b.id, b.kind, b.node, b.edge, b.packetId, b.phase, b.condition]), s.stops.map(x => [x.id, x.point, x.node, x.edge])]]);
  const headerText = v => `#${v.packetId} · frame ${v.frame} · stream ${v.streamKey}`;

  // ctx: name (graph), doc(), canvas, sel(), select(sel), redraw(), drawer(tab), revision(),
  // stop (a stop to select first, from the route).
  class Debugger {
    constructor(ctx) {
      this.ctx = ctx;
      this.t = null;
      this.session = null;
      this.error = '';       // debug.status failure (server message)
      this.openError = '';   // debug.open failure, e.g. --no-debug (server message)
      this.stopId = ctx.stop || 0;  // the selected stop
      this.centerOn = ctx.stop || 0;  // a stop to center once it is listed
      this.insp = null;      // the last debug.inspect result
      this.inspOf = '';      // 'stop:<id>' or 'node:<id>'
      this.opts = { maxBytes: 256, sample: false, maxPackets: 16 };
      this.form = { kind: 'BeforeActivation', node: '', edge: '', packetId: '', phase: '', condition: '' };
      this.act = '';         // the open intervention form: 'inject', 'replace', 'repro'
      this.inject = { edge: '', packetId: '', streamKey: '', frame: '', eventTimeNs: '', metadata: '', payloads: [''] };
      this.replace = { metadata: '', payloads: [] };
      this.repro = { recording: '', packetId: '', sequence: '', node: '', directory: '', history: '', lookahead: '', allowPartialPackets: false, result: null };
      this.recordings = null;
      this.payload = null;   // {title, p}: the payload in the viewer
      this.view = { page: 0, words: '' };
      this.seq = 0;          // the last Debug event looked at
      this.timer = 0;
      this.gone = false;
    }

    setTarget(t) {
      if (targetKey(t) === targetKey(this.t)) return;
      if (this.t) { this.stopId = 0; this.centerOn = 0; }  // The route's stop is of the first target.
      this.t = t;
      this.session = null; this.error = ''; this.openError = ''; this.insp = null; this.inspOf = ''; this.act = ''; this.payload = null;
      this.refresh();
    }
    dispose() { this.gone = true; clearTimeout(this.timer); }
    stop() {
      return this.session && this.session.open ? C.pickStop(this.session.stops, this.stopId, this.ctx.name) : null;
    }
    gate() {
      const caps = S.info && S.info.capabilities;
      return C.debugGate({ unbuilt: !!caps && caps.debugger === false, canDebug: can('debug'), session: this.session, stop: this.stop(), run: !!(this.t && this.t.run) });
    }
    marks() { this.ctx.canvas.setDebug(C.debugMarks(this.session, this.ctx.name)); }

    // debug.status (permission read, not audited); polled every 2 s while a session is open,
    // and after every Debug event (liveTick). A poll redraws only what changed.
    async refresh(poll) {
      clearTimeout(this.timer);
      const t = this.t;
      if (this.gone) return;
      if (!t) { this.session = null; this.marks(); this.ctx.redraw(); return; }
      const before = shape(this.session, this.error, tainted(t, this.session));
      try {
        const s = await call('debug.status', targetArgs(t), null);
        if (this.gone || targetKey(t) !== targetKey(this.t)) return;
        this.session = s;
        this.error = '';
      } catch (e) {
        if (this.gone || targetKey(t) !== targetKey(this.t)) return;
        this.session = null;
        this.error = e.status === 404 ? `${targetName(t)} 已不存在` : `${e.code}: ${e.message}`;
      }
      const st = this.stop();
      this.stopId = st ? st.id : 0;
      // A new Run stop in another phase's graph (and none on this canvas): show that graph.
      // The new view selects the stop; this one is left.
      if (st && t.run && !seen.has(seenKey(t, st))) {
        seen.add(seenKey(t, st));
        if (C.stopGraph(st, this.ctx.name, true) && await this.follow(st)) return;
      }
      this.marks();
      if (st && st.id === this.centerOn && st.node && !C.stopGraph(st, this.ctx.name, !!t.run)) { this.centerOn = 0; this.ctx.canvas.center(st.node); }
      // A new stop is inspected once (debug.inspect is audited: never polled).
      if (st && this.inspOf !== `stop:${st.id}` && can('debug')) await this.inspect(null, true);
      else if (!st && this.inspOf.startsWith('stop:')) { this.insp = null; this.inspOf = ''; }
      if (!poll || before !== shape(this.session, this.error, tainted(t, this.session))) this.ctx.redraw(poll);
      if (this.session && this.session.open && !this.gone) this.timer = setTimeout(() => this.refresh(true), 2000);
    }
    // Opens the graph of a Run stop in debug mode (read-only from the plan when it is inline in
    // it, as the run view's 调试 does). False when the Run or its plan cannot be read.
    async follow(st) {
      const t = this.t;
      try {
        const run = S.runs.get(t.run) || await call('runs.get', { id: t.run }, null);
        const plan = (await call('documents.get', { kind: 'runplan', name: run.plan, revision: run.planRevision }, null)).document;
        if (this.gone || targetKey(t) !== targetKey(this.t)) return true;
        toast(`停止点 #${st.id} 在 Graph ${st.graph}（阶段 ${st.phase || '—'}）：画布切换到该 Graph`);
        App.go('graph', st.graph, C.runGraphQuery(plan, run, st.graph, st.id));
        return true;
      } catch (e) {
        toast(`无法打开停止点 #${st.id} 所在的 Graph ${st.graph} — ${e.message}`, 'warn');
        return false;
      }
    }
    liveTick() {
      let fresh = false;
      for (const e of S.events) if (e.kind === 'Debug' && e.sequence > this.seq) { this.seq = e.sequence; fresh = true; }
      if (fresh) this.refresh(true);
    }

    async open() {
      try {
        this.session = await call('debug.open', targetArgs(this.t), null);
        this.openError = '';
        if (!this.session.intrusive) toast('服务处于生产安全模式：会话只读', 'warn');
      } catch (e) {
        this.openError = `${e.code}: ${e.message}`;
        App.report(e, '打开调试会话');
      }
      await this.refresh();
    }
    async close() {
      await call('debug.close', targetArgs(this.t), '关闭调试会话');
      toast('调试会话已关闭：断点已移除，停住的节点已恢复');
      this.insp = null; this.inspOf = '';
      await this.refresh();
    }
    // The once-per-target notice before the first breakpoint or step (they taint the run).
    async ack() {
      const key = targetKey(this.t);
      if (acked.has(key)) return true;
      const ok = await confirmDialog({
        title: `在${targetName(this.t)}上进行侵入式调试`, ok: '我已了解，继续',
        warn: '断点命中或单步会把这次运行标记为调试污染（debug-tainted），其输出不可作为正式结果。',
        lines: ['被停住的节点不再接收输入，它的上游边按队列策略背压（Block）或丢弃；其他节点继续运行。',
          '标记写入事件流与正在进行的录制，下一次运行才清除。每个调试动作都记入审计日志。'],
      });
      if (ok) acked.add(key);
      return ok;
    }
    async addBreak(form) {
      const args = C.breakArgs(form);
      if (args.error) { toast(args.error, 'warn'); return; }
      if (!(await this.ack())) return;
      const r = await call('debug.break', Object.assign(targetArgs(this.t), args), '添加断点');
      this.form.touched = false;  // The canvas selection fills the form again.
      toast(`已添加断点 ${r.id}（${KIND_ZH[args.kind]}）`);
      await this.refresh();
    }
    // A click on a canvas mark ("node:<id>" / "edge:<key>").
    breakMark(key) {
      const isNode = key.startsWith('node:');
      const id = key.slice(key.indexOf(':') + 1);
      const marks = C.debugMarks(this.session, this.ctx.name);
      if ((isNode ? marks.nodes : marks.edges).has(id)) { this.ctx.select({ kind: isNode ? 'node' : 'edge', id }); return; }
      const why = this.t ? this.gate().breakpoint : '先选择调试目标';
      if (why) { toast(why, 'warn'); return; }
      this.addBreak(isNode ? { kind: 'BeforeActivation', node: id } : { kind: 'Edge', edge: id }).catch(() => {});
    }
    async unbreak(id) {
      await call('debug.unbreak', Object.assign(targetArgs(this.t), { id }), '移除断点');
      await this.refresh();
    }
    async resume(all) {
      const st = this.stop();
      if (!st) return;  // Resumed meanwhile (another client, a step).
      const args = targetArgs(this.t);
      if (!all) args.stop = st.id;  // Explicit: without it, debug.resume resumes every stop.
      await call('debug.resume', args, '继续');
      await this.refresh();
    }
    async step(kind) {
      if (!(await this.ack())) return;
      const st = this.stop();
      if (!st) return;
      await call('debug.step', Object.assign(targetArgs(this.t), { kind, stop: st.id }), '单步');
      await this.refresh();
    }
    // debug.inspect of the selected stop, or of `node` (read-only, also in safe mode).
    async inspect(node, quiet) {
      const st = this.stop();
      const args = Object.assign(targetArgs(this.t), { maxPackets: this.opts.maxPackets, maxBytes: this.opts.maxBytes, sample: this.opts.sample });
      if (node) args.node = node; else args.stop = st.id;
      const of = node ? `node:${node}` : `stop:${st.id}`;
      this.inspOf = of;
      try {
        const r = await call('debug.inspect', args, quiet ? null : '检查');
        if (this.inspOf === of) {
          this.insp = r;
          // The viewer showed bytes of the previous inspection: never leave them looking current.
          if (this.payload) { this.payload = null; this.ctx.drawer(); }
        }
      } catch (e) {
        if (this.inspOf === of) this.insp = { error: `${e.code}: ${e.message}` };
        if (!quiet) throw e;
      }
      if (!quiet) this.ctx.redraw();
    }
    // Packet intervention, after a confirmation naming the taint (FR-DEBUG-005).
    async intervene(kind, packet) {
      const st = this.stop();
      if (!st) return;
      const what = { inject: '注入 Packet', replace: '替换 Packet', drop: '丢弃 Packet', duplicate: '复制 Packet' }[kind];
      const detail = {
        inject: `向边 ${this.inject.edge} 追加一个 Packet，节点 ${st.node} 会像上游推入的一样接收它。`,
        replace: `边 ${st.edge} 中被停住的 Packet 保留 Header，Metadata 与 Payload 全部换成表单中的内容。`,
        drop: `从边 ${st.edge} 移除被停住的 Packet（计入该边的丢弃数）；节点保持停住。`,
        duplicate: `在边 ${st.edge} 中被停住的 Packet 后面排入一个副本（同一 Header，共享 Payload）。`,
      }[kind];
      const ok = await confirmDialog({
        title: `${what} · ${targetName(this.t)}`, ok: what, danger: true,
        warn: '这会修改运行中的数据：这次运行标记为调试污染（debug-tainted），其输出不可作为正式结果。',
        lines: [detail, '操作记入审计日志；正在进行的录制写入一条 Intervention 记录。'],
      });
      if (!ok) return;
      const args = Object.assign(targetArgs(this.t), { stop: st.id });
      if (kind === 'inject') args.edge = this.inject.edge;
      if (packet) args.packet = packet;
      await call(`debug.${kind}`, args, what);
      toast(`${what}：已完成`);
      this.act = '';
      await this.inspect(null, true);
      await this.refresh();
    }

    /* ---------- the inspector panel ---------- */

    panel() {
      const t = this.t;
      const s = this.session;
      const open = !!(s && s.open);
      const dirty = tainted(t, s);
      const head = h('header', null, h('div', { class: 'lbl' }, '调试器'),
        h('div', { class: 'dbg-h' }, h('h2', null, t ? targetName(t) : '未选择目标'), h('span', { class: 'grow' }),
          open ? h('span', { class: `chip${s.intrusive ? '' : ' x'}` }, s.intrusive ? '侵入式会话' : '只读会话') : null, dirty ? taintPill() : null));
      const body = h('div', { class: 'ibody' });
      if (!t) {
        body.append(h('p', { class: 'muted' }, '在顶栏选择一个此 Graph 的部署或进行中的 Run Plan 运行。断点作用于该部署（或 Run）此后的每次运行，直到会话关闭。'));
        return [head, body];
      }
      if (dirty) {
        body.append(h('div', { class: 'banner taint dbg-banner', role: 'status' }, icon('warn'),
          h('span', null, h('b', null, '运行已进入调试污染状态'), '：断点命中、单步或 Packet 修改改变了实时行为，这次运行的输出不可作为正式结果。')));
      } else if (open && s.intrusive) {
        body.append(h('div', { class: 'banner warn dbg-banner', role: 'status' }, icon('warn'),
          h('span', null, '断点和单步会改变实时行为：被停住节点的上游按队列策略背压或丢弃；第一次命中或单步即标记调试污染。')));
      } else if (open) {
        body.append(h('div', { class: 'banner warn dbg-banner', role: 'status' }, icon('lock'),
          h('span', null, '服务处于生产安全模式（--safe-mode）：断点、单步与 Packet 修改被禁用，只能只读检查节点。')));
      }
      body.append(this.sessionBlock());
      if (open) body.append(this.stopsBlock(), this.breakBlock(), ...this.inspectBlock());
      return [head, body];
    }

    sessionBlock() {
      const s = this.session;
      const open = !!(s && s.open);
      const d = this.t.deployment ? S.deployments.get(this.t.deployment) : null;
      const rev = this.ctx.revision();
      return h('div', { class: 'blk' },
        d && rev !== d.graphRevision ? h('p', { class: 'warnline' }, h('span', { class: 'ico-warn' }, icon('warn')),
          h('span', null, `部署运行 r${d.graphRevision}，画布显示 ${rev ? `r${rev}` : '草稿'}：节点与边可能不一致。`,
            h('a', { href: `#/graph/${encodeURIComponent(this.ctx.name)}?mode=debug&dep=${d.id}&rev=${d.graphRevision}` }, `打开 r${d.graphRevision}`))) : null,
        [this.error, open ? '' : this.openError].filter(Boolean).map(m => h('p', { class: 'warnline' }, h('span', { class: 'ico-crit' }, icon('crit')), h('span', null, m))),
        h('div', { class: 'inline' },
          open ? btn('关闭会话', { icon: 'x', perm: 'debug', title: '移除全部断点并恢复所有停住的节点', on: () => this.close() })
            : btn('打开调试会话', { cls: 'primary', icon: 'bug', perm: 'debug', on: () => this.open() }),
          open ? h('span', { class: 'muted' }, `${s.breakpoints.length} 个断点 · ${s.stops.length} 个停止点`) : null),
        open ? null : h('p', { class: 'muted note' }, '打开会话本身不改变运行；服务以 --safe-mode 启动时会话只读，以 --no-debug 启动时无法打开。'));
    }

    stopsBlock() {
      const s = this.session;
      const st = this.stop();
      const g = this.gate();
      const rows = s.stops.map(x => h('div', { class: `dbg-stop${st && x.id === st.id ? ' sel' : ''}`, onclick: () => {
        this.stopId = x.id;
        if (C.stopGraph(x, this.ctx.name, !!this.t.run)) { this.follow(x); return; }
        if (x.node) this.ctx.canvas.center(x.node);
        this.inspect(null, true).then(() => this.ctx.redraw());
      } },
        h('span', { class: 'dot warn' }), h('span', { class: 'mono' }, `#${x.id}`),
        h('span', null, POINT_ZH[x.point] || x.point),
        h('span', { class: 'mono' }, x.node || x.phase || ''),
        x.graph && x.graph !== this.ctx.name ? h('span', { class: 'chip', title: '另一个阶段的 Graph：点击切换画布' }, `Graph ${x.graph}`) : null,
        x.packet ? h('span', { class: 'muted mono' }, `#${x.packet.packetId}`) : null,
        x.step ? h('span', { class: 'chip' }, `单步 ${x.step}`) : x.breakpoint ? h('span', { class: 'muted' }, `断点 ${x.breakpoint}`) : null));
      const stepBtn = ([k, label]) => btn(label, { cls: 'sm', icon: k === 'Packet' ? 'stepf' : null, perm: 'debug', disabled: !!g.step[k], title: g.step[k] || null, on: () => this.step(k) });
      return h('div', { class: 'blk sub' },
        h('div', { class: 'h' }, h('h3', null, '停止点'), h('span', { class: 'grow' }), h('span', { class: 'cnt' }, String(s.stops.length))),
        rows.length ? rows : h('p', { class: 'muted' }, '运行中：还没有停住的节点。命中断点后在这里出现，画布上高亮被停住的节点和边。'),
        st && st.edge ? h('p', { class: 'muted mono note' }, `边 ${st.edge}`) : null,
        h('div', { class: 'inline wrap' },
          btn('继续', { cls: 'sm primary', icon: 'play', perm: 'debug', disabled: !!g.resume, title: g.resume || '恢复所选停止点', on: () => this.resume(false) }),
          btn('全部继续', { cls: 'sm', perm: 'debug', disabled: !!g.resume, title: g.resume || '恢复每个停止点', on: () => this.resume(true) })),
        h('div', { class: 'inline wrap' }, STEPS.map(stepBtn)));
    }

    breakBlock() {
      const s = this.session;
      const g = this.gate();
      const f = this.form;
      const sel = this.ctx.sel();
      const doc = this.ctx.doc();
      const isRun = !!this.t.run;
      // The selected node or edge narrows the list and fills the form.
      const here = sel && (sel.kind === 'node' || sel.kind === 'edge') ? s.breakpoints.filter(b => (sel.kind === 'node' ? b.node : b.edge) === sel.id) : null;
      const list = (here || s.breakpoints).map(b => h('div', { class: 'dbg-bp' },
        h('span', { class: 'dot crit' }),
        h('span', { class: 'mono' }, `${b.id}`),
        h('span', null, KIND_ZH[b.kind] || b.kind),
        h('span', { class: 'mono wrap' }, [b.node, b.edge, b.packetId ? `packet ${b.packetId}` : '', b.phase || ''].filter(Boolean).join(' · ')),
        b.condition ? h('span', { class: 'mono muted wrap' }, `if ${b.condition}`) : null,
        h('span', { class: 'grow' }), h('span', { class: 'muted' }, `命中 ${b.hits}`),
        btn('', { cls: 'sm icon ghost', icon: 'x', title: '移除断点', perm: 'debug', disabled: !!g.breakpoint, on: () => this.unbreak(b.id) })));
      if (sel && sel.kind === 'node' && f.node !== sel.id && !f.touched) f.node = sel.id;
      if (sel && sel.kind === 'edge' && f.edge !== sel.id && !f.touched) { f.edge = sel.id; if (f.kind === 'BeforeActivation' || f.kind === 'AfterActivation') f.kind = 'Edge'; }
      const upd = (k, rerender) => e => { f[k] = e.target.type === 'checkbox' ? e.target.checked : e.target.value; f.touched = true; if (rerender) this.ctx.redraw(); };
      const kinds = C.BREAK_KINDS.filter(k => k !== 'Phase' || isRun).map(k => [k, KIND_ZH[k]]);
      const nodes = [['', '（任意）'], ...doc.nodes.map(n => [n.id, n.id])];
      const edges = [['', '（任意）'], ...doc.edges.map(e => [C.edgeKey(e), C.edgeKey(e)])];
      const needNode = f.kind === 'BeforeActivation' || f.kind === 'AfterActivation';
      const form = h('div', { class: 'fields dbg-form' },
        h('label', { class: 'field' }, h('span', { class: 'lbl' }, '类型'), select(kinds, f.kind, { onchange: upd('kind', true), 'aria-label': '断点类型' })),
        needNode || f.kind === 'PacketId' ? h('label', { class: 'field' }, h('span', { class: 'lbl' }, '节点'), select(needNode ? nodes.slice(1) : nodes, f.node, { onchange: upd('node'), 'aria-label': '断点节点' })) : null,
        f.kind === 'Edge' || f.kind === 'PacketId' ? h('label', { class: 'field full' }, h('span', { class: 'lbl' }, '边'), select(f.kind === 'Edge' ? edges.slice(1) : edges, f.edge, { onchange: upd('edge'), 'aria-label': '断点边' })) : null,
        f.kind === 'PacketId' ? h('label', { class: 'field' }, h('span', { class: 'lbl' }, 'Packet ID'), h('input', { class: 'inp num', inputmode: 'numeric', value: f.packetId, oninput: upd('packetId'), 'aria-label': 'Packet ID' })) : null,
        f.kind === 'PacketId' ? h('p', { class: 'muted note full' }, 'Packet ID 由产生 Packet 的节点设置（Header packet_id，0 表示未设置），引擎不分配；参考 Source（如 fe.ref.counter_source）产生的 Packet ID 都是 0。要停在某一帧，用 Edge 断点加条件 frame == N。') : null,
        f.kind === 'Phase' ? h('label', { class: 'field' }, h('span', { class: 'lbl' }, '阶段'), select([['', '（任意）'], ...PHASES], f.phase, { onchange: upd('phase'), 'aria-label': '阶段' })) : null,
        f.kind !== 'Phase' ? h('label', { class: 'field full' }, h('span', { class: 'lbl' }, '条件（可选）'),
          h('input', { class: 'inp mono', value: f.condition, placeholder: 'frame >= 100 && meta.label == "left"', oninput: upd('condition'), 'aria-label': '断点条件', spellcheck: 'false' })) : null);
      if (needNode && !f.node && doc.nodes.length) f.node = doc.nodes[0].id;
      if (f.kind === 'Edge' && !f.edge && doc.edges.length) f.edge = C.edgeKey(doc.edges[0]);
      return h('div', { class: 'blk sub' },
        h('div', { class: 'h' }, h('h3', null, here ? `断点 · ${sel.id}` : '断点'), h('span', { class: 'grow' }), h('span', { class: 'cnt' }, String(s.breakpoints.length))),
        list.length ? list : h('p', { class: 'muted' }, '点击画布上节点左侧或边中点的圆点添加节点前 / Edge 断点；节点后、条件、Packet ID 与阶段断点用下面的表单。'),
        form,
        h('div', { class: 'inline' }, btn('添加断点', { cls: 'sm', icon: 'plus', perm: 'debug', disabled: !!g.breakpoint, title: g.breakpoint || null, on: () => this.addBreak(f) })),
        h('p', { class: 'muted note' }, '条件字段：packet_id、stream_key、frame、event_time_ns、schema_id、payload_bytes、meta.<key> 等；运算 == != < <= > >= && || !（docs/debugging.md）。'));
    }

    inspectBlock() {
      const st = this.stop();
      const g = this.gate();
      const sel = this.ctx.sel();
      const r = this.insp;
      const o = this.opts;
      const opt = h('div', { class: 'inline wrap' },
        select([64, 256, 1024, 4096].map(n => [n, `每个 Payload ${n} B`]), o.maxBytes, { 'aria-label': '每个 Payload 预览字节数', onchange: e => { o.maxBytes = Number(e.target.value); } }),
        h('label', { class: 'chk' }, h('input', { type: 'checkbox', checked: o.sample, onchange: e => { o.sample = e.target.checked; } }), '均匀采样'),
        st ? btn('检查停止点', { cls: 'sm', perm: 'debug', on: () => this.inspect(null) }) : null,
        sel && sel.kind === 'node' ? btn(`只读检查 ${sel.id}`, { cls: 'sm', perm: 'debug', title: '不暂停节点；安全模式下同样可用', on: () => this.inspect(sel.id) }) : null);
      const parts = [h('div', { class: 'h' }, h('h3', null, '数据检查'), h('span', { class: 'grow' }), r && !r.error ? h('span', { class: 'muted mono' }, this.inspOf.replace(':', ' ')) : null), opt];
      if (!r) parts.push(h('p', { class: 'muted' }, st ? '选择停止点后自动检查一次；更改预览选项后点“检查停止点”。' : '没有停止点时可只读检查画布上选中的节点（Input Group 候选与输入边）。'));
      else if (r.error) parts.push(h('p', { class: 'warnline' }, h('span', { class: 'ico-crit' }, icon('crit')), h('span', null, r.error)));
      else parts.push(...this.inspection(r));
      const blocks = [h('div', { class: 'blk sub' }, parts)];
      if (st) blocks.push(this.interveneBlock(st, g));
      blocks.push(this.reproBlock(st));
      return blocks;
    }

    inspection(r) {
      const out = [];
      if (r.stop) {
        out.push(kv([['停止点', `#${r.stop.id} · ${POINT_ZH[r.stop.point] || r.stop.point}`], ['节点', h('span', { class: 'mono' }, r.stop.node || '—')],
          r.stop.edge ? ['边', h('span', { class: 'mono' }, r.stop.edge)] : null, r.stop.phase ? ['阶段', r.stop.phase] : null,
          ['Run', String(r.stop.runId)], ['时间', App.fmtTime(r.stop.timeNs)]]));
      }
      if (r.packet) out.push(this.packetView(r.packet, r.stop && r.stop.point === 'EdgePush' ? '边中被停住的 Packet' : '输出的 Packet', true));
      if (r.bundle && r.bundle.length) {
        out.push(h('div', { class: 'lbl' }, `MatchBundle · ${r.bundleGroup || '—'} · ${r.bundleReason || ''}${r.bundleKey ? ` · key ${r.bundleKey}` : ''}`));
        r.bundle.forEach((port, i) => port.forEach((v, j) => out.push(this.packetView(v, `输入 ${i}${port.length > 1 ? `.${j}` : ''}`, i === 0 && j === 0 && !r.packet))));
      }
      if (r.outputs && r.outputs.length) {
        out.push(h('div', { class: 'lbl' }, `激活输出（前 ${r.outputs.length} 个）`));
        r.outputs.forEach((v, i) => out.push(this.packetView(v, `输出 ${i}`, false)));
      }
      if (r.candidates && r.candidates.length) {
        out.push(h('div', { class: 'lbl' }, 'Matcher 候选（Input Group 缓存）'));
        for (const c of r.candidates) out.push(this.packetView(c.packet, `${c.group}.${c.port}${c.used ? ' · 已用' : ''}`, false));
      }
      if (r.inputs && r.inputs.length) {
        out.push(h('div', { class: 'lbl' }, '输入边'));
        for (const e of r.inputs) {
          out.push(h('div', { class: 'dbg-edge' }, h('span', { class: 'mono wrap' }, e.edge), h('span', { class: 'grow' }),
            h('span', { class: 'muted mono' }, `深度 ${e.depth} · ${C.fmtBytes(e.bytes)}${e.staged ? ` · staged ${e.staged}` : ''}`)));
          e.head.forEach((v, i) => out.push(this.packetView(v, `队首 ${i}`, false)));
        }
      }
      if (r.truncated) out.push(h('p', { class: 'muted note' }, `另有 ${r.truncated} 个 Packet 未列出（每类最多 ${this.opts.maxPackets} 个）。`));
      if (out.length <= (r.stop ? 1 : 0)) out.push(h('p', { class: 'muted' }, '没有可显示的 Packet。'));
      return out;
    }

    // A packet: header, metadata and its payloads (opened in the drawer's viewer).
    packetView(v, title, open) {
      const meta = Object.entries(v.metadata || {});
      return h('details', { class: 'dbg-pkt', open: open || null },
        h('summary', null, h('span', null, title), h('span', { class: 'mono muted' }, ` ${headerText(v)}${v.control && v.control !== 'None' ? ` · ${v.control}` : ''} · ${v.payloads.length} Payload · ${C.fmtBytes(v.payloadBytes)}`)),
        kv([['Packet ID', h('span', { class: 'mono' }, String(v.packetId))], ['Stream key', String(v.streamKey)], ['Frame', String(v.frame)],
          ['Event time', `${v.eventTimeNs} ns`], ['Config Epoch', String(v.configEpoch)], ['Schema', `${v.schemaId} v${v.schemaVersion}`], ['Flags', String(v.flags)]]),
        meta.length ? h('table', { class: 't dbg-meta' }, h('tbody', null, meta.map(([k, x]) => h('tr', null, h('td', { class: 'mono' }, k), h('td', { class: 'mono wrap' }, JSON.stringify(x))))))
          : h('p', { class: 'muted' }, '无 Metadata'),
        v.payloads.map(p => h('div', { class: 'dbg-pl' },
          h('span', { class: 'mono' }, `Payload ${p.index}`), h('span', { class: 'muted' }, `${C.fmtBytes(p.length)} · ${p.domain}${p.numaNode >= 0 ? ` · NUMA ${p.numaNode}` : ''}${p.shape.length ? ` · [${p.shape.join('×')}]` : ''}`),
          h('span', { class: 'grow' }),
          p.readable ? btn('查看字节', { cls: 'sm', on: () => { this.payload = { title: `${title} · ${headerText(v)} · Payload ${p.index}`, p }; this.view = { page: 0, words: '' }; this.ctx.drawer('payload'); } })
            : p.domain === 'GpuDevice' ? h('span', { class: 'muted', title: '设备内存不在主机读取；在 Transfer 之后的主机侧查看' }, '设备缓冲')
            : h('span', { class: 'muted', title: '只读取主机可访问的内存域（HostHeap、HostPinned、SharedMemory、MappedFile）' }, '不可读'))));
    }

    interveneBlock(st, g) {
      const f = this.act;
      const doc = this.ctx.doc();
      // The held node's input edges as the engine names them, from the stop's inspection: an
      // edge with an inserted transfer node feeds that node under the document's edge ID, and
      // the consumer behind it through "<transfer node>.out->...", which the document lacks.
      const inspected = this.inspOf === `stop:${st.id}` && this.insp && this.insp.inputs;
      const inEdges = inspected ? this.insp.inputs.map(e => e.edge)
        : doc.edges.filter(e => st.node && C.splitRef(e.to)[0] === st.node).map(C.edgeKey);
      const reason = k => g[k] || null;
      const bar = h('div', { class: 'inline wrap' },
        btn('丢弃', { cls: 'sm danger', perm: 'debug', disabled: !!g.drop, title: reason('drop'), on: () => this.intervene('drop') }),
        btn('复制', { cls: 'sm', perm: 'debug', disabled: !!g.duplicate, title: reason('duplicate'), on: () => this.intervene('duplicate') }),
        btn('替换…', { cls: 'sm', perm: 'debug', disabled: !!g.replace, title: reason('replace'), on: () => { this.prefillReplace(); this.act = f === 'replace' ? '' : 'replace'; this.ctx.redraw(); } }),
        btn('注入…', { cls: 'sm', perm: 'debug', disabled: !!g.inject, title: reason('inject'), on: () => { this.act = f === 'inject' ? '' : 'inject'; if (!this.inject.edge || (inEdges.length && !inEdges.includes(this.inject.edge))) this.inject.edge = inEdges[0] || ''; this.ctx.redraw(); } }));
      const parts = [h('div', { class: 'h' }, h('h3', null, '修改 Packet'), h('span', { class: 'grow' }), h('span', { class: 'chip warn-chip' }, icon('warn'), '侵入')), bar];
      const why = g.drop || g.inject;
      if (why) parts.push(h('p', { class: 'muted note' }, why));
      if (f === 'replace') parts.push(this.replaceForm());
      if (f === 'inject') parts.push(this.injectForm(inEdges));
      parts.push(h('p', { class: 'muted note' }, '丢弃、复制、替换只作用于 Edge / Packet ID 断点停在边里的 Packet；注入向被停住节点的一条输入边追加 Packet。每个操作都会请求确认，并把运行标记为调试污染。'));
      return h('div', { class: 'blk sub' }, parts);
    }
    prefillReplace() {
      const v = this.insp && this.insp.packet;
      this.replace = { metadata: v ? JSON.stringify(v.metadata || {}, null, 1) : '', payloads: v ? v.payloads.map(p => (p.stride === 1 && p.hex.length / 2 === p.length ? p.hex : '')) : [], partial: !!(v && v.payloads.some(p => !(p.stride === 1 && p.hex.length / 2 === p.length))) };
    }
    payloadInputs(f) {
      return [f.payloads.map((p, i) => h('label', { class: 'field full' }, h('span', { class: 'lbl' }, `Payload ${i}（十六进制）`),
        h('textarea', { class: 'inp mono', rows: '3', spellcheck: 'false', oninput: e => { f.payloads[i] = e.target.value; } }, p))),
      h('div', { class: 'inline' }, btn('添加 Payload', { cls: 'sm', icon: 'plus', on: () => { f.payloads.push(''); this.ctx.redraw(); } }),
        f.payloads.length ? btn('移除最后一个', { cls: 'sm', on: () => { f.payloads.pop(); this.ctx.redraw(); } }) : null)];
    }
    replaceForm() {
      const f = this.replace;
      const meta = h('textarea', { class: 'inp mono', rows: '4', spellcheck: 'false', 'aria-label': '替换的 Metadata', oninput: e => { f.metadata = e.target.value; } }, f.metadata);
      return h('div', { class: 'fields dbg-form' },
        h('p', { class: 'warnline full' }, h('span', { class: 'ico-warn' }, icon('warn')), h('span', null, 'Header 保留；Metadata 与 Payload 全部换成下面的内容（留空即无）。',
          f.partial ? ' 预览不完整的 Payload 没有预填（只取回了部分字节），提交后该 Payload 不再存在，除非在此填入完整内容。' : '')),
        h('label', { class: 'field full' }, h('span', { class: 'lbl' }, 'Metadata（JSON 对象）'), meta),
        this.payloadInputs(f),
        h('div', { class: 'inline full' }, btn('替换', { cls: 'sm danger', perm: 'debug', on: async () => {
          let packet;
          try { packet = C.debugPacket(f, false); } catch (e) { toast(e.message, 'warn'); return; }
          await this.intervene('replace', packet);
        } })));
    }
    injectForm(inEdges) {
      const f = this.inject;
      const num = (k, label) => h('label', { class: 'field' }, h('span', { class: 'lbl' }, label), h('input', { class: 'inp num', inputmode: 'numeric', value: f[k], oninput: e => { f[k] = e.target.value; }, 'aria-label': label }));
      return h('div', { class: 'fields dbg-form' },
        h('label', { class: 'field full' }, h('span', { class: 'lbl' }, '输入边'), inEdges.length ? select(inEdges, f.edge, { onchange: e => { f.edge = e.target.value; }, 'aria-label': '注入的边' })
          : h('input', { class: 'inp mono', value: f.edge, placeholder: 'a.out->b.in', oninput: e => { f.edge = e.target.value; }, 'aria-label': '注入的边' })),
        num('packetId', 'Packet ID'), num('frame', 'Frame'), num('streamKey', 'Stream key'), num('eventTimeNs', 'Event time (ns)'),
        h('label', { class: 'field full' }, h('span', { class: 'lbl' }, 'Metadata（JSON 对象，可选）'),
          h('textarea', { class: 'inp mono', rows: '3', spellcheck: 'false', placeholder: '{"label": "probe"}', oninput: e => { f.metadata = e.target.value; } }, f.metadata)),
        this.payloadInputs(f),
        h('div', { class: 'inline full' }, btn('注入', { cls: 'sm danger', perm: 'debug', on: async () => {
          if (!f.edge) { toast('选择输入边', 'warn'); return; }
          let packet;
          try { packet = C.debugPacket(f, true); } catch (e) { toast(e.message, 'warn'); return; }
          await this.intervene('inject', packet);
        } })));
    }

    // debug.repro: a repro bundle of a recorded problem packet (FR-DEBUG-007).
    reproBlock(st) {
      const f = this.repro;
      const open = this.act === 'repro';
      const toggle = btn(open ? '收起' : '生成最小复现包…', { cls: 'sm', icon: 'pkg', perm: 'record', on: async () => {
        this.act = open ? '' : 'repro';
        if (!open) {
          const v = this.insp && (this.insp.packet || (this.insp.bundle && this.insp.bundle[0] && this.insp.bundle[0][0]));
          if (v && !f.packetId) f.packetId = String(v.packetId);
          if (st && st.node && !f.node) f.node = st.node;
          try { this.recordings = await call('recordings.list', {}, null); } catch (_) { this.recordings = []; }
        }
        this.ctx.redraw();
      } });
      const parts = [h('div', { class: 'h' }, h('h3', null, '最小复现包'), h('span', { class: 'grow' }), toggle)];
      if (!open) {
        parts.push(h('p', { class: 'muted note' }, '从录制中的问题 Packet 生成复现包：出错节点、它的配置与所需的上游输入，可用 flowengine repro run 在 Node Test Harness 中复现。'));
        return h('div', { class: 'blk sub' }, parts);
      }
      const recs = (this.recordings || []).filter(r => !r.active);
      const txt = (k, label, attrs) => h('label', { class: 'field' }, h('span', { class: 'lbl' }, label), h('input', Object.assign({ class: 'inp', value: f[k], oninput: e => { f[k] = e.target.value; }, 'aria-label': label }, attrs || {})));
      parts.push(h('div', { class: 'fields dbg-form' },
        h('label', { class: 'field full' }, h('span', { class: 'lbl' }, '录制（进行中的录制需先停止）'),
          select([['', '（最近一次录制）'], ...recs.map(r => [r.name, `${r.name} · ${C.fmtBytes(r.bytes)}`])], f.recording, { onchange: e => { f.recording = e.target.value; }, 'aria-label': '录制' })),
        txt('packetId', 'Packet ID', { inputmode: 'numeric' }), txt('sequence', 'Frame（可选）', { inputmode: 'numeric' }),
        txt('node', '节点（可选）'), txt('directory', '输出目录', { placeholder: f.packetId ? `repro-${f.packetId}` : 'repro-…' }),
        txt('history', '每端口历史 Packet', { inputmode: 'numeric', placeholder: '1024' }), txt('lookahead', '其他端口后续 Packet', { inputmode: 'numeric', placeholder: '16' }),
        h('label', { class: 'chk full' }, h('input', { type: 'checkbox', checked: f.allowPartialPackets, onchange: e => { f.allowPartialPackets = e.target.checked; } }), '允许不完整 Packet（录制级别低于完整 Payload 的通道）')));
      parts.push(h('div', { class: 'inline' }, btn('生成', { cls: 'sm primary', icon: 'pkg', perm: 'record', on: async () => {
        const int = v => (String(v).trim() === '' ? undefined : Number(v));
        const args = { directory: f.directory.trim() || `repro-${f.packetId || f.sequence}`, graph: this.ctx.name, revision: this.ctx.deployedRevision() || 0,
          recording: f.recording || undefined, packetId: int(f.packetId), sequence: int(f.sequence), node: f.node.trim() || undefined,
          history: int(f.history), lookahead: int(f.lookahead), allowPartialPackets: f.allowPartialPackets };
        if (args.packetId === undefined && args.sequence === undefined) { toast('需要 Packet ID 或 Frame', 'warn'); return; }
        f.result = await call('debug.repro', JSON.parse(JSON.stringify(args)), '生成复现包');
        toast(`复现包已写入 ${f.result.directory}`);
        this.ctx.redraw();
      } })));
      if (f.result) {
        const x = f.result;
        parts.push(kv([['目录', h('span', { class: 'mono wrap' }, x.directory)], ['节点', h('span', { class: 'mono' }, `${x.node} (${x.type})`)], ['端口', x.port],
          ['Packet', x.packet ? headerText(x.packet) : '—'], ['录制条目', String(x.entrySequence)],
          ['预期', x.expected ? `${x.expected.code}${x.expected.message ? `: ${x.expected.message}` : ''}` : '—'],
          ['运行', h('span', { class: 'mono' }, `flowengine repro run ${x.directory}`)]]));
      }
      return h('div', { class: 'blk sub' }, parts);
    }

    /* ---------- the Payload Viewer (drawer) ---------- */

    viewer() {
      if (!this.payload) return empty('在检查器的 Packet 中点击“查看字节”。');
      const { title, p } = this.payload;
      const v = this.view;
      const pg = C.hexPage(p.hex, v.page, { stride: p.stride });
      const contiguous = p.stride === 1;
      const shown = pg.count;
      const note = !contiguous ? `采样：${shown} 字节，每 ${p.stride} 字节取 1 个（偏移为 Payload 中的位置）`
        : shown < p.length ? `只取回前 ${shown} / ${p.length} 字节：在检查器中提高每个 Payload 的字节数（最多 4096）或改用均匀采样`
          : `完整 Payload（${shown} 字节）`;
      const words = select(WORDS, v.words, { 'aria-label': '解读方式', disabled: !contiguous || null, title: contiguous ? '按小端序解读当前页的字节（Packet 不携带元素类型）' : '采样的字节不连续，不能按多字节数值解读',
        onchange: e => { v.words = e.target.value; this.ctx.drawer('payload'); } });
      const head = h('div', { class: 'pv-h' }, h('b', null, title), h('span', { class: 'grow' }),
        h('span', { class: 'muted mono' }, `${C.fmtBytes(p.length)} · ${p.domain}${p.numaNode >= 0 ? ` · NUMA ${p.numaNode}` : ''}${p.elementSize ? ` · 元素 ${p.elementSize} B` : ''}${p.shape.length ? ` · [${p.shape.join('×')}]` : ''}${p.plane ? ` · plane ${p.plane}` : ''}`),
        words, App.pager(pg, null, n => { v.page = n; this.ctx.drawer('payload'); }));
      let body;
      if (v.words && contiguous) {
        const per = 256;
        const base = pg.page * per;
        const vals = C.hexWords(p.hex.substr(base * 2, per * 2), v.words);
        const size = { u8: 1, i16: 2, u16: 2, i32: 4, u32: 4, f32: 4, f64: 8 }[v.words];
        body = h('div', { class: 'pv-words mono' }, vals.map((x, i) => h('span', null, h('i', null, (base + i * size).toString(16).padStart(6, '0')), String(x))));
      } else {
        body = h('div', { class: 'pv-hex mono' }, pg.rows.map(r => h('div', null, h('i', null, r.offset.toString(16).padStart(8, '0')), h('span', null, r.hex), h('b', null, r.ascii))));
      }
      return h('div', { class: 'pv' }, head, h('p', { class: 'muted note' }, note), shown ? body : empty('没有取回字节。'));
    }
  }

  App.Debugger = { Debugger, tainted, taintPill };
})(window);
