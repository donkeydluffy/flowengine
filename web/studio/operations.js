/* FlowEngine Web Studio: publishing (Draft→Validate→Publish→Deploy→Start, FR-WEB-040) and
   running (run control and status overview, FR-WEB-041/042/050; a debug-tainted run is marked,
   and the debugger opens from here, FR-WEB-062). */
'use strict';

(function (root) {
  const { h, clear, replace, icon, pill, toast, select, kv } = root.FEDom;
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
                on: () => record('Deploy', () => {
                  const args = { graph: name };
                  if (prof.value) args.profile = prof.value;
                  if (rc.value) args.runConfig = rc.value;
                  return call('deployments.create', args, null).then(r => { App.refreshDeployment(r.id); return r; });
                }),
              })),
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

  /* ---------- run (FR-WEB-041/042/050) ---------- */

  const runState = { nodePage: 0, edgePage: 0, evPage: 0, evKind: '', nodeQ: '' };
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
    App.onLeave = () => monitor.stop();

    function drawList() {
      const deps = [...S.deployments.values()];
      const runs = [...S.runs.values()].sort((a, b) => b.id - a.id);
      replace(listHost,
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
      const kinds = ['', 'RunStateChanged', 'RunPlan', 'Alert', 'ConfigCommitted', 'ConfigRejected', 'Operation', 'CpuDegraded', 'Checkpoint', 'DiskPressure', 'Recording', 'PluginProcess', 'Debug', 'Cutover', 'DomainUpdated'];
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

    function drawDeployment(d) {
      const p = d.progress;
      const m = lastMetrics && lastMetrics.id === d.id ? lastMetrics : null;
      const nodes = m ? Object.values(m.nodes).filter(n => !runState.nodeQ || n.id.includes(runState.nodeQ)) : [];
      const edges = m ? Object.values(m.edges).sort((a, b) => (b.backpressureRate + b.droppedRate * 1e9) - (a.backpressureRate + a.droppedRate * 1e9)) : [];
      const np = C.page(nodes, runState.nodePage, 48);
      const ep = C.page(edges, runState.edgePage, 20);
      const alerts = S.events.filter(e => (e.kind === 'Alert' || e.severity === 'ERROR' || e.severity === 'WARN') && (e.runId === p.runId || e.graph === d.graph)).slice(-8).reverse();
      const nodeQ = h('input', { class: 'inp', placeholder: '筛选节点', value: runState.nodeQ, 'aria-label': '筛选节点' });
      nodeQ.addEventListener('change', () => { runState.nodeQ = nodeQ.value.trim(); runState.nodePage = 0; drawMain(true); });
      const result = d.result ? (d.result.code === 'Ok' ? '成功' : `${d.result.code}: ${d.result.message}`) : '—';
      return h('div', null,
        h('div', { class: 'phead' }, h('div', null, h('h2', null, `部署 #${d.id} · `, h('span', { class: 'mono' }, `${d.graph} r${d.graphRevision}`), ' ', pill(p.state), p.debugTainted ? [' ', App.taintPill()] : null),
          h('div', { class: 'meta' }, h('span', null, `Profile ${d.profile || '—'}`), h('span', null, `Run Config ${d.runConfig || '—'}`),
            h('span', null, `Run ${p.runId || '—'} · ${p.mode}`), h('span', null, `Config Epoch ${p.configEpoch}`),
            p.debugStops ? h('span', { class: 'ico-warn' }, `${p.debugStops} 个节点被调试器停住`) : null))),
        p.debugTainted ? h('div', { class: 'banner taint', role: 'status' }, icon('warn'),
          h('span', null, h('b', null, '运行已进入调试污染状态'), '：断点命中、单步或 Packet 修改改变了实时行为，这次运行的输出不可作为正式结果；下一次运行清除标记。')) : null,
        controls(d),
        h('div', { class: 'sect three' },
          h('div', { class: 'panel pad' }, kv([['运行时间', C.fmtNs(p.elapsedNs)], ['Activations', C.fmtCount(p.activations)],
            ['Source Packet', C.fmtCount(p.sourcePackets)], ['Sink Packet', C.fmtCount(p.sinkPackets)],
            ['完成节点', `${p.finishedNodes} / ${p.nodes}`], ['进度', p.fraction >= 0 ? `${(p.fraction * 100).toFixed(0)}%` : '持续流']])),
          h('div', { class: 'panel pad' }, kv([['结果', result], ...Object.entries(d.outputs || {}).map(([k, v]) => [`输出 ${k}`, C.fmtCount(v)]),
            ['指标采样', m ? App.fmtClock(m.at) : '等待…']])),
          h('div', { class: 'panel pad alerts' }, h('h3', null, '关键告警'), alerts.length ? alerts.map(e => h('div', { class: 'a' },
            h('span', { class: e.severity === 'ERROR' ? 'ico-crit' : 'ico-warn' }, icon(e.severity === 'ERROR' ? 'crit' : 'warn')), h('span', null, e.message), h('span', { class: 't' }, String(e.sequence)))) : empty('无告警'))),
        h('div', { class: 'sect' }, h('header', null, h('h2', null, '节点状态'), h('span', { class: 'muted' }, `${nodes.length} 个`), h('span', { class: 'grow' }), nodeQ,
          pager(np, null, n => { runState.nodePage = n; drawMain(); })),
        m ? h('div', { class: 'nodegrid' }, np.items.map(n => h('div', { class: 'c', onclick: () => go('graph', d.graph, { dep: String(d.id), q: n.id }) },
          h('div', { class: 'top1' }, h('span', { class: `dot ${n.errors ? 'crit' : p.state === 'Running' ? 'good' : ''}` }), h('span', { class: 'mono' }, n.id)),
          h('span', { class: 'muted mono' }, `p95 ${C.fmtNs(n.p95Ns)} · ${C.fmtRate(n.activationsRate)}${n.errors ? ` · ${n.errors} 错误` : ''}`)))) : empty('等待指标…')),
        h('div', { class: 'sect' }, h('header', null, h('h2', null, 'Edge 速率与队列'), h('span', { class: 'muted' }, '按背压与丢弃排序'), h('span', { class: 'grow' }),
          pager(ep, edges.length, n => { runState.edgePage = n; drawMain(); })),
        m ? h('div', { class: 'tscroll' }, h('table', { class: 't' }, h('thead', null, h('tr', null, ['Edge', '策略', '速率', '队列', '峰值', '丢弃/s', 'Spill', '背压'].map((x, i) => h('th', { class: i > 1 ? 'r' : '' }, x)))),
          h('tbody', null, ep.items.map(e => h('tr', { class: e.backpressureRate > 0 || e.droppedRate > 0 ? 'warnrow' : '' }, h('td', { class: 'mono' }, e.id), h('td', null, e.policy),
            h('td', { class: 'r mono' }, C.fmtRate(e.pushedRate)), h('td', { class: 'r mono' }, `${e.depth}/${e.maxPackets}`), h('td', { class: 'r mono' }, String(e.peakDepth)),
            h('td', { class: 'r mono' }, C.fmtRate(e.droppedRate)), h('td', { class: 'r mono' }, String(e.spilled)), h('td', { class: 'r mono' }, `${(e.backpressureRate / 1e7).toFixed(1)}%`)))))) : null),
        eventsPanel(e => e.runId === p.runId || e.graph === d.graph));
    }

    function drawPlanRun(r) {
      const phases = new Map();
      for (const e of S.events) if (e.kind === 'RunPlan' && e.planRunId === r.id && e.runEvent && e.runEvent.phase) phases.set(e.runEvent.phase, e.runEvent);
      const order = ['Prepare', 'Main', 'Finalize', 'Cleanup'];
      return h('div', null,
        h('div', { class: 'phead' }, h('div', null, h('h2', null, `Run #${r.id} · `, h('span', { class: 'mono' }, `${r.plan} r${r.planRevision}`), ' ', pill(r.done ? r.outcome : 'Running'), r.debugTainted ? [' ', App.taintPill()] : null),
          h('div', { class: 'meta' }, h('span', null, `当前阶段 ${r.currentPhase || '—'}`), r.status && r.status.code !== 'Ok' ? h('span', { class: 'ico-crit' }, `${r.status.code}: ${r.status.message}`) : null))),
        h('div', { class: 'runbar' },
          btn('结束当前阶段', { icon: 'drain', perm: 'operate', disabled: r.done, on: async () => { await call('runs.stopPhase', { id: r.id }, '结束阶段'); } }),
          btn('取消 Run', { cls: 'danger', icon: 'x', perm: 'operate', disabled: r.done, on: async () => { await call('runs.cancel', { id: r.id }, '取消 Run'); } }),
          btn('重试阶段', { icon: 'retry', disabled: true, title: 'Control API 没有手动重试；阶段按 Run Plan 的 maxRetries 自动重试' }),
          h('span', { class: 'grow' }),
          btn('调试', { icon: 'bug', disabled: r.done, title: r.done ? 'Run 已结束' : '在图编辑器的调试模式中打开当前阶段的 Graph（Phase 断点与按阶段单步）', on: async () => {
            const plan = (await call('documents.get', { kind: 'runplan', name: r.plan, revision: r.planRevision }, '读取 Run Plan')).document;
            const phases = plan.phases || [];
            const phase = phases.find(x => x.kind === r.currentPhase) || phases.find(x => x.kind === 'Main') || phases[0];
            go('graph', phase ? phase.graph : '', { mode: 'debug', run: String(r.id) });
          } }),
          btn('打开 Run Plan', { icon: 'plan', on: () => go('runplan', r.plan) })),
        h('div', { class: 'sect' }, h('div', { class: 'phstrip' }, order.map(k => {
          const ev = phases.get(k);
          const state = ev ? ev.state : (r.currentPhase === k ? 'Running' : '—');
          return h('div', { class: `phs${state === 'Running' ? ' run' : ''}${state === 'Skipped' ? ' skipped' : ''}` }, h('div', { class: 'h' }, h('b', null, k), h('span', { class: 'grow' }), pill(state)),
            h('span', { class: 'muted' }, ev ? `第 ${ev.attempt} 次 · ${ev.kind}` : '未开始'));
        }))),
        eventsPanel(e => e.planRunId === r.id));
    }

    function drawMain(force) {
      // Live refreshes wait while the user is typing in a filter.
      if (!force && mainHost.contains(document.activeElement) && /INPUT|SELECT/.test(document.activeElement.tagName)) return;
      if (depId != null) {
        const d = S.deployments.get(depId);
        replace(mainHost, d ? drawDeployment(d) : empty(`部署 #${depId} 不存在（服务重启后部署需要重新创建）。`));
      } else if (planId != null) {
        const r = S.runs.get(planId);
        replace(mainHost, r ? drawPlanRun(r) : empty(`Run #${planId} 不存在。`));
      } else {
        replace(mainHost, empty('从左侧选择一个部署或 Run Plan 运行。'), eventsPanel(() => true));
      }
    }
    App.onLive = () => {
      // The deployment came back (recreated after a restart): poll it again.
      if (depId != null && monitor.id == null && S.deployments.has(depId)) monitor.watch(depId);
      drawList();
      drawMain();
    };
    drawList();
    drawMain();
    if (depId != null) monitor.watch(depId);
    if (planId != null) App.refreshDocs();
  };
})(window);
