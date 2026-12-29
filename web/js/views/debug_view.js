// SPDX-License-Identifier: LGPL-3.0-or-later
// Debug view: signal pipeline, 60-sample bar chart, incremental metric groups, and backends.

import { apiGet } from '../client/http.js';
import { t } from '../client/i18n.js';
import { esc } from '../state/format.js';
import { backendCopy } from '../state/dashboard_model.js';
import {
  DEBUG_GROUPS,
  debugRates,
  backendStateFor,
  backendDisplayName,
  backendStatusChip,
} from '../state/debug_model.js';
import { patchText, patchClass, setHTML } from './dom.js';
import { registerView } from './router.js';

const DEBUG_POLL_MS = 500;
const DEBUG_BACKEND_POLL_MS = 10000;
const MAX_HISTORY = 60;

let debugTimer = null;
let debugBackendTimer = null;
let debugActive = false;
let prevSnap = null;
let prevTime = null;
const rxHistory = [];
const txHistory = [];
let debugRowsBuilt = false;
const debugRowNodes = new Map();
let debugChartDom = null;
let lastDebugBackends = null;
let visibilityWired = false;

function buildDebugRows() {
  const host = document.getElementById('debug-groups');
  if (!host) return;
  let html = '';
  for (const g of DEBUG_GROUPS) {
    html += '<section class="surface-card debug-group-card"><h2 class="section-title">' + esc(t(g.title)) + '</h2>' +
            '<div class="debug-kv-list">';
    for (const row of g.rows) {
      html += '<div class="debug-stat">' +
              '<span class="debug-stat-label">' + esc(t(row.k)) + '</span>' +
              '<span class="debug-stat-value" id="d-' + row.id + '">-</span>' +
              '</div>';
    }
    html += '</div></section>';
  }
  host.innerHTML = html;
  debugRowNodes.clear();
  for (const g of DEBUG_GROUPS) {
    for (const row of g.rows) {
      const el = document.getElementById('d-' + row.id);
      if (el) debugRowNodes.set(row.id, el);
    }
  }
  debugRowsBuilt = true;
}

function applyDebugRows(d, rates) {
  for (const g of DEBUG_GROUPS) {
    for (const row of g.rows) {
      const el = debugRowNodes.get(row.id) || document.getElementById('d-' + row.id);
      if (!el) continue;
      let out;
      try {
        out = row.v(d, rates);
      } catch (e) {
        out = '-';
      }
      if (out && typeof out === 'object') {
        patchText(el, String(out.text));
        patchClass(el, 'debug-stat-value' + (out.cls ? ' ' + out.cls : ''));
      } else {
        patchText(el, String(out));
        patchClass(el, 'debug-stat-value');
      }
    }
  }
}

function renderPipeline(d, rates) {
  const setVal = (id, text) => patchText(document.getElementById(id), text);
  setVal('d-rx-pps', rates.rxPps + ' pps');
  setVal('d-tx-pps', rates.txPps + ' pps');
  setVal('d-submit-pps', rates.submitPps + ' pps');
  setVal('d-event-pps', rates.eventPps + ' pps');
  setVal('d-client-ip',
         (d.senderIP && d.senderIP !== 'none') ? d.senderIP : t('debug.sender.none'));
  setVal('d-status', d.listening ? t('debug.status.active') : t('debug.status.stopped'));

  const beLabel = document.getElementById('pipe-backend-label');
  const beIcon = document.getElementById('pipe-backend-icon');
  const copy = d.backend ? backendCopy(d.backend.id) : null;
  if (beLabel && copy && copy.pipelineLabel) patchText(beLabel, copy.pipelineLabel);
  if (beIcon && copy && copy.icon && beIcon.getAttribute('src') !== copy.icon) {
    beIcon.src = copy.icon;
  }

  const beState = backendStateFor(d);
  setVal('d-backend-state',
         beState === 'error' ? t('debug.status.unavailable')
                             : (beState === 'active' ? t('debug.status.active')
                                                     : t('debug.status.idle')));

  const cls = (id, name) => patchClass(document.getElementById(id), name);
  const flowing = d.listening && rates.rxPps > 0;
  const stage = d.listening ? (flowing ? ' pipe-active' : ' pipe-idle') : '';
  cls('pipe-client', 'pipe-stage' + stage);
  cls('pipe-satellite', 'pipe-stage' + stage);
  cls('pipe-backend', 'pipe-stage ' +
      (beState === 'error' ? 'pipe-error' : (beState === 'active' ? 'pipe-active' : 'pipe-idle')));
  cls('d-rx-arrow', 'pipe-dir' + (rates.rxPps > 0 ? ' pipe-flow' : ''));
  cls('d-tx-arrow', 'pipe-dir pipe-dir-rev' + (rates.txPps > 0 ? ' pipe-flow' : ''));
  cls('d-submit-arrow', 'pipe-dir' + (rates.submitPps > 0 ? ' pipe-flow' : ''));
  cls('d-event-arrow', 'pipe-dir pipe-dir-rev' + (rates.eventPps > 0 ? ' pipe-flow' : ''));
}

function renderDebugBackends() {
  const host = document.getElementById('debug-backends');
  if (!host) return;
  const list = lastDebugBackends;
  if (!Array.isArray(list) || list.length === 0) {
    setHTML(host, '<p class="hint">' + esc(t('debug.backends.none')) + '</p>');
    return;
  }
  let html = '';
  for (const b of list) {
    if (!b) continue;
    const copy = backendCopy(b.id);
    const icon = (copy && copy.icon) ? copy.icon : 'img/icons/gamepad_virtual.svg';
    const chip = backendStatusChip(b);
    const tags = [b.kernelMode ? t('debug.backends.kernel') : t('debug.backends.user')];
    if (b.audio) tags.push(t('debug.backends.audio'));
    if (b.lifecycle && b.lifecycle !== 'supported') tags.push(b.lifecycle);
    const meta = [b.vendor, tags.join(' · ')].filter(Boolean).join(' · ');
    const bundled = (b.bundledVersion && b.bundledVersion !== b.driverVersion)
      ? '<span class="debug-backend-bundled">' +
        esc(t('debug.backends.bundled', [b.bundledVersion])) + '</span>'
      : '';
    html += '<div class="debug-backend">' +
            '<img class="debug-backend-icon" src="' + esc(icon) + '" alt="">' +
            '<div class="debug-backend-body">' +
            '<span class="debug-backend-name">' + esc(backendDisplayName(b)) + '</span>' +
            '<span class="debug-backend-meta">' + esc(meta) + '</span>' +
            '</div>' +
            '<div class="debug-backend-right">' +
            '<span class="debug-stat-value ' + chip.cls + '">' + esc(chip.text) + '</span>' +
            '<span class="debug-backend-version">' + esc(b.driverVersion || '-') + bundled +
            '</span>' +
            '</div></div>';
  }
  setHTML(host, html);
}

function ensureChartDom(chart) {
  if (debugChartDom && debugChartDom.host === chart) return debugChartDom;
  chart.textContent = '';

  const scale = document.createElement('div');
  scale.className = 'chart-scale';
  const scaleRx = document.createElement('span');
  scaleRx.className = 'chart-scale-rx';
  const scaleTx = document.createElement('span');
  scaleTx.className = 'chart-scale-tx';
  scale.appendChild(scaleRx);
  scale.appendChild(scaleTx);

  const colsWrap = document.createElement('div');
  colsWrap.className = 'chart-cols';

  chart.appendChild(scale);
  chart.appendChild(colsWrap);

  debugChartDom = { host: chart, scaleRx, scaleTx, colsWrap, cols: [] };
  return debugChartDom;
}

function appendChartColumn(dom) {
  const col = document.createElement('div');
  col.className = 'chart-col';
  const up = document.createElement('div');
  up.className = 'chart-half-up';
  const rxEl = document.createElement('div');
  rxEl.className = 'chart-seg chart-seg-rx';
  up.appendChild(rxEl);

  const down = document.createElement('div');
  down.className = 'chart-half-down';
  const txEl = document.createElement('div');
  txEl.className = 'chart-seg chart-seg-tx';
  down.appendChild(txEl);

  col.appendChild(up);
  col.appendChild(down);
  dom.colsWrap.appendChild(col);
  const entry = { rxEl, txEl, rxH: -1, txH: -1, rxTitle: '', txTitle: '' };
  dom.cols.push(entry);
  return entry;
}

export function renderChart() {
  const chart = document.getElementById('d-chart');
  if (!chart || rxHistory.length === 0) return;
  const rxMax = Math.max(...rxHistory, 1);
  const txMax = Math.max(...txHistory, 1);
  const dom = ensureChartDom(chart);

  patchText(dom.scaleRx, t('debug.chart.in') + ' ' + rxMax + ' pps');
  patchText(dom.scaleTx, t('debug.chart.out') + ' ' + txMax + ' pps');

  const half = 34;
  while (dom.cols.length < rxHistory.length) appendChartColumn(dom);
  for (let i = 0; i < rxHistory.length; i++) {
    const col = dom.cols[i];
    const rh = Math.max(1, Math.round((rxHistory[i] / rxMax) * half));
    const th = Math.max(1, Math.round((txHistory[i] / txMax) * half));
    const rxTitle = rxHistory[i] + ' pps';
    const txTitle = txHistory[i] + ' pps';
    if (col.rxH !== rh) {
      col.rxH = rh;
      col.rxEl.style.height = rh + 'px';
    }
    if (col.rxTitle !== rxTitle) {
      col.rxTitle = rxTitle;
      col.rxEl.title = rxTitle;
    }
    if (col.txH !== th) {
      col.txH = th;
      col.txEl.style.height = th + 'px';
    }
    if (col.txTitle !== txTitle) {
      col.txTitle = txTitle;
      col.txEl.title = txTitle;
    }
  }
}

export async function pollDebug() {
  if (!debugActive || document.hidden) return;
  const res = await apiGet('/api/debug');
  if (!res.ok || !debugActive) return;
  const d = res.data;
  const now = typeof performance !== 'undefined' ? performance.now() : Date.now();
  const locPort = (typeof location !== 'undefined' && Number(location.port)) || null;
  const rates = debugRates(prevSnap, prevTime, d, now, locPort);
  prevSnap = d;
  prevTime = now;

  renderPipeline(d, rates);
  applyDebugRows(d, rates);

  rxHistory.push(rates.rxPps);
  txHistory.push(rates.txPps);
  if (rxHistory.length > MAX_HISTORY) rxHistory.shift();
  if (txHistory.length > MAX_HISTORY) txHistory.shift();
  renderChart();
}

export async function pollDebugBackends() {
  if (!debugActive || document.hidden) return;
  const res = await apiGet('/api/backend/status');
  if (!res.ok || !debugActive) return;
  const d = res.data;
  lastDebugBackends = Array.isArray(d.backends) ? d.backends : (d.id ? [d] : []);
  renderDebugBackends();
}

export function stopDebugPolling() {
  if (debugTimer) { clearInterval(debugTimer); debugTimer = null; }
  if (debugBackendTimer) { clearInterval(debugBackendTimer); debugBackendTimer = null; }
}

function startDebugPolling() {
  stopDebugPolling();
  if (!debugActive || document.hidden) return;
  pollDebug();
  pollDebugBackends();
  debugTimer = setInterval(pollDebug, DEBUG_POLL_MS);
  debugBackendTimer = setInterval(pollDebugBackends, DEBUG_BACKEND_POLL_MS);
}

function onDebugVisibilityChange() {
  if (document.hidden) {
    stopDebugPolling();
  } else if (debugActive) {
    startDebugPolling();
  }
}

export function initDebug() {
  if (!visibilityWired && typeof document !== 'undefined') {
    visibilityWired = true;
    document.addEventListener('visibilitychange', onDebugVisibilityChange);
  }
  debugActive = true;
  prevSnap = null;
  prevTime = null;
  rxHistory.length = 0;
  txHistory.length = 0;
  debugChartDom = null;
  const chart = document.getElementById('d-chart');
  if (chart) chart.textContent = '';
  if (!debugRowsBuilt) buildDebugRows();
  if (!document.hidden) startDebugPolling();
}

export function leaveDebug() {
  debugActive = false;
  stopDebugPolling();
}

export function registerDebugView() {
  registerView('view-debug', {
    enter: initDebug,
    leave: leaveDebug,
  });
}

export function resetDebugViewForTest() {
  leaveDebug();
  prevSnap = null;
  prevTime = null;
  rxHistory.length = 0;
  txHistory.length = 0;
  debugRowsBuilt = false;
  debugRowNodes.clear();
  debugChartDom = null;
  lastDebugBackends = null;
  visibilityWired = false;
}
