// SPDX-License-Identifier: LGPL-3.0-or-later
import test from 'node:test';
import assert from 'node:assert/strict';

import {
  SHIPPED_LOCALES,
  matchShipped,
  detectLocale,
  interpolate,
  t,
  initI18n,
  ready,
  getLocale,
  setCatalogsForTest,
  resetI18nForTest,
} from '../../web/js/client/i18n.js';
import {
  apiRequest,
  api,
  apiGet,
  apiPostQuiet,
  apiDelete,
  setLoadingHooks,
} from '../../web/js/client/http.js';
import {
  configureSSE,
  onSseEvent,
  offSseEvent,
  startSSE,
  stopSSE,
  pauseSSE,
  resumeSSE,
  isSseActive,
  resetSseForTest,
} from '../../web/js/client/sse.js';

test('i18n matches locales, interpolates placeholders, and falls back to English', () => {
  assert.deepEqual(SHIPPED_LOCALES, ['en', 'bs', 'de', 'es', 'fr', 'pt-BR']);
  assert.equal(matchShipped('pt-BR'), 'pt-BR');
  assert.equal(matchShipped('pt-PT'), 'pt-BR');
  assert.equal(matchShipped('de-AT'), 'de');
  assert.equal(matchShipped('ja-JP'), null);

  assert.equal(detectLocale('?lang=fr', { languages: ['en-US'] }), 'fr');
  assert.equal(detectLocale('', { languages: ['es-MX', 'en-US'] }), 'es');
  assert.equal(detectLocale('', { language: 'ja-JP', languages: [] }), 'en');

  assert.equal(interpolate('Hello %1$s (%2$d%%)', ['World', 99]), 'Hello World (99%)');
  assert.equal(interpolate('Hi {name}', { name: 'Dish' }), 'Hi Dish');

  setCatalogsForTest({
    locale: 'de',
    active: { greeting: 'Hallo %1$s' },
    en: { greeting: 'Hello %1$s', onlyEn: 'English fallback' },
  });
  assert.equal(getLocale(), 'de');
  assert.equal(t('greeting', ['Welt']), 'Hallo Welt');
  assert.equal(t('onlyEn'), 'English fallback');
  assert.equal(t('missing.key'), 'missing.key');
});

test('i18n initI18n fetches en.json and target locale concurrently', async () => {
  resetI18nForTest();
  const prevFetch = globalThis.fetch;
  const started = [];
  const resolvers = [];
  globalThis.fetch = (url) => {
    started.push(url);
    return new Promise((resolve) => {
      resolvers.push(() => resolve({ ok: true, json: async () => ({ k: url }) }));
    });
  };
  try {
    initI18n({ force: true, search: '?lang=es', navigator: { languages: ['en-US'] } });
    assert.deepEqual(started.sort(), ['/lang/en.json', '/lang/es.json']);
    for (const r of resolvers) r();
    await ready();
    assert.equal(t('k'), '/lang/es.json');
  } finally {
    globalThis.fetch = prevFetch;
    resetI18nForTest();
  }
});

test('http client returns unified envelope, runs loading hooks, and handles network errors', async () => {
  setCatalogsForTest({ locale: 'en', en: { 'common.err.network': 'Network unreachable' } });
  const prevFetch = globalThis.fetch;
  let shown = 0;
  let hidden = 0;
  setLoadingHooks({ show: () => shown++, hide: () => hidden++ });

  try {
    const seenCalls = [];
    globalThis.fetch = async (url, opts) => {
      seenCalls.push({ url, opts });
      return { ok: true, status: 200, json: async () => ({ ok: true, url }) };
    };
    const r1 = await api('/api/test');
    assert.deepEqual(r1, { ok: true, status: 200, data: { ok: true, url: '/api/test' } });
    assert.equal(shown, 1);
    assert.equal(hidden, 1);

    const r2 = await apiPostQuiet('/api/config', { allowScreen: true }, 2500);
    assert.equal(r2.ok, true);
    assert.equal(seenCalls[1].opts.method, 'POST');
    assert.equal(seenCalls[1].opts.body, '{"allowScreen":true}');
    assert.ok(seenCalls[1].opts.signal, 'timeoutMs attaches AbortSignal');

    const r3 = await apiDelete('/api/devices/dev1');
    assert.equal(r3.ok, true);
    assert.equal(seenCalls[2].opts.method, 'DELETE');

    globalThis.fetch = async () => { throw new Error('ECONNREFUSED'); };
    const failed = await apiGet('/api/status', 1000);
    assert.deepEqual(failed, { ok: false, status: 0, data: { error: 'Network unreachable' } });

    const failedApi = await api('/api/boom');
    assert.equal(failedApi.status, 0);
    assert.equal(shown, 3);
    assert.equal(hidden, 3, 'hideLoading always runs in finally even on failure');

    globalThis.fetch = async () => ({
      ok: false,
      status: 500,
      json: async () => { throw new SyntaxError('Unexpected token < in JSON'); },
    });
    const nonJson500 = await apiRequest('/api/broken');
    assert.deepEqual(nonJson500, { ok: false, status: 500, data: {} });
  } finally {
    globalThis.fetch = prevFetch;
    setLoadingHooks({ show: null, hide: null });
  }
});

test('sse client dispatches typed events, pauses/resumes, and probes /api/status on error', async () => {
  resetSseForTest();
  const prevES = globalThis.EventSource;
  const prevFetch = globalThis.fetch;
  let lastSource = null;
  class MockEventSource {
    constructor(url) {
      this.url = url;
      this.listeners = new Map();
      this.closed = false;
      lastSource = this;
    }
    addEventListener(name, fn) {
      this.listeners.set(name, fn);
    }
    close() {
      this.closed = true;
    }
  }
  globalThis.EventSource = MockEventSource;

  try {
    const received = [];
    const onStatus = (data) => received.push(data);
    onSseEvent('status', onStatus);

    let offlineTriggered = false;
    let resumeCalls = 0;
    configureSSE({
      onOffline: () => { offlineTriggered = true; },
      onResume: () => { resumeCalls++; },
      isOffline: () => offlineTriggered,
    });

    startSSE();
    assert.equal(isSseActive(), true);
    assert.equal(lastSource.url, '/api/events');
    lastSource.listeners.get('status')({ data: JSON.stringify({ listening: true }) });
    assert.deepEqual(received, [{ listening: true }]);

    offSseEvent('status', onStatus);
    lastSource.listeners.get('status')({ data: JSON.stringify({ listening: false }) });
    assert.equal(received.length, 1);

    pauseSSE();
    assert.equal(isSseActive(), false);
    assert.equal(lastSource.closed, true);

    resumeSSE();
    assert.equal(isSseActive(), true);
    assert.equal(resumeCalls, 1);

    globalThis.fetch = async () => { throw new Error('offline'); };
    lastSource.onerror();
    await new Promise((r) => setTimeout(r, 10));
    assert.equal(offlineTriggered, true);
    stopSSE();
  } finally {
    resetSseForTest();
    globalThis.EventSource = prevES;
    globalThis.fetch = prevFetch;
  }
});
