// SPDX-License-Identifier: LGPL-3.0-or-later
// Paired devices list, Admin/Guest role toggles, disconnect, and forget confirmation modal.

import { apiGet, apiPostQuiet, apiDelete } from '../client/http.js';
import { t } from '../client/i18n.js';
import { esc } from '../state/format.js';
import {
  DEVICE_LINK_STATE_ICON,
  deviceLinkStateLabel,
  apiErrorText,
} from '../state/dashboard_model.js';
import { screenEndsWith } from '../state/screen_model.js';
import {
  patchHidden,
  setHTML,
  showToast,
  setButtonLoading,
  showDashError,
  hideDashError,
  isDashboardViewActive,
} from './dom.js';
import { openModal, closeModal } from './modal.js';
import { getLastScreen, onScreenUpdated } from './screen_view.js';

let lastDevices = null;
let lastConnectionsData = null;
let deviceListRenderQueued = false;
let pendingForgetDevice = null;
let listenersWired = false;

export function getLastDevices() {
  return lastDevices;
}

export function setDevicesData(devices) {
  lastDevices = devices;
}

export function setConnectionsData(connections) {
  lastConnectionsData = connections;
}

export function scheduleDeviceListRender() {
  if (!isDashboardViewActive() || deviceListRenderQueued) return;
  deviceListRenderQueued = true;
  queueMicrotask(() => {
    deviceListRenderQueued = false;
    if (isDashboardViewActive()) renderDeviceList();
  });
}

export function renderDeviceList() {
  const el = document.getElementById('device-list');
  if (!el) return;
  const devs = Array.isArray(lastDevices) ? lastDevices : [];
  if (devs.length === 0) {
    setHTML(el, '<p class="hint">' + esc(t('devices.empty')) + '</p>');
    return;
  }
  const conns = (lastConnectionsData && Array.isArray(lastConnectionsData.connections))
    ? lastConnectionsData.connections : [];
  const forgetLb = t('devices.forget');
  const disconnectLb = t('connections.disconnect');
  const currentScreen = getLastScreen();
  setHTML(el, devs.map((d) => {
    const conn = conns.find((c) => c.deviceId === d.id) || null;
    const stateKey = d.state || 'paired';
    const stateText = deviceLinkStateLabel(stateKey);
    const stateIcon = DEVICE_LINK_STATE_ICON[stateKey] || DEVICE_LINK_STATE_ICON.paired;
    let meta;
    if (conn) {
      const ctrlCount = conn.activeControllerCount || 0;
      const ctrlNoun = ctrlCount === 1 ? t('connections.controller.singular')
                                       : t('connections.controller.plural');
      meta = `${esc(conn.senderIP)} · ${ctrlCount} ${esc(ctrlNoun)}`;
    } else {
      meta = `${esc(d.lastIP)} · ${esc(d.pairedAt)}`;
    }
    const kickBtn = conn
      ? `<button class="btn btn-undo btn-compact" type="button" data-act="disconnect" data-conn-id="${esc(conn.connectionId)}"><img src="img/icons/power.svg" alt="" class="emoji-icon"><span>${esc(disconnectLb)}</span></button>`
      : '';
    const mouseChip = (conn && conn.mouseControlGranted === true)
      ? ` <span class="device-state state-mouse" title="${esc(t('devices.mouse.tip'))}">${esc(t('devices.mouse.badge'))}</span>`
      : '';
    const screenChip = (conn && conn.screenGranted === true)
      ? ` <span class="device-state state-screen">${esc(t('devices.screen.badge'))}</span>`
      : '';
    const endsHTML = (conn ? screenEndsWith(currentScreen, d.id) : [])
      .map((words) => `<p class="screen-detail device-ends">${esc(words)}</p>`).join('');
    const updateChip = (conn && conn.protocolVersion && conn.protocolCurrent &&
                        conn.protocolVersion < conn.protocolCurrent)
      ? ` <span class="device-state state-updateDish" title="${esc(t('devices.update-app.tip'))}">${esc(t('devices.update-app'))}</span>`
      : '';
    const role = d.role === 'admin' ? 'admin' : 'guest';
    const roleGroup =
      `<div class="device-role-group" role="group" aria-label="${esc(t('devices.role.label', [d.name]))}">` +
      `<button class="device-role-btn" type="button" data-act="set-role" data-id="${esc(d.id)}" data-role="admin" aria-pressed="${role === 'admin' ? 'true' : 'false'}">${esc(t('devices.role.admin'))}</button>` +
      `<button class="device-role-btn" type="button" data-act="set-role" data-id="${esc(d.id)}" data-role="guest" aria-pressed="${role === 'guest' ? 'true' : 'false'}">${esc(t('devices.role.guest'))}</button>` +
      '</div>';
    return `
    <div class="device-item">
      <img class="device-glyph" src="img/icons/${esc(stateIcon)}" alt="">
      <div class="device-info">
        <span class="device-name">${esc(d.name)} <span class="device-state state-${esc(stateKey)}">${esc(stateText)}</span>${mouseChip}${screenChip}${updateChip}</span>
        <span class="device-meta">${meta}</span>
      </div>
      <div class="device-actions">
        ${roleGroup}
        ${kickBtn}
        <button class="btn btn-danger btn-compact" type="button" data-act="forget-device" data-id="${esc(d.id)}" data-name="${esc(d.name)}" data-live="${conn ? '1' : '0'}">${esc(forgetLb)}</button>
      </div>
      ${endsHTML}
    </div>`;
  }).join(''));
}

export async function loadDevices() {
  const res = await apiGet('/api/devices');
  if (!res.ok) return;
  lastDevices = res.data;
  renderDeviceList();
}

async function disconnectConn(connId, btn) {
  const restore = setButtonLoading(btn);
  try {
    const res = await apiDelete('/api/connections/' + encodeURIComponent(connId));
    if (!res.ok) {
      showDashError(apiErrorText(res, t('connections.err.disconnect')));
      restore();
      return;
    }
    hideDashError();
  } catch (e) {
    restore();
  }
}

async function setDeviceRole(deviceId, role, btn) {
  if (!deviceId || (role !== 'admin' && role !== 'guest')) return;
  const restore = setButtonLoading(btn);
  const res = await apiPostQuiet('/api/paired/' + encodeURIComponent(deviceId) + '/role',
                                 { role }, 5000);
  restore();
  if (!res.ok) {
    showDashError(apiErrorText(res, t('devices.role.err')));
    return;
  }
  hideDashError();
  showToast(t('settings.toast.saved'), 'ok');
  loadDevices();
}

async function removeDevice(id, btn) {
  const restore = setButtonLoading(btn);
  try {
    const res = await apiDelete('/api/devices/' + encodeURIComponent(id));
    if (!res.ok) {
      showDashError(apiErrorText(res, t('devices.err.remove')));
      restore();
      return;
    }
    hideDashError();
    loadDevices();
  } catch (e) {
    restore();
  }
}

export function openForgetDeviceModal(id, name, isLive, triggerBtn) {
  pendingForgetDevice = { id, triggerBtn };
  const body = document.getElementById('forget-modal-body');
  if (body) body.textContent = t('modal.forget.body', [name || id]);
  const warning = document.getElementById('forget-modal-warning');
  if (warning) patchHidden(warning, !isLive);
  openModal('forget-device-modal', {
    initialFocusId: 'forget-modal-cancel',
    returnFocusSelector: '#device-list button, #btn-pair-window',
    onClose: () => { pendingForgetDevice = null; },
  });
}

function confirmForgetDevice() {
  const target = pendingForgetDevice;
  pendingForgetDevice = null;
  closeModal('forget-device-modal', true);
  if (target && target.id) removeDevice(target.id, target.triggerBtn);
}

function handleDeviceListClick(e) {
  const btn = e.target.closest('[data-act]');
  if (!btn) return;
  if (btn.dataset.act === 'forget-device') {
    openForgetDeviceModal(
      btn.getAttribute('data-id') || '',
      btn.getAttribute('data-name') || '',
      btn.getAttribute('data-live') === '1',
      btn
    );
  } else if (btn.dataset.act === 'disconnect') {
    disconnectConn(btn.getAttribute('data-conn-id') || '', btn);
  } else if (btn.dataset.act === 'set-role') {
    setDeviceRole(btn.getAttribute('data-id') || '', btn.getAttribute('data-role') || 'guest', btn);
  }
}

export function wireDevicesListenersOnce() {
  onScreenUpdated(() => scheduleDeviceListRender());
  if (listenersWired) return;
  listenersWired = true;
  const devList = document.getElementById('device-list');
  if (devList) devList.addEventListener('click', handleDeviceListClick);
  const forgetCancel = document.getElementById('forget-modal-cancel');
  if (forgetCancel) forgetCancel.addEventListener('click', () => closeModal('forget-device-modal'));
  const forgetConfirm = document.getElementById('forget-modal-confirm');
  if (forgetConfirm) forgetConfirm.addEventListener('click', confirmForgetDevice);
}

export function resetDevicesViewForTest() {
  lastDevices = null;
  lastConnectionsData = null;
  deviceListRenderQueued = false;
  pendingForgetDevice = null;
  listenersWired = false;
}
