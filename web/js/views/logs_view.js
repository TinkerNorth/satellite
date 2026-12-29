// SPDX-License-Identifier: LGPL-3.0-or-later
// Diagnostics live log viewer with incremental DOM append and visibility/leave pause.

import { apiGet } from '../client/http.js';
import { t } from '../client/i18n.js';
import { esc } from '../state/format.js';
import { showToast, copyTextWithFeedback } from './dom.js';
import { registerView } from './router.js';
import { fetchNetInfo } from './netinfo_view.js';

let _logTimer = null;
let _logSearchTimer = null;
let _logsActive = false;
let _logSeq = 0;
let _logNextDomId = 1;
let _logEntries = [];
let _logsListenersWired = false;
let _logsInitialRendered = false;
let _logsShowingEmpty = false;

const MAX_LOG_ENTRIES = 500;
const LOG_SEARCH_DEBOUNCE_MS = 150;
const LOG_TIME_FMT = new Intl.DateTimeFormat('en-US', {
  hour12: false,
  hour: '2-digit',
  minute: '2-digit',
  second: '2-digit',
});

function currentLogFilter() {
  const showInfoEl = document.getElementById('log-show-info');
  const showWarnEl = document.getElementById('log-show-warn');
  const showErrorEl = document.getElementById('log-show-error');
  const searchEl = document.getElementById('log-search');
  return {
    showInfo: showInfoEl ? showInfoEl.checked : true,
    showWarn: showWarnEl ? showWarnEl.checked : true,
    showError: showErrorEl ? showErrorEl.checked : true,
    search: searchEl ? searchEl.value.toLowerCase() : '',
  };
}

function matchesLogFilter(e, f) {
  if (e.level === 'info' && !f.showInfo) return false;
  if (e.level === 'warn' && !f.showWarn) return false;
  if (e.level === 'error' && !f.showError) return false;
  if (f.search && !(e.message.toLowerCase().includes(f.search) ||
                    e.source.toLowerCase().includes(f.search))) return false;
  return true;
}

function filterLogEntries() {
  const f = currentLogFilter();
  return _logEntries.filter((e) => matchesLogFilter(e, f));
}

function formatLogTime(ts) {
  return LOG_TIME_FMT.format(new Date(ts));
}

function buildLogRowElement(e) {
  const levelClass = e.level === 'error' ? 'log-error' : e.level === 'warn' ? 'log-warn' : 'log-info';
  const levelBadge = e.level === 'error' ? 'ERR' : e.level === 'warn' ? 'WRN' : 'INF';

  const row = document.createElement('div');
  row.className = 'log-line ' + levelClass;
  row._domId = e._domId || 0;

  const tsEl = document.createElement('span');
  tsEl.className = 'log-ts';
  tsEl.textContent = formatLogTime(e.ts);

  const badgeEl = document.createElement('span');
  badgeEl.className = 'log-badge ' + levelClass;
  badgeEl.textContent = levelBadge;

  const srcEl = document.createElement('span');
  srcEl.className = 'log-source';
  srcEl.textContent = e.source || '';

  const msgEl = document.createElement('span');
  msgEl.className = 'log-msg';
  msgEl.textContent = e.message || '';

  row.appendChild(tsEl);
  row.appendChild(badgeEl);
  row.appendChild(srcEl);
  row.appendChild(msgEl);
  return row;
}

function scrollLogsIfEnabled() {
  const autoScrollEl = document.getElementById('log-auto-scroll');
  if (!autoScrollEl || !autoScrollEl.checked) return;
  const logContainer = document.getElementById('log-container');
  if (logContainer) logContainer.scrollTop = logContainer.scrollHeight;
}

async function copyVisibleLogs() {
  const filtered = filterLogEntries();
  if (filtered.length === 0) {
    showToast(t('diagnostics.logs.copy-empty'), 'warn');
    return;
  }
  const text = filtered.map((e) => {
    const levelBadge = e.level === 'error' ? 'ERR' : e.level === 'warn' ? 'WRN' : 'INF';
    return formatLogTime(e.ts) + ' [' + levelBadge + '] ' + e.source + ' ' + e.message;
  }).join('\n');
  await copyTextWithFeedback(text, t('diagnostics.logs.copied', [filtered.length]));
}

function scheduleSearchRender() {
  if (_logSearchTimer) clearTimeout(_logSearchTimer);
  _logSearchTimer = setTimeout(() => {
    _logSearchTimer = null;
    renderLogs();
  }, LOG_SEARCH_DEBOUNCE_MS);
}

export function stopLogsPolling() {
  if (_logTimer) {
    clearInterval(_logTimer);
    _logTimer = null;
  }
}

function startLogsPolling() {
  stopLogsPolling();
  if (!_logsActive || document.hidden) return;
  fetchLogs();
  _logTimer = setInterval(fetchLogs, 2000);
}

function onLogsVisibilityChange() {
  if (document.hidden) {
    stopLogsPolling();
  } else if (_logsActive) {
    startLogsPolling();
  }
}

function wireLogsListenersOnce() {
  if (_logsListenersWired) return;
  _logsListenersWired = true;
  ['log-show-info', 'log-show-warn', 'log-show-error'].forEach((id) => {
    const el = document.getElementById(id);
    if (el) el.addEventListener('change', renderLogs);
  });
  const searchEl = document.getElementById('log-search');
  if (searchEl) searchEl.addEventListener('input', scheduleSearchRender);
  const copyBtn = document.getElementById('log-btn-copy');
  if (copyBtn) copyBtn.addEventListener('click', copyVisibleLogs);
  document.addEventListener('visibilitychange', onLogsVisibilityChange);
}

function appendLogRows(newEntries, minRetainedDomId) {
  const container = document.getElementById('log-entries');
  if (!container) return;

  let evicted = false;
  if (!_logsShowingEmpty && minRetainedDomId > 0) {
    while (container.firstElementChild &&
           (container.firstElementChild._domId || 0) < minRetainedDomId) {
      container.removeChild(container.firstElementChild);
      evicted = true;
    }
  }

  const f = currentLogFilter();
  const frag = document.createDocumentFragment();
  let added = 0;
  for (const e of newEntries) {
    if (!matchesLogFilter(e, f)) continue;
    frag.appendChild(buildLogRowElement(e));
    added++;
  }
  if (added === 0) {
    if (evicted && container.childElementCount === 0) {
      container.innerHTML = '<p class="hint">' + esc(t('logs.empty.filtered')) + '</p>';
      _logsShowingEmpty = true;
    }
    return;
  }

  if (_logsShowingEmpty) {
    container.textContent = '';
    _logsShowingEmpty = false;
  }
  container.appendChild(frag);
  while (container.childElementCount > MAX_LOG_ENTRIES) {
    container.removeChild(container.firstElementChild);
  }
  scrollLogsIfEnabled();
}

export async function fetchLogs() {
  if (!_logsActive || document.hidden) return;
  const r = await apiGet('/api/logs?since=' + _logSeq);
  if (!r.ok || !_logsActive || !r.data) return;
  const data = r.data;

  const incoming = Array.isArray(data.entries) ? data.entries : [];
  const hasNew = incoming.length > 0;
  if (hasNew) {
    for (const e of incoming) {
      e._domId = _logNextDomId++;
      _logEntries.push(e);
    }
    if (_logEntries.length > MAX_LOG_ENTRIES) {
      _logEntries = _logEntries.slice(_logEntries.length - MAX_LOG_ENTRIES);
    }
  }
  _logSeq = data.seq;
  if (!_logsInitialRendered) {
    _logsInitialRendered = true;
    renderLogs();
  } else if (hasNew) {
    const minRetained = _logEntries.length > 0 ? _logEntries[0]._domId : 0;
    appendLogRows(incoming, minRetained);
  }
}

export function renderLogs() {
  const container = document.getElementById('log-entries');
  if (!container) return;
  const filtered = filterLogEntries();

  if (filtered.length === 0) {
    container.innerHTML = '<p class="hint">' + esc(t('logs.empty.filtered')) + '</p>';
    _logsShowingEmpty = true;
    return;
  }

  const frag = document.createDocumentFragment();
  for (const e of filtered) {
    frag.appendChild(buildLogRowElement(e));
  }
  container.textContent = '';
  container.appendChild(frag);
  _logsShowingEmpty = false;
  scrollLogsIfEnabled();
}

export function initLogs() {
  wireLogsListenersOnce();
  _logsActive = true;
  _logSeq = 0;
  _logNextDomId = 1;
  _logEntries = [];
  _logsInitialRendered = false;
  _logsShowingEmpty = false;
  const entriesEl = document.getElementById('log-entries');
  if (entriesEl) {
    entriesEl.innerHTML = '<p class="hint">' + esc(t('logs.loading')) + '</p>';
  }
  if (!document.hidden) startLogsPolling();
  fetchNetInfo('logs-netinfo');
}

export function leaveLogs() {
  _logsActive = false;
  stopLogsPolling();
  if (_logSearchTimer) {
    clearTimeout(_logSearchTimer);
    _logSearchTimer = null;
  }
}

export function registerLogsView() {
  registerView('view-diagnostics', {
    enter: initLogs,
    leave: leaveLogs,
  });
}

export function resetLogsViewForTest() {
  leaveLogs();
  _logSeq = 0;
  _logNextDomId = 1;
  _logEntries = [];
  _logsListenersWired = false;
  _logsInitialRendered = false;
  _logsShowingEmpty = false;
}
