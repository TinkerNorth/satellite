// SPDX-License-Identifier: LGPL-3.0-or-later
// Virtual controllers list, 16-slot meter, live Hz/last-output patching, test & unplug.

import { apiPostQuiet, apiDelete } from '../client/http.js';
import { t } from '../client/i18n.js';
import { esc } from '../state/format.js';
import {
  TEST_LANES,
  deviceLinkStateLabel,
  controllerStateLabel,
  controllerNoteLabel,
  controllerDotClass,
  laneLabel,
  lastGameOutputText,
  controllerInputText,
  motionCopy,
  motionStateId,
  batteryChip,
  touchpadChip,
  lightbarChip,
  apiErrorText,
} from '../state/dashboard_model.js';
import {
  patchText,
  setHTML,
  setButtonLoading,
  showDashError,
  hideDashError,
  updateShellStatus,
  setActiveConnectionCount,
  isDashboardViewActive,
} from './dom.js';

const TEST_RESULT_MS = 6000;

const testResults = new Map();
let lastConnections = null;
let listenersWired = false;

function testKey(connId, idx) {
  return connId + ':' + idx;
}

function controllerNotes(ctrl) {
  return (ctrl.disabledInWindows || [])
    .map(controllerNoteLabel)
    .filter(Boolean)
    .map((text) => ` · <span class="ctrl-state state-disabled">${esc(text)}</span>`)
    .join('');
}

function testChipsHtml(connId, idx) {
  const r = testResults.get(testKey(connId, idx));
  if (!r || Date.now() > r.until) return '';
  const sent = r.sent.map((l) => `<span class="ctrl-test-chip test-sent" title="${esc(t('controllers.test.sent'))}">${esc(laneLabel(l))}</span>`);
  const skipped = r.skipped.map((l) => `<span class="ctrl-test-chip test-skipped" title="${esc(t('controllers.test.skipped'))}">${esc(laneLabel(l))}</span>`);
  const error = r.error ? `<span class="ctrl-test-chip test-skipped">${esc(r.error)}</span>` : '';
  return `<div class="ctrl-test-result">${sent.join('')}${skipped.join('')}${error}</div>`;
}

export function getLastConnections() {
  return lastConnections;
}

export function updateSlotMeter(usedSlots, maxSlots) {
  const cap = maxSlots || 16;
  const used = Math.max(0, Math.min(cap, usedSlots || 0));
  updateShellStatus({ usedSlots: used, maxSlots: cap });
  if (!isDashboardViewActive()) return;
  const label = used + ' / ' + cap;
  const countEl = document.getElementById('controller-count');
  patchText(countEl, label);
  const meterEl = document.getElementById('controller-slot-meter');
  const fillEl = document.getElementById('controller-slot-meter-fill');
  if (meterEl) {
    const usedStr = String(used);
    const capStr = String(cap);
    if (meterEl.getAttribute('aria-valuenow') !== usedStr) meterEl.setAttribute('aria-valuenow', usedStr);
    if (meterEl.getAttribute('aria-valuemax') !== capStr) meterEl.setAttribute('aria-valuemax', capStr);
    if (meterEl.getAttribute('aria-valuetext') !== label) meterEl.setAttribute('aria-valuetext', label);
  }
  if (fillEl) {
    const width = (cap > 0 ? (used / cap) * 100 : 0) + '%';
    if (fillEl.style.width !== width) fillEl.style.width = width;
  }
}

export function updateConnections(d) {
  lastConnections = d;
  setActiveConnectionCount((d && Array.isArray(d.connections)) ? d.connections.length : 0);
  if (!d.connections || d.connections.length === 0) {
    updateSlotMeter(0, (d && d.maxControllers) || 16);
    if (!isDashboardViewActive()) return;
    const ctrlEl = document.getElementById('controller-list');
    if (ctrlEl) setHTML(ctrlEl, '<p class="hint">' + esc(t('controllers.empty')) + '</p>');
    return;
  }

  updateSlotMeter(d.totalControllers || 0, d.maxControllers || 16);
  if (!isDashboardViewActive()) return;

  const ctrlEl = document.getElementById('controller-list');
  if (!ctrlEl) return;

  const allCtrls = [];
  d.connections.forEach((c) => {
    c.controllers.forEach((ctrl) => {
      allCtrls.push({
        ...ctrl,
        deviceName: c.deviceName,
        connectionId: c.connectionId,
        connState: c.state || 'active',
      });
    });
  });
  if (allCtrls.length === 0) {
    setHTML(ctrlEl, '<p class="hint">' + esc(t('controllers.empty')) + '</p>');
    return;
  }

  // Relative timestamps ("5s ago") and live Hz are patched in place after setHTML
  // so ticking clocks never invalidate the memoized HTML and rebuild the list.
  setHTML(ctrlEl, allCtrls.map((ctrl) => {
    const ok = ctrl.pluggedIn;
    const ctrlLabel = ctrl.controllerTypeLabel || 'Xbox';
    const ctrlArt = ctrl.catalogSlug || 'xbox360';
    const m = motionCopy(motionStateId(ctrl));
    const bat = batteryChip(ctrl);
    const tp = touchpadChip(ctrl);
    const lb = lightbarChip(ctrl);
    const stateKey = ctrl.state || (ok ? 'live' : 'failed');
    const stateText = controllerStateLabel(stateKey);
    const ctrlHeading = t('controllers.controller-num', [ctrl.controllerIndex]);
    const serialLabel = t('controllers.serial');
    const backendChip = ctrl.backend
      ? ` <span class="meta-chip meta-chip-primary" title="${esc(t('controllers.backend.tip', [ctrl.backend]))}">${esc(ctrl.backend)}</span>`
      : '';
    const staleTag = ctrl.connState === 'notResponding'
      ? ` <span class="device-state state-notResponding">${esc(deviceLinkStateLabel('notResponding'))}</span>`
      : '';
    return `
    <div class="ctrl-item">
      <div class="ctrl-row">
        <img class="ctrl-type-icon" src="img/icons/ctrl-${esc(ctrlArt)}.svg" alt="${esc(ctrlLabel)}" title="${esc(ctrlLabel)}">
        <div class="ctrl-info">
          <span class="ctrl-name"><span class="ctrl-dot ${controllerDotClass(ok, stateKey)}"></span>${esc(ctrlHeading)} · ${esc(ctrlLabel)}${backendChip}${staleTag}</span>
          <span class="ctrl-meta">${esc(ctrl.deviceName)} · ${esc(serialLabel)} ${ctrl.serialNo} · <span class="ctrl-state state-${esc(stateKey)}">${esc(stateText)}</span>${controllerNotes(ctrl)}</span>
          <span class="ctrl-meta ctrl-input-rate"></span>
          <span class="ctrl-meta ctrl-last-output"></span>
          <div class="ctrl-test-row">
            <button class="btn btn-save btn-test" type="button" data-act="test-controller" data-conn-id="${esc(ctrl.connectionId)}" data-idx="${ctrl.controllerIndex}" title="${esc(t('controllers.test.hint'))}">${esc(t('controllers.test'))}</button>
            <button class="btn btn-undo btn-compact" type="button" data-act="unplug-controller" data-conn-id="${esc(ctrl.connectionId)}" data-idx="${ctrl.controllerIndex}">${esc(t('controllers.unplug'))}</button>
            ${testChipsHtml(ctrl.connectionId, ctrl.controllerIndex)}
          </div>
        </div>
      </div>
      <div class="ctrl-chips">
        <span class="ctrl-battery ${bat.cls}" title="${esc(bat.title)}"><img class="ctrl-battery-icon" src="img/icons/${esc(bat.icon)}" alt="">${esc(bat.text)}</span>
        <span class="ctrl-motion ${m.cls}" title="${esc(m.title)}">${esc(m.text)}</span>
        <span class="ctrl-touchpad ${tp.cls}" title="${esc(tp.title)}">${esc(tp.text)}</span>
        <span class="ctrl-lightbar ${lb.cls}" title="${esc(lb.title)}">${lb.swatch ? `<span class="lightbar-swatch" data-swatch="${esc(lb.swatch)}"></span>` : ''}${esc(lb.text)}</span>
      </div>
    </div>`;
  }).join(''));

  const swatchNodes = ctrlEl.querySelectorAll('.lightbar-swatch[data-swatch]');
  for (let i = 0; i < swatchNodes.length; i++) {
    const color = swatchNodes[i].getAttribute('data-swatch') || '';
    if (/^#[0-9a-f]{6}$/i.test(color) && swatchNodes[i].style.backgroundColor !== color) {
      swatchNodes[i].style.backgroundColor = color;
    }
  }

  const rateNodes = ctrlEl.querySelectorAll('.ctrl-input-rate');
  for (let i = 0; i < allCtrls.length && i < rateNodes.length; i++) {
    patchText(rateNodes[i], controllerInputText(allCtrls[i]));
  }
  const outputNodes = ctrlEl.querySelectorAll('.ctrl-last-output');
  for (let i = 0; i < allCtrls.length && i < outputNodes.length; i++) {
    patchText(outputNodes[i], lastGameOutputText(allCtrls[i]));
  }
}

async function testController(connId, idx, btn) {
  const restore = setButtonLoading(btn);
  const lanes = TEST_LANES.map((l) => l.lane);
  const res = await apiPostQuiet('/api/connections/' + encodeURIComponent(connId) +
                                 '/controllers/' + idx + '/test', { lanes }, 5000);
  restore();
  const entry = { sent: [], skipped: [], error: '', until: Date.now() + TEST_RESULT_MS };
  if (res.ok) {
    entry.sent = res.data.sent || [];
    entry.skipped = res.data.skipped || [];
  } else {
    entry.error = apiErrorText(res, t('controllers.test.failed'));
  }
  testResults.set(testKey(connId, idx), entry);
  if (lastConnections) updateConnections(lastConnections);
  setTimeout(() => { if (lastConnections) updateConnections(lastConnections); }, TEST_RESULT_MS + 100);
}

async function unplugController(connId, idx, btn) {
  const restore = setButtonLoading(btn);
  const res = await apiDelete('/api/connections/' + encodeURIComponent(connId) +
                              '/controllers/' + idx);
  restore();
  if (!res.ok) {
    showDashError(apiErrorText(res, t('controllers.unplug.failed')));
    return;
  }
  hideDashError();
}

function handleControllerListClick(e) {
  const unplugBtn = e.target.closest('[data-act="unplug-controller"]');
  if (unplugBtn) {
    unplugController(unplugBtn.getAttribute('data-conn-id') || '',
                     parseInt(unplugBtn.getAttribute('data-idx') || '0', 10), unplugBtn);
    return;
  }
  const btn = e.target.closest('[data-act="test-controller"]');
  if (!btn) return;
  testController(btn.getAttribute('data-conn-id') || '',
                 parseInt(btn.getAttribute('data-idx') || '0', 10), btn);
}

export function wireControllersListenersOnce() {
  if (listenersWired) return;
  listenersWired = true;
  const ctrlList = document.getElementById('controller-list');
  if (ctrlList) {
    ctrlList.addEventListener('click', handleControllerListClick);
    ctrlList.addEventListener('error', (e) => {
      const img = e.target;
      if (img && img.tagName === 'IMG' && img.classList.contains('ctrl-type-icon') &&
          !img.dataset.fallbackApplied) {
        img.dataset.fallbackApplied = '1';
        img.src = 'img/icons/gamepad_outline.svg';
      }
    }, true);
  }
}

export function resetControllersViewForTest() {
  testResults.clear();
  lastConnections = null;
  listenersWired = false;
}
