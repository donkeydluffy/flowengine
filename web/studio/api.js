/* FlowEngine Web Studio: Control API client (docs/control-api.md). Commands are
   POST /v1/<command> with the token as a Bearer header; events come from a fetch() stream of
   GET /v1/events (the token stays out of URLs), resynchronized after every drop or gap. */
'use strict';

(function (root) {
  const { SseParser, EventSync } = root.FECore;

  class ApiError extends Error {
    constructor(status, code, message) { super(message); this.status = status; this.code = code; }
  }

  // The token lives in memory, and in sessionStorage only when the user asks (it then
  // survives a reload of this tab and nothing else). Never localStorage, never a URL.
  const KEY = 'flowengine.token';
  let token = null;
  try { token = sessionStorage.getItem(KEY); } catch (_) { /* storage blocked */ }
  function setToken(value, keep) {
    token = value || null;
    try {
      if (token && keep) sessionStorage.setItem(KEY, token);
      else sessionStorage.removeItem(KEY);
    } catch (_) { /* storage blocked: memory only */ }
  }

  async function call(command, args) {
    let res;
    try {
      res = await fetch('/v1/' + command, {
        method: 'POST', cache: 'no-store', credentials: 'omit',
        headers: { 'Authorization': 'Bearer ' + token, 'Content-Type': 'application/json' },
        body: JSON.stringify(args || {}),
      });
    } catch (e) {
      throw new ApiError(0, 'Unavailable', '无法连接服务');
    }
    let body = null;
    try { body = await res.json(); } catch (_) { /* empty or not JSON */ }
    if (!res.ok) {
      const err = body && body.error ? body.error : { code: String(res.status), message: res.statusText };
      const e = new ApiError(res.status, err.code, err.message);
      if (res.status === 401 && Api.onUnauthorized) Api.onUnauthorized(e);
      throw e;
    }
    return body;
  }

  const sleep = ms => new Promise(r => setTimeout(r, ms));

  // Keeps the client's view current: snapshot, then the event stream from the snapshot's
  // sequence; on a gap, a drop or silence longer than the keepalive, back to the snapshot.
  // handlers: snapshot(s), event(e), state(name, detail).
  class Live {
    constructor(handlers) {
      this.h = handlers;
      this.sync = new EventSync();
      this.stopped = true;
      this.ctl = null;
      this.lastData = 0;
    }
    start() {
      if (!this.stopped) return;
      this.stopped = false;
      this.loop();
    }
    stop() {
      this.stopped = true;
      if (this.ctl) this.ctl.abort();
    }
    // Drops the stream now (as a network failure would); the loop resynchronizes.
    drop() { if (this.ctl) this.ctl.abort(); }
    async loop() {
      let delay = 500;
      while (!this.stopped) {
        let reason = 'closed';
        try {
          this.h.state('syncing');
          const snap = await call('snapshot');
          this.sync.snapshot(snap.eventSequence);
          this.h.snapshot(snap);
          reason = await this.stream(snap.eventSequence);
          delay = 500;
        } catch (e) {
          reason = e;
          if (e instanceof ApiError && e.status === 401) { this.stopped = true; break; }
        }
        this.sync.lost();
        if (this.stopped) break;
        if (reason === 'gap') continue;  // Resynchronize at once.
        this.h.state('offline', reason);
        await sleep(delay);
        delay = Math.min(delay * 2, 8000);
      }
    }
    async stream(after) {
      const ctl = new AbortController();
      this.ctl = ctl;
      let res;
      try {
        res = await fetch('/v1/events', {
          cache: 'no-store', credentials: 'omit', signal: ctl.signal,
          headers: { 'Authorization': 'Bearer ' + token, 'Accept': 'text/event-stream', 'Last-Event-ID': String(after) },
        });
      } catch (e) {
        throw new ApiError(0, 'Unavailable', '事件流中断');
      }
      if (!res.ok) {
        let err = { code: String(res.status), message: res.statusText };
        try { err = (await res.json()).error || err; } catch (_) { /* not JSON */ }
        const e = new ApiError(res.status, err.code, err.message);
        if (res.status === 401 && Api.onUnauthorized) Api.onUnauthorized(e);
        throw e;
      }
      this.h.state('live');
      const reader = res.body.getReader();
      const decoder = new TextDecoder();
      const parser = new SseParser();
      this.lastData = Date.now();
      // The service sends a comment after 15 s without events; twice that is a dead link.
      const watchdog = setInterval(() => { if (Date.now() - this.lastData > 32000) ctl.abort(); }, 2000);
      try {
        for (;;) {
          let chunk;
          try { chunk = await reader.read(); } catch (_) { return 'dropped'; }
          if (chunk.done) return 'closed';
          this.lastData = Date.now();
          for (const ev of parser.push(decoder.decode(chunk.value, { stream: true }))) {
            if (ev.event === 'gap') return 'gap';
            let data;
            try { data = JSON.parse(ev.data); } catch (_) { continue; }
            if (this.sync.accept(data)) this.h.event(data);
          }
        }
      } finally {
        clearInterval(watchdog);
        reader.cancel().catch(() => { /* already closed or aborted */ });
        if (this.ctl === ctl) this.ctl = null;
      }
    }
  }

  const Api = { ApiError, call, Live, setToken, hasToken: () => !!token, onUnauthorized: null };
  root.FEApi = Api;
})(window);
