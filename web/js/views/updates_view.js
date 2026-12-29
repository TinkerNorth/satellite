// SPDX-License-Identifier: LGPL-3.0-or-later
// Inline and Settings update banners, preferences form, and restart confirmation modal.

import { apiRequest, apiPostQuiet } from '../client/http.js';
import { onSseEvent } from '../client/sse.js';
import { t, ready as i18nReady } from '../client/i18n.js';
import { formatRelativeEpoch } from '../state/format.js';
import {
  UPDATE_STATE_IDLE,
  UPDATE_STATE_CHECKING,
  UPDATE_STATE_DOWNLOADING,
  UPDATE_STATE_INSTALLING,
  UPDATE_SLOT_SETTINGS,
  UPDATE_ORIGIN_CHECK,
  UPDATE_ORIGIN_PREFS,
  UPDATE_ORIGIN_DRIVERS,
  UPDATE_STALE_TICK_MS,
  UPDATE_STALL_MS,
  UPDATE_COPIED_MS,
  UPDATE_POST_TIMEOUT_MS,
  UPDATE_GET_TIMEOUT_MS,
  UPDATE_STICKY_MAX_MS,
  UPDATE_MARKER_MAX_AGE_MS,
  UPDATE_MARKER_KEY,
  UPDATE_SPINNER_PX,
  UPDATE_SLOTS,
  UPDATE_CHECK_BLOCKED_STATES,
  UPDATE_PREF_IDS,
  UPDATE_STICKY_STATES,
  updatesIsSnapshot,
  updatesSignature,
  updatesIsCheckFailure,
  updatesResultSurvives,
  updatesViewModel,
  updatesStatelessModel,
  updatesPrefsFrom,
  updatesValidMarker,
  updatesResultFrom,
  updatesRestartCopy,
  platformSelfInstalls,
  formatPlatformId,
} from '../state/updates_model.js';
import {
  patchText,
  setText,
  patchHidden,
  patchAttr,
  showToast,
  getActiveConnectionCount,
} from './dom.js';
import { buttonLoaderHTML } from './loaders.js';
import { openModal, closeModal } from './modal.js';

let updatesState = null;
let updatesBooted = false;
let updatesBootVersion = '';
let updatesReloading = false;
let updatesBusy = null;
let updatesInline = null;
let updatesStaleGuard = null;
let updatesProgressMark = null;
let updatesCopiedSlot = '';
let updatesCopiedTimer = null;
let updatesSkipNotice = null;
let updatesResult = null;
let updatesRestartOrigin = UPDATE_SLOT_SETTINGS;
let savedPrefs = null;
let formSeeded = false;
let staticWired = false;
const changeListeners = new Set();

export function onUpdatesChange(fn) {
  if (typeof fn === 'function') changeListeners.add(fn);
  return () => changeListeners.delete(fn);
}

export function getUpdatesState() {
  return updatesState;
}

export function updatesActionBusy(origin, act) {
  const busy = updatesBusy;
  return !!busy && busy.origin === origin && busy.act === act;
}

export function updatesActionsLocked() {
  return updatesBusy !== null;
}

function updatesInlinePlace(origin) {
  return origin === UPDATE_ORIGIN_CHECK ? UPDATE_SLOT_SETTINGS : origin;
}

export function updatesInlineTextFor(place) {
  const note = updatesInline;
  return note && updatesInlinePlace(note.origin) === place ? note.text : '';
}

function updatesDownloadStalled() {
  const mark = updatesProgressMark;
  return !!mark && Date.now() - mark.at >= UPDATE_STALL_MS;
}

function updatesResultPinnedIn(slotId) {
  const busy = updatesBusy;
  const note = updatesInline;
  const retrying = !!busy && busy.origin === slotId && busy.act === 'result-retry';
  const retryFailed = !!note && note.origin === slotId && note.act === 'result-retry';
  return retrying || retryFailed;
}

function updatesUiFor(slotId) {
  const busy = updatesBusy;
  return {
    busyAct: busy && busy.origin === slotId ? busy.act : '',
    locked: busy !== null,
    cancelling: !!busy && busy.act === 'cancel',
    alert: updatesInlineTextFor(slotId),
    resultPinned: updatesResultPinnedIn(slotId),
    copied: updatesCopiedSlot === slotId,
    stalled: updatesDownloadStalled(),
    result: updatesResult,
    skipped: updatesSkipNotice,
  };
}

function updatesReadMarker() {
  try {
    const raw = sessionStorage.getItem(UPDATE_MARKER_KEY);
    const marker = raw ? JSON.parse(raw) : null;
    return updatesValidMarker(marker) ? marker : null;
  } catch (e) {
    return null;
  }
}

function updatesFreshMarker() {
  const marker = updatesReadMarker();
  const fresh = !!marker && Date.now() - marker.at <= UPDATE_MARKER_MAX_AGE_MS;
  return fresh ? marker : null;
}

function updatesWriteMarker(marker) {
  try { sessionStorage.setItem(UPDATE_MARKER_KEY, JSON.stringify(marker)); } catch (e) {}
}

function updatesRemoveMarker() {
  try { sessionStorage.removeItem(UPDATE_MARKER_KEY); } catch (e) {}
}

function updatesInstallMarker(s) {
  return { from: s.currentVersion, to: s.info.version, notes: s.info.htmlUrl, at: Date.now() };
}

function updatesNotesFor(version) {
  const s = updatesState;
  return s && s.info.version === version ? s.info.htmlUrl : '';
}

function updatesWriteMarkerOnce(from, to) {
  if (updatesReadMarker()) return;
  updatesWriteMarker({ from, to, notes: updatesNotesFor(to), at: Date.now() });
}

function updatesReload() {
  updatesReloading = true;
  location.reload();
}

function updatesReloadForNewVersion(s) {
  updatesWriteMarkerOnce(updatesBootVersion, s.currentVersion);
  updatesReload();
}

function updatesServerReplaced(s) {
  return updatesBooted && s.currentVersion !== updatesBootVersion;
}

function updatesRememberBoot(s) {
  if (updatesBooted) return;
  updatesBooted = true;
  updatesBootVersion = s.currentVersion;
}

function updatesTrackProgress(s) {
  if (s.state !== UPDATE_STATE_DOWNLOADING) {
    updatesProgressMark = null;
    return;
  }
  const moved = !updatesProgressMark || updatesProgressMark.bytes !== s.bytesDownloaded;
  if (moved) updatesProgressMark = { bytes: s.bytesDownloaded, at: Date.now() };
}

function updatesTrackRestart(s, firstAfterLoad) {
  if (s.state === UPDATE_STATE_INSTALLING) {
    updatesWriteMarker(updatesInstallMarker(s));
    return;
  }
  const marker = updatesReadMarker();
  if (!marker) return;
  updatesRemoveMarker();
  if (firstAfterLoad) updatesResult = updatesResultFrom(marker, s);
}

function updatesExpireNotes(s) {
  if (updatesSkipNotice && updatesSkipNotice.state !== s.state) updatesSkipNotice = null;
  if (updatesInline && updatesInline.state !== s.state) updatesInline = null;
  if (updatesResult && !updatesResultSurvives(s)) updatesResult = null;
}

function updatesBusyHolds(busy, s) {
  const holding = s.state === UPDATE_STICKY_STATES.get(busy.act);
  const expired = Date.now() - busy.since > UPDATE_STICKY_MAX_MS;
  return holding && !expired;
}

function updatesNoteCheckFailure(busy, s) {
  const reason = s.message || t('updates.error.unknown');
  const text = t('updates.error.check-failed', [reason]);
  updatesInline = { origin: busy.origin, act: busy.act, state: s.state, text };
}

function updatesSettleBusy(s) {
  const busy = updatesBusy;
  if (!busy || !busy.sticky || updatesBusyHolds(busy, s)) return;
  updatesBusy = null;
  const followedCheck = UPDATE_STICKY_STATES.get(busy.act) === UPDATE_STATE_CHECKING;
  const checkFailed = followedCheck && updatesIsCheckFailure(s);
  if (checkFailed) updatesNoteCheckFailure(busy, s);
  if (busy.act === 'result-retry' && !checkFailed) updatesResult = null;
}

function updatesIsStaleTick(s) {
  const guard = updatesStaleGuard;
  const guarding = !!guard && Date.now() < guard.until;
  return guarding && updatesSignature(s) === guard.signature;
}

function updatesAccept(s) {
  if (updatesReloading) return;
  if (updatesServerReplaced(s)) {
    updatesReloadForNewVersion(s);
    return;
  }
  const firstAfterLoad = !updatesBooted;
  updatesRememberBoot(s);
  updatesState = s;
  updatesTrackProgress(s);
  updatesTrackRestart(s, firstAfterLoad);
  updatesExpireNotes(s);
  updatesSettleBusy(s);
  updatesRenderAll();
}

function updatesReceive(s) {
  if (!updatesIsStaleTick(s)) updatesAccept(s);
}

export async function updatesFetch() {
  const res = await apiRequest('/api/updates/status', { timeoutMs: UPDATE_GET_TIMEOUT_MS });
  if (res.ok && updatesIsSnapshot(res.data)) updatesReceive(res.data);
}

export function updatesHandleSSE(snapshot) {
  if (updatesIsSnapshot(snapshot)) updatesReceive(snapshot);
}

function updatesCreateButton(a) {
  const b = document.createElement('button');
  b.type = 'button';
  b.dataset.act = a.act;
  return b;
}

function updatesPatchButtonContent(b, label, busy) {
  const content = (busy ? 'busy:' : 'idle:') + label;
  if (b.__content === content) return;
  b.__content = content;
  if (busy) b.innerHTML = buttonLoaderHTML(UPDATE_SPINNER_PX, label);
  else b.textContent = label;
  patchAttr(b, 'aria-busy', busy ? 'true' : null);
}

function updatesPatchButton(b, a) {
  const cls = a.primary ? 'btn btn-start' : 'btn btn-undo';
  if (b.className !== cls) b.className = cls;
  updatesPatchButtonContent(b, a.label, a.busy);
  if (b.disabled !== a.disabled) b.disabled = a.disabled;
  patchAttr(b, 'data-url', a.url ? a.url : null);
}

export function updatesPatchActions(container, actions) {
  if (!container) return;
  const keys = actions.map((a) => a.act).join(' ');
  if (container.__acts !== keys) {
    container.replaceChildren(...actions.map(updatesCreateButton));
    container.__acts = keys;
  }
  actions.forEach((a, i) => updatesPatchButton(container.children[i], a));
}

function updatesPatchText(el, text) {
  patchText(el, text);
  patchHidden(el, text === '');
}

function updatesPatchProgress(el, progress, title) {
  if (!el) return;
  patchHidden(el, progress === null);
  if (progress === null) return;
  const pctText = progress.indeterminate ? '' : progress.pct + '%';
  const valueNow = progress.indeterminate ? null : String(progress.pct);
  const valueText = progress.indeterminate && progress.label ? progress.label : null;
  el.classList.toggle('update-banner-progress-indeterminate', progress.indeterminate);
  patchAttr(el, 'aria-label', title);
  patchAttr(el, 'aria-valuenow', valueNow);
  patchAttr(el, 'aria-valuetext', valueText);
  const fill = el.querySelector('.update-banner-progress-fill');
  const width = progress.indeterminate ? '' : pctText;
  if (fill && fill.style.width !== width) fill.style.width = width;
  updatesPatchText(el.querySelector('.update-banner-progress-label'), progress.label);
  updatesPatchText(el.querySelector('.update-banner-progress-pct'), pctText);
  patchHidden(el.querySelector('.update-banner-progress-text'), progress.label === '' && pctText === '');
}

function updatesPatch(banner, model) {
  patchAttr(banner, 'data-state', model.key);
  banner.classList.toggle('update-banner-error', model.tone === 'error');
  banner.classList.toggle('update-banner-success', model.tone === 'success');
  patchHidden(banner, !model.visible);
  updatesPatchText(banner.querySelector('.update-banner-title'), model.title);
  updatesPatchText(banner.querySelector('.update-banner-detail'), model.detail);
  updatesPatchText(banner.querySelector('.update-manual-cmd'), model.code);
  updatesPatchProgress(banner.querySelector('.update-banner-progress'), model.progress, model.title);
  updatesPatchText(banner.querySelector('.update-banner-hint'), model.hint);
  patchText(banner.querySelector('.update-banner-alert'), model.alert);
  updatesPatchActions(banner.querySelector('.update-banner-actions'), model.actions);
}

function updatesMount(slotId) {
  const slot = document.getElementById(slotId);
  if (!slot) return null;
  if (!slot.firstElementChild) {
    const tpl = document.getElementById('tpl-update-banner');
    if (!tpl || !tpl.content || !tpl.content.firstElementChild) return null;
    slot.appendChild(tpl.content.firstElementChild.cloneNode(true));
    slot.addEventListener('click', updatesOnSlotClick);
  }
  return slot.firstElementChild;
}

function updatesRenderSlot(slot) {
  const banner = updatesMount(slot.slotId);
  if (!banner) return;
  const ui = updatesUiFor(slot.slotId);
  const model = updatesState
    ? updatesViewModel(slot.surface, updatesState, ui)
    : updatesStatelessModel(slot.surface, ui);
  updatesPatch(banner, model);
}

function updatesRenderCheckButton() {
  const btn = document.getElementById(UPDATE_ORIGIN_CHECK);
  if (!btn) return;
  const s = updatesState;
  const posting = updatesActionBusy(UPDATE_ORIGIN_CHECK, 'check');
  const lockedElsewhere = updatesActionsLocked() && !posting;
  const checking = posting || (!lockedElsewhere && !!s && s.state === UPDATE_STATE_CHECKING);
  const blocked = !!s && UPDATE_CHECK_BLOCKED_STATES.includes(s.state);
  const label = checking ? t('settings.updates.checking') : t('settings.updates.check');
  updatesPatchButtonContent(btn, label, checking);
  const disabled = checking || blocked || updatesActionsLocked();
  if (btn.disabled !== disabled) btn.disabled = disabled;
}

function updatesApplyToggleState() {
  const ac = document.getElementById('settings-autoCheck');
  const ad = document.getElementById('settings-autoDownload');
  const ai = document.getElementById('settings-autoInstall');
  const note = document.getElementById('settings-update-managed');
  if (!ac || !ad || !ai) return;
  const selfInstall = platformSelfInstalls(updatesState && updatesState.platformId);
  ad.disabled = !selfInstall || !ac.checked;
  ai.disabled = !selfInstall || !ad.checked || ad.disabled;
  patchHidden(note, selfInstall);
}

function updatesSeedFormOnce() {
  if (formSeeded || !updatesState) return;
  const s = updatesState;
  const ch = document.getElementById('settings-channel');
  const ac = document.getElementById('settings-autoCheck');
  const ad = document.getElementById('settings-autoDownload');
  const ai = document.getElementById('settings-autoInstall');
  if (!ch || !ac || !ad || !ai) return;
  ch.value = s.channel || 'stable';
  ac.checked = !!s.autoCheck;
  ad.checked = !!s.autoDownload;
  ai.checked = !!s.autoInstall;
  updatesApplyToggleState();
  savedPrefs = updatesPrefsFrom(s);
  formSeeded = true;
}

function updatesRenderSettingsFields() {
  if (!updatesState) return;
  const s = updatesState;
  setText('settings-version', s.currentVersion);
  setText('settings-platform', formatPlatformId(s.platformId));
  setText('settings-last-check', s.lastCheckEpoch ? formatRelativeEpoch(s.lastCheckEpoch) : t('settings.updates.never'));
  updatesSeedFormOnce();
  updatesApplyToggleState();
}

function updatesRenderPrefsStatus() {
  patchText(document.getElementById('settings-update-prefs-status'), updatesInlineTextFor(UPDATE_ORIGIN_PREFS));
}

function updatesRenderRestartConfirm() {
  const btn = document.getElementById('restart-modal-confirm');
  const locked = updatesActionsLocked();
  if (btn && btn.disabled !== locked) btn.disabled = locked;
}

export function updatesRenderAll() {
  UPDATE_SLOTS.forEach(updatesRenderSlot);
  updatesRenderCheckButton();
  updatesRenderSettingsFields();
  updatesRenderPrefsStatus();
  updatesRenderRestartConfirm();
  for (const fn of changeListeners) fn();
}

function updatesReadPrefsForm() {
  return {
    channel: document.getElementById('settings-channel')?.value,
    autoCheck: !!document.getElementById('settings-autoCheck')?.checked,
    autoDownload: !!document.getElementById('settings-autoDownload')?.checked,
    autoInstall: !!document.getElementById('settings-autoInstall')?.checked,
  };
}

function updatesPrefsDirty() {
  if (!savedPrefs) return false;
  const cur = updatesReadPrefsForm();
  return cur.channel !== savedPrefs.channel ||
    cur.autoCheck !== savedPrefs.autoCheck ||
    cur.autoDownload !== savedPrefs.autoDownload ||
    cur.autoInstall !== savedPrefs.autoInstall;
}

function updatesRestorePrefsForm() {
  if (!savedPrefs) return;
  const ch = document.getElementById('settings-channel');
  const ac = document.getElementById('settings-autoCheck');
  const ad = document.getElementById('settings-autoDownload');
  const ai = document.getElementById('settings-autoInstall');
  if (ch) ch.value = savedPrefs.channel;
  if (ac) ac.checked = savedPrefs.autoCheck;
  if (ad) ad.checked = savedPrefs.autoDownload;
  if (ai) ai.checked = savedPrefs.autoInstall;
  updatesApplyToggleState();
}

function updatesDropPrefsFailure() {
  if (updatesInline && updatesInline.origin === UPDATE_ORIGIN_PREFS) updatesInline = null;
}

function updatesHoldBusy(origin, act, s) {
  const holds = s.state === UPDATE_STICKY_STATES.get(act);
  return holds ? { origin, act, sticky: true, since: Date.now() } : null;
}

function updatesApplyReply(before, s) {
  updatesStaleGuard = before
    ? { until: Date.now() + UPDATE_STALE_TICK_MS, signature: updatesSignature(before) }
    : null;
  updatesAccept(s);
}

function updatesNoteNoReply(origin, act, before) {
  const text = origin === UPDATE_ORIGIN_PREFS
    ? t('settings.updates.prefs-failed')
    : t('updates.error.no-response');
  updatesInline = { origin, act, state: before ? before.state : '', text };
  updatesRenderAll();
}

async function updatesPost(origin, act, path, body = {}) {
  if (updatesBusy) return null;
  const before = updatesState;
  updatesBusy = { origin, act, sticky: false, since: Date.now() };
  updatesInline = null;
  updatesRenderAll();
  const res = await apiPostQuiet(path, body, UPDATE_POST_TIMEOUT_MS);
  const reply = updatesIsSnapshot(res.data) ? res.data : null;
  if (!reply) {
    updatesBusy = null;
    updatesNoteNoReply(origin, act, before);
    return null;
  }
  updatesBusy = updatesHoldBusy(origin, act, reply);
  updatesApplyReply(before, reply);
  return reply;
}

async function updatesSavePrefs() {
  const reply = await updatesPost(UPDATE_ORIGIN_PREFS, 'prefs', '/api/updates/preferences', updatesReadPrefsForm());
  if (reply) {
    savedPrefs = updatesPrefsFrom(reply);
    showToast(t('settings.updates.prefs-saved'), 'ok');
  } else {
    updatesRestorePrefsForm();
    showToast(t('settings.updates.prefs-failed'), 'error');
  }
}

function updatesOnPrefsInput() {
  updatesApplyToggleState();
  updatesDropPrefsFailure();
  updatesRenderPrefsStatus();
  if (updatesPrefsDirty()) updatesSavePrefs();
}

function updatesForgetResult() {
  updatesResult = null;
  updatesRenderAll();
}

async function updatesCheck() {
  const reply = await updatesPost(UPDATE_ORIGIN_CHECK, 'check', '/api/updates/check');
  if (reply) updatesForgetResult();
}

function updatesInstall() {
  updatesPost(updatesRestartOrigin, 'restart', '/api/updates/install');
}

export function updatesRepair() {
  updatesPost(UPDATE_ORIGIN_DRIVERS, 'repair', '/api/updates/repair');
}

function updatesPromptRestart() {
  const s = updatesState;
  if (!s) return;
  const body = document.getElementById('restart-modal-body');
  if (body) body.textContent = t('modal.restart.body', [s.info.version]);
  const warning = document.getElementById('restart-modal-warning');
  if (warning) patchHidden(warning, !(getActiveConnectionCount() > 0));
  openModal('restart-modal', { initialFocusId: 'restart-modal-cancel' });
}

function updatesCloseRestartModal() {
  closeModal('restart-modal');
}

function updatesConfirmRestart() {
  updatesCloseRestartModal();
  updatesInstall();
}

export function updatesRestartClicked(origin) {
  updatesRestartOrigin = origin;
  updatesPromptRestart();
}

function openExternal(url) {
  if (typeof url !== 'string' || typeof open !== 'function') return;
  try {
    const parsed = new URL(url);
    if (parsed.protocol === 'http:' || parsed.protocol === 'https:') {
      open(parsed.href, '_blank', 'noopener,noreferrer');
    }
  } catch (e) {}
}

async function updatesCopyClicked(slotId) {
  const text = updatesState ? (updatesState.info.manualInstruction || '') : '';
  let copied = false;
  try {
    await navigator.clipboard.writeText(text);
    copied = true;
  } catch (e) {
    copied = false;
  }
  if (copied) {
    clearTimeout(updatesCopiedTimer);
    updatesCopiedSlot = slotId;
    updatesCopiedTimer = setTimeout(() => {
      updatesCopiedSlot = '';
      updatesCopiedTimer = null;
      updatesRenderAll();
    }, UPDATE_COPIED_MS);
    updatesRenderAll();
    return;
  }
  const slot = document.getElementById(slotId);
  const pre = slot ? slot.querySelector('.update-manual-cmd') : null;
  if (!pre || typeof document.createRange !== 'function') return;
  const range = document.createRange();
  range.selectNodeContents(pre);
  const selection = getSelection();
  selection.removeAllRanges();
  selection.addRange(range);
}

const UPDATE_ACTIONS = new Map([
  ['download',       (slotId) => updatesPost(slotId, 'download', '/api/updates/download')],
  ['cancel',         (slotId) => updatesPost(slotId, 'cancel', '/api/updates/cancel')],
  ['restart',        (slotId) => updatesRestartClicked(slotId)],
  ['notes',          (_slotId, btn) => openExternal(btn.dataset.url)],
  ['dismiss',        (slotId) => updatesPost(slotId, 'dismiss', '/api/updates/dismiss')],
  ['skip',           async (slotId) => {
    const version = updatesState ? updatesState.info.version : '';
    const reply = await updatesPost(slotId, 'skip', '/api/updates/skip', { version });
    if (reply) {
      updatesSkipNotice = { version, state: reply.state };
      updatesRenderAll();
    }
  }],
  ['retry',          (slotId) => updatesPost(slotId, 'retry', '/api/updates/retry')],
  ['copy',           updatesCopyClicked],
  ['result-dismiss', updatesForgetResult],
  ['result-retry',   (slotId) => updatesPost(slotId, 'result-retry', '/api/updates/check')],
]);

function updatesOnSlotClick(e) {
  const btn = e.target.closest('button[data-act]');
  if (!btn || btn.disabled) return;
  const handler = UPDATE_ACTIONS.get(btn.dataset.act);
  if (handler) handler(e.currentTarget.id, btn);
}

export function updatesResetForm() {
  formSeeded = false;
  savedPrefs = null;
  updatesDropPrefsFailure();
}

export function updatesRestartPending() {
  const s = updatesState;
  const installing = !!s && s.state === UPDATE_STATE_INSTALLING;
  return installing || updatesFreshMarker() !== null;
}

export function updatesRestartCopyForOffline(elapsedMs) {
  const marker = updatesFreshMarker();
  const version = marker ? marker.to : (updatesState ? updatesState.info.version : '');
  return updatesRestartCopy(elapsedMs, version);
}

export async function updatesReloadIfRestarted() {
  const hadMarker = updatesReadMarker() !== null;
  let replaced = '';
  if (!hadMarker && updatesBooted) {
    const res = await apiRequest('/api/version', { timeoutMs: UPDATE_GET_TIMEOUT_MS });
    const version = res.ok && res.data && typeof res.data.version === 'string' ? res.data.version : '';
    if (version !== '' && version !== updatesBootVersion) replaced = version;
  }
  if (replaced) updatesWriteMarkerOnce(updatesBootVersion, replaced);
  const restarted = hadMarker || replaced !== '';
  if (restarted) updatesReload();
  return restarted;
}

export function initUpdatesView() {
  if (staticWired) return;
  staticWired = true;
  onSseEvent('update', updatesHandleSSE);
  const checkBtn = document.getElementById(UPDATE_ORIGIN_CHECK);
  if (checkBtn) checkBtn.addEventListener('click', updatesCheck);
  const confirm = document.getElementById('restart-modal-confirm');
  const cancel = document.getElementById('restart-modal-cancel');
  if (confirm) confirm.addEventListener('click', updatesConfirmRestart);
  if (cancel) cancel.addEventListener('click', updatesCloseRestartModal);
  UPDATE_PREF_IDS.forEach((id) => {
    const el = document.getElementById(id);
    if (el) el.addEventListener('change', updatesOnPrefsInput);
  });
  i18nReady().then(updatesFetch);
}

export function getUpdatesChangeListenerCountForTest() {
  return changeListeners.size;
}

export function resetUpdatesViewForTest() {
  clearTimeout(updatesCopiedTimer);
  updatesState = null;
  updatesBooted = false;
  updatesBootVersion = '';
  updatesReloading = false;
  updatesBusy = null;
  updatesInline = null;
  updatesStaleGuard = null;
  updatesProgressMark = null;
  updatesCopiedSlot = '';
  updatesCopiedTimer = null;
  updatesSkipNotice = null;
  updatesResult = null;
  updatesRestartOrigin = UPDATE_SLOT_SETTINGS;
  savedPrefs = null;
  formSeeded = false;
  staticWired = false;
  changeListeners.clear();
}
