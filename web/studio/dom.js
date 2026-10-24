/* FlowEngine Web Studio: DOM helpers. Every element is built with createElement and
   text nodes; server data never goes through innerHTML (PRD §18.8). */
'use strict';

(function (root) {
  const SVG = 'http://www.w3.org/2000/svg';

  function append(el, kids) {
    for (const k of kids) {
      if (k == null || k === false) continue;
      if (Array.isArray(k)) append(el, k);
      else el.appendChild(k instanceof Node ? k : document.createTextNode(String(k)));
    }
  }
  function apply(el, attrs) {
    if (!attrs) return;
    for (const [k, v] of Object.entries(attrs)) {
      if (v == null || v === false) continue;
      if (k === 'class') el.setAttribute('class', v);
      else if (k === 'style') Object.assign(el.style, v);
      else if (k === 'value' && 'value' in el) el.value = v;
      else if (k === 'checked' || k === 'selected') el[k] = !!v;
      else if (k.startsWith('on') && typeof v === 'function') el.addEventListener(k.slice(2), v);
      else el.setAttribute(k, v === true ? '' : String(v));
    }
  }
  // h('div', {class: 'x', onclick: f}, 'text', child, [children]).
  function h(tag, attrs, ...kids) {
    const el = document.createElement(tag);
    apply(el, attrs);
    append(el, kids);
    return el;
  }
  function s(tag, attrs, ...kids) {
    const el = document.createElementNS(SVG, tag);
    apply(el, attrs);
    append(el, kids);
    return el;
  }
  function clear(el) { while (el.firstChild) el.removeChild(el.firstChild); return el; }
  function replace(el, ...kids) { clear(el); append(el, kids); return el; }

  /* Icons (16px, 1.5 stroke; design/studio). Constant markup, parsed once. */
  const ICONS = {
    ws: '<rect x="2" y="2" width="5" height="5" rx="1"/><rect x="9" y="2" width="5" height="5" rx="1"/><rect x="2" y="9" width="5" height="5" rx="1"/><rect x="9" y="9" width="5" height="5" rx="1"/>',
    plan: '<rect x="1.5" y="5" width="3.5" height="6" rx="1"/><rect x="6.25" y="5" width="3.5" height="6" rx="1"/><rect x="11" y="5" width="3.5" height="6" rx="1"/>',
    graph: '<circle cx="3.5" cy="4" r="1.8"/><circle cx="3.5" cy="12" r="1.8"/><circle cx="12.5" cy="8" r="1.8"/><path d="M5.3 4.4c3 .4 3.5 3 5.4 3.4M5.3 11.6c3-.4 3.5-3 5.4-3.4"/>',
    cpu: '<rect x="4" y="4" width="8" height="8" rx="1"/><path d="M6 1.5v2M10 1.5v2M6 12.5v2M10 12.5v2M1.5 6h2M1.5 10h2M12.5 6h2M12.5 10h2"/>',
    pub: '<path d="M8 10.5V2.5M5 5.5l3-3 3 3"/><path d="M2.5 10v2.5a1 1 0 0 0 1 1h9a1 1 0 0 0 1-1V10"/>',
    run: '<circle cx="8" cy="8" r="6.2"/><path d="M6.7 5.6v4.8L10.4 8z"/>',
    hosts: '<rect x="2" y="2.5" width="12" height="4.5" rx="1"/><rect x="2" y="9" width="12" height="4.5" rx="1"/><path d="M4.5 4.75h1M4.5 11.25h1"/>',
    shield: '<path d="M8 1.8l5 2v4c0 3.1-2.2 5.2-5 6.4-2.8-1.2-5-3.3-5-6.4v-4z"/>',
    play: '<path d="M5 3.2v9.6L12.6 8z" fill="currentColor"/>',
    pause: '<path d="M5.2 3.5v9M10.8 3.5v9"/>',
    stop: '<rect x="4" y="4" width="8" height="8" rx="1"/>',
    drain: '<path d="M3 3h10l-4 5v4.5l-2 1V8z"/>',
    x: '<path d="M4 4l8 8M12 4l-8 8"/>',
    retry: '<path d="M13 8a5 5 0 1 1-1.5-3.6M13 2.5v3h-3"/>',
    back: '<path d="M6.5 4L3 7.5 6.5 11M3.5 7.5H10a3 3 0 0 1 0 6H8"/>',
    warn: '<path d="M8 2.2l6.2 11H1.8z"/><path d="M8 6.5v3M8 11.3v.2"/>',
    crit: '<circle cx="8" cy="8" r="6.2"/><path d="M5.8 5.8l4.4 4.4M10.2 5.8l-4.4 4.4"/>',
    ok: '<circle cx="8" cy="8" r="6.2"/><path d="M5.3 8.2l1.9 1.9 3.6-3.8"/>',
    info: '<circle cx="8" cy="8" r="6.2"/><path d="M8 7.3v4M8 4.9v.2"/>',
    search: '<circle cx="7" cy="7" r="4.3"/><path d="M10.2 10.2l3.3 3.3"/>',
    plus: '<path d="M8 3v10M3 8h10"/>',
    minus: '<path d="M3 8h10"/>',
    fit: '<path d="M2.5 6V2.5H6M10 2.5h3.5V6M13.5 10v3.5H10M6 13.5H2.5V10"/>',
    layout: '<rect x="1.5" y="2" width="4" height="3" rx=".6"/><rect x="1.5" y="11" width="4" height="3" rx=".6"/><rect x="10.5" y="6.5" width="4" height="3" rx=".6"/><path d="M5.5 3.5h2.5v9H5.5M8 8h2.5"/>',
    lib: '<path d="M2.5 2.5v11M5.5 2.5v11M8.5 3l3.5 10.2"/>',
    lock: '<rect x="3.5" y="7" width="9" height="6.5" rx="1"/><path d="M5.5 7V5a2.5 2.5 0 0 1 5 0v2"/>',
    wifi: '<path d="M2 6.2a8.6 8.6 0 0 1 12 0M4.2 8.6a5.4 5.4 0 0 1 7.6 0M6.4 11a2.2 2.2 0 0 1 3.2 0"/>',
    pkg: '<path d="M8 1.8l5.5 3v6.4L8 14.2l-5.5-3V4.8z"/><path d="M2.5 4.8L8 7.8l5.5-3M8 7.8v6.4"/>',
    collapse: '<rect x="2" y="2" width="12" height="12" rx="2"/><path d="M5 8h6"/>',
    expand: '<rect x="2" y="2" width="12" height="12" rx="2"/><path d="M5 8h6M8 5v6"/>',
    left: '<path d="M10 3.5L5.5 8l4.5 4.5"/>',
    right: '<path d="M6 3.5L10.5 8 6 12.5"/>',
    out: '<path d="M6 3H3v10h10v-3M9 2.5h4.5V7M13.5 2.5L7.5 8.5"/>',
    bug: '<rect x="4.5" y="5" width="7" height="8.5" rx="3.5"/><path d="M6 5V4a2 2 0 0 1 4 0v1M2 8.5h2.5M11.5 8.5H14M2.5 12.5l2-1M13.5 12.5l-2-1M2.5 4.5l2 1.5M13.5 4.5l-2 1.5"/>',
    stepf: '<path d="M4 3.5v9L10 8zM12 3.5v9"/>',
    cmp: '<rect x="1.5" y="3" width="5.5" height="10" rx="1"/><rect x="9" y="3" width="5.5" height="10" rx="1"/><path d="M3 6h2.5M3 8.5h2.5M10.5 6h2.5M10.5 8.5h1"/>',
    rec: '<circle cx="8" cy="8" r="6.2"/><circle cx="8" cy="8" r="2.4" fill="currentColor" stroke="none"/>',
    tl: '<path d="M2 4h12M2 8h12M2 12h12"/><circle cx="5" cy="4" r="1.3" fill="currentColor"/><circle cx="10" cy="8" r="1.3" fill="currentColor"/><circle cx="7" cy="12" r="1.3" fill="currentColor"/>',
  };
  const iconCache = new Map();
  function icon(name) {
    let node = iconCache.get(name);
    if (!node) {
      const doc = new DOMParser().parseFromString(
        `<svg xmlns="${SVG}" viewBox="0 0 16 16" fill="none" stroke="currentColor" stroke-width="1.5" stroke-linecap="round" stroke-linejoin="round" aria-hidden="true">${ICONS[name] || ''}</svg>`,
        'image/svg+xml');
      node = document.importNode(doc.documentElement, true);
      iconCache.set(name, node);
    }
    return node.cloneNode(true);
  }

  /* Small widgets. */
  const STATE_ZH = {
    Running: '运行中', Starting: '启动中', Succeeded: '已成功', Completed: '已完成', Failed: '失败', Paused: '已暂停',
    Pausing: '暂停中', Draining: '排空中', Stopping: '停止中', Stopped: '已停止', Ready: '就绪', Created: '待启动',
    Skipped: '已跳过', Finished: '已结束', Drained: '已排空', Canceled: '已取消', Cancelled: '已取消', Preparing: '准备中', Idle: '空闲', Aborted: '已中止',
  };
  const stCls = st => ({
    Running: 'st-run', Starting: 'st-run', Succeeded: 'st-good', Completed: 'st-good', Failed: 'st-crit', Aborted: 'st-crit',
    Paused: 'st-warn', Pausing: 'st-warn', Draining: 'st-warn', Stopping: 'st-warn', Preparing: 'st-warn',
  }[st] || 'st-idle');
  const pill = (st, extra) => h('span', { class: `pill ${stCls(st)}` }, h('i', { class: 'dot' }), STATE_ZH[st] || st || '—', extra || null);

  function toast(msg, kind) {
    const host = document.getElementById('toasts');
    if (!host) return;
    const el = h('div', { class: `toast ${kind || ''}`, role: kind === 'err' ? 'alert' : 'status' },
      icon(kind === 'err' ? 'crit' : kind === 'warn' ? 'warn' : 'ok'), h('span', null, msg));
    host.appendChild(el);
    setTimeout(() => el.remove(), kind === 'err' ? 8000 : 3500);
  }

  // A <select> of `options` ([value, label] or value), with `value` selected.
  function select(options, value, attrs) {
    return h('select', Object.assign({ class: 'inp' }, attrs || {}),
      options.map(o => {
        const [v, l] = Array.isArray(o) ? o : [o, o];
        return h('option', { value: v, selected: String(v) === String(value) }, l);
      }));
  }
  // A modal confirmation (a <dialog>, no inline markup): resolves true when confirmed.
  // `lines` are paragraphs; `warn` the first, highlighted one.
  function confirmDialog(o) {
    return new Promise(resolve => {
      const ok = h('button', { type: 'button', class: `btn ${o.danger ? 'danger' : 'primary'}` }, o.ok || '确定');
      const cancel = h('button', { type: 'button', class: 'btn' }, '取消');
      const dlg = h('dialog', { class: 'dlg', 'aria-label': o.title },
        h('h2', null, o.title),
        o.warn ? h('p', { class: 'warnline' }, h('span', { class: 'ico-warn' }, icon('warn')), h('span', null, o.warn)) : null,
        (o.lines || []).map(l => h('p', { class: 'muted' }, l)),
        h('div', { class: 'acts' }, cancel, ok));
      let done = false;
      const finish = v => { if (done) return; done = true; dlg.close(); dlg.remove(); resolve(v); };
      ok.addEventListener('click', () => finish(true));
      cancel.addEventListener('click', () => finish(false));
      dlg.addEventListener('cancel', e => { e.preventDefault(); finish(false); });
      document.body.appendChild(dlg);
      dlg.showModal();
      cancel.focus();
    });
  }
  const field = (label, control, full) => h('label', { class: `field${full ? ' full' : ''}` }, h('span', { class: 'lbl' }, label), control);
  const kv = rows => h('dl', { class: 'kv' }, rows.filter(Boolean).map(([k, v]) => [h('dt', null, k), h('dd', null, v)]));

  root.FEDom = { h, s, clear, replace, icon, pill, stCls, STATE_ZH, toast, select, confirmDialog, field, kv };
})(window);
