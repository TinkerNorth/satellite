// SPDX-License-Identifier: LGPL-3.0-or-later

// Web UI performance guardrails (direct ES module imports, zero node:vm):
//   1. format.js esc() escapes HTML entities in pure JS without DOM allocation.
//   2. dom.js setHTML() memoizes identical HTML and skips innerHTML writes.
//   3. i18n.js loads en.json and <locale>.json concurrently (Promise.all).
//   4. logs_view.js appends new entries incrementally without rebuilding existing
//      DOM rows, and pauses polling when hidden or leaving the tab.
//   5. dashboard_view.js and debug_view.js register leave hooks and avoid per-second
//      DOM churn / hidden polling.
import assert from 'node:assert/strict';
import {
  FakeElement,
  installDomEnvironment,
  readWeb,
  settled,
} from './web_dom_fixture.mjs';

import { esc } from '../web/js/state/format.js';
import { setHTML } from '../web/js/views/dom.js';
import { initI18n, t, ready as i18nReady, setCatalogsForTest } from '../web/js/client/i18n.js';
import { registerLogsView, fetchLogs, renderLogs } from '../web/js/views/logs_view.js';
import { registerDashboardView } from '../web/js/views/dashboard_view.js';
import { updateConnections } from '../web/js/views/controllers_view.js';
import { getViewHooks } from '../web/js/views/router.js';

// 1 & 2: esc() & setHTML()
{
  const env = installDomEnvironment({ html: '' });
  env.resetCreateElementCalls();

  assert.equal(esc(`<script>"a" & 'b'</script>`),
    '&lt;script&gt;&quot;a&quot; &amp; &#39;b&#39;&lt;/script&gt;');
  assert.equal(esc(''), '');
  assert.equal(esc(null), '');
  assert.equal(esc(undefined), '');
  assert.equal(esc(42), '42');
  assert.equal(env.getCreateElementCalls(), 0,
    'esc() must escape in pure JS without calling document.createElement');

  const el = new FakeElement('div');
  setHTML(el, '<span>hi</span>');
  setHTML(el, '<span>hi</span>');
  assert.equal(el.innerHTMLWrites, 1, 'setHTML must skip identical HTML writes');
  setHTML(el, '<span>bye</span>');
  assert.equal(el.innerHTMLWrites, 2, 'setHTML must update when HTML changes');
}

// 3: i18n.js concurrent Promise.all fetch
{
  const startedUrls = [];
  const resolvers = [];
  installDomEnvironment({
    html: '',
    language: 'de-DE',
    fetchImpl(url) {
      startedUrls.push(url);
      return new Promise((resolve) => {
        resolvers.push(() => resolve({ ok: true, json: async () => ({ hello: url }) }));
      });
    },
  });
  initI18n({ force: true });

  assert.equal(startedUrls.length, 2,
    'i18n.js must launch en.json and locale.json fetches concurrently before either resolves');
  assert.ok(startedUrls.includes('/lang/en.json'));
  assert.ok(startedUrls.includes('/lang/de.json'));
  for (const r of resolvers) r();
  await i18nReady();
  assert.equal(t('hello'), '/lang/de.json');
}

// 4: logs_view.js incremental DOM append and visibility/leave pause
{
  let batchNo = 0;
  let fetchCalls = 0;
  const env = installDomEnvironment({
    html: '',
    controlledIntervals: true,
    async fetchImpl() {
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

  registerLogsView();
  const hooks = getViewHooks('view-diagnostics');
  assert.ok(hooks && typeof hooks.enter === 'function' && typeof hooks.leave === 'function',
    'logs_view.js must register both enter and leave hooks');

  hooks.enter();
  await settled();
  assert.equal(entriesEl.children.length, 2);
  const firstRowRef = entriesEl.children[0];
  const secondRowRef = entriesEl.children[1];
  const innerWritesAfterInit = entriesEl.innerHTMLWrites;

  // Next poll appends incrementally without replacing existing row DOM nodes.
  await fetchLogs();
  assert.equal(entriesEl.children.length, 3);
  assert.strictEqual(entriesEl.children[0], firstRowRef, 'existing log row 0 must be preserved');
  assert.strictEqual(entriesEl.children[1], secondRowRef, 'existing log row 1 must be preserved');
  assert.equal(entriesEl.innerHTMLWrites, innerWritesAfterInit,
    'incremental log append must not touch innerHTML');

  // Hiding document stops interval polling and suppresses fetchLogs.
  assert.equal(env.intervals.size, 1);
  env.document.hidden = true;
  env.document.dispatchEvent('visibilitychange');
  assert.equal(env.intervals.size, 0, 'logs_view.js must clear interval while document.hidden');
  const fetchesBeforeHidden = fetchCalls;
  await fetchLogs();
  assert.equal(fetchCalls, fetchesBeforeHidden, 'fetchLogs must no-op while document.hidden');

  // Becoming visible resumes polling; leaving view stops it again.
  env.document.hidden = false;
  env.document.dispatchEvent('visibilitychange');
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
  renderLogs();
  assert.equal(entriesEl.children.length, 1, 'only the error row is shown under error filter');

  const flood = Array.from({ length: 500 }, (_, i) => ({
    ts: 1700000010000 + i * 10,
    level: 'info',
    source: 'core',
    message: 'flood-' + i,
  }));
  globalThis.fetch = async () => ({ ok: true, json: async () => ({ seq: 503, entries: flood }) });
  await fetchLogs();
  assert.equal(entriesEl.querySelectorAll('.log-line').length, 0,
    'aged-out filtered log row must be evicted once evicted from _logEntries');
  assert.ok(entriesEl.querySelector('p.hint'),
    'empty filtered placeholder must be rendered after evicting the last visible log row');

  hooks.leave();
  assert.equal(env.intervals.size, 0, 'leaveLogs must clear polling interval');
  env.restoreTimers();
}

// 5: dashboard_view.js anti-churn runtime test + debug_view.js structural checks
{
  const env = installDomEnvironment({
    html: '',
    controlledIntervals: true,
    answers: { 'GET /api/netinfo': null },
  });
  setCatalogsForTest({ en: JSON.parse(readWeb('lang/en.json')) });
  const ctrlEl = new FakeElement('div');
  const countEl = new FakeElement('span');
  env.byId.set('controller-list', ctrlEl);
  env.byId.set('controller-count', countEl);

  registerDashboardView();
  const dashHooks = getViewHooks('view-dashboard');
  assert.ok(dashHooks && typeof dashHooks.enter === 'function' && typeof dashHooks.leave === 'function',
    'dashboard_view.js must register both enter and leave hooks');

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
  updateConnections(makeConnPayload(1000));
  assert.equal(ctrlEl.innerHTMLWrites, 1, 'initial render writes controller-list once');
  const outputSpan = ctrlEl.querySelector('.ctrl-last-output');
  assert.ok(outputSpan, '.ctrl-last-output must exist');
  const firstOutputText = outputSpan.textContent;
  assert.ok(firstOutputText.length > 0);

  updateConnections(makeConnPayload(5000));
  assert.equal(ctrlEl.innerHTMLWrites, 1,
    'ticking agoMs must patch .ctrl-last-output in place without rebuilding controller-list innerHTML');
  assert.notEqual(outputSpan.textContent, firstOutputText,
    '.ctrl-last-output text must update in place on ticking agoMs');

  // Leaving the dashboard stops driver polling and skips hidden DOM updates.
  assert.equal(env.intervals.size, 1, 'dashboard starts driver polling while active');
  dashHooks.leave();
  assert.equal(env.intervals.size, 0, 'leaveDashboard stops driver polling');
  const textBeforeHidden = outputSpan.textContent;
  updateConnections(makeConnPayload(9000));
  assert.equal(outputSpan.textContent, textBeforeHidden,
    'inactive dashboard skips DOM patching when left');
  env.restoreTimers();

  const devicesSrc = readWeb('js/views/devices_view.js');
  assert.ok(devicesSrc.includes('scheduleDeviceListRender'),
    'devices_view.js must coalesce duplicate renderDeviceList calls per SSE event');

  const debugSrc = readWeb('js/views/debug_view.js');
  assert.ok(debugSrc.includes('leave: leaveDebug'),
    'debug_view.js must register leaveDebug');
  assert.ok(debugSrc.includes('visibilitychange'),
    'debug_view.js must pause polling on document.hidden');
  assert.ok(debugSrc.includes('ensureChartDom'),
    'debug_view.js must reuse persistent chart column DOM nodes');
}

console.log('test_web_ui_perf: ALL PASS');
