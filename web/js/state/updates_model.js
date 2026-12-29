// SPDX-License-Identifier: LGPL-3.0-or-later
// Pure release-update state machine and view-model derivations.

import { t } from '../client/i18n.js';
import { formatBytes } from './format.js';

export const UPDATE_STATE_IDLE        = 'idle';
export const UPDATE_STATE_CHECKING    = 'checking';
export const UPDATE_STATE_UP_TO_DATE  = 'up-to-date';
export const UPDATE_STATE_AVAILABLE   = 'update-available';
export const UPDATE_STATE_DOWNLOADING = 'downloading';
export const UPDATE_STATE_VERIFYING   = 'verifying';
export const UPDATE_STATE_DOWNLOADED  = 'downloaded';
export const UPDATE_STATE_INSTALLING  = 'installing';
export const UPDATE_STATE_ERROR       = 'error';

export const UPDATE_SURFACE_DASHBOARD = 'dashboard';
export const UPDATE_SURFACE_SETTINGS  = 'settings';
export const UPDATE_SLOT_DASHBOARD    = 'dashboard-update-slot';
export const UPDATE_SLOT_SETTINGS     = 'settings-update-slot';
export const UPDATE_ORIGIN_CHECK      = 'settings-btnCheck';
export const UPDATE_ORIGIN_PREFS      = 'settings-update-prefs';
export const UPDATE_ORIGIN_DRIVERS    = 'driver-banner';

export const UPDATE_STALE_TICK_MS     = 1500;
export const UPDATE_STALL_MS          = 15000;
export const UPDATE_COPIED_MS         = 2000;
export const UPDATE_POST_TIMEOUT_MS   = 10000;
export const UPDATE_GET_TIMEOUT_MS    = 5000;
export const UPDATE_STICKY_MAX_MS     = 120000;
export const UPDATE_RESTART_SLOW_MS   = 120000;
export const UPDATE_MARKER_MAX_AGE_MS = 30 * 60 * 1000;
export const UPDATE_MARKER_KEY        = 'satellite-update-restart';
export const UPDATE_SPINNER_PX        = 14;

export const UPDATE_SLOTS = [
  { slotId: UPDATE_SLOT_DASHBOARD, surface: UPDATE_SURFACE_DASHBOARD },
  { slotId: UPDATE_SLOT_SETTINGS,  surface: UPDATE_SURFACE_SETTINGS },
];

export const UPDATE_RESULT_STATES        = [UPDATE_STATE_IDLE, UPDATE_STATE_UP_TO_DATE];
export const UPDATE_RESULT_KEEP_STATES   = [UPDATE_STATE_IDLE, UPDATE_STATE_UP_TO_DATE, UPDATE_STATE_CHECKING];
export const UPDATE_CHECK_BLOCKED_STATES = [UPDATE_STATE_DOWNLOADING, UPDATE_STATE_VERIFYING, UPDATE_STATE_INSTALLING];
export const UPDATE_PREF_IDS = ['settings-channel', 'settings-autoCheck', 'settings-autoDownload', 'settings-autoInstall'];

export const UPDATE_STICKY_STATES = new Map([
  ['cancel',       UPDATE_STATE_DOWNLOADING],
  ['repair',       UPDATE_STATE_CHECKING],
  ['result-retry', UPDATE_STATE_CHECKING],
]);

export function updatesIsSnapshot(d) {
  const hasState = !!d && typeof d.state === 'string';
  return hasState && !!d.info && typeof d.info === 'object';
}

export function updatesSignature(s) {
  return [s.state, s.bytesDownloaded, !!s.dismissed, s.failedPhase, s.info.version, s.lastCheckEpoch].join('|');
}

export function updatesIsCheckFailure(s) {
  return s.state === UPDATE_STATE_ERROR && s.failedPhase === UPDATE_STATE_CHECKING;
}

export function updatesResultSurvives(s) {
  return UPDATE_RESULT_KEEP_STATES.includes(s.state) || updatesIsCheckFailure(s);
}

export function updatesIsReinstall(s) {
  return s.info.version === s.currentVersion;
}

export function updatesPrefsFrom(s) {
  return {
    channel: s.channel || 'stable',
    autoCheck: !!s.autoCheck,
    autoDownload: !!s.autoDownload,
    autoInstall: !!s.autoInstall,
  };
}

export function platformSelfInstalls(id) {
  return id === 'windows' || id === 'macos' || id === 'linux-appimage';
}

export function formatPlatformId(id) {
  switch (id) {
    case 'windows':        return t('updates.platform.windows');
    case 'macos':          return t('updates.platform.macos');
    case 'linux-appimage': return t('updates.platform.linux-appimage');
    case 'linux-deb':      return t('updates.platform.linux-deb');
    case 'linux-rpm':      return t('updates.platform.linux-rpm');
    case 'linux-aur':      return t('updates.platform.linux-aur');
    case 'linux-snap':     return t('updates.platform.linux-snap');
    case 'linux-flatpak':  return t('updates.platform.linux-flatpak');
    case 'linux-portable': return t('updates.platform.linux-portable');
    default:               return id || t('updates.platform.unknown');
  }
}

export function updateErrorTitle(failedPhase) {
  switch (failedPhase) {
    case UPDATE_STATE_CHECKING:    return t('updates.error.checking');
    case UPDATE_STATE_DOWNLOADING: return t('updates.error.downloading');
    case UPDATE_STATE_VERIFYING:   return t('updates.error.verifying');
    case UPDATE_STATE_INSTALLING:  return t('updates.error.installing');
    default:                       return t('updates.error.default');
  }
}

export function updateErrorHint(failedPhase) {
  switch (failedPhase) {
    case UPDATE_STATE_CHECKING:
    case UPDATE_STATE_DOWNLOADING: return t('updates.error.hint.connection');
    case UPDATE_STATE_VERIFYING:   return t('updates.error.hint.verify');
    case UPDATE_STATE_INSTALLING:  return t('updates.error.hint.install');
    default:                       return '';
  }
}

export function updatesValidMarker(marker) {
  return !!marker && typeof marker.to === 'string' && typeof marker.at === 'number';
}

export function updatesResultFrom(marker, s, nowMs = Date.now()) {
  const fresh = nowMs - marker.at <= UPDATE_MARKER_MAX_AGE_MS;
  if (!fresh) return null;
  return {
    updated: s.currentVersion === marker.to,
    reinstall: marker.from === marker.to,
    version: marker.to,
    running: s.currentVersion,
    notes: typeof marker.notes === 'string' ? marker.notes : '',
  };
}

export function updatesRestartCopy(elapsedMs, version) {
  const slow = elapsedMs >= UPDATE_RESTART_SLOW_MS;
  return {
    title: t('updates.restart.title'),
    message: t('updates.restart.message', [version]),
    hint: slow ? t('updates.restart.slow') : t('updates.restart.hint'),
  };
}

function updatesModel(key, fields) {
  return Object.assign({
    key,
    visible: true,
    tone: 'info',
    title: '',
    detail: '',
    code: '',
    progress: null,
    hint: '',
    alert: '',
    actions: [],
  }, fields);
}

function updatesHidden(key) {
  return updatesModel(key, { visible: false });
}

function updatesAction(act, label, primary, url) {
  return { act, label, primary, url: url || '' };
}

function updatesNotesActions(url) {
  return url ? [updatesAction('notes', t('updates.btn.view-notes'), false, url)] : [];
}

function updatesDashboardActions(surface, act, label) {
  return surface === UPDATE_SURFACE_DASHBOARD ? [updatesAction(act, label, false)] : [];
}

function updatesLockAction(a, ui) {
  return Object.assign({}, a, { busy: a.act === ui.busyAct, disabled: ui.locked });
}

function updatesFinishModel(base, ui) {
  return Object.assign(base, {
    alert: base.visible ? ui.alert : '',
    actions: base.actions.map((a) => updatesLockAction(a, ui)),
  });
}

function updatesQuietView(surface, ui, key) {
  const failedCheck = surface === UPDATE_SURFACE_SETTINGS && ui.alert !== '';
  if (!failedCheck) return updatesHidden(key);
  return updatesModel(key, { tone: 'error', title: t('updates.error.checking') });
}

function updatesIndeterminate(label) {
  return { indeterminate: true, pct: 0, label };
}

function updatesAssetLine(s) {
  const size = s.info.assetSize ? ' · ' + formatBytes(s.info.assetSize) : '';
  return (s.info.assetName || '') + size;
}

function updatesDismissedHere(surface, s) {
  return surface === UPDATE_SURFACE_DASHBOARD && !!s.dismissed;
}

function updatesViewIdle(surface, s, ui) {
  return updatesQuietView(surface, ui, s.state);
}

function updatesViewChecking(surface, s) {
  if (surface !== UPDATE_SURFACE_SETTINGS) return updatesHidden(s.state);
  return updatesModel(s.state, {
    title: t('updates.state.checking.title'),
    progress: updatesIndeterminate(''),
  });
}

function updatesViewUpToDate(surface, s) {
  if (surface !== UPDATE_SURFACE_SETTINGS) return updatesHidden(s.state);
  return updatesModel(s.state, {
    tone: 'success',
    title: t('updates.state.uptodate.title'),
    detail: t('updates.state.uptodate.detail', [s.currentVersion]),
  });
}

function updatesViewOffer(surface, s) {
  return updatesModel(s.state, {
    title: t('updates.state.available.title', [s.info.version]),
    detail: updatesAssetLine(s),
    actions: [
      updatesAction('download', t('updates.btn.download'), true),
      ...updatesNotesActions(s.info.htmlUrl),
      ...updatesDashboardActions(surface, 'dismiss', t('updates.btn.remind-later')),
      updatesAction('skip', t('updates.btn.skip-version'), false),
    ],
  });
}

function updatesViewManual(surface, s, ui) {
  const command = s.info.manualInstruction || '';
  const copyLabel = ui.copied ? t('updates.btn.copied') : t('updates.btn.copy-command');
  const copy = command ? [updatesAction('copy', copyLabel, true)] : [];
  return updatesModel(s.state, {
    title: t('updates.state.available.title', [s.info.version]),
    detail: command ? t('updates.state.available.manual') : '',
    code: command,
    actions: [
      ...copy,
      ...updatesNotesActions(s.info.htmlUrl),
      ...updatesDashboardActions(surface, 'dismiss', t('updates.btn.remind-later')),
    ],
  });
}

function updatesViewAvailable(surface, s, ui) {
  if (updatesDismissedHere(surface, s)) return updatesHidden(s.state);
  return s.info.installMethod === 'manual' ? updatesViewManual(surface, s, ui) : updatesViewOffer(surface, s);
}

function updatesSizedProgress(s) {
  const pct = Math.min(100, Math.floor(100 * s.bytesDownloaded / s.totalBytes));
  const label = t('updates.state.downloading.detail',
                  [formatBytes(s.bytesDownloaded), formatBytes(s.totalBytes)]);
  return { indeterminate: false, pct, label };
}

function updatesOpenProgress(s) {
  return updatesIndeterminate(t('updates.state.downloading.received', [formatBytes(s.bytesDownloaded)]));
}

function updatesViewDownloading(surface, s, ui) {
  const cancelLabel = ui.cancelling ? t('updates.btn.cancelling') : t('updates.btn.cancel');
  return updatesModel(s.state, {
    title: t('updates.state.downloading.title', [s.info.version]),
    progress: s.totalBytes > 0 ? updatesSizedProgress(s) : updatesOpenProgress(s),
    hint: ui.stalled ? t('updates.state.downloading.stalled') : '',
    actions: [updatesAction('cancel', cancelLabel, false)],
  });
}

function updatesViewVerifying(surface, s) {
  return updatesModel(s.state, {
    title: t('updates.state.verifying.title'),
    detail: t('updates.state.verifying.detail', [s.info.assetName]),
    progress: updatesIndeterminate(''),
  });
}

function updatesViewReadyToInstall(surface, s) {
  return updatesModel(s.state, {
    title: t('updates.state.downloaded.title', [s.info.version]),
    detail: t('updates.state.downloaded.detail'),
    actions: [
      updatesAction('restart', t('updates.btn.restart-install'), true),
      ...updatesDashboardActions(surface, 'dismiss', t('updates.btn.install-later')),
    ],
  });
}

function updatesViewReadyToReinstall(surface, s) {
  return updatesModel(s.state, {
    title: t('updates.state.downloaded.reinstall-title', [s.info.version]),
    detail: t('updates.state.downloaded.reinstall-detail'),
    actions: [
      updatesAction('restart', t('updates.btn.restart-reinstall'), true),
      ...updatesDashboardActions(surface, 'dismiss', t('updates.btn.install-later')),
    ],
  });
}

function updatesViewDownloaded(surface, s) {
  if (updatesDismissedHere(surface, s)) return updatesHidden(s.state);
  return updatesIsReinstall(s) ? updatesViewReadyToReinstall(surface, s) : updatesViewReadyToInstall(surface, s);
}

function updatesViewInstalling(surface, s) {
  const title = updatesIsReinstall(s)
    ? t('updates.state.installing.reinstall-title', [s.info.version])
    : t('updates.state.installing.title', [s.info.version]);
  return updatesModel(s.state, {
    title,
    detail: t('updates.state.installing.detail'),
    progress: updatesIndeterminate(''),
  });
}

function updatesViewError(surface, s) {
  if (surface === UPDATE_SURFACE_DASHBOARD && updatesIsCheckFailure(s)) return updatesHidden(s.state);
  return updatesModel(s.state, {
    tone: 'error',
    title: updateErrorTitle(s.failedPhase),
    detail: s.message || t('updates.error.unknown'),
    hint: updateErrorHint(s.failedPhase),
    actions: [updatesAction('retry', t('updates.btn.try-again'), false)],
  });
}

function updatesViewUpdated(result) {
  const title = result.reinstall
    ? t('updates.result.reinstalled.title', [result.version])
    : t('updates.result.updated.title', [result.version]);
  return updatesModel('result-updated', {
    tone: 'success',
    title,
    detail: t('updates.result.updated.detail', [result.version]),
    actions: [
      ...updatesNotesActions(result.notes),
      updatesAction('result-dismiss', t('updates.btn.dismiss'), false),
    ],
  });
}

function updatesViewNotFinished(result) {
  return updatesModel('result-failed', {
    tone: 'error',
    title: t('updates.result.failed.title', [result.version]),
    detail: t('updates.result.failed.detail', [result.running]),
    actions: [
      updatesAction('result-retry', t('updates.btn.try-again'), false),
      updatesAction('result-dismiss', t('updates.btn.dismiss'), false),
    ],
  });
}

function updatesViewSkipped(notice) {
  return updatesModel('notice-skipped', {
    title: t('updates.notice.skipped.title', [notice.version]),
    detail: t('updates.notice.skipped.detail'),
  });
}

const UPDATE_VIEWS = new Map([
  [UPDATE_STATE_IDLE,        updatesViewIdle],
  [UPDATE_STATE_CHECKING,    updatesViewChecking],
  [UPDATE_STATE_UP_TO_DATE,  updatesViewUpToDate],
  [UPDATE_STATE_AVAILABLE,   updatesViewAvailable],
  [UPDATE_STATE_DOWNLOADING, updatesViewDownloading],
  [UPDATE_STATE_VERIFYING,   updatesViewVerifying],
  [UPDATE_STATE_DOWNLOADED,  updatesViewDownloaded],
  [UPDATE_STATE_INSTALLING,  updatesViewInstalling],
  [UPDATE_STATE_ERROR,       updatesViewError],
]);

function updatesBaseView(surface, s, ui) {
  if (ui.skipped && surface === UPDATE_SURFACE_SETTINGS) return updatesViewSkipped(ui.skipped);
  if (ui.result && (UPDATE_RESULT_STATES.includes(s.state) || ui.resultPinned)) {
    return ui.result.updated ? updatesViewUpdated(ui.result) : updatesViewNotFinished(ui.result);
  }
  const view = UPDATE_VIEWS.get(s.state);
  return view ? view(surface, s, ui) : updatesHidden(s.state);
}

export function updatesViewModel(surface, s, ui) {
  return updatesFinishModel(updatesBaseView(surface, s, ui), ui);
}

export function updatesStatelessModel(surface, ui) {
  return updatesFinishModel(updatesQuietView(surface, ui, UPDATE_STATE_IDLE), ui);
}
