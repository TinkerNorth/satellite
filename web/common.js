const THEME_STORAGE_KEY = 'satellite-theme';

function getDishTheme() {
  try {
    const saved = localStorage.getItem(THEME_STORAGE_KEY);
    if (saved === 'light' || saved === 'dark') return saved;
  } catch (e) {}
  return 'system';
}

function syncThemeColorMeta() {
  const meta = document.querySelector('meta[name="theme-color"]');
  if (!meta) return;
  const bg = getComputedStyle(document.documentElement)
    .getPropertyValue('--dish-background')
    .trim();
  if (bg) meta.setAttribute('content', bg);
}

function applyDishTheme(mode) {
  if (mode === 'light' || mode === 'dark') {
    document.documentElement.setAttribute('data-theme', mode);
  } else {
    document.documentElement.removeAttribute('data-theme');
  }
  syncThemeColorMeta();
}

function setDishTheme(mode) {
  const normalized = (mode === 'light' || mode === 'dark') ? mode : 'system';
  try {
    if (normalized === 'system') localStorage.removeItem(THEME_STORAGE_KEY);
    else localStorage.setItem(THEME_STORAGE_KEY, normalized);
  } catch (e) {}
  applyDishTheme(normalized);
}

applyDishTheme(getDishTheme());

const systemColorSchemeQuery = window.matchMedia
  ? window.matchMedia('(prefers-color-scheme: light)')
  : null;
if (systemColorSchemeQuery) {
  const onSystemSchemeChange = () => {
    if (getDishTheme() === 'system') syncThemeColorMeta();
  };
  if (typeof systemColorSchemeQuery.addEventListener === 'function') {
    systemColorSchemeQuery.addEventListener('change', onSystemSchemeChange);
  } else if (typeof systemColorSchemeQuery.addListener === 'function') {
    systemColorSchemeQuery.addListener(onSystemSchemeChange);
  }
}

function preferredScrollBehavior() {
  return (window.matchMedia && window.matchMedia('(prefers-reduced-motion: reduce)').matches)
    ? 'auto'
    : 'smooth';
}

async function copyTextWithFeedback(text, successMsg) {
  if (!text) return false;
  try {
    await navigator.clipboard.writeText(text);
    if (typeof showToast === 'function') {
      showToast(successMsg || t('common.copied'), 'ok');
    }
    return true;
  } catch (e) {
    if (typeof showToast === 'function') {
      showToast(t('common.copy-failed'), 'error');
    }
    return false;
  }
}

function showLoading() {
  const el = document.getElementById('loading-overlay');
  if (el) el.classList.add('active');
}

function hideLoading() {
  const el = document.getElementById('loading-overlay');
  if (el) el.classList.remove('active');
}

async function apiRequest(url, opts = {}) {
  try {
    const r = await fetch(url, opts);
    const data = await r.json();
    return { ok: r.ok, status: r.status, data };
  } catch (e) {
    const msg = (typeof t === 'function') ? t('common.err.network') : 'Network error';
    return { ok: false, status: 0, data: { error: msg } };
  }
}

async function api(url, opts = {}) {
  showLoading();
  try {
    return await apiRequest(url, opts);
  } finally {
    hideLoading();
  }
}

function jsonPostOptions(body) {
  return {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify(body)
  };
}

async function apiPost(url, body = {}) {
  return api(url, jsonPostOptions(body));
}

async function apiPostQuiet(url, body, timeoutMs) {
  const opts = Object.assign(jsonPostOptions(body), { signal: AbortSignal.timeout(timeoutMs) });
  return apiRequest(url, opts);
}

function buttonLoaderHTML(size, label) {
  const text = label ? '<span>' + esc(label) + '</span>' : '';
  return '<span class="btn-with-loader">' + spinnerSVG(size) + text + '</span>';
}

const TOAST_DURATION_MS = 4000;
let toastTimer = null;

function showToast(msg, tone) {
  const host = document.getElementById('toast-host');
  if (!host || !msg) return;
  if (toastTimer) {
    clearTimeout(toastTimer);
    toastTimer = null;
  }
  const cls = tone === 'error' ? 'toast toast-error'
            : tone === 'warn' ? 'toast toast-warn'
            : 'toast toast-ok';
  host.innerHTML = '<div class="' + cls + '">' + esc(msg) + '</div>';
  toastTimer = setTimeout(() => {
    host.innerHTML = '';
    toastTimer = null;
  }, TOAST_DURATION_MS);
}

const MODAL_FOCUSABLE = [
  'button:not([disabled])',
  'a[href]',
  'input:not([disabled])',
  'select:not([disabled])',
  'textarea:not([disabled])',
  '[tabindex]:not([tabindex="-1"])',
].join(', ');

let activeModalState = null;

function modalFocusableNodes(modal) {
  return Array.from(modal.querySelectorAll(MODAL_FOCUSABLE))
    .filter(el => el.offsetParent !== null);
}

function handleModalKeydown(e) {
  if (!activeModalState) return;
  const { modal, id } = activeModalState;
  if (e.key === 'Escape') {
    e.preventDefault();
    closeModal(id);
    return;
  }
  if (e.key !== 'Tab') return;
  const focusables = modalFocusableNodes(modal);
  if (focusables.length === 0) return;
  const first = focusables[0];
  const last = focusables[focusables.length - 1];
  if (e.shiftKey) {
    if (document.activeElement === first || !modal.contains(document.activeElement)) {
      e.preventDefault();
      last.focus();
    }
  } else {
    if (document.activeElement === last || !modal.contains(document.activeElement)) {
      e.preventDefault();
      first.focus();
    }
  }
}

function setBackgroundInert(on) {
  const header = document.getElementById('app-shell-header');
  const main = document.getElementById('app-shell-main');
  if (header) header.inert = !!on;
  if (main) main.inert = !!on;
  if (document.body) document.body.classList.toggle('modal-open', !!on);
}

function openModal(id, opts = {}) {
  const modal = document.getElementById(id);
  if (!modal) return;
  if (activeModalState && activeModalState.id !== id) {
    closeModal(activeModalState.id, true);
  }
  const opener = document.activeElement instanceof HTMLElement ? document.activeElement : null;
  modal.style.display = 'flex';
  setBackgroundInert(true);
  const onBackdropClick = (e) => {
    if (e.target === modal) closeModal(id);
  };
  modal.addEventListener('click', onBackdropClick);
  activeModalState = {
    id,
    modal,
    opener,
    onClose: typeof opts.onClose === 'function' ? opts.onClose : null,
    onBackdropClick,
  };
  const focusTarget = opts.initialFocusId ? document.getElementById(opts.initialFocusId) : null;
  if (focusTarget && typeof focusTarget.focus === 'function') {
    focusTarget.focus();
  } else {
    const focusables = modalFocusableNodes(modal);
    if (focusables.length > 0) focusables[0].focus();
  }
}

function closeModal(id, skipCallback) {
  const modal = document.getElementById(id);
  if (modal) modal.style.display = 'none';
  if (!activeModalState || activeModalState.id !== id) return;
  const { opener, onClose, onBackdropClick } = activeModalState;
  if (modal && onBackdropClick) modal.removeEventListener('click', onBackdropClick);
  activeModalState = null;
  setBackgroundInert(false);
  if (!skipCallback && onClose) onClose();
  if (opener && document.contains(opener) && typeof opener.focus === 'function') {
    opener.focus();
  }
}

document.addEventListener('keydown', handleModalKeydown);

const shellStatusState = {
  listening: true,
  usedSlots: 0,
  maxSlots: 16,
  reconnecting: false,
};

function updateShellStatus(patch) {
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

const OFFLINE_POLL_MS = 3000;

let offlinePollingTimer = null;
let isOffline = false;
let locationBeforeOffline = null;
let offlineSince = 0;

function showOffline() {
  if (isOffline) return;
  isOffline = true;
  if (typeof stopSSE === 'function') stopSSE();
  locationBeforeOffline = window.location.pathname + window.location.search;
  offlineSince = Date.now();
  renderOfflineCopy();
  showView('view-offline');
  startOfflinePolling();
}

function startOfflinePolling() {
  stopOfflinePolling();
  offlinePollingTimer = setInterval(pollWhileOffline, OFFLINE_POLL_MS);
}

async function pollWhileOffline() {
  renderOfflineCopy();
  try {
    const r = await fetch('/api/status', { signal: AbortSignal.timeout(OFFLINE_POLL_MS) });
    if (r.ok && isOffline) await reconnectAfterOffline();
  } catch (e) {}
}

async function reconnectAfterOffline() {
  stopOfflinePolling();
  isOffline = false;
  const restoreLocation = locationBeforeOffline || '/dashboard';
  locationBeforeOffline = null;
  window.history.replaceState({}, '', restoreLocation);
  const reloading = typeof updatesReloadIfRestarted === 'function' && await updatesReloadIfRestarted();
  if (!reloading) route();
}

function offlineCopy() {
  const restarting = typeof updatesRestartPending === 'function' && updatesRestartPending();
  return restarting ? updatesRestartCopy(Date.now() - offlineSince) : ordinaryOfflineCopy();
}

function ordinaryOfflineCopy() {
  return { title: t('offline.title'), message: t('offline.message'), hint: t('offline.hint') };
}

function renderOfflineCopy() {
  const copy = offlineCopy();
  setText('offline-title', copy.title);
  setText('offline-message', copy.message);
  setText('offline-hint', copy.hint);
}

function patchText(el, text) {
  if (el && el.textContent !== text) el.textContent = text;
}

function setText(id, text) {
  patchText(document.getElementById(id), text);
}

function patchDisplay(el, display) {
  if (el && el.style.display !== display) el.style.display = display;
}

// Write markup only when it changed, avoiding unnecessary DOM rebuilds and
// preventing animated SVG icons from restarting on every poll/SSE tick.
function setHTML(el, html) {
  if (!el || el.__html === html) return;
  el.__html = html;
  el.innerHTML = html;
}

function stopOfflinePolling() {
  if (offlinePollingTimer) {
    clearInterval(offlinePollingTimer);
    offlinePollingTimer = null;
  }
}

const ALL_VIEWS = ['view-offline', 'view-dashboard', 'view-settings', 'view-debug', 'view-diagnostics', 'view-donate'];
const TAB_VIEW_MAP = {
  'view-dashboard': 'tab-dashboard',
  'view-settings': 'tab-settings',
  'view-debug': 'tab-debug',
  'view-diagnostics': 'tab-diagnostics',
};

const viewRegistry = new Map();
let activeViewId = null;
let pendingLeaveAction = null;

function registerView(id, hooks) {
  viewRegistry.set(id, Object.assign({ enter: null, leave: null, canLeave: null, discard: null }, hooks || {}));
}

function updateShellChrome(viewId) {
  const header = document.getElementById('app-shell-header');
  if (header) header.hidden = (viewId === 'view-offline');

  const activeTabId = TAB_VIEW_MAP[viewId] || null;
  const tabs = document.querySelectorAll('.shell-tabs [role="tab"]');
  tabs.forEach((tab, idx) => {
    const selected = tab.id === activeTabId;
    tab.setAttribute('aria-selected', selected ? 'true' : 'false');
    tab.setAttribute('tabindex', selected || (!activeTabId && idx === 0) ? '0' : '-1');
  });

  const support = document.getElementById('nav-support');
  if (support) {
    const isSupport = viewId === 'view-donate';
    support.classList.toggle('is-active', isSupport);
    if (isSupport) support.setAttribute('aria-current', 'page');
    else support.removeAttribute('aria-current');
  }
}

function showView(id) {
  if (activeViewId && activeViewId !== id) {
    const prevHooks = viewRegistry.get(activeViewId);
    if (prevHooks && typeof prevHooks.leave === 'function') prevHooks.leave();
  }
  ALL_VIEWS.forEach(v => {
    const el = document.getElementById(v);
    if (el) el.style.display = v === id ? '' : 'none';
  });
  activeViewId = id;
  updateShellChrome(id);
}

function checkCanLeaveActiveView(proceed, onStay) {
  if (!activeViewId) {
    proceed();
    return;
  }
  const hooks = viewRegistry.get(activeViewId);
  if (!hooks || typeof hooks.canLeave !== 'function' || hooks.canLeave()) {
    proceed();
    return;
  }
  pendingLeaveAction = () => {
    if (typeof hooks.discard === 'function') hooks.discard();
    proceed();
  };
  openModal('leave-guard-modal', {
    initialFocusId: 'leave-modal-stay',
    onClose: () => {
      pendingLeaveAction = null;
      if (typeof onStay === 'function') onStay();
    },
  });
}

function navigate(path, onProceed) {
  if (path === window.location.pathname) {
    if (path === '/dashboard') {
      const sec = document.getElementById('pair-request-section');
      if (sec && sec.style.display !== 'none') {
        sec.scrollIntoView({ behavior: preferredScrollBehavior(), block: 'start' });
      }
    }
    if (typeof onProceed === 'function') onProceed();
    return;
  }
  checkCanLeaveActiveView(() => {
    window.history.pushState({}, '', path);
    route();
    if (typeof onProceed === 'function') onProceed();
  });
}

function enterView(id) {
  showView(id);
  const hooks = viewRegistry.get(id);
  if (hooks && typeof hooks.enter === 'function') hooks.enter();
}

function route() {
  const path = window.location.pathname;

  if (path === '/settings') {
    enterView('view-settings');
  } else if (path === '/debug') {
    enterView('view-debug');
  } else if (path === '/diagnostics' || path === '/logs') {
    if (path === '/logs') window.history.replaceState({}, '', '/diagnostics');
    enterView('view-diagnostics');
  } else if (path === '/support' || path === '/donate') {
    if (path === '/donate') window.history.replaceState({}, '', '/support');
    enterView('view-donate');
  } else {
    if (path !== '/dashboard') window.history.replaceState({}, '', '/dashboard');
    enterView('view-dashboard');
  }
}

function wireShellNav() {
  const tablist = document.querySelector('.shell-tabs');
  if (tablist) {
    const tabs = Array.from(tablist.querySelectorAll('[role="tab"]'));
    tabs.forEach(tab => {
      tab.addEventListener('click', () => {
        const dest = tab.getAttribute('data-route') || '/dashboard';
        navigate(dest);
      });
    });
    tablist.addEventListener('keydown', e => {
      const curIdx = tabs.indexOf(document.activeElement);
      if (curIdx < 0) return;
      let nextIdx = -1;
      if (e.key === 'ArrowRight') nextIdx = (curIdx + 1) % tabs.length;
      else if (e.key === 'ArrowLeft') nextIdx = (curIdx - 1 + tabs.length) % tabs.length;
      else if (e.key === 'Home') nextIdx = 0;
      else if (e.key === 'End') nextIdx = tabs.length - 1;
      if (nextIdx < 0) return;
      e.preventDefault();
      const target = tabs[nextIdx];
      const dest = target.getAttribute('data-route') || '/dashboard';
      navigate(dest, () => target.focus());
    });
  }

  document.addEventListener('click', (e) => {
    if (e.defaultPrevented || e.button !== 0 || e.metaKey || e.ctrlKey || e.shiftKey || e.altKey) {
      return;
    }
    const link = e.target.closest('a[data-nav]');
    if (!link) return;
    const dest = link.getAttribute('data-nav');
    if (!dest) return;
    e.preventDefault();
    navigate(dest);
  });

  const stayBtn = document.getElementById('leave-modal-stay');
  const discardBtn = document.getElementById('leave-modal-discard');
  if (stayBtn) stayBtn.addEventListener('click', () => closeModal('leave-guard-modal'));
  if (discardBtn) {
    discardBtn.addEventListener('click', () => {
      const action = pendingLeaveAction;
      pendingLeaveAction = null;
      closeModal('leave-guard-modal', true);
      if (action) action();
    });
  }
}

const ESC_HTML_MAP = {
  '&': '&amp;',
  '<': '&lt;',
  '>': '&gt;',
  '"': '&quot;',
  "'": '&#39;',
};

function esc(s) {
  if (s === null || s === undefined) return '';
  return String(s).replace(/[&<>"']/g, ch => ESC_HTML_MAP[ch]);
}

async function getNetInfo() {
  try {
    const r = await fetch('/api/netinfo');
    if (!r.ok) return null;
    return await r.json();
  } catch (e) {
    return null;
  }
}

async function fetchNetInfo(containerId) {
  const d = await getNetInfo();
  if (d) renderNetInfoPanel(containerId, d);
}

function netInfoRow(label, value) {
  return '<div class="stat"><span class="label">' + esc(label) +
         '</span><span class="value">' + esc(value) + '</span></div>';
}

function netInfoStatusRow(label, value, toneClass) {
  const cls = toneClass ? ' ' + toneClass : '';
  return '<div class="stat"><span class="label">' + esc(label) +
         '</span><span class="value' + cls + '">' + esc(value) + '</span></div>';
}

function firewallStatusView(state) {
  if (state === 'configured') return { text: t('netinfo.fw.ok'), tone: 'tone-success' };
  if (state === 'wrong-profile') return { text: t('netinfo.fw.blocked'), tone: 'tone-warning' };
  if (state === 'missing') return { text: t('netinfo.fw.missing'), tone: 'tone-warning' };
  return { text: t('netinfo.unknown'), tone: '' };
}

function netCategoryLabel(cat) {
  if (cat === 'private') return t('netinfo.cat.private');
  if (cat === 'domain') return t('netinfo.cat.domain');
  if (cat === 'public') return t('netinfo.cat.public');
  return t('netinfo.unknown');
}

function renderNetInfoPanel(containerId, d) {
  const el = document.getElementById(containerId);
  if (!el || !d) return;
  const p = d.ports || {};
  const unknown = t('netinfo.unknown');
  const port = v => (v == null ? unknown : String(v));
  let html = '';
  html += netInfoRow(t('netinfo.ip'), d.lanIp || unknown);
  html += netInfoRow(t('netinfo.device'), d.device || unknown);
  html += netInfoRow(t('netinfo.category'), netCategoryLabel(d.category));
  if (d.firewall && d.firewall.supported) {
    const fwv = firewallStatusView(d.firewall.state);
    html += netInfoStatusRow(t('netinfo.firewall'), fwv.text, fwv.tone);
  }
  if (Array.isArray(d.interfaces)) {
    for (const f of d.interfaces) {
      const tag = f.physical ? '' : ' ' + t('netinfo.virtual');
      html += netInfoRow((f.name || unknown) + tag, f.ip || unknown);
    }
  }
  html += netInfoRow(t('netinfo.port.udp'), port(p.udp));
  html += netInfoRow(t('netinfo.port.screen'), port(p.screen));
  html += netInfoRow(t('netinfo.port.web'), port(p.web));
  html += netInfoRow(t('netinfo.port.client'), port(p.client));
  html += netInfoRow(t('netinfo.port.discovery'), port(p.discovery));
  html += netInfoRow(t('netinfo.port.mdns'), port(p.mdns));
  el.innerHTML = html;
}

function viewPathForId(viewId) {
  switch (viewId) {
    case 'view-settings':    return '/settings';
    case 'view-debug':       return '/debug';
    case 'view-diagnostics': return '/diagnostics';
    case 'view-donate':      return '/support';
    default:                 return '/dashboard';
  }
}

function handlePopstate() {
  const prevPath = activeViewId ? viewPathForId(activeViewId) : null;
  checkCanLeaveActiveView(
    () => route(),
    () => { if (prevPath) window.history.pushState({}, '', prevPath); }
  );
}

// Defer route() until the i18n catalog is loaded so init functions see
// translated strings on first paint, not raw keys.
function bootRoute() {
  syncThemeColorMeta();
  wireShellNav();
  if (window.i18n && typeof window.i18n.ready === 'function') {
    window.i18n.ready().then(() => {
      updateShellStatus();
      route();
    });
  } else {
    updateShellStatus();
    route();
  }
}

window.addEventListener('popstate', handlePopstate);
document.addEventListener('DOMContentLoaded', bootRoute);
