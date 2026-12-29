// SPDX-License-Identifier: LGPL-3.0-or-later
// Shared DOM patching, theme sync, toast, loading overlay, and shell status helpers.

import { t } from '../client/i18n.js';
import { buttonLoaderHTML } from './loaders.js';

const THEME_STORAGE_KEY = 'satellite-theme';
const TOAST_DURATION_MS = 4000;

let toastTimer = null;
let dashNoticeTimer = null;
let activeConnectionCount = 0;
let dashboardViewActive = false;
let themeMediaWired = false;

const shellStatusState = {
  listening: true,
  usedSlots: 0,
  maxSlots: 16,
  reconnecting: false,
};

export function patchText(el, text) {
  if (el && el.textContent !== text) el.textContent = text;
}

export function setText(id, text) {
  patchText(document.getElementById(id), text);
}

export function patchHidden(el, hidden) {
  const next = Boolean(hidden);
  if (el && el.hidden !== next) el.hidden = next;
}

export function patchClass(el, cls) {
  if (el && el.className !== cls) el.className = cls;
}

export function patchAttr(el, name, value) {
  if (!el) return;
  if (value === null) {
    if (el.getAttribute(name) !== null) el.removeAttribute(name);
    return;
  }
  if (el.getAttribute(name) !== value) el.setAttribute(name, value);
}

// Write markup only when it changed, avoiding unnecessary DOM rebuilds and
// preventing animated SVG icons from restarting on every poll/SSE tick.
export function setHTML(el, html) {
  if (!el || el.__html === html) return;
  el.__html = html;
  el.innerHTML = html;
}

export function getDishTheme() {
  try {
    const saved = localStorage.getItem(THEME_STORAGE_KEY);
    if (saved === 'light' || saved === 'dark') return saved;
  } catch (e) {}
  return 'system';
}

export function syncThemeColorMeta() {
  const meta = document.querySelector('meta[name="theme-color"]');
  if (!meta) return;
  const bg = getComputedStyle(document.documentElement)
    .getPropertyValue('--dish-background')
    .trim();
  if (bg) meta.setAttribute('content', bg);
}

export function applyDishTheme(mode) {
  if (mode === 'light' || mode === 'dark') {
    document.documentElement.setAttribute('data-theme', mode);
  } else {
    document.documentElement.removeAttribute('data-theme');
  }
  syncThemeColorMeta();
}

export function setDishTheme(mode) {
  const normalized = (mode === 'light' || mode === 'dark') ? mode : 'system';
  try {
    if (normalized === 'system') localStorage.removeItem(THEME_STORAGE_KEY);
    else localStorage.setItem(THEME_STORAGE_KEY, normalized);
  } catch (e) {}
  applyDishTheme(normalized);
}

export function initThemeSync() {
  applyDishTheme(getDishTheme());
  if (themeMediaWired) return;
  themeMediaWired = true;
  const query = typeof matchMedia === 'function'
    ? matchMedia('(prefers-color-scheme: light)')
    : null;
  if (!query) return;
  const onSchemeChange = () => {
    if (getDishTheme() === 'system') syncThemeColorMeta();
  };
  if (typeof query.addEventListener === 'function') {
    query.addEventListener('change', onSchemeChange);
  } else if (typeof query.addListener === 'function') {
    query.addListener(onSchemeChange);
  }
}

export function preferredScrollBehavior() {
  return (typeof matchMedia === 'function' && matchMedia('(prefers-reduced-motion: reduce)').matches)
    ? 'auto'
    : 'smooth';
}

export async function copyTextWithFeedback(text, successMsg) {
  if (!text) return false;
  try {
    await navigator.clipboard.writeText(text);
    showToast(successMsg || t('common.copied'), 'ok');
    return true;
  } catch (e) {
    showToast(t('common.copy-failed'), 'error');
    return false;
  }
}

export function showLoading() {
  const el = document.getElementById('loading-overlay');
  if (el) el.classList.add('active');
}

export function hideLoading() {
  const el = document.getElementById('loading-overlay');
  if (el) el.classList.remove('active');
}

export function showToast(msg, tone) {
  const host = document.getElementById('toast-host');
  if (!host || !msg) return;
  if (toastTimer) {
    clearTimeout(toastTimer);
    toastTimer = null;
  }
  const cls = tone === 'error' ? 'toast toast-error'
            : tone === 'warn' ? 'toast toast-warn'
            : 'toast toast-ok';
  const el = document.createElement('div');
  el.className = cls;
  el.textContent = String(msg);
  host.replaceChildren(el);
  toastTimer = setTimeout(() => {
    host.replaceChildren();
    toastTimer = null;
  }, TOAST_DURATION_MS);
}

// Disable a button and swap its contents for a spinner (+ optional label).
// Returns a restorer to call once the request settles.
export function setButtonLoading(btn, label) {
  if (!btn) return () => {};
  const prevHTML = btn.innerHTML;
  const prevDisabled = btn.disabled;
  const prevAria = btn.getAttribute('aria-busy');
  btn.disabled = true;
  btn.setAttribute('aria-busy', 'true');
  const size = btn.classList.contains('btn-icon') ? 12 : 14;
  btn.innerHTML = buttonLoaderHTML(size, label);
  return function restore() {
    btn.innerHTML = prevHTML;
    btn.disabled = prevDisabled;
    if (prevAria === null) btn.removeAttribute('aria-busy');
    else btn.setAttribute('aria-busy', prevAria);
  };
}

export function showDashError(msg) {
  const el = document.getElementById('dash-notice');
  const txt = document.getElementById('dash-notice-text');
  if (!el || !txt) return;
  txt.textContent = msg;
  el.classList.add('show');
  if (dashNoticeTimer) clearTimeout(dashNoticeTimer);
  dashNoticeTimer = setTimeout(hideDashError, 8000);
}

export function hideDashError() {
  const el = document.getElementById('dash-notice');
  if (el) el.classList.remove('show');
  if (dashNoticeTimer) {
    clearTimeout(dashNoticeTimer);
    dashNoticeTimer = null;
  }
}

export function updateShellStatus(patch) {
  if (patch && typeof patch === 'object') {
    Object.assign(shellStatusState, patch);
  }
  const pill = document.getElementById('shell-status-pill');
  const dot = document.getElementById('shell-status-dot');
  const txt = document.getElementById('shell-status-text');
  if (!pill || !dot || !txt) return;

  let pillTone = 'status-pill-ok';
  let dotTone = 'dot-ok';
  let label;
  if (shellStatusState.reconnecting) {
    pillTone = 'status-pill-warn';
    dotTone = 'dot-warn';
    label = t('shell.status.reconnecting');
  } else if (!shellStatusState.listening) {
    pillTone = 'status-pill-err';
    dotTone = 'dot-err';
    label = t('shell.status.stopped');
  } else {
    label = t('shell.status.listening', [
      String(shellStatusState.usedSlots),
      String(shellStatusState.maxSlots),
    ]);
  }
  if (pill.__tone !== pillTone) {
    pill.classList.remove('status-pill-ok', 'status-pill-warn', 'status-pill-err');
    pill.classList.add(pillTone);
    pill.__tone = pillTone;
  }
  if (dot.__tone !== dotTone) {
    dot.classList.remove('dot-ok', 'dot-warn', 'dot-err');
    dot.classList.add(dotTone);
    dot.__tone = dotTone;
  }
  patchText(txt, label);
}

export function getActiveConnectionCount() {
  return activeConnectionCount;
}

export function setActiveConnectionCount(n) {
  activeConnectionCount = Math.max(0, Number(n) || 0);
}

export function isDashboardViewActive() {
  return dashboardViewActive;
}

export function setDashboardViewActive(active) {
  dashboardViewActive = Boolean(active);
}

export function resetDomStateForTest() {
  if (toastTimer) { clearTimeout(toastTimer); toastTimer = null; }
  if (dashNoticeTimer) { clearTimeout(dashNoticeTimer); dashNoticeTimer = null; }
  activeConnectionCount = 0;
  dashboardViewActive = false;
  themeMediaWired = false;
  shellStatusState.listening = true;
  shellStatusState.usedSlots = 0;
  shellStatusState.maxSlots = 16;
  shellStatusState.reconnecting = false;
}
