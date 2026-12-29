// SPDX-License-Identifier: LGPL-3.0-or-later
// Driver status banner, summary chip, bundled driver installer, and setup guide.

import { apiGet, apiRequest, jsonPostOptions } from '../client/http.js';
import { t } from '../client/i18n.js';
import { esc } from '../state/format.js';
import {
  DRIVER_BANNER_BACKENDS,
  WINDOWS_DRIVER_BACKENDS,
  backendCopy,
  isRunningDriverBehind,
  driverShortName,
  driverRow,
  updateCarriesDrivers,
  driverBannerDetail,
  driverBannerActions,
} from '../state/dashboard_model.js';
import { UPDATE_ORIGIN_DRIVERS } from '../state/updates_model.js';
import {
  patchText,
  patchHidden,
  setHTML,
  showToast,
  copyTextWithFeedback,
  preferredScrollBehavior,
  isDashboardViewActive,
} from './dom.js';
import { getModalStackLength } from './modal.js';
import {
  getUpdatesState,
  updatesInlineTextFor,
  updatesActionBusy,
  updatesActionsLocked,
  updatesPatchActions,
  updatesRepair,
  updatesRestartClicked,
  onUpdatesChange,
} from './updates_view.js';

let backendGuideOpen = false;
let backendGuideAvailable = false;
let lastBackends = null;
let lastPrimaryBackend = null;
let driverInstallBusy = false;
let driverInstallRequestActive = false;
let driverInstallError = '';
let driverInstallErrorCode = '';
let listenersWired = false;

function driverBannerCoversPrimary() {
  if (!Array.isArray(lastBackends)) return false;
  return lastBackends.some((b) => b && DRIVER_BANNER_BACKENDS.includes(b.id) && !b.available);
}

function secondaryBackendGuides(primary) {
  if (!Array.isArray(lastBackends)) return [];
  const out = [];
  for (const b of lastBackends) {
    if (!b || b.id === primary.id || b.available) continue;
    const copy = backendCopy(b.id);
    const err = (copy.errors && copy.errors[b.errorCode]) || null;
    if (err) out.push({ icon: copy.icon, ...err });
  }
  return out;
}

function guideTitleHtml(icon, title) {
  const img = icon ? `<img src="${esc(icon)}" alt="" class="emoji-icon"> ` : '';
  return img + esc(title);
}

function guideStepsHtml(err) {
  const copyLabel = esc(t('common.copy'));
  const copyAria = esc(t('backend.guide.copy-cmd.label'));
  return (err.steps || []).map((s) => {
    let inner = esc(s.text);
    if (s.command) {
      inner += '<div class="guide-cmd-row">' +
               `<pre class="guide-cmd">${esc(s.command)}</pre>` +
               `<button class="btn btn-undo btn-copy" type="button" data-act="copy-guide-cmd" aria-label="${copyAria}">${copyLabel}</button>` +
               '</div>';
    }
    if (s.url) inner += ` <a href="${esc(s.url)}" target="_blank" rel="noopener">${esc(s.url)}</a>`;
    return `<li>${inner}</li>`;
  }).join('');
}

function populateBackendGuide(err, icon, extras) {
  const titleEl = document.getElementById('backend-guide-title');
  const bodyEl = document.getElementById('backend-guide-body');
  const stepsEl = document.getElementById('backend-guide-steps');
  const extraEl = document.getElementById('backend-guide-extra');
  if (!titleEl || !bodyEl || !stepsEl) return;

  if (!err) {
    setHTML(titleEl, esc(t('backend.guide.none.title')));
    patchText(bodyEl, t('backend.guide.none.body'));
    setHTML(stepsEl, '');
  } else {
    setHTML(titleEl, guideTitleHtml(icon, err.title));
    patchText(bodyEl, err.body);
    setHTML(stepsEl, guideStepsHtml(err));
  }

  if (extraEl) {
    setHTML(extraEl, (extras || []).map((x) =>
      `<h3 class="guide-title">${guideTitleHtml(x.icon, x.title)}</h3>` +
      `<p class="backend-guide-body">${esc(x.body)}</p>` +
      `<ol class="guide-steps">${guideStepsHtml(x)}</ol>`
    ).join(''));
  }
}

export function renderBackendAlert(backend) {
  const alert = document.getElementById('backend-alert');
  if (!alert) return;

  const primaryUnavailable = !!backend && !!backend.supported && !backend.available;
  const anyUnavailable = primaryUnavailable ||
    (Array.isArray(lastBackends) && lastBackends.some((b) => b && !b.available));

  if (!anyUnavailable) {
    backendGuideAvailable = false;
    alert.classList.remove('show');
    const guide = document.getElementById('backend-guide');
    patchHidden(guide, true);
    backendGuideOpen = false;
    const toggleBtn = document.getElementById('backend-guide-toggle');
    if (toggleBtn && toggleBtn.getAttribute('aria-expanded') !== 'false') {
      toggleBtn.setAttribute('aria-expanded', 'false');
    }
    return;
  }

  const target = primaryUnavailable
    ? backend
    : lastBackends.find((b) => b && !b.available);
  const copy = target ? backendCopy(target.id) : {};
  const err = (copy.errors && target && copy.errors[target.errorCode]) || null;
  const extras = target ? secondaryBackendGuides(target) : [];
  backendGuideAvailable = !!err || extras.length > 0;
  populateBackendGuide(err, copy.icon, extras);

  if (driverBannerCoversPrimary()) {
    alert.classList.remove('show');
    return;
  }

  if (primaryUnavailable) {
    alert.classList.add('show');
    const label = document.getElementById('backend-label');
    patchText(label, err ? err.title : t('backend.unavailable'));
  } else {
    alert.classList.remove('show');
  }
}

function renderDriverSummaryChip(rows, level) {
  const chip = document.getElementById('driver-summary-chip');
  const txt = document.getElementById('driver-summary-text');
  if (!chip || !txt) return;
  if (rows.length > 0 && level === 'ok') {
    const names = rows.map((b) => driverShortName(b.id)).join(', ');
    patchText(txt, names ? t('dashboard.host.drivers-ready-with', [names])
                         : t('dashboard.host.drivers-ready'));
    patchHidden(chip, false);
    return;
  }
  patchHidden(chip, true);
}

export function renderDriverBanner() {
  const banner = document.getElementById('driver-banner');
  if (!banner) return;
  const rows = Array.isArray(lastBackends)
    ? lastBackends.filter((b) => b && DRIVER_BANNER_BACKENDS.includes(b.id))
    : [];
  if (rows.length === 0) {
    patchHidden(banner, true);
    renderDriverSummaryChip([], 'none');
    return;
  }

  const hm = rows.find((b) => b.id === 'hidmaestro');
  if (hm && hm.available && (hm.versionState === 'current' || hm.versionState === 'newer') &&
      !hm.upgradeRequired) {
    driverInstallError = '';
    driverInstallErrorCode = '';
  }

  const items = rows.map((b) => ({ ...driverRow(b), icon: backendCopy(b.id).icon }));
  const level = items.some((r) => r.level === 'err') ? 'err'
              : items.some((r) => r.level === 'warn') ? 'warn' : 'ok';
  const restartPending = rows.some((b) => b.restartPending);
  const hasWindowsDrivers = rows.some((b) => WINDOWS_DRIVER_BACKENDS.has(b.id));
  const hmReconnectRunning = !!hm && hm.available &&
    (hm.versionState === 'current' || hm.versionState === 'newer') &&
    isRunningDriverBehind(hm.runningDriverVersion, hm.driverVersion);

  renderDriverSummaryChip(rows, level);

  if (level === 'ok') {
    driverInstallError = '';
    driverInstallErrorCode = '';
    patchHidden(banner, true);
    return;
  }

  banner.classList.toggle('driver-warn', level === 'warn');
  banner.classList.toggle('driver-err', level === 'err');
  patchHidden(banner, false);

  const reconnectOnly = hmReconnectRunning && !restartPending &&
    !rows.some((b) => !b.available || b.versionState === 'outdated' || !!b.upgradeRequired);
  const title = level === 'err' ? t('drivers.title.missing')
              : reconnectOnly ? t('drivers.title.reconnect')
              : t('drivers.title.attention');
  patchText(document.getElementById('driver-banner-title'), title);

  const list = document.getElementById('driver-list');
  if (list) {
    setHTML(list, items.map((r) =>
      `<li class="driver-row-${r.level}"><span class="backend-dot backend-${r.level}"></span>` +
      `<img src="${esc(r.icon)}" alt="" class="emoji-icon">${esc(r.text)}</li>`
    ).join(''));
  }

  const detail = document.getElementById('driver-banner-detail');
  const acts = document.getElementById('driver-banner-actions');
  if (!detail || !acts) return;

  const upd = getUpdatesState();
  const carries = hasWindowsDrivers && updateCarriesDrivers(upd);
  const ui = {
    inlineText: updatesInlineTextFor(UPDATE_ORIGIN_DRIVERS),
    driverInstallBusy,
    driverInstallError,
    driverInstallErrorCode,
    backendGuideAvailable,
    repairBusy: updatesActionBusy(UPDATE_ORIGIN_DRIVERS, 'repair'),
    restartBusy: updatesActionBusy(UPDATE_ORIGIN_DRIVERS, 'restart'),
    actionsLocked: updatesActionsLocked(),
  };
  patchText(detail, driverBannerDetail(rows, hasWindowsDrivers, restartPending, carries, upd, ui));
  updatesPatchActions(acts, driverBannerActions(rows, hasWindowsDrivers, restartPending, carries, upd, ui));
}

export function updateBackendPanel(backend, _backendActive, backends) {
  if (backend) lastPrimaryBackend = backend;
  if (backends !== undefined) lastBackends = backends;
  if (!isDashboardViewActive()) return;
  renderBackendAlert(lastPrimaryBackend);
  renderDriverBanner();
}

export function renderCachedBackendPanel() {
  if (lastPrimaryBackend || lastBackends) {
    renderBackendAlert(lastPrimaryBackend);
    renderDriverBanner();
  }
}

export async function checkBackendStatus(refresh) {
  const url = refresh ? '/api/backend/status?refresh=1' : '/api/backend/status';
  const r = await apiGet(url);
  if (!r.ok || !r.data) return;
  const d = r.data;
  if (typeof d.driverInstallInFlight === 'boolean') {
    driverInstallBusy = driverInstallRequestActive || d.driverInstallInFlight;
  }
  updateBackendPanel(d, d.available, d.backends);
}

async function installBundledDriver(backendId) {
  if (driverInstallBusy) return;
  const hmBefore = Array.isArray(lastBackends)
    ? lastBackends.find((b) => b && b.id === backendId)
    : null;
  const isUpdate = !!hmBefore && hmBefore.errorCode !== 'DRIVER_MISSING' &&
    (hmBefore.versionState === 'outdated' || !!hmBefore.upgradeRequired);
  driverInstallRequestActive = true;
  driverInstallBusy = true;
  driverInstallError = '';
  driverInstallErrorCode = '';
  renderDriverBanner();
  const r = await apiRequest('/api/backend/install-driver', jsonPostOptions({ id: backendId }));
  driverInstallRequestActive = false;
  driverInstallBusy = false;
  if (r.ok && r.data && r.data.ok !== false) {
    driverInstallError = '';
    driverInstallErrorCode = '';
    const ver = (r.data && (r.data.driverVersion || r.data.bundledVersion)) ||
      (hmBefore && hmBefore.bundledVersion) || '';
    await checkBackendStatus(true);
    let msg;
    if (r.data && r.data.restartPending) {
      msg = t('drivers.toast.restart-required', [ver]);
    } else if (r.data && r.data.installedBesideRunning) {
      msg = t('drivers.toast.updated-beside', [ver]);
    } else if (r.data && r.data.outcome === 'already_current') {
      msg = t('drivers.toast.already-current', [ver]);
    } else if (r.data && r.data.outcome === 'kept_newer') {
      msg = t('drivers.toast.kept-newer', [ver]);
    } else if (isUpdate || (r.data && r.data.outcome === 'upgraded')) {
      msg = t('drivers.toast.updated', [ver]);
    } else {
      msg = t('drivers.toast.installed', [ver]);
    }
    showToast(msg, 'ok');
    return;
  }
  driverInstallError = (r.data && r.data.error) || t('common.err.network');
  driverInstallErrorCode = (r.data && r.data.code) || '';
  await checkBackendStatus(true);
}

export function toggleBackendGuide() {
  backendGuideOpen = !backendGuideOpen;
  const guide = document.getElementById('backend-guide');
  const btn = document.getElementById('backend-guide-toggle');
  if (guide) patchHidden(guide, !backendGuideOpen);
  if (btn) {
    btn.setAttribute('aria-expanded', backendGuideOpen ? 'true' : 'false');
    const label = esc(t('backend.guide.toggle'));
    btn.innerHTML = backendGuideOpen
      ? '<span>' + label + '</span> <img src="img/icons/chevron_down.svg" alt="" class="emoji-icon">'
      : '<span>' + label + '</span> <img src="img/icons/chevron_right.svg" alt="" class="emoji-icon">';
  }
}

function openBackendGuide() {
  toggleBackendGuide();
  const guide = document.getElementById('backend-guide');
  if (guide && backendGuideOpen) {
    guide.scrollIntoView({ behavior: preferredScrollBehavior(), block: 'nearest' });
  }
}

const DRIVER_BANNER_HANDLERS = new Map([
  ['install-driver', () => installBundledDriver('hidmaestro')],
  ['repair',         updatesRepair],
  ['restart',        () => updatesRestartClicked(UPDATE_ORIGIN_DRIVERS)],
  ['guide',          openBackendGuide],
]);

function handleDriverBannerClick(e) {
  const btn = e.target.closest('button[data-act]');
  if (!btn || btn.disabled) return;
  const handler = DRIVER_BANNER_HANDLERS.get(btn.dataset.act);
  if (handler) handler();
}

function handleBackendGuideClick(e) {
  const btn = e.target.closest('button[data-act="copy-guide-cmd"]');
  if (!btn) return;
  const row = btn.closest('.guide-cmd-row');
  const pre = row ? row.querySelector('.guide-cmd') : null;
  const cmd = pre ? pre.textContent.trim() : '';
  if (cmd) copyTextWithFeedback(cmd, t('backend.guide.cmd-copied'));
}

export function wireDriverBannerListenersOnce() {
  onUpdatesChange(() => renderDriverBanner());
  if (listenersWired) return;
  listenersWired = true;
  const driverActs = document.getElementById('driver-banner-actions');
  if (driverActs) driverActs.addEventListener('click', handleDriverBannerClick);
  const guideToggle = document.getElementById('backend-guide-toggle');
  if (guideToggle) guideToggle.addEventListener('click', toggleBackendGuide);
  const guideEl = document.getElementById('backend-guide');
  if (guideEl) guideEl.addEventListener('click', handleBackendGuideClick);
  document.addEventListener('keydown', (e) => {
    if (e.key === 'Escape' && backendGuideOpen && getModalStackLength() === 0) {
      toggleBackendGuide();
    }
  });
}

export function resetDriverBannerForTest() {
  backendGuideOpen = false;
  backendGuideAvailable = false;
  lastBackends = null;
  lastPrimaryBackend = null;
  driverInstallBusy = false;
  driverInstallRequestActive = false;
  driverInstallError = '';
  driverInstallErrorCode = '';
  listenersWired = false;
}
