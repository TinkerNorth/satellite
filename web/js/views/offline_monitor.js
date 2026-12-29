// SPDX-License-Identifier: LGPL-3.0-or-later
// Offline watchdog, restart copy rendering, and automatic reconnect/reload.

import { apiRequest } from '../client/http.js';
import { stopSSE } from '../client/sse.js';
import { t } from '../client/i18n.js';
import { setText } from './dom.js';
import { closeAllModals } from './modal.js';
import { showView, route, getCurrentNavIdx } from './router.js';

const OFFLINE_POLL_MS = 3000;

let offlinePollingTimer = null;
let isOffline = false;
let locationBeforeOffline = null;
let offlineSince = 0;
let restartHooks = {
  isRestartPending: () => false,
  getRestartCopy: null,
  reloadIfRestarted: async () => false,
};

export function configureOfflineRestartHooks(next) {
  restartHooks = Object.assign(restartHooks, next || {});
}

export function isOfflineMode() {
  return isOffline;
}

function ordinaryOfflineCopy() {
  return { title: t('offline.title'), message: t('offline.message'), hint: t('offline.hint') };
}

function offlineCopy() {
  const restarting = typeof restartHooks.isRestartPending === 'function' &&
    restartHooks.isRestartPending();
  if (restarting && typeof restartHooks.getRestartCopy === 'function') {
    return restartHooks.getRestartCopy(Date.now() - offlineSince);
  }
  return ordinaryOfflineCopy();
}

function renderOfflineCopy() {
  const copy = offlineCopy();
  setText('offline-title', copy.title);
  setText('offline-message', copy.message);
  setText('offline-hint', copy.hint);
}

export function stopOfflinePolling() {
  if (offlinePollingTimer) {
    clearInterval(offlinePollingTimer);
    offlinePollingTimer = null;
  }
}

async function reconnectAfterOffline() {
  stopOfflinePolling();
  isOffline = false;
  const restoreLocation = locationBeforeOffline || '/dashboard';
  locationBeforeOffline = null;
  history.replaceState({ navIdx: getCurrentNavIdx() }, '', restoreLocation);
  const reloading = typeof restartHooks.reloadIfRestarted === 'function' &&
    await restartHooks.reloadIfRestarted();
  if (!reloading) route();
}

async function pollWhileOffline() {
  renderOfflineCopy();
  const res = await apiRequest('/api/status', { timeoutMs: OFFLINE_POLL_MS });
  if (res.ok && isOffline) await reconnectAfterOffline();
}

export function startOfflinePolling() {
  stopOfflinePolling();
  offlinePollingTimer = setInterval(pollWhileOffline, OFFLINE_POLL_MS);
}

export function showOffline() {
  if (isOffline) return;
  isOffline = true;
  closeAllModals(true);
  stopSSE();
  locationBeforeOffline = location.pathname + (location.search || '') + (location.hash || '');
  offlineSince = Date.now();
  renderOfflineCopy();
  showView('view-offline');
  startOfflinePolling();
}

export function resetOfflineMonitorForTest() {
  stopOfflinePolling();
  isOffline = false;
  locationBeforeOffline = null;
  offlineSince = 0;
  restartHooks = {
    isRestartPending: () => false,
    getRestartCopy: null,
    reloadIfRestarted: async () => false,
  };
}
