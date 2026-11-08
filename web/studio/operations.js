/* FlowEngine Web Studio: publishing (Draft→Validate→Publish→Deploy→Start, FR-WEB-040) and
   running (run control and status overview, FR-WEB-041/042/050; a debug-tainted run is marked,
   and the debugger opens from here, FR-WEB-062). */
'use strict';

(function (root) {
  const { h, clear, replace, icon, pill, toast, select, confirmDialog, kv } = root.FEDom;
  const C = root.FECore;
  const App = root.FEApp;
  const { S, btn, call, can, go, docInfo, docsOf, empty, pager } = App;

  /* ---------- publish ---------- */

  // Step results survive re-renders of the view while the same document is shown.
  const pubState = { key: '', steps: {} };
  App.views.publish = async function (el) {
    const kind = S.query.kind === 'runplan' ? 'runplan' : 'graph';
    const list = docsOf(kind);
    const name = S.arg || (list[0] && list[0].name) || '';
    if (pubState.key !== `${kind}:${name}`) pubState.steps = {};
    pubState.key = `${kind}:${name}`;
    const st = pubState.steps;
    const host = h('div');
    replace(el, h('div', { class: 'page' },
      h('div', { class: 'phead' }, h('div', null, h('h1', null, '发布与启动'),
        h('div', { class: 'meta' }, h('span', null, 'Draft → Validate → Publish → Deploy → Start，每一步的结果和错误都保留在此（FR-WEB-040）'))),
      h('div', { class: 'actions' },
        h('div', { class: 'seg' }, ['graph', 'runplan'].map(k => h('button', { type: 'button', 'aria-pressed': String(kind === k), onclick: () => go('publish', '', k === 'runplan' ? { kind: k } : null) }, App.KIND_ZH[k]))),
        list.length ? select(list.map(d => d.name), name, { 'aria-label': '文档', onchange: e => go('publish', e.target.value, kind === 'runplan' ? { kind } : null) }) : null)),
      host));
    if (!name) { replace(host, empty(`还没有 ${App.KIND_ZH[kind]}。`)); return; }

    const draw = () => {
      const info = docInfo(kind, name);
      const steps = kind === 'graph' ? ['Draft', 'Validate', 'Publish', 'Deploy', 'Start'] : ['Draft', 'Validate', 'Publish', 'Start'];
      const status = k => st[k] ? (st[k].error ? 'err' : 'done') : k === 'Draft' && info && (info.hasDraft || info.current) ? 'done' : '';
      const cur = steps.find(k => status(k) !== 'done') || steps[steps.length - 1];
      const desc = {
        Draft: info && info.hasDraft ? '有草稿' : '无草稿', Validate: st.Validate ? (st.Validate.error || `${st.Validate.result.errors} 错误 · ${st.Validate.result.warnings} 警告`) : '静态校验草稿',
        Publish: st.Publish ? (st.Publish.error || `r${st.Publish.result.revision}`) : info && info.current ? `当前 r${info.current}` : '未发布',
        Deploy: st.Deploy ? (st.Deploy.error || `部署 #${st.Deploy.result.id}`) : '实例化已发布的 Graph',
        Start: st.Start ? (st.Start.error || '已启动') : '启动运行',
      };
      const record = async (k, fn) => {
        try { st[k] = { result: await fn() }; } catch (e) { st[k] = { error: `${e.code || ''} ${e.message}`.trim() }; App.report(e, k); }
        await App.refreshDocs();
        draw();
      };
      const panel = h('div', { class: 'panel pad blk' });
      const warmHost = h('div');
      const stepper = h('div', { class: `steps n${steps.length}` }, steps.map((k, i) => h('div', { class: `step ${status(k)}${k === cur ? ' cur' : ''}` },
        h('div', { class: 'n' }, h('i', null, status(k) === 'err' ? '!' : String(i + 1)), k), h('div', { class: 'd' }, desc[k]))));
      // Draft: the semantic diff against the current revision.
      const diffHost = h('div');
      if (info && info.hasDraft && info.current) {
        call('documents.diff', { kind, name, from: info.current, to: 'draft' }, null)
          .then(d => replace(diffHost, d.identical ? h('p', { class: 'muted' }, `草稿与 r${info.current} 语义相同。`) : h('div', { class: 'diff' }, d.entries.map(e => h('div', { class: 'row' },
            h('span', { class: `op ${e.change === 'Added' ? 'a' : e.change === 'Removed' ? 'r' : 'm'}` }, e.change === 'Added' ? '+' : e.change === 'Removed' ? '−' : '~'),
            h('span', { class: 'muted' }, e.category), h('span', { class: 'mono' }, e.path, ' ', e.before !== undefined ? h('del', null, JSON.stringify(e.before)) : null, e.after !== undefined ? ` → ${JSON.stringify(e.after)}` : '')))) ))
          .catch(e => replace(diffHost, empty(`无法比较：${e.message}`)));
      } else replace(diffHost, h('p', { class: 'muted' }, info && info.hasDraft ? '首次发布：没有可比较的版本。' : '没有草稿：编辑器中保存草稿后再发布。'));
      const prof = select([['', '（无 Profile）'], ...docsOf('deployment').filter(d => d.current).map(d => [d.name, `${d.name} r${d.current}`])], st.profile || '', { 'aria-label': 'Deployment Profile', onchange: e => { st.profile = e.target.value; } });
      const rc = select([['', '（无 Run Config）'], ...docsOf('runconfig').filter(d => d.current).map(d => [d.name, `${d.name} r${d.current}`])], st.runConfig || '', { 'aria-label': 'Run Config', onchange: e => { st.runConfig = e.target.value; } });
      const mode = select(['ContinuousStream', 'FiniteBatch'], st.mode || 'ContinuousStream', { 'aria-label': '运行模式', onchange: e => { st.mode = e.target.value; } });
      const revSel = select((info ? info.revisions : []).map(r => [String(r.revision), `r${r.revision}${r.revision === info.current ? '（当前）' : ''}`]), info && info.current ? String(info.current) : '', { 'aria-label': '回滚到版本' });
      replace(panel,
        h('div', { class: 'two' },
          h('div', { class: 'blk' }, h('h3', null, '1 · 草稿与语义 Diff'), diffHost,
            h('div', { class: 'inline' }, btn('打开编辑器', { on: () => go(kind === 'graph' ? 'graph' : 'runplan', name) }))),
          h('div', { class: 'blk' },
            h('h3', null, '2 · 校验（含资源检查，FR-WEB-023）'),
            h('div', { class: 'inline' }, btn('校验草稿', { on: () => record('Validate', () => call('documents.validate', { kind, name }, null)), disabled: !(info && info.hasDraft) })),
            st.Validate && st.Validate.result ? App.diagnostics(st.Validate.result) : null,
            h('h3', null, '3 · 发布'),
            h('div', { class: 'inline' }, btn('发布为新版本', {
              cls: 'primary', icon: 'pub', perm: 'publish', disabled: !(info && info.hasDraft),
              on: () => record('Publish', () => call('documents.publish', { kind, name }, null)),
            }),
            info && info.revisions.length > 1 ? [revSel, btn('回滚', {
              perm: 'publish', icon: 'back', on: async () => {
                await call('documents.rollback', { kind, name, revision: Number(revSel.value) }, '回滚');
                toast(`当前版本已回滚为 r${revSel.value}`);
                await App.refreshDocs();
                draw();
              },
            })] : null),
            kind === 'graph' ? [
              h('h3', null, '4 · 部署'),
              h('div', { class: 'inline' }, prof, rc, btn('部署', {
                perm: 'publish', icon: 'pkg', disabled: !(info && info.current),
                on: () => {
                  // Warmup runs inside deployments.create: follow the nodes' reports (FR-NODE-014)
                  // from the event stream until the call returns.
                  const since = S.conn.seq;
                  const paint = () => {
                    const rows = C.runningWarmups(S.events, name, since);
                    replace(warmHost, rows.length ? h('div', { class: 'warm', 'aria-live': 'polite' },
                      h('p', { class: 'muted' }, '节点预热中（Warmup）…'),
                      rows.map(r => h('div', { class: 'mrow' }, h('span', { class: 'mono' }, r.node), h('span', { class: 'muted' }, r.text),
                        r.pct !== null ? h('div', { class: 'meter', role: 'progressbar', 'aria-label': `${r.node} 预热进度`, 'aria-valuenow': String(r.pct), 'aria-valuemin': '0', 'aria-valuemax': '100' }, h('i', { style: { width: `${r.pct}%` } })) : null))) : null);
                  };
                  App.onLive = paint;
                  return record('Deploy', () => {
                    const args = { graph: name };
                    if (prof.value) args.profile = prof.value;
                    if (rc.value) args.runConfig = rc.value;
                    return call('deployments.create', args, null).then(r => { App.refreshDeployment(r.id); return r; });
                  }).finally(() => { App.onLive = null; });
                },
              })),
              warmHost,
              h('h3', null, '5 · 启动'),
              h('div', { class: 'inline' }, mode, btn('启动', {
                cls: 'primary', icon: 'play', perm: 'operate', disabled: !(st.Deploy && st.Deploy.result),
                on: () => record('Start', () => call('deployments.start', { id: st.Deploy.result.id, mode: mode.value }, null).then(r => { App.refreshDeployment(st.Deploy.result.id); return r; })),
              }), st.Start && st.Start.result ? btn('查看运行', { icon: 'run', on: () => go('run', String(st.Deploy.result.id)) }) : null)]
              : [h('h3', null, '4 · 启动 Run'), App.runStarter(name)])));
      replace(host, stepper, panel);
    };
    draw();
  };

  /* ---------- revision cutover and membership changes (deployments.cutover / .membership) ---------- */

  // A cutover report (deployments.cutover, lastCutover, a membership change's `cutover`).
  function cutoverReport(r, title) {
    const v = C.cutoverView(r);
    if (!v) return null;
    const list = (label, items, cls) => items.length ? [h('dt', null, label), h('dd', null, h('div', { class: 'chips' }, items.map(x => h('span', { class: `chip mono ${cls || ''}` }, x))))] : null;
    const outcome = h('span', { class: `pill ${!v.ok ? 'st-crit' : v.downgraded ? 'st-warn' : 'st-good'}` }, h('i', { class: 'dot' }),
      !v.ok ? '未切换' : v.downgraded ? '已切换 · 停止/启动' : '已切换');
    const lists = [list('保留状态', v.carried), list('迁移状态', v.migrated), list('丢弃（离开）', v.dropped, 'x'), list('新建（加入）', v.fresh, 'add')].filter(Boolean);
    return h('div', { class: 'blk' },
      h('div', { class: 'h' }, h('h3', null, title), h('span', { class: 'grow' }), outcome),
      kv([['版本', h('span', { class: 'mono' }, `${r.graph} r${v.from} → ${v.to ? `r${v.to}` : '（未发布）'}`)],
        ['方式', !v.ok ? `${v.mode}（未完成，原运行继续）` : v.downgraded ? 'StopStart：状态未保留，源从头开始' : `${v.mode}：从检查点恢复状态`],
        v.epoch ? ['Membership Epoch', String(v.epoch)] : null,
        v.ok ? ['切换间隔', C.fmtNs(v.gapNs)] : null,
        !v.ok && v.oldState ? ['原运行', pill(v.oldState)] : null,
        v.checkpoint ? ['检查点', h('span', { class: 'mono' }, `#${v.checkpoint.id} · barrier ${v.checkpoint.barrierId} · epoch ${v.checkpoint.configEpoch}${v.checkpoint.exactlyOnce ? ' · exactly-once' : ''}`)] : null,
        v.skipped.length ? ['已消费输入', h('span', { class: 'mono' }, v.skipped.map(([k, n]) => `${k} ${n}`).join(' · '))] : null]),
      lists.length ? h('dl', { class: 'kv' }, lists) : null,
      v.issues.length ? h('div', null, h('p', { class: 'warnline' }, h('span', { class: 'ico-warn' }, icon('warn')),
        h('span', null, v.downgraded ? '新版本不能恢复运行中版本的状态，已降级为停止/启动：' : '新版本不能恢复运行中版本的状态：')),
      h('table', { class: 't diag' }, h('tbody', null, v.issues.map(i => h('tr', null, h('td', { class: 'mono' }, i.node || '—'), h('td', null, i.message)))))) : null,
      v.steps.length ? h('table', { class: 't' }, h('tbody', null, v.steps.map(x => h('tr', null, h('td', { class: 'mono' }, x.step),
        h('td', null, x.ok ? h('span', { class: 'ico-good' }, 'Ok') : h('span', { class: 'ico-crit' }, x.error)), h('td', { class: 'r mono muted' }, C.fmtNs(x.ns)))))) : null);
  }

  // Asks the service what would refuse a cutover before the user confirms one: an open debug
  // session (debug.status) and a shadow run that the cutover ends (shadow.status).
  async function cutoverContext(d) {
    const [dbg, shadow] = await Promise.all([
      call('debug.status', { deployment: d.id }, null).catch(() => null),
      call('shadow.status', { deployment: d.id }, null).catch(() => null)]);
    return { debugOpen: !!(dbg && dbg.open), shadowActive: !!(shadow && shadow.active) };
  }

  const cutState = { dep: 0 };
  const memState = { dep: 0 };
  const freshCut = id => ({ dep: id, rev: -1, target: '', allow: false, busy: false, result: null, error: '', offer: null });
  // Deployment IDs, documents and forms of the selected engine.
  App.resets.push(() => {
    Object.assign(cutState, { dep: 0 }); Object.assign(memState, { dep: 0 });
    pubState.key = ''; pubState.steps = {};
    Object.assign(runState, { nodePage: 0, edgePage: 0, evPage: 0, evKind: '', nodeQ: '' });
  });
  const freshMem = id => ({ dep: id, key: '', doc: null, loadError: '', template: '', remove: new Set(), add: [{ key: '', params: '' }], allow: false, busy: false, result: null, error: '', offer: null });

  // Shown under the run controls of a deployment; `redraw` redraws the run view.
  function cutoverSection(d, redraw) {
    if (cutState.dep !== d.id) Object.assign(cutState, freshCut(d.id));
    if (memState.dep !== d.id) Object.assign(memState, freshMem(d.id));
    const info = docInfo('graph', d.graph);
    const p = d.progress;
    const revs = info ? info.revisions.map(r => r.revision) : [];
    const current = info ? info.current : 0;
    // The target starts at the current revision, again whenever the deployment's changes.
    if (cutState.rev !== d.graphRevision || !revs.includes(Number(cutState.target))) {
      cutState.rev = d.graphRevision;
      cutState.target = String(current || d.graphRevision);
    }
    const gateCut = C.cutoverGate({ canPublish: can('publish'), busy: cutState.busy, state: p.state });
    const revSel = select(revs.map(r => [String(r), `r${r}${r === current ? '（当前）' : ''}${r === d.graphRevision ? '（运行中）' : ''}`]), cutState.target,
      { 'aria-label': '切换到版本', onchange: e => { cutState.target = e.target.value; } });

    // Runs a cutover or membership change; on a refusal over state compatibility it offers
    // the stop/start retry (st.offer holds the arguments).
    const attempt = async (st, command, args, what) => {
      const before = d.lastCutover;
      st.busy = true; st.error = ''; st.offer = null; redraw();
      try {
        st.result = await call(command, args, null);
        toast(`${what}：完成`);
      } catch (e) {
        st.result = null;
        st.error = `${e.code || ''}: ${e.message}`;
        App.report(e, what);
        await App.refreshDeployment(d.id);
        const after = S.deployments.get(d.id);
        if (!args.allowStopStart && C.cutoverDowngradable(e, before, after && after.lastCutover)) st.offer = Object.assign({}, args, { allowStopStart: true });
      } finally { st.busy = false; }
      await Promise.all([App.refreshDeployment(d.id), App.refreshDocs()]);
      redraw();
    };
    const confirmStopStart = () => confirmDialog({ title: `以停止/启动方式切换部署 #${d.id}`, ok: '停止并启动', danger: true,
      warn: '状态不会保留：原运行在 5 s 内优雅停止，新版本以全新状态启动，源从头开始。',
      lines: ['只有在接受丢失运行中状态时才这样做。操作记入审计日志。'] });

    const doCutover = async () => {
      const target = Number(cutState.target);
      const ctx = await cutoverContext(d);
      const why = C.cutoverGate({ canPublish: can('publish'), state: p.state, debugOpen: ctx.debugOpen });
      if (why) { cutState.error = why; redraw(); return; }
      let diff = null;
      if (target !== d.graphRevision) diff = await call('documents.diff', { kind: 'graph', name: d.graph, from: d.graphRevision, to: target }, null).catch(() => null);
      const lines = [];
      if (target === d.graphRevision) lines.push(`目标与运行中的版本相同（r${target}）：重新实例化同一版本并从检查点恢复。`);
      else if (diff) lines.push(diff.identical ? `r${d.graphRevision} 与 r${target} 语义相同。` : `语义变化 ${diff.entries.length} 处：${diff.entries.slice(0, 6).map(x => `${x.change === 'Added' ? '+' : x.change === 'Removed' ? '−' : '~'}${x.path}`).join('，')}${diff.entries.length > 6 ? ' …' : ''}`);
      if (ctx.shadowActive) lines.push('部署上的影子运行会随切换成功而结束。');
      lines.push(cutState.allow ? '若两个版本不能互相恢复状态，将降级为停止/启动（状态不保留）。' : '若两个版本不能互相恢复状态，切换被拒绝，原运行不受影响。');
      const ok = await confirmDialog({ title: `把部署 #${d.id} 从 r${d.graphRevision} 切换到 r${target}`, ok: '切换',
        warn: '运行在检查点屏障处排空并暂停，新版本从检查点恢复后启动，原运行停止；任何一步失败原运行从暂停处继续。', lines });
      if (!ok) return;
      await attempt(cutState, 'deployments.cutover', { id: d.id, revision: target, allowStopStart: cutState.allow }, '版本切换');
    };

    const cutPanel = h('div', { class: 'panel pad blk' },
      h('h3', null, '切换版本（Warm Cutover）'),
      h('div', { class: 'inline wrap' }, revSel,
        h('label', { class: 'chk' }, h('input', { type: 'checkbox', checked: cutState.allow, onchange: e => { cutState.allow = e.target.checked; } }), '不兼容时允许停止/启动'),
        btn(cutState.busy ? '切换中…' : '切换…', { cls: 'primary', icon: 'retry', perm: 'publish', disabled: !!gateCut, title: gateCut || null, on: doCutover })),
      h('p', { class: 'muted' }, '需要「发布」权限；调试会话打开时被拒绝；成功的切换会结束影子运行。没有预检接口：不兼容时服务拒绝切换并列出原因，原运行不受影响。'),
      cutState.error ? h('p', { class: 'warnline' }, h('span', { class: 'ico-crit' }, icon('crit')), h('span', { class: 'wrap' }, cutState.error)) : null,
      cutState.offer ? h('div', { class: 'inline' }, btn('以停止/启动方式切换…', { cls: 'danger', perm: 'publish', on: async () => {
        if (!(await confirmStopStart())) return;
        await attempt(cutState, 'deployments.cutover', cutState.offer, '版本切换（停止/启动）');
      } })) : null);

    return h('div', { class: 'sect' }, h('header', null, h('h2', null, '版本切换与成员变更'), h('span', { class: 'muted' }, 'deployments.cutover · deployments.membership')),
      h('div', { class: 'two' }, cutPanel, membershipPanel(d, current, redraw, attempt, confirmStopStart)),
      d.lastCutover ? h('div', { class: 'panel pad sect' }, cutoverReport(d.lastCutover, '最近一次切换（lastCutover）')) : null);
  }

  function membershipPanel(d, current, redraw, attempt, confirmStopStart) {
    const st = memState;
    const key = `${d.graph}:${d.graphRevision}`;
    if (st.key !== key) {
      st.key = key; st.doc = null; st.loadError = '';
      if (d.graphRevision) {
        call('documents.get', { kind: 'graph', name: d.graph, revision: d.graphRevision }, null)
          .then(r => { if (st.key === key) { st.doc = r.document; redraw(); } })
          .catch(e => { if (st.key === key) { st.loadError = `${e.code}: ${e.message}`; redraw(); } });
      }
    }
    const head = h('h3', null, '成员变更（设备模板）');
    if (st.loadError) return h('div', { class: 'panel pad blk' }, head, h('p', { class: 'warnline' }, h('span', { class: 'ico-crit' }, icon('crit')), st.loadError));
    if (!d.graphRevision) return h('div', { class: 'panel pad blk' }, head, empty('部署运行的实例没有对应的已发布版本：先切换到一个已发布版本。'));
    if (!st.doc) return h('div', { class: 'panel pad blk' }, head, empty('读取 Graph…'));
    const templates = C.membershipTemplates(st.doc);
    if (!templates.length) return h('div', { class: 'panel pad blk' }, head, empty(`r${d.graphRevision} 没有带 items 的设备模板实例。`));
    if (!templates.some(t => t.id === st.template)) { st.template = templates[0].id; st.remove = new Set(); }
    const tpl = templates.find(t => t.id === st.template);
    const why = C.cutoverGate({ canPublish: can('publish'), busy: st.busy, state: d.progress.state, membership: true, revision: d.graphRevision, current });
    const tplSel = select(templates.map(t => [t.id, `${t.id} · ${t.subgraph} v${t.version} · ${t.items.length} 个成员`]), st.template,
      { 'aria-label': '设备模板', onchange: e => { st.template = e.target.value; st.remove = new Set(); redraw(); } });
    const items = tpl.items.map(x => h('label', { class: 'chk' }, h('input', { type: 'checkbox', checked: st.remove.has(x.key), 'aria-label': `移除 ${x.key}`,
      onchange: e => { if (e.target.checked) st.remove.add(x.key); else st.remove.delete(x.key); } }),
    h('span', { class: 'mono' }, x.key), Object.keys(x.params).length ? h('span', { class: 'muted mono' }, ` ${JSON.stringify(x.params)}`) : null));
    const rows = st.add.map((row, i) => h('div', { class: 'inline' },
      h('input', { class: 'inp mono', value: row.key, placeholder: 'key', 'aria-label': `新成员 ${i + 1} key`, oninput: e => { row.key = e.target.value; } }),
      h('input', { class: 'inp mono', value: row.params, placeholder: '参数 JSON，如 {"count": 5}', 'aria-label': `新成员 ${i + 1} 参数`, oninput: e => { row.params = e.target.value; } }),
      btn('', { cls: 'sm icon ghost', icon: 'x', title: '移除此行', on: () => { st.add.splice(i, 1); if (!st.add.length) st.add.push({ key: '', params: '' }); redraw(); } })));
    const doChange = async () => {
      const args = C.membershipArgs({ id: d.id, remove: [...st.remove], add: st.add, allowStopStart: st.allow }, tpl);
      if (args.error) { toast(args.error, 'warn'); return; }
      const ctx = await cutoverContext(d);
      const again = C.cutoverGate({ canPublish: can('publish'), state: d.progress.state, debugOpen: ctx.debugOpen, membership: true, revision: d.graphRevision, current });
      if (again) { st.error = again; redraw(); return; }
      const lines = [];
      if (args.add.length) lines.push(`加入：${args.add.map(x => x.key).join('、')}（新建状态，源从头开始）`);
      if (args.remove.length) lines.push(`移除：${args.remove.join('、')}（节点连同状态与缓冲的 Packet 一起丢弃）`);
      lines.push(`成功后编辑后的文档发布为 ${d.graph} 的新版本，Membership Epoch ${d.progress.membershipEpoch} → ${d.progress.membershipEpoch + 1}；被拒绝或失败则什么也不发布。`);
      if (ctx.shadowActive) lines.push('部署上的影子运行会随切换成功而结束。');
      const ok = await confirmDialog({ title: `变更部署 #${d.id} 的模板 ${tpl.id}`, ok: '变更成员',
        warn: '整个实例在检查点屏障处暂停后切换到新的成员集合；其他成员保留状态。', lines });
      if (!ok) return;
      await attempt(st, 'deployments.membership', args, '成员变更');
      if (st.result) { st.remove = new Set(); st.add = [{ key: '', params: '' }]; redraw(); }
    };
    const r = st.result;
    return h('div', { class: 'panel pad blk' }, head,
      h('div', { class: 'inline wrap' }, tplSel, h('span', { class: 'muted' }, `Membership Epoch ${d.progress.membershipEpoch}`)),
      h('div', { class: 'lbl' }, '勾选要移除的成员'), h('div', { class: 'chips' }, items),
      h('div', { class: 'lbl' }, '加入的成员'), rows,
      h('div', { class: 'inline wrap' },
        btn('添加一行', { cls: 'sm', icon: 'plus', on: () => { st.add.push({ key: '', params: '' }); redraw(); } }),
        h('label', { class: 'chk' }, h('input', { type: 'checkbox', checked: st.allow, onchange: e => { st.allow = e.target.checked; } }), '不兼容时允许停止/启动'),
        btn(st.busy ? '变更中…' : '变更成员…', { cls: 'primary', icon: 'pkg', perm: 'publish', disabled: !!why, title: why || null, on: doChange })),
      st.error ? h('p', { class: 'warnline' }, h('span', { class: 'ico-crit' }, icon('crit')), h('span', { class: 'wrap' }, st.error)) : null,
      st.offer ? h('div', { class: 'inline' }, btn('以停止/启动方式变更…', { cls: 'danger', perm: 'publish', on: async () => {
        if (!(await confirmStopStart())) return;
        await attempt(st, 'deployments.membership', st.offer, '成员变更（停止/启动）');
      } })) : null,
      r ? kv([['结果', `模板 ${r.instance}：加入 ${r.added.join('、') || '—'}；移除 ${r.removed.join('、') || '—'}`],
        ['版本', h('span', { class: 'mono' }, `r${r.fromRevision} → r${r.revision}（已发布）`)],
        ['Membership Epoch', `${r.previousMembershipEpoch} → ${r.membershipEpoch}`]]) : null);
  }

  /* ---------- run (FR-WEB-041/042/050) ---------- */

  // nodeFilter null = by graph size (C.defaultNodeFilter); ovRun / ovDep: what the overview
  // shows (undefined = the newest running Run, the first running deployment).
  const runState = { nodePage: 0, edgePage: 0, evPage: 0, evKind: '', nodeQ: '', nodeFilter: null, edgeAll: false, ovRun: undefined, ovDep: undefined, engine: undefined };
  App.views.run = function (el) {
    const arg = S.arg;
    const planId = arg.startsWith('plan-') ? Number(arg.slice(5)) : null;
    const depId = planId == null && arg ? Number(arg) : null;
    const listHost = h('div', { class: 'runlist' });
    const mainHost = h('div', { class: 'runmain' });
    replace(el, h('div', { class: 'page' },
      h('div', { class: 'phead' }, h('div', null, h('h1', null, '运行'), h('div', { class: 'meta' }, h('span', null, '状态由事件流实时同步；指标每秒聚合一次。')))),
      h('div', { class: 'runv' }, listHost, mainHost)));
    let lastMetrics = null;
    const monitor = new App.Monitor(m => { lastMetrics = m; drawMain(); });
    // The overview's Run: the metrics of its current phase graph instance (runs.metrics).
    let lastRunMetrics = null;
    const runMonitor = new App.Monitor(m => { lastRunMetrics = m; drawMain(); }, true);
    // Metrics are polled every second; when polls stop arriving (service unreachable) the view
    // says the numbers are old instead of showing them as current.
    let wasStale = false;
    const staleTimer = setInterval(() => {
      const stale = [lastMetrics, lastRunMetrics].some(m => !!m && C.metricsStale(m.at, Date.now()));
      if (stale || stale !== wasStale) { wasStale = stale; drawMain(); }
    }, 1000);
    App.onLeave = () => { monitor.stop(); runMonitor.stop(); clearInterval(staleTimer); };

    // What the overview (no deployment or Run chosen in the list) shows: the chosen or newest
    // running Run and the chosen or first running deployment.
    const overviewPick = () => {
      // IDs belong to an engine: another one was selected since the choice was made.
      if (runState.engine !== S.engine) { runState.engine = S.engine; runState.ovRun = runState.ovDep = undefined; }
      return {
        run: S.runs.get(runState.ovRun) || C.pickRun(S.runs.values()),
        dep: S.deployments.get(runState.ovDep) || C.pickDeployment(S.deployments.values()),
      };
    };
    const watchedId = () => (depId != null ? (S.deployments.has(depId) ? depId : null) : planId == null && overviewPick().dep ? overviewPick().dep.id : null);
    function syncWatch() {
      const want = watchedId();
      if (want !== monitor.id && (want != null || monitor.id != null)) { lastMetrics = null; monitor.watch(want); }
      // Polled while the overview's Run is not done (a done Run has no phase instance).
      const wantRun = depId == null && planId == null ? C.runMetricsTarget(overviewPick().run) : null;
      if (wantRun !== runMonitor.id && (wantRun != null || runMonitor.id != null)) { lastRunMetrics = null; runMonitor.watch(wantRun); }
    }

    function drawList() {
      const deps = [...S.deployments.values()];
      const runs = [...S.runs.values()].sort((a, b) => b.id - a.id);
      replace(listHost,
        h('a', { class: `runitem${depId == null && planId == null ? ' sel' : ''}`, href: '#/run' }, h('span', null, '状态总览')),
        h('div', { class: 'lbl' }, '部署'), deps.length ? deps.map(d => h('a', { class: `runitem${d.id === depId ? ' sel' : ''}`, href: `#/run/${d.id}` },
          h('span', { class: 'mono' }, `#${d.id} ${d.graph}`), h('span', null, d.progress.debugTainted ? App.taintPill() : null, pill(d.progress.state)))) : empty('没有部署'),
        h('div', { class: 'lbl' }, 'Run Plan 运行'), runs.length ? runs.map(r => h('a', { class: `runitem${r.id === planId ? ' sel' : ''}`, href: `#/run/plan-${r.id}` },
          h('span', { class: 'mono' }, `#${r.id} ${r.plan}`), h('span', null, r.debugTainted ? App.taintPill() : null, pill(r.done ? r.outcome : 'Running')))) : empty('没有运行'));
    }

    function controls(d) {
      const p = d.progress;
      // The view redraws every second: the choices live in runState, not in the elements.
      const mode = select(['ContinuousStream', 'FiniteBatch'], runState.startMode || (p.mode === 'FiniteBatch' ? 'FiniteBatch' : 'ContinuousStream'),
        { 'aria-label': '启动模式', onchange: e => { runState.startMode = e.target.value; } });
      const stopMode = select(['Graceful', 'Immediate', 'Abort'], runState.stopMode || 'Graceful',
        { 'aria-label': '停止方式', onchange: e => { runState.stopMode = e.target.value; } });
      const act = (label, command, ic, extra, perm, enabled) => btn(label, {
        icon: ic, cls: command === 'deployments.stop' ? 'danger' : '', perm: perm || 'operate', disabled: !enabled,
        title: enabled ? null : `当前状态 ${p.state} 不可${label}`,
        on: async () => { await call(command, Object.assign({ id: d.id }, extra ? extra() : {}), label); toast(`${label}：#${d.id}`); App.refreshDeployment(d.id); },
      });
      const active = ['Running', 'Starting', 'Paused', 'Pausing', 'Draining'].includes(p.state);
      return h('div', { class: 'runbar' }, mode,
        act('启动', 'deployments.start', 'play', () => ({ mode: mode.value }), 'operate', !active),
        act('暂停', 'deployments.pause', 'pause', null, 'operate', p.state === 'Running'),
        act('恢复', 'deployments.resume', 'play', null, 'operate', p.state === 'Paused'),
        act('排空', 'deployments.drain', 'drain', null, 'operate', p.state === 'Running' || p.state === 'Paused'),
        stopMode, act('停止', 'deployments.stop', 'stop', () => ({ mode: stopMode.value }), 'operate', active),
        h('span', { class: 'grow' }),
        btn('在图上监控', { icon: 'graph', on: () => go('graph', d.graph, { dep: String(d.id) }) }),
        btn('调试', { icon: 'bug', title: '在图编辑器的调试模式中打开此部署（运行中的版本）', on: () => go('graph', d.graph, { mode: 'debug', dep: String(d.id), rev: String(d.graphRevision) }) }),
        btn('删除部署', {
          cls: 'danger', icon: 'x', perm: 'publish', on: async () => {
            await call('deployments.delete', { id: d.id }, '删除部署');
            S.deployments.delete(d.id);
            go('run');
          },
        }));
    }

    function eventsPanel(filter) {
      const kinds = ['', 'RunStateChanged', 'RunPlan', 'Alert', 'ConfigCommitted', 'ConfigRejected', 'Operation', 'CpuDegraded', 'Checkpoint', 'DiskPressure', 'Recording', 'PluginProcess', 'Debug', 'Cutover', 'DomainUpdated', 'WarmupProgress'];
      const evs = S.events.filter(filter).filter(e => !runState.evKind || e.kind === runState.evKind).slice().reverse();
      const pg = C.page(evs, runState.evPage, 30);
      const kindSel = select(kinds.map(k => [k, k || '全部类型']), runState.evKind, { 'aria-label': '事件类型' });
      kindSel.addEventListener('change', () => { runState.evKind = kindSel.value; runState.evPage = 0; drawMain(true); });
      return h('div', { class: 'sect' }, h('header', null, h('h2', null, '事件'), h('span', { class: 'muted' }, `浏览器保留最近 1000 条`), h('span', { class: 'grow' }), kindSel,
        pager(pg, evs.length, n => { runState.evPage = n; drawMain(); })),
      pg.items.length ? h('table', { class: 't ev' }, h('tbody', null, pg.items.map(e => h('tr', null,
        h('td', { class: 'mono muted' }, String(e.sequence)), h('td', { class: 'muted' }, App.fmtTime(e.wallTimeNs)),
        h('td', null, h('span', { class: e.severity === 'ERROR' ? 'ico-crit' : e.severity === 'WARN' ? 'ico-warn' : 'muted' }, e.severity)),
        h('td', { class: 'mono' }, e.kind), h('td', { class: 'mono muted' }, e.node || e.phase || ''), h('td', { class: 'wrap' }, e.message))))) : empty('没有事件。'));
    }

    // A Run Plan run's phases, as the RunPlan events report them (FR-WEB-042).
    function phaseStrip(r) {
      return h('div', { class: 'phstrip' }, C.runPhases(S.events, r).map(({ ev, kind, graph, state, unseen }) =>
        h('div', { class: `phs${state === 'Running' ? ' run' : ''}${state === 'Skipped' ? ' skipped' : ''}` }, h('div', { class: 'h' }, h('b', null, kind), graph ? h('span', { class: 'mono muted', title: '该阶段运行的 Graph（Run 内独立实例，不是部署）' }, graph) : null, h('span', { class: 'grow' }, ''), pill(state)),
          h('span', { class: 'muted' }, ev ? (ev.kind === 'PhaseReused' ? '沿用源 Run 的结果，未重新执行' : `第 ${ev.attempt} 次 · ${ev.kind}`) : unseen ? '页面加载前已进入，无事件记录' : '未开始'))));
    }

    function sampleLabel(m) {
      if (!m) return h('span', { class: 'muted' }, '指标等待中…');
      const stale = C.metricsStale(m.at, Date.now());
      return h('span', { class: stale ? 'stale' : 'muted', title: stale ? '指标每秒轮询一次；连接恢复后自动继续' : null },
        stale ? `指标已 ${Math.round((Date.now() - m.at) / 1000)} s 未更新（连接中断或服务响应慢），下面是 ${App.fmtClock(m.at)} 的数据` : `指标采样 ${App.fmtClock(m.at)}`);
    }

    function alertsPanel(scope) {
      const alerts = C.recentAlerts(S.events, scope, 8);
      return h('div', { class: 'panel pad alerts' }, h('h3', null, '关键告警'), alerts.length ? alerts.map(e => h('div', { class: 'a' },
        h('span', { class: e.severity === 'ERROR' ? 'ico-crit' : 'ico-warn' }, icon(e.severity === 'ERROR' ? 'crit' : 'warn')), h('span', null, e.node ? [h('span', { class: 'mono' }, e.node), ' · '] : null, e.message),
        h('span', { class: 't' }, String(e.sequence)))) : empty('无告警'));
    }

    const seg = (options, value, label, onPick) => h('div', { class: 'seg', role: 'group', 'aria-label': label },
      options.map(([v, zh]) => h('button', { type: 'button', 'aria-pressed': String(v === value), onclick: () => onPick(v) }, zh)));

    // The summary tiles of a statusOverview() result: nodes by state, edges by health, the
    // summed push rate with drops, the Thread Service threads.
    function statusTiles(ov) {
      const parts = (table, counts) => h('div', { class: 'parts' }, Object.keys(table).map(k =>
        h('span', { class: counts[k] ? '' : 'z' }, h('span', { class: `dot ${counts[k] ? table[k].cls : ''}` }), `${table[k].zh} ${counts[k]}`)));
      return h('div', { class: 'tiles' },
        h('div', { class: 'panel tile' }, h('span', { class: 'lbl' }, '节点'), h('div', { class: 'big' }, String(ov.nodes.length), h('small', null, '个')), parts(C.NODE_STATUS, ov.nodeCounts)),
        h('div', { class: 'panel tile' }, h('span', { class: 'lbl' }, 'Edge'), h('div', { class: 'big' }, String(ov.edges.length), h('small', null, '条')), parts(C.EDGE_STATUS, ov.edgeCounts)),
        h('div', { class: 'panel tile' }, h('span', { class: 'lbl' }, 'Edge 推送速率'), h('div', { class: 'big' }, C.fmtRate(ov.pushedRate)),
          h('div', { class: 'parts' }, h('span', { class: ov.droppedRate > 0 ? 'ico-crit' : 'z' }, `丢弃 ${C.fmtRate(ov.droppedRate)}`))),
        h('div', { class: 'panel tile' }, h('span', { class: 'lbl' }, 'Thread Service 线程'), h('div', { class: 'big' }, String(ov.threads), h('small', null, '个')),
          h('div', { class: 'parts' }, h('span', { class: 'z' }, ov.threads ? '节点经 Thread Service 申请的线程' : '没有节点申请线程'))));
    }

    // One cell per node of a statusOverview() result (the worst 1200 when there are more); a click
    // on a cell calls `onPick(nodeId)` when given.
    function nodeStrip(ov, onPick) {
      const STRIP_MAX = 1200;
      const strip = h('div', { class: `nstrip${onPick ? '' : ' static'}`, role: 'img', 'aria-label': `${ov.nodes.length} 个节点的状态` }, ov.nodes.slice(0, STRIP_MAX).map(x =>
        h('i', { class: C.NODE_STATUS[x.status].cls || 'idle', title: `${x.id} · ${C.NODE_STATUS[x.status].zh}`, 'data-id': x.id })),
      ov.nodes.length > STRIP_MAX ? h('span', { class: 'more' }, `仅显示最差的 ${STRIP_MAX} 个`) : null);
      if (onPick) strip.addEventListener('click', e => { if (e.target.dataset && e.target.dataset.id) onPick(e.target.dataset.id); });
      return strip;
    }

    // The deployment's node and edge status on one screen (FR-WEB-042, FR-WEB-050): summary
    // tiles, a strip with one cell per node, the nodes (the problem ones first; graphs over
    // C.OVERVIEW_BIG nodes open on those only), the edges with something to report, and, when
    // `alertScope` is given, the alerts beside the edges. Only a page of each list is in the DOM.
    function statusSections(d, m, alertScope) {
      if (!m) return h('div', { class: 'sect' }, empty('等待指标…'));
      const ov = C.statusOverview(m);
      const nf = runState.nodeFilter || C.defaultNodeFilter(ov.nodes.length);
      const nodes = C.filterNodes(ov.nodes, nf, runState.nodeQ);
      const edges = C.filterEdges(ov.edges, runState.edgeAll);
      const np = C.page(nodes, runState.nodePage, 48);
      const ep = C.page(edges, runState.edgePage, 20);
      const tiles = statusTiles(ov);
      const strip = nodeStrip(ov, id => go('graph', d.graph, { dep: String(d.id), q: id }));
      const nodeQ = h('input', { class: 'inp', placeholder: '筛选节点', value: runState.nodeQ, 'aria-label': '筛选节点' });
      nodeQ.addEventListener('change', () => { runState.nodeQ = nodeQ.value.trim(); runState.nodePage = 0; drawMain(true); });
      const typeOf = n => S.types && S.types.get(n.typeId);
      const cards = np.items.map(x => {
        const n = x.n, st = C.NODE_STATUS[x.status];
        const guarantee = typeOf(n) ? (typeOf(n).placementGuarantee === 'AllThreads' ? '全部线程受 Domain 放置约束' : '仅入口线程受 Domain 放置约束') : '';
        const detail = x.status === 'warming' ? C.warmupView(n.warmup).text : `p95 ${C.fmtNs(n.p95Ns)} · ${C.fmtRate(n.activationsRate)}${n.errors ? ` · ${n.errors} 错误` : ''}`;
        const threads = (n.threads || []).length;
        return h('div', { class: `c ${st.cls}`, title: `${n.typeId} · Domain ${n.domain}${threads ? ` · ${threads} 个线程${guarantee ? `（${guarantee}）` : ''}` : ''}`,
          onclick: () => go('graph', d.graph, { dep: String(d.id), q: n.id }) },
        h('div', { class: 'top1' }, h('span', { class: `dot ${st.cls}` }), h('span', { class: 'mono' }, n.id), h('span', { class: 'st' }, st.zh)),
        h('span', { class: 'muted mono' }, detail, threads ? ` · 线程 ${threads}` : ''));
      });
      const nodeSect = h('div', { class: 'sect' }, h('header', null, h('h2', null, '节点状态'), h('span', { class: 'muted' }, `${nodes.length} / ${ov.nodes.length}`), h('span', { class: 'grow' }),
        seg(C.NODE_FILTERS, nf, '节点范围', v => { runState.nodeFilter = v; runState.nodePage = 0; drawMain(true); }), nodeQ,
        pager(np, null, n => { runState.nodePage = n; drawMain(); })),
      strip,
      cards.length ? h('div', { class: 'nodegrid' }, cards)
        : nf === 'problem' && !runState.nodeQ.trim() ? h('p', { class: 'muted empty' }, `没有异常节点（共 ${ov.nodes.length} 个）。`, ' ', btn('显示全部节点', { cls: 'sm', on: () => { runState.nodeFilter = 'all'; runState.nodePage = 0; drawMain(true); } }))
          : empty('没有符合条件的节点。'));
      const edgeSect = h('div', { class: 'sect' }, h('header', null, h('h2', null, 'Edge 速率与队列'), h('span', { class: 'muted' }, `${edges.length} / ${ov.edges.length}`), h('span', { class: 'grow' }),
        seg([[false, '仅异常'], [true, '全部']], runState.edgeAll, 'Edge 范围', v => { runState.edgeAll = v; runState.edgePage = 0; drawMain(true); }),
        pager(ep, null, n => { runState.edgePage = n; drawMain(); })),
      ep.items.length ? h('div', { class: 'tscroll' }, h('table', { class: 't' }, h('thead', null, h('tr', null, ['Edge', '状态', '策略', '速率', '队列', '峰值', '丢弃/s', '合并/s', 'Spill', '背压'].map((x, i) => h('th', { class: i > 2 ? 'r' : '' }, x)))),
        h('tbody', null, ep.items.map(({ e, status }) => h('tr', { class: C.EDGE_STATUS[status].problem ? 'warnrow' : '' }, h('td', { class: 'mono' }, e.id),
          h('td', { style: { whiteSpace: 'nowrap' } }, h('span', { class: `dot ${C.EDGE_STATUS[status].cls}` }), ` ${C.EDGE_STATUS[status].zh}`), h('td', null, e.policy),
          h('td', { class: 'r mono' }, C.fmtRate(e.pushedRate)), h('td', { class: 'r mono' }, `${e.depth}/${e.maxPackets}`), h('td', { class: 'r mono' }, String(e.peakDepth)),
          h('td', { class: 'r mono' }, C.fmtRate(e.droppedRate)), h('td', { class: 'r mono' }, C.fmtRate(e.coalescedRate || 0)), h('td', { class: 'r mono' }, String(e.spilled)), h('td', { class: 'r mono' }, `${(e.backpressureRate / 1e7).toFixed(1)}%`))))))
        : empty(runState.edgeAll ? '没有 Edge。' : `没有背压、丢弃、合并或将满的队列（共 ${ov.edges.length} 条 Edge）。`));
      return h('div', null, h('div', { class: 'sect' }, tiles),
        nodeSect,
        alertScope ? h('div', { class: 'ovlow' }, edgeSect, h('div', { class: 'sect' }, alertsPanel(alertScope))) : edgeSect);
    }

    function drawDeployment(d) {
      const p = d.progress;
      const m = lastMetrics && lastMetrics.id === d.id ? lastMetrics : null;
      const result = d.result ? (d.result.code === 'Ok' ? '成功' : `${d.result.code}: ${d.result.message}`) : '—';
      return h('div', null,
        h('div', { class: 'phead' }, h('div', null, h('h2', null, `部署 #${d.id} · `, h('span', { class: 'mono' }, `${d.graph} r${d.graphRevision}`), ' ', pill(p.state), p.debugTainted ? [' ', App.taintPill()] : null),
          h('div', { class: 'meta' }, h('span', null, `Profile ${d.profile || '—'}`), h('span', null, `Run Config ${d.runConfig || '—'}`),
            h('span', null, `Run ${p.runId || '—'} · ${p.mode}`), h('span', null, `Config Epoch ${p.configEpoch}`),
            p.debugStops ? h('span', { class: 'ico-warn' }, `${p.debugStops} 个节点被调试器停住`) : null))),
        p.debugTainted ? h('div', { class: 'banner taint', role: 'status' }, icon('warn'),
          h('span', null, h('b', null, '运行已进入调试污染状态'), '：断点命中、单步或 Packet 修改改变了实时行为，这次运行的输出不可作为正式结果；下一次运行清除标记。')) : null,
        controls(d),
        cutoverSection(d, () => drawMain()),
        h('div', { class: 'sect three' },
          h('div', { class: 'panel pad' }, kv([['运行时间', C.fmtNs(p.elapsedNs)], ['Activations', C.fmtCount(p.activations)],
            ['Source Packet', C.fmtCount(p.sourcePackets)], ['Sink Packet', C.fmtCount(p.sinkPackets)],
            ['完成节点', `${p.finishedNodes} / ${p.nodes}`], ['进度', p.fraction >= 0 ? `${(p.fraction * 100).toFixed(0)}%` : '持续流']])),
          h('div', { class: 'panel pad' }, kv([['结果', result], ...Object.entries(d.outputs || {}).map(([k, v]) => [`输出 ${k}`, C.fmtCount(v)]),
            ['指标', sampleLabel(m)]])),
          alertsPanel({ graph: d.graph, runId: p.runId })),
        statusSections(d, m, null),
        eventsPanel(e => e.runId === p.runId || e.graph === d.graph));
    }

    // The node and edge tiles and node strip of Run `r`'s current phase graph instance
    // (runs.metrics), while one is live. The instance belongs to the Run, so the strip opens no
    // monitor view.
    function runPhaseMetrics(r) {
      if (r.done) return null;
      const m = lastRunMetrics && lastRunMetrics.id === r.id ? lastRunMetrics : null;
      if (!m) return h('p', { class: 'muted' }, '阶段指标等待中…');
      if (!m.phase) return h('p', { class: 'muted' }, '当前没有运行中的阶段 Graph（阶段准备、提交中，或在两个阶段之间）。');
      const ov = C.statusOverview(m);
      return h('div', { class: 'runphm' },
        h('div', { class: 'meta' }, h('span', null, `${m.phase} 阶段 · 第 ${m.attempt} 次 · Graph `, h('span', { class: 'mono' }, m.graph), '（Run 内独立实例，每个阶段与重试重新计数）'), sampleLabel(m)),
        statusTiles(ov), nodeStrip(ov, null));
    }

    // 状态总览 (FR-WEB-042): a Run Plan run's phases with the tiles of its current phase graph
    // instance, a deployment's nodes and edges and the alerts of both on one screen. Each phase
    // runs its own graph instance inside the Run (runs.get `phases` names its graph), not a
    // deployment, so the two are chosen separately (the newest running Run, the first running
    // deployment).
    function drawOverview() {
      const { run, dep } = overviewPick();
      const m = dep && lastMetrics && lastMetrics.id === dep.id ? lastMetrics : null;
      const runs = [...S.runs.values()].sort((a, b) => b.id - a.id);
      const deps = [...S.deployments.values()].sort((a, b) => a.id - b.id);
      const runSel = runs.length ? select(runs.map(r => [r.id, `#${r.id} ${r.plan} · ${r.done ? r.outcome : 'Running'}`]), run.id,
        { 'aria-label': '选择 Run Plan 运行', onchange: e => { runState.ovRun = Number(e.target.value); e.target.blur(); syncWatch(); drawMain(true); } }) : null;
      const depSel = deps.length ? select(deps.map(d => [d.id, `#${d.id} ${d.graph} r${d.graphRevision} · ${d.progress.state}`]), dep.id,
        { 'aria-label': '选择部署', onchange: e => { runState.ovDep = Number(e.target.value); e.target.blur(); syncWatch(); drawMain(true); } }) : null;
      const scope = { graph: dep && dep.graph, runId: dep && dep.progress.runId, planRunId: run && run.id };
      return h('div', null,
        h('div', { class: 'phead' }, h('div', null, h('h2', null, '状态总览'),
          h('div', { class: 'meta' }, h('span', null, '阶段、节点、Edge 与告警同屏；点击节点打开图上监控。'), sampleLabel(m)))),
        h('div', { class: 'sect first' }, h('header', null, h('h2', null, 'Run Plan 阶段'), runSel, run ? [pill(run.done ? run.outcome : 'Running'), h('span', { class: 'muted' }, `当前阶段 ${run.currentPhase || '—'}`)] : null,
          h('span', { class: 'grow' }), run ? btn('查看 Run', { cls: 'sm', on: () => go('run', `plan-${run.id}`) }) : null),
        run ? phaseStrip(run) : empty('没有 Run Plan 运行。'),
        run ? runPhaseMetrics(run) : null),
        h('div', { class: 'sect' }, h('header', null, h('h2', null, '部署'), depSel, dep ? pill(dep.progress.state) : null, h('span', { class: 'grow' }),
          dep ? btn('运行控制', { cls: 'sm', on: () => go('run', String(dep.id)) }) : null)),
        dep ? statusSections(dep, m, scope) : h('div', { class: 'ovlow' }, empty('没有部署：发布并部署一个 Graph 后，节点与 Edge 状态显示在这里。'), h('div', { class: 'sect' }, alertsPanel(scope))),
        eventsPanel(e => (dep && (e.runId === dep.progress.runId || e.graph === dep.graph)) || (run && e.planRunId === run.id)));
    }

    function drawPlanRun(r) {
      return h('div', null,
        h('div', { class: 'phead' }, h('div', null, h('h2', null, `Run #${r.id} · `, h('span', { class: 'mono' }, `${r.plan} r${r.planRevision}`), ' ', pill(r.done ? r.outcome : 'Running'), r.debugTainted ? [' ', App.taintPill()] : null),
          h('div', { class: 'meta' }, h('span', null, `当前阶段 ${r.currentPhase || '—'}`),
            r.rerunOf != null ? h('span', null, '重跑自 ', h('a', { href: '#', onclick: e => { e.preventDefault(); go('run', 'plan-' + r.rerunOf); } }, `Run #${r.rerunOf}`), ` 的 ${r.rerunPhase}（Main 未重新执行）`) : null,
            r.status && r.status.code !== 'Ok' ? h('span', { class: 'ico-crit' }, `${r.status.code}: ${r.status.message}`) : null))),
        h('div', { class: 'runbar' },
          btn('结束当前阶段', { icon: 'drain', perm: 'operate', disabled: r.done, on: async () => { await call('runs.stopPhase', { id: r.id }, '结束阶段'); } }),
          btn('取消 Run', { cls: 'danger', icon: 'x', perm: 'operate', disabled: r.done, on: async () => { await call('runs.cancel', { id: r.id }, '取消 Run'); } }),
          // runs.rerun (FR-RUN-008): the phase runs again as a new Run, Main is not executed; the
          // service refuses with the reason when the inputs are gone (shown by call()).
          C.RERUN_PHASES.map(kind => {
            const why = C.rerunGate(r, kind);
            return btn(`重跑 ${kind}`, {
              icon: 'retry', perm: 'operate', disabled: !!why,
              title: why || `作为新的 Run 单独重跑 ${kind}，不重新执行 Main；源 Run 的 Artifact 与冻结快照需仍然有效`,
              on: async () => {
                const next = await call('runs.rerun', { run: r.id, phase: kind }, `重跑 ${kind}`);
                toast(`Run #${next.id} 已启动（重跑 Run #${r.id} 的 ${kind}）`);
                go('run', 'plan-' + next.id);
              },
            });
          }),
          h('span', { class: 'grow' }),
          btn('调试', { icon: 'bug', disabled: r.done, title: r.done ? 'Run 已结束' : '在图编辑器的调试模式中打开当前阶段的 Graph（Phase 断点与按阶段单步）', on: async () => {
            const plan = (await call('documents.get', { kind: 'runplan', name: r.plan, revision: r.planRevision }, '读取 Run Plan')).document;
            const phases = plan.phases || [];
            const phase = phases.find(x => x.kind === r.currentPhase) || phases.find(x => x.kind === 'Main') || phases[0];
            // A graph inline in the Run Plan has no graph document: the editor reads it from the plan.
            go('graph', phase ? phase.graph : '', C.runGraphQuery(plan, r, phase ? phase.graph : ''));
          } }),
          btn('打开 Run Plan', { icon: 'plan', on: () => go('runplan', r.plan) })),
        h('div', { class: 'sect' }, phaseStrip(r)),
        h('div', { class: 'sect' }, alertsPanel({ planRunId: r.id })),
        eventsPanel(e => e.planRunId === r.id));
    }

    function drawMain(force) {
      // Live refreshes wait while the user is typing in a filter.
      if (!force && mainHost.contains(document.activeElement) && /INPUT|SELECT|TEXTAREA/.test(document.activeElement.tagName)) return;
      if (depId != null) {
        const d = S.deployments.get(depId);
        replace(mainHost, d ? drawDeployment(d) : empty(`部署 #${depId} 不存在（服务重启后部署需要重新创建）。`));
      } else if (planId != null) {
        const r = S.runs.get(planId);
        replace(mainHost, r ? drawPlanRun(r) : empty(`Run #${planId} 不存在。`));
      } else {
        replace(mainHost, drawOverview());
      }
    }
    App.onLive = () => {
      // The deployment came back (recreated after a restart), or the overview's first running
      // deployment changed: poll the one shown.
      syncWatch();
      drawList();
      drawMain();
    };
    drawList();
    drawMain();
    syncWatch();
    if (planId != null) App.refreshDocs();
  };
})(window);
