// SPDX-License-Identifier: LGPL-3.0-or-later
// Settings "Screen and sound" card: capabilities, D-95 strategy controls, and self-check.

import { apiPostQuiet } from '../client/http.js';
import { t } from '../client/i18n.js';
import { esc, screenNumber, screenSize } from '../state/format.js';
import {
  SCREEN_STATES,
  screenReasonText,
  screenLines,
  screenLineState,
  isVirtualDisplayStrategy,
  screenDisplayStrategyLabel,
  screenSoundStrategyLabel,
  screenStrategyReasonText,
  screenDriverLabel,
  screenCheckFigures,
} from '../state/screen_model.js';
import { patchText, setText, setHTML, showToast } from './dom.js';
import { getActiveViewId } from './router.js';
import { netInfoRow } from './netinfo_view.js';
import {
  getLastScreen,
  updateScreen,
  setScreenRow,
  onScreenUpdated,
  readScreenConfigSync,
  writeScreenConfigSync,
} from './screen_view.js';

const SCREEN_CHECK_TIMEOUT_MS = 20000;

const STATUS_MARKS = {
  dot: '<circle cx="6" cy="6" r="4"/>',
  ring: '<path fill-rule="evenodd" d="M6 2 a4 4 0 1 0 0 8 a4 4 0 1 0 0 -8 z M6 3.5 a2.5 2.5 0 1 1 0 5 a2.5 2.5 0 1 1 0 -5 z"/>',
  triangle: '<path fill-rule="evenodd" d="M6 1.2 L11 10.4 H1 Z M5.35 4.4 V7.3 H6.65 V4.4 Z M6 7.95 a0.75 0.75 0 1 0 0 1.5 a0.75 0.75 0 1 0 0 -1.5 z"/>',
  cross: '<path fill-rule="evenodd" d="M6 1 a5 5 0 1 0 0 10 a5 5 0 1 0 0 -10 z M6 5.01 L7.505 3.505 L8.495 4.495 L6.99 6 L8.495 7.505 L7.505 8.495 L6 6.99 L4.495 8.495 L3.505 7.505 L5.01 6 L3.505 4.495 L4.495 3.505 Z"/>',
};

let screenHostPlatform = '';
let screenCheckRunning = false;
let subscribed = false;

export function setScreenHostPlatform(platformId) {
  screenHostPlatform = platformId || '';
  renderScreenCard();
}

function statusLineHTML(mark, tone, words) {
  return '<span class="status-line tone-' + tone + '">' +
    '<svg class="status-mark" viewBox="0 0 12 12" aria-hidden="true">' + STATUS_MARKS[mark] + '</svg>' +
    esc(words) + '</span>';
}

function chooseScreenButtonHTML() {
  return '<button class="btn btn-undo btn-compact" type="button" data-act="choose-screen">' +
    esc(t('settings.screen.choose-screen')) + '</button>';
}

function screenLineDetail(entry) {
  const current = getLastScreen();
  if (!entry.reason) {
    let html = entry.ready ? '<p class="screen-figures">' + esc(entry.ready) + '</p>' : '';
    if (entry.line === 'screen' && entry.software) {
      const noteKey = entry.fedoraStockMesa
        ? 'settings.screen.software-note.fedora-mesa'
        : 'settings.screen.software-note';
      html += '<p class="screen-detail">' + esc(t(noteKey)) + '</p>';
    }
    if (entry.line === 'screen' && entry.canChooseScreen) html += chooseScreenButtonHTML();
    return html;
  }
  if (entry.line === 'screen' && entry.reason === 'notPermitted' && entry.canChooseScreen) {
    return '<p class="screen-detail">' +
      esc(t('settings.screen.reason.screen.notPermitted.wayland')) + '</p>' +
      chooseScreenButtonHTML();
  }
  const words = '<p class="screen-detail">' + esc(screenReasonText(current, entry.line, entry.reason)) + '</p>';
  if (entry.reason !== 'notPermitted') return words;
  return words + '<button class="btn btn-undo btn-compact" type="button" data-act="open-system-settings">' +
    esc(t('settings.screen.open-settings')) + '</button>';
}

function screenLineHTML(entry) {
  const state = screenLineState(entry);
  const look = SCREEN_STATES[state];
  return '<div class="screen-line"><div class="screen-line-head">' +
    '<span>' + esc(t('settings.screen.line.' + entry.line)) + '</span>' +
    statusLineHTML(look.mark, look.tone, t('settings.screen.state.' + state)) +
    '</div>' + screenLineDetail(entry) + '</div>';
}

function screenAppsHTML(s) {
  const desktop = { name: t('catalog.app.desktop.name'), found: true };
  return [desktop].concat(s.lookedFor)
    .map((app) => netInfoRow(app.name, t('settings.screen.app.' + (app.found ? 'found' : 'not-found'))))
    .join('');
}

function syncSelectOptionAvailability(sel, entries, selectedValue) {
  if (!sel || !sel.options || !Array.isArray(entries)) return;
  for (let i = 0; i < sel.options.length; i++) {
    const opt = sel.options[i];
    const match = entries.find((entry) => entry && entry.id === opt.value);
    if (!match) continue;
    opt.disabled = match.supported === false ||
      (match.available === false && selectedValue !== match.id);
  }
}

function screenPhysicalDisplayOptionsHTML(displays) {
  let html = '<option value="">' + esc(t('settings.screen.physical-monitor.primary')) + '</option>';
  if (!Array.isArray(displays)) return html;
  for (const d of displays) {
    if (!d || d.virtual === true || !d.id) continue;
    const parts = [d.friendlyName || d.label || d.id];
    if (d.width > 0 && d.height > 0) parts.push(screenSize(d));
    if (d.refreshHz > 0) parts.push(d.refreshHz + ' Hz');
    if (d.hdr10 === true) parts.push(t('settings.screen.hdr.hdr10'));
    if (d.primary === true) parts.push(t('settings.screen.physical-monitor.primary'));
    html += '<option value="' + esc(d.id) + '">' + esc(parts.join(' · ')) + '</option>';
  }
  return html;
}

function renderScreenSwitch(s) {
  const el = document.getElementById('settings-allowScreen');
  if (!el || el.getAttribute('aria-busy') === 'true') return;
  const allowed = s.supported && s.allowScreen;
  el.disabled = !s.supported;
  el.checked = allowed;
  writeScreenConfigSync({ allowScreen: allowed });
}

function renderScreenCheckButton() {
  const btn = document.getElementById('settings-btnScreenCheck');
  const current = getLastScreen();
  if (!btn || !current) return;
  btn.disabled = screenCheckRunning || !current.supported || current.reason === 'notResponding';
  patchText(btn, t(screenCheckRunning ? 'settings.screen.checking' : 'settings.screen.check'));
}

function renderScreenStrategies(s) {
  const container = document.getElementById('settings-screen-strategies');
  if (!container) return;
  const saved = readScreenConfigSync();
  const supported = s.supported !== false;
  container.classList.toggle('is-dimmed', !supported);

  const configured = s.displayStrategyConfigured || saved.screenDisplayStrategy || 'auto';
  const active = s.displayStrategyActive || '';

  const stratSel = document.getElementById('settings-screenDisplayStrategy');
  if (stratSel) {
    stratSel.disabled = !supported;
    if (stratSel.getAttribute('aria-busy') !== 'true') {
      stratSel.value = configured;
      writeScreenConfigSync({ screenDisplayStrategy: configured });
    }
    syncSelectOptionAvailability(stratSel, s.strategies, stratSel.value);
  }

  const activeLabel = screenDisplayStrategyLabel(active);
  const driverLabel = isVirtualDisplayStrategy(active) ? screenDriverLabel(s.virtualDisplayDriver) : '';
  const activeSummary = activeLabel
    ? t('settings.screen.display-strategy.active', [[activeLabel, driverLabel].filter(Boolean).join(' · ')])
    : '';
  setScreenRow('settings-screenDisplayStrategy-active', activeSummary);

  let stratNote = '';
  if (Array.isArray(s.strategies)) {
    const selectedEntry = s.strategies.find((entry) => entry && entry.id === configured);
    if (selectedEntry && selectedEntry.reason) {
      stratNote = screenStrategyReasonText(selectedEntry.reason);
    } else if (configured === 'auto') {
      const inDriver = s.strategies.find((entry) => entry && entry.id === 'virtual_driver_encode');
      if (inDriver && inDriver.supported === true && inDriver.available === false && inDriver.reason) {
        stratNote = screenStrategyReasonText(inDriver.reason);
      }
    }
  }
  setScreenRow('settings-screenDisplayStrategy-note', stratNote);

  const showPhysical = configured === 'physical_mirror' || active === 'physical_mirror';
  const physRow = document.getElementById('settings-screen-physical-row');
  if (physRow) physRow.hidden = !showPhysical;
  const physSel = document.getElementById('settings-screenPhysicalDisplayId');
  if (physSel) {
    physSel.disabled = !supported;
    setHTML(physSel, screenPhysicalDisplayOptionsHTML(s.displays));
    if (physSel.getAttribute('aria-busy') !== 'true') {
      const chosenId = typeof s.physicalDisplayId === 'string'
        ? s.physicalDisplayId
        : (saved.screenPhysicalDisplayId || '');
      physSel.value = chosenId;
      writeScreenConfigSync({ screenPhysicalDisplayId: chosenId });
    }
  }

  const showVirtual = isVirtualDisplayStrategy(configured) || isVirtualDisplayStrategy(active);
  const virtGroup = document.getElementById('settings-screen-virtual-options');
  if (virtGroup) virtGroup.hidden = !showVirtual;

  const matchEl = document.getElementById('settings-screenMatchClientMode');
  if (matchEl) {
    matchEl.disabled = !supported;
    if (matchEl.getAttribute('aria-busy') !== 'true') {
      const matchVal = typeof s.matchClientMode === 'boolean'
        ? s.matchClientMode
        : saved.screenMatchClientMode !== false;
      matchEl.checked = matchVal;
      writeScreenConfigSync({ screenMatchClientMode: matchVal });
    }
  }

  const multSel = document.getElementById('settings-screenRefreshMultiplier');
  if (multSel) {
    multSel.disabled = !supported;
    if (multSel.getAttribute('aria-busy') !== 'true') {
      const multVal = s.refreshMultiplier || saved.screenRefreshMultiplier || '2x';
      multSel.value = multVal;
      writeScreenConfigSync({ screenRefreshMultiplier: multVal });
    }
  }

  const blankControl = document.getElementById('settings-screen-blank-control');
  const blankMacNote = document.getElementById('settings-screen-blank-macos-note');
  const blankSupported = s.blankPhysicalSupported === true;
  const isMac = screenHostPlatform === 'macos' ||
    Boolean(s.virtualDisplayDriver && s.virtualDisplayDriver.id === 'cgvirtualdisplay');
  if (blankControl) blankControl.hidden = !blankSupported;
  if (blankMacNote) blankMacNote.hidden = blankSupported || s.blankPhysicalSupported !== false || !isMac;

  const blankEl = document.getElementById('settings-screenBlankPhysicalMonitors');
  if (blankEl) {
    blankEl.disabled = !supported || !blankSupported;
    if (blankEl.getAttribute('aria-busy') !== 'true') {
      const blankVal = s.blankPhysicalEnabled === true;
      blankEl.checked = blankVal;
      writeScreenConfigSync({ screenBlankPhysicalMonitors: blankVal });
    }
  }

  const restoreRow = document.getElementById('settings-screen-restore-row');
  if (restoreRow) {
    restoreRow.hidden = !(s.blankPhysicalEnabled === true ||
      s.physicalMonitorsBlanked === true ||
      s.blankConfirmPending === true);
  }

  const hdrSel = document.getElementById('settings-screenHdrMode');
  if (hdrSel) {
    hdrSel.disabled = !supported;
    if (hdrSel.getAttribute('aria-busy') !== 'true') {
      const hdrVal = s.hdrMode || saved.screenHdrMode || 'auto';
      hdrSel.value = hdrVal;
      writeScreenConfigSync({ screenHdrMode: hdrVal });
    }
    if (hdrSel.options && typeof s.hdr10Supported === 'boolean') {
      for (let i = 0; i < hdrSel.options.length; i++) {
        const opt = hdrSel.options[i];
        if (opt.value === 'hdr10') opt.disabled = !s.hdr10Supported && hdrSel.value !== 'hdr10';
      }
    }
  }
  const hdrStatus = typeof s.hdr10Supported === 'boolean'
    ? t(s.hdr10Supported ? 'settings.screen.hdr.ready' : 'settings.screen.hdr.unavailable')
    : '';
  setScreenRow('settings-screenHdrMode-status', hdrStatus);

  const soundSel = document.getElementById('settings-screenSoundStrategy');
  if (soundSel) {
    soundSel.disabled = s.soundSupported === false;
    if (soundSel.getAttribute('aria-busy') !== 'true') {
      const soundVal = s.soundStrategyConfigured || saved.screenSoundStrategy || 'auto';
      soundSel.value = soundVal;
      writeScreenConfigSync({ screenSoundStrategy: soundVal });
    }
    syncSelectOptionAvailability(soundSel, s.soundStrategies, soundSel.value);
  }

  const activeSoundLabel = screenSoundStrategyLabel(s.soundStrategyActive);
  let soundStatus = '';
  if (activeSoundLabel) {
    const period = (typeof s.soundPeriodMs === 'number' && s.soundPeriodMs > 0)
      ? screenNumber(s.soundPeriodMs, 1) + ' ms'
      : '';
    soundStatus = t('settings.screen.display-strategy.active', [[activeSoundLabel, period].filter(Boolean).join(' · ')]);
  }
  setScreenRow('settings-screenSoundStrategy-status', soundStatus);
  setScreenRow('settings-screenSoundStrategy-note',
               s.soundFallbackFromMuteGuard === true
                 ? t('settings.screen.sound-strategy.mute-guard-note')
                 : '');
}

export function renderScreenCard() {
  const s = getLastScreen();
  if (!s || getActiveViewId() !== 'view-settings') return;
  renderScreenSwitch(s);
  setText('settings-screen-hint',
          s.supported ? t('settings.screen.hint') : screenReasonText(s, 'screen', s.reason));
  renderScreenStrategies(s);
  setHTML(document.getElementById('settings-screen-apps'), screenAppsHTML(s));
  setHTML(document.getElementById('settings-screen-lines'), screenLines(s).map(screenLineHTML).join(''));
  renderScreenCheckButton();
}

export async function handleScreenLineClick(e) {
  const btn = e.target.closest('[data-act="open-system-settings"], [data-act="choose-screen"]');
  if (!btn) return;
  if (btn.dataset.act === 'choose-screen') {
    const res = await apiPostQuiet('/api/screen/choose-screen', {}, 70000);
    if (res.ok) updateScreen(res.data);
    else showToast(res.data.error, 'error');
    return;
  }
  const res = await apiPostQuiet('/api/screen/open-system-settings', {}, 5000);
  if (!res.ok) showToast(res.data.error, 'error');
}

function screenCheckHTML(check) {
  const current = getLastScreen();
  const line = check.failedStep === 'sound' ? 'sound' : 'screen';
  const outcome = check.ok
    ? statusLineHTML('dot', 'success', t('settings.screen.passed'))
    : statusLineHTML('cross', 'error', t('settings.screen.failed.' + check.failedStep)) +
      '<p class="screen-detail">' + esc(screenReasonText(current, line, check.reason)) + '</p>';
  return outcome + screenCheckFigures(check)
    .map((figure) => '<p class="screen-figures">' + esc(figure) + '</p>').join('');
}

export function setScreenCheckResult(html) {
  setHTML(document.getElementById('settings-screen-result'), html);
}

export async function checkScreen() {
  screenCheckRunning = true;
  setScreenCheckResult('');
  renderScreenCheckButton();
  const res = await apiPostQuiet('/api/screen/selftest', {}, SCREEN_CHECK_TIMEOUT_MS);
  screenCheckRunning = false;
  renderScreenCheckButton();
  if (getActiveViewId() !== 'view-settings') return;
  if (res.ok) setScreenCheckResult(screenCheckHTML(res.data));
  else showToast(res.data.error, 'error');
}

export function subscribeScreenSettingsCardOnce() {
  if (subscribed) return;
  subscribed = true;
  onScreenUpdated(() => renderScreenCard());
}

export function resetScreenSettingsViewForTest() {
  screenHostPlatform = '';
  screenCheckRunning = false;
  subscribed = false;
}
