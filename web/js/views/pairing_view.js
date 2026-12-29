// SPDX-License-Identifier: LGPL-3.0-or-later
// Pairing PIN/QR panel and pending Path B pairing request approval list.

import { apiPost, apiPostQuiet } from '../client/http.js';
import { t } from '../client/i18n.js';
import { esc } from '../state/format.js';
import { buildQrSvg } from '../state/qr.js';
import { apiErrorText } from '../state/dashboard_model.js';
import {
  patchText,
  patchHidden,
  setHTML,
  setButtonLoading,
  copyTextWithFeedback,
  showDashError,
  hideDashError,
  isDashboardViewActive,
} from './dom.js';

let lastPinState = null;
let lastPairRequests = null;
let knownPairRequestIds = new Set();
let allowReversePairingHint = true;
let listenersWired = false;

export function getLastPinState() {
  return lastPinState;
}

export function getLastPairRequests() {
  return lastPairRequests;
}

export function setAllowReversePairingHint(allowed) {
  allowReversePairingHint = allowed !== false;
  if (lastPinState && isDashboardViewActive()) updatePinPanel(lastPinState);
}

export function updatePinPanel(s) {
  lastPinState = s;
  if (!isDashboardViewActive()) return;
  const cur = document.getElementById('pin-current');
  const prev = document.getElementById('pin-previous');
  const copyBtn = document.getElementById('btn-copy-pin');
  const winBtn = document.getElementById('btn-pair-window');
  const digitsSel = document.getElementById('pin-digits');
  const qrRow = document.getElementById('pin-qr-row');
  const qrUri = document.getElementById('pin-qr-uri');
  const windowOpen = !!(s && s.windowOpen);
  const hasPin = !!(s && s.currentPin);
  patchText(cur, hasPin ? s.currentPin : '-');
  if (copyBtn && copyBtn.disabled !== !hasPin) copyBtn.disabled = !hasPin;
  patchText(prev, (s && s.previousPin) ? s.previousPin : '-');
  if (winBtn) patchText(winBtn, windowOpen ? t('pin.window.close') : t('pin.window.open'));
  if (digitsSel) {
    if (s && (s.pinDigits === 4 || s.pinDigits === 6) && !windowOpen) {
      digitsSel.value = String(s.pinDigits);
    }
    if (digitsSel.disabled !== windowOpen) digitsSel.disabled = windowOpen;
  }
  if (qrRow && qrUri) {
    const uri = (windowOpen && s && s.qrUri) ? s.qrUri : '';
    qrRow.hidden = !uri;
    patchText(qrUri, uri);
    const qrSvgBox = document.getElementById('pin-qr-svg');
    if (qrSvgBox) {
      if (!uri) {
        setHTML(qrSvgBox, '');
      } else {
        const svg = buildQrSvg(uri, t('pin.qr.alt'));
        if (svg) {
          setHTML(qrSvgBox, svg);
        } else {
          qrSvgBox.__html = '';
          const err = document.createElement('div');
          err.className = 'pin-qr-error';
          err.setAttribute('role', 'alert');
          err.textContent = t('pin.qr.overflow');
          qrSvgBox.replaceChildren(err);
        }
      }
    }
  }
  const hint = document.getElementById('pin-hint');
  if (!hint) return;
  if (s && s.state === 'paired') {
    patchText(hint, t('pin.hint.paired'));
    return;
  }
  if (s && s.state === 'burned') {
    const wait = Math.max(0, parseInt(s.retryAfterSec, 10) || 0);
    patchText(hint, t('pin.hint.burned', [String(wait)]));
    return;
  }
  if (!windowOpen) {
    patchText(hint, t(allowReversePairingHint ? 'pin.hint.closed-anytime' : 'pin.hint.closed'));
    return;
  }
  const secs = Math.max(0, parseInt(s && s.secondsRemaining, 10) || 0);
  const mm = Math.floor(secs / 60);
  const ss = (secs % 60).toString().padStart(2, '0');
  patchText(hint, t('pin.hint.active', [mm + ':' + ss]));
}

export function updatePairRequests(list) {
  lastPairRequests = list;
  const section = document.getElementById('pair-request-section');
  const el = document.getElementById('pair-request-list');
  const reqs = Array.isArray(list) ? list : [];

  const live = document.getElementById('pair-request-live');
  const newlyArrived = reqs.filter((r) => r && r.deviceId && !knownPairRequestIds.has(r.deviceId));
  knownPairRequestIds = new Set(reqs.filter((r) => r && r.deviceId).map((r) => r.deviceId));
  if (live && newlyArrived.length > 0) {
    const first = newlyArrived[0];
    const who = first.deviceName || first.clientIP || first.deviceId;
    patchText(live, t('pairreq.live.arrived', [who, first.pin || '']));
  }

  const badge = document.getElementById('pair-badge');
  if (badge) {
    patchText(badge, String(reqs.length));
    patchHidden(badge, reqs.length === 0);
  }

  if (!isDashboardViewActive() || !section || !el) return;
  if (reqs.length === 0) {
    patchHidden(section, true);
    setHTML(el, '');
    return;
  }
  patchHidden(section, false);

  const acceptLabel = t('pairreq.accept');
  const denyLabel = t('pairreq.deny');
  setHTML(el, reqs.map((r) => `
      <div class="device-item pair-request-item">
        <img class="device-glyph" src="img/icons/dish-scanning-animated.svg" alt="">
        <div class="device-info">
          <span class="device-name">${esc(r.deviceName || r.deviceId)}</span>
          <span class="device-meta">${esc(r.clientIP)} · <span class="pair-expires"></span></span>
        </div>
        <span class="pair-request-pin">${esc(r.pin || '')}</span>
        <div class="device-actions">
          <button class="btn btn-save btn-compact" type="button" data-act="pair-accept" data-id="${esc(r.deviceId)}">${esc(acceptLabel)}</button>
          <button class="btn btn-undo btn-compact" type="button" data-act="pair-deny" data-id="${esc(r.deviceId)}">${esc(denyLabel)}</button>
        </div>
      </div>`).join(''));

  const expiryNodes = el.querySelectorAll('.pair-expires');
  for (let i = 0; i < reqs.length && i < expiryNodes.length; i++) {
    const secs = Math.max(0, parseInt(reqs[i].secondsRemaining, 10) || 0);
    const mm = Math.floor(secs / 60);
    const ss = (secs % 60).toString().padStart(2, '0');
    patchText(expiryNodes[i], t('pairreq.expires', [mm + ':' + ss]));
  }
}

async function respondPairRequest(deviceId, accept, btn) {
  const restore = setButtonLoading(btn, accept ? t('pairreq.accepting') : null);
  try {
    const res = await apiPost('/api/pair/respond', { deviceId, accept });
    if (!res.ok || (res.data && res.data.ok === false)) {
      showDashError(apiErrorText(res, accept ? t('pairreq.err.accept') : t('pairreq.err.deny')));
      restore();
      return;
    }
    hideDashError();
  } catch (e) {
    restore();
  }
}

function handlePairRequestClick(e) {
  const btn = e.target.closest('[data-act]');
  if (!btn) return;
  const id = btn.getAttribute('data-id') || '';
  if (btn.dataset.act === 'pair-deny') respondPairRequest(id, false, btn);
  else if (btn.dataset.act === 'pair-accept') respondPairRequest(id, true, btn);
}

export function wirePairingListenersOnce() {
  if (listenersWired) return;
  listenersWired = true;
  const pairList = document.getElementById('pair-request-list');
  if (pairList) pairList.addEventListener('click', handlePairRequestClick);

  const copyPinBtn = document.getElementById('btn-copy-pin');
  if (copyPinBtn) {
    copyPinBtn.addEventListener('click', () => {
      const cur = document.getElementById('pin-current');
      const pin = cur ? cur.textContent.trim() : '';
      if (pin && pin !== '-') copyTextWithFeedback(pin, t('pin.copied'));
    });
  }

  const pairWindowBtn = document.getElementById('btn-pair-window');
  if (pairWindowBtn) {
    pairWindowBtn.addEventListener('click', async () => {
      const isOpen = !!(lastPinState && lastPinState.windowOpen);
      const digitsSel = document.getElementById('pin-digits');
      const digits = digitsSel ? parseInt(digitsSel.value, 10) || 4 : 4;
      const payload = isOpen ? { close: true } : { digits };
      const res = await apiPostQuiet('/api/pair/window', payload, 5000);
      if (res.ok && res.data) updatePinPanel(res.data);
    });
  }

  const copyQrBtn = document.getElementById('btn-copy-qr');
  if (copyQrBtn) {
    copyQrBtn.addEventListener('click', () => {
      const uri = lastPinState && lastPinState.qrUri ? lastPinState.qrUri : '';
      if (uri) copyTextWithFeedback(uri, t('pin.qr.copied'));
    });
  }
}

export function resetPairingViewForTest() {
  lastPinState = null;
  lastPairRequests = null;
  knownPairRequestIds = new Set();
  allowReversePairingHint = true;
  listenersWired = false;
}
