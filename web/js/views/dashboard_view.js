// SPDX-License-Identifier: LGPL-3.0-or-later
// Thin Dashboard orchestrator subscribing to SSE events and coordinating sub-views.

import { apiGet } from '../client/http.js';
import { onSseEvent, ensureSSE } from '../client/sse.js';
import { t } from '../client/i18n.js';
import { esc } from '../state/format.js';
import {
  patchText,
  patchHidden,
  copyTextWithFeedback,
  hideDashError,
  updateShellStatus,
  isDashboardViewActive,
  setDashboardViewActive,
} from './dom.js';
import { barSVG } from './loaders.js';
import { registerView } from './router.js';
import { showOffline } from './offline_monitor.js';
import { getNetInfo } from './netinfo_view.js';
import { renderFileNotices } from './file_notices_view.js';
import {
  checkBackendStatus,
  updateBackendPanel,
  renderCachedBackendPanel,
  wireDriverBannerListenersOnce,
} from './driver_banner_view.js';
import {
  updateConnections,
  getLastConnections,
  wireControllersListenersOnce,
} from './controllers_view.js';
import {
  updatePinPanel,
  updatePairRequests,
  getLastPinState,
  getLastPairRequests,
  setAllowReversePairingHint,
  wirePairingListenersOnce,
} from './pairing_view.js';
import {
  loadDevices,
  renderDeviceList,
  scheduleDeviceListRender,
  getLastDevices,
  setDevicesData,
  setConnectionsData,
  wireDevicesListenersOnce,
} from './devices_view.js';
import {
  updateScreen,
  renderScreenSection,
  stopScreen,
  restorePhysicalDisplays,
} from './screen_view.js';

const DRIVER_POLL_MS = 15000;

let dashboardListenersWired = false;
let sseSubscriptionsWired = false;
let driverPollTimer = null;

export function setSseReconnecting(on) {
  updateShellStatus({ reconnecting: !!on });
  const slot = document.getElementById('dashboard-sse-reconnect');
  if (!slot) return;
  if (on) {
    if (!slot.firstElementChild) slot.innerHTML = barSVG(240);
    slot.hidden = false;
  } else {
    slot.hidden = true;
  }
}

export function updateStatus(d) {
  if (!d) return;
  if (typeof d.listening === 'boolean') {
    updateShellStatus({ listening: d.listening });
  }
  if (typeof d.allowReversePairingWhenWindowClosed === 'boolean') {
    setAllowReversePairingHint(d.allowReversePairingWhenWindowClosed);
  }
  if (d.backend) {
    updateBackendPanel(d.backend, d.backendAvailable);
  }
  renderFileNotices(d.files);
}

export async function pollDashboardStatus() {
  const res = await apiGet('/api/status');
  if (!res.ok) {
    showOffline();
    return;
  }
  updateStatus(res.data);
  checkBackendStatus();
}

export function startDriverPolling() {
  if (driverPollTimer || !isDashboardViewActive() || document.hidden) return;
  driverPollTimer = setInterval(() => {
    if (!isDashboardViewActive() || document.hidden) return;
    checkBackendStatus();
  }, DRIVER_POLL_MS);
}

export function stopDriverPolling() {
  if (driverPollTimer) {
    clearInterval(driverPollTimer);
    driverPollTimer = null;
  }
}

export function handleDashboardVisibilityChange(hidden) {
  if (hidden) {
    stopDriverPolling();
  } else if (isDashboardViewActive()) {
    startDriverPolling();
  }
}

async function dashRenderNetWarning() {
  const el = document.getElementById('dash-net-notice');
  const d = await getNetInfo();
  const lanRow = document.getElementById('host-lan-row');
  const lanAddr = document.getElementById('host-lan-address');
  if (lanRow && lanAddr) {
    if (d && d.lanIp) {
      const clientPort = (d.ports && d.ports.client) || 9443;
      patchText(lanAddr, d.lanIp + ':' + clientPort);
      patchHidden(lanRow, false);
    } else {
      patchHidden(lanRow, true);
    }
  }
  if (!el) return;
  let msg = '';
  if (d && d.category === 'public' && !d.allowPublic) {
    msg = t('dash.net.public');
  } else if (d && d.firewall && d.firewall.supported &&
             (d.firewall.state === 'missing' || d.firewall.state === 'wrong-profile')) {
    msg = t('dash.firewall.warn');
  }
  if (msg) {
    el.innerHTML = esc(msg) +
      ' <a href="/settings" data-nav="/settings">' +
      esc(t('dash.net.open-settings')) + '</a>';
    el.classList.add('show');
  } else {
    el.classList.remove('show');
    el.innerHTML = '';
  }
}

function wireSseSubscriptionsOnce() {
  if (sseSubscriptionsWired) return;
  sseSubscriptionsWired = true;
  onSseEvent('status', updateStatus);
  onSseEvent('connections', (d) => {
    setConnectionsData(d);
    updateConnections(d);
    scheduleDeviceListRender();
  });
  onSseEvent('devices', (devs) => {
    setDevicesData(devs);
    scheduleDeviceListRender();
  });
  onSseEvent('screen', updateScreen);
  onSseEvent('pin', updatePinPanel);
  onSseEvent('pairRequests', updatePairRequests);
}

function wireDashboardListenersOnce() {
  wireSseSubscriptionsOnce();
  wireDevicesListenersOnce();
  wireControllersListenersOnce();
  wirePairingListenersOnce();
  wireDriverBannerListenersOnce();
  if (dashboardListenersWired) return;
  dashboardListenersWired = true;
  const closeBtn = document.getElementById('dash-notice-close');
  if (closeBtn) closeBtn.addEventListener('click', hideDashError);
  const copyLanBtn = document.getElementById('btn-copy-lan');
  if (copyLanBtn) {
    copyLanBtn.addEventListener('click', () => {
      const lan = document.getElementById('host-lan-address');
      const addr = lan ? lan.textContent.trim() : '';
      if (addr && addr !== '-') copyTextWithFeedback(addr, t('dashboard.host.lan-copied'));
    });
  }
  const stopBtn = document.getElementById('screen-stop');
  if (stopBtn) stopBtn.addEventListener('click', stopScreen);
  const restoreBtn = document.getElementById('screen-restore-displays');
  if (restoreBtn) restoreBtn.addEventListener('click', restorePhysicalDisplays);
}

export function initDashboard() {
  hideDashError();
  wireDashboardListenersOnce();
  setDashboardViewActive(true);
  ensureSSE();
  renderScreenSection();
  const cachedConns = getLastConnections();
  if (cachedConns) updateConnections(cachedConns);
  if (getLastDevices()) renderDeviceList();
  const cachedPin = getLastPinState();
  if (cachedPin) updatePinPanel(cachedPin);
  const cachedReqs = getLastPairRequests();
  if (cachedReqs) updatePairRequests(cachedReqs);
  renderCachedBackendPanel();
  loadDevices();
  checkBackendStatus();
  startDriverPolling();
  dashRenderNetWarning();
}

export function leaveDashboard() {
  setDashboardViewActive(false);
  stopDriverPolling();
}

export function registerDashboardView() {
  wireSseSubscriptionsOnce();
  registerView('view-dashboard', { enter: initDashboard, leave: leaveDashboard });
}

export function resetDashboardViewForTest() {
  stopDriverPolling();
  setDashboardViewActive(false);
  dashboardListenersWired = false;
  sseSubscriptionsWired = false;
}
