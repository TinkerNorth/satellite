// SPDX-License-Identifier: LGPL-3.0-or-later

// Web UI performance guardrails:
//   1. common.js esc() escapes HTML entities in pure JS without DOM allocation.
//   2. common.js setHTML() memoizes identical HTML and skips innerHTML writes.
//   3. i18n.js loads en.json and <locale>.json concurrently (Promise.all).
//   4. logs.js appends new entries incrementally without rebuilding existing
//      DOM rows, and pauses polling when hidden or leaving the tab.
//   5. dashboard.js and debug.js register leave hooks and avoid per-second
//      DOM churn / hidden polling.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const webDir = path.resolve(__dirname, '..', 'web');

function readWeb(file) {
  return fs.readFileSync(path.join(webDir, file), 'utf8');
}

class FakeElement {
  constructor(tag) {
    this.tagName = tag.toUpperCase();
    this.className = '';
    this.children = [];
    this.listeners = new Map();
    this._innerHTML = '';
    this.innerHTMLWrites = 0;
    this._textContent = '';
    this.checked = true;
    this.value = '';
    this.scrollTop = 0;
    this.scrollHeight = 100;
    this.attributes = new Map();
    this.classList = {
      _set: new Set(),
      add: (c) => this.classList._set.add(c),
      remove: (c) => this.classList._set.delete(c),
      contains: (c) => this.classList._set.has(c),
      toggle: (c, force) => {
        const next = force === undefined ? !this.classList._set.has(c) : Boolean(force);
        if (next) this.classList._set.add(c);
        else this.classList._set.delete(c);
        return next;
      },
    };
  }
  get innerHTML() { return this._innerHTML; }
  set innerHTML(v) {
    this.innerHTMLWrites++;
    this._innerHTML = String(v);
    this.children = [];
  }
  get textContent() { return this._textContent; }
  set textContent(v) {
    this._textContent = String(v);
    if (this._textContent === '') this.children = [];
  }
  get childElementCount() { return this.children.length; }
  get firstElementChild() { return this.children[0] || null; }
  appendChild(node) {
    if (node.isFragment) {
      for (const c of node.children) this.children.push(c);
      node.children = [];
      return node;
    }
    this.children.push(node);
    return node;
  }
  removeChild(node) {
    const idx = this.children.indexOf(node);
    if (idx >= 0) this.children.splice(idx, 1);
    return node;
  }
  addEventListener(type, fn) {
    const arr = this.listeners.get(type) || [];
    arr.push(fn);
    this.listeners.set(type, arr);
  }
  dispatchEvent(type) {
    for (const fn of (this.listeners.get(type) || [])) fn();
  }
  setAttribute(k, v) { this.attributes.set(k, String(v)); }
  removeAttribute(k) { this.attributes.delete(k); }
  getAttribute(k) { return this.attributes.get(k) ?? null; }
  querySelector() { return null; }
  querySelectorAll() { return []; }
}

function makeSandbox(opts = {}) {
  const byId = new Map();
  let createElementCalls = 0;
  const docListeners = new Map();
  const rootEl = new FakeElement('html');
  const documentObj = {
    hidden: false,
    documentElement: rootEl,
    createElement(tag) {
      createElementCalls++;
      return new FakeElement(tag);
    },
    createDocumentFragment() {
      return {
        isFragment: true,
        children: [],
        appendChild(n) { this.children.push(n); return n; },
      };
    },
    getElementById(id) { return byId.get(id) || null; },
    querySelector() { return null; },
    querySelectorAll() { return []; },
    addEventListener(type, fn) {
      const arr = docListeners.get(type) || [];
      arr.push(fn);
      docListeners.set(type, arr);
    },
    dispatchEvent(type) {
      for (const fn of (docListeners.get(type) || [])) fn();
    },
  };

  const intervals = new Map();
  let nextTimerId = 1;
  const ctx = {
    console,
    Intl,
    Date,
    Math,
    Promise,
    Set,
    Map,
    Array,
    Object,
    String,
    Number,
    Boolean,
    RegExp,
    JSON,
    URLSearchParams,
    CustomEvent: class CustomEvent { constructor(type) { this.type = type; } },
    queueMicrotask,
    document: documentObj,
    navigator: { language: 'en-US', languages: ['en-US'] },
    location: { pathname: '/', search: '', hash: '' },
    history: { pushState: () => {}, replaceState: () => {} },
    addEventListener: () => {},
    removeEventListener: () => {},
    localStorage: { getItem: () => null, setItem: () => {}, removeItem: () => {} },
    getComputedStyle: () => ({ getPropertyValue: () => '' }),
    t: (k, params) => (params ? k + ':' + JSON.stringify(params) : k),
    fetchNetInfo: () => {},
    registerView: opts.registerView || (() => {}),
    fetch: opts.fetch || (async () => ({ ok: false, json: async () => ({}) })),
    setInterval(fn, ms) {
      const id = nextTimerId++;
      intervals.set(id, { fn, ms });
      return id;
    },
    clearInterval(id) { intervals.delete(id); },
    setTimeout(fn, ms) { return setTimeout(fn, ms); },
    clearTimeout(id) { clearTimeout(id); },
  };
  ctx.window = ctx;
  ctx.globalThis = ctx;
  vm.createContext(ctx);
  return {
    ctx,
    byId,
    intervals,
    getCreateElementCalls: () => createElementCalls,
    resetCreateElementCalls: () => { createElementCalls = 0; },
  };
}

// 1 & 2: common.js esc() & setHTML()
{
  const env = makeSandbox();
  vm.runInContext(readWeb('common.js'), env.ctx, { filename: 'common.js' });
  env.resetCreateElementCalls();

  assert.equal(env.ctx.esc(`<script>"a" & 'b'</script>`),
    '&lt;script&gt;&quot;a&quot; &amp; &#39;b&#39;&lt;/script&gt;');
  assert.equal(env.ctx.esc(''), '');
  assert.equal(env.ctx.esc(null), '');
  assert.equal(env.ctx.esc(undefined), '');
  assert.equal(env.ctx.esc(42), '42');
  assert.equal(env.getCreateElementCalls(), 0,
    'esc() must escape in pure JS without calling document.createElement');

  const el = new FakeElement('div');
  env.ctx.setHTML(el, '<span>hi</span>');
  env.ctx.setHTML(el, '<span>hi</span>');
  assert.equal(el.innerHTMLWrites, 1, 'setHTML must skip identical HTML writes');
  env.ctx.setHTML(el, '<span>bye</span>');
  assert.equal(el.innerHTMLWrites, 2, 'setHTML must update when HTML changes');
}

// 3: i18n.js concurrent Promise.all fetch
{
  const startedUrls = [];
  const resolvers = [];
  const env = makeSandbox({
    fetch(url) {
      startedUrls.push(url);
      return new Promise((resolve) => {
        resolvers.push(() => resolve({ ok: true, json: async () => ({ hello: url }) }));
      });
    },
  });
  env.ctx.navigator = { language: 'de-DE', languages: ['de-DE'] };
  vm.runInContext(readWeb('i18n.js'), env.ctx, { filename: 'i18n.js' });

  assert.equal(startedUrls.length, 2,
    'i18n.js must launch en.json and locale.json fetches concurrently before either resolves');
  assert.ok(startedUrls.includes('/lang/en.json'));
  assert.ok(startedUrls.includes('/lang/de.json'));
  for (const r of resolvers) r();
  await env.ctx.i18n.ready();
  assert.equal(env.ctx.t('hello'), '/lang/de.json');
}

// 4: logs.js incremental DOM append and visibility/leave pause
{
  let batchNo = 0;
  let fetchCalls = 0;
  const views = new Map();
  const env = makeSandbox({
    registerView(id, hooks) { views.set(id, hooks); },
    async fetch() {
      fetchCalls++;
      batchNo++;
      if (batchNo === 1) {
        return {
          ok: true,
          json: async () => ({
            seq: 2,
            entries: [
              { ts: 1700000000000, level: 'info', source: 'core', message: 'first' },
              { ts: 1700000001000, level: 'warn', source: 'net', message: 'second' },
            ],
          }),
        };
      }
      return {
        ok: true,
        json: async () => ({
          seq: 3,
          entries: [
            { ts: 1700000002000, level: 'error', source: 'web', message: 'third' },
          ],
        }),
      };
    },
  });

  const entriesEl = new FakeElement('div');
  const containerEl = new FakeElement('div');
  env.byId.set('log-entries', entriesEl);
  env.byId.set('log-container', containerEl);

  vm.runInContext(readWeb('common.js'), env.ctx, { filename: 'common.js' });
  env.ctx.registerView = (id, hooks) => views.set(id, hooks);
  vm.runInContext(readWeb('logs.js'), env.ctx, { filename: 'logs.js' });

  const hooks = views.get('view-diagnostics');
  assert.ok(hooks && typeof hooks.enter === 'function' && typeof hooks.leave === 'function',
    'logs.js must register both enter and leave hooks');

  hooks.enter();
  await new Promise((r) => setTimeout(r, 10));
  assert.equal(entriesEl.children.length, 2);
  const firstRowRef = entriesEl.children[0];
  const secondRowRef = entriesEl.children[1];
  const innerWritesAfterInit = entriesEl.innerHTMLWrites;

  // Next poll appends incrementally without replacing existing row DOM nodes.
  await env.ctx.fetchLogs();
  assert.equal(entriesEl.children.length, 3);
  assert.strictEqual(entriesEl.children[0], firstRowRef, 'existing log row 0 must be preserved');
  assert.strictEqual(entriesEl.children[1], secondRowRef, 'existing log row 1 must be preserved');
  assert.equal(entriesEl.innerHTMLWrites, innerWritesAfterInit,
    'incremental log append must not touch innerHTML');

  // Hiding document stops interval polling and suppresses fetchLogs.
  assert.equal(env.intervals.size, 1);
  env.ctx.document.hidden = true;
  env.ctx.document.dispatchEvent('visibilitychange');
  assert.equal(env.intervals.size, 0, 'logs.js must clear interval while document.hidden');
  const fetchesBeforeHidden = fetchCalls;
  await env.ctx.fetchLogs();
  assert.equal(fetchCalls, fetchesBeforeHidden, 'fetchLogs must no-op while document.hidden');

  // Becoming visible resumes polling; leaving view stops it again.
  env.ctx.document.hidden = false;
  env.ctx.document.dispatchEvent('visibilitychange');
  assert.equal(env.intervals.size, 1);

  // Evict aged-out filtered DOM rows even when new incoming entries don't match filter.
  const infoChk = new FakeElement('input');
  infoChk.checked = false;
  const warnChk = new FakeElement('input');
  warnChk.checked = false;
  const errChk = new FakeElement('input');
  errChk.checked = true;
  env.byId.set('log-show-info', infoChk);
  env.byId.set('log-show-warn', warnChk);
  env.byId.set('log-show-error', errChk);
  env.ctx.renderLogs();
  assert.equal(entriesEl.children.length, 1, 'only the error row is shown under error filter');

  // Feed 500 info entries so the single older error entry slides off MAX_LOG_ENTRIES.
  const flood = Array.from({ length: 500 }, (_, i) => ({
    ts: 1700000010000 + i * 10,
    level: 'info',
    source: 'core',
    message: 'flood-' + i,
  }));
  env.ctx.fetch = async () => ({ ok: true, json: async () => ({ seq: 503, entries: flood }) });
  await env.ctx.fetchLogs();
  assert.equal(entriesEl.children.length, 0,
    'aged-out filtered log row must be evicted once evicted from _logEntries');

  hooks.leave();
  assert.equal(env.intervals.size, 0, 'leaveLogs must clear polling interval');
}

// 5: dashboard.js anti-churn runtime test + debug.js structural checks
{
  const views = new Map();
  const env = makeSandbox();
  const ctrlEl = new FakeElement('div');
  const outputSpan = new FakeElement('span');
  ctrlEl.querySelectorAll = (sel) => (sel === '.ctrl-last-output' ? [outputSpan] : []);
  const countEl = new FakeElement('span');
  env.byId.set('controller-list', ctrlEl);
  env.byId.set('controller-count', countEl);

  vm.runInContext(readWeb('common.js'), env.ctx, { filename: 'common.js' });
  env.ctx.registerView = (id, hooks) => views.set(id, hooks);
  env.ctx.EventSource = class FakeEventSource {
    addEventListener() {}
    close() {}
  };
  env.ctx.getNetInfo = async () => null;
  vm.runInContext(readWeb('updates.js'), env.ctx, { filename: 'updates.js' });
  vm.runInContext(readWeb('dashboard.js'), env.ctx, { filename: 'dashboard.js' });
  vm.runInContext(readWeb('screen.js'), env.ctx, { filename: 'screen.js' });

  const dashHooks = views.get('view-dashboard');
  assert.ok(dashHooks && typeof dashHooks.enter === 'function' && typeof dashHooks.leave === 'function',
    'dashboard.js must register both enter and leave hooks');

  // Drive two consecutive 1 s SSE connection payloads where only agoMs ticks.
  const makeConnPayload = (agoMs) => ({
    connections: [{
      connectionId: 'c1',
      deviceId: 'd1',
      deviceName: 'Pixel',
      state: 'active',
      controllers: [{
        controllerIndex: 0,
        serialNo: 1,
        pluggedIn: true,
        controllerTypeLabel: 'DualSense',
        catalogSlug: 'dualsense',
        state: 'live',
        lastGameOutput: { kind: 'rumble', atMs: Date.now() - agoMs },
      }],
    }],
  });

  dashHooks.enter();
  env.ctx.updateConnections(makeConnPayload(1000));
  assert.equal(ctrlEl.innerHTMLWrites, 1, 'initial render writes controller-list once');
  const firstOutputText = outputSpan.textContent;
  assert.ok(firstOutputText.length > 0);

  env.ctx.updateConnections(makeConnPayload(5000));
  assert.equal(ctrlEl.innerHTMLWrites, 1,
    'ticking agoMs must patch .ctrl-last-output in place without rebuilding controller-list innerHTML');
  assert.notEqual(outputSpan.textContent, firstOutputText,
    '.ctrl-last-output text must update in place on ticking agoMs');

  // Leaving the dashboard stops driver polling and skips hidden DOM updates.
  assert.equal(env.intervals.size, 1, 'dashboard starts driver polling while active');
  dashHooks.leave();
  assert.equal(env.intervals.size, 0, 'leaveDashboard stops driver polling');
  const textBeforeHidden = outputSpan.textContent;
  env.ctx.updateConnections(makeConnPayload(9000));
  assert.equal(outputSpan.textContent, textBeforeHidden,
    'inactive dashboard skips DOM patching when left');

  const dashSrc = readWeb('dashboard.js');
  assert.ok(dashSrc.includes('scheduleDeviceListRender'),
    'dashboard.js must coalesce duplicate renderDeviceList calls per SSE event');

  const debugSrc = readWeb('debug.js');
  assert.ok(debugSrc.includes('leave: leaveDebug'),
    'debug.js must register leaveDebug');
  assert.ok(debugSrc.includes('visibilitychange'),
    'debug.js must pause polling on document.hidden');
  assert.ok(debugSrc.includes('ensureChartDom'),
    'debug.js must reuse persistent chart column DOM nodes');
}

console.log('test_web_ui_perf: ALL PASS');
