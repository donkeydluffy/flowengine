/* FlowEngine Web Studio: application shell (sign-in, top bar, navigation, routing, live
   state) and the workspace and access views. Views of the editors (editors.js) and of
   publishing and running (operations.js) register themselves in App.views. */
'use strict';

(function (root) {
  const { h, clear, replace, icon, pill, toast, select, field, kv } = root.FEDom;
  const C = root.FECore;
  const Api = root.FEApi;

  const PERM_ZH = { read: '只读', operate: '操作', configure: '配置', publish: '发布', debug: '调试', admin: '管理员' };
  const KIND_ZH = { graph: 'Graph', runplan: 'Run Plan', deployment: 'Deployment Profile', runconfig: 'Run Config' };
  const EVENT_CAP = 1000;

  // Everything the views show. Documents, deployments and runs come from the service;
  // nothing here is authoritative.
  const S = {
    session: null, info: null, types: new Map(), docs: [],
    deployments: new Map(), runs: new Map(), recording: null,
    conn: { state: 'offline', seq: 0, snapshotAt: 0, offlineSince: 0, reason: '' },
    events: [], route: 'workspace', arg: '', query: {},
  };
  const App = { S, PERM_ZH, KIND_ZH, views: {}, live: null };

  /* ---------- helpers ---------- */

  const can = p => !!S.session && S.session.permissions.includes(p);
  // Disables `el` when the role lacks `perm` and says which permission it needs (FR-WEB-072).
  function gate(el, perm) {
    if (perm && !can(perm)) {
      el.disabled = true;
      el.title = `需要「${PERM_ZH[perm]}」权限（当前角色 ${S.session ? S.session.role : '—'}）`;
      el.classList.add('gated');
    }
    return el;
  }
  // btn('保存', {on, icon, cls, perm, title}).
  function btn(label, o) {
    const opt = o || {};
    const b = h('button', { type: 'button', class: `btn ${opt.cls || ''}`, title: opt.title || null, 'aria-label': label ? null : opt.title },
      opt.icon ? icon(opt.icon) : null, label ? h('span', null, label) : null);
    if (opt.on) {
      b.addEventListener('click', async () => {
        if (b.disabled) return;
        b.disabled = true;
        try {
          await opt.on(b);
        } catch (e) {
          // Command failures were reported (toast); anything else is a bug worth the console.
          if (!(e instanceof Api.ApiError)) console.error(e);
        } finally { if (b.isConnected && !b.classList.contains('gated')) b.disabled = !!opt.disabled; }
      });
    }
    if (opt.disabled) b.disabled = true;
    return gate(b, opt.perm);
  }
  function report(e, what) {
    const msg = e && e.code ? `${e.code}: ${e.message}` : String(e && e.message || e);
    if (e && e.status === 403) toast(`${what}被拒绝 — ${msg}（当前角色 ${S.session ? S.session.role : '—'}）`, 'err');
    else toast(`${what}失败 — ${msg}`, 'err');
  }
  // Runs a command; reports and rethrows failures.
  async function call(command, args, what) {
    try { return await Api.call(command, args); } catch (e) { if (what !== null) report(e, what || command); throw e; }
  }
  const fmtTime = ns => ns ? new Date(Number(ns) / 1e6).toLocaleString('zh-CN', { hour12: false }) : '—';
  const fmtClock = ms => new Date(ms).toLocaleTimeString('zh-CN', { hour12: false });
  const docsOf = kind => S.docs.filter(d => d.kind === kind);
  const docInfo = (kind, name) => S.docs.find(d => d.kind === kind && d.name === name);
  const go = (route, arg, query) => {
    const q = query ? '?' + new URLSearchParams(query).toString() : '';
    location.hash = `#/${route}${arg ? '/' + encodeURIComponent(arg) : ''}${q}`;
  };
  function pager(state, total, onChange) {
    return h('div', { class: 'pager' },
      btn('', { icon: 'left', cls: 'sm icon', title: '上一页', disabled: state.page <= 0, on: () => onChange(state.page - 1) }),
      h('span', { class: 'mono muted' }, `${state.page + 1} / ${state.pages}`),
      btn('', { icon: 'right', cls: 'sm icon', title: '下一页', disabled: state.page >= state.pages - 1, on: () => onChange(state.page + 1) }),
      total != null ? h('span', { class: 'muted' }, `共 ${total} 条`) : null);
  }
  const empty = text => h('p', { class: 'muted empty' }, text);

  Object.assign(App, { can, gate, btn, report, call, fmtTime, fmtClock, docsOf, docInfo, go, pager, empty });

  /* ---------- live state ---------- */

  async function refreshDocs() {
    try { S.docs = await Api.call('documents.list'); } catch (_) { /* reported by the caller's view */ }
  }
  async function refreshDeployment(id) {
    try {
      const d = await Api.call('deployments.get', { id });
      S.deployments.set(d.id, d);
    } catch (e) {
      if (e.status === 404) S.deployments.delete(id);
    }
    liveChanged();
  }
  async function refreshRun(id) {
    try {
      const r = await Api.call('runs.get', { id });
      S.runs.set(r.id, r);
    } catch (_) { /* gone */ }
    liveChanged();
  }
  // recording.status after a Recording event: started, stopped or stopped by itself
  // elsewhere (another client, the CLI, an overflow or a full disk).
  async function refreshRecording() {
    try { S.recording = await Api.call('recording.status'); } catch (_) { /* the next resync */ }
    liveChanged();
  }
  // engine.info after a DomainUpdated event: the domains' workers, placement and CPU sets.
  async function refreshInfo() {
    try { S.info = await Api.call('engine.info'); } catch (_) { /* the next resync */ }
    liveChanged();
  }
  App.refreshDocs = refreshDocs;
  App.refreshInfo = refreshInfo;
  App.refreshDeployment = refreshDeployment;

  let liveTimer = 0;
  // Views register a refresher in App.onLive; it runs at most every 250 ms.
  function liveChanged() {
    if (liveTimer) return;
    liveTimer = setTimeout(() => {
      liveTimer = 0;
      updateTop();
      if (App.onLive) App.onLive();
    }, 250);
  }
  App.liveChanged = liveChanged;

  const pending = new Set();
  function onEvent(ev) {
    S.conn.seq = ev.sequence;
    S.events.push(ev);
    if (S.events.length > EVENT_CAP) S.events.splice(0, S.events.length - EVENT_CAP);
    // A Debug event can change a run's debug-tainted mark and held stops (progress).
    if (ev.kind === 'RunStateChanged' || ev.kind === 'ConfigCommitted' || ev.kind === 'Debug') {
      // A run of a deployment this client has not seen (created by another client).
      if (![...S.deployments.values()].some(d => d.progress && d.progress.runId === ev.runId) && !pending.has('list')) {
        pending.add('list');
        setTimeout(() => {
          pending.delete('list');
          Api.call('deployments.list').then(list => { S.deployments = new Map(list.map(d => [d.id, d])); liveChanged(); }).catch(() => {});
        }, 300);
      }
      for (const d of S.deployments.values()) {
        if (d.progress && d.progress.runId === ev.runId) {
          if (ev.runState) d.progress.state = ev.runState;
          if (!pending.has('d' + d.id)) {
            pending.add('d' + d.id);
            setTimeout(() => { pending.delete('d' + d.id); refreshDeployment(d.id); }, 300);
          }
        }
      }
    }
    if ((ev.kind === 'RunPlan' || ev.kind === 'Debug') && ev.planRunId && !pending.has('r' + ev.planRunId)) {
      pending.add('r' + ev.planRunId);
      setTimeout(() => { pending.delete('r' + ev.planRunId); refreshRun(ev.planRunId); }, 300);
    }
    const want = C.liveRefresh(ev);
    const later = (key, fn) => {
      if (pending.has(key)) return;
      pending.add(key);
      setTimeout(() => { pending.delete(key); fn(); }, 300);
    };
    if (want.recording) later('rec', refreshRecording);
    // A cutover (another client's too) changed the revision, run and lastCutover of the
    // graph's deployment; a membership change also published a revision.
    if (want.graph) {
      for (const d of S.deployments.values()) if (d.graph === want.graph) later('d' + d.id, () => refreshDeployment(d.id));
    }
    if (want.docs) later('docs', () => refreshDocs().then(liveChanged));
    if (want.info) later('info', refreshInfo);
    liveChanged();
  }
  function onSnapshot(snap) {
    S.deployments = new Map(snap.deployments.map(d => [d.id, d]));
    S.runs = new Map(snap.runs.map(r => [r.id, r]));
    S.recording = snap.recording;
    S.conn.seq = snap.eventSequence;
    S.conn.snapshotAt = Date.now();
    S.conn.resyncs = (S.conn.resyncs || 0) + 1;
    refreshDocs().then(liveChanged);
  }
  function onState(state, reason) {
    if (state === 'offline' && S.conn.state !== 'offline') S.conn.offlineSince = Date.now();
    S.conn.state = state;
    S.conn.reason = reason && reason.message ? reason.message : String(reason || '');
    updateTop();
    renderBanner();
  }

  /* ---------- sign-in ---------- */

  function loginView(message) {
    const tokenInput = h('input', { class: 'inp', type: 'password', autocomplete: 'off', spellcheck: 'false', placeholder: 'Bearer token', 'aria-label': 'Token', id: 'token' });
    const keep = h('input', { type: 'checkbox', id: 'keep' });
    const err = h('p', { class: 'login-err', role: 'alert' }, message || '');
    const submit = async e => {
      e.preventDefault();
      Api.setToken(tokenInput.value.trim(), keep.checked);
      err.textContent = '';
      try { await signIn(); } catch (x) {
        Api.setToken(null);
        err.textContent = x.status === 401 ? 'Token 无效或已吊销。' : `无法登录：${x.message}`;
      }
    };
    return h('div', { class: 'login' },
      h('form', { class: 'panel pad login-box', onsubmit: submit },
        h('div', { class: 'brand' }, h('b', null, 'Fe'), h('span', null, 'FlowEngine Studio')),
        h('p', { class: 'muted' }, `连接 ${location.host} 上的 flowengine-service。Token 见服务数据目录的 tokens 文件，或由管理员在“权限与审计”中创建。`),
        field('Token', tokenInput, true),
        h('label', { class: 'chk' }, keep, '在此标签页保留（sessionStorage，关闭标签页即清除）'),
        err,
        h('button', { class: 'btn primary', type: 'submit' }, '登录')));
  }

  async function signIn() {
    S.session = await Api.call('session');
    S.info = await Api.call('engine.info');
    S.types = new Map(S.info.nodeTypes.map(t => [t.type, t]));
    await refreshDocs();
    S.events = [];
    App.live = new Api.Live({ snapshot: onSnapshot, event: onEvent, state: onState });
    App.live.start();
    mountShell();
    route();
  }
  function signOut(message) {
    if (App.live) App.live.stop();
    App.live = null;
    if (App.onLeave) App.onLeave();
    App.onLeave = null; App.onLive = null;
    Api.setToken(null);
    S.session = null;
    replace(document.getElementById('app'), loginView(message));
    const t = document.getElementById('token');
    if (t) t.focus();
  }
  Api.onUnauthorized = () => { if (S.session) signOut('Token 已失效（401），请重新登录。'); };

  /* ---------- shell ---------- */

  const NAV = [
    ['workspace', '工作空间', 'ws'], ['runplan', 'Run Plan', 'plan'], ['graph', '图编辑', 'graph'],
    ['deploy', '部署与 CPU', 'cpu'], ['publish', '发布', 'pub'], ['run', '运行', 'run'], ['recordings', '录制', 'rec'], ['compare', '版本对比', 'cmp'],
    ['access', '权限与审计', 'shield'],
  ];
  let topEl, navEl, mainEl, bannerEl, viewEl;
  function mountShell() {
    topEl = h('header', { class: 'top' });
    navEl = h('nav', { class: 'nav', 'aria-label': '主导航' });
    bannerEl = h('div', { class: 'banner-host' });
    viewEl = h('div', { class: 'view' });
    mainEl = h('main', { id: 'main' }, bannerEl, viewEl);
    replace(document.getElementById('app'), h('div', { class: 'shell' }, topEl, navEl, mainEl));
    updateTop();
  }
  function updateTop() {
    if (!topEl || !S.session) return;
    const c = S.conn;
    const label = { live: '实时', syncing: '同步中', offline: '重连中' }[c.state] || c.state;
    replace(topEl,
      h('div', { class: 'brand' }, h('b', null, 'Fe'), h('span', null, 'FlowEngine Studio')),
      h('nav', { class: 'crumbs', 'aria-label': '上下文' }, h('span', null, location.host), h('span', { class: 'sep' }, '/'),
        h('span', { class: 'mono' }, `API ${S.info.apiVersion}`)),
      h('div', { class: 'grow' }),
      h('span', { class: 'sample', title: '浏览器只轮询所选部署的聚合指标（1 s），事件按序号增量同步，不接收逐帧数据（FR-WEB-070）' }, '指标聚合 1 s · 事件增量'),
      h('button', { class: `conn ${c.state === 'live' ? '' : 'off'}`, type: 'button', title: c.state === 'live' ? '点击断开事件流并重新同步（FR-WEB-071）' : '正在重连', onclick: () => App.live && App.live.drop() },
        h('span', { class: `dot ${c.state === 'live' ? 'good' : 'warn'}` }), `${label} · seq `, h('span', { class: 'mono', 'data-live': 'seq' }, String(c.seq))),
      h('div', { class: 'who' }, h('span', { class: 'av', 'aria-hidden': 'true' }, S.session.name.slice(0, 2).toUpperCase()),
        h('span', { class: 'nm' }, S.session.name, h('span', { class: 'muted' }, ` · ${S.session.role}`))),
      btn('', { icon: 'out', cls: 'sm icon ghost', title: '退出登录', on: () => signOut() }));
    replace(navEl, NAV.map(([id, label, ic]) => h('a', { href: `#/${id}`, 'aria-current': S.route === id ? 'page' : null }, icon(ic), h('span', null, label))),
      h('div', { class: 'foot' }, `${S.session.name} · ${S.session.permissions.map(p => PERM_ZH[p]).join(' / ')}`, h('br'), 'Web 断开不影响引擎运行'));
  }
  function renderBanner() {
    if (!bannerEl) return;
    const c = S.conn;
    if (c.state === 'live') { clear(bannerEl); return; }
    const at = c.snapshotAt ? fmtClock(c.snapshotAt) : '—';
    replace(bannerEl, h('div', { class: 'banner warn', role: 'status' }, h('span', { class: 'ico-warn' }, icon('wifi')),
      h('span', null, c.state === 'syncing' ? '正在重新同步：读取快照后从序号 ' : `与服务的连接中断（${c.reason || '事件流结束'}）。`,
        c.state === 'syncing' ? h('b', { class: 'mono' }, String(c.seq)) : h('b', null, '引擎继续运行'),
        c.state === 'syncing' ? ' 续接事件。' : `，界面显示的是 ${at} 的快照；重连后按快照 + 增量事件（自 seq ${c.seq}）同步。`),
      h('span', { class: 'grow' })));
  }

  /* ---------- routing ---------- */

  function route() {
    if (!S.session) return;
    const raw = location.hash.replace(/^#\/?/, '');
    const [path, qs] = raw.split('?');
    const [name, ...rest] = path.split('/');
    const next = App.views[name] ? name : 'workspace';
    if (App.onLeave) App.onLeave();
    App.onLeave = null; App.onLive = null;
    S.route = next;
    S.arg = rest.length ? decodeURIComponent(rest.join('/')) : '';
    S.query = Object.fromEntries(new URLSearchParams(qs || ''));
    updateTop();
    renderBanner();
    clear(viewEl);
    viewEl.className = `view v-${next}`;
    Promise.resolve(App.views[next](viewEl)).catch(e => report(e, '加载视图'));
  }
  App.rerender = route;
  window.addEventListener('hashchange', route);

  /* ---------- workspace (FR-WEB-001/002) ---------- */

  const TEMPLATES = {
    graph: name => ({ schemaVersion: 1, kind: 'flowengine.graph', name, nodes: [], edges: [] }),
    runplan: name => ({ schemaVersion: 1, kind: 'flowengine.runplan', name, graphs: [], phases: [{ kind: 'Main', graph: '', options: { mode: 'FiniteBatch' } }] }),
    deployment: name => ({ schemaVersion: 1, kind: 'flowengine.deployment', name }),
    runconfig: () => ({ schemaVersion: 1, kind: 'flowengine.runconfig' }),
  };
  const EDITOR_ROUTE = { graph: 'graph', runplan: 'runplan', deployment: 'deploy', runconfig: 'document' };
  App.TEMPLATES = TEMPLATES;
  App.EDITOR_ROUTE = EDITOR_ROUTE;

  const wsState = { kind: 'graph' };
  App.views.workspace = function (el) {
    const body = h('div');
    const draw = () => {
      const docs = docsOf(wsState.kind);
      const nameIn = h('input', { class: 'inp', placeholder: '名称（字母、数字、_ -）', 'aria-label': '新文档名称' });
      const create = btn('新建', {
        icon: 'plus', perm: 'publish', on: async () => {
          const name = nameIn.value.trim();
          if (!/^[A-Za-z0-9_.-]+$/.test(name)) { toast('名称只能包含字母、数字、_ - .', 'warn'); return; }
          if (docInfo(wsState.kind, name)) { toast(`${KIND_ZH[wsState.kind]} ${name} 已存在`, 'warn'); return; }
          await call('documents.put', { kind: wsState.kind, name, document: TEMPLATES[wsState.kind](name) }, '创建草稿');
          await refreshDocs();
          go(EDITOR_ROUTE[wsState.kind], name, wsState.kind === 'runconfig' ? { kind: 'runconfig' } : null);
        },
      });
      const rows = docs.map(d => {
        const last = d.revisions[d.revisions.length - 1];
        const revSel = select([['', '回滚到…'], ...d.revisions.filter(r => r.revision !== d.current).map(r => [r.revision, `r${r.revision}`])], '', { 'aria-label': `回滚 ${d.name}` });
        gate(revSel, 'publish');
        revSel.addEventListener('change', async () => {
          const revision = Number(revSel.value);
          if (!revision) return;
          try {
            await call('documents.rollback', { kind: d.kind, name: d.name, revision }, '回滚');
            toast(`${d.name} 当前版本已回滚为 r${revision}`);
          } finally { await refreshDocs(); draw(); }
        });
        return h('tr', null,
          h('td', null, h('a', { class: 'mono', href: `#/${EDITOR_ROUTE[d.kind]}/${encodeURIComponent(d.name)}${d.kind === 'runconfig' ? '?kind=runconfig' : ''}` }, d.name)),
          h('td', { class: 'r mono' }, d.current ? `r${d.current}` : '—'),
          h('td', { class: 'r mono' }, String(d.revisions.length)),
          h('td', null, d.hasDraft ? h('span', { class: 'chip' }, '草稿') : h('span', { class: 'muted' }, '—')),
          h('td', { class: 'muted' }, last ? `${last.publisher} · ${fmtTime(last.publishedNs)}` : '未发布'),
          h('td', { class: 'r' }, d.revisions.length > 1 ? revSel : null));
      });
      const kinds = Object.keys(KIND_ZH);
      replace(body,
        h('div', { class: 'ws' },
          h('div', { class: 'side', role: 'tablist', 'aria-label': '文档类型' }, kinds.map(k => h('button', {
            role: 'tab', 'aria-selected': String(wsState.kind === k), onclick: () => { wsState.kind = k; draw(); },
          }, KIND_ZH[k], h('span', { class: 'num' }, String(docsOf(k).length))))),
          h('div', null,
            h('div', { class: 'sect first' }, h('header', null, h('h2', null, KIND_ZH[wsState.kind]), h('span', { class: 'grow' }),
              h('div', { class: 'inline' }, nameIn, create)),
            docs.length ? h('div', { class: 'tscroll' }, h('table', { class: 't' },
              h('thead', null, h('tr', null, h('th', null, '名称'), h('th', { class: 'r' }, '当前'), h('th', { class: 'r' }, '版本数'), h('th', null, '草稿'), h('th', null, '最近发布'), h('th', { class: 'r' }, '回滚'))),
              h('tbody', null, rows))) : empty('还没有文档。')),
            liveSections())));
    };
    const liveHost = h('div');
    const liveSections = () => liveHost;
    const drawLive = () => {
      const deps = [...S.deployments.values()];
      const runs = [...S.runs.values()];
      const caps = S.info.capabilities;
      replace(liveHost,
        h('div', { class: 'sect' }, h('header', null, h('h2', null, '部署')),
          deps.length ? h('table', { class: 't' }, h('thead', null, h('tr', null, h('th', null, 'ID'), h('th', null, 'Graph'), h('th', null, 'Profile / Run Config'), h('th', null, '状态'), h('th', { class: 'r' }, 'Epoch'))),
            h('tbody', null, deps.map(d => h('tr', { class: 'click', onclick: () => go('run', String(d.id)) },
              h('td', { class: 'mono' }, `#${d.id}`), h('td', { class: 'mono' }, `${d.graph} r${d.graphRevision}`),
              h('td', { class: 'mono muted' }, `${d.profile || '—'} / ${d.runConfig || '—'}`), h('td', null, pill(d.progress.state), d.progress.debugTainted ? [' ', App.taintPill()] : null),
              h('td', { class: 'r mono' }, String(d.progress.configEpoch)))))) : empty('没有部署。在“发布”中部署已发布的 Graph。')),
        h('div', { class: 'sect' }, h('header', null, h('h2', null, 'Run Plan 运行')),
          runs.length ? h('table', { class: 't' }, h('thead', null, h('tr', null, h('th', null, 'ID'), h('th', null, 'Run Plan'), h('th', null, '阶段'), h('th', null, '结果'))),
            h('tbody', null, runs.map(r => h('tr', { class: 'click', onclick: () => go('run', 'plan-' + r.id) },
              h('td', { class: 'mono' }, `#${r.id}`), h('td', { class: 'mono' }, `${r.plan} r${r.planRevision}`),
              h('td', null, r.currentPhase || '—'), h('td', null, pill(r.done ? r.outcome : 'Running'), r.debugTainted ? [' ', App.taintPill()] : null))))) : empty('没有 Run Plan 运行。')),
        h('div', { class: 'sect two' },
          h('div', { class: 'panel pad' }, h('h3', null, '引擎端点（FR-WEB-002）'),
            kv([['地址', h('span', { class: 'mono' }, location.origin)], ['API', h('span', { class: 'mono' }, S.info.apiVersion)],
              ['事件序号', h('span', { class: 'mono' }, String(S.conn.seq))], ['连接', h('span', { class: `pill ${S.conn.state === 'live' ? 'st-run' : 'st-warn'}` }, h('i', { class: 'dot' }), S.conn.state === 'live' ? '实时' : '重连中')],
              ['重新同步', h('span', { class: 'mono' }, String(S.conn.resyncs || 0))]]),
            h('div', { class: 'chips' }, Object.entries(caps).map(([k, v]) => h('span', { class: `chip${v ? '' : ' x'}` }, k)))),
          h('div', { class: 'panel pad' }, h('h3', null, `节点类型与插件（${S.types.size}）`),
            h('div', { class: 'typelist' }, [...S.types.values()].map(t => h('div', null, h('span', { class: 'mono' }, t.type), h('span', { class: 'muted mono' }, ` ${t.version}`),
              h('span', { class: 'muted' }, `  入 ${t.inputs.length} · 出 ${t.outputs.length} · 参数 ${t.params.length}`)))),
            h('p', { class: 'muted' }, '动态库插件由服务以 --plugin 加载。录制策略在图编辑器的“录制”模式中配置，时间线见“录制”；断点与单步在图编辑器的“调试”模式中，版本对比与影子运行见“版本对比”。'),
            S.recording ? kv([['录制', S.recording.active ? `进行中 · ${S.recording.name}` : S.recording.name ? `已停止 · ${S.recording.name}` : '未进行'], ['已录 Packet', C.fmtCount(S.recording.packetsRecorded)],
              ['时间线', S.recording.name ? h('a', { href: `#/recordings?name=${encodeURIComponent(S.recording.name)}` }, '打开') : '—']]) : null)));
    };
    replace(el, h('div', { class: 'page' },
      h('div', { class: 'phead' }, h('div', null, h('h1', null, '工作空间'),
        h('div', { class: 'meta' }, h('span', null, `${S.docs.length} 个文档`), h('span', null, `${S.deployments.size} 个部署`), h('span', null, `角色 ${S.session.role}`)))),
      body));
    draw();
    drawLive();
    App.onLive = drawLive;
  };

  /* ---------- a document as JSON (Run Config, or any kind) ---------- */

  App.views.document = async function (el) {
    const kind = S.query.kind || 'runconfig';
    const name = S.arg;
    const info = docInfo(kind, name);
    let doc;
    try {
      doc = info && info.hasDraft ? (await call('documents.get', { kind, name, revision: 'draft' }, null)).document
        : info && info.current ? (await call('documents.get', { kind, name, revision: 0 }, null)).document : TEMPLATES[kind](name);
    } catch (e) { report(e, '读取文档'); doc = TEMPLATES[kind](name); }
    const ta = h('textarea', { class: 'inp json', spellcheck: 'false', 'aria-label': `${KIND_ZH[kind]} JSON` });
    ta.value = JSON.stringify(doc, null, 2);
    const diag = h('div');
    replace(el, h('div', { class: 'page' },
      h('div', { class: 'phead' }, h('div', null, h('h1', null, `${KIND_ZH[kind]} · ${name}`), h('div', { class: 'meta' }, h('span', null, info && info.current ? `当前 r${info.current}` : '未发布'))),
        h('div', { class: 'actions' },
          btn('保存草稿', { perm: 'publish', on: () => App.saveDraft(kind, name, () => JSON.parse(ta.value)) }),
          btn('校验', { on: () => App.validate(kind, name, diag) }),
          btn('发布', { cls: 'primary', perm: 'publish', on: () => App.publishDoc(kind, name) }))),
      ta, diag));
  };

  // Shared document actions (editors call them with their own document).
  App.saveDraft = async function (kind, name, getDoc) {
    let doc;
    try { doc = getDoc(); } catch (e) { toast(`JSON 无效：${e.message}`, 'err'); throw new Api.ApiError(0, 'InvalidArgument', e.message); }
    await call('documents.put', { kind, name, document: doc }, '保存草稿');
    await refreshDocs();
    toast(`已保存 ${KIND_ZH[kind]} ${name} 的草稿`);
    return true;
  };
  App.validate = async function (kind, name, host) {
    const r = await call('documents.validate', { kind, name }, '校验');
    if (host) replace(host, App.diagnostics(r));
    toast(r.ok ? '校验通过' : `校验发现 ${r.errors} 个错误`, r.ok ? '' : 'warn');
    return r;
  };
  App.publishDoc = async function (kind, name) {
    const r = await call('documents.publish', { kind, name }, '发布');
    await refreshDocs();
    toast(`已发布 ${name} r${r.revision}`);
    return r;
  };
  App.diagnostics = function (r, onPick) {
    if (!r) return empty('尚未校验。');
    if (!r.diagnostics.length) return h('p', { class: 'warnline' }, h('span', { class: 'ico-good' }, icon('ok')), '没有问题。');
    return h('table', { class: 't diag' }, h('tbody', null, r.diagnostics.map(d => h('tr', { class: onPick ? 'click' : '', onclick: onPick ? () => onPick(d) : null },
      h('td', null, h('span', { class: d.severity === 'error' ? 'ico-crit' : 'ico-warn' }, icon(d.severity === 'error' ? 'crit' : 'warn'))),
      h('td', { class: 'mono muted' }, d.code), h('td', { class: 'mono muted' }, d.path), h('td', null, d.message)))));
  };

  /* ---------- access (FR-WEB-072, FR-SEC audit) ---------- */

  const ROLES = ['read-only', 'operate', 'configure', 'publish', 'debug', 'admin'];
  const ROLE_PERMS = {
    'read-only': ['read'], operate: ['read', 'operate'], configure: ['read', 'operate', 'configure'],
    publish: ['read', 'operate', 'configure', 'publish'], debug: ['read', 'debug'], admin: Object.keys(PERM_ZH),
  };
  App.views.access = function (el) {
    const matrix = h('table', { class: 't matrix' },
      h('thead', null, h('tr', null, h('th', null, '角色'), Object.keys(PERM_ZH).map(p => h('th', { class: 'c' }, PERM_ZH[p])))),
      h('tbody', null, ROLES.map(r => h('tr', { class: r === S.session.role ? 'sel' : '' }, h('td', { class: 'mono' }, r),
        Object.keys(PERM_ZH).map(p => h('td', { class: 'c' }, ROLE_PERMS[r].includes(p) ? h('span', { class: 'tick' }, '✓') : h('span', { class: 'no' }, '—')))))));
    const tokens = h('div');
    const audit = h('div');
    const page = h('div', { class: 'page' },
      h('div', { class: 'phead' }, h('div', null, h('h1', null, '权限与审计'),
        h('div', { class: 'meta' }, h('span', null, `当前：${S.session.name} · ${S.session.role}`)))),
      h('div', { class: 'sect first' }, h('header', null, h('h2', null, '角色与权限')), matrix),
      h('div', { class: 'sect' }, h('header', null, h('h2', null, 'Token')), tokens),
      h('div', { class: 'sect' }, h('header', null, h('h2', null, '审计日志')), audit));
    replace(el, page);
    if (!can('admin')) {
      replace(tokens, empty('管理 Token 需要「管理员」权限。'));
      replace(audit, empty('查看审计日志需要「管理员」权限。'));
      return;
    }
    // `created`: a token just created, shown once.
    const drawTokens = async created => {
      const list = await call('tokens.list', {}, '读取 Token');
      const nameIn = h('input', { class: 'inp', placeholder: '名称', 'aria-label': 'Token 名称' });
      const roleSel = select(ROLES, 'read-only', { 'aria-label': '角色' });
      let shown = null;
      if (created) {
        const out = h('input', { class: 'inp mono', readonly: true, 'aria-label': '新 Token' });
        out.value = created.token;
        shown = h('div', { class: 'panel pad once' }, h('p', { class: 'warnline' }, h('span', { class: 'ico-warn' }, icon('warn')),
          `Token「${created.name}」只显示这一次，请立即交给持有人。`), out);
      }
      replace(tokens,
        h('div', { class: 'inline' }, nameIn, roleSel, btn('创建', {
          icon: 'plus', perm: 'admin', on: async () => {
            const r = await call('tokens.create', { name: nameIn.value.trim(), role: roleSel.value }, '创建 Token');
            await drawTokens(r);
          },
        })),
        shown,
        h('table', { class: 't' }, h('thead', null, h('tr', null, h('th', null, '名称'), h('th', null, '角色'), h('th', { class: 'r' }, ''))),
          h('tbody', null, list.map(t => h('tr', null, h('td', { class: 'mono' }, t.name), h('td', null, t.role),
            h('td', { class: 'r' }, btn('吊销', {
              cls: 'sm danger', perm: 'admin', disabled: t.name === S.session.name, on: async () => {
                await call('tokens.revoke', { name: t.name }, '吊销 Token');
                toast(`已吊销 ${t.name}`);
                await drawTokens();
              },
            })))))));
    };
    // Audit pages: `after` cursors of the pages seen (the API pages forward only).
    const cursors = [0];
    const drawAudit = async n => {
      const list = await call('audit.list', { after: cursors[n], limit: 50 }, '读取审计日志');
      if (list.length) cursors[n + 1] = list[list.length - 1].sequence;
      const state = { page: n, pages: list.length === 50 ? n + 2 : n + 1 };
      replace(audit, pager(state, null, drawAudit),
        h('table', { class: 't' }, h('thead', null, h('tr', null, ['#', '时间', '类别', '动作', '主体', '对象', '结果', '详情'].map(x => h('th', null, x)))),
          h('tbody', null, list.map(a => h('tr', null, h('td', { class: 'mono' }, String(a.sequence)), h('td', { class: 'muted' }, fmtTime(a.wallTimeNs)),
            h('td', null, a.class), h('td', { class: 'mono' }, a.action), h('td', null, `${a.principal} · ${a.role}`), h('td', { class: 'mono' }, a.target),
            h('td', null, a.outcome === 'Ok' ? h('span', { class: 'ico-good' }, 'Ok') : h('span', { class: 'ico-crit' }, a.outcome)), h('td', { class: 'muted wrap' }, a.detail))))));
    };
    drawTokens().catch(() => {});
    drawAudit(0).catch(() => {});
  };

  /* ---------- boot ---------- */

  App.boot = async function () {
    const app = document.getElementById('app');
    if (Api.hasToken()) {
      try { await signIn(); return; } catch (e) { Api.setToken(null); }
    }
    replace(app, loginView());
    const t = document.getElementById('token');
    if (t) t.focus();
  };
  root.FEApp = App;
  document.addEventListener('DOMContentLoaded', () => App.boot());
})(window);
