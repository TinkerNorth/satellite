// SPDX-License-Identifier: LGPL-3.0-or-later
import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

import { setCatalogsForTest } from '../../web/js/client/i18n.js';
import {
  SCREEN_LANE_REASONS,
  mergeServerCapabilities,
  screenPlaces,
  screenPictureFigures,
  screenTelemetrySummary,
  screenRosterDetailText,
  filterVideoCastDevices,
  shouldHideScreenSection,
  computeRosterSignature,
} from '../../web/js/state/screen_model.js';
import {
  TEST_LANES,
  TOUCHPAD_SURFACE_TYPES,
  controllerStateLabel,
  controllerNoteLabel,
  batteryChip,
  touchpadChip,
  lightbarChip,
  motionStateId,
  controllerInputText,
  isRunningDriverBehind,
  driverBannerActions,
  updateCarriesDrivers,
} from '../../web/js/state/dashboard_model.js';
import {
  UPDATE_STATE_AVAILABLE,
  UPDATE_STATE_DOWNLOADING,
  UPDATE_STATE_DOWNLOADED,
  UPDATE_STATE_UP_TO_DATE,
  UPDATE_SURFACE_DASHBOARD,
  UPDATE_SURFACE_SETTINGS,
  updatesViewModel,
  platformSelfInstalls,
  updatesRestartCopy,
} from '../../web/js/state/updates_model.js';
import {
  DEBUG_GROUPS,
  debugRates,
  backendStateFor,
  loopCls,
  countCls,
  boolRow,
} from '../../web/js/state/debug_model.js';
import {
  REPORT_CATEGORIES,
  diagnosticsFileName,
  withReport,
  diagnosticsMailto,
} from '../../web/js/state/diagnostics_model.js';
import {
  parseValidPort,
  isPortValueDirty,
  portRefusalMessage,
  applyStatusToSettingsConfig,
  createDefaultSettingsConfig,
  isControllerDbCheckDisabled,
  firewallStatusView,
  netCategoryLabel,
} from '../../web/js/state/settings_model.js';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const enCatalog = JSON.parse(
  fs.readFileSync(path.resolve(__dirname, '..', '..', 'web', 'lang', 'en.json'), 'utf8'),
);

test.beforeEach(() => {
  setCatalogsForTest({ locale: 'en', en: enCatalog });
});

test('screen_model merges capabilities, computes places/figures/telemetry, and honors WEB-CAST-10', () => {
  assert.deepEqual(SCREEN_LANE_REASONS, ['portInUse', 'notResponding']);
  const merged = mergeServerCapabilities(
    { supported: true },
    { host: { screen: { strategyActive: 'virtual_capture', hdr10Supported: true }, sound: { periodMs: 5 } } },
  );
  assert.equal(merged.displayStrategyActive, 'virtual_capture');
  assert.equal(merged.hdr10Supported, true);
  assert.equal(merged.soundPeriodMs, 5);

  const places = screenPlaces({
    video: { on: 'cast', name: 'TV', deviceId: 'd1' },
    audio: { on: 'device', name: 'Phone', deviceId: 'd1' },
  });
  assert.deepEqual(places, [
    { what: 'screen', name: 'TV', deviceId: 'd1' },
    { what: 'sound', name: 'Phone', deviceId: 'd1' },
  ]);

  const castList = filterVideoCastDevices({
    castDevices: [
      { id: 'c1', name: 'TV', capabilityTier: 'video' },
      { id: 'c2', name: 'Speaker', capabilityTier: 'audio-only' },
    ],
  });
  assert.equal(castList.length, 1);
  assert.equal(shouldHideScreenSection({ allowScreen: false }, [], null, [], castList), true);
  assert.equal(shouldHideScreenSection({ allowScreen: true }, [], null, [], castList), false);

  const detail = screenRosterDetailText(
    { multiStream: { displays: [{ id: 'primary', label: 'Primary' }] } },
    { displaySourceId: 'primary', audioRoute: 'with_stream', video: { width: 1920, height: 1080, fps: 120 } },
  );
  assert.match(detail, /1920 × 1080 · 120 fps/);
  assert.ok(!detail.includes('with_stream'));
  assert.equal(computeRosterSignature([{ streamId: '1"x', transport: 'native_udp', ownerRole: 'guest' }]),
    '1"x:native_udp:guest');

  const pics = screenPictureFigures({
    video: { on: 'device', deviceId: 'p1' },
    viewers: [{ deviceId: 'p1', opened: true, video: { width: 1920, height: 1080 }, sentFps: 60, sentBitsPerSecond: 15_000_000, behind: false }],
  });
  assert.equal(pics.text, '1920 × 1080 · 60 fps · 15 Mbps');
  assert.equal(screenTelemetrySummary({
    video: { on: 'device', deviceId: 'p1' },
    viewers: [{ deviceId: 'p1', video: { width: 1920, height: 1080 }, telemetry: { encodeUs: 1200, networkRttUs: 600 } }],
  }), 'Enc 1.2 ms · Net 0.6 ms · Total 1.5 ms');
});

test('dashboard_model validates chips, driver version comparison, and single primary CTA', () => {
  assert.equal(TEST_LANES.length, 4);
  assert.equal(TOUCHPAD_SURFACE_TYPES.size, 3);
  assert.equal(controllerStateLabel('disabled'), 'Disabled in Windows');
  assert.equal(controllerNoteLabel('audio'), 'Controller audio disabled in Windows');
  assert.equal(motionStateId({ motionCapable: true, motionActive: true, motionSink: false }), 'nosink');
  assert.equal(batteryChip({ battery: { level: 8, status: 'discharging' } }).cls, 'battery-crit');
  assert.equal(touchpadChip({ touchpadMode: 'ds4', controllerType: 'xbox' }).cls, 'touchpad-nosurface');
  assert.equal(lightbarChip({ lightbarCapable: true, lightbar: '#112233' }).swatch, '#112233');
  assert.equal(lightbarChip({ lightbarCapable: true, lightbar: 'red;background:url(x)' }).swatch, null);
  assert.equal(controllerInputText({ input: { rateHz: 250 } }), 'Active · 250 Hz');
  assert.equal(isRunningDriverBehind('1.2.0', '1.3.0'), true);
  assert.equal(isRunningDriverBehind('1.3.0', '1.3.0'), false);

  const actions = driverBannerActions(
    [{ id: 'hidmaestro', available: false, errorCode: 'DRIVER_MISSING' }],
    true, false, false, null,
    { driverInstallBusy: false, driverInstallError: 'failed', backendGuideAvailable: true },
  );
  assert.equal(actions.filter((a) => a.primary).length, 1, 'exactly one primary CTA');
  assert.equal(actions[0].act, 'install-driver');
  assert.equal(actions[0].label, 'Try again');
  assert.equal(updateCarriesDrivers({ state: UPDATE_STATE_AVAILABLE, dismissed: false, info: { installMethod: 'self' } }), true);
});

test('updates_model state machine produces expected dashboard and settings models', () => {
  const baseUi = { busyAct: '', locked: false, cancelling: false, alert: '', resultPinned: false, copied: false, stalled: false, result: null, skipped: null };
  const snap = {
    state: UPDATE_STATE_AVAILABLE,
    currentVersion: '2.4.0',
    dismissed: false,
    bytesDownloaded: 0,
    totalBytes: 0,
    failedPhase: '',
    lastCheckEpoch: 1700000000,
    info: { version: '2.5.0', assetName: 'SatelliteSetup.exe', assetSize: 1024 * 1024, installMethod: 'self', htmlUrl: 'https://example.com' },
  };
  const offer = updatesViewModel(UPDATE_SURFACE_DASHBOARD, snap, baseUi);
  assert.equal(offer.visible, true);
  assert.equal(offer.actions[0].act, 'download');
  assert.equal(updatesViewModel(UPDATE_SURFACE_DASHBOARD, { ...snap, dismissed: true }, baseUi).visible, false);
  assert.equal(updatesViewModel(UPDATE_SURFACE_DASHBOARD, { ...snap, state: UPDATE_STATE_UP_TO_DATE }, baseUi).visible, false);
  assert.equal(updatesViewModel(UPDATE_SURFACE_SETTINGS, { ...snap, state: UPDATE_STATE_UP_TO_DATE }, baseUi).visible, true);

  const dl = updatesViewModel(UPDATE_SURFACE_SETTINGS, {
    ...snap, state: UPDATE_STATE_DOWNLOADING, bytesDownloaded: 512, totalBytes: 1024,
  }, { ...baseUi, stalled: true });
  assert.equal(dl.progress.pct, 50);
  assert.ok(dl.hint.length > 0);

  const reinstall = updatesViewModel(UPDATE_SURFACE_SETTINGS, {
    ...snap, state: UPDATE_STATE_DOWNLOADED, currentVersion: '2.5.0',
  }, baseUi);
  assert.match(reinstall.actions[0].label, /reinstall/i);
  assert.equal(platformSelfInstalls('windows'), true);
  assert.equal(platformSelfInstalls('linux-deb'), false);
  assert.notEqual(updatesRestartCopy(1000, '2.5.0').hint, updatesRestartCopy(200_000, '2.5.0').hint);
});

test('debug_model, diagnostics_model, and settings_model pure derivations', () => {
  assert.equal(DEBUG_GROUPS.length, 6);
  const rates = debugRates(
    { packets: 100, submitOk: 90, tx: { packets: 50, heartbeatAck: 10, sessionClose: 0 } },
    1000,
    { packets: 200, submitOk: 190, tx: { packets: 80, heartbeatAck: 20, sessionClose: 0 } },
    2000,
    9877,
  );
  assert.deepEqual(rates, { rxPps: 100, txPps: 30, submitPps: 100, eventPps: 20, locationPort: 9877 });
  assert.equal(backendStateFor({ backend: { supported: true, available: false } }), 'error');
  assert.equal(loopCls(1200), 'debug-err');
  assert.equal(countCls(3, 'debug-warn').cls, 'debug-warn');
  assert.equal(boolRow(true, true).cls, 'debug-ok');

  assert.equal(REPORT_CATEGORIES.length, 6);
  const bundle = withReport(
    {
      bundle: 1,
      createdAt: '2026-12-29T00:00:00Z',
      app: { name: 'satellite', version: '2.5.0', flavor: 'release' },
      device: { os: 'windows', arch: 'x64' },
      controllerDb: { bundledVersion: '1', activeVersion: '1', source: 'bundled', lastCheckAt: null, lastCheckResult: 'off' },
      hosts: [],
      controllers: [],
    },
    { category: 'audio', text: 'Crackling sound', controller: null },
  );
  const fname = diagnosticsFileName(bundle, new Date(2026, 11, 29, 8, 5, 9));
  assert.equal(fname, 'dish-diagnostics-satellite-20261229-080509.json');
  const mailto = diagnosticsMailto(bundle, fname);
  assert.ok(mailto.startsWith('mailto:support@tinkernorth.com?subject='));
  assert.ok(decodeURIComponent(mailto).includes('Crackling sound'));

  assert.equal(parseValidPort('9876'), 9876);
  assert.equal(parseValidPort('80'), null);
  assert.equal(parseValidPort('9876.5'), null);
  assert.equal(isPortValueDirty('9881', 9880), true);
  assert.match(portRefusalMessage('screenPort', 'outOfRange', null, 9880), /1024/);
  const hydrated = applyStatusToSettingsConfig(createDefaultSettingsConfig(), {
    allowMouseControl: false,
    allowKeyboardControl: true,
    allowReversePairingWhenWindowClosed: false,
    gamestreamHost: true,
  });
  assert.equal(hydrated.allowMouseControl, true);
  assert.equal(hydrated.allowReversePairingWhenWindowClosed, false);
  assert.equal(hydrated.gamestreamHost, true);
  assert.equal(isControllerDbCheckDisabled({ enabled: false, checking: false }), true);
  assert.equal(isControllerDbCheckDisabled({ enabled: true, checking: true }), true);
  assert.equal(isControllerDbCheckDisabled({ enabled: true, checking: false }), false);
  assert.equal(firewallStatusView('configured').tone, 'tone-success');
  assert.ok(netCategoryLabel('private').length > 0);
});
