/* FlowEngine Web Studio: application shell (sign-in, top bar, navigation, routing, live
   state) and the workspace and access views. Views of the editors (editors.js) and of
   publishing and running (operations.js) register themselves in App.views. */
'use strict';

(function (root) {
  const { h, clear, replace, icon, pill, toast, select, confirmDialog, field, kv, STATE_ZH } = root.FEDom;
  const C = root.FECore;
  const Api = root.FEApi;

  const PERM_ZH = { read: '只读', operate: '操作', configure: '配置', publish: '发布', debug: '调试', record: '录制', admin: '管理员' };
  const KIND_ZH = { graph: 'Graph', runplan: 'Run Plan', deployment: 'Deployment Profile', runconfig: 'Run Config' };
  const EVENT_CAP = 1000;

  // Everything the views show. Documents, deployments and runs come from the service;
  // nothing here is authoritative.
  const S = {
    session: null, info: null, types: new Map(), docs: [],
    deployments: new Map(), runs: new Map(), recording: null,
    conn: { state: 'offline', seq: 0, snapshotAt: 0, offlineSince: 0, reason: '' },
    events: [], route: 'workspace', arg: '', query: {},
    // Served by an engine manager: engines.list (null = a single engine), the selected engine
    // ('local' = the manager's own) and why the selected engine could not be read.
    engines: null, engine: 'local', engineDown: null,
  };
  // `resets`: functions that forget what views keep of the selected engine (deployment IDs,
  // forms, confirmations) when another engine is selected.
  const App = { S, PERM_ZH, KIND_ZH, views: {}, live: null, resets: [] };

  /* ---------- helpers ---------- */

  const peer = () => (S.engines && S.engine !== 'local' ? S.engines.find(e => e.id === S.engine) || null : null);
  // A peer allows the caller what the manager allows and the manager's token there allows.
  const perms = () => {
    if (!S.session) return [];
    const p = peer();
    return p ? C.effectivePerms(S.session.permissions, p.role) : S.session.permissions;
  };
  const can = p => perms().includes(p);
  // A gateway identity (session.gateway) has grants, not a role: "网关身份" and its groups.
  const viaGateway = () => !!(S.session && S.session.gateway);
  const roleText = () => {
    const p = peer();
    const mine = viaGateway() ? `网关身份 ${S.session.name}（按资源授权，服务端逐个资源检查）` : `当前角色 ${S.session ? S.session.role : '—'}`;
    return `${mine}${p ? `，管理端在 ${p.id} 上的角色 ${p.role || '—'}` : ''}`;
  };
  // Disables `el` when the role lacks `perm` and says which permission it needs (FR-WEB-072).
  function gate(el, perm) {
    if (perm && !can(perm)) {
      el.disabled = true;
      el.title = `需要「${PERM_ZH[perm]}」权限（${roleText()}）`;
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
    const scope = C.errorScope(e && e.status);
    // 502: the manager cannot reach the selected peer, or the peer refused the manager's
    // token: the engine's problem, not the caller's permission.
    if (scope === 'engine') {
      toast(`${what}失败：引擎 ${S.engine} 不可达 — ${e.message}。这是该引擎的连接问题，不是你的权限；其他引擎不受影响。${/may have run/.test(e.message) ? '命令可能已执行，重试前先查看该引擎的状态。' : ''}`, 'err');
    } else if (e && e.status === 403) toast(`${what}被拒绝 — ${msg}（${roleText()}）`, 'err');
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

  Object.assign(App, { peer, can, gate, btn, report, call, fmtTime, fmtClock, docsOf, docInfo, go, pager, empty });

  /* ---------- live state ---------- */

  // Bumped when another engine is selected: answers of the previous engine are dropped.
  let gen = 0;
  async function refreshDocs() {
    const g = gen;
    try {
      const docs = await Api.call('documents.list');
      if (g === gen) S.docs = docs;
    } catch (_) { /* reported by the caller's view */ }
  }
  async function refreshDeployment(id) {
    const g = gen;
    try {
      const d = await Api.call('deployments.get', { id });
      if (g === gen) S.deployments.set(d.id, d);
    } catch (e) {
      if (e.status === 404 && g === gen) S.deployments.delete(id);
    }
    liveChanged();
  }
  async function refreshRun(id) {
    const g = gen;
    try {
      const r = await Api.call('runs.get', { id });
      if (g === gen) S.runs.set(r.id, r);
    } catch (_) { /* gone */ }
    liveChanged();
  }
  // recording.status after a Recording event: started, stopped or stopped by itself
  // elsewhere (another client, the CLI, an overflow or a full disk).
  async function refreshRecording() {
    const g = gen;
    try {
      const rec = await Api.call('recording.status');
      if (g === gen) S.recording = rec;
    } catch (_) { /* the next resync */ }
    liveChanged();
  }
  // engine.info after a DomainUpdated event: the domains' workers, placement and CPU sets.
  async function refreshInfo() {
    const g = gen;
    try {
      const info = await Api.call('engine.info');
      if (g === gen) S.info = info;
    } catch (_) { /* the next resync */ }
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
          const g = gen;
          Api.call('deployments.list').then(list => { if (g === gen) S.deployments = new Map(list.map(d => [d.id, d])); liveChanged(); }).catch(() => {});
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
    S.conn.status = reason && reason.status;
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
    // engines.list exists only on an engine manager; elsewhere (404) a single engine.
    let err = null, list = null;
    try { list = await Api.call('engines.list'); } catch (e) { err = e; }
    try { S.engines = C.enginesFrom(err, list); } catch (e) {
      S.engines = null;
      toast(`读取引擎列表失败 — ${e.message}；只显示本机引擎`, 'warn');
    }
    // The deep link's engine (?engine=<id>), when the manager has it.
    const want = C.engineFromSearch(location.search);
    S.engine = want && S.engines && S.engines.some(e => e.id === want) ? want : 'local';
    if (want && S.engine !== want) {
      toast(S.engines ? `没有 ID 为 ${want} 的引擎，显示本机引擎` : `此服务只有一个引擎（未以 --manage 启动），忽略 engine=${want}`, 'warn');
    }
    history.replaceState(null, '', location.pathname + C.engineSearch(location.search, S.engine) + location.hash);
    await loadEngine();
    mountShell();
    route();
    if (S.engines) pollEngines();
  }
  // Reads the selected engine (engine.info, documents) and follows its live state: the event
  // stream for the local engine, long polls for a peer. A peer the manager cannot reach (502)
  // leaves S.engineDown set and the views show it offline; the poller retries.
  async function loadEngine() {
    const g = gen;
    Api.setEngine(S.engine);
    S.engineDown = null;
    S.info = null;
    S.types = new Map();
    try {
      const info = await Api.call('engine.info');
      if (g !== gen) return;
      S.info = info;
      S.types = new Map(info.nodeTypes.map(t => [t.type, t]));
      await refreshDocs();
    } catch (e) {
      if (g !== gen) return;
      if (!peer()) throw e;
      S.engineDown = e;
    }
    // Another engine was selected while this one was read: that selection follows its own.
    if (g !== gen) return;
    S.events = [];
    App.live = S.engine === 'local' ? new Api.Live({ snapshot: onSnapshot, event: onEvent, state: onState })
      : new Api.PollLive({ snapshot: onSnapshot, event: onEvent, state: onState });
    App.live.start();
  }
  // Selects engine `id` in place (the page and the token stay): what was shown of the previous
  // engine is forgotten, the URL's ?engine= follows (deep link), the current view reloads.
  async function selectEngine(id) {
    if (!S.engines || id === S.engine || !S.engines.some(e => e.id === id)) return;
    gen++;
    if (App.live) App.live.stop();
    App.live = null;
    if (App.onLeave) App.onLeave();
    App.onLeave = null; App.onLive = null;
    S.engine = id;
    // The view stays; its argument (a deployment ID, a document name) was the other engine's.
    history.replaceState(null, '', location.pathname + C.engineSearch(location.search, id) + `#/${S.route}`);
    S.deployments = new Map(); S.runs = new Map(); S.recording = null; S.docs = []; S.events = [];
    S.conn = { state: 'syncing', seq: 0, snapshotAt: 0, offlineSince: 0, reason: '' };
    pending.clear();
    for (const reset of App.resets) reset();
    const g = gen;
    try { await loadEngine(); } catch (e) { report(e, '切换引擎'); }
    if (g === gen) route();
  }
  App.selectEngine = selectEngine;
  // Reads the selected engine again (it was down): one live follower at a time.
  async function reloadEngine() {
    const g = ++gen;
    if (App.live) App.live.stop();
    App.live = null;
    await loadEngine();
    if (g === gen) route();
  }
  // engines.list every 5 s (the manager polls each peer every 5 s and answers from that; it
  // never waits for a peer): the switcher's and overview's status. A selected peer that comes
  // back online is read again.
  let enginesTimer = 0;
  async function pollEngines() {
    clearTimeout(enginesTimer);
    try {
      const r = await Api.call('engines.list');
      if (!S.session) return;
      S.engines = r.engines;
      if (S.engineDown && peer() && peer().status === 'online') await reloadEngine();
      updateTop();
      if (App.onEngines) App.onEngines();
    } catch (_) { /* the manager itself: the connection banner says so */ }
    if (S.session) enginesTimer = setTimeout(pollEngines, 5000);
  }
  function signOut(message) {
    clearTimeout(enginesTimer);
    if (App.live) App.live.stop();
    App.live = null;
    if (App.onLeave) App.onLeave();
    App.onLeave = null; App.onLive = null; App.onEngines = null;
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
  const ENGINES_NAV = ['engines', '引擎总览', 'hosts'];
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
  // The engine switcher (only on an engine manager): every engine with its status from the
  // manager's last poll; the status dot is the selected engine's.
  function engineSwitcher() {
    const cur = S.engines.find(e => e.id === S.engine) || S.engines[0];
    const [cls, zh] = C.ENGINE_STATUS[cur.local ? 'online' : cur.status] || C.ENGINE_STATUS.unknown;
    const sel = select(S.engines.map(e => [e.id, `${e.name || e.id}${e.local ? '（本机）' : ''} · ${(C.ENGINE_STATUS[e.local ? 'online' : e.status] || C.ENGINE_STATUS.unknown)[1]}`]), S.engine,
      { class: 'eng-sel', 'aria-label': '引擎', title: '切换引擎：所有视图随之切换（链接中的 ?engine= 记住所选引擎）' });
    // A <select> keeps focus after a pick, and the top bar waits for it to lose focus.
    sel.addEventListener('change', () => { const id = sel.value; sel.blur(); selectEngine(id); });
    sel.addEventListener('blur', () => updateTop());
    return h('span', { class: `eng ${cls}`, title: cur.error || zh }, h('i', { class: 'dot' }), sel);
  }
  function updateTop() {
    if (!topEl || !S.session) return;
    // Redrawing would close the switcher's open list: wait until it loses focus.
    if (document.activeElement && document.activeElement.classList.contains('eng-sel')) return;
    const c = S.conn;
    const label = { live: '实时', syncing: '同步中', offline: '重连中' }[c.state] || c.state;
    const polled = S.engine !== 'local';
    replace(topEl,
      h('div', { class: 'brand' }, h('b', null, 'Fe'), h('span', null, 'FlowEngine Studio')),
      h('nav', { class: 'crumbs', 'aria-label': '上下文' }, h('span', null, location.host), h('span', { class: 'sep' }, '/'),
        S.engines ? [engineSwitcher(), h('span', { class: 'sep' }, '/')] : null,
        h('span', { class: 'mono' }, `API ${S.info ? S.info.apiVersion : '—'}`)),
      h('div', { class: 'grow' }),
      polled ? h('span', { class: 'sample', title: '管理端不转发对等引擎的事件流：浏览器经管理端长轮询 events.list（每次至多等 10 s，每秒至多 2 次），只轮询所选部署的聚合指标（1 s）（FR-WEB-070）' }, '指标聚合 1 s · 事件长轮询')
        : h('span', { class: 'sample', title: '浏览器只轮询所选部署的聚合指标（1 s），事件按序号增量同步，不接收逐帧数据（FR-WEB-070）' }, '指标聚合 1 s · 事件增量'),
      h('button', { class: `conn ${c.state === 'live' ? '' : 'off'}`, type: 'button', title: c.state === 'live' ? `点击断开${polled ? '轮询' : '事件流'}并重新同步（FR-WEB-071）` : '正在重连', onclick: () => App.live && App.live.drop() },
        h('span', { class: `dot ${c.state === 'live' ? 'good' : 'warn'}` }), `${label} · seq `, h('span', { class: 'mono', 'data-live': 'seq' }, String(c.seq))),
      h('div', { class: 'who' }, h('span', { class: 'av', 'aria-hidden': 'true' }, S.session.name.slice(0, 2).toUpperCase()),
        h('span', { class: 'nm', title: viaGateway() ? `由网关 ${S.session.gateway} 断言${S.session.groups.length ? `；组：${S.session.groups.join(', ')}` : ''}` : null },
          S.session.name, h('span', { class: 'muted' }, viaGateway() ? ` · 网关${S.session.groups.length ? ` · ${S.session.groups.join(', ')}` : ''}` : ` · ${S.session.role}`))),
      btn('', { icon: 'out', cls: 'sm icon ghost', title: '退出登录', on: () => signOut() }));
    replace(navEl, (S.engines ? [ENGINES_NAV, ...NAV] : NAV).map(([id, label, ic]) => h('a', { href: `#/${id}`, 'aria-current': S.route === id ? 'page' : null }, icon(ic), h('span', null, label))),
      h('div', { class: 'foot' }, `${S.session.name} · ${perms().map(p => PERM_ZH[p]).join(' / ')}`, h('br'), 'Web 断开不影响引擎运行'));
  }
  function renderBanner() {
    if (!bannerEl) return;
    const c = S.conn;
    if (c.state === 'live') { clear(bannerEl); return; }
    const at = c.snapshotAt ? fmtClock(c.snapshotAt) : '—';
    // A peer the manager cannot reach (502), not the browser's link to the manager.
    if (c.state === 'offline' && C.errorScope(c.status) === 'engine') {
      replace(bannerEl, h('div', { class: 'banner warn', role: 'status' }, h('span', { class: 'ico-warn' }, icon('wifi')),
        h('span', null, `${/refused the manager's token/.test(c.reason) ? `引擎 ${S.engine} 拒绝了管理端的 Token` : `管理端无法连接引擎 ${S.engine}`}（${c.reason}）。`, h('b', null, '该引擎可能仍在运行'),
          c.snapshotAt ? `，界面显示的是 ${at} 的快照；恢复后按快照 + 增量事件重新同步。其他引擎不受影响。` : '；恢复后自动读取。其他引擎不受影响。'),
        h('span', { class: 'grow' })));
      return;
    }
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
    const next = App.views[name] && (name !== 'engines' || S.engines) ? name : 'workspace';
    if (App.onLeave) App.onLeave();
    App.onLeave = null; App.onLive = null;
    S.route = next;
    S.arg = rest.length ? decodeURIComponent(rest.join('/')) : '';
    S.query = Object.fromEntries(new URLSearchParams(qs || ''));
    updateTop();
    renderBanner();
    clear(viewEl);
    viewEl.className = `view v-${next}`;
    // The selected peer could not be read: every view but the overview and access says so.
    if (!S.info && next !== 'engines' && next !== 'access') { engineDownView(viewEl); return; }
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
          await refreshDocs();  // Another client may have created it since the list was read.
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
            kv([['地址', h('span', { class: 'mono' }, peer() ? peer().url : location.origin)], S.engines ? ['引擎', h('span', { class: 'mono' }, S.engine)] : null, ['API', h('span', { class: 'mono' }, S.info.apiVersion)],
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

  /* ---------- several engines (engine manager) ---------- */

  const engineStatus = e => {
    const [cls, zh] = C.ENGINE_STATUS[e.local ? 'online' : e.status] || C.ENGINE_STATUS.unknown;
    return h('span', { class: `pill ${cls}` }, h('i', { class: 'dot' }), zh);
  };
  const ago = ns => {
    if (!ns) return '—';
    const s = Math.max(0, Math.round((Date.now() - Number(ns) / 1e6) / 1000));
    return s < 60 ? `${s} s 前` : s < 3600 ? `${Math.round(s / 60)} min 前` : fmtTime(ns);
  };

  // The selected peer engine could not be read (offline, or it refuses the manager's token).
  function engineDownView(el) {
    const p = peer();
    const e = S.engineDown;
    replace(el, h('div', { class: 'page' },
      h('div', { class: 'phead' }, h('div', null, h('h1', null, `引擎 ${p ? p.name || p.id : S.engine}`),
        h('div', { class: 'meta' }, p ? engineStatus(p) : null, p ? h('span', { class: 'mono' }, p.url) : null, p ? h('span', null, `最近探测 ${ago(p.lastSeenNs)}`) : null))),
      h('div', { class: 'panel pad down' },
        h('p', { class: 'warnline' }, h('span', { class: 'ico-warn' }, icon('wifi')),
          h('span', null, p && p.status === 'unauthorized' ? '该引擎拒绝了管理端的 Token：' : '管理端无法连接该引擎：', h('b', null, '这是该引擎的问题，不是你的权限'), '。引擎本身可能仍在运行。')),
        kv([['原因', h('span', { class: 'mono wrap' }, (e && e.message) || (p && p.error) || '—')], ['状态', p ? engineStatus(p) : '—'],
          ['恢复', '管理端每 5 s 探测一次；引擎恢复在线后自动读取']]),
        h('div', { class: 'inline' }, btn('重试', { icon: 'retry', on: () => reloadEngine() }),
          btn('切换到本机引擎', { on: () => selectEngine('local') }), h('a', { href: '#/engines' }, '引擎总览')))));
  }

  // Per-engine deployment and Run counts for the overview: one forwarded snapshot per online
  // engine every 10 s while the overview is open, nothing to engines the manager reports
  // offline or unauthorized (FR-WEB-070). Kept while the page lives.
  const fleet = new Map();
  let fleetBusy = false;
  async function refreshFleet() {
    if (fleetBusy || !S.engines) return;
    fleetBusy = true;
    try {
      await Promise.all(S.engines.map(async e => {
        if (!e.local && e.status !== 'online') return;
        try {
          const snap = await Api.callOn(e.id, 'snapshot');
          fleet.set(e.id, { summary: C.engineSummary(snap), at: Date.now(), error: null });
        } catch (x) {
          const old = fleet.get(e.id);
          fleet.set(e.id, { summary: old ? old.summary : null, at: old ? old.at : 0, error: x });
        }
      }));
    } finally { fleetBusy = false; }
  }

  App.views.engines = function (el) {
    const body = h('div');
    const draw = () => {
      const list = S.engines || [];
      const online = list.filter(e => e.local || e.status === 'online').length;
      const rows = list.map(e => {
        const f = fleet.get(e.id);
        const sm = f && f.summary;
        const live = e.local || e.status === 'online';
        const counts = (...c) => h('span', live ? null : { class: 'muted', title: f && f.at ? `最近一次读取：${fmtClock(f.at)}` : null }, ...c);
        const running = sm ? sm.states.Running || 0 : 0;
        const other = sm ? Object.entries(sm.states).filter(([k]) => k !== 'Running').map(([k, n]) => `${n} ${STATE_ZH[k] || k}`).join(' · ') : '';
        return h('tr', { class: e.id === S.engine ? 'sel' : '' },
          h('td', null, h('b', null, e.name || e.id), ' ', h('span', { class: 'mono muted' }, e.id), e.local ? [' ', h('span', { class: 'chip' }, '本机')] : null),
          h('td', null, engineStatus(e)),
          h('td', { class: 'mono muted' }, e.local ? location.host : e.url),
          h('td', { class: 'muted' }, e.local ? '—' : ago(e.lastSeenNs)),
          h('td', { class: 'mono' }, e.version || '—'),
          h('td', null, e.role || '—'),
          h('td', { class: 'r' }, sm ? counts(h('span', { class: 'mono' }, String(sm.deployments)), running ? h('span', { class: 'muted' }, ` · ${running} 运行中`) : null) : h('span', { class: 'muted' }, live ? '…' : '—'),
            other ? h('div', { class: 'muted sub' }, other) : null),
          h('td', { class: 'r' }, sm ? counts(h('span', { class: 'mono' }, `${sm.activeRuns} / ${sm.runs}`)) : h('span', { class: 'muted' }, live ? '…' : '—')),
          h('td', { class: 'muted wrap' }, e.error || (f && f.error ? `${f.error.code}: ${f.error.message}` : '')),
          h('td', { class: 'r' }, e.id === S.engine ? h('span', { class: 'muted' }, '当前') : btn('打开', { cls: 'sm', on: () => selectEngine(e.id).then(() => go('workspace')) })));
      });
      replace(body,
        h('div', { class: 'phead' }, h('div', null, h('h1', null, '引擎总览'),
          h('div', { class: 'meta' }, h('span', null, `${list.length} 个引擎`), h('span', null, `${online} 个在线`),
            h('span', { title: 'FR-WEB-070：状态取自管理端的探测，计数只读在线引擎' }, '状态来自管理端每 5 s 的探测 · 部署与 Run 计数每 10 s 读取一次在线引擎的快照')))),
        h('div', { class: 'tscroll' }, h('table', { class: 't engines' },
          h('thead', null, h('tr', null, h('th', null, '引擎'), h('th', null, '状态'), h('th', null, '地址'), h('th', null, '最近探测'), h('th', null, 'API'),
            h('th', { title: '管理端 Token 在该引擎上的角色（本机：你的角色）；你在该引擎上的权限不超过它' }, '角色'),
            h('th', { class: 'r' }, '部署'), h('th', { class: 'r', title: '进行中 / 全部' }, 'Run'), h('th', null, '问题'), h('th', { class: 'r' }, ''))),
          h('tbody', null, rows))),
        h('p', { class: 'muted' }, '离线或拒绝管理端 Token 的引擎不影响其他引擎；选中它时各视图显示其离线状态。Token 与审计日志不经管理端转发，属于各引擎自己的服务。'));
    };
    let timer = 0, alive = true;
    const tick = async () => {
      await refreshFleet();
      if (!alive) return;
      draw();
      timer = setTimeout(tick, 10000);
    };
    replace(el, h('div', { class: 'page' }, body));
    draw();
    tick();
    App.onEngines = draw;
    App.onLeave = () => { alive = false; clearTimeout(timer); App.onEngines = null; };
  };

  /* ---------- a document as JSON (Run Config, or any kind) ---------- */

  App.views.document = async function (el) {
    const kind = S.query.kind || 'runconfig';
    const name = S.arg;
    // A name the cached list lacks may have been created by another client.
    if (!docInfo(kind, name)) await refreshDocs();
    const info = docInfo(kind, name);
    let doc;
    // The stored draft as loaded: saving refuses to overwrite one that changed since.
    const loaded = { draft: null };
    try {
      doc = info && info.hasDraft ? (await call('documents.get', { kind, name, revision: 'draft' }, null)).document
        : info && info.current ? (await call('documents.get', { kind, name, revision: 0 }, null)).document : TEMPLATES[kind](name);
      if (info && info.hasDraft) loaded.draft = C.canonicalJson(doc);
    } catch (e) { report(e, '读取文档'); doc = TEMPLATES[kind](name); }
    const ta = h('textarea', { class: 'inp json', spellcheck: 'false', 'aria-label': `${KIND_ZH[kind]} JSON` });
    ta.value = JSON.stringify(doc, null, 2);
    const diag = h('div');
    replace(el, h('div', { class: 'page' },
      h('div', { class: 'phead' }, h('div', null, h('h1', null, `${KIND_ZH[kind]} · ${name}`), h('div', { class: 'meta' }, h('span', null, info && info.current ? `当前 r${info.current}` : '未发布'))),
        h('div', { class: 'actions' },
          btn('保存草稿', { perm: 'publish', on: () => App.saveDraft(kind, name, () => JSON.parse(ta.value), loaded) }),
          btn('校验', { on: () => App.validate(kind, name, diag) }),
          btn('发布', { cls: 'primary', perm: 'publish', on: () => App.publishDoc(kind, name) }))),
      ta, diag));
  };

  // Shared document actions (editors call them with their own document).
  // `loaded.draft` (when given) is the stored draft the editor loaded (C.canonicalJson, null for
  // none): documents.put has no precondition, so the draft is read again first, and a draft
  // another client created or changed since is overwritten only after a confirmation. Resolves
  // false when the user keeps the other draft.
  App.saveDraft = async function (kind, name, getDoc, loaded) {
    let doc;
    try { doc = getDoc(); } catch (e) { toast(`JSON 无效：${e.message}`, 'err'); throw new Api.ApiError(0, 'InvalidArgument', e.message); }
    if (loaded && loaded.draft !== undefined) {
      let now = null;
      try { now = C.canonicalJson((await Api.call('documents.get', { kind, name, revision: 'draft' })).document); } catch (e) { if (e.status !== 404) { report(e, '保存草稿'); throw e; } }
      if (now !== loaded.draft) {
        const overwrite = await confirmDialog({
          title: '草稿已被修改', danger: true, ok: '覆盖草稿',
          warn: `${KIND_ZH[kind]} ${name} 的草稿在打开后已被其他客户端${loaded.draft === null ? '创建' : '修改'}；保存会覆盖它。`,
          lines: ['取消则不保存：重新打开文档可载入对方的草稿（此处未保存的修改会丢失）。'],
        });
        if (!overwrite) { toast('未保存：草稿已被其他客户端修改', 'warn'); return false; }
      }
    }
    await call('documents.put', { kind, name, document: doc }, '保存草稿');
    if (loaded) loaded.draft = C.canonicalJson(doc);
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
    publish: ['read', 'operate', 'configure', 'publish'], debug: ['read', 'debug', 'record'], admin: Object.keys(PERM_ZH),
  };
  // A gateway identity's grants (session.grants): each permission set and the resources it is
  // limited to (none = every resource, which tokens and the audit log need).
  const grantText = g => `${g.permissions.map(p => PERM_ZH[p] || p).join(' / ')}${g.resources.length ? ` · ${g.resources.map(r => `${r.kind} ${r.name}`).join(', ')}` : ' · 全部资源'}`;
  const canEverywhere = p => can(p) && (!S.session.grants || !S.session.grants.length ||
    S.session.grants.some(g => g.permissions.includes(p) && !g.resources.length));
  App.views.access = function (el) {
    const matrix = h('table', { class: 't matrix' },
      h('thead', null, h('tr', null, h('th', null, '角色'), Object.keys(PERM_ZH).map(p => h('th', { class: 'c' }, PERM_ZH[p])))),
      h('tbody', null, ROLES.map(r => h('tr', { class: r === S.session.role ? 'sel' : '' }, h('td', { class: 'mono' }, r),
        Object.keys(PERM_ZH).map(p => h('td', { class: 'c' }, ROLE_PERMS[r].includes(p) ? h('span', { class: 'tick' }, '✓') : h('span', { class: 'no' }, '—')))))));
    const tokens = h('div');
    const audit = h('div');
    const page = h('div', { class: 'page' },
      h('div', { class: 'phead' }, h('div', null, h('h1', null, '权限与审计'),
        h('div', { class: 'meta' }, h('span', null, `当前：${S.session.name} · ${viaGateway() ? `网关身份（${S.session.gateway}）` : S.session.role}`)))),
      h('div', { class: 'sect first' }, h('header', null, h('h2', null, '角色与权限')), matrix),
      viaGateway() ? h('div', { class: 'sect' }, h('header', null, h('h2', null, '网关身份')),
        kv([['用户', S.session.name], ['组', S.session.groups.join(', ') || '—'], ['网关', S.session.gateway]]),
        h('ul', { class: 'grants' }, S.session.grants.map(g => h('li', null, grantText(g)))),
        h('p', { class: 'muted' }, '身份与授权由可信网关断言并按服务配置映射；服务端逐个资源检查，界面只按权限种类隐藏或禁用操作。')) : null,
      h('div', { class: 'sect' }, h('header', null, h('h2', null, 'Token')), tokens),
      h('div', { class: 'sect' }, h('header', null, h('h2', null, '审计日志')), audit));
    replace(el, page);
    // Not forwarded by a manager: each engine's tokens and audit log stay with its service.
    if (peer()) {
      const note = what => h('div', null, empty(`${what}不经管理端转发，属于各引擎自己的服务：请在引擎 ${S.engine} 自己的服务上管理。`),
        btn('切换到本机引擎', { cls: 'sm', on: () => selectEngine('local') }));
      replace(tokens, note('Token '));
      replace(audit, note('审计日志'));
      return;
    }
    if (!canEverywhere('admin')) {
      replace(tokens, empty('管理 Token 需要对全部资源的「管理员」权限。'));
      replace(audit, empty('查看审计日志需要对全部资源的「管理员」权限。'));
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
            h('td', null, a.class), h('td', { class: 'mono' }, a.action), h('td', { title: a.gateway ? `网关 ${a.gateway}${a.grants ? `；授权 ${a.grants}` : ''}` : null }, `${a.principal} · ${a.role}${a.groups && a.groups.length ? ` · ${a.groups.join(', ')}` : ''}${a.gateway ? ` · 经 ${a.gateway}` : ''}`), h('td', { class: 'mono' }, a.target),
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
    // Behind a trusted gateway the identity comes with every request: no token needed. A
    // refused assertion (403) is shown; without a gateway the service answers 401.
    let message = '';
    try { await signIn(); return; } catch (e) {
      S.session = null;
      if (e.status === 403) message = `网关身份被拒绝：${e.message}`;
    }
    replace(app, loginView(message));
    const t = document.getElementById('token');
    if (t) t.focus();
  };
  root.FEApp = App;
  document.addEventListener('DOMContentLoaded', () => App.boot());
})(window);
