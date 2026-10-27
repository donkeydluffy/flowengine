/* FlowEngine Web Studio: recording policy (FR-WEB-060, FR-REC-001..005). The graph editor's
   record mode toggles recording points on the canvas (ports and edges); this panel sets the
   levels, whole-run and phase points, filters, the trigger window and the resource limits,
   and applies the policy with recording.start (docs/control-api.md "Recording policy").
   The capacity is required (FR-REC-005): a size, or "unbounded" ticked explicitly. What the
   engine does not implement (expression filters, encryption) is shown disabled, never sent. */
'use strict';

(function (root) {
  const { h, replace, icon, toast, select, field, kv } = root.FEDom;
  const C = root.FECore;
  const App = root.FEApp;
  const { S, btn, call, docsOf, go } = App;

  const PACKET_LEVELS = [['HeaderOnly', 'Header only'], ['HeaderMetadata', 'Header + Metadata'], ['FullPayload', '完整 Payload']];
  const PHASES = ['Prepare', 'Main', 'Finalize', 'Cleanup'];
  const DISK_FULL = [['StopRecording', '停止录制'], ['DropOldestSegment', '删除最旧段'], ['DegradeLevel', '降级为 Header only']];
  const OVERFLOW = [['DegradeLevel', '逐级降级，满则丢弃'], ['DropNewest', '丢弃新记录'], ['StopRecording', '停止录制']];
  const COMPRESSION = [['none', '无'], ['fe.lz', 'fe.lz（内置 LZ 压缩）']];
  const MiB = 1 << 20;
  const DAY_NS = 86400e9;

  // Editable policy per graph (kept while the page lives). Numbers are the units the form
  // shows (seconds, MiB, days); toPolicy() converts them.
  const states = new Map();
  App.resets.push(() => states.clear());  // Graphs of the selected engine.
  function stateOf(graph) {
    if (!states.has(graph)) {
      states.set(graph, {
        points: new Map(), run: '', phases: new Set(), phaseLevel: 'HeaderMetadata', timeline: true, artifacts: false,
        streamKeys: '', devices: '', deviceKey: 'device', minFrame: '', maxFrame: '', minEventTimeNs: '', maxEventTimeNs: '', sampleEvery: 1,
        mode: 'Continuous', preS: 5, postS: 5, ringPackets: 4096, ringMiB: 64, onErrorEvents: true, errorCodes: '',
        capacityMiB: '', unbounded: false, compression: 'none',
        bandwidthMiB: 0, retentionDays: 0, maxSegments: 0, diskFull: 'StopRecording', overflow: 'DegradeLevel',
        name: '', profile: '', runMode: 'ContinuousStream',
      });
    }
    return states.get(graph);
  }

  // "edge:a.out->b.in" / "out:a.out" / "in:b.in" -> the point (without level).
  function pointOf(key, graph) {
    const [kind, ref] = [key.slice(0, key.indexOf(':')), key.slice(key.indexOf(':') + 1)];
    if (kind === 'edge') return { kind: 'Edge', graph, edge: ref };
    const [node, port] = C.splitRef(ref);
    return { kind: kind === 'out' ? 'OutputPort' : 'InputPort', graph, node, port };
  }
  const keyOf = p => p.kind === 'Edge' ? `edge:${p.edge}` : `${p.kind === 'OutputPort' ? 'out' : 'in'}:${p.node}.${p.port}`;
  const list = text => String(text || '').split(/[\s,]+/).filter(Boolean);
  const intOrNull = v => (v === '' || v == null ? null : Number(v));

  // FR-REC-005: a capacity in MiB (> 0), or "unbounded" ticked.
  const hasCapacity = st => st.unbounded || (st.capacityMiB !== '' && Number(st.capacityMiB) > 0);

  // The policy JSON of a graph's state. Without a capacity, limits.maxTotalBytes is left out
  // (the engine then names what is missing).
  function toPolicy(graph, st) {
    const points = [...st.points].map(([key, level]) => Object.assign(pointOf(key, graph), { level }));
    if (st.run) points.push({ kind: 'Run', graph, level: st.run });
    for (const phase of st.phases) points.push({ kind: 'Phase', graph, phase, level: st.phaseLevel });
    if (st.timeline) points.push({ kind: 'Run', level: 'Timeline' });
    if (st.artifacts) points.push({ kind: 'Run', level: 'ArtifactManifest' });
    return {
      points,
      filter: {
        streamKeys: list(st.streamKeys).map(Number), deviceKey: st.deviceKey || 'device', devices: list(st.devices),
        minFrame: intOrNull(st.minFrame) || 0, maxFrame: intOrNull(st.maxFrame),
        minEventTimeNs: intOrNull(st.minEventTimeNs), maxEventTimeNs: intOrNull(st.maxEventTimeNs),
        sampleEvery: st.sampleEvery === '' ? 1 : Number(st.sampleEvery),
      },
      mode: st.mode,
      trigger: {
        preWindowNs: Math.round(Number(st.preS) * 1e9), postWindowNs: Math.round(Number(st.postS) * 1e9),
        ringPackets: Number(st.ringPackets), ringBytes: Math.round(Number(st.ringMiB) * MiB),
        onErrorEvents: !!st.onErrorEvents, errorCodes: list(st.errorCodes),
      },
      limits: Object.assign(hasCapacity(st)
        ? { maxTotalBytes: st.unbounded ? 'unbounded' : Math.max(1, Math.round(Number(st.capacityMiB) * MiB)) } : {}, {
        diskFull: st.diskFull, overflow: st.overflow,
        writeBytesPerSecond: Math.round(Number(st.bandwidthMiB) * MiB),
        retentionNs: Math.round(Number(st.retentionDays) * DAY_NS), maxSegments: Number(st.maxSegments),
      }),
      compression: st.compression || 'none',
    };
  }
  // Loads a canonical policy (recording.status) into a state: points of `graph` only.
  function fromPolicy(graph, policy, st) {
    st.points = new Map(); st.run = ''; st.phases = new Set(); st.timeline = false; st.artifacts = false;
    for (const p of policy.points) {
      if (p.level === 'Timeline') st.timeline = true;
      else if (p.level === 'ArtifactManifest') st.artifacts = true;
      else if (p.graph && p.graph !== graph) continue;
      else if (p.kind === 'Run') st.run = p.level;
      else if (p.kind === 'Phase') { st.phases.add(p.phase); st.phaseLevel = p.level; } else st.points.set(keyOf(p), p.level);
    }
    const f = policy.filter, t = policy.trigger, l = policy.limits;
    Object.assign(st, {
      streamKeys: f.streamKeys.join(', '), devices: f.devices.join(', '), deviceKey: f.deviceKey,
      minFrame: f.minFrame || '', maxFrame: f.maxFrame == null ? '' : f.maxFrame,
      minEventTimeNs: f.minEventTimeNs == null ? '' : f.minEventTimeNs, maxEventTimeNs: f.maxEventTimeNs == null ? '' : f.maxEventTimeNs,
      sampleEvery: f.sampleEvery, mode: policy.mode, preS: t.preWindowNs / 1e9, postS: t.postWindowNs / 1e9,
      ringPackets: t.ringPackets, ringMiB: t.ringBytes / MiB, onErrorEvents: t.onErrorEvents, errorCodes: t.errorCodes.join(', '),
      unbounded: l.maxTotalBytes === 'unbounded', capacityMiB: l.maxTotalBytes === 'unbounded' ? '' : l.maxTotalBytes / MiB,
      compression: policy.compression || 'none',
      bandwidthMiB: l.writeBytesPerSecond / MiB, retentionDays: l.retentionNs / DAY_NS,
      maxSegments: l.maxSegments, diskFull: l.diskFull, overflow: l.overflow,
    });
    return st;
  }

  // Inputs bound to st[key].
  function textIn(st, key, attrs) {
    const i = h('input', Object.assign({ class: 'inp', value: st[key] == null ? '' : String(st[key]), spellcheck: 'false' }, attrs || {}));
    i.addEventListener('change', () => { st[key] = i.value.trim(); });
    return i;
  }
  // `unit` null/'' = none; integer fields (counts, frames, nanoseconds) refuse decimals.
  function numIn(st, key, unit, attrs, integer) {
    const i = h('input', Object.assign({ class: 'inp num', inputmode: integer ? 'numeric' : 'decimal', value: st[key] == null ? '' : String(st[key]) }, attrs || {}));
    i.addEventListener('change', () => {
      const v = i.value.trim();
      const ok = integer ? /^\d+$/.test(v) : /^\d+(\.\d+)?$/.test(v);
      if (v !== '' && !ok) { toast(integer ? '需要非负整数' : '需要非负数字', 'warn'); i.value = String(st[key]); return; }
      if (integer && v !== '' && !Number.isSafeInteger(Number(v))) { toast('数值超出浏览器可精确表示的范围（2^53）', 'warn'); i.value = String(st[key]); return; }
      st[key] = v === '' ? '' : Number(v);
    });
    return unit ? h('span', { class: 'unit' }, i, h('span', null, unit)) : i;
  }
  function selIn(st, key, options, onChange) {
    const el = select(options, st[key]);
    el.addEventListener('change', () => { st[key] = el.value; if (onChange) onChange(); });
    return el;
  }
  function chk(label, checked, onChange, attrs) {
    const i = h('input', Object.assign({ type: 'checkbox', checked }, attrs || {}));
    i.addEventListener('change', () => onChange(i.checked));
    return h('label', { class: 'chk' }, i, label);
  }
  const unavailable = (label, text, why) => h('label', { class: 'field' }, h('span', { class: 'lbl' }, label),
    h('input', { class: 'inp', value: text, disabled: true, title: why, 'aria-label': `${label}（不可用）` }));

  const fmtSize = v => C.fmtBytes(v);
  const label = key => key.slice(key.indexOf(':') + 1);
  const kindZh = key => ({ edge: '边', out: '输出端口', in: '输入端口' })[key.slice(0, key.indexOf(':'))];

  // The policy panel of graph `graph` for the inspector. ctx: {changed(), drawTimeline()}.
  function panel(graph, ctx) {
    const st = stateOf(graph);
    const rec = S.recording;
    const active = rec && rec.active;
    const body = h('div', { class: 'ibody' });

    // The recording in progress (or the last one), refreshed in place by status().
    const statusHost = h('div', { class: 'recstatus' });
    status(graph, ctx, statusHost);
    body.append(statusHost);

    // Recording points (FR-REC-001).
    const levelSel = (value, onChange) => {
      const el = select(PACKET_LEVELS, value, { 'aria-label': '录制级别' });
      el.addEventListener('change', () => onChange(el.value));
      return el;
    };
    const rows = [...st.points].map(([key, level]) => h('div', { class: 'recpt' },
      h('span', { class: 'n' }, h('span', { class: 'mono' }, label(key)), h('span', { class: 'muted' }, kindZh(key))),
      levelSel(level, v => { st.points.set(key, v); }),
      btn('', { icon: 'x', cls: 'sm icon ghost', title: `移除录制点 ${label(key)}`, on: () => { st.points.delete(key); ctx.changed(); } })));
    const runLevel = levelSel(st.run || 'HeaderMetadata', v => { if (st.run) st.run = v; });
    const phaseLevel = levelSel(st.phaseLevel, v => { st.phaseLevel = v; });
    body.append(h('div', { class: 'blk sub' },
      h('div', { class: 'h' }, h('h3', null, '录制点'), h('span', { class: 'grow' }), h('span', { class: 'cnt' }, String(st.points.size + (st.run ? 1 : 0) + st.phases.size))),
      rows.length ? rows : h('p', { class: 'muted' }, '在画布上点击端口旁或边中点的圆点添加录制点。'),
      h('div', { class: 'recpt' }, chk('此 Graph 全部输出端口（整个 Run）', !!st.run, on => { st.run = on ? runLevel.value : ''; ctx.changed(); }), runLevel),
      h('div', { class: 'recpt' }, h('span', { class: 'n' }, h('span', null, '阶段'),
        h('span', { class: 'chips' }, PHASES.map(p => chk(p, st.phases.has(p), on => { if (on) st.phases.add(p); else st.phases.delete(p); ctx.changed(); })))), phaseLevel),
      chk('同时录制时间线（Config Epoch / Operation / 阶段 / 事件 / 日志）', st.timeline, on => { st.timeline = on; }),
      chk('Artifact Manifest', st.artifacts, on => { st.artifacts = on; })));

    // Filters (FR-REC-003).
    body.append(h('div', { class: 'blk sub' }, h('h3', null, '过滤'),
      h('div', { class: 'fields' },
        field('Stream Key（逗号分隔）', textIn(st, 'streamKeys', { placeholder: '全部' })),
        field('采样（每 N 个保留 1 个）', numIn(st, 'sampleEvery', '1/N', null, true)),
        field('设备（逗号分隔）', textIn(st, 'devices', { placeholder: '全部' })),
        field('设备元数据键', textIn(st, 'deviceKey')),
        field('Frame ID 起', numIn(st, 'minFrame', '', { placeholder: '0' }, true)),
        field('Frame ID 止', numIn(st, 'maxFrame', '', { placeholder: '不限' }, true)),
        field('Event Time 起（ns）', numIn(st, 'minEventTimeNs', '', { placeholder: '不限' }, true)),
        field('Event Time 止（ns）', numIn(st, 'maxEventTimeNs', '', { placeholder: '不限' }, true)),
        h('div', { class: 'full' }, unavailable('表达式过滤', '不可用', '引擎未实现表达式过滤（FR-REC-003），此项不会发送')))));

    // Trigger and ring window (FR-REC-003/004).
    const modeSeg = h('div', { class: 'seg', role: 'group', 'aria-label': '录制模式' },
      [['Continuous', '连续'], ['Triggered', '异常触发（环形预录）']].map(([m, l]) => h('button', {
        type: 'button', 'aria-pressed': String(st.mode === m), onclick: () => { st.mode = m; ctx.changed(); },
      }, l)));
    const trig = st.mode === 'Triggered';
    body.append(h('div', { class: 'blk sub' }, h('h3', null, '触发与环形窗口'), modeSeg,
      trig ? h('div', { class: 'fields' },
        field('异常前保留', numIn(st, 'preS', 's')),
        field('异常后保留', numIn(st, 'postS', 's')),
        field('环形 Packet 上限', numIn(st, 'ringPackets', '', null, true)),
        field('环形字节上限', numIn(st, 'ringMiB', 'MiB')),
        h('div', { class: 'full' }, chk('引擎错误事件触发', st.onErrorEvents, on => { st.onErrorEvents = on; })),
        h('div', { class: 'full' }, field('仅这些错误码触发（逗号分隔，空 = 任意错误）', textIn(st, 'errorCodes', { placeholder: '如 DataLoss, DeadlineExceeded' }))))
        : h('p', { class: 'muted' }, '每个通过过滤的 Packet 都会写入。时间线与 Artifact Manifest 在两种模式下都连续记录。')));

    // Resources (FR-REC-005, FR-REC-007).
    const capacity = numIn(st, 'capacityMiB', 'MiB', { placeholder: '必填', 'aria-required': 'true', disabled: st.unbounded });
    body.append(h('div', { class: 'blk sub' }, h('h3', null, '容量与资源'),
      h('div', { class: 'fields' },
        field('容量（必填，FR-REC-005）', capacity),
        h('div', { class: 'field' }, h('span', { class: 'lbl' }, '\u00a0'),
          chk('不限容量（直到磁盘满）', st.unbounded, on => { st.unbounded = on; ctx.changed(); })),
        field('写入带宽（0 = 不限）', numIn(st, 'bandwidthMiB', 'MiB/s')),
        field('保留期（0 = 不删）', numIn(st, 'retentionDays', '天')),
        field('最多段数（0 = 不限）', numIn(st, 'maxSegments', '', null, true)),
        field('容量满 / 磁盘满', selIn(st, 'diskFull', DISK_FULL)),
        field('写入队列满', selIn(st, 'overflow', OVERFLOW)),
        field('压缩', selIn(st, 'compression', COMPRESSION)),
        unavailable('加密', '不可用', '录制加密不在里程碑 C 范围（docs/plan-milestone-c.md「不做」）'))),
      h('p', { class: 'muted note' }, '录制在独立的有界队列与写线程中进行，不阻塞实时主路；写盘跟不上时按“写入队列满”策略降级或停止（FR-REC-007）。'));

    // Apply.
    const nameIn = textIn(st, 'name', { placeholder: `${graph}-${stamp()}`, 'aria-label': '录制名称' });
    const checkOut = h('div');
    const policy = () => toPolicy(graph, st);
    body.append(h('div', { class: 'blk sub' }, h('h3', null, '应用'),
      field('录制名称（字母、数字、_ - .）', nameIn),
      h('div', { class: 'inline' },
        btn('校验策略', { on: async () => {
          if (!hasCapacity(st)) { toast('请填写录制容量，或勾选“不限容量”（FR-REC-005）', 'warn'); return; }
          const r = await call('recording.validate', { policy: policy() }, '校验策略');
          replace(checkOut, h('p', { class: 'warnline' }, h('span', { class: 'ico-good' }, icon('ok')), `策略有效：${r.points.length} 个录制点 · ${r.mode === 'Triggered' ? '异常触发' : '连续'}`));
        } }),
        btn('开始录制', { cls: 'primary', icon: 'rec', perm: 'record', disabled: active, title: active ? '已有录制在进行' : null, on: async () => {
          const name = st.name || nameIn.placeholder;
          if (!/^[A-Za-z0-9_-][A-Za-z0-9_.-]*$/.test(name)) { toast('名称只能包含字母、数字、_ - .', 'warn'); return; }
          if (!hasCapacity(st)) { toast('请填写录制容量，或勾选“不限容量”（FR-REC-005）', 'warn'); return; }
          await call('recording.start', { directory: name, policy: policy() }, '开始录制');
          S.recording = await call('recording.status', {}, null);
          st.name = '';
          toast(`录制 ${name} 已开始；之后新建的部署与 Run 会被录制`);
          ctx.changed();
          ctx.drawTimeline(name);
        } })),
      checkOut,
      h('p', { class: 'muted note' }, '录制覆盖开始之后新建的部署与 Run Plan 运行（每条边的录制点在实例创建时确定），已有部署需重新部署。')));

    // Deploy and start this graph under the recording.
    const profiles = docsOf('deployment').filter(d => d.current).map(d => [d.name, d.name]);
    const info = App.docInfo('graph', graph);
    body.append(h('div', { class: 'blk sub' }, h('h3', null, '部署并运行'),
      h('div', { class: 'fields' },
        field('Deployment Profile', selIn(st, 'profile', [['', '（无）'], ...profiles])),
        field('运行模式', selIn(st, 'runMode', ['ContinuousStream', 'FiniteBatch']))),
      h('div', { class: 'inline' }, btn('部署当前版本并启动', {
        icon: 'play', perm: 'publish', disabled: !(info && info.current), title: info && info.current ? `部署 ${graph} r${info.current}` : '尚未发布', on: async () => {
          const args = { graph };
          if (st.profile) args.profile = st.profile;
          const d = await call('deployments.create', args, '部署');
          await call('deployments.start', { id: d.id, mode: st.runMode }, '启动');
          App.refreshDeployment(d.id);
          toast(`已部署 #${d.id} 并启动${S.recording && S.recording.active ? '（正在录制）' : '（未在录制）'}`);
        },
      }), btn('运行视图', { icon: 'run', on: () => go('run') }))));

    return [h('header', null, h('div', { class: 'lbl' }, '录制策略（FR-WEB-060）'), h('h2', null, graph)), body];
  }

  // Fills `host` with the active (or last) recording's state; called again by the editor's
  // poll so the form around it is not rebuilt.
  function status(graph, ctx, host) {
    const st = stateOf(graph);
    const rec = S.recording;
    const active = rec && rec.active;
    host.dataset.active = String(!!active);
    const counters = () => h('div', { class: 'recstats' }, kv([['已录 Packet', C.fmtCount(rec.packetsRecorded)], ['丢弃', C.fmtCount(rec.packetsDropped)],
      ['时间线条目', C.fmtCount(rec.timelineRecorded)], ['已写入', fmtSize(rec.bytesWritten)]]));
    // The same recording: only the counters change (buttons stay, so clicks are not lost).
    const id = rec ? `${!!active}:${rec.name}` : '';
    const old = host.querySelector('.recstats');
    if (active && host.dataset.shown === id && old) { old.replaceWith(counters()); return; }
    host.dataset.shown = id;
    replace(host);
    if (active) {
      host.append(h('div', { class: 'blk recnow' },
        h('div', { class: 'h' }, h('span', { class: 'pill st-crit' }, h('i', { class: 'dot' }), 'REC'), h('span', { class: 'mono' }, rec.name), h('span', { class: 'grow' }),
          btn('停止录制', { cls: 'danger sm', icon: 'stop', perm: 'record', on: async () => {
            const r = await call('recording.stop', {}, '停止录制');
            S.recording = r;
            toast(`录制 ${r.name} 已停止 · ${C.fmtCount(r.packetsRecorded)} 个 Packet`);
            ctx.changed();
            ctx.drawTimeline(r.name);
          } })),
        counters(),
        h('div', { class: 'inline' }, btn('载入此策略', { title: '把进行中录制的策略载入表单（只取本 Graph 的录制点）', on: () => { fromPolicy(graph, rec.policy, st); ctx.changed(); } }),
          btn('时间线', { icon: 'tl', on: () => ctx.drawTimeline(rec.name) }))));
    } else if (rec && rec.name) {
      host.append(h('div', { class: 'blk' }, h('div', { class: 'h' }, h('h3', null, '上次录制'), h('span', { class: 'grow' }), btn('时间线', { icon: 'tl', cls: 'sm', on: () => ctx.drawTimeline(rec.name) })),
        kv([['名称', h('span', { class: 'mono' }, rec.name)], ['已录 Packet', C.fmtCount(rec.packetsRecorded)], ['已写入', fmtSize(rec.bytesWritten)],
          ['结束', rec.stopReason && rec.stopReason.code !== 'Ok' ? `${rec.stopReason.code}: ${rec.stopReason.message}` : '正常']])));
    }

  }

  function stamp() {
    const d = new Date();
    const p = n => String(n).padStart(2, '0');
    return `${p(d.getMonth() + 1)}${p(d.getDate())}-${p(d.getHours())}${p(d.getMinutes())}${p(d.getSeconds())}`;
  }

  // The canvas's set of recording-point keys of a graph.
  const keys = graph => stateOf(graph).points;
  // Adds or removes the point `key` (at the default level).
  function toggle(graph, key) {
    const st = stateOf(graph);
    if (st.points.has(key)) st.points.delete(key); else st.points.set(key, 'HeaderMetadata');
  }

  App.Recording = { stateOf, toPolicy, fromPolicy, panel, status, keys, toggle, pointOf, keyOf };
})(window);
