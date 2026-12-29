// SPDX-License-Identifier: LGPL-3.0-or-later
// Dashboard Screen section, multi-stream keyed-Map roster, Cast controls,
// physical blanking confirmation modal, and shared live screen snapshot state.

import { apiRequest, apiPost, apiPostQuiet, apiDelete } from '../client/http.js';
import { t } from '../client/i18n.js';
import { esc, screenSize } from '../state/format.js';
import {
  mergeServerCapabilities,
  screenPlaces,
  screenAppName,
  screenPictureFigures,
  screenPipelineSummary,
  screenTelemetrySummary,
  screenRosterDetailText,
  filterVideoCastDevices,
  shouldHideScreenSection,
  computeActiveDisplaysSignature,
  computeRosterSignature,
  computeCastTargetsSignature,
} from '../state/screen_model.js';
import {
  patchText,
  setText,
  setHTML,
  showToast,
  setButtonLoading,
  showDashError,
  hideDashError,
  isDashboardViewActive,
} from './dom.js';
import { openModal, closeModal, getActiveModalState } from './modal.js';

let lastScreen = null;
let blankConfirmDeadlineMs = 0;
let blankConfirmTimer = null;
let lastBlankConfirmPending = false;
let blankConfirmListenersWired = false;
let multiStreamListenersWired = false;
let lastRosterSignature = '';
let lastCastTargetsSignature = '';
let lastActiveDisplaysSignature = '';
const rosterRowNodes = new Map();
const screenUpdateListeners = new Set();
let configSyncHooks = {
  read: () => ({}),
  write: () => {},
};

export function onScreenUpdated(fn) {
  if (typeof fn === 'function') screenUpdateListeners.add(fn);
  return () => screenUpdateListeners.delete(fn);
}

export function setScreenConfigSync(hooks) {
  configSyncHooks = {
    read: hooks && typeof hooks.read === 'function' ? hooks.read : () => ({}),
    write: hooks && typeof hooks.write === 'function' ? hooks.write : () => {},
  };
}

export function readScreenConfigSync() {
  return configSyncHooks.read() || {};
}

export function writeScreenConfigSync(patch) {
  configSyncHooks.write(patch);
}

export function getLastScreen() {
  return lastScreen;
}

export function setScreenRow(id, text) {
  const el = document.getElementById(id);
  if (!el) return;
  patchText(el, text);
  el.hidden = !text;
}

function renderBlankConfirmCountdownText() {
  const remainingMs = Math.max(0, blankConfirmDeadlineMs - Date.now());
  const secs = String(Math.max(1, Math.ceil(remainingMs / 1000)));
  const msg = t('settings.screen.blank-physical.confirm-body', [secs]);
  setText('blank-confirm-modal-body', msg);
  setText('settings-screen-blank-confirm-body', msg);
  return remainingMs;
}

function stopBlankConfirmTimer() {
  if (blankConfirmTimer) {
    clearInterval(blankConfirmTimer);
    blankConfirmTimer = null;
  }
}

export async function confirmBlankMonitors() {
  const res = await apiPostQuiet('/api/screen/confirm-blank-monitors', {}, 5000);
  if (!res.ok) {
    showToast((res.data && res.data.error) || t('settings.toast.failed'), 'error');
    return;
  }
  if (res.data && typeof res.data.supported === 'boolean') updateScreen(res.data);
  showToast(t('settings.toast.saved'), 'ok');
}

export async function restorePhysicalDisplays() {
  const res = await apiPostQuiet('/api/screen/restore-displays', {}, 5000);
  if (!res.ok) {
    showToast((res.data && res.data.error) || t('settings.toast.failed'), 'error');
    return;
  }
  writeScreenConfigSync({ screenBlankPhysicalMonitors: false });
  if (res.data && typeof res.data.supported === 'boolean') updateScreen(res.data);
  setText('settings-screen-restore-status', t('dashboard.screen.displays-restored'));
  showToast(t('dashboard.screen.displays-restored'), 'ok');
}

export function wireBlankConfirmButtonsOnce() {
  if (blankConfirmListenersWired) return;
  blankConfirmListenersWired = true;
  const bind = (id, handler) => {
    const el = document.getElementById(id);
    if (el) el.addEventListener('click', handler);
  };
  bind('blank-confirm-keep', confirmBlankMonitors);
  bind('settings-screen-blank-keep', confirmBlankMonitors);
  bind('blank-confirm-restore', restorePhysicalDisplays);
  bind('settings-screen-blank-restore', restorePhysicalDisplays);
  bind('settings-btnRestoreDisplays', restorePhysicalDisplays);
}

function syncBlankConfirmUI(s) {
  wireBlankConfirmButtonsOnce();
  const pending = Boolean(s && s.blankConfirmPending === true);
  const banner = document.getElementById('settings-screen-blank-confirm');
  if (pending) {
    const remainingMs = (typeof s.blankConfirmRemainingMs === 'number' && s.blankConfirmRemainingMs > 0)
      ? s.blankConfirmRemainingMs
      : 15000;
    blankConfirmDeadlineMs = Date.now() + remainingMs;
    renderBlankConfirmCountdownText();
    if (banner) banner.hidden = false;
    if (!lastBlankConfirmPending) {
      openModal('blank-confirm-modal', {
        initialFocusId: 'blank-confirm-restore',
        dismissible: false,
        onEscape: restorePhysicalDisplays,
      });
    }
    if (!blankConfirmTimer) {
      blankConfirmTimer = setInterval(() => {
        const left = renderBlankConfirmCountdownText();
        if (left <= 0) {
          stopBlankConfirmTimer();
          refreshScreenOverview();
        }
      }, 1000);
    }
  } else {
    stopBlankConfirmTimer();
    if (banner) banner.hidden = true;
    const active = getActiveModalState();
    if (active && active.id === 'blank-confirm-modal') {
      closeModal('blank-confirm-modal', true);
    }
  }
  lastBlankConfirmPending = pending;
}

function renderActiveDisplaysStrip(s) {
  const strip = document.getElementById('screen-active-displays');
  if (!strip) return;
  const displays = (s && s.multiStream && Array.isArray(s.multiStream.displays))
    ? s.multiStream.displays.filter((d) => d && d.attachCount > 0)
    : [];
  strip.hidden = displays.length === 0;
  if (displays.length === 0) {
    if (lastActiveDisplaysSignature !== '') {
      lastActiveDisplaysSignature = '';
      setHTML(strip, '');
    }
    return;
  }
  const sig = computeActiveDisplaysSignature(displays);
  if (sig === lastActiveDisplaysSignature) return;
  lastActiveDisplaysSignature = sig;
  setHTML(strip, displays.map((d) => {
    const label = d.friendlyName || d.label || d.id;
    const viewers = d.attachCount === 1
      ? t('dashboard.screen.viewers.one')
      : t('dashboard.screen.viewers.many', [String(d.attachCount)]);
    const res = d.width > 0 && d.height > 0 ? (screenSize(d) + ' · ' + d.refreshHz + ' Hz') : '';
    const hdr = d.hdr10 ? t('settings.screen.hdr.hdr10') : '';
    const text = [label, res, hdr, viewers].filter(Boolean).join(' · ');
    return '<span class="screen-display-chip">' + esc(text) + '</span>';
  }).join(''));
}

function renderMultiStreamRoster(s, streams) {
  const roster = document.getElementById('screen-roster');
  const panicBtn = document.getElementById('screen-panic-mute');
  if (panicBtn) {
    const hasGuests = streams.some((st) => st && st.ownerRole === 'guest');
    panicBtn.hidden = !hasGuests;
    const isMuted = Boolean(s.multiStream && s.multiStream.panicMutedGuests === true);
    patchText(panicBtn, t(isMuted ? 'dashboard.screen.panic-unmute' : 'dashboard.screen.panic-mute'));
  }
  if (!roster) return;
  roster.hidden = streams.length === 0;
  if (streams.length === 0) {
    if (lastRosterSignature !== '') {
      lastRosterSignature = '';
      rosterRowNodes.clear();
      setHTML(roster, '');
    }
    return;
  }
  const sig = computeRosterSignature(streams);
  if (sig !== lastRosterSignature) {
    lastRosterSignature = sig;
    const html = streams.map((st) => {
      const sid = esc(String(st.streamId));
      const owner = esc(st.deviceName || st.deviceId || st.transport || '');
      const policy = st.inputPolicy || 'view_only';
      const isEditableGuest = st.ownerRole === 'guest' && st.transport !== 'cast';
      const policyAria = esc(t('dashboard.screen.input.aria', [st.deviceName || st.deviceId || '']));
      const policyControl = isEditableGuest
        ? '<select class="form-input" data-stream-policy="' + sid + '" aria-label="' + policyAria + '">' +
            '<option value="interactive"' + (policy === 'interactive' ? ' selected' : '') + '>' + esc(t('dashboard.screen.input.interactive')) + '</option>' +
            '<option value="gamepad_only"' + (policy === 'gamepad_only' ? ' selected' : '') + '>' + esc(t('dashboard.screen.input.gamepad-only')) + '</option>' +
            '<option value="view_only"' + (policy === 'view_only' ? ' selected' : '') + '>' + esc(t('dashboard.screen.input.view-only')) + '</option>' +
          '</select>'
        : '<span class="screen-roster-badge" data-roster-badge="' + sid + '">' +
            esc(st.transport === 'cast'
              ? t('dashboard.screen.input.view-only')
              : t('dashboard.screen.role.admin')) +
          '</span>';
      return '<div class="screen-roster-row" data-stream-id="' + sid + '">' +
        '<div class="screen-roster-meta">' +
          '<span class="screen-roster-name" data-roster-name="' + sid + '">' + owner + '</span>' +
          '<span class="screen-detail" data-roster-detail="' + sid + '"></span>' +
        '</div>' +
        '<div class="screen-roster-actions">' +
          policyControl +
          '<button class="btn btn-undo btn-compact" type="button" data-stream-stop="' + sid + '">' + esc(t('dashboard.screen.stop')) + '</button>' +
        '</div>' +
      '</div>';
    }).join('');
    setHTML(roster, html);
    rosterRowNodes.clear();
    for (const detailEl of roster.querySelectorAll('[data-roster-detail]')) {
      const sid = detailEl.getAttribute('data-roster-detail');
      if (!sid) continue;
      const entry = rosterRowNodes.get(sid) || {};
      entry.detailEl = detailEl;
      rosterRowNodes.set(sid, entry);
    }
    for (const selectEl of roster.querySelectorAll('select[data-stream-policy]')) {
      const sid = selectEl.getAttribute('data-stream-policy');
      if (!sid) continue;
      const entry = rosterRowNodes.get(sid) || {};
      entry.selectEl = selectEl;
      rosterRowNodes.set(sid, entry);
    }
  }
  for (const st of streams) {
    const entry = rosterRowNodes.get(String(st.streamId));
    if (!entry) continue;
    if (entry.detailEl) patchText(entry.detailEl, screenRosterDetailText(s, st));
    if (entry.selectEl && st.inputPolicy && entry.selectEl.value !== st.inputPolicy) {
      entry.selectEl.value = st.inputPolicy;
    }
  }
}

function renderCastControls(s, castList) {
  const wrap = document.getElementById('screen-cast-controls');
  if (!wrap) return;
  const castActive = Boolean(s && s.video && s.video.on === 'cast');
  const castBlocked = Boolean(s && s.castBlocked === true);
  const castEnded = s && s.castEnded ? s.castEnded : null;
  wrap.hidden = castList.length === 0 && !castActive && !castBlocked && !castEnded;
  let statusNote = '';
  if (castBlocked) statusNote = t('dashboard.screen.cast.blocked');
  else if (castEnded && castEnded.name) statusNote = t('dashboard.screen.cast.ended', [castEnded.name]);
  setScreenRow('screen-cast-status-note', statusNote);
  const overlayRow = document.getElementById('screen-cast-overlay-row');
  if (overlayRow) overlayRow.hidden = !castActive;
  const sel = document.getElementById('screen-cast-target');
  if (!sel) return;
  const sig = computeCastTargetsSignature(castList);
  if (sig !== lastCastTargetsSignature) {
    lastCastTargetsSignature = sig;
    const html = castList.map((d) => {
      const suffix = (d.nativeDish && d.nativeDish.online)
        ? ' · ' + t('dashboard.screen.cast.native-available')
        : '';
      return '<option value="' + esc(d.id) + '">' + esc((d.name || d.id) + suffix) + '</option>';
    }).join('');
    setHTML(sel, html);
    if (!sel.value && castList.length > 0) sel.value = String(castList[0].id);
  }
  const chosen = castList.find((d) => d.id === sel.value);
  const nativeHint = (chosen && chosen.nativeDish)
    ? t('dashboard.screen.cast.native-hint', [chosen.nativeDish.name || chosen.name])
    : '';
  setScreenRow('screen-cast-native-hint', nativeHint);
}

export function wireMultiStreamControlsOnce() {
  if (multiStreamListenersWired) return;
  multiStreamListenersWired = true;
  const panicBtn = document.getElementById('screen-panic-mute');
  if (panicBtn) {
    panicBtn.addEventListener('click', async () => {
      const muted = !(lastScreen && lastScreen.multiStream &&
                      lastScreen.multiStream.panicMutedGuests === true);
      const res = await apiPostQuiet('/api/screen/roster/panic-mute', { muted }, 5000);
      if (res.ok && res.data && typeof res.data.supported === 'boolean') updateScreen(res.data);
      else if (!res.ok) showToast(res.data.error || t('settings.toast.failed'), 'error');
    });
  }
  const roster = document.getElementById('screen-roster');
  if (roster) {
    roster.addEventListener('change', async (e) => {
      const sel = e.target.closest('select[data-stream-policy]');
      if (!sel) return;
      const sid = sel.dataset.streamPolicy;
      const res = await apiPostQuiet('/api/screen/streams/' + encodeURIComponent(sid) + '/input-policy',
                                     { inputPolicy: sel.value }, 5000);
      if (res.ok && res.data && typeof res.data.supported === 'boolean') updateScreen(res.data);
      else if (!res.ok) showToast(res.data.error || t('settings.toast.failed'), 'error');
    });
    roster.addEventListener('click', async (e) => {
      const btn = e.target.closest('button[data-stream-stop]');
      if (!btn) return;
      const sid = btn.dataset.streamStop;
      const res = await apiDelete('/api/screen/streams/' + encodeURIComponent(sid));
      if (res.ok && res.data && typeof res.data.supported === 'boolean') updateScreen(res.data);
      else if (!res.ok) showToast(res.data.error || t('settings.toast.failed'), 'error');
    });
  }
  const castBtn = document.getElementById('screen-cast-start');
  if (castBtn) {
    castBtn.addEventListener('click', async () => {
      const targetSel = document.getElementById('screen-cast-target');
      const overlaySel = document.getElementById('screen-cast-overlay');
      const target = targetSel ? targetSel.value : '';
      if (!target) return;
      const overlay = overlaySel ? overlaySel.value : 'off';
      const res = await apiPostQuiet('/api/screen/cast', { target, sound: true, overlay }, 8000);
      if (res.ok && res.data && typeof res.data.supported === 'boolean') updateScreen(res.data);
      else if (!res.ok) showToast(res.data.error || t('settings.toast.failed'), 'error');
    });
  }
  const overlaySel = document.getElementById('screen-cast-overlay');
  if (overlaySel) {
    overlaySel.addEventListener('change', async () => {
      const res = await apiPostQuiet('/api/screen/overlay', { overlay: overlaySel.value }, 5000);
      if (!res.ok) showToast(res.data.error || t('settings.toast.failed'), 'error');
    });
  }
}

export function renderScreenSection() {
  const s = lastScreen;
  const section = document.getElementById('screen-section');
  if (!s || !section || !isDashboardViewActive()) return;
  wireMultiStreamControlsOnce();
  const places = screenPlaces(s);
  const picture = places.find((place) => place.what === 'screen');
  const sound = places.find((place) => place.what === 'sound');
  const app = s.app && s.apps.find((listed) => listed.id === s.app.id);
  const figures = screenPictureFigures(s);
  const multiStreams = (s.multiStream && Array.isArray(s.multiStream.streams))
    ? s.multiStream.streams
    : [];
  const castList = filterVideoCastDevices(s);
  const showRestore = s.physicalMonitorsBlanked === true || s.blankConfirmPending === true ||
    (s.blankPhysicalSupported === true && s.blankPhysicalEnabled === true);
  section.hidden = shouldHideScreenSection(s, places, app, multiStreams, castList);
  document.getElementById('screen-stop').hidden = places.length === 0 && multiStreams.length === 0;
  const restoreBtn = document.getElementById('screen-restore-displays');
  if (restoreBtn) restoreBtn.hidden = !showRestore;
  document.getElementById('screen-dot').hidden = places.length === 0 && multiStreams.length === 0;
  setScreenRow('screen-app', app ? screenAppName(app) : '');
  setScreenRow('screen-place', picture ? picture.name : '');
  setScreenRow('screen-sound', sound ? t('dashboard.screen.sound-on', [sound.name]) : '');
  setScreenRow('screen-pipeline', screenPipelineSummary(s));
  setScreenRow('screen-figures', figures.text);
  setScreenRow('screen-telemetry', screenTelemetrySummary(s));
  document.getElementById('screen-behind').hidden = !figures.behind;
  renderActiveDisplaysStrip(s);
  renderMultiStreamRoster(s, multiStreams);
  renderCastControls(s, castList);
}

export function updateScreen(s) {
  lastScreen = s;
  syncBlankConfirmUI(s);
  renderScreenSection();
  for (const fn of screenUpdateListeners) fn(s);
}

export async function refreshScreenOverview() {
  const res = await apiRequest('/api/screen');
  if (res.ok && res.data && typeof res.data.supported === 'boolean') {
    let data = res.data;
    if (!Array.isArray(data.strategies)) {
      const caps = await apiRequest('/api/server/capabilities');
      if (caps.ok && caps.data && caps.data.host) {
        data = mergeServerCapabilities(data, caps.data);
      }
    }
    updateScreen(data);
    return data;
  }
  return null;
}

export async function stopScreen() {
  const btn = document.getElementById('screen-stop');
  const restore = setButtonLoading(btn);
  const res = await apiPost('/api/screen/stop', {});
  restore();
  if (!res.ok) {
    showDashError(res.data.error);
    return;
  }
  hideDashError();
  updateScreen(res.data);
}

export function getScreenUpdateListenerCountForTest() {
  return screenUpdateListeners.size;
}

export function resetScreenViewForTest() {
  stopBlankConfirmTimer();
  lastScreen = null;
  blankConfirmDeadlineMs = 0;
  lastBlankConfirmPending = false;
  blankConfirmListenersWired = false;
  multiStreamListenersWired = false;
  lastRosterSignature = '';
  lastCastTargetsSignature = '';
  lastActiveDisplaysSignature = '';
  rosterRowNodes.clear();
  screenUpdateListeners.clear();
  configSyncHooks = { read: () => ({}), write: () => {} };
}
