/* FlowEngine Web Studio: version comparison (FR-WEB-062, FR-REPLAY-004). replay.compare
   replays a recording into a base and up to 8 candidate revisions on engines of their own
   and compares every graph output (exact, float tolerance or point cloud); the view shows the
   verdict, the cost of each revision with its delta from the base (latency sums, copies,
   allocator and queue peaks) and per output the digests, pairs and comparator metrics.
   Shadow runs (shadow.status / start / stop) compare a revision online against a running
   deployment's outputs (docs/control-api.md "Version comparison", "Shadow runs"). */
'use strict';

(function (root) {
  const { h, replace, icon, toast, select, confirmDialog } = root.FEDom;
  const C = root.FECore;
  const App = root.FEApp;
  const { S, btn, call, docsOf, docInfo, empty } = App;

  const KINDS = [['exact', '逐字节一致'], ['float', '浮点容差'], ['pointcloud', '点云']];
  const newRule = () => ({ output: '', kind: 'float', absTolerance: '', relTolerance: '', element: '', maxChamfer: '', maxHausdorff: '', declaredLayout: false });
  // The forms and the last results survive re-renders of the view while the page lives.
  const st = {
    form: { recording: '', graph: '', baseRevision: '', candidates: [], comparators: [], pairing: 'order', timeMode: 'deterministic', allowPartialPackets: false, timeoutS: '' },
    result: null, running: false, recordings: null,
    shadow: { dep: '', report: null, error: '', form: { revision: '', comparators: [], pairing: 'frame', workers: '2', queuePackets: '', maxPending: '' } },
  };

  // Recordings, graphs and deployments of the selected engine.
  const initial = JSON.stringify(st);
  App.resets.push(() => Object.assign(st, JSON.parse(initial)));

  const revOptions = (graph, withCurrent) => {
    const info = docInfo('graph', graph);
    const revs = info ? info.revisions.map(r => [String(r.revision), `r${r.revision}${r.revision === info.current ? '（当前）' : ''}`]) : [];
    return withCurrent ? [['', '当前版本'], ...revs] : revs;
  };
  const pass = (ok, yes, no) => h('span', { class: `pill ${ok ? 'st-good' : 'st-crit'}` }, h('i', { class: 'dot' }), ok ? yes || '通过' : no || '不通过');
  // The comparator of an output; one picked by a node type's declared non-determinism says so,
  // with the tolerance it applied (NFR-DET-002).
  const comparatorText = o => {
    const d = o.comparatorSource === 'declared' ? o.declared : null;
    if (!d) return o.comparator;
    const tol = d.determinism === 'Numeric' ? ` · abs ${d.absTolerance} · rel ${d.relTolerance}` : '';
    return `${o.comparator}（${d.nodeType} 声明 ${d.determinism}${tol}）`;
  };
  const digest = d => (d ? h('span', { class: 'mono', title: d.digest }, `${d.packets} · ${String(d.digest).slice(0, 10)}…`) : h('span', { class: 'muted' }, '无'));

  // Comparator rows (shared by replay.compare and shadow.start).
  function rulesEditor(rules, redraw) {
    return h('div', { class: 'cmp-rules' },
      rules.map((r, i) => {
        const upd = (k, re) => e => { r[k] = e.target.type === 'checkbox' ? e.target.checked : e.target.value; if (re) redraw(); };
        const num = (k, label, ph) => h('input', { class: 'inp num', value: r[k], placeholder: ph || label, title: label, 'aria-label': label, oninput: upd(k) });
        return h('div', { class: 'cmp-rule' },
          h('input', { class: 'inp mono', value: r.output, placeholder: '输出名', 'aria-label': '输出名', oninput: upd('output') }),
          select(KINDS, r.kind, { 'aria-label': '比较器', onchange: upd('kind', true) }),
          r.kind === 'float' ? [num('absTolerance', '绝对容差', 'abs 1e-4'), num('relTolerance', '相对容差', 'rel'),
            select([['', '按数据类型'], ['f32', 'f32'], ['f64', 'f64']], r.element, { 'aria-label': '元素类型', onchange: upd('element') })] : null,
          r.kind === 'pointcloud' ? [num('maxChamfer', 'Chamfer 上限'), num('maxHausdorff', 'Hausdorff 上限'),
            h('label', { class: 'chk', title: '数据类型不是 fe.points.xyz_f32 的输出按 xyz float32 点读取' }, h('input', { type: 'checkbox', checked: r.declaredLayout, onchange: upd('declaredLayout') }), 'xyz f32')] : null,
          btn('', { cls: 'sm icon ghost', icon: 'x', title: '移除', on: () => { rules.splice(i, 1); redraw(); } }));
      }),
      h('div', { class: 'inline' }, btn('添加比较器', { cls: 'sm', icon: 'plus', disabled: rules.length >= 64, on: () => { rules.push(newRule()); redraw(); } }),
        h('span', { class: 'muted' }, '没有比较器的输出按逐字节一致比较。')));
  }

  App.views.compare = async function (el) {
    const graphs = docsOf('graph').filter(d => d.current);
    const f = st.form;
    if (!f.graph && graphs.length) f.graph = graphs[0].name;
    if (!f.candidates.length && f.graph) f.candidates.push({ graph: f.graph, revision: '' });
    const formHost = h('div', { class: 'panel pad blk' });
    const resultHost = h('div');
    const shadowHost = h('div');
    replace(el, h('div', { class: 'page' },
      h('div', { class: 'phead' }, h('div', null, h('h1', null, '版本对比'),
        h('div', { class: 'meta' }, h('span', null, '同一录制回放到多个已发布版本并比较输出与成本；影子运行在线对比运行中的部署'), h('span', null, '版本对比需要「录制」权限，影子运行需要「调试」权限，每次调用记入审计')))),
      h('div', { class: 'sect first' }, h('header', null, h('h2', null, '回放对比'), h('span', { class: 'muted' }, 'replay.compare')), h('div', { class: 'cmp' }, formHost, resultHost)),
      h('div', { class: 'sect' }, h('header', null, h('h2', null, '影子运行'), h('span', { class: 'muted' }, 'shadow.status · start · stop')), shadowHost)));
    let left = false;
    let timer = 0;
    App.onLeave = () => { left = true; clearTimeout(timer); };

    if (!st.recordings) {
      try { st.recordings = await call('recordings.list', {}, null); } catch (_) { st.recordings = []; }
    }

    function drawForm() {
      if (!graphs.length) { replace(formHost, empty('还没有已发布的 Graph。')); return; }
      const recs = st.recordings || [];
      const field = (label, control, full) => h('label', { class: `field${full ? ' full' : ''}` }, h('span', { class: 'lbl' }, label), control);
      const upd = (k, re) => e => { f[k] = e.target.type === 'checkbox' ? e.target.checked : e.target.value; if (re) drawForm(); };
      replace(formHost,
        h('div', { class: 'fields' },
          field('录制', select([['', '（进行中或最近一次）'], ...recs.map(r => [r.name, `${r.name}${r.active ? ' · 进行中' : ''} · ${C.fmtBytes(r.bytes)}`])], f.recording, { onchange: upd('recording'), 'aria-label': '录制' }), true),
          field('Graph', select(graphs.map(d => d.name), f.graph, { 'aria-label': 'Graph', onchange: e => {
            f.graph = e.target.value; f.baseRevision = ''; f.candidates = [{ graph: f.graph, revision: '' }]; drawForm();
          } })),
          field('基线版本', select(revOptions(f.graph, true), f.baseRevision, { onchange: upd('baseRevision'), 'aria-label': '基线版本' }))),
        h('div', { class: 'lbl' }, `候选版本（${f.candidates.length} / 8）`),
        f.candidates.map((c, i) => h('div', { class: 'inline' },
          select(graphs.map(d => d.name), c.graph, { 'aria-label': `候选 ${i + 1} Graph`, onchange: e => { c.graph = e.target.value; c.revision = ''; drawForm(); } }),
          select(revOptions(c.graph, true), c.revision, { 'aria-label': `候选 ${i + 1} 版本`, onchange: e => { c.revision = e.target.value; } }),
          btn('', { cls: 'sm icon ghost', icon: 'x', title: '移除候选', disabled: f.candidates.length <= 1, on: () => { f.candidates.splice(i, 1); drawForm(); } }))),
        h('div', { class: 'inline' }, btn('添加候选', { cls: 'sm', icon: 'plus', disabled: f.candidates.length >= 8, on: () => { f.candidates.push({ graph: f.graph, revision: '' }); drawForm(); } })),
        h('div', { class: 'lbl' }, '比较器'),
        rulesEditor(f.comparators, drawForm),
        h('div', { class: 'fields' },
          field('配对', select([['order', '按顺序'], ['frame', '按 stream key + frame']], f.pairing, { onchange: upd('pairing'), 'aria-label': '配对' })),
          field('时间模式', select([['deterministic', '确定性'], ['original', '原始时间'], ['virtual', '虚拟时钟']], f.timeMode, { onchange: upd('timeMode'), 'aria-label': '时间模式' })),
          field('超时（秒，≤ 30）', h('input', { class: 'inp num', value: f.timeoutS, placeholder: '30', oninput: upd('timeoutS'), 'aria-label': '超时' })),
          h('label', { class: 'chk' }, h('input', { type: 'checkbox', checked: f.allowPartialPackets, onchange: upd('allowPartialPackets') }), '允许不完整 Packet')),
        h('div', { class: 'inline' }, btn(st.running ? '对比中…' : '运行对比', {
          cls: 'primary', icon: 'cmp', perm: 'record', disabled: st.running, on: async () => {
            const args = C.compareArgs(f);
            if (args.error) { toast(args.error, 'warn'); return; }
            st.running = true; drawForm();
            try { st.result = await call('replay.compare', args, '版本对比'); } catch (e) { st.result = { error: `${e.code}: ${e.message}` }; } finally { st.running = false; }
            if (left) return;
            drawForm(); drawResult();
          },
        }), h('span', { class: 'muted' }, '每个版本在独立引擎上回放，不影响运行中的部署；整个调用最多 30 秒。')));
    }

    function costRow(label, r, delta) {
      const c = r.cost;
      const cell = (k, fmt) => h('td', { class: 'r mono' }, fmt(c[k]), delta ? h('div', { class: `delta ${delta[k] > 0 ? 'up' : delta[k] < 0 ? 'down' : ''}` }, C.fmtDelta(delta[k], fmt)) : null);
      return h('tr', null, h('td', null, label), h('td', { class: 'mono' }, `${r.graph} r${r.revision}`), h('td', { class: 'r mono' }, C.fmtCount(r.packets)),
        h('td', null, r.runState, r.status && r.status !== 'OK' && r.status !== 'Ok' ? h('div', { class: 'muted wrap' }, r.status) : null),
        cell('latencyP50SumNs', C.fmtNs), cell('latencyP99SumNs', C.fmtNs), cell('payloadCopies', String), cell('copiedBytes', C.fmtBytes),
        cell('allocatorPeakBytes', C.fmtBytes), cell('queuePeakBytes', C.fmtBytes));
    }
    function drawResult() {
      const r = st.result;
      if (!r) { replace(resultHost, empty('选择录制与版本后运行对比。')); return; }
      if (r.error) { replace(resultHost, h('p', { class: 'warnline' }, h('span', { class: 'ico-crit' }, icon('crit')), h('span', null, r.error))); return; }
      replace(resultHost,
        h('div', { class: 'blk' },
          h('div', { class: 'h' }, h('h3', null, `录制 ${r.recording}`), pass(r.pass, '全部通过', '存在差异'), h('span', { class: 'grow' }),
            h('span', { class: 'muted' }, `配对 ${r.pairing} · 时间 ${r.timeMode}`)),
          h('div', { class: 'tscroll' }, h('table', { class: 't' },
            h('thead', null, h('tr', null, ['', '版本', 'Packet', '状态', 'p50 和', 'p99 和', 'Payload 拷贝', '拷贝字节', '分配峰值', '队列峰值'].map((x, i) => h('th', { class: i === 2 || i > 3 ? 'r' : '' }, x)))),
            h('tbody', null, costRow('基线', r.base), r.candidates.map((c, i) => costRow(`候选 ${i + 1}`, c, c.delta))))),
          h('p', { class: 'muted note' }, '时延为各节点分位数之和；候选行下方是相对基线的变化。'),
          r.candidates.map((c, i) => h('div', { class: 'blk sub' },
            h('div', { class: 'h' }, h('h3', null, `候选 ${i + 1} · `, h('span', { class: 'mono' }, `${c.graph} r${c.revision}`)), pass(c.pass), h('span', { class: 'grow' }),
              h('span', { class: 'muted' }, `${c.outputs.filter(o => !o.pass).length} / ${c.outputs.length} 个输出不一致`)),
            c.outputs.length ? h('div', { class: 'tscroll' }, h('table', { class: 't' },
              h('thead', null, h('tr', null, ['输出', '比较器', '结果', '基线', '候选', '配对', '未配对 基线/候选', '指标', '说明'].map(x => h('th', null, x)))),
              h('tbody', null, c.outputs.map(o => h('tr', { class: o.pass ? '' : 'warnrow' },
                h('td', { class: 'mono' }, o.name), h('td', null, comparatorText(o)), h('td', null, pass(o.pass)), h('td', null, digest(o.base)), h('td', null, digest(o.candidate)),
                h('td', { class: 'r mono' }, String(o.pairs)), h('td', { class: 'r mono' }, `${o.unpairedBase} / ${o.unpairedCandidate}`),
                h('td', { class: 'mono muted wrap' }, C.fmtMetrics(o.metrics)), h('td', { class: 'wrap' }, o.detail || '')))))) : empty('没有图输出。'),
            c.truncatedOutputs ? h('p', { class: 'muted note' }, `另有 ${c.truncatedOutputs} 个输出未列出（每个候选最多 256 个）。`) : null))));
    }

    /* shadow runs */
    const sh = st.shadow;
    async function loadShadow() {
      clearTimeout(timer);
      if (left) return;
      if (sh.dep) {
        try { sh.report = await call('shadow.status', { deployment: Number(sh.dep) }, null); sh.error = ''; } catch (e) {
          sh.report = null;
          sh.error = e.status === 404 ? '' : `${e.code}: ${e.message}`;  // 404: no shadow run (or no deployment).
        }
      } else { sh.report = null; sh.error = ''; }
      if (left) return;
      if (!shadowHost.contains(document.activeElement)) drawShadow();
      if (sh.report && sh.report.active) timer = setTimeout(loadShadow, 2000);
    }
    function drawShadow() {
      const deps = [...S.deployments.values()];
      const dep = sh.dep ? S.deployments.get(Number(sh.dep)) : null;
      const r = sh.report;
      const depSel = select([['', deps.length ? '选择部署…' : '没有部署'], ...deps.map(d => [String(d.id), `部署 #${d.id} · ${d.graph} r${d.graphRevision} · ${root.FEDom.STATE_ZH[d.progress.state] || d.progress.state}`])], sh.dep, {
        'aria-label': '影子运行的部署', onchange: e => { sh.dep = e.target.value; sh.form.revision = ''; loadShadow(); },
      });
      const parts = [h('div', { class: 'inline' }, depSel, sh.dep ? btn('刷新', { cls: 'sm', icon: 'retry', on: loadShadow }) : null)];
      if (sh.error) parts.push(h('p', { class: 'warnline' }, h('span', { class: 'ico-crit' }, icon('crit')), h('span', null, sh.error)));
      if (dep && r) parts.push(shadowReport(r));
      else if (dep) parts.push(h('p', { class: 'muted' }, '这个部署没有影子运行。'));
      if (dep && !(r && r.active)) parts.push(shadowStart(dep));
      replace(shadowHost, h('div', { class: 'panel pad blk' }, parts));
    }
    function shadowReport(r) {
      return h('div', { class: 'blk' },
        h('div', { class: 'h' }, h('h3', null, '影子 ', h('span', { class: 'mono' }, `${r.graph} r${r.revision}`)),
          root.FEDom.pill(r.state), r.differences ? pass(false, '', `${r.differences} 处差异`) : r.pairs ? pass(true, '一致') : null, h('span', { class: 'grow' }),
          r.active ? btn('停止影子运行', { cls: 'sm danger', icon: 'stop', perm: 'debug', on: async () => {
            const ok = await confirmDialog({ title: `停止部署 #${r.deployment} 的影子运行`, ok: '停止', danger: true,
              lines: ['影子引擎停止并给出最终报告；生产部署不受影响。操作记入审计日志。'] });
            if (!ok) return;
            sh.report = await call('shadow.stop', { deployment: r.deployment }, '停止影子运行');
            drawShadow();
          } }) : null),
        r.status ? h('p', { class: 'warnline' }, h('span', { class: 'ico-crit' }, icon('crit')), h('span', null, `${r.status.code}: ${r.status.message}`)) : null,
        h('div', { class: 'mstats' }, [['送入', C.fmtCount(r.fed)], ['提供', C.fmtCount(r.offered)], ['丢弃', `${C.fmtCount(r.dropped)} · ${C.fmtBytes(r.droppedBytes)}`],
          ['队列', `${r.queued} / 峰值 ${r.queuePeak}`], ['持有', `${C.fmtBytes(r.heldBytes)} / 峰值 ${C.fmtBytes(r.heldPeakBytes)}`], ['配对', C.fmtCount(r.pairs)], ['差异', C.fmtCount(r.differences)]]
          .map(([k, v]) => h('div', null, h('b', null, v), h('span', null, k)))),
        h('div', { class: 'tscroll' }, h('table', { class: 't' },
          h('thead', null, h('tr', null, ['输出', '比较器', '生产', '影子', '配对', '差异', '未配对 生产/影子', '待配对'].map(x => h('th', null, x)))),
          h('tbody', null, r.outputs.map(o => h('tr', { class: o.differences ? 'warnrow' : '' }, h('td', { class: 'mono' }, o.name, !o.inProduction || !o.inShadow ? h('span', { class: 'muted' }, ` · 仅${o.inProduction ? '生产' : '影子'}`) : null),
            h('td', null, o.comparator), h('td', { class: 'r mono' }, C.fmtCount(o.productionPackets)), h('td', { class: 'r mono' }, C.fmtCount(o.shadowPackets)),
            h('td', { class: 'r mono' }, C.fmtCount(o.pairs)), h('td', { class: 'r mono' }, C.fmtCount(o.differences)),
            h('td', { class: 'r mono' }, `${o.unpairedProduction} / ${o.unpairedShadow}`), h('td', { class: 'r mono' }, `${o.pendingProduction} / ${o.pendingShadow}`)))))),
        r.recentDifferences.length ? [h('div', { class: 'lbl' }, `最近的差异（最多 64 条）`),
          h('div', { class: 'tscroll' }, h('table', { class: 't' },
            h('thead', null, h('tr', null, ['#', '输出', 'stream / frame', '生产 Packet', '影子 Packet', '指标', '说明'].map(x => h('th', null, x)))),
            h('tbody', null, r.recentDifferences.slice().reverse().map(d => h('tr', null, h('td', { class: 'mono' }, String(d.id)), h('td', { class: 'mono' }, d.output),
              h('td', { class: 'mono' }, `${d.streamKey} / ${d.sequence}`), h('td', { class: 'mono' }, String(d.productionPacketId)), h('td', { class: 'mono' }, String(d.shadowPacketId)),
              h('td', { class: 'mono muted wrap' }, C.fmtMetrics(d.metrics)), h('td', { class: 'wrap' }, d.detail))))))] : null,
        r.shadow ? h('p', { class: 'muted note' }, `源节点 ${r.shadow.sourceNode || '—'} · 移除 ${r.shadow.removedNodes.length} 个节点 · 桩替换 ${r.shadow.stubbedNodes.length} 个副作用节点 · 比较输出 ${r.shadow.comparedOutputs.join(', ') || '—'}`) : null);
    }
    function shadowStart(dep) {
      const f2 = sh.form;
      const upd = k => e => { f2[k] = e.target.value; };
      const revs = revOptions(dep.graph, false);
      if (!f2.revision && revs.length) f2.revision = revs[revs.length - 1][0];
      return h('div', { class: 'blk sub' }, h('h3', null, '启动影子运行'),
        h('div', { class: 'fields' },
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, `${dep.graph} 的版本`), select(revs, f2.revision, { onchange: upd('revision'), 'aria-label': '影子版本' })),
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, '配对'), select([['frame', '按 stream key + frame'], ['order', '按顺序']], f2.pairing, { onchange: upd('pairing'), 'aria-label': '配对' })),
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, 'Worker（1–16）'), h('input', { class: 'inp num', value: f2.workers, oninput: upd('workers'), 'aria-label': 'Worker' })),
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, '队列 Packet'), h('input', { class: 'inp num', value: f2.queuePackets, placeholder: '默认', oninput: upd('queuePackets'), 'aria-label': '队列 Packet' })),
          h('label', { class: 'field' }, h('span', { class: 'lbl' }, '待配对上限（1–4096）'), h('input', { class: 'inp num', value: f2.maxPending, placeholder: '默认', oninput: upd('maxPending'), 'aria-label': '待配对上限' }))),
        rulesEditor(f2.comparators, drawShadow),
        h('div', { class: 'inline' }, btn('启动影子运行', { cls: 'primary', icon: 'play', perm: 'debug', disabled: !revs.length, on: async () => {
          const comparators = [];
          for (const row of f2.comparators) {
            if (!String(row.output || '').trim()) continue;
            const c = C.comparatorRule(row);
            if (c.error) { toast(c.error, 'warn'); return; }
            comparators.push(c);
          }
          const int = v => (String(v).trim() === '' ? undefined : Number(v));
          const ok = await confirmDialog({
            title: `在部署 #${dep.id} 旁启动影子运行`, ok: '启动',
            warn: '被影子的图段大约多用一倍 CPU 与内存（另加影子持有的 Packet，有上限）。',
            lines: ['影子只读取生产 Packet（共享，不复制，跟不上时只对影子丢弃），副作用节点被桩替换；生产部署不被修改，也不会被标记为调试污染。',
              '影子随部署的这次运行结束，或在此停止。启动与停止记入审计日志。'],
          });
          if (!ok) return;
          sh.report = await call('shadow.start', JSON.parse(JSON.stringify({
            deployment: dep.id, graph: { graph: dep.graph, revision: Number(f2.revision) }, comparators, pairing: f2.pairing,
            workers: int(f2.workers), queuePackets: int(f2.queuePackets), maxPending: int(f2.maxPending),
          })), '启动影子运行');
          toast('影子运行已启动');
          loadShadow();
        } }), h('span', { class: 'muted' }, '需要运行中的部署；每个部署最多一个影子，全服务最多 4 个。')));
    }

    drawForm();
    drawResult();
    drawShadow();
    if (sh.dep) loadShadow();
    App.onLive = () => { if (!shadowHost.contains(document.activeElement) && !(sh.report && sh.report.active)) drawShadow(); };
  };
})(window);
