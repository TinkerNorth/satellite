let _logTimer = null;
let _logSeq = 0;
let _logEntries = [];
let _logsListenersWired = false;
let _logsInitialRendered = false;

function filterLogEntries() {
  const showInfoEl = document.getElementById('log-show-info');
  const showWarnEl = document.getElementById('log-show-warn');
  const showErrorEl = document.getElementById('log-show-error');
  const searchEl = document.getElementById('log-search');
  const showInfo = showInfoEl ? showInfoEl.checked : true;
  const showWarn = showWarnEl ? showWarnEl.checked : true;
  const showError = showErrorEl ? showErrorEl.checked : true;
  const search = searchEl ? searchEl.value.toLowerCase() : '';

  return _logEntries.filter(e => {
    if (e.level === 'info' && !showInfo) return false;
    if (e.level === 'warn' && !showWarn) return false;
    if (e.level === 'error' && !showError) return false;
    if (search && !(e.message.toLowerCase().includes(search) ||
                     e.source.toLowerCase().includes(search))) return false;
    return true;
  });
}

function formatLogTime(ts) {
  return new Date(ts).toLocaleTimeString('en-US', {
    hour12: false,
    hour: '2-digit',
    minute: '2-digit',
    second: '2-digit',
  });
}

async function copyVisibleLogs() {
  const filtered = filterLogEntries();
  if (filtered.length === 0) {
    if (typeof showToast === 'function') showToast(t('diagnostics.logs.copy-empty'), 'warn');
    return;
  }
  const text = filtered.map(e => {
    const levelBadge = e.level === 'error' ? 'ERR' : e.level === 'warn' ? 'WRN' : 'INF';
    return formatLogTime(e.ts) + ' [' + levelBadge + '] ' + e.source + ' ' + e.message;
  }).join('\n');

  try {
    await navigator.clipboard.writeText(text);
    if (typeof showToast === 'function') {
      showToast(t('diagnostics.logs.copied', [filtered.length]), 'ok');
    }
  } catch (e) {
    if (typeof showToast === 'function') showToast(t('diagnostics.logs.copy-failed'), 'error');
  }
}

function wireLogsListenersOnce() {
  if (_logsListenersWired) return;
  _logsListenersWired = true;
  ['log-show-info', 'log-show-warn', 'log-show-error'].forEach(id => {
    const el = document.getElementById(id);
    if (el) el.addEventListener('change', renderLogs);
  });
  const searchEl = document.getElementById('log-search');
  if (searchEl) searchEl.addEventListener('input', renderLogs);
  const copyBtn = document.getElementById('log-btn-copy');
  if (copyBtn) copyBtn.addEventListener('click', copyVisibleLogs);
}

function initLogs() {
  wireLogsListenersOnce();
  _logSeq = 0;
  _logEntries = [];
  _logsInitialRendered = false;
  const entriesEl = document.getElementById('log-entries');
  if (entriesEl) {
    entriesEl.innerHTML = '<p class="hint">' + esc(t('logs.loading')) + '</p>';
  }

  fetchLogs();
  stopLogsPolling();
  _logTimer = setInterval(fetchLogs, 2000);

  fetchNetInfo('logs-netinfo');
}

function stopLogsPolling() {
  if (_logTimer) {
    clearInterval(_logTimer);
    _logTimer = null;
  }
}

async function fetchLogs() {
  try {
    const r = await fetch('/api/logs?since=' + _logSeq);
    if (!r.ok) return;
    const data = await r.json();

    const hasNew = !!(data.entries && data.entries.length > 0);
    if (hasNew) {
      for (const e of data.entries) {
        _logEntries.push(e);
      }
      if (_logEntries.length > 500) {
        _logEntries = _logEntries.slice(_logEntries.length - 500);
      }
    }
    _logSeq = data.seq;
    if (hasNew || !_logsInitialRendered) {
      _logsInitialRendered = true;
      renderLogs();
    }
  } catch (e) { /* ignore */ }
}

function renderLogs() {
  const container = document.getElementById('log-entries');
  if (!container) return;
  const autoScrollEl = document.getElementById('log-auto-scroll');
  const autoScroll = autoScrollEl ? autoScrollEl.checked : false;
  const filtered = filterLogEntries();

  if (filtered.length === 0) {
    container.innerHTML = '<p class="hint">' + esc(t('logs.empty.filtered')) + '</p>';
    return;
  }

  let html = '';
  for (const e of filtered) {
    const ts = formatLogTime(e.ts);
    const levelClass = e.level === 'error' ? 'log-error' : e.level === 'warn' ? 'log-warn' : 'log-info';
    const levelBadge = e.level === 'error' ? 'ERR' : e.level === 'warn' ? 'WRN' : 'INF';
    html += `<div class="log-line ${levelClass}">` +
            `<span class="log-ts">${ts}</span>` +
            `<span class="log-badge ${levelClass}">${levelBadge}</span>` +
            `<span class="log-source">${esc(e.source)}</span>` +
            `<span class="log-msg">${esc(e.message)}</span>` +
            `</div>`;
  }
  container.innerHTML = html;

  if (autoScroll) {
    const logContainer = document.getElementById('log-container');
    if (logContainer) logContainer.scrollTop = logContainer.scrollHeight;
  }
}

if (typeof registerView === 'function') {
  registerView('view-diagnostics', {
    enter: initLogs,
    leave: stopLogsPolling,
  });
}
