// SPDX-License-Identifier: LGPL-3.0-or-later
// Regression tests for cold-boot i18n readiness ordering and view lifecycle listener idempotency.

import test from 'node:test';
import assert from 'node:assert/strict';

import {
  installDomEnvironment,
  openAppPage,
  readWeb,
  jsonResponse,
  settled,
  resetAllWebState,
} from '../web_dom_fixture.mjs';
import { bootApp } from '../../web/app.js';
import { initI18n, ready as i18nReady, interpolate } from '../../web/js/client/i18n.js';
import { emitSseEvent } from '../../web/js/client/sse.js';
import {
  initUpdatesView,
  getUpdatesChangeListenerCountForTest,
} from '../../web/js/views/updates_view.js';
import {
  updateScreen,
  getScreenUpdateListenerCountForTest,
} from '../../web/js/views/screen_view.js';
import { updateBackendPanel } from '../../web/js/views/driver_banner_view.js';

const EN_CATALOG = JSON.parse(readWeb('lang/en.json'));

function sampleUpdateAvailableSnapshot(version = '2.9.0') {
  return {
    state: 'update-available',
    currentVersion: '2.1.2',
    platformId: 'windows',
    channel: 'stable',
    autoCheck: true,
    autoDownload: false,
    autoInstall: false,
    bytesDownloaded: 0,
    totalBytes: 8192,
    message: '',
    failedPhase: 'idle',
    dismissed: false,
    lastCheckEpoch: 1700000000,
    info: {
      available: true,
      version,
      channel: 'stable',
      assetName: `SatelliteSetup-${version}.exe`,
      assetSize: 8192,
      assetSha256: 'ab',
      htmlUrl: `https://github.com/TinkerNorth/satellite/releases/tag/${version}`,
      publishedAtEpoch: 1700000000,
      installMethod: 'installer',
      manualInstruction: '',
      releaseNotes: 'notes',
    },
  };
}

test('cold boot waits for /lang/en.json even when /api/updates/status settles immediately', async () => {
  let releaseLang = null;
  const langDeferred = new Promise((resolve) => {
    releaseLang = () => resolve(jsonResponse(EN_CATALOG));
  });
  let updatesFetches = 0;

  const env = installDomEnvironment({
    at: '/dashboard',
    language: 'en',
    fetchImpl: (url) => {
      if (url === '/lang/en.json') return langDeferred;
      if (url === '/api/updates/status') {
        updatesFetches++;
        return Promise.resolve(jsonResponse(sampleUpdateAvailableSnapshot('2.9.0')));
      }
      return Promise.resolve(jsonResponse({}));
    },
  });

  try {
    const boot = bootApp({ i18n: { force: true } });
    await settled();

    // While /lang/en.json is still pending, updatesFetch must not have raced ahead
    // and rendered raw i18n keys into the dashboard or settings slots.
    assert.equal(updatesFetches, 0, 'updates status fetch waits until i18n catalog resolves');
    assert.equal(
      env.el('dashboard-update-slot').textContent.includes('updates.'),
      false,
      'dashboard update slot must not render raw updates.* keys before i18n is ready'
    );
    assert.equal(
      env.el('settings-platform').textContent.includes('updates.'),
      false,
      'settings platform field must not render raw updates.* keys before i18n is ready'
    );

    releaseLang();
    await boot;
    await settled();

    assert.equal(updatesFetches, 1, 'updates status fetch runs once i18n is ready');
    const titleEl = env.el('dashboard-update-slot').querySelector('.update-banner-title');
    assert.ok(titleEl, 'dashboard update banner mounted');
    const expectedTitle = interpolate(EN_CATALOG['updates.state.available.title'], ['2.9.0']);
    assert.equal(titleEl.textContent, expectedTitle);
    assert.equal(titleEl.textContent.includes('updates.'), false);

    const platformText = env.says('settings-platform');
    assert.equal(platformText, EN_CATALOG['updates.platform.windows']);
    assert.equal(platformText.includes('updates.'), false);
  } finally {
    env.restoreTimers();
    resetAllWebState();
  }
});

test('i18n ready() called before initI18n() does not resolve prematurely', async () => {
  let releaseLang = null;
  const langDeferred = new Promise((resolve) => {
    releaseLang = () => resolve(jsonResponse(EN_CATALOG));
  });
  let updatesFetches = 0;

  const env = installDomEnvironment({
    at: '/dashboard',
    language: 'en',
    fetchImpl: (url) => {
      if (url === '/lang/en.json') return langDeferred;
      if (url === '/api/updates/status') {
        updatesFetches++;
        return Promise.resolve(jsonResponse(sampleUpdateAvailableSnapshot('3.0.1')));
      }
      return Promise.resolve(jsonResponse({}));
    },
  });

  try {
    // Deliberately invoke initUpdatesView() BEFORE initI18n() to verify ready() defense-in-depth.
    initUpdatesView();
    await settled();
    assert.equal(updatesFetches, 0, 'i18nReady() stays pending before initI18n() is called');

    const i18nPromise = initI18n({ force: true });
    await settled();
    assert.equal(updatesFetches, 0, 'i18nReady() stays pending while /lang/en.json is in flight');

    releaseLang();
    await Promise.all([i18nPromise, i18nReady()]);
    await settled();

    assert.equal(updatesFetches, 1, 'updatesFetch fires after initI18n resolves');
    const titleEl = env.el('dashboard-update-slot').querySelector('.update-banner-title');
    assert.ok(titleEl, 'dashboard update banner mounted');
    assert.equal(titleEl.textContent, interpolate(EN_CATALOG['updates.state.available.title'], ['3.0.1']));
    assert.equal(env.says('settings-platform'), EN_CATALOG['updates.platform.windows']);
  } finally {
    env.restoreTimers();
    resetAllWebState();
  }
});

test('switching /dashboard <-> /settings repeatedly does not leak pub/sub listeners', async () => {
  const outdatedBackends = [
    {
      id: 'hidmaestro',
      available: true,
      supported: true,
      versionState: 'outdated',
      driverVersion: '1.0.0',
      bundledVersion: '1.2.0',
      upgradeRequired: true,
      restartPending: false,
    },
  ];
  const pairedDevices = [
    { id: 'dev-1', name: 'Steam Deck', state: 'connected', lastIP: '192.168.1.50', pairedAt: 'today', role: 'admin' },
  ];

  const page = await openAppPage({
    at: '/dashboard',
    answers: {
      'GET /api/devices': pairedDevices,
      'GET /api/backend/status': { id: 'hidmaestro', available: true, supported: true, backends: outdatedBackends },
      'GET /api/updates/status': sampleUpdateAvailableSnapshot('2.9.0'),
    },
  });

  try {
    // Visit /settings once so both dashboard and settings subscriptions are registered.
    page.goTo('/settings');
    await settled();
    page.goTo('/dashboard');
    await settled();

    const screenCountAfterFirstCycle = getScreenUpdateListenerCountForTest();
    const updatesCountAfterFirstCycle = getUpdatesChangeListenerCountForTest();
    assert.equal(updatesCountAfterFirstCycle, 1, 'driver banner subscribes once to updates changes');
    assert.equal(screenCountAfterFirstCycle, 3, 'devices + screen_settings + settings subscribe once each to screen updates');

    // Switch back and forth 5 full times.
    for (let i = 0; i < 5; i++) {
      page.goTo('/settings');
      page.goTo('/dashboard');
    }
    await settled();

    assert.equal(
      getScreenUpdateListenerCountForTest(),
      screenCountAfterFirstCycle,
      'screen update listener count must not grow across /dashboard <-> /settings switches'
    );
    assert.equal(
      getUpdatesChangeListenerCountForTest(),
      updatesCountAfterFirstCycle,
      'updates change listener count must not grow across /dashboard <-> /settings switches'
    );

    // Populate backend panel and spy on renderDriverBanner invocations via #driver-banner lookups.
    updateBackendPanel(outdatedBackends[0], true, outdatedBackends);
    const origGetById = page.document.getElementById.bind(page.document);
    let driverBannerLookups = 0;
    page.document.getElementById = (id) => {
      if (id === 'driver-banner') driverBannerLookups++;
      return origGetById(id);
    };

    try {
      emitSseEvent('update', sampleUpdateAvailableSnapshot('2.9.1'));
      assert.equal(
        driverBannerLookups,
        1,
        'a single update SSE event triggers renderDriverBanner() exactly once after repeated tab switches'
      );
    } finally {
      page.document.getElementById = origGetById;
    }

    // Trigger a screen update targeting the connected device and confirm device-list renders once.
    page.hearDevices(pairedDevices, [
      {
        connectionId: 'c-1',
        deviceId: 'dev-1',
        senderIP: '192.168.1.50',
        activeControllerCount: 0,
        controllers: [],
        screenGranted: true,
      },
    ]);
    const devListEl = page.el('device-list');
    const writesBefore = devListEl.innerHTMLWrites;
    updateScreen({
      allowScreen: true,
      supported: true,
      soundSupported: true,
      video: { on: 'device', name: 'Steam Deck', deviceId: 'dev-1' },
      audio: { on: 'here' },
      viewers: [],
      streams: [],
      castDevices: [],
    });
    await settled();
    assert.equal(
      devListEl.innerHTMLWrites - writesBefore,
      1,
      'a single screen update triggers device-list render once after repeated tab switches'
    );
  } finally {
    page.restoreTimers();
    resetAllWebState();
  }
});
