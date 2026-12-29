// SPDX-License-Identifier: LGPL-3.0-or-later
// Settings page controls, port save/undo, network interface, GameStream PIN, and controller DB.

import { apiRequest, apiGet, apiPost, apiPostQuiet } from '../client/http.js';
import { ensureSSE } from '../client/sse.js';
import { t } from '../client/i18n.js';
import { esc } from '../state/format.js';
import { screenPlaces } from '../state/screen_model.js';
import {
  SETTINGS_AUDIO_KEYS,
  SETTINGS_OPTIN_KEYS,
  SETTINGS_PORTS,
  createDefaultSettingsConfig,
  parseValidPort,
  isPortValueDirty,
  portRefusalMessage,
  applyStatusToSettingsConfig,
  controllerDbLastText,
} from '../state/settings_model.js';
import {
  setText,
  showToast,
  getDishTheme,
  setDishTheme,
} from './dom.js';
import { registerView, getActiveViewId } from './router.js';
import { getNetInfo } from './netinfo_view.js';
import { updatesResetForm, updatesFetch } from './updates_view.js';
import {
  getLastScreen,
  updateScreen,
  refreshScreenOverview,
  wireBlankConfirmButtonsOnce,
  setScreenRow,
  onScreenUpdated,
  setScreenConfigSync,
} from './screen_view.js';
import {
  setScreenHostPlatform,
  renderScreenCard,
  checkScreen,
  handleScreenLineClick,
  setScreenCheckResult,
  subscribeScreenSettingsCardOnce,
} from './screen_settings_view.js';
import { setAllowReversePairingHint } from './pairing_view.js';

let settingsSavedConfig = createDefaultSettingsConfig();
let settingsListenersWired = false;
let screenHooksWired = false;

function settingsOptInEl(key) {
  return document.getElementById('settings-' + key);
}

function settingsAudioEl(key) {
  return document.getElementById('settings-' + key);
}

function settingsPortEl(key, part) {
  return document.getElementById('settings-' + key + (part ? '-' + part : ''));
}

function settingsApplyGamestreamSubState() {
  const hostToggle = document.getElementById('settings-gamestreamHost');
  const show = Boolean(hostToggle && hostToggle.checked);
  const pinRow = document.getElementById('settings-gamestream-pin-row');
  const dblRow = document.getElementById('settings-gamestream-double-refresh-row');
  if (pinRow) pinRow.hidden = !show;
  if (dblRow) dblRow.hidden = !show;
}

function settingsApplyAudioSubState() {
  const master = document.getElementById('settings-controllerAudio');
  const sub = document.getElementById('settings-audio-sub');
  if (!master || !sub) return;
  sub.classList.toggle('is-dimmed', !master.checked);
}

function settingsPortDirty(key) {
  const el = settingsPortEl(key);
  return !!el && isPortValueDirty(el.value, settingsSavedConfig[key]);
}

function settingsAnyPortDirty() {
  return Object.keys(SETTINGS_PORTS).some(settingsPortDirty);
}

function settingsPortTyped(key) {
  const el = settingsPortEl(key);
  return el ? parseValidPort(el.value) : null;
}

export function settingsRenderPortStops() {
  const places = settingsPortDirty('screenPort') ? screenPlaces(getLastScreen()) : [];
  setText('settings-screenPort-stops',
          places.map((place) => t('settings.screen-port.stops-' + place.what, [place.name])).join(' '));
}

function settingsRenderPort(key) {
  const input = settingsPortEl(key);
  if (!input) return;
  const dirty = settingsPortDirty(key);
  const saveBtn = settingsPortEl(key, 'save');
  const undoBtn = settingsPortEl(key, 'undo');
  if (saveBtn) saveBtn.disabled = !dirty;
  if (undoBtn) undoBtn.disabled = !dirty;
  input.setAttribute('aria-invalid', settingsPortTyped(key) === null ? 'true' : 'false');
  settingsRenderPortStops();
}

function settingsSetPortError(key, msg) {
  const el = settingsPortEl(key, 'error');
  if (el) el.textContent = msg;
}

function settingsSetPortStatus(key, msg, ok) {
  const el = settingsPortEl(key, 'status');
  if (!el) return;
  el.textContent = msg;
  el.classList.toggle('ok', ok);
}

function settingsClearPortWords(key) {
  settingsSetPortError(key, '');
  settingsSetPortStatus(key, '', false);
}

function settingsPortEdited(key) {
  settingsClearPortWords(key);
  settingsRenderPort(key);
}

function settingsShowSavedPort(key) {
  const el = settingsPortEl(key);
  if (el) el.value = settingsSavedConfig[key];
  settingsRenderPort(key);
}

function settingsUndoPort(key) {
  settingsClearPortWords(key);
  settingsShowSavedPort(key);
}

function settingsRefusePort(key, reason, asked) {
  settingsShowSavedPort(key);
  settingsSetPortError(key, portRefusalMessage(key, reason, asked, settingsSavedConfig[key]));
}

function settingsRenderCrashReportingHint(active, wanted) {
  const el = document.getElementById('settings-crashReporting-status');
  if (!el) return;
  if (!wanted) {
    el.textContent = t('settings.crash.status.off');
    return;
  }
  el.textContent = active ? t('settings.crash.status.on')
                          : t('settings.crash.status.unavailable');
}

function settingsRenderMdnsStatus(active) {
  const el = document.getElementById('settings-mdns-status');
  if (!el) return;
  el.textContent = active ? t('settings.mdns.active') : t('settings.mdns.inactive');
  el.classList.toggle('tone-success', !!active);
  el.classList.toggle('tone-warning', !active);
}

async function settingsRefreshCrashStatus() {
  const r = await apiGet('/api/status');
  if (!r.ok || !r.data) return;
  const d = r.data;
  settingsSavedConfig.crashReporting = d.crashReporting === true;
  const el = settingsOptInEl('crashReporting');
  if (el) el.checked = settingsSavedConfig.crashReporting;
  settingsRenderCrashReportingHint(d.crashReportingActive === true,
                                   settingsSavedConfig.crashReporting === true);
}

async function settingsSaveImmediateToggle(el, savedKey, postKey, opts = {}) {
  if (!el) return;
  const nextVal = !!el.checked;
  el.disabled = true;
  el.setAttribute('aria-busy', 'true');
  const payload = { [postKey]: nextVal };
  const res = await apiPostQuiet('/api/config', payload, 5000);
  el.disabled = false;
  el.removeAttribute('aria-busy');

  if (!res.ok) {
    el.checked = !!settingsSavedConfig[savedKey];
    if (opts.onChange) opts.onChange();
    showToast(res.status === 0 ? t('settings.save.unreachable') : t('settings.toast.failed'), 'error');
    return;
  }

  settingsSavedConfig[savedKey] = nextVal;
  if (opts.onChange) opts.onChange();
  showToast(t('settings.toast.saved'), 'ok');

  if (opts.refreshCrashStatus) await settingsRefreshCrashStatus();
  if (opts.refreshScreen) await refreshScreenOverview();
}

async function settingsSaveImmediateSelect(el, savedKey, postKey) {
  if (!el) return;
  const nextVal = el.value;
  el.disabled = true;
  el.setAttribute('aria-busy', 'true');
  const res = await apiPostQuiet('/api/config', { [postKey]: nextVal }, 5000);
  el.disabled = false;
  el.removeAttribute('aria-busy');

  const rejected = Boolean(res.data && res.data[postKey + 'Rejected']);
  if (!res.ok || rejected) {
    el.value = settingsSavedConfig[savedKey];
    showToast(res.status === 0 ? t('settings.save.unreachable') : t('settings.toast.failed'), 'error');
    return;
  }

  settingsSavedConfig[savedKey] = nextVal;
  showToast(t('settings.toast.saved'), 'ok');
  await refreshScreenOverview();
}

async function settingsSavePort(key) {
  settingsClearPortWords(key);
  const asked = settingsPortTyped(key);
  if (asked === null) {
    settingsRefusePort(key, 'outOfRange', asked);
    return;
  }

  const res = await apiPost('/api/config', { [key]: asked });
  if (!res.ok) {
    settingsSetPortStatus(key,
      res.status === 0
        ? t('settings.save.unreachable')
        : t('settings.save.failed', [(res.data && res.data.error) || t('settings.save.server-error')]),
      false);
    return;
  }

  const reply = res.data || {};
  settingsSavedConfig[key] = typeof reply[key] === 'number' ? reply[key] : asked;
  if (reply[key + 'Rejected']) {
    settingsRefusePort(key, reply[key + 'Reason'], asked);
    return;
  }
  settingsShowSavedPort(key);
  settingsSetPortStatus(key, t('settings.port.saved'), true);
  showToast(t('settings.port.saved'), 'ok');
  initNetworkSettings();
}

function settingsRenderInterfaceOptions(d) {
  const sel = document.getElementById('settings-interface');
  if (!sel) return;
  let html = '<option value="">' + esc(t('netinfo.interface.auto')) + '</option>';
  if (Array.isArray(d.interfaces)) {
    for (const f of d.interfaces) {
      const tag = f.physical ? '' : ' ' + t('netinfo.virtual');
      const label = (f.name || '') + ': ' + (f.ip || '') + tag;
      html += '<option value="' + esc(f.name) + '">' + esc(label) + '</option>';
    }
  }
  sel.innerHTML = html;
  sel.value = d.selected || '';
}

async function settingsAllowPublic() {
  const status = document.getElementById('settings-allow-public-status');
  if (status) status.textContent = t('netinfo.public.allowing');
  const res = await apiPost('/api/network/allow-public', {});
  if (res.ok && res.data && res.data.ok) {
    if (status) status.textContent = t('netinfo.public.allowed');
    initNetworkSettings();
  } else if (status) {
    status.textContent = t('netinfo.public.cancelled');
  }
}

function settingsRenderNetWarning(d) {
  const el = document.getElementById('settings-net-warning');
  if (!el) return;
  if (d.category === 'public' && !d.allowPublic) {
    el.innerHTML = '<span>' + esc(t('netinfo.public.warn')) + ' </span>' +
      '<button class="btn btn-save btn-compact" id="settings-allow-public" type="button">' +
      esc(t('netinfo.public.allow')) + '</button> ' +
      '<span id="settings-allow-public-status"></span>';
    el.classList.add('show');
    const btn = document.getElementById('settings-allow-public');
    if (btn) btn.addEventListener('click', settingsAllowPublic);
    return;
  }
  const fwState = d.firewall && d.firewall.supported ? d.firewall.state : '';
  if (fwState === 'missing' || fwState === 'wrong-profile') {
    el.innerHTML = '<span>' + esc(t('netinfo.firewall.warn')) + '</span>';
    el.classList.add('show');
    return;
  }
  el.classList.remove('show');
  el.innerHTML = '';
}

async function initNetworkSettings() {
  const d = await getNetInfo();
  if (!d) return;
  settingsRenderInterfaceOptions(d);
  settingsRenderNetWarning(d);
}

async function settingsInterfaceChange() {
  const sel = document.getElementById('settings-interface');
  if (!sel) return;
  const res = await apiPostQuiet('/api/config', { networkInterface: sel.value }, 5000);
  const note = document.getElementById('settings-interface-note');
  if (note) note.textContent = res.ok ? t('netinfo.restart-note') : t('settings.save.unreachable');
  showToast(res.ok ? t('settings.toast.saved') : t('settings.save.unreachable'), res.ok ? 'ok' : 'error');
  initNetworkSettings();
}

function wireScreenSyncHooksOnce() {
  if (screenHooksWired) return;
  screenHooksWired = true;
  subscribeScreenSettingsCardOnce();
  setScreenConfigSync({
    read: () => settingsSavedConfig,
    write: (patch) => Object.assign(settingsSavedConfig, patch || {}),
  });
  onScreenUpdated(() => settingsRenderPortStops());
}

export function wireSettingsListenersOnce() {
  wireScreenSyncHooksOnce();
  if (settingsListenersWired) return;
  settingsListenersWired = true;

  const themeSel = document.getElementById('settings-theme');
  if (themeSel) {
    themeSel.addEventListener('change', () => {
      setDishTheme(themeSel.value);
      showToast(t('settings.toast.theme'), 'ok');
    });
  }

  Object.keys(SETTINGS_PORTS).forEach((key) => {
    const input = settingsPortEl(key);
    const saveBtn = settingsPortEl(key, 'save');
    const undoBtn = settingsPortEl(key, 'undo');
    if (input) input.addEventListener('input', () => settingsPortEdited(key));
    if (saveBtn) saveBtn.addEventListener('click', () => settingsSavePort(key));
    if (undoBtn) undoBtn.addEventListener('click', () => settingsUndoPort(key));
  });

  const screenCheckBtn = document.getElementById('settings-btnScreenCheck');
  if (screenCheckBtn) screenCheckBtn.addEventListener('click', checkScreen);
  const screenLinesEl = document.getElementById('settings-screen-lines');
  if (screenLinesEl) screenLinesEl.addEventListener('click', handleScreenLineClick);

  [
    'screenDisplayStrategy',
    'screenPhysicalDisplayId',
    'screenRefreshMultiplier',
    'screenHdrMode',
    'screenSoundStrategy',
    'sessionMode',
    'onGameExit',
  ].forEach((k) => {
    const sel = document.getElementById('settings-' + k);
    if (sel) sel.addEventListener('change', () => settingsSaveImmediateSelect(sel, k, k));
  });

  const discoverGamesEl = document.getElementById('settings-discoverLocalGames');
  if (discoverGamesEl) {
    discoverGamesEl.addEventListener('change', () =>
      settingsSaveImmediateToggle(discoverGamesEl, 'discoverLocalGames', 'discoverLocalGames', {
        refreshScreen: true,
      }));
  }

  const gsDoubleEl = document.getElementById('settings-gamestreamAllowDoubleRefresh');
  if (gsDoubleEl) {
    gsDoubleEl.addEventListener('change', () =>
      settingsSaveImmediateToggle(
        gsDoubleEl, 'gamestreamAllowDoubleRefresh', 'gamestreamAllowDoubleRefresh'));
  }

  const matchClientEl = document.getElementById('settings-screenMatchClientMode');
  if (matchClientEl) {
    matchClientEl.addEventListener('change', () =>
      settingsSaveImmediateToggle(matchClientEl, 'screenMatchClientMode', 'screenMatchClientMode', {
        refreshScreen: true,
      }));
  }

  const blankMonitorsEl = document.getElementById('settings-screenBlankPhysicalMonitors');
  if (blankMonitorsEl) {
    blankMonitorsEl.addEventListener('change', () =>
      settingsSaveImmediateToggle(
        blankMonitorsEl, 'screenBlankPhysicalMonitors', 'screenBlankPhysicalMonitors', {
          refreshScreen: true,
        }));
  }

  wireBlankConfirmButtonsOnce();

  const cdbToggle = document.getElementById('settings-controllerDbUpdates');
  if (cdbToggle) cdbToggle.addEventListener('change', controllerDbToggle);

  const cdbCheck = document.getElementById('settings-btnCdbCheck');
  if (cdbCheck) cdbCheck.addEventListener('click', controllerDbCheck);

  const auto = document.getElementById('settings-autoStart');
  if (auto) {
    auto.addEventListener('change', () =>
      settingsSaveImmediateToggle(auto, 'autoStart', 'autoStart'));
  }

  const mouse = document.getElementById('settings-allowMouseControl');
  if (mouse) {
    mouse.addEventListener('change', async () => {
      const nextVal = !!mouse.checked;
      mouse.disabled = true;
      mouse.setAttribute('aria-busy', 'true');
      const res = await apiPostQuiet('/api/config', {
        allowKeyboardAndMouseControl: nextVal,
        allowMouseControl: nextVal,
        allowKeyboardControl: nextVal,
      }, 5000);
      mouse.disabled = false;
      mouse.removeAttribute('aria-busy');
      if (!res.ok) {
        mouse.checked = !!(settingsSavedConfig.allowMouseControl || settingsSavedConfig.allowKeyboardControl);
        showToast(res.status === 0 ? t('settings.save.unreachable') : t('settings.toast.failed'), 'error');
        return;
      }
      settingsSavedConfig.allowMouseControl = nextVal;
      settingsSavedConfig.allowKeyboardControl = nextVal;
      showToast(t('settings.toast.saved'), 'ok');
    });
  }

  const broadcast = document.getElementById('settings-discoveryBroadcast');
  if (broadcast) {
    broadcast.addEventListener('change', () =>
      settingsSaveImmediateToggle(broadcast, 'discoveryBroadcast', 'discoveryBroadcastEnabled'));
  }

  const allowAnytimePair = document.getElementById('settings-allowReversePairingWhenWindowClosed');
  if (allowAnytimePair) {
    allowAnytimePair.addEventListener('change', () =>
      settingsSaveImmediateToggle(allowAnytimePair, 'allowReversePairingWhenWindowClosed',
        'allowReversePairingWhenWindowClosed', {
          onChange: () => setAllowReversePairingHint(settingsSavedConfig.allowReversePairingWhenWindowClosed),
        }));
  }

  const audio = document.getElementById('settings-controllerAudio');
  if (audio) {
    audio.addEventListener('change', () => {
      settingsApplyAudioSubState();
      settingsSaveImmediateToggle(audio, 'controllerAudio', 'controllerAudio', {
        onChange: settingsApplyAudioSubState,
      });
    });
  }

  SETTINGS_AUDIO_KEYS.forEach((k) => {
    const el = settingsAudioEl(k);
    if (el) el.addEventListener('change', () => settingsSaveImmediateToggle(el, k, k));
  });

  const refreshLibBtn = document.getElementById('settings-btnRefreshLibrary');
  if (refreshLibBtn) {
    refreshLibBtn.addEventListener('click', async () => {
      refreshLibBtn.disabled = true;
      const res = await apiPostQuiet('/api/screen/apps/refresh', {}, 8000);
      refreshLibBtn.disabled = false;
      if (res.ok && res.data && typeof res.data.supported === 'boolean') {
        updateScreen(res.data);
        showToast(t('settings.screen.refresh-library.done'), 'ok');
      } else if (!res.ok) {
        showToast((res.data && res.data.error) || t('settings.toast.failed'), 'error');
      }
    });
  }

  SETTINGS_OPTIN_KEYS.forEach((k) => {
    const el = settingsOptInEl(k);
    if (el) {
      el.addEventListener('change', () => {
        if (k === 'gamestreamHost') settingsApplyGamestreamSubState();
        settingsSaveImmediateToggle(el, k, k, {
          refreshCrashStatus: k === 'crashReporting',
          onChange: k === 'gamestreamHost' ? settingsApplyGamestreamSubState : undefined,
        });
      });
    }
  });

  const gsPinBtn = document.getElementById('settings-gamestream-pin-submit');
  if (gsPinBtn) {
    gsPinBtn.addEventListener('click', async () => {
      const input = document.getElementById('settings-gamestream-pin');
      const pin = input ? input.value.trim() : '';
      if (!pin) return;
      const res = await apiPostQuiet('/api/gamestream/pin', { pin }, 5000);
      if (res.ok) {
        if (input) input.value = '';
        setScreenRow('settings-gamestream-pin-status', t('settings.gamestream.pin.accepted'));
      } else {
        setScreenRow('settings-gamestream-pin-status',
                     (res.data && res.data.error) || t('settings.gamestream.pin.failed'));
      }
    });
  }

  const ifaceSel = document.getElementById('settings-interface');
  if (ifaceSel) ifaceSel.addEventListener('change', settingsInterfaceChange);

  if (typeof addEventListener === 'function') {
    addEventListener('beforeunload', (e) => {
      if (getActiveViewId() === 'view-settings' && settingsAnyPortDirty()) {
        e.preventDefault();
        e.returnValue = '';
      }
    });
  }
}

export async function initSettings() {
  wireSettingsListenersOnce();
  controllerDbRefresh();
  updatesResetForm();
  ensureSSE();

  const themeSel = document.getElementById('settings-theme');
  if (themeSel) themeSel.value = getDishTheme();

  const statusRes = await apiGet('/api/status');
  if (statusRes.ok && statusRes.data) {
    const d = statusRes.data;
    settingsSavedConfig = applyStatusToSettingsConfig(settingsSavedConfig, d);
    setAllowReversePairingHint(settingsSavedConfig.allowReversePairingWhenWindowClosed);

    const discoverEl = document.getElementById('settings-discoverLocalGames');
    if (discoverEl) discoverEl.checked = settingsSavedConfig.discoverLocalGames;
    const smEl = document.getElementById('settings-sessionMode');
    if (smEl) smEl.value = settingsSavedConfig.sessionMode;
    const ogeEl = document.getElementById('settings-onGameExit');
    if (ogeEl) ogeEl.value = settingsSavedConfig.onGameExit;
    const gsDblEl = document.getElementById('settings-gamestreamAllowDoubleRefresh');
    if (gsDblEl) gsDblEl.checked = settingsSavedConfig.gamestreamAllowDoubleRefresh;
    const autoEl = document.getElementById('settings-autoStart');
    if (autoEl) autoEl.checked = d.autoStart;
    const mouseEl = document.getElementById('settings-allowMouseControl');
    if (mouseEl) mouseEl.checked = settingsSavedConfig.allowMouseControl;
    const broadcastEl = document.getElementById('settings-discoveryBroadcast');
    if (broadcastEl) broadcastEl.checked = settingsSavedConfig.discoveryBroadcast;
    const allowAnytimePairEl = document.getElementById('settings-allowReversePairingWhenWindowClosed');
    if (allowAnytimePairEl) {
      allowAnytimePairEl.checked = settingsSavedConfig.allowReversePairingWhenWindowClosed;
    }
    const audioEl = document.getElementById('settings-controllerAudio');
    if (audioEl) audioEl.checked = settingsSavedConfig.controllerAudio;
    SETTINGS_AUDIO_KEYS.forEach((k) => {
      const el = settingsAudioEl(k);
      if (el) el.checked = settingsSavedConfig[k];
    });
    SETTINGS_OPTIN_KEYS.forEach((k) => {
      const el = settingsOptInEl(k);
      if (el) el.checked = settingsSavedConfig[k];
    });
    settingsApplyAudioSubState();
    settingsApplyGamestreamSubState();
    settingsRenderCrashReportingHint(d.crashReportingActive === true,
                                     settingsSavedConfig.crashReporting === true);
    settingsRenderMdnsStatus(d.mdnsResponderActive === true);
  }

  Object.keys(SETTINGS_PORTS).forEach(settingsUndoPort);
  if (!getLastScreen()) await refreshScreenOverview();
  renderScreenCard();

  const verRes = await apiGet('/api/version');
  if (verRes.ok && verRes.data) {
    const v = verRes.data;
    setScreenHostPlatform(v.platformId || '');
    const lbl = document.getElementById('settings-autoStart-label');
    if (lbl) {
      switch (v.platformId) {
        case 'macos':
        case 'linux-appimage':
        case 'linux-deb':
        case 'linux-portable': lbl.textContent = t('settings.autostart.login'); break;
        default:               lbl.textContent = t('settings.autostart.windows');
      }
    }
  }

  updatesFetch();
  initNetworkSettings();
}

export function registerSettingsView() {
  wireScreenSyncHooksOnce();
  registerView('view-settings', {
    enter: initSettings,
    leave: () => {
      setScreenCheckResult('');
      setText('settings-screen-restore-status', '');
    },
    canLeave: () => !settingsAnyPortDirty(),
    discard: () => Object.keys(SETTINGS_PORTS).forEach(settingsUndoPort),
  });
}

// The controller database block beside the update check: version and source,
// the last check's time and result, its own switch and "Check now".
const CONTROLLER_DB_POLL_MS = 1000;
const CONTROLLER_DB_POLL_LIMIT = 30;

function controllerDbRender(s) {
  const version = document.getElementById('settings-cdb-version');
  const last = document.getElementById('settings-cdb-last');
  const toggle = document.getElementById('settings-controllerDbUpdates');
  const check = document.getElementById('settings-btnCdbCheck');
  const source = t('settings.controller-db.source.' + s.source);
  if (version) version.textContent = t('settings.controller-db.version-value', [s.activeVersion, source]);
  if (last) last.textContent = controllerDbLastText(s);
  if (toggle) toggle.checked = s.enabled === true;
  // Off means no request leaves the host, "Check now" included.
  if (check) check.disabled = s.enabled !== true || s.checking === true;
}

export async function controllerDbRefresh() {
  const res = await apiRequest('/api/controller-db/status');
  if (res.ok) controllerDbRender(res.data);
  return res;
}

async function controllerDbToggle() {
  const toggle = document.getElementById('settings-controllerDbUpdates');
  const res = await apiPostQuiet('/api/config', { controllerDbUpdates: toggle.checked }, 5000);
  showToast(res.ok ? t('settings.toast.saved') : t('settings.toast.failed'), res.ok ? 'ok' : 'error');
  controllerDbRefresh();
}

async function controllerDbCheck() {
  const before = await apiRequest('/api/controller-db/status');
  const startedAt = before.ok ? before.data.lastCheckAt : null;
  await apiPostQuiet('/api/controller-db/check', {}, 5000);
  for (let i = 0; i < CONTROLLER_DB_POLL_LIMIT; i++) {
    await new Promise((resolve) => setTimeout(resolve, CONTROLLER_DB_POLL_MS));
    const res = await controllerDbRefresh();
    const settled = res.ok && !res.data.checking && res.data.lastCheckAt !== startedAt;
    if (settled) return;
  }
}

export function resetSettingsViewForTest() {
  settingsSavedConfig = createDefaultSettingsConfig();
  settingsListenersWired = false;
  screenHooksWired = false;
}
