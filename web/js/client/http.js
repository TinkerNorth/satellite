// SPDX-License-Identifier: LGPL-3.0-or-later
// Unified timeout-enforced HTTP client for Satellite's loopback admin API.

import { t } from './i18n.js';

export const DEFAULT_TIMEOUT_MS = 10000;

let loadingHooks = { show: null, hide: null };

export function setLoadingHooks(hooks) {
  loadingHooks = {
    show: hooks && typeof hooks.show === 'function' ? hooks.show : null,
    hide: hooks && typeof hooks.hide === 'function' ? hooks.hide : null,
  };
}

export function jsonPostOptions(body) {
  return {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(body),
  };
}

function withTimeoutSignal(opts) {
  const { timeoutMs, ...rest } = opts || {};
  if (typeof timeoutMs === 'number' && timeoutMs > 0 && !rest.signal &&
      typeof AbortSignal !== 'undefined' && typeof AbortSignal.timeout === 'function') {
    rest.signal = AbortSignal.timeout(timeoutMs);
  }
  return rest;
}

export async function apiRequest(url, opts = {}) {
  try {
    const r = await fetch(url, withTimeoutSignal(opts));
    let data = {};
    try {
      data = await r.json();
    } catch (e) {
      data = {};
    }
    return { ok: r.ok, status: r.status, data };
  } catch (e) {
    const msg = t('common.err.network');
    return {
      ok: false,
      status: 0,
      data: { error: msg !== 'common.err.network' ? msg : 'Network error' },
    };
  }
}

export async function apiGet(url, timeoutMs) {
  return apiRequest(url, timeoutMs ? { timeoutMs } : {});
}

export async function api(url, opts = {}) {
  if (loadingHooks.show) loadingHooks.show();
  try {
    return await apiRequest(url, opts);
  } finally {
    if (loadingHooks.hide) loadingHooks.hide();
  }
}

export async function apiPost(url, body = {}) {
  return api(url, jsonPostOptions(body));
}

export async function apiDelete(url, opts = {}) {
  return api(url, Object.assign({ method: 'DELETE' }, opts));
}

export async function apiPostQuiet(url, body = {}, timeoutMs = 5000) {
  const opts = Object.assign(jsonPostOptions(body), { timeoutMs });
  return apiRequest(url, opts);
}
