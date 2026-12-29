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

const modalStack = [];
let activeModalState = null;

function syncActiveModalState() {
  activeModalState = modalStack.length > 0 ? modalStack[modalStack.length - 1] : null;
}

function modalFocusableNodes(modal) {
  return Array.from(modal.querySelectorAll(MODAL_FOCUSABLE))
    .filter(el => el.offsetParent !== null);
}

function handleModalKeydown(e) {
  if (!activeModalState) return;
  const { modal, id, dismissible, onEscape } = activeModalState;
  if (e.key === 'Escape') {
    e.preventDefault();
    if (dismissible === false) {
      if (typeof onEscape === 'function') onEscape();
      return;
    }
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
  const existingIdx = modalStack.findIndex(entry => entry.id === id);
  if (existingIdx >= 0) {
    const [existing] = modalStack.splice(existingIdx, 1);
    if (existing.onBackdropClick) modal.removeEventListener('click', existing.onBackdropClick);
  }
  const opener = document.activeElement instanceof HTMLElement ? document.activeElement : null;
  const dismissible = opts.dismissible !== false;
  modal.style.display = 'flex';
  modal.style.zIndex = String(10000 + modalStack.length + 1);
  setBackgroundInert(true);
  const onBackdropClick = (e) => {
    if (e.target === modal && dismissible) closeModal(id);
  };
  modal.addEventListener('click', onBackdropClick);
  modalStack.push({
    id,
    modal,
    opener,
    dismissible,
    onEscape: typeof opts.onEscape === 'function' ? opts.onEscape : null,
    returnFocusSelector: typeof opts.returnFocusSelector === 'string' ? opts.returnFocusSelector : '',
    onClose: typeof opts.onClose === 'function' ? opts.onClose : null,
    onBackdropClick,
  });
  syncActiveModalState();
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
  if (modal) {
    modal.style.display = 'none';
    modal.style.zIndex = '';
  }
  const idx = modalStack.findIndex(entry => entry.id === id);
  if (idx < 0) return;
  const [entry] = modalStack.splice(idx, 1);
  if (modal && entry.onBackdropClick) modal.removeEventListener('click', entry.onBackdropClick);
  syncActiveModalState();
  if (modalStack.length === 0) setBackgroundInert(false);
  if (!skipCallback && entry.onClose) entry.onClose();
  if (modalStack.length > 0) {
    const top = modalStack[modalStack.length - 1];
    const focusables = modalFocusableNodes(top.modal);
    if (focusables.length > 0) focusables[0].focus();
    return;
  }
  if (entry.opener && document.contains(entry.opener) && typeof entry.opener.focus === 'function') {
    entry.opener.focus();
  } else if (entry.returnFocusSelector) {
    const fallback = document.querySelector(entry.returnFocusSelector);
    if (fallback && typeof fallback.focus === 'function') fallback.focus();
  }
}

function closeAllModals(skipCallback) {
  while (modalStack.length > 0) {
    closeModal(modalStack[modalStack.length - 1].id, skipCallback);
  }
}

// Compact ISO/IEC 18004 Byte-mode ECC-L QR SVG renderer (Versions 1..10, <= 271 bytes)
// using Dish QR tokens exclusively (zero raw hex literals).
function buildQrSvg(text, ariaLabel) {
  if (!text || typeof text !== 'string') return '';
  const data = typeof TextEncoder === 'function'
    ? Array.from(new TextEncoder().encode(text))
    : Array.from(text, c => c.charCodeAt(0) & 0xff);
  // Version specs for ECC-L: [totalCodewords, ecPerBlock, numBlocks, alignCenters]
  const SPECS = [
    null,
    [26, 7, 1, []],
    [44, 10, 1, [6, 18]],
    [70, 15, 1, [6, 22]],
    [100, 20, 1, [6, 26]],
    [134, 26, 1, [6, 30]],
    [172, 18, 2, [6, 34]],
    [196, 20, 2, [6, 22, 38]],
    [242, 24, 2, [6, 24, 42]],
    [292, 30, 2, [6, 26, 46]],
    [346, 18, 4, [6, 28, 50]],
  ];
  let ver = 0;
  for (let v = 1; v < SPECS.length; v++) {
    const cap = SPECS[v][0] - SPECS[v][1] * SPECS[v][2];
    const headerBytes = v >= 10 ? 3 : 2;
    if (data.length + headerBytes <= cap) { ver = v; break; }
  }
  if (!ver) return '';
  const [totalCw, ecPerBlock, numBlocks, align] = SPECS[ver];
  const dataCap = totalCw - ecPerBlock * numBlocks;

  // GF(256) with primitive poly 0x11D
  const gfExp = new Uint8Array(512);
  const gfLog = new Uint8Array(256);
  for (let i = 0, x = 1; i < 255; i++) {
    gfExp[i] = x; gfExp[i + 255] = x; gfLog[x] = i;
    x = (x << 1) ^ (x & 0x80 ? 0x11d : 0);
  }
  const gfMul = (a, b) => (a && b) ? gfExp[gfLog[a] + gfLog[b]] : 0;
  const rsGen = (deg) => {
    let g = [1];
    for (let i = 0; i < deg; i++) {
      const next = new Array(g.length + 1).fill(0);
      for (let j = 0; j < g.length; j++) {
        next[j] ^= g[j];
        next[j + 1] ^= gfMul(g[j], gfExp[i]);
      }
      g = next;
    }
    return g;
  };
  const rsEcc = (msg, deg) => {
    const gen = rsGen(deg);
    const out = new Array(deg).fill(0);
    for (let i = 0; i < msg.length; i++) {
      const f = msg[i] ^ out.shift();
      out.push(0);
      if (f) {
        for (let j = 0; j < deg; j++) out[j] ^= gfMul(gen[j + 1], f);
      }
    }
    return out;
  };

  // Encode Byte-mode bitstream
  const bits = [];
  const pushBits = (val, n) => { for (let i = n - 1; i >= 0; i--) bits.push((val >> i) & 1); };
  pushBits(0b0100, 4);
  pushBits(data.length, ver >= 10 ? 16 : 8);
  for (const b of data) pushBits(b, 8);
  const maxBits = dataCap * 8;
  pushBits(0, Math.min(4, maxBits - bits.length));
  while (bits.length % 8 !== 0) bits.push(0);
  const codewords = [];
  for (let i = 0; i < bits.length; i += 8) {
    let b = 0;
    for (let j = 0; j < 8; j++) b = (b << 1) | bits[i + j];
    codewords.push(b);
  }
  for (let p = 0; codewords.length < dataCap; p++) codewords.push(p & 1 ? 0x11 : 0xec);

  // Split blocks & interleave
  const shortLen = Math.floor(dataCap / numBlocks);
  const numLong = dataCap % numBlocks;
  const dataBlocks = [];
  const ecBlocks = [];
  for (let b = 0, off = 0; b < numBlocks; b++) {
    const len = shortLen + (b >= numBlocks - numLong ? 1 : 0);
    const blk = codewords.slice(off, off + len);
    off += len;
    dataBlocks.push(blk);
    ecBlocks.push(rsEcc(blk, ecPerBlock));
  }
  const stream = [];
  for (let i = 0; i < shortLen + 1; i++) {
    for (let b = 0; b < numBlocks; b++) if (i < dataBlocks[b].length) stream.push(dataBlocks[b][i]);
  }
  for (let i = 0; i < ecPerBlock; i++) {
    for (let b = 0; b < numBlocks; b++) stream.push(ecBlocks[b][i]);
  }

  const size = ver * 4 + 17;
  const grid = Array.from({ length: size }, () => new Int8Array(size));
  const func = Array.from({ length: size }, () => new Uint8Array(size));
  const setFunc = (r, c, v) => {
    if (r >= 0 && r < size && c >= 0 && c < size) { grid[r][c] = v ? 1 : 0; func[r][c] = 1; }
  };
  const finder = (r0, c0) => {
    for (let dr = -1; dr <= 7; dr++) {
      for (let dc = -1; dc <= 7; dc++) {
        const d = Math.max(Math.abs(dr - 3), Math.abs(dc - 3));
        setFunc(r0 + dr, c0 + dc, d === 0 || d === 1 || d === 3);
      }
    }
  };
  finder(0, 0); finder(0, size - 7); finder(size - 7, 0);
  for (let i = 8; i < size - 8; i++) { setFunc(6, i, (i & 1) === 0); setFunc(i, 6, (i & 1) === 0); }
  for (const r of align) {
    for (const c of align) {
      if (func[r][c]) continue;
      for (let dr = -2; dr <= 2; dr++) {
        for (let dc = -2; dc <= 2; dc++) {
          const d = Math.max(Math.abs(dr), Math.abs(dc));
          setFunc(r + dr, c + dc, d === 0 || d === 2);
        }
      }
    }
  }
  // Reserve format & version bits
  for (let i = 0; i < 9; i++) { setFunc(8, i, 0); setFunc(i, 8, 0); }
  for (let i = 0; i < 8; i++) { setFunc(8, size - 1 - i, 0); setFunc(size - 1 - i, 8, 0); }
  setFunc(size - 8, 8, 1);
  if (ver >= 7) {
    let rem = ver;
    for (let i = 0; i < 12; i++) rem = (rem << 1) ^ ((rem >>> 11) * 0x1f25);
    const vBits = (ver << 12) | rem;
    for (let i = 0; i < 18; i++) {
      const bit = (vBits >>> i) & 1;
      const a = size - 11 + (i % 3);
      const b = Math.floor(i / 3);
      setFunc(a, b, bit);
      setFunc(b, a, bit);
    }
  }

  // Place data bits (mask 0: (r + c) % 2 === 0)
  let bitIdx = 0;
  for (let col = size - 1; col >= 1; col -= 2) {
    if (col === 6) col = 5;
    const upward = ((col + 1) & 2) === 0;
    for (let step = 0; step < size; step++) {
      const r = upward ? size - 1 - step : step;
      for (let dx = 0; dx < 2; dx++) {
        const c = col - dx;
        if (func[r][c]) continue;
        const raw = bitIdx < stream.length * 8
          ? ((stream[bitIdx >> 3] >> (7 - (bitIdx & 7))) & 1)
          : 0;
        bitIdx++;
        grid[r][c] = raw ^ (((r + c) & 1) === 0 ? 1 : 0);
      }
    }
  }

  // Format info for ECC-L (01) + Mask 0 (000) -> 0b01000 -> BCH + XOR 0x5412 = 0x77C4
  const fmt = 0x77c4;
  for (let i = 0; i <= 5; i++) setFunc(8, i, (fmt >> i) & 1);
  setFunc(8, 7, (fmt >> 6) & 1); setFunc(8, 8, (fmt >> 7) & 1); setFunc(7, 8, (fmt >> 8) & 1);
  for (let i = 9; i < 15; i++) setFunc(14 - i, 8, (fmt >> i) & 1);
  for (let i = 0; i < 8; i++) setFunc(size - 1 - i, 8, (fmt >> i) & 1);
  for (let i = 8; i < 15; i++) setFunc(8, size - 15 + i, (fmt >> i) & 1);
  setFunc(size - 8, 8, 1);

  const q = 4;
  const total = size + q * 2;
  let d = '';
  for (let r = 0; r < size; r++) {
    for (let c = 0; c < size; c++) {
      if (grid[r][c]) d += 'M' + (c + q) + ' ' + (r + q) + 'h1v1h-1z';
    }
  }
  const label = ariaLabel ? ' aria-label="' + esc(ariaLabel) + '"' : '';
  return '<svg class="pin-qr-svg" role="img"' + label + ' viewBox="0 0 ' + total + ' ' + total +
    '" shape-rendering="crispEdges">' +
    '<rect width="' + total + '" height="' + total + '" fill="var(--dish-qr-quiet-zone)"/>' +
    '<path d="' + d + '" fill="var(--dish-qr-module)"/></svg>';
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
  closeAllModals(true);
  if (typeof stopSSE === 'function') stopSSE();
  locationBeforeOffline = window.location.pathname + window.location.search + (window.location.hash || '');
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
  window.history.replaceState({ navIdx: currentNavIdx }, '', restoreLocation);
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
let currentNavIdx = 0;
let isHistoryReverting = false;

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
  const targetUrl = String(path || '/dashboard');
  const currentUrl = window.location.pathname + (window.location.search || '') + (window.location.hash || '');
  if (targetUrl === window.location.pathname || targetUrl === currentUrl) {
    if (window.location.pathname === '/dashboard') {
      const sec = document.getElementById('pair-request-section');
      if (sec && sec.style.display !== 'none') {
        sec.scrollIntoView({ behavior: preferredScrollBehavior(), block: 'start' });
      }
    }
    if (typeof onProceed === 'function') onProceed();
    return;
  }
  checkCanLeaveActiveView(() => {
    currentNavIdx += 1;
    window.history.pushState({ navIdx: currentNavIdx }, '', targetUrl);
    route();
    if (typeof window.scrollTo === 'function') window.scrollTo(0, 0);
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
  const suffix = (window.location.search || '') + (window.location.hash || '');

  if (path === '/settings') {
    enterView('view-settings');
  } else if (path === '/debug') {
    enterView('view-debug');
  } else if (path === '/diagnostics' || path === '/logs') {
    if (path === '/logs') {
      window.history.replaceState({ navIdx: currentNavIdx }, '', '/diagnostics' + suffix);
    }
    enterView('view-diagnostics');
  } else if (path === '/support' || path === '/donate') {
    if (path === '/donate') {
      window.history.replaceState({ navIdx: currentNavIdx }, '', '/support' + suffix);
    }
    enterView('view-donate');
  } else {
    if (path !== '/dashboard') {
      window.history.replaceState({ navIdx: currentNavIdx }, '', '/dashboard' + suffix);
    }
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
      if (e.key === 'Enter' || e.key === ' ') {
        e.preventDefault();
        const target = tabs[curIdx];
        const dest = target.getAttribute('data-route') || '/dashboard';
        navigate(dest, () => target.focus());
        return;
      }
      let nextIdx = -1;
      if (e.key === 'ArrowRight') nextIdx = (curIdx + 1) % tabs.length;
      else if (e.key === 'ArrowLeft') nextIdx = (curIdx - 1 + tabs.length) % tabs.length;
      else if (e.key === 'Home') nextIdx = 0;
      else if (e.key === 'End') nextIdx = tabs.length - 1;
      if (nextIdx < 0) return;
      e.preventDefault();
      tabs.forEach((tab, idx) => tab.setAttribute('tabindex', idx === nextIdx ? '0' : '-1'));
      tabs[nextIdx].focus();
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

function handlePopstate(e) {
  if (isHistoryReverting) {
    isHistoryReverting = false;
    return;
  }
  const targetIdx = (e && e.state && typeof e.state.navIdx === 'number') ? e.state.navIdx : 0;
  const revertHistory = () => {
    if (currentNavIdx !== targetIdx && typeof window.history.go === 'function') {
      isHistoryReverting = true;
      window.history.go(currentNavIdx - targetIdx);
    }
  };
  if (modalStack.length > 0) {
    const top = modalStack[modalStack.length - 1];
    if (top.dismissible !== false) closeModal(top.id);
    revertHistory();
    return;
  }
  checkCanLeaveActiveView(
    () => {
      currentNavIdx = targetIdx;
      route();
      if (typeof window.scrollTo === 'function') window.scrollTo(0, 0);
    },
    revertHistory
  );
}

// Defer route() until the i18n catalog is loaded so init functions see
// translated strings on first paint, not raw keys.
function bootRoute() {
  if (!window.history.state || typeof window.history.state.navIdx !== 'number') {
    const loc = window.location.pathname + (window.location.search || '') + (window.location.hash || '');
    window.history.replaceState({ navIdx: 0 }, '', loc);
    currentNavIdx = 0;
  } else {
    currentNavIdx = window.history.state.navIdx;
  }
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
