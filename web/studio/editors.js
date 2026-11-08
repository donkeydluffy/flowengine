/* FlowEngine Web Studio: editors. Graph editor with Input Groups, monitoring, process,
   network, serialization and trust boundaries from the compile report (FR-WEB-020..023, 050,
   051, FR-PLUGIN-003), and a record mode with the recording policy (recording.js) and the
   recording timeline (timeline.js) in the drawer (FR-WEB-060/061), a debug mode with the
   debugger (debugger.js) and its Payload Viewer in the drawer (FR-WEB-062), Run Plan editor (FR-WEB-010..012), Deployment Profile and CPU views
   (FR-WEB-030..032, 052). Edits change a working copy; "保存草稿" stores it with
   documents.put, "校验" validates the stored draft. */
'use strict';

(function (root) {
  const { h, s, clear, replace, icon, pill, toast, select, confirmDialog, field, kv } = root.FEDom;
  const C = root.FECore;
  const App = root.FEApp;
  const { S, btn, call, can, gate, go, docInfo, docsOf, empty, report } = App;

  const MATCHERS = ['ZipByOrder', 'ExactKey', 'NearestTimestamp', 'LatestValue', 'LatestBefore', 'WindowJoin', 'AnyInput', 'BarrierAll', 'Custom'];
  const MISSING = ['Wait', 'DropIncomplete', 'EmitPartial', 'UseDefault', 'FailRun'];
  const LATE = ['Drop', 'SideOutput', 'ReopenWindow', 'Fail'];
  const OVERFLOW = ['Block', 'DropOldest', 'DropNewest', 'Fail'];
  const WINDOW_KINDS = ['Tumbling', 'Sliding', 'Session'];
  const WINDOW_TRIGGERS = ['OnClose', 'OnCount'];
  const QUEUE = ['Block', 'DropOldest', 'DropNewest', 'LatestOnly', 'Sample', 'SpillToDisk', 'Fail'];
  const RUN_MODES = ['SingleShot', 'FiniteBatch', 'ContinuousStream'];
  const clone = v => JSON.parse(JSON.stringify(v));

  // Loads the working copy of a document: its draft, else its current revision, else a
  // new document. `revision` (a number) loads that published revision read-only. A name the
  // cached list lacks may have been created by another client: the list is read again first.
  // `draft` is the stored draft as loaded (C.canonicalJson, null for none): App.saveDraft
  // refuses to overwrite a draft that changed since.
  async function loadDoc(kind, name, revision) {
    if (revision) return { doc: (await call('documents.get', { kind, name, revision }, '读取版本')).document, readonly: true, rev: revision };
    if (!docInfo(kind, name)) await App.refreshDocs();
    const info = docInfo(kind, name);
    if (info && info.hasDraft) {
      const doc = (await call('documents.get', { kind, name, revision: 'draft' }, '读取草稿')).document;
      return { doc, rev: 'draft', draft: C.canonicalJson(doc) };
    }
    if (info && info.current) return { doc: (await call('documents.get', { kind, name, revision: 0 }, '读取文档')).document, rev: 'draft', draft: null };
    return { doc: App.TEMPLATES[kind](name), rev: 'draft', draft: null };
  }
  // A graph inline in a Run Plan revision (no graph document of its own), read-only.
  async function loadPlanGraph(plan, revision, name) {
    const doc = (await call('documents.get', { kind: 'runplan', name: plan, revision }, '读取 Run Plan')).document;
    const g = C.planGraph(doc, name);
    if (!g) toast(`Run Plan ${plan} r${revision} 没有内联的 Graph ${name}`, 'warn');
    return { doc: g ? JSON.parse(JSON.stringify(g)) : App.TEMPLATES.graph(name), readonly: true, rev: 0, plan: `${plan} r${revision}` };
  }
  // A number input bound to obj[key] (absent when empty).
  function numIn(obj, key, onChange, attrs) {
    const i = h('input', Object.assign({ class: 'inp num', inputmode: 'numeric', value: obj[key] == null ? '' : String(obj[key]) }, attrs || {}));
    i.addEventListener('change', () => {
      const v = i.value.trim();
      if (v === '') delete obj[key];
      else if (/^-?\d+(\.\d+)?$/.test(v)) obj[key] = Number(v);
      else { toast(`${key} 需要数字`, 'warn'); return; }
      onChange();
    });
    return i;
  }
  function selIn(obj, key, options, onChange, fallback) {
    const el = select(['', ...options].map(o => [o, o || `（默认${fallback ? ' ' + fallback : ''}）`]), obj[key] || '');
    el.addEventListener('change', () => { if (el.value) obj[key] = el.value; else delete obj[key]; onChange(); });
    return el;
  }
  function jsonIn(obj, key, onChange, rows) {
    const ta = h('textarea', { class: 'inp json small', rows: rows || 3, spellcheck: 'false' });
    ta.value = obj[key] == null ? '' : JSON.stringify(obj[key], null, 1);
    ta.addEventListener('change', () => {
      const v = ta.value.trim();
      try {
        if (v === '') delete obj[key]; else obj[key] = JSON.parse(v);
        ta.classList.remove('bad');
        onChange();
      } catch (e) { ta.classList.add('bad'); toast(`${key}: JSON 无效`, 'warn'); }
    });
    return ta;
  }
  // Disables every control of `host` for a read-only view.
  function lockAll(host, why) {
    for (const el of host.querySelectorAll('input, select, textarea')) { el.disabled = true; el.title = why; }
  }
  App.loadDoc = loadDoc;

  /* ---------- metrics poller (FR-WEB-050, FR-WEB-070) ---------- */

  // Polls the counters of deployment `id` (deployments.metrics), or with `run` set those of Run
  // `id`'s current phase graph instance (runs.metrics), once a second and turns them into rates.
  class Monitor {
    constructor(onData, run) { this.onData = onData; this.run = !!run; this.id = null; this.timer = 0; this.rates = new C.Rates(120); this.data = null; this.phase = null; }
    watch(id) {
      this.stop();
      this.id = id;
      this.rates.clear();
      this.phase = null;
      this.data = null;
      if (id == null) { this.onData(null); return; }
      const tick = async () => {
        if (this.id !== id) return;
        try {
          let out;
          if (this.run) {
            const m = await call('runs.metrics', { id }, null);
            const key = C.phaseInstanceKey(m);
            if (key !== this.phase) { this.phase = key; this.rates.clear(); }
            out = Object.assign({ id, at: Date.now(), phase: m.phase, attempt: m.attempt, graph: m.graph }, C.metricsSample(m, this.rates, performance.now()));
          } else {
            const m = await call('deployments.metrics', { id }, null);
            // Progress counters (activations, packets) are not events: read them with the metrics.
            const info = await call('deployments.get', { id }, null);
            S.deployments.set(info.id, info);
            const dep = S.deployments.get(id);
            out = Object.assign({ id, at: Date.now(), state: dep ? dep.progress.state : '' }, C.metricsSample(m, this.rates, performance.now()));
          }
          if (this.id !== id) return;
          this.data = out;
          this.onData(out);
        } catch (e) {
          if (e.status === 404) { this.onData(null); this.id = null; return; }
          if (!(e instanceof root.FEApi.ApiError)) console.error(e);  // A rendering bug, not the network.
        }
        if (this.id === id) this.timer = setTimeout(tick, 1000);
      };
      tick();
    }
    stop() { this.id = null; clearTimeout(this.timer); this.timer = 0; }
  }
  App.Monitor = Monitor;

  /* ---------- graph editor ---------- */

  App.views.graph = async function (el) {
    const graphs = docsOf('graph');
    let name = S.arg;
    if (!name) {
      if (!graphs.length) { replace(el, h('div', { class: 'page' }, h('h1', null, '图编辑'), empty('还没有 Graph。在工作空间新建一个。'))); return; }
      go('graph', graphs[0].name, Object.keys(S.query).length ? S.query : null);
      return;
    }
    const loaded = S.query.plan ? await loadPlanGraph(S.query.plan, Number(S.query.planRev) || 0, name)
      : await loadDoc('graph', name, S.query.rev ? Number(S.query.rev) : 0);
    const info = docInfo('graph', name);
    const qmode = ['record', 'debug'].includes(S.query.mode) ? S.query.mode : S.query.dep ? 'monitor' : 'edit';
    const ed = { name, doc: loaded.doc, rev: loaded.rev, dirty: false, diag: null, sel: null, mode: qmode, dep: S.query.dep ? Number(S.query.dep) : null,
      report: null, profile: '',
      // Debug mode: the debugged deployment or Run Plan run.
      dbgT: S.query.run ? { run: Number(S.query.run) } : S.query.dep && qmode === 'debug' ? { deployment: Number(S.query.dep) } : null };
    ed.doc.nodes = ed.doc.nodes || [];
    ed.doc.edges = ed.doc.edges || [];
    const readonly = () => !!loaded.readonly || !can('publish') || ed.mode !== 'edit';

    // Layout regions.
    const gbar = h('div', { class: 'gbar' });
    const lib = h('aside', { class: 'lib', 'aria-label': '节点库与大纲' });
    const cv = h('section', { class: 'cv', 'aria-label': `图画布 ${name}` });
    const insp = h('aside', { class: 'insp', 'aria-label': '检查器' });
    const drawer = h('div', { class: 'drawer' });
    const vstat = h('div', { class: 'vstat' });
    const mini = h('div', { class: 'mini' });
    const search = h('input', { class: 'inp bare', placeholder: '搜索节点 / 类型（回车定位）', 'aria-label': '搜索节点', value: S.query.q || '' });
    replace(el, h('div', { class: 'gv libopen' }, gbar, lib, cv, insp, drawer));

    const canvas = new root.FEGraph.GraphCanvas(cv, {
      select: sel => { ed.sel = sel; canvas.setSelected(sel); drawInspector(); },
      connect: (from, to) => {
        if (ed.doc.edges.some(e => e.from === from && e.to === to)) return;
        ed.doc.edges.push({ from, to });
        changed(true);
      },
      dropType: type => addNode(type, true),
      toggleRecord: key => { App.Recording.toggle(name, key); recordChanged(); },
      breakMark: key => dbg.breakMark(key),
      moved: () => {},
      drawn: st => replace(vstat, h('span', { class: 'mono' }, String(st.nodes)), ' 节点 · 视口内 ', h('span', { class: 'mono' }, String(st.visibleNodes)),
        ' · ', h('span', { class: 'mono' }, `${st.ms.toFixed(1)} ms`), canvas.lod ? ' · 简化' : ''),
    });
    App.canvas = canvas;  // For diagnostics in the browser console.
    cv.append(h('div', { class: 'cvtools' },
      h('div', { class: 'box' }, h('label', { class: 'search-box' }, icon('search'), search)),
      h('div', { class: 'box' },
        btn('', { icon: 'plus', cls: 'sm icon', title: '放大', on: () => canvas.zoom(1.25) }),
        btn('', { icon: 'minus', cls: 'sm icon', title: '缩小', on: () => canvas.zoom(0.8) }),
        btn('', { icon: 'fit', cls: 'sm icon', title: '适应窗口', on: () => canvas.fit() }),
        btn('', { icon: 'layout', cls: 'sm icon', title: '自动布局（分层）', on: () => canvas.autoLayout(true) }),
        btn('', { icon: 'collapse', cls: 'sm icon', title: '折叠全部分组', on: () => { canvas.collapseAll(true); drawLib(); } }),
        btn('', { icon: 'expand', cls: 'sm icon', title: '展开全部分组', on: () => { canvas.collapseAll(false); drawLib(); } }))),
    vstat, mini);
    mini.append(canvas.mini);
    const legend = root.FEGraph.legend();
    legend.hidden = true;
    cv.append(legend);
    search.addEventListener('input', () => canvas.setSearch(search.value));
    search.addEventListener('keydown', e => { if (e.key === 'Enter' && !canvas.focusSearch()) toast('没有匹配的节点', 'warn'); });

    const monitor = new Monitor(m => { canvas.setMetrics(m); if (ed.sel && ed.mode === 'monitor') drawInspector(true); });
    // Debug mode (FR-WEB-062): the session of ed.dbgT; deployments are monitored meanwhile.
    const dbg = new App.Debugger.Debugger({
      name, canvas, doc: () => ed.doc, sel: () => ed.sel, select: sel => canvas.cb.select(sel),
      redraw: poll => { if (ed.mode === 'debug') { drawInspector(poll); drawBar(); } },
      drawer: tab => drawDrawer(tab),
      // The revision the canvas shows (0: a draft that differs from every revision).
      revision: () => (loaded.readonly ? Number(loaded.rev) : info && !info.hasDraft && info.current ? info.current : 0),
      deployedRevision: () => { const d = ed.dbgT && ed.dbgT.deployment ? S.deployments.get(ed.dbgT.deployment) : null; return d ? d.graphRevision : 0; },
      // The stop a Run's debugger followed to this graph (C.runGraphQuery).
      stop: Number(S.query.stop) || 0,
    });
    function debugTarget(t) {
      ed.dbgT = t;
      monitor.watch(t && t.deployment ? t.deployment : null);
      dbg.setTarget(t);
    }
    // Record mode: the recording's counters, polled while it is active (FR-WEB-060).
    let recTimer = 0;
    let left = false;
    function pollRecording() {
      clearTimeout(recTimer);
      if (ed.mode !== 'record' || left) return;
      recTimer = setTimeout(async () => {
        try { S.recording = await call('recording.status', {}, null); } catch (_) { /* shown on the next poll */ }
        if (left) return;  // The view was left while the call was in flight.
        showRec();
        const host = insp.querySelector('.recstatus');
        if (ed.mode === 'record' && host) {
          // A recording started or stopped elsewhere changes the form (start button); else
          // only the counters are refreshed.
          if (host.dataset.active !== String(!!(S.recording && S.recording.active)) && !insp.contains(document.activeElement)) drawInspector();
          else App.Recording.status(name, recordCtx, host);
        }
        pollRecording();
      }, S.recording && S.recording.active ? 1000 : 4000);
    }
    const recordCtx = { changed: () => recordChanged(), drawTimeline: rec => drawDrawer('timeline', rec) };
    function recordChanged() {
      canvas.setRecord(ed.mode === 'record' ? App.Recording.keys(name) : null);
      drawInspector();
    }
    App.onLeave = () => {
      left = true; monitor.stop(); dbg.dispose(); clearTimeout(recTimer); document.removeEventListener('keydown', onKey); App.canvas = null;
      if (timeline) timeline.dispose();
    };

    // The compile report of the stored document (FR-PLUGIN-003, FR-GRAPH-012): its execution
    // boundaries are drawn on the canvas. A read-only revision reports itself; otherwise the
    // saved draft, else the current revision. `profile` adds its declared bandwidth.
    async function loadReport() {
      const now = docInfo('graph', name);
      // A graph inline in a Run Plan has no graph document to report on.
      const revision = loaded.plan ? null : loaded.readonly ? loaded.rev : now && now.hasDraft ? 'draft' : now && now.current ? 0 : null;
      let graph = null;
      if (revision !== null) {
        try {
          const args = { kind: 'graph', name, revision };
          if (ed.profile) args.profile = ed.profile;
          ed.report = await call('documents.report', args, null);
          graph = ed.report.graphs && ed.report.graphs[0];
        } catch (_) { ed.report = null; }  // An unreadable report draws no boundaries.
      }
      canvas.setBoundaries(graph ? graph.boundaries : null);
      canvas.setTransfers(graph ? graph.memoryDomainTransitions : null);
      legend.hidden = !(graph && graph.boundaries.length);
      if (!ed.sel || ed.sel.kind !== 'group') drawInspector();
    }
    const boundaryOf = id => canvas.boundaries.get(id) || null;

    function changed(structure) {
      ed.dirty = true;
      if (structure) canvas.rebuild();
      drawBar();
    }
    function uniqueId(base) {
      const ids = new Set(ed.doc.nodes.map(n => n.id));
      const stem = base.replace(/[^A-Za-z0-9_-]/g, '_');
      for (let i = 1; ; i++) if (!ids.has(`${stem}${i}`)) return `${stem}${i}`;
    }
    function addNode(type, dropped) {
      const id = uniqueId(type.split('.').pop());
      ed.doc.nodes.push({ id, type });
      changed(true);
      if (!dropped) canvas.center(id);
      ed.sel = { kind: 'node', id };
      canvas.setSelected(ed.sel);
      drawInspector();
      drawLib();
    }
    function removeSelected() {
      if (!ed.sel || readonly()) return;
      if (ed.sel.kind === 'node') {
        const id = ed.sel.id;
        ed.doc.nodes = ed.doc.nodes.filter(n => n.id !== id);
        ed.doc.edges = ed.doc.edges.filter(e => C.splitRef(e.from)[0] !== id && C.splitRef(e.to)[0] !== id);
        canvas.pos.delete(id);
      } else if (ed.sel.kind === 'edge') {
        ed.doc.edges = ed.doc.edges.filter(e => C.edgeKey(e) !== ed.sel.id);
      } else return;
      ed.sel = null;
      canvas.setSelected(null);
      changed(true);
      drawInspector();
      drawLib();
    }
    const onKey = e => {
      if ((e.key === 'Delete' || e.key === 'Backspace') && !/INPUT|TEXTAREA|SELECT/.test(document.activeElement.tagName)) removeSelected();
    };
    document.addEventListener('keydown', onKey);

    /* top bar */
    function drawBar() {
      const revs = info ? info.revisions.map(r => [String(r.revision), `r${r.revision}${r.revision === info.current ? '（当前）' : ''}`]) : [];
      const revSel = select([['', ed.rev === 'draft' ? (info && info.hasDraft ? '草稿' : '工作副本') : '草稿'], ...revs], loaded.readonly ? String(loaded.rev) : '', { 'aria-label': '版本' });
      revSel.addEventListener('change', () => go('graph', name, revSel.value ? { rev: revSel.value } : null));
      const deps = [...S.deployments.values()].filter(d => d.graph === name);
      const depSel = select([['', deps.length ? '选择部署…' : '没有此 Graph 的部署'], ...deps.map(d => [String(d.id), `#${d.id} r${d.graphRevision} · ${root.FEDom.STATE_ZH[d.progress.state] || d.progress.state}`])], ed.dep == null ? '' : String(ed.dep), { 'aria-label': '监控的部署' });
      depSel.addEventListener('change', () => { ed.dep = depSel.value ? Number(depSel.value) : null; monitor.watch(ed.dep); drawInspector(); });
      const modeSeg = h('div', { class: 'seg modes', role: 'group', 'aria-label': '画布模式' },
        [['edit', '编辑', 'graph'], ['monitor', '监控', 'run'], ['record', '录制', 'rec'], ['debug', '调试', 'bug']].map(([m, label, ic]) => h('button', {
          type: 'button', 'aria-pressed': String(ed.mode === m), onclick: () => {
            ed.mode = m;
            if (m === 'monitor') monitor.watch(ed.dep); else monitor.watch(null);
            canvas.readonly = readonly();
            canvas.setRecord(m === 'record' ? App.Recording.keys(name) : null);
            if (m === 'debug') { canvas.setDebug(C.debugMarks(null)); debugTarget(ed.dbgT); } else { dbg.setTarget(null); canvas.setDebug(null); }
            pollRecording();
            drawBar(); drawInspector(); drawLib();
            if (m === 'record') drawDrawer('timeline');
            else if (drawerTab === 'payload') drawDrawer('diag');
          },
        }, icon(ic), h('span', null, label))));
      const graphOpts = docsOf('graph').map(d => [d.name, d.name]);
      if (!graphOpts.some(([n]) => n === name)) graphOpts.unshift([name, name]);
      const graphSel = select(graphOpts, name, { 'aria-label': 'Graph', class: 'inp bare-sel' });
      graphSel.addEventListener('change', () => go('graph', graphSel.value));
      // Debug targets: deployments of this graph and Run Plan runs still in progress.
      const tkey = t => (t ? (t.deployment ? `dep:${t.deployment}` : `run:${t.run}`) : '');
      const runs = [...S.runs.values()].filter(r => !r.done || (ed.dbgT && ed.dbgT.run === r.id));
      const dbgSel = select([['', deps.length || runs.length ? '选择调试目标…' : '没有此 Graph 的部署'],
        ...deps.map(d => [`dep:${d.id}`, `部署 #${d.id} r${d.graphRevision} · ${root.FEDom.STATE_ZH[d.progress.state] || d.progress.state}`]),
        ...runs.map(r => [`run:${r.id}`, `Run #${r.id} ${r.plan} · ${r.currentPhase || '—'}`])], tkey(ed.dbgT), { 'aria-label': '调试目标' });
      dbgSel.addEventListener('change', () => {
        const [k, id] = dbgSel.value.split(':');
        debugTarget(!k ? null : k === 'dep' ? { deployment: Number(id) } : { run: Number(id) });
      });
      replace(gbar, graphSel, loaded.plan ? null : revSel,
        loaded.plan ? h('span', { class: 'chip' }, icon('lock'), `Run Plan ${loaded.plan} 的内联 Graph`)
          : loaded.readonly ? h('span', { class: 'chip' }, icon('lock'), '只读版本') : ed.dirty ? h('span', { class: 'chip add' }, '未保存') : null,
        h('div', { class: 'grow' }),
        ed.mode === 'monitor' ? depSel : null,
        ed.mode === 'debug' ? dbgSel : null,
        ed.mode === 'debug' && App.Debugger.tainted(ed.dbgT, dbg.session) ? App.Debugger.taintPill() : null,
        modeSeg,
        btn('保存草稿', { perm: 'publish', disabled: loaded.readonly || ed.mode !== 'edit', on: async () => {
          if (!await App.saveDraft('graph', name, () => ed.doc, loaded)) return;
          ed.dirty = false;
          drawBar();
          loadReport();
        } }),
        btn('校验', { disabled: !!loaded.plan, title: loaded.plan ? '内联在 Run Plan 中的 Graph 随 Run Plan 校验' : null, on: async () => {
          if (ed.dirty) toast('校验的是已保存的草稿；先保存草稿以校验当前修改', 'warn');
          ed.diag = await App.validate('graph', name);
          drawDrawer('diag');
          loadReport();
        } }),
        btn('发布…', { cls: 'primary', icon: 'pub', disabled: !!loaded.plan, title: loaded.plan ? '内联在 Run Plan 中的 Graph 随 Run Plan 发布' : null, on: () => go('publish', name) }));
      canvas.readonly = readonly();
    }

    /* library & outline */
    const libState = { tab: 'lib', q: '' };
    function drawLib() {
      const tabs = h('div', { class: 'tabs' }, h('div', { class: 'seg' },
        h('button', { type: 'button', 'aria-pressed': String(libState.tab === 'lib'), onclick: () => { libState.tab = 'lib'; drawLib(); } }, '节点库'),
        h('button', { type: 'button', 'aria-pressed': String(libState.tab === 'tree'), onclick: () => { libState.tab = 'tree'; drawLib(); } }, '大纲')));
      if (libState.tab === 'tree') {
        const gs = C.groups(ed.doc.nodes);
        const grouped = new Set([...gs.values()].flat());
        const row = n => h('div', { class: `row${ed.sel && ed.sel.id === n.id ? ' sel' : ''}`, role: 'treeitem', onclick: () => { canvas.center(n.id); canvas.cb.select({ kind: 'node', id: n.id }); } },
          h('span', { class: 'ind' }), h('span', { class: 'mono' }, n.id), h('span', { class: 'ct' }, n.domain || ''));
        // Long lists render in pages so a 500-node outline stays light.
        const singles = ed.doc.nodes.filter(n => !grouped.has(n.id));
        replace(lib, tabs, h('div', { class: 'tree', role: 'tree' },
          [...gs.entries()].map(([g, ids]) => {
            const open = !canvas.collapsed.has(g);
            return [h('div', { class: 'row', role: 'treeitem', 'aria-expanded': String(open), onclick: () => { canvas.toggleGroup(g); drawLib(); } },
              h('span', { class: 'ind' }, open ? '▾' : '▸'), h('span', { class: 'dim mono' }, `${g}-*`), h('span', { class: 'ct' }, String(ids.length))),
            open ? ids.slice(0, 50).map(id => row(ed.doc.nodes.find(n => n.id === id))) : null,
            open && ids.length > 50 ? h('div', { class: 'row muted' }, h('span', { class: 'ind' }), `… 另 ${ids.length - 50} 个（用搜索定位）`) : null];
          }),
          singles.slice(0, 200).map(row),
          singles.length > 200 ? h('div', { class: 'row muted' }, `… 另 ${singles.length - 200} 个（用搜索定位）`) : null,
          h('p', { class: 'muted note' }, 'ID 以“前缀-”开头的节点组成分组，可折叠为一个节点。画布只渲染视口内的节点；缩放到 50% 以下时节点简化显示。')));
        return;
      }
      const q = h('input', { class: 'inp', placeholder: '搜索节点类型', 'aria-label': '搜索节点类型', value: libState.q });
      const list = h('div', { class: 'libgrp' });
      const fill = () => replace(list, [...S.types.values()].filter(t => !libState.q || t.type.includes(libState.q)).map(t => {
        const item = h('div', { class: 'libitem', draggable: String(!readonly()), 'aria-disabled': String(readonly()), title: readonly() ? '只读：切换到编辑模式并具备发布权限后可添加' : '拖入画布或点击添加' },
          h('span', { class: 'n' }, t.type), h('span', { class: 'mono muted' }, t.version),
          h('span', { class: 'd' }, `入 ${t.inputs.map(p => p.id).join(', ') || '—'} · 出 ${t.outputs.map(p => p.id).join(', ') || '—'}`));
        item.addEventListener('dragstart', e => e.dataTransfer.setData('text/x-fe-type', t.type));
        item.addEventListener('click', () => { if (!readonly()) addNode(t.type); });
        return item;
      }));
      q.addEventListener('input', () => { libState.q = q.value.trim(); fill(); });
      fill();
      replace(lib, tabs, h('div', { class: 'search' }, q), list,
        h('p', { class: 'muted note' }, '拖入画布或点击创建节点；从输出端口拖到输入端口连线；Delete 删除选中项。'));
    }

    /* inspector */
    const provCache = new Map();
    function drawInspector(metricsOnly) {
      if (metricsOnly && insp.contains(document.activeElement)) return;  // Do not steal focus.
      if (ed.mode === 'record' || ed.mode === 'debug') {
        const top = insp.scrollTop;
        replace(insp, ed.mode === 'record' ? App.Recording.panel(name, recordCtx) : dbg.panel());
        insp.scrollTop = top;
        return;
      }
      const sel = ed.sel;
      if (!sel) { replace(insp, summary()); return; }
      if (sel.kind === 'group') {
        const ids = C.groups(ed.doc.nodes).get(sel.id) || [];
        replace(insp, h('header', null, h('h2', null, `${sel.id}-*`), h('p', { class: 'muted' }, `${ids.length} 个节点`)),
          h('div', { class: 'ibody' }, btn('展开分组', { on: () => { canvas.toggleGroup(sel.id, true); ed.sel = null; drawInspector(); drawLib(); } }),
            h('div', { class: 'chips' }, ids.map(id => h('span', { class: 'chip mono' }, id)))));
        return;
      }
      if (sel.kind === 'edge') { replace(insp, edgeInspector(sel.id)); return; }
      const node = ed.doc.nodes.find(n => n.id === sel.id);
      if (!node) { replace(insp, summary()); return; }
      replace(insp, nodeInspector(node));
      if (readonly() && ed.mode === 'edit') lockAll(insp, loaded.readonly ? '只读版本' : '需要「发布」权限');
    }
    function summary() {
      const gs = C.groups(ed.doc.nodes);
      return [h('header', null, h('h2', null, name), h('p', { class: 'muted' }, `${ed.doc.nodes.length} 节点 · ${ed.doc.edges.length} 边 · ${gs.size} 分组`)),
        h('div', { class: 'ibody' },
          kv([['版本', loaded.readonly ? `r${loaded.rev}（只读）` : info && info.hasDraft ? '草稿' : info && info.current ? `基于 r${info.current} 的工作副本` : '新文档'],
            ['当前发布', info && info.current ? `r${info.current}` : '—'], ['输入绑定', String((ed.doc.inputs || []).length)], ['图输出', String((ed.doc.outputs || []).length)]]),
          ed.mode === 'monitor' ? monitorSummary() : h('p', { class: 'muted' }, '选择节点查看参数与 Input Group；选择边查看队列策略。'),
          boundariesBlock(),
          transfersBlock(),
          h('div', { class: 'sub blk' }, h('div', { class: 'h' }, h('h3', null, '图输出'), h('span', { class: 'grow' })),
            (ed.doc.outputs || []).length ? h('div', { class: 'chips' }, ed.doc.outputs.map(o => h('span', { class: 'chip mono' }, `${o.name} ← ${o.from}`))) : h('p', { class: 'muted' }, '无')))];
    }
    // Execution boundaries and remote bandwidth of the compile report (FR-PLUGIN-003).
    function boundariesBlock() {
      const graph = ed.report && ed.report.graphs ? ed.report.graphs[0] : null;
      const profiles = docsOf('deployment').filter(d => d.current).map(d => [d.name, d.name]);
      const prof = select([['', '不带 Profile'], ...profiles], ed.profile, { 'aria-label': '计算带宽所用的 Deployment Profile', class: 'inp bare-sel' });
      prof.addEventListener('change', () => { ed.profile = prof.value; loadReport(); });
      const list = graph ? graph.boundaries : [];
      const G = root.FEGraph;
      return h('div', { class: 'sub blk bnds' }, h('div', { class: 'h' }, h('h3', null, '执行边界'), h('span', { class: 'grow' }), profiles.length ? prof : null),
        !ed.report ? h('p', { class: 'muted' }, '保存草稿或发布后显示编译报告中的进程、网络、序列化与信任边界。')
          : !graph ? h('p', { class: 'muted' }, '文档未通过校验，编译报告为空；先运行「校验」。')
            : !list.length ? h('p', { class: 'muted' }, '无：每个节点都在引擎进程内运行（零拷贝）。')
              : list.map(b => h('div', { class: 'bnd-row', onclick: () => { canvas.center(b.node); canvas.cb.select({ kind: 'node', id: b.node }); } },
                h('div', { class: 'top1' }, h('span', { class: 'mono' }, b.node), h('span', { class: 'chip' }, G.HOSTING_ZH[b.hosting] || b.hosting), h('span', { class: 'grow' }),
                  h('span', { class: 'muted mono' }, (b.crosses || []).map(c => G.CROSS_ZH[c] || c).join(' · '))),
                h('div', { class: 'd mono' }, b.location),
                b.hosting !== 'plugin' ? h('div', { class: 'd' }, `带宽：${b.bandwidth}`) : null)),
        h('p', { class: 'muted note' }, '基于已保存的版本；未保存的修改不在报告中。'));
    }
    // Memory domain conversions of the compile report (FR-DATA-011): transfer nodes the compiler
    // inserted on edges between domains (not in the document, read-only) and those it names.
    function transfersBlock() {
      const graph = ed.report && ed.report.graphs ? ed.report.graphs[0] : null;
      const list = graph ? graph.memoryDomainTransitions || [] : [];
      if (!list.length) return null;
      return h('div', { class: 'sub blk bnds' }, h('div', { class: 'h' }, h('h3', null, '内存域转换'), h('span', { class: 'grow' })),
        list.map(t => h('div', { class: 'bnd-row', onclick: () => {
          if (t.inserted) canvas.cb.select({ kind: 'edge', id: t.edge });
          else { canvas.center(t.node); canvas.cb.select({ kind: 'node', id: t.node }); }
        } },
        h('div', { class: 'top1' }, h('span', { class: 'mono' }, t.node), h('span', { class: 'chip' }, t.inserted ? '自动插入 · 只读' : '图中节点'), h('span', { class: 'grow' }),
          h('span', { class: 'muted mono' }, `${t.from} → ${t.to}`)),
        t.inserted ? h('div', { class: 'd mono' }, `边 ${t.edge}`) : null)),
        h('p', { class: 'muted note' }, '自动插入的 fe.transfer 节点由编译生成，不在文档中；每次转换复制一次 Payload。'));
    }
    function monitorSummary() {
      const m = monitor.data;
      const d = ed.dep != null ? S.deployments.get(ed.dep) : null;
      if (!d) return h('p', { class: 'muted' }, '选择一个部署以在图上显示状态、时延与边速率。');
      const nodes = m ? Object.values(m.nodes) : [];
      const edges = m ? Object.values(m.edges) : [];
      return h('div', { class: 'blk' }, h('div', { class: 'h' }, h('h3', null, `部署 #${d.id}`), h('span', { class: 'grow' }), pill(d.progress.state)),
        kv([['Config Epoch', String(d.progress.configEpoch)], ['Activations', C.fmtCount(d.progress.activations)],
          ['节点错误', String(nodes.reduce((a, n) => a + n.errors, 0))], ['背压边', String(edges.filter(e => e.backpressureRate > 0).length)],
          ['丢弃边', String(edges.filter(e => e.droppedRate > 0).length)], ['采样', m ? App.fmtClock(m.at) : '—']]));
    }
    function nodeInspector(node) {
      const type = S.types.get(node.type);
      const tabs = ed.mode === 'monitor' ? ['monitor', 'params', 'groups'] : ['params', 'groups', 'deploy'];
      const labels = { params: '参数', groups: 'Input Groups', deploy: '部署', monitor: '运行' };
      if (!tabs.includes(ed.tab)) ed.tab = tabs[0];
      const body = h('div', { class: 'ibody' });
      const head = h('header', null, h('h2', { class: 'mono' }, node.id), h('p', { class: 'muted mono' }, type ? `${node.type}@${type.version}` : `${node.type}（未注册的类型）`));
      const tabBar = h('div', { class: 'itabs', role: 'tablist' }, tabs.map(t => h('button', { type: 'button', role: 'tab', 'aria-selected': String(ed.tab === t), onclick: () => { ed.tab = t; drawInspector(); } }, labels[t])));
      if (ed.tab === 'params') body.append(...paramsTab(node, type));
      if (ed.tab === 'groups') body.append(...groupsTab(node, type));
      if (ed.tab === 'deploy') body.append(...deployTab(node));
      if (ed.tab === 'monitor') body.append(...runTab(node, type));
      if (ed.mode === 'edit' && !readonly()) body.append(h('div', { class: 'sub' }, btn('删除节点', { cls: 'danger sm', icon: 'x', on: removeSelected })));
      return [head, tabBar, body];
    }
    function paramsTab(node, type) {
      if (!type) return [empty('类型未注册：参数未知。')];
      if (!type.params.length) return [empty('此节点类型没有参数。')];
      node.config = node.config || {};
      return [h('div', { class: 'blk' }, type.params.map(p => {
        let input;
        const cur = node.config[p.id];
        const set = v => { if (v === undefined) delete node.config[p.id]; else node.config[p.id] = v; if (!Object.keys(node.config).length) delete node.config; ed.dirty = true; drawBar(); node.config = node.config || {}; };
        if (p.type === 'Bool') {
          input = h('input', { type: 'checkbox', checked: cur === undefined ? !!p.default : !!cur });
          input.addEventListener('change', () => set(input.checked));
        } else if (p.type === 'Enum') {
          input = select(['', ...p.enumValues].map(v => [v, v || `（默认 ${p.default}）`]), cur || '');
          input.addEventListener('change', () => set(input.value || undefined));
        } else {
          const isNum = p.type === 'Int' || p.type === 'Double';
          const arr = p.type.endsWith('Array');
          input = h('input', { class: `inp${isNum ? ' num' : ''}`, placeholder: p.default == null ? '' : `默认 ${JSON.stringify(p.default)}`, value: cur === undefined ? '' : arr ? JSON.stringify(cur) : String(cur) });
          input.addEventListener('change', () => {
            const v = input.value.trim();
            if (v === '') return set(undefined);
            if (isNum) { if (isNaN(Number(v))) { toast(`${p.id} 需要数字`, 'warn'); return; } return set(Number(v)); }
            if (arr) { try { return set(JSON.parse(v)); } catch (_) { toast(`${p.id} 需要 JSON 数组`, 'warn'); return; } }
            set(v);
          });
        }
        return h('div', { class: 'prm' }, h('div', { class: 'top1' }, h('span', { class: 'name' }, p.id), h('span', { class: `mode ${p.updateMode}` }, p.updateMode),
          p.unit ? h('span', { class: 'muted' }, p.unit) : null, h('span', { class: 'grow' }), h('span', { class: 'muted mono' }, p.type)), input);
      }), h('p', { class: 'muted' }, '这里写的是 Graph 层的值；Deployment Profile 与 Run Config 可覆盖，运行中的取值与来源见监控模式。'))];
    }
    function groupsTab(node, type) {
      if (!type) return [empty('类型未注册。')];
      const declared = type.inputGroups.length ? type.inputGroups : (type.inputs.length ? [{ id: 'default', ports: type.inputs.map(p => p.id), matchers: [], matcher: 'ZipByOrder', implicit: true }] : []);
      if (!declared.length) return [empty('没有输入端口。')];
      return declared.map(g => {
        node.inputGroups = node.inputGroups || {};
        const cfg = node.inputGroups[g.id] || {};
        const win = cfg.window || {};
        const commit = () => {
          if (Object.keys(win).length) cfg.window = win; else delete cfg.window;
          // An earlier commit may have removed the node's last group (and inputGroups).
          node.inputGroups = node.inputGroups || {};
          if (Object.keys(cfg).length) node.inputGroups[g.id] = cfg; else delete node.inputGroups[g.id];
          if (!Object.keys(node.inputGroups).length) delete node.inputGroups;
          ed.dirty = true; drawBar(); canvas.rebuild();
        };
        const allowed = g.matchers.length ? g.matchers : MATCHERS;
        // WindowJoin's window (WindowSpec), shown only for that matcher.
        const windowFields = (cfg.matcher || g.matcher) !== 'WindowJoin' ? [] : [
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, '窗口类型'), selIn(win, 'kind', WINDOW_KINDS, commit, 'Tumbling')),
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, '窗口长度 ns（sizeNs）'), numIn(win, 'sizeNs', commit)),
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, '滑动步长 ns（slideNs）'), numIn(win, 'slideNs', commit)),
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, '会话间隔 ns（gapNs）'), numIn(win, 'gapNs', commit)),
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, '窗口起点 ns（originNs）'), numIn(win, 'originNs', commit)),
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, '触发方式'), selIn(win, 'trigger', WINDOW_TRIGGERS, commit, 'OnClose')),
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, '触发 Packet 数（triggerCount）'), numIn(win, 'triggerCount', commit)),
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, '允许迟到 ns（allowedLatenessNs）'), numIn(win, 'allowedLatenessNs', commit)),
        ];
        const keyIn = h('input', { class: 'inp', placeholder: 'header.stream_key, metadata:frame_id', value: (cfg.keyFields || []).join(', ') });
        keyIn.addEventListener('change', () => { const v = keyIn.value.split(',').map(x => x.trim()).filter(Boolean); if (v.length) cfg.keyFields = v; else delete cfg.keyFields; commit(); });
        const prim = selIn(cfg, 'primaryPort', g.ports, commit);
        return h('div', { class: 'ig' },
          h('div', { class: 'h' }, h('b', { class: 'mono' }, g.id), g.implicit ? h('span', { class: 'muted' }, '（隐式组）') : null, h('span', { class: 'grow' }),
            h('div', { class: 'ports' }, g.ports.map(p => h('span', { class: 'chip mono' }, p)))),
          h('div', { class: 'fields' },
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, 'Matcher'), selIn(cfg, 'matcher', allowed, () => { commit(); drawInspector(); }, g.matcher)),
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, 'Key 字段'), keyIn),
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, '主端口'), prim),
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, '容差 ns'), numIn(cfg, 'toleranceNs', commit)),
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, '超时 ns'), numIn(cfg, 'timeoutNs', commit)),
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, '缺失策略'), selIn(cfg, 'missing', MISSING, commit)),
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, '迟到策略'), selIn(cfg, 'late', LATE, commit)),
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, '缓存溢出'), selIn(cfg, 'overflow', OVERFLOW, commit)),
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, '缓存 Packet 上限'), numIn(cfg, 'maxPackets', commit)),
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, '缓存字节上限'), numIn(cfg, 'maxBytes', commit)),
            ...windowFields,
            h('label', { class: 'field full' }, h('span', { class: 'lbl' }, '端口角色（roles，JSON）'), jsonIn(cfg, 'roles', commit, 2))));
      });
    }
    // Thread model and what the domain's CPU placement covers (FR-CPU-008), from engine.info.
    const THREAD_MODEL_ZH = { EngineManaged: '引擎管理（engine_managed）', NodeManaged: '节点自管（node_managed）', ExternalRuntime: '外部运行时（external_runtime）' };
    function threadRows(type) {
      if (!type || !type.threadModel) return [['线程模型', '—（类型未注册）']];
      return [['线程模型', THREAD_MODEL_ZH[type.threadModel] || type.threadModel],
        ['CPU 放置保证', type.placementGuarantee === 'AllThreads' ? '全部线程：入口线程与 Thread Service 线程' : '仅入口线程：节点或其运行时自建的线程不受 Domain 放置约束']];
    }
    // Transport of a node that runs out of process (FR-OBS-006), from deployments.metrics: round
    // trips of the heartbeats, measured bandwidth, bytes and serialization time per connection.
    const CHANNEL_ZH = { control: '控制连接', data: '数据连接' };
    const bytesPerS = v => `${C.fmtBytes(Math.round(v))}/s`;
    function transportRows(t) {
      const rows = [];
      for (const key of ['control', 'data']) {
        const c = t[key];
        if (!c) continue;
        const name = CHANNEL_ZH[key];
        const rtt = c.rtt;
        rows.push([`${name} · RTT`, rtt.known
          ? `最近 ${C.fmtNs(rtt.lastNs)} · 最小 ${C.fmtNs(rtt.minNs)} · 平均 ${C.fmtNs(rtt.avgNs)} · 最大 ${C.fmtNs(rtt.maxNs)}（${rtt.samples} 次）`
          : '未知（尚无心跳往返，或对端不回显 Ping）']);
        rows.push([`${name} · 带宽`, c.bandwidthWindowNs > 0
          ? `发送 ${bytesPerS(c.sendBytesPerS)} · 接收 ${bytesPerS(c.receiveBytesPerS)}（近 ${(c.bandwidthWindowNs / 1e9).toFixed(1)} s）`
          : '—（窗口尚未形成）']);
        rows.push([`${name} · 累计`, `发送 ${C.fmtBytes(c.bytesSent)} · ${C.fmtCount(c.framesSent)} 帧 · 接收 ${C.fmtBytes(c.bytesReceived)} · ${C.fmtCount(c.framesReceived)} 帧`]);
        rows.push([`${name} · 序列化`, `${C.fmtNs(c.serializeNs)}（每帧 ${C.fmtNs(c.serializeAvgNs)}）`]);
        rows.push([`${name} · 反序列化`, `${C.fmtNs(c.deserializeNs)}（每帧 ${C.fmtNs(c.deserializeAvgNs)}）`]);
      }
      return rows;
    }
    // One line for the edge inspector: the connection the activations travel on.
    function edgeTransport(cross) {
      const nd = monitor.data && monitor.data.nodes[cross.node];
      const t = nd && nd.transport;
      const c = t && (t.data || t.control);
      if (!c) return null;
      return `${c.rtt.known ? `RTT ${C.fmtNs(c.rtt.lastNs)}` : 'RTT 未知'} · 发送 ${bytesPerS(c.sendBytesPerS)} · 接收 ${bytesPerS(c.receiveBytesPerS)}`;
    }
    // Declared output determinism and the default tolerance of replay comparison (NFR-DET-002).
    const DETERMINISM_ZH = { Deterministic: '确定（逐字节一致）', OrderOnly: '仅顺序不定（按集合比较）', Numeric: '数值容差', Arbitrary: '载荷不可复现（仅比较包数与头部）' };
    function determinismRows(type) {
      if (!type || !type.determinism) return [];
      const tol = type.determinism === 'Numeric' && type.tolerance ? ` · abs ${type.tolerance.abs} · rel ${type.tolerance.rel}` : '';
      return [['输出确定性', (DETERMINISM_ZH[type.determinism] || type.determinism) + tol]];
    }
    function deployTab(node) {
      const b = boundaryOf(node.id);
      const G = root.FEGraph;
      const where = b ? kv([['实现形态', `${G.HOSTING_ZH[b.hosting] || b.hosting} · ${b.location}`],
        ['信任级别', b.hosting === 'plugin' ? '进程内 · 动态库（信任边界）' : b.hosting === 'remote' ? `隔离 · 远程（${b.network === 'loopback' ? '回环' : '可信网络'}）` : '隔离 · 进程'],
        ['跨越边界', (b.crosses || []).map(c => G.CROSS_ZH[c] || c).join('、')],
        ['序列化边', (b.crossings || []).length ? h('span', { class: 'mono' }, b.crossings.join(', ')) : '—'],
        ['带宽', b.bandwidth]])
        : kv([['实现形态', ed.report ? '主进程 · 本地类型' : '—（保存后由编译报告给出）'], ['信任级别', ed.report ? '高信任 · 进程内' : '—']]);
      const domains = S.info.domains.map(d => d.name);
      const dom = selIn(node, 'domain', domains, () => { ed.dirty = true; drawBar(); canvas.rebuild(); }, 'default');
      const declared = S.types.get(node.type);
      return [where, kv(threadRows(declared).concat(determinismRows(declared))), h('div', { class: 'fields' },
        h('label', { class: 'field full' }, h('span', { class: 'lbl' }, 'Execution Domain'), dom),
        h('label', { class: 'field' }, h('span', { class: 'lbl' }, '优先级'), numIn(node, 'priority', () => { ed.dirty = true; drawBar(); })),
        h('label', { class: 'field' }, h('span', { class: 'lbl' }, 'Activation 超时 ns'), numIn(node, 'activationTimeoutNs', () => { ed.dirty = true; drawBar(); })),
        h('label', { class: 'field full' }, h('span', { class: 'lbl' }, 'Matcher 预算（matcherBudget，JSON）'), jsonIn(node, 'matcherBudget', () => { ed.dirty = true; drawBar(); }, 2))),
      h('p', { class: 'muted' }, `引擎的 Domain：${domains.join('、')}（由服务的 --profile 固定）。`)];
    }
    function runTab(node, type) {
      const m = monitor.data && monitor.data.nodes[node.id];
      const d = ed.dep != null ? S.deployments.get(ed.dep) : null;
      if (!d) return [empty('选择一个部署以查看此节点的运行数据。')];
      const out = [];
      out.push(m ? h('div', { class: 'mstats' },
        [['状态', root.FEDom.STATE_ZH[d.progress.state] || d.progress.state], ['Activations/s', C.fmtRate(m.activationsRate)], ['错误', String(m.errors)],
          ['P50', C.fmtNs(m.p50Ns)], ['P95', C.fmtNs(m.p95Ns)], ['P99', C.fmtNs(m.p99Ns)],
          ['输入', C.fmtCount(m.inputs)], ['输出', C.fmtCount(m.outputs)], ['在途', String(m.inFlight)]].map(([k, v]) => h('div', null, h('b', null, v), h('span', null, k))))
        : h('p', { class: 'muted' }, '等待指标…'));
      if (m) out.push(kv([['Domain', m.domain], ['Activations', C.fmtCount(m.activations)], ['最大时延', C.fmtNs(m.latency.maxNs)]]));
      // Deadline Hint (FR-QOS-003): activations that started after their deadline and what the miss policy did.
      if (m && m.deadline && m.deadline.activations > 0) {
        const dl = m.deadline;
        out.push(kv([['截止时间', `${C.fmtCount(dl.misses)} / ${C.fmtCount(dl.activations)} 超期 · 丢弃 ${C.fmtCount(dl.drops)} · 降级 ${C.fmtCount(dl.degraded)} · 最大超期 ${C.fmtNs(dl.maxLatenessNs)}`]]));
      }
      // Warmup report (FR-NODE-014): what the node said about its warmup() while the deployment was created.
      if (m && m.warmup) {
        const w = C.warmupView(m.warmup);
        out.push(kv([['预热（Warmup）', w.state === 'Unknown' ? '节点未上报预计耗时或进度' : h('span', null, w.label, w.text ? ` · ${w.text}` : '')]]));
      }
      // Thread Service threads (FR-NODE-023) with the placement each applied (FR-CPU-005).
      const threads = m && m.threads ? m.threads : [];
      out.push(h('div', { class: 'sub blk' }, h('div', { class: 'h' }, h('h3', null, '线程'), h('span', { class: 'grow' }),
        m ? h('span', { class: 'muted mono' }, `Thread Service ${threads.length} 运行 · 累计 ${m.threadsStarted || 0}`) : null),
      kv(threadRows(type)),
      threads.length ? kv(threads.map(t => [h('span', { class: 'mono' }, t.name),
        `${t.cpu.effectivePlacement} · Effective ${t.cpu.effective.length ? t.cpu.effective.join(',') : '—（平台不可查询或 Automatic）'} · QoS ${t.cpu.effectiveQos} · ${t.runScoped ? '本次运行' : '实例生命周期'}${t.predatesUpdate ? ' · 早于 Domain 更新，保留旧放置' : ''}`])) : null));
      // Transport of a node run by a process plugin or a remote host (FR-OBS-006).
      if (m && m.transport) {
        out.push(h('div', { class: 'sub blk' }, h('div', { class: 'h' }, h('h3', null, '传输'), h('span', { class: 'grow' }),
          h('span', { class: 'muted mono' }, '同一插件或对端的节点共享')), kv(transportRows(m.transport))));
      }
      // Parameter provenance (FR-WEB-051) and a config transaction for runtime parameters.
      const prov = h('div', { class: 'blk' }, h('p', { class: 'muted' }, '读取参数来源…'));
      out.push(h('div', { class: 'sub blk' }, h('div', { class: 'h' }, h('h3', null, '参数来源'), h('span', { class: 'grow' }), h('span', { class: 'muted mono' }, `Epoch ${d.progress.configEpoch}`)), prov));
      const key = `${d.id}:${node.id}:${d.progress.configEpoch}`;
      const fill = list => {
        if (!list.length) { replace(prov, empty('无参数。')); return; }
        const tx = {};
        const commit = btn('提交配置事务', {
          cls: 'sm primary', perm: 'configure', on: async () => {
            if (!Object.keys(tx).length) { toast('没有修改', 'warn'); return; }
            const r = await call('deployments.config', { id: d.id, expectedEpoch: d.progress.configEpoch, set: { [node.id]: tx } }, '提交配置事务');
            toast(`已提交，Config Epoch ${r.epoch}（${r.mode}）`);
            provCache.delete(key);
            await App.refreshDeployment(d.id);
          },
        });
        replace(prov, list.map(p => {
          const layers = [['TypeDefault', 'Default', p.defaultValue], ['Graph', 'Graph', p.graphValue], ['Deployment', 'Profile', p.deploymentValue], ['Run', 'Run', p.runValue], ['Runtime', 'Runtime', p.runtimeValue]];
          const editable = p.updateMode !== 'Cold' && !p.sensitive;
          let input = null;
          if (editable) {
            input = h('input', { class: 'inp num val', placeholder: JSON.stringify(p.current) });
            input.addEventListener('change', () => {
              const v = input.value.trim();
              if (v === '') { delete tx[p.param]; return; }
              try { tx[p.param] = JSON.parse(v); } catch (_) { tx[p.param] = v; }
              input.classList.add('changed');
            });
            gate(input, 'configure');
          }
          return h('div', { class: 'prm' }, h('div', { class: 'top1' }, h('span', { class: 'name' }, p.param), h('span', { class: `mode ${p.updateMode}` }, p.updateMode),
            h('span', { class: 'grow' }), input || h('span', { class: 'mono' }, p.sensitive ? '[REDACTED]' : JSON.stringify(p.current))),
          h('div', { class: 'chain' }, layers.map(([src, label, v]) => h('span', { class: `${v != null ? 'set' : 'na'}${p.source === src ? ' win' : ''}` }, label, h('b', null, v == null ? '—' : JSON.stringify(v))))));
        }), h('div', { class: 'inline' }, commit, h('span', { class: 'muted' }, 'Hot/Warm 参数按 expected Epoch 原子提交（FR-CONFIG-020）')));
      };
      if (provCache.has(key)) fill(provCache.get(key));
      else call('deployments.provenance', { id: d.id, node: node.id }, null).then(list => { provCache.set(key, list); fill(list); }).catch(e => replace(prov, empty(`无法读取：${e.message}`)));
      // Operation (FR-WEB-051).
      const opName = h('input', { class: 'inp', placeholder: 'Operation 名称' });
      const opArgs = h('input', { class: 'inp', placeholder: '参数 JSON（可选）' });
      const opOut = h('div');
      out.push(h('div', { class: 'sub blk' }, h('h3', null, 'Operation'), h('div', { class: 'inline' }, opName, opArgs,
        btn('调用', {
          cls: 'sm', perm: 'operate', on: async () => {
            let args;
            try { args = opArgs.value.trim() ? JSON.parse(opArgs.value) : undefined; } catch (_) { toast('参数需要 JSON', 'warn'); return; }
            const r = await call('deployments.operation', Object.assign({ id: d.id, node: node.id, operation: opName.value.trim() }, args === undefined ? {} : { args }), 'Operation');
            replace(opOut, h('pre', { class: 'log' }, JSON.stringify(r, null, 1)));
          },
        })), opOut));
      // Recent events of the node (FR-WEB-051 logs).
      const evs = S.events.filter(e => e.node === node.id).slice(-20).reverse();
      out.push(h('div', { class: 'sub blk' }, h('h3', null, '最近事件'), evs.length ? h('div', { class: 'log' }, evs.map(e => h('div', { class: e.severity === 'ERROR' ? 'e' : e.severity === 'WARN' ? 'w' : '' }, `${e.sequence} ${e.kind} ${e.message}`))) : empty('无')));
      return out;
    }
    function edgeInspector(key) {
      const e = ed.doc.edges.find(x => C.edgeKey(x) === key);
      if (!e) return summary();
      const m = monitor.data && monitor.data.edges[key];
      e.options = e.options || {};
      const commit = () => { if (!Object.keys(e.options).length) delete e.options; ed.dirty = true; drawBar(); e.options = e.options || {}; };
      const crossing = canvas.crossing.get(key);
      const transport = crossing ? edgeTransport(crossing) : null;
      const body = h('div', { class: 'ibody' },
        kv([['从', h('span', { class: 'mono' }, e.from)], ['到', h('span', { class: 'mono' }, e.to)], ['边界', (() => {
          const cross = canvas.crossing.get(key);
          if (!cross) return ed.report ? '进程内 · 零拷贝' : '—（保存后由编译报告给出）';
          return `${cross.hosting === 'remote' ? `网络 · ${cross.location}` : `IPC · ${cross.location}`} · 序列化并复制 Payload`;
        })()], ...(transport ? [['传输', transport]] : [])]),
        m ? h('div', { class: 'mstats' }, [['速率', C.fmtRate(m.pushedRate)], ['队列', `${m.depth}/${m.maxPackets}`], ['峰值', String(m.peakDepth)],
          ['丢弃/s', C.fmtRate(m.droppedRate)], ['Spill', String(m.spilled)], ['背压', `${(m.backpressureRate / 1e7).toFixed(1)}%`]].map(([k, v]) => h('div', null, h('b', null, v), h('span', null, k)))) : null,
        h('div', { class: 'fields' },
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, '满队列策略'), selIn(e.options, 'policy', QUEUE, commit, 'Block')),
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, 'Packet 上限'), numIn(e.options, 'maxPackets', commit)),
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, '字节上限'), numIn(e.options, 'maxBytes', commit)),
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, '采样间隔'), numIn(e.options, 'sampleEvery', commit))));
      if (ed.mode === 'edit' && !readonly()) body.append(h('div', { class: 'sub' }, btn('删除边', { cls: 'danger sm', icon: 'x', on: removeSelected })));
      if (readonly()) lockAll(body, '只读');
      return [h('header', null, h('h2', null, '边'), h('p', { class: 'muted mono' }, key)), body];
    }

    /* drawer: validation, events and the recording timeline */
    let drawerTab = ed.mode === 'record' ? 'timeline' : 'diag';
    let timeline = null;
    let evCnt = null;  // The 事件 tab's count, kept current while another tab is shown.
    let recCnt = null;  // The 时间线 tab's REC badge, likewise.
    const showRec = () => { recCnt.hidden = !(S.recording && S.recording.active); };
    const graphEvents = () => S.events.filter(e => e.graph === name);
    const tlHost = h('div', { class: 'tlhost' });
    function drawDrawer(tab, recording) {
      if (tab) drawerTab = tab;
      const diag = ed.diag;
      const evs = graphEvents().slice(-200).reverse();
      evCnt = h('span', { class: 'cnt' }, String(evs.length));
      recCnt = h('span', { class: 'cnt crit' }, 'REC');
      showRec();
      const bar = h('div', { class: 'dbar', role: 'tablist' },
        h('button', { type: 'button', class: 'tab', role: 'tab', 'aria-selected': String(drawerTab === 'diag'), onclick: () => drawDrawer('diag') }, '校验 / 资源检查',
          diag ? h('span', { class: `cnt ${diag.errors ? 'crit' : ''}` }, String(diag.errors + diag.warnings)) : null),
        h('button', { type: 'button', class: 'tab', role: 'tab', 'aria-selected': String(drawerTab === 'events'), onclick: () => drawDrawer('events') }, '事件', evCnt),
        h('button', { type: 'button', class: 'tab', role: 'tab', 'aria-selected': String(drawerTab === 'timeline'), onclick: () => drawDrawer('timeline') }, icon('tl'), '时间线', recCnt),
        ed.mode === 'debug' ? h('button', { type: 'button', class: 'tab', role: 'tab', 'aria-selected': String(drawerTab === 'payload'), onclick: () => drawDrawer('payload') }, 'Payload Viewer') : null,
        h('span', { class: 'grow' }));
      const body = h('div', { class: 'dbody' });
      drawer.classList.toggle('tall', drawerTab === 'timeline' || drawerTab === 'payload');
      if (drawerTab === 'payload') {
        body.append(dbg.viewer());
      } else if (drawerTab === 'timeline') {
        if (!timeline) timeline = new App.Timeline.Timeline(tlHost, { source: recording || '' });
        else if (recording !== undefined) timeline.load(recording);
        body.append(tlHost);
      } else if (drawerTab === 'diag') {
        body.append(App.diagnostics(diag, d => {
          const mm = /nodes\[(\d+)\]/.exec(d.path);
          const node = mm && ed.doc.nodes[Number(mm[1])];
          if (node) { canvas.center(node.id); canvas.cb.select({ kind: 'node', id: node.id }); }
        }));
      } else {
        body.append(evs.length ? h('div', { class: 'log flat' }, evs.map(e => h('div', { class: e.severity === 'ERROR' ? 'e' : e.severity === 'WARN' ? 'w' : '' }, `${e.sequence}  ${e.kind}  ${e.node || ''}  ${e.message}`))) : empty('此 Graph 还没有事件。'));
      }
      replace(drawer, bar, body);
    }

    App.onLive = () => {
      if (ed.mode === 'monitor') { drawBar(); if (!ed.sel) drawInspector(true); }
      if (ed.mode === 'debug') { if (!insp.contains(document.activeElement)) drawBar(); dbg.liveTick(); }
      if (drawerTab === 'events') drawDrawer();
      else evCnt.textContent = String(Math.min(graphEvents().length, 200));
      showRec();
      if (drawerTab === 'timeline' && timeline) timeline.liveTick();
    };
    canvas.setGraph(ed.doc, S.types, { readonly: readonly() });
    // Large graphs start collapsed by group so the first frame stays light.
    if (ed.doc.nodes.length > 150) canvas.collapseAll(true);
    canvas.setSearch(search.value);
    drawBar(); drawLib(); drawInspector(); drawDrawer();
    requestAnimationFrame(() => canvas.fit());
    loadReport();
    if (ed.mode === 'monitor') monitor.watch(ed.dep);
    if (ed.mode === 'record') { canvas.setRecord(App.Recording.keys(name)); pollRecording(); }
    if (ed.mode === 'debug') { canvas.setDebug(C.debugMarks(null)); debugTarget(ed.dbgT); }
  };

  /* ---------- Run Plan editor ---------- */

  const PHASES = ['Prepare', 'Main', 'Finalize', 'Cleanup'];
  const BINDING_KINDS = ['Value', 'Artifact', 'Packets'];
  App.views.runplan = async function (el) {
    const plans = docsOf('runplan');
    const name = S.arg;
    if (!name) {
      if (!plans.length) { replace(el, h('div', { class: 'page' }, h('h1', null, 'Run Plan'), empty('还没有 Run Plan。在工作空间新建一个。'))); return; }
      go('runplan', plans[0].name);
      return;
    }
    const info = docInfo('runplan', name);
    const loaded = await loadDoc('runplan', name, 0);
    const doc = loaded.doc;
    doc.graphs = doc.graphs || [];
    doc.phases = doc.phases || [];
    doc.bindings = doc.bindings || [];
    const st = { sel: (doc.phases.find(p => p.kind === 'Main') || doc.phases[0] || { kind: 'Main' }).kind, dirty: false, json: false, diag: null };
    const ro = !can('publish');
    const main = h('div', { class: 'page' });
    const side = h('aside', { class: 'insp', 'aria-label': '阶段策略' });
    replace(el, h('div', { class: 'rp' }, main, side));

    const phase = k => doc.phases.find(p => p.kind === k);
    const graphName = entry => entry.file ? String(entry.file).replace(/^.*[\\/]/, '').replace(/\.json$/, '') : entry.name;
    const dirty = () => { st.dirty = true; draw(); };
    function useGraph(p, g) {
      p.graph = g;
      if (g && !doc.graphs.some(e => graphName(e) === g)) doc.graphs.push({ file: `${g}.json` });
      // Drop references no phase uses.
      doc.graphs = doc.graphs.filter(e => doc.phases.some(x => x.graph === graphName(e)));
    }
    // Live type check of a binding (FR-WEB-011): the source must be declared by the
    // producing phase with the binding's type.
    function bindingCheck(b) {
      const from = phase(b.from), to = phase(b.to);
      if (!from) return [false, `阶段 ${b.from} 不存在`];
      if (!to) return [false, `阶段 ${b.to} 不存在`];
      if (PHASES.indexOf(b.from) >= PHASES.indexOf(b.to) && b.to !== 'Cleanup') return [false, '只能绑定到后续阶段'];
      const o = from.options || {};
      if (b.kind === 'Value') {
        const decl = (o.values || []).find(v => v.key === b.source);
        if (!decl) return [false, `${b.from} 未声明值 ${b.source}`];
        if ((decl.type || 'String') !== (b.valueType || 'String')) return [false, `类型不符：${decl.type || 'String'} → ${b.valueType || 'String'}`];
        return [true, `${decl.type || 'String'}`];
      }
      if (b.kind === 'Artifact') {
        const decl = (o.artifacts || []).find(a => a.name === b.source);
        if (!decl) return [false, `${b.from} 未声明 Artifact ${b.source}`];
        if (b.artifactType && decl.type !== b.artifactType) return [false, `类型不符：${decl.type} → ${b.artifactType}`];
        return [true, decl.type];
      }
      return [true, 'Packets'];
    }
    function phaseCard(k) {
      const p = phase(k);
      if (!p) {
        return h('div', { class: 'phase add' }, h('div', { class: 'ph-h' }, h('span', { class: 'ph-name' }, k), h('span', { class: 'grow' })),
          btn(`添加 ${k}`, { cls: 'sm', icon: 'plus', perm: 'publish', on: () => { doc.phases.push({ kind: k, graph: '' }); doc.phases.sort((a, b) => PHASES.indexOf(a.kind) - PHASES.indexOf(b.kind)); st.sel = k; dirty(); } }));
      }
      const o = p.options || {};
      return h('div', { class: `phase${st.sel === k ? ' sel' : ''}`, role: 'button', tabindex: '0', onclick: () => { st.sel = k; draw(); } },
        h('div', { class: 'ph-h' }, h('span', { class: 'ph-name' }, k), h('span', { class: 'grow' }), h('span', { class: 'mono muted' }, o.mode || 'FiniteBatch')),
        kv([['Graph', h('span', { class: 'mono' }, p.graph || '未选择')], ['超时', o.timeoutNs ? C.fmtNs(o.timeoutNs) : '无'],
          ['重试', `${o.maxRetries || 0} 次`], o.skipIf ? ['跳过条件', `${o.skipIf.length} 条`] : null,
          k === 'Cleanup' ? ['触发', o.cleanupTrigger || 'OnFailure'] : null, k === 'Main' && o.freeze ? ['冻结', 'Barrier 冻结'] : null, k === 'Main' && o.deviceTemplate ? ['设备模板', h('span', { class: 'mono' }, o.deviceTemplate)] : null]));
    }
    function draw() {
      const ta = h('textarea', { class: 'inp json', spellcheck: 'false', 'aria-label': 'Run Plan JSON' });
      ta.value = JSON.stringify(doc, null, 2);
      ta.addEventListener('change', () => {
        try {
          const v = JSON.parse(ta.value);
          for (const k of Object.keys(doc)) delete doc[k];
          Object.assign(doc, v);
          doc.graphs = doc.graphs || []; doc.phases = doc.phases || []; doc.bindings = doc.bindings || [];
          st.dirty = true;
        } catch (e) { toast(`JSON 无效：${e.message}`, 'err'); }
      });
      const bindRows = doc.bindings.map((b, i) => {
        const [ok, why] = bindingCheck(b);
        const upd = () => dirty();
        const kindSel = selIn(b, 'kind', BINDING_KINDS, upd);
        const src = h('input', { class: 'inp mono', value: b.source || '', 'aria-label': 'source' });
        src.addEventListener('change', () => { b.source = src.value.trim(); upd(); });
        const tgt = h('input', { class: 'inp mono', value: b.target || '', 'aria-label': 'target' });
        tgt.addEventListener('change', () => { b.target = tgt.value.trim(); upd(); });
        const typeCtl = b.kind === 'Artifact' ? (() => { const t = h('input', { class: 'inp mono', value: b.artifactType || '', placeholder: 'artifactType' }); t.addEventListener('change', () => { b.artifactType = t.value.trim(); upd(); }); return t; })()
          : b.kind === 'Packets' ? h('span', { class: 'muted' }, '—') : selIn(b, 'valueType', ['Bool', 'Int', 'Double', 'String'], upd, 'String');
        return h('tr', null, h('td', null, kindSel), h('td', null, selIn(b, 'from', PHASES, upd)), h('td', null, src), h('td', null, selIn(b, 'to', PHASES, upd)), h('td', null, tgt), h('td', null, typeCtl),
          h('td', { title: why }, h('span', { class: ok ? 'ico-good' : 'ico-crit' }, icon(ok ? 'ok' : 'crit')), h('span', { class: 'muted' }, ` ${why}`)),
          h('td', { class: 'r' }, btn('', { icon: 'x', cls: 'sm icon ghost', title: '删除', perm: 'publish', on: () => { doc.bindings.splice(i, 1); dirty(); } })));
      });
      replace(main,
        h('div', { class: 'phead' }, h('div', null, h('h1', null, `Run Plan · ${name}`),
          h('div', { class: 'meta' }, h('span', null, info && info.current ? `当前 r${info.current}` : '未发布'), h('span', null, info && info.hasDraft ? '有草稿' : '无草稿'), st.dirty ? h('span', { class: 'chip add' }, '未保存') : null)),
        h('div', { class: 'actions' },
          select(plans.map(p => p.name), name, { 'aria-label': 'Run Plan', onchange: e => go('runplan', e.target.value) }),
          btn(st.json ? '表单' : 'JSON', { on: () => { st.json = !st.json; draw(); } }),
          btn('保存草稿', { perm: 'publish', on: async () => { if (!await App.saveDraft('runplan', name, () => doc, loaded)) return; st.dirty = false; draw(); } }),
          btn('校验', { on: async () => { st.diag = await App.validate('runplan', name); draw(); } }),
          btn('发布…', { cls: 'primary', icon: 'pub', on: () => go('publish', name, { kind: 'runplan' }) }))),
        st.json ? ta : [
          h('div', { class: 'sect first' }, h('header', null, h('h2', null, '阶段流程（FR-WEB-010）')),
            h('div', { class: 'pflow' }, ['Prepare', 'Main', 'Finalize'].map(phaseCard), h('span', { class: 'arr a1' }), h('span', { class: 'arr a2' })),
            h('div', { class: 'cleanup-lane' }, h('div', { class: 'lane-note' }, '失败、取消或按 cleanupTrigger 执行'), phaseCard('Cleanup'))),
          h('div', { class: 'sect' }, h('header', null, h('h2', null, 'Phase Binding（FR-WEB-011）'), h('span', { class: 'grow' }),
            btn('添加绑定', { cls: 'sm', icon: 'plus', perm: 'publish', on: () => { doc.bindings.push({ kind: 'Value', from: 'Prepare', source: '', to: 'Main', target: '' }); dirty(); } })),
          doc.bindings.length ? h('div', { class: 'tscroll' }, h('table', { class: 't bind' },
            h('thead', null, h('tr', null, ['类别', '来源阶段', 'source', '目标阶段', 'target', '类型', '类型校验', ''].map(x => h('th', null, x)))),
            h('tbody', null, bindRows))) : empty('没有绑定。')),
          h('div', { class: 'sect' }, h('header', null, h('h2', null, '校验')), App.diagnostics(st.diag))]);
      drawSide();
      if (ro) lockAll(main, '需要「发布」权限');
    }
    function drawSide() {
      const p = phase(st.sel);
      if (!p) { replace(side, h('header', null, h('h2', null, st.sel), h('p', { class: 'muted' }, '此阶段未定义。'))); return; }
      p.options = p.options || {};
      const o = p.options;
      const upd = () => { if (!Object.keys(o).length) delete p.options; dirty(); p.options = p.options || {}; };
      const gSel = select([['', '（选择 Graph）'], ...docsOf('graph').map(d => [d.name, `${d.name}${d.current ? ` r${d.current}` : '（未发布）'}`])], p.graph || '', { 'aria-label': 'Graph' });
      gSel.addEventListener('change', () => { useGraph(p, gSel.value); dirty(); });
      const chk = (key, label) => { const c = h('input', { type: 'checkbox', checked: !!o[key] }); c.addEventListener('change', () => { if (c.checked) o[key] = true; else delete o[key]; upd(); }); return h('label', { class: 'chk' }, c, label); };
      // Main's deviceTemplate: a device template of its graph (read once per graph).
      if (st.sel === 'Main' && p.graph && st.tplGraph !== p.graph) {
        const g = p.graph;
        st.tplGraph = g; st.tplDoc = null;
        loadDoc('graph', g, 0).then(r => { if (st.tplGraph === g) { st.tplDoc = r.doc; drawSide(); } }).catch(() => {});
      }
      const tplSel = select([['', '（无：按 Graph 文档的设备运行）'], ...C.deviceTemplateChoices(st.tplDoc, o.deviceTemplate).map(id => [id, id])], o.deviceTemplate || '', { 'aria-label': '设备模板' });
      tplSel.addEventListener('change', () => { if (tplSel.value) o.deviceTemplate = tplSel.value; else delete o.deviceTemplate; upd(); });
      replace(side, h('header', null, h('h2', null, `${st.sel} 策略`), h('p', { class: 'muted' }, 'FR-WEB-012：超时、重试、跳过条件、异步 Finalize 与 Cleanup 规则')),
        h('div', { class: 'ibody' },
          h('div', { class: 'fields' },
            h('label', { class: 'field full' }, h('span', { class: 'lbl' }, 'Graph'), gSel),
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, '运行模式'), selIn(o, 'mode', RUN_MODES, upd, 'FiniteBatch')),
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, '超时 ns'), numIn(o, 'timeoutNs', upd)),
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, '最大重试'), numIn(o, 'maxRetries', upd)),
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, '重试间隔 ns'), numIn(o, 'retryDelayNs', upd)),
            h('label', { class: 'field' }, h('span', { class: 'lbl' }, '最多输出 Packet'), numIn(o, 'maxOutputPackets', upd)),
            st.sel === 'Cleanup' ? h('label', { class: 'field' }, h('span', { class: 'lbl' }, 'Cleanup 触发'), selIn(o, 'cleanupTrigger', ['OnFailure', 'Always'], upd, 'OnFailure')) : null,
            st.sel === 'Main' ? h('label', { class: 'field' }, h('span', { class: 'lbl' }, '设备模板（Prepare 提供设备）'), tplSel) : null,
            h('div', { class: 'field full' }, chk('repeatable', '可重复执行（允许重试）'), st.sel === 'Main' ? chk('freeze', 'Barrier 冻结（两阶段冻结后导出 Artifact）') : null),
            h('label', { class: 'field full' }, h('span', { class: 'lbl' }, '跳过条件 skipIf（JSON 数组）'), jsonIn(o, 'skipIf', upd, 3)),
            h('label', { class: 'field full' }, h('span', { class: 'lbl' }, '声明的值 values（JSON 数组）'), jsonIn(o, 'values', upd, 3)),
            h('label', { class: 'field full' }, h('span', { class: 'lbl' }, '声明的 Artifact（JSON 数组）'), jsonIn(o, 'artifacts', upd, 3))),
          btn(`删除 ${st.sel} 阶段`, { cls: 'danger sm', icon: 'x', perm: 'publish', on: () => { doc.phases = doc.phases.filter(x => x !== p); useGraph({}, ''); st.sel = 'Main'; dirty(); } }),
          h('div', { class: 'sub blk' }, h('h3', null, '启动 Run'), App.runStarter(name))));
      if (ro) lockAll(side, '需要「发布」权限');
    }
    draw();
  };

  // Profile / Run Config pickers and a start button for a published Run Plan.
  App.runStarter = function (plan) {
    const prof = select([['', '（无 Profile）'], ...docsOf('deployment').filter(d => d.current).map(d => [d.name, d.name])], '', { 'aria-label': 'Deployment Profile' });
    const rc = select([['', '（无 Run Config）'], ...docsOf('runconfig').filter(d => d.current).map(d => [d.name, d.name])], '', { 'aria-label': 'Run Config' });
    const info = docInfo('runplan', plan);
    return h('div', { class: 'blk' }, h('div', { class: 'inline' }, prof, rc),
      btn('启动 Run', {
        cls: 'primary', icon: 'play', perm: 'operate', disabled: !(info && info.current), title: info && info.current ? null : '先发布 Run Plan',
        on: async () => {
          const args = { plan };
          if (prof.value) args.profile = prof.value;
          if (rc.value) args.runConfig = rc.value;
          const r = await call('runs.start', args, '启动 Run');
          toast(`Run #${r.id} 已启动`);
          go('run', 'plan-' + r.id);
        },
      }));
  };

  /* ---------- Deployment Profile & CPU (FR-WEB-030..032, 052) ---------- */

  App.views.deploy = async function (el) {
    const profiles = docsOf('deployment');
    const name = S.arg || (profiles[0] && profiles[0].name) || '';
    const st = { dom: S.query.domain || (S.info.domains[0] && S.info.domains[0].name), dirty: false, diag: null };
    let doc = null, loaded = null;
    if (name) { loaded = await loadDoc('deployment', name, 0); doc = loaded.doc; }
    const left = h('div', { class: 'page' });
    const right = h('aside', { class: 'insp', 'aria-label': 'Domain 检查器' });
    replace(el, h('div', { class: 'dp' }, left, right));
    const ro = !can('publish');
    let info = S.info;
    const hist = new Map();  // domain -> utilization per poll interval (C.intervalUtilization).
    const last = new Map();  // domain -> its previous sample {busyNs, workers, atMs}.
    const SPARK = 60;        // Samples kept: 2 minutes at one poll per 2 s.
    let timer = 0;
    const poll = async () => {
      try {
        info = await call('engine.info', {}, null);
        S.info = info;
        const atMs = performance.now();
        for (const d of info.domains) {
          const cur = { busyNs: d.busyNs, workers: d.workers, atMs };
          const v = C.intervalUtilization(last.get(d.name), cur);
          last.set(d.name, cur);
          if (v === null) continue;
          const list = hist.get(d.name) || [];
          list.push(v);
          if (list.length > SPARK) list.shift();
          hist.set(d.name, list);
        }
        drawDomains(); drawTopo(); drawSide();
        // Another client's domains.update (a DomainUpdated event): the form starts over.
        const d = info.domains.find(x => x.name === st.dom);
        if (st.upd && d && st.updKey !== domainKey(d) && !updHost.contains(document.activeElement)) { st.upd = null; drawUpdate(); }
      } catch (_) { /* offline: keep the last values */ }
      timer = setTimeout(poll, 2000);
    };
    App.onLeave = () => clearTimeout(timer);

    const profileHost = h('div');
    const topoHost = h('div');
    const domHost = h('div');
    const updHost = h('div');
    replace(left,
      h('div', { class: 'phead' }, h('div', null, h('h1', null, '部署与 CPU'),
        h('div', { class: 'meta' }, h('span', null, `拓扑来源 ${info.topology.source}`), h('span', null, `${info.topology.cpus.length} 个逻辑 CPU`)))),
      h('div', { class: 'sect first' }, h('header', null, h('h2', null, 'Execution Domain（引擎）')), domHost),
      h('div', { class: 'sect' }, h('header', null, h('h2', null, '在线调整 Domain'), h('span', { class: 'muted' }, 'domains.update：排空并暂停使用该 Domain 的运行，按新配置重启 Worker 后恢复')), updHost),
      h('div', { class: 'sect' }, h('header', null, h('h2', null, 'CPU 拓扑（FR-WEB-031）')), topoHost),
      h('div', { class: 'sect' }, h('header', null, h('h2', null, 'Deployment Profile（FR-WEB-030）')), profileHost));

    function drawDomains() {
      replace(domHost, h('div', { class: 'tscroll' }, h('table', { class: 't' },
        h('thead', null, h('tr', null, ['Domain', '放置', 'QoS', 'Worker', '利用率', '排队', '运行', '降级', ''].map((x, i) => h('th', { class: i >= 3 && i <= 6 ? 'r' : '' }, x)))),
        h('tbody', null, info.domains.map(d => h('tr', { class: `click${st.dom === d.name ? ' sel' : ''}`, onclick: () => { st.dom = d.name; st.upd = null; st.updResult = null; drawDomains(); drawTopo(); drawSide(); drawUpdate(); } },
          h('td', { class: 'mono' }, d.name), h('td', null, d.placement), h('td', null, d.qos), h('td', { class: 'r mono' }, String(d.workers)),
          h('td', { class: 'r mono' }, `${(d.utilization * 100).toFixed(0)}%`), h('td', { class: 'r mono' }, String(d.queued)), h('td', { class: 'r mono' }, String(d.running)),
          h('td', null, d.cpu.reasons.length || (d.memory && d.memory.reasons.length) ? h('span', { class: 'ico-warn' }, icon('warn')) : h('span', { class: 'muted' }, '—')),
          h('td', null, d.cpu.effectivePlacement !== d.placement ? h('span', { class: 'chip' }, `生效 ${d.cpu.effectivePlacement}`) : null)))))));
    }
    function drawTopo() {
      const t = info.topology;
      const d = info.domains.find(x => x.name === st.dom);
      const req = new Set(d ? d.cpu.requested : []), eff = new Set(d ? d.cpu.effective : []), res = new Set(d ? d.cpu.resolved : []);
      // Package -> NUMA node -> physical core -> logical CPUs.
      const nodes = new Map();
      for (const c of t.cpus) {
        const key = `${c.package}:${c.numaNode}`;
        if (!nodes.has(key)) nodes.set(key, { pkg: c.package, numa: c.numaNode, cores: new Map() });
        const cores = nodes.get(key).cores;
        if (!cores.has(c.core)) cores.set(c.core, []);
        cores.get(c.core).push(c);
      }
      replace(topoHost, h('div', { class: 'topo' }, [...nodes.values()].map(n => h('div', { class: 'numa' },
        h('div', { class: 'h' }, h('b', null, `Package ${n.pkg}`), h('span', { class: 'muted' }, n.numa >= 0 ? `NUMA ${n.numa}` : 'NUMA 未知'), h('span', { class: 'grow' }),
          h('span', { class: 'muted' }, `${n.cores.size} 物理核`)),
        h('div', { class: 'cores' }, [...n.cores.entries()].map(([core, cpus]) => h('div', { class: `core${cpus.length === 1 ? ' single' : ''}` },
          h('div', { class: 'lbl' }, h('span', null, `C${core}`), h('span', null, cpus[0].coreClass === 'Performance' ? 'P' : cpus[0].coreClass === 'Efficiency' ? 'E' : '')),
          h('div', { class: 'lps' }, cpus.map(c => h('div', {
            class: `lp${req.has(c.id) ? ' req' : ''}${eff.has(c.id) ? ' eff' : ''}${res.has(c.id) && !eff.has(c.id) ? ' miss' : ''}${c.allowed ? '' : ' excl'}`,
            title: `CPU ${c.id} · core ${c.core} · ${c.coreClass}${c.llc >= 0 ? ` · LLC ${c.llc}` : ''}${c.allowed ? '' : ' · 不在进程允许集合内'}${d && d.cpu.currentCpu === c.id ? ' · 当前 Worker 所在' : ''}`,
          }, h('span', { class: 'id' }, String(c.id)), h('span', { class: 'code' }, d && d.cpu.currentCpu === c.id ? d.name.slice(0, 4) : '')))))))))),
      h('div', { class: 'legend static' }, h('span', null, h('i', { class: 'lp-k req' }), '请求'), h('span', null, h('i', { class: 'lp-k eff' }), '生效'),
        h('span', null, h('i', { class: 'lp-k miss' }), '解析但未生效'), h('span', null, h('i', { class: 'lp-k excl' }), '进程不可用')),
      t.notes.length ? h('p', { class: 'muted' }, t.notes.join('；')) : null);
    }
    // What the update form starts from: the domain's current settings.
    const domainKey = d => JSON.stringify([d.workers, d.placement, d.qos, d.onPlacementFailure, d.cpu.requested]);
    function drawUpdate() {
      const d = info.domains.find(x => x.name === st.dom);
      if (!d) { replace(updHost, empty('没有 Domain。')); return; }
      if (!st.upd) {
        st.upd = C.domainUpdateForm(d);
        st.updKey = domainKey(d);
      }
      const f = st.upd;
      const isDefault = d.name === 'default';
      const set = k => e => { f[k] = e.target.value; };
      const sel = (k, list, label, disabled) => h('label', { class: 'field' }, h('span', { class: 'lbl' }, label),
        select(list, f[k], { onchange: set(k), 'aria-label': label, disabled: disabled || null }));
      const txt = (k, label, attrs) => h('label', { class: 'field' }, h('span', { class: 'lbl' }, label),
        h('input', Object.assign({ class: 'inp mono', value: f[k], oninput: set(k), 'aria-label': label }, attrs || {})));
      const res = st.updResult;
      replace(updHost,
        h('div', { class: 'fields' },
          txt('workers', 'Worker', { inputmode: 'numeric' }), sel('qos', C.QOS, 'QoS'),
          sel('placement', C.PLACEMENTS, '放置', isDefault), txt('cpus', '逻辑 CPU', { placeholder: '如 0,1,2', disabled: isDefault || null }),
          sel('onPlacementFailure', C.PLACEMENT_FAILURE, '失败策略', isDefault), txt('timeoutS', '超时（秒，≤ 30）', { inputmode: 'numeric' })),
        h('p', { class: 'muted' }, isDefault ? 'default Domain 只能调整 Worker 数与 QoS。' : '整个 Domain 按表单替换（未填的字段取默认值）；低时延不能在线修改。macOS / iOS 不能绑定 CPU：Restrict / Prefer 在“失败策略 Fail”下会被拒绝且不做任何改变。'),
        h('div', { class: 'inline' },
          btn(`调整 ${d.name}`, { cls: 'primary', perm: 'configure', on: async () => {
            const args = C.domainUpdateArgs(f, d);
            if (args.error) { toast(args.error, 'warn'); return; }
            const ok = await confirmDialog({ title: `在线调整 Domain ${d.name}`, ok: '调整',
              warn: '使用该 Domain 的每个运行都会被排空并暂停，直到 Worker 按新配置重启；暂停期间不处理数据。',
              lines: [`Worker ${d.workers} → ${args.domain.workers} · 放置 ${d.placement} → ${args.domain.placement || d.placement} · QoS ${d.qos} → ${args.domain.qos}`,
                '运行没有在超时内排空则失败（DeadlineExceeded），什么也不改变。操作记入审计日志。'] });
            if (!ok) return;
            try {
              st.updResult = { ok: await call('domains.update', args, null) };
              st.upd = null;  // The form starts again from the new settings; a refusal keeps the edits.
              toast(`Domain ${d.name} 已调整`);
            } catch (e) {
              st.updResult = { error: `${e.code || ''}: ${e.message}` };
              report(e, '调整 Domain');
            }
            await App.refreshInfo();
            info = S.info;
            drawDomains(); drawTopo(); drawSide(); drawUpdate();
          } }),
          btn('重置表单', { on: () => { st.upd = null; drawUpdate(); } })),
        res && res.error ? h('p', { class: 'warnline' }, h('span', { class: 'ico-crit' }, icon('crit')), h('span', null, res.error)) : null,
        res && res.ok ? h('div', { class: 'tscroll' }, h('table', { class: 't' },
          h('thead', null, h('tr', null, ['', 'Worker', '放置', 'QoS', 'Requested', 'Effective'].map(x => h('th', null, x)))),
          h('tbody', null, [['调整前', res.ok.before], ['调整后', res.ok.after]].map(([k, m]) => h('tr', null, h('td', null, k), h('td', { class: 'mono' }, String(m.workers)),
            h('td', null, `${m.placement} → ${m.cpu.effectivePlacement}`), h('td', null, m.qos),
            h('td', { class: 'mono' }, m.cpu.requested.join(',') || '—'), h('td', { class: 'mono' }, m.cpu.effective.join(',') || '—'))))),
        h('p', { class: 'muted' }, `暂停了 ${res.ok.instances} 个 Graph 实例 ${C.fmtNs(res.ok.heldNs)}`), res.ok.after.cpu.reasons.map(r => h('p', { class: 'warnline' }, h('span', { class: 'ico-warn' }, icon('warn')), r))) : null);
      if (!can('configure')) lockAll(updHost, '需要「配置」权限');
    }
    function triState(d) {
      const chips = (list, other) => list.length ? h('div', { class: 'chips' }, list.map(c => h('span', { class: `chip mono${other && !other.includes(c) ? ' x' : ''}` }, String(c)))) : h('span', { class: 'muted' }, '全部 / 未限制');
      return h('div', { class: 'blk' }, h('h3', null, 'Requested / Resolved / Effective（FR-WEB-032）'),
        h('div', { class: 'tri' }, h('span', { class: 'lbl' }, 'Requested'), chips(d.cpu.requested),
          h('span', { class: 'lbl' }, 'Resolved'), chips(d.cpu.resolved),
          h('span', { class: 'lbl' }, 'Effective'), chips(d.cpu.effective)),
        d.cpu.reasons.length ? d.cpu.reasons.map(r => h('p', { class: 'warnline' }, h('span', { class: 'ico-warn' }, icon('warn')), r)) : h('p', { class: 'muted' }, '无差异原因。'),
        memoryHint(d));
    }
    // The domain's memory/NUMA hint (ExecutionDomainOptions::memory); per-pool Effective nodes
    // are in BufferPoolStats, per payload in the debugger.
    function memoryHint(d) {
      const m = d.memory;
      if (!m || m.numa === 'Any') return null;
      return h('div', null, h('h3', null, '内存 NUMA'),
        h('div', { class: 'tri' }, h('span', { class: 'lbl' }, 'Requested'),
          m.requested.length ? h('div', { class: 'chips' }, m.requested.map(n => h('span', { class: 'chip mono' }, `NUMA ${n}`))) : h('span', { class: 'muted' }, '无已知节点'),
          h('span', { class: 'lbl' }, '放置'), h('span', null, `${m.numa} · ${m.onFailure} → ${m.effectiveBinding}`)),
        m.reasons.map(r => h('p', { class: 'warnline' }, h('span', { class: 'ico-warn' }, icon('warn')), r)));
    }
    function drawSide() {
      const d = info.domains.find(x => x.name === st.dom);
      if (!d) { replace(right, empty('没有 Domain。')); return; }
      // Utilization per 2 s interval on a fixed 0..100 % scale over a fixed window (SPARK
      // samples), newest at the right; the box is stretched to the panel's width (the stroke
      // does not scale).
      const u = hist.get(d.name) || [];
      const peak = u.length ? Math.max(...u) : 0;
      const now = u.length ? u[u.length - 1] : null;
      const spark = s('svg', { viewBox: '0 0 120 24', preserveAspectRatio: 'none', class: 'spark', role: 'img',
        'aria-label': u.length ? `利用率，最近 ${u.length} 个样本，峰值 ${(peak * 100).toFixed(1)}%` : '利用率：还没有样本' },
      s('path', { class: 'grid', d: 'M0 0H120M0 12H120' }), s('path', { class: 'base', d: 'M0 24H120' }),
      s('path', { class: 'area', d: C.sparkPath(u, SPARK, 120, 24, true) }), s('path', { class: 'line', d: C.sparkPath(u, SPARK, 120, 24) }));
      replace(right, h('header', null, h('h2', { class: 'mono' }, d.name), h('p', { class: 'muted' }, 'Execution Domain 检查器（FR-WEB-052）')),
        h('div', { class: 'ibody' },
          kv([['放置', `${d.placement} → ${d.cpu.effectivePlacement}`], ['QoS', `${d.qos} → ${d.cpu.effectiveQos}`], ['Worker', String(d.workers)],
            ['低时延', d.lowLatency ? '是' : '否'], ['独占', d.dedicated ? '是' : '否'], ['当前 CPU', d.cpu.currentCpu >= 0 ? String(d.cpu.currentCpu) : '未知'],
            ['迁移', String(d.cpu.migrations)], ['降级', String(d.cpu.degradations)], ['亲和失败', String(d.cpu.affinityFailures)],
            ['Activations', C.fmtCount(d.activations)], ['排队 / 运行', `${d.queued} / ${d.running}`],
            ['最大排队时延', C.fmtNs(d.maxQueueLatencyNs)], ['最大执行时延', C.fmtNs(d.maxExecLatencyNs)]]),
          h('div', { class: 'blk' }, h('div', { class: 'h' }, h('h3', null, '利用率'), h('span', { class: 'grow' }),
            h('span', { class: 'mono', title: '最近 2 s 的忙碌时间 / (2 s × Worker 数)' }, now === null ? '—' : `${(now * 100).toFixed(1)}%`)),
            h('div', { class: 'sparkbox' }, spark, h('div', { class: 'sparkax mono' }, h('span', null, '100%'), h('span', null, '50%'), h('span', null, '0'))),
            h('p', { class: 'muted' }, `每 2 s 一个区间（忙碌时间 / 区间 × Worker 数），保留最近 2 分钟${u.length ? `；峰值 ${(peak * 100).toFixed(1)}%` : ''}。Domain 创建以来平均 ${(d.utilization * 100).toFixed(1)}%（表格中的利用率）。`)),
          triState(d)));
    }
    function drawProfile() {
      if (!doc) { replace(profileHost, empty('还没有 Deployment Profile。在工作空间新建一个。')); return; }
      doc.executionDomains = doc.executionDomains || [];
      const upd = () => { st.dirty = true; drawProfile(); };
      const rows = doc.executionDomains.map((d, i) => {
        d.cpus = d.cpus || {};
        const cpuIn = h('input', { class: 'inp mono', placeholder: '如 0,1,2', value: (d.cpus.logicalCpus || []).join(',') });
        cpuIn.addEventListener('change', () => { const v = cpuIn.value.split(',').map(x => x.trim()).filter(Boolean).map(Number); if (v.length && v.every(Number.isInteger)) d.cpus.logicalCpus = v; else delete d.cpus.logicalCpus; upd(); });
        const nameIn = h('input', { class: 'inp mono', value: d.name || '' });
        nameIn.addEventListener('change', () => { d.name = nameIn.value.trim(); upd(); });
        const low = h('input', { type: 'checkbox', checked: !!d.lowLatency });
        low.addEventListener('change', () => { if (low.checked) d.lowLatency = true; else delete d.lowLatency; upd(); });
        return h('tr', null, h('td', null, nameIn), h('td', null, numIn(d, 'workers', upd)), h('td', null, selIn(d, 'placement', ['Automatic', 'Prefer', 'Restrict'], upd, 'Automatic')),
          h('td', null, cpuIn), h('td', null, selIn(d.cpus, 'coreClass', ['Any', 'Performance', 'Efficiency'], upd)), h('td', null, numIn(d.cpus, 'numaNode', upd)),
          h('td', null, selIn(d, 'qos', ['Default', 'Background', 'Low', 'High'], upd)), h('td', null, selIn(d, 'onPlacementFailure', ['Fail', 'DegradeToPrefer', 'IgnoreWithWarning'], upd, 'Fail')),
          h('td', null, low), h('td', null, btn('', { icon: 'x', cls: 'sm icon ghost', title: '删除', perm: 'publish', on: () => { doc.executionDomains.splice(i, 1); upd(); } })));
      });
      const pSel = select(profiles.map(p => p.name), name, { 'aria-label': 'Profile' });
      pSel.addEventListener('change', () => go('deploy', pSel.value));
      replace(profileHost,
        h('div', { class: 'inline' }, pSel, st.dirty ? h('span', { class: 'chip add' }, '未保存') : null, h('span', { class: 'grow' }),
          btn('添加 Domain', { cls: 'sm', icon: 'plus', perm: 'publish', on: () => { doc.executionDomains.push({ name: `domain${doc.executionDomains.length + 1}`, workers: 1 }); upd(); } }),
          btn('保存草稿', { perm: 'publish', on: async () => { doc.executionDomains.forEach(d => { if (d.cpus && !Object.keys(d.cpus).length) delete d.cpus; }); if (!doc.executionDomains.length) delete doc.executionDomains; if (!await App.saveDraft('deployment', name, () => doc, loaded)) return; st.dirty = false; drawProfile(); } }),
          btn('校验', { on: async () => { st.diag = await App.validate('deployment', name); drawProfile(); } }),
          btn('发布', { cls: 'primary', perm: 'publish', on: async () => { await App.publishDoc('deployment', name); drawProfile(); } })),
        h('div', { class: 'tscroll' }, h('table', { class: 't dom' },
          h('thead', null, h('tr', null, ['名称', 'Worker', '放置', '逻辑 CPU', '核类型', 'NUMA', 'QoS', '失败策略', '低时延', ''].map(x => h('th', null, x)))),
          h('tbody', null, rows))),
        h('label', { class: 'field' }, h('span', { class: 'lbl' }, '参数覆盖 params（{节点: {参数: 值}}）'), jsonIn(doc, 'params', upd, 4)),
        h('p', { class: 'warnline' }, h('span', { class: 'ico-warn' }, icon('info')), '引擎的 Execution Domain 在服务启动时由 --profile 创建，之后只能用上面的“在线调整”修改；这里的 executionDomains 被校验并发布，作为下次启动服务时的配置，参数覆盖在部署时生效。'),
        App.diagnostics(st.diag));
      if (ro) lockAll(profileHost, '需要「发布」权限');
    }
    drawDomains(); drawTopo(); drawSide(); drawUpdate(); drawProfile();
    poll();
  };
})(window);
