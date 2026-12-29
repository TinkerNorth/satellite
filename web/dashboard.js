let eventSource = null;
let ssePausedWhileHidden = false;
let dashboardActive = false;
let lastPinState = null;
let lastPairRequests = null;
let deviceListRenderQueued = false;

// Disable a button and swap its contents for a spinner (+ optional label).
// Returns a restorer to call once the request settles.
function setButtonLoading(btn, label) {
  if (!btn) return function () {};
  const prevHTML     = btn.innerHTML;
  const prevDisabled = btn.disabled;
  const prevAria     = btn.getAttribute('aria-busy');
  btn.disabled = true;
  btn.setAttribute('aria-busy', 'true');
  const size = btn.classList.contains('btn-icon') ? 12 : 14;
  btn.innerHTML = buttonLoaderHTML(size, label);
  return function restore() {
    btn.innerHTML = prevHTML;
    btn.disabled  = prevDisabled;
    if (prevAria === null) btn.removeAttribute('aria-busy');
    else                   btn.setAttribute('aria-busy', prevAria);
  };
}

// Map the server's wire `state` strings (mirrors core/types.h) to chip text.
// "linking" is never surfaced today (the handshake is synchronous) but is kept
// for forward-compat.
function deviceLinkStateLabel(key) {
  switch (key) {
    case 'linking':       return t('device.state.connecting');
    case 'active':        return t('device.state.online');
    case 'notResponding': return t('device.state.notresponding');
    case 'paired':
    default:              return t('device.state.paired');
  }
}

const DEVICE_LINK_STATE_ICON = {
  paired:        'dish.svg',
  linking:       'dish-scanning-animated.svg',
  active:        'dish-receiving-animated.svg',
  notResponding: 'dish-off.svg',
};

// The server stamps "live", "detached", "disabled" (every presentation that
// takes input disabled in Windows) and "failed" (a pad its backend refused);
// the transient cases are enumerated for when SessionService threads them
// through.
function controllerStateLabel(key) {
  switch (key) {
    case 'source':       return t('controller.state.detected');
    case 'registering':
    case 'allocating':   return t('controller.state.mounting');
    case 'detached':     return t('controller.state.unmounting');
    case 'failed':       return t('controller.state.blocked');
    case 'disabled':     return t('controller.state.disabled');
    case 'live':
    case 'quiet':
    default:             return t('controller.state.mounted');
  }
}

// A presentation its host disabled while the controller still works, or its
// audio function (disabledInWindows in /api/connections).
function controllerNoteLabel(part) {
  switch (part) {
    case 'hid':    return t('controller.note.hid-disabled');
    case 'xinput': return t('controller.note.xinput-disabled');
    case 'audio':  return t('controller.note.audio-disabled');
    default:       return '';
  }
}

function controllerNotes(ctrl) {
  return (ctrl.disabledInWindows || [])
    .map(controllerNoteLabel)
    .filter(Boolean)
    .map(text => ` · <span class="ctrl-state state-disabled">${esc(text)}</span>`)
    .join('');
}

// A pad its host disabled (Device Manager) still exists, so it is neither the
// healthy dot nor the failed one.
function controllerDotClass(ok, stateKey) {
  if (stateKey === 'disabled') return 'warn';
  return ok ? 'ok' : 'err';
}

// Keyed by (backend.id, errorCode); a new server error code falls back to a
// generic message until an entry is added here. Commands and URLs stay
// verbatim (literal shell snippets, not copy).
function backendCopy(backendId) {
  if (backendId === 'vigem') {
    return {
      icon: 'img/icons/driver-kernel.svg',
      title: t('backend.vigem.title'),
      pipelineLabel: t('backend.vigem.pipeline-label'),
      flowLabel: t('backend.vigem.flow-label'),
      statusActive: t('backend.vigem.status.active'),
      statusIdle: t('backend.vigem.status.idle'),
      statusUnknown: t('backend.vigem.status.unknown'),
      errors: {
        DRIVER_MISSING: {
          title: t('backend.vigem.err.driver-missing.title'),
          body: t('backend.vigem.err.driver-missing.body'),
          steps: [
            { text: t('backend.vigem.err.driver-missing.step1'), url: 'https://github.com/TinkerNorth/satellite/releases/latest' },
            { text: t('backend.vigem.err.driver-missing.step2') },
            { text: t('backend.vigem.err.driver-missing.step3') },
            { text: t('backend.vigem.err.driver-missing.step4') },
          ],
        },
        BUS_OPEN_FAILED: {
          title: t('backend.vigem.err.bus-open-failed.title'),
          body: t('backend.vigem.err.bus-open-failed.body'),
          steps: [
            { text: t('backend.vigem.err.bus-open-failed.step1') },
            { text: t('backend.vigem.err.bus-open-failed.step2'), url: 'https://github.com/TinkerNorth/satellite/releases/latest' },
          ],
        },
      },
    };
  }
  if (backendId === 'hidmaestro') {
    return {
      icon: 'img/icons/driver-user.svg',
      title: t('backend.hidmaestro.title'),
      pipelineLabel: t('backend.hidmaestro.pipeline-label'),
      flowLabel: t('backend.hidmaestro.flow-label'),
      statusActive: t('backend.hidmaestro.status.active'),
      statusIdle: t('backend.hidmaestro.status.idle'),
      statusUnknown: t('backend.hidmaestro.status.unknown'),
      errors: {
        DRIVER_MISSING: {
          title: t('backend.hidmaestro.err.driver-missing.title'),
          body: t('backend.hidmaestro.err.driver-missing.body'),
          steps: [
            { text: t('backend.hidmaestro.err.driver-missing.step1'), url: 'https://github.com/TinkerNorth/satellite/releases/latest' },
            { text: t('backend.hidmaestro.err.driver-missing.step2') },
            { text: t('backend.hidmaestro.err.driver-missing.step3') },
          ],
        },
        HELPER_MISSING: {
          title: t('backend.hidmaestro.err.helper-missing.title'),
          body: t('backend.hidmaestro.err.helper-missing.body'),
          steps: [
            { text: t('backend.hidmaestro.err.helper-missing.step1'), url: 'https://github.com/TinkerNorth/satellite/releases/latest' },
            { text: t('backend.hidmaestro.err.helper-missing.step2') },
          ],
        },
      },
    };
  }
  if (backendId === 'machid') {
    return {
      icon: 'img/icons/driver-user.svg',
      title: t('backend.machid.title'),
      pipelineLabel: t('backend.machid.pipeline-label'),
      flowLabel: t('backend.machid.flow-label'),
      statusActive: t('backend.machid.status.active'),
      statusIdle: t('backend.machid.status.idle'),
      statusUnknown: t('backend.machid.status.unknown'),
      // No remediation table: an unentitled satellite reports the `none`
      // backend (panel hidden) instead of machid-with-errorCode, so machid
      // never surfaces in the unavailable panel.
      errors: {},
    };
  }
  if (backendId === 'uinput') {
    return {
      icon: 'img/icons/driver-kernel.svg',
      title: t('backend.uinput.title'),
      pipelineLabel: t('backend.uinput.pipeline-label'),
      flowLabel: t('backend.uinput.flow-label'),
      statusActive: t('backend.uinput.status.active'),
      statusIdle: t('backend.uinput.status.idle'),
      statusUnknown: t('backend.uinput.status.unknown'),
      errors: {
        DEVICE_MISSING: {
          title: t('backend.uinput.err.device-missing.title'),
          body: t('backend.uinput.err.device-missing.body'),
          steps: [
            { text: t('backend.uinput.err.device-missing.step1'), command: 'sudo modprobe uinput' },
            { text: t('backend.uinput.err.device-missing.step2'), command: "echo uinput | sudo tee /etc/modules-load.d/satellite.conf" },
            { text: t('backend.uinput.err.device-missing.step3') },
          ],
        },
        PERMISSION_DENIED: {
          title: t('backend.uinput.err.permission-denied.title'),
          body: t('backend.uinput.err.permission-denied.body'),
          steps: [
            { text: t('backend.uinput.err.permission-denied.step1'), command: "echo 'KERNEL==\"uinput\", GROUP=\"input\", MODE=\"0660\"' | sudo tee /etc/udev/rules.d/70-satellite-uinput.rules" },
            { text: t('backend.uinput.err.permission-denied.step2'), command: 'sudo udevadm control --reload-rules && sudo udevadm trigger' },
            { text: t('backend.uinput.err.permission-denied.step3'), command: 'sudo usermod -aG input "$USER"' },
            { text: t('backend.uinput.err.permission-denied.step4') },
          ],
        },
      },
    };
  }
  return {};
}

// Compat shim: debug.js indexes BACKEND_COPY[id] for pipeline labels + error
// titles. This Proxy yields live localised copy on demand.
const BACKEND_COPY = new Proxy({}, {
  get(_, backendId) {
    if (typeof backendId !== 'string') return undefined;
    return backendCopy(backendId);
  },
});

// Motion (IMU) states derived from motionCapable/motionActive/motionSink:
//   na     no IMU (e.g. Xbox pad)
//   ready  IMU present + advertised, no packet yet
//   on     streaming and reaching the virtual gamepad
//   nosink streaming, but the virtual device has no IMU surface to receive it
function motionCopy(id) {
  switch (id) {
    case 'ready':
      return { cls: 'motion-ready', text: t('motion.ready.text'),  title: t('motion.ready.title') };
    case 'on':
      return { cls: 'motion-on',    text: t('motion.on.text'),     title: t('motion.on.title') };
    case 'nosink':
      return { cls: 'motion-nosink', text: t('motion.nosink.text'), title: t('motion.nosink.title') };
    case 'na':
    default:
      return { cls: 'motion-na',    text: t('motion.na.text'),     title: t('motion.na.title') };
  }
}

function motionStateId(ctrl) {
  if (!ctrl.motionCapable) return 'na';
  if (!ctrl.motionActive) return 'ready';
  return ctrl.motionSink ? 'on' : 'nosink';
}

// Status drives the charging icons; otherwise level picks a rung of the
// charge ladder (mirrors the battery asset USAGE.md).
function batteryIconFile(b, lvl) {
  if (b.status === 'charging') return 'battery-charging-animated.svg';
  if (b.status === 'wired')    return 'battery-charging.svg';
  if (b.status === 'full')     return 'battery-full.svg';
  if (lvl === null)            return 'battery.svg';
  if (lvl <= 0)                return 'battery-empty.svg';
  if (lvl >= 90)               return 'battery-full.svg';
  if (lvl >= 60)               return 'battery-high.svg';
  if (lvl >= 35)               return 'battery-mid.svg';
  if (lvl >= 15)               return 'battery-low.svg';
  return 'battery-critical.svg';
}

// Derived from ctrl.battery ({ level: 0..100|null, status } or null). The
// client reports the lower of its own device battery and the controller's
// battery, so the chip can show the phone's charge when it is the lower one.
function batteryChip(ctrl) {
  const b = ctrl.battery;
  if (!b) {
    return {
      cls: 'battery-na',
      text: t('battery.na.text'),
      title: t('battery.na.title'),
      icon: 'battery.svg',
    };
  }
  const lvl = (typeof b.level === 'number') ? b.level : null;
  const pct = (lvl === null) ? '-' : lvl + '%';

  let cls = 'battery-ok';
  if (b.status === 'charging') {
    cls = 'battery-charging';
  } else if (lvl !== null && lvl < 10) {
    cls = 'battery-crit';
  } else if (lvl !== null && lvl < 20) {
    cls = 'battery-low';
  }

  let text, title;
  switch (b.status) {
    case 'charging':
      text  = t('battery.charging.text',  [pct]);
      title = t('battery.charging.title', [pct]);
      break;
    case 'full':
      text  = t('battery.full.text', [lvl === null ? t('battery.full.label') : pct]);
      title = t('battery.full.title');
      break;
    case 'wired':
      text  = (lvl === null) ? t('battery.wired.ac.text') : t('battery.wired.text', [pct]);
      title = t('battery.wired.title');
      break;
    case 'discharging':
      text  = t('battery.discharging.text',  [pct]);
      title = t('battery.discharging.title', [pct]);
      break;
    default:
      text  = t('battery.unknown.text',  [pct]);
      title = t('battery.unknown.title', [pct]);
  }
  return { cls, text, title, icon: batteryIconFile(b, lvl) };
}

// Virtual controller types that carry a touchpad surface (HIDMaestro and
// uinput route DualSense touch; the PlayStation family is the DualShock 4).
const TOUCHPAD_SURFACE_TYPES = new Set(['playstation', 'dualsense', 'dualsenseedge']);

// Derived from touchpadActive, controllerType, and touchpadMode (client-owned;
// the dashboard only mirrors it).
function touchpadChip(ctrl) {
  const mode = ctrl.touchpadMode || 'ds4';
  if (mode === 'off') {
    return { cls: 'touchpad-off', text: t('touchpad.off.text'), title: t('touchpad.off.title') };
  }
  // "Pad" mode needs a virtual touchpad surface, which only exists on a
  // DualShock 4 or DualSense; flag the mismatch otherwise.
  if (mode === 'ds4' && !TOUCHPAD_SURFACE_TYPES.has(ctrl.controllerType || 'xbox')) {
    return { cls: 'touchpad-nosurface', text: t('touchpad.nosurface.text'), title: t('touchpad.nosurface.title') };
  }
  const dest = (mode === 'mouse') ? t('touchpad.dest.mouse') : t('touchpad.dest.pad');
  const destLabel = (mode === 'mouse') ? t('touchpad.dest.mouse-long') : t('touchpad.dest.pad-long');
  if (!ctrl.touchpadActive) {
    return { cls: 'touchpad-ready', text: t('touchpad.ready.text', [dest]),
             title: t('touchpad.ready.title', [destLabel]) };
  }
  return { cls: 'touchpad-on', text: t('touchpad.on.text', [dest]),
           title: t('touchpad.on.title', [destLabel]) };
}

// Derived from ctrl.lightbarCapable (CAP_LIGHTBAR) and ctrl.lightbar (latest
// "#rrggbb", or null). `swatch` is a validated colour or null.
function lightbarChip(ctrl) {
  if (!ctrl.lightbarCapable) {
    return { cls: 'lightbar-na', text: t('lightbar.na.text'), swatch: null,
             title: t('lightbar.na.title') };
  }
  // Only trust a strict #rrggbb string into the swatch's style attribute.
  const raw = (typeof ctrl.lightbar === 'string') ? ctrl.lightbar : null;
  const colour = (raw && /^#[0-9a-f]{6}$/i.test(raw)) ? raw : null;
  if (!colour) {
    return { cls: 'lightbar-ready', text: t('lightbar.ready.text'), swatch: null,
             title: t('lightbar.ready.title') };
  }
  return { cls: 'lightbar-on', text: t('lightbar.on.text'), swatch: colour,
           title: t('lightbar.on.title', [colour.toUpperCase()]) };
}

let dashNoticeTimer = null;
// The Test button's lanes, in the order the server plans them; each is shown
// only when the controller's client claimed its cap (caps in /api/connections).
const TEST_LANES = [
  { lane: 'rumble', cap: 'rumble' },
  { lane: 'lightbar', cap: 'lightbar' },
  { lane: 'playerLeds', cap: 'playerLeds' },
  { lane: 'triggerEffects', cap: 'triggerEffects' },
];
const TEST_RESULT_MS = 6000;

// Per controller (connectionId:index), the last Test answer and when it lapses.
const testResults = new Map();
let lastConnections = null;

function testKey(connId, idx) { return connId + ':' + idx; }

function laneLabel(lane) { return t('controllers.lane.' + lane); }

function testChipsHtml(connId, idx) {
  const r = testResults.get(testKey(connId, idx));
  if (!r || Date.now() > r.until) return '';
  const sent = r.sent.map(l => `<span class="ctrl-test-chip test-sent" title="${esc(t('controllers.test.sent'))}">${esc(laneLabel(l))}</span>`);
  const skipped = r.skipped.map(l => `<span class="ctrl-test-chip test-skipped" title="${esc(t('controllers.test.skipped'))}">${esc(laneLabel(l))}</span>`);
  const error = r.error ? `<span class="ctrl-test-chip test-skipped">${esc(r.error)}</span>` : '';
  return `<div class="ctrl-test-result">${sent.join('')}${skipped.join('')}${error}</div>`;
}

function agoText(atMs) {
  const s = Math.max(0, Math.round((Date.now() - atMs) / 1000));
  if (s < 60) return t('controllers.ago.seconds', [s]);
  const m = Math.round(s / 60);
  if (m < 60) return t('controllers.ago.minutes', [m]);
  return t('controllers.ago.hours', [Math.round(m / 60)]);
}

function lastGameOutputText(ctrl) {
  const o = ctrl.lastGameOutput;
  if (!o || !o.kind) return t('controllers.last-from-game.none');
  return t('controllers.last-from-game', [laneLabel(o.kind), agoText(o.atMs)]);
}

async function testController(connId, idx, btn) {
  const restore = setButtonLoading(btn);
  const lanes = TEST_LANES.map(l => l.lane);
  const res = await apiPostQuiet('/api/connections/' + encodeURIComponent(connId) +
                                 '/controllers/' + idx + '/test', { lanes }, 5000);
  restore();
  const entry = { sent: [], skipped: [], error: '', until: Date.now() + TEST_RESULT_MS };
  if (res.ok) {
    entry.sent = res.data.sent || [];
    entry.skipped = res.data.skipped || [];
  } else {
    entry.error = apiErrorText(res, t('controllers.test.failed'));
  }
  testResults.set(testKey(connId, idx), entry);
  if (lastConnections) updateConnections(lastConnections);
  setTimeout(() => { if (lastConnections) updateConnections(lastConnections); }, TEST_RESULT_MS + 100);
}

function controllerInputText(ctrl) {
  const inp = ctrl && ctrl.input;
  if (inp && typeof inp.rateHz === 'number' && inp.rateHz > 0) {
    return t('controllers.input.active', [String(Math.round(inp.rateHz))]);
  }
  return t('controllers.input.idle');
}

async function unplugController(connId, idx, btn) {
  const restore = setButtonLoading(btn);
  const res = await api('/api/connections/' + encodeURIComponent(connId) +
                        '/controllers/' + idx, { method: 'DELETE' });
  restore();
  if (!res.ok) {
    showDashError(apiErrorText(res, t('controllers.unplug.failed')));
    return;
  }
  hideDashError();
}

function handleControllerListClick(e) {
  const unplugBtn = e.target.closest('[data-act="unplug-controller"]');
  if (unplugBtn) {
    unplugController(unplugBtn.getAttribute('data-conn-id') || '',
                     parseInt(unplugBtn.getAttribute('data-idx') || '0', 10), unplugBtn);
    return;
  }
  const btn = e.target.closest('[data-act="test-controller"]');
  if (!btn) return;
  testController(btn.getAttribute('data-conn-id') || '',
                 parseInt(btn.getAttribute('data-idx') || '0', 10), btn);
}

function showDashError(msg) {
  const el = document.getElementById('dash-notice');
  const txt = document.getElementById('dash-notice-text');
  if (!el || !txt) return;
  txt.textContent = msg;          // textContent: caller strings are untrusted
  el.classList.add('show');
  if (dashNoticeTimer) clearTimeout(dashNoticeTimer);
  dashNoticeTimer = setTimeout(hideDashError, 8000);
}
function hideDashError() {
  const el = document.getElementById('dash-notice');
  if (el) el.classList.remove('show');
  if (dashNoticeTimer) { clearTimeout(dashNoticeTimer); dashNoticeTimer = null; }
}

function apiErrorText(res, fallback) {
  if (res && res.status === 0) return fallback + ': ' + t('connections.err.server-unreachable') + '.';
  const detail = (res && res.data && res.data.error) ? res.data.error : null;
  return detail ? fallback + ': ' + detail + '.' : fallback + '.';
}

// Pending Forget confirmation modal state.
let pendingForgetDevice = null;

function openForgetDeviceModal(id, name, isLive, triggerBtn) {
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
  if (target && target.id) {
    removeDevice(target.id, target.triggerBtn);
  }
}

// initDashboard() runs on every nav to /dashboard, but the elements it binds
// are static, so attach their listeners exactly once.
let dashboardListenersWired = false;

function initDashboard() {
  hideDashError();
  if (!dashboardListenersWired) {
    const closeBtn = document.getElementById('dash-notice-close');
    if (closeBtn) closeBtn.addEventListener('click', hideDashError);
    const devList = document.getElementById('device-list');
    if (devList) devList.addEventListener('click', handleDeviceListClick);
    const ctrlList = document.getElementById('controller-list');
    if (ctrlList) {
      ctrlList.addEventListener('click', handleControllerListClick);
      ctrlList.addEventListener('error', (e) => {
        const img = e.target;
        if (img && img.tagName === 'IMG' && img.classList.contains('ctrl-type-icon') &&
            !img.dataset.fallbackApplied) {
          img.dataset.fallbackApplied = '1';
          img.src = 'img/icons/gamepad_outline.svg';
        }
      }, true);
    }
    const pairList = document.getElementById('pair-request-list');
    if (pairList) pairList.addEventListener('click', handlePairRequestClick);
    const driverActs = document.getElementById('driver-banner-actions');
    if (driverActs) driverActs.addEventListener('click', handleDriverBannerClick);
    const guideToggle = document.getElementById('backend-guide-toggle');
    if (guideToggle) guideToggle.addEventListener('click', toggleBackendGuide);
    const guideEl = document.getElementById('backend-guide');
    if (guideEl) guideEl.addEventListener('click', handleBackendGuideClick);
    document.addEventListener('keydown', (e) => {
      if (e.key === 'Escape' && backendGuideOpen &&
          (typeof modalStack === 'undefined' || modalStack.length === 0)) {
        toggleBackendGuide();
      }
    });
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
    const copyLanBtn = document.getElementById('btn-copy-lan');
    if (copyLanBtn) {
      copyLanBtn.addEventListener('click', () => {
        const lan = document.getElementById('host-lan-address');
        const addr = lan ? lan.textContent.trim() : '';
        if (addr && addr !== '-') copyTextWithFeedback(addr, t('dashboard.host.lan-copied'));
      });
    }
    const forgetCancel = document.getElementById('forget-modal-cancel');
    if (forgetCancel) forgetCancel.addEventListener('click', () => closeModal('forget-device-modal'));
    const forgetConfirm = document.getElementById('forget-modal-confirm');
    if (forgetConfirm) forgetConfirm.addEventListener('click', confirmForgetDevice);
    const stopBtn = document.getElementById('screen-stop');
    if (stopBtn) stopBtn.addEventListener('click', stopScreen);
    const restoreBtn = document.getElementById('screen-restore-displays');
    if (restoreBtn) restoreBtn.addEventListener('click', restorePhysicalDisplays);
    dashboardListenersWired = true;
  }
  dashboardActive = true;
  ensureSSE();
  renderScreenSection();
  if (lastConnections) updateConnections(lastConnections);
  if (g_lastDevices) renderDeviceList();
  if (lastPinState) updatePinPanel(lastPinState);
  if (lastPairRequests) updatePairRequests(lastPairRequests);
  if (lastPrimaryBackend || lastBackends) {
    renderBackendAlert(lastPrimaryBackend);
    renderDriverBanner();
  }
  loadDevices();
  checkBackendStatus();
  startDriverPolling();
  dashRenderNetWarning();
}

function leaveDashboard() {
  dashboardActive = false;
  stopDriverPolling();
}

let driverPollTimer = null;
const DRIVER_POLL_MS = 15000;

function startDriverPolling() {
  if (driverPollTimer || !dashboardActive || document.hidden) return;
  driverPollTimer = setInterval(() => {
    if (!dashboardActive || document.hidden) return;
    checkBackendStatus();
  }, DRIVER_POLL_MS);
}

function stopDriverPolling() {
  if (driverPollTimer) {
    clearInterval(driverPollTimer);
    driverPollTimer = null;
  }
}

function scheduleDeviceListRender() {
  if (!dashboardActive || deviceListRenderQueued) return;
  deviceListRenderQueued = true;
  queueMicrotask(() => {
    deviceListRenderQueued = false;
    if (dashboardActive) renderDeviceList();
  });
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

// Shows the bar loader while the live stream reconnects, so the dashboard
// doesn't silently go stale. Mounts lazily on first need.
function setSseReconnecting(on) {
  if (typeof updateShellStatus === 'function') {
    updateShellStatus({ reconnecting: !!on });
  }
  const slot = document.getElementById('dashboard-sse-reconnect');
  if (!slot) return;
  if (on) {
    if (!slot.firstElementChild) slot.innerHTML = barSVG(240);
    slot.hidden = false;
  } else {
    slot.hidden = true;
  }
}

function startSSE() {
  stopSSE();
  if (document.hidden) {
    ssePausedWhileHidden = true;
    return;
  }
  ssePausedWhileHidden = false;
  eventSource = new EventSource('/api/events');

  // Any successful delivery means the stream recovered; clear the bar.
  const onAnyMessage = () => setSseReconnecting(false);

  eventSource.addEventListener('status', (e) => {
    onAnyMessage();
    try {
      const d = JSON.parse(e.data);
      updateStatus(d);
    } catch (err) { /* ignore */ }
  });

  eventSource.addEventListener('connections', (e) => {
    onAnyMessage();
    try {
      const d = JSON.parse(e.data);
      g_lastConnections = d;
      updateConnections(d);
      scheduleDeviceListRender();
      window.__activeConnectionCount = (d.connections || []).length;
    } catch (err) { /* ignore */ }
  });

  // The device list needs both this and `connections` to render one row each.
  // Coalesce both events from the same SSE frame into one DOM render.
  eventSource.addEventListener('devices', (e) => {
    onAnyMessage();
    try {
      g_lastDevices = JSON.parse(e.data);
      scheduleDeviceListRender();
    } catch (err) { /* ignore */ }
  });

  eventSource.addEventListener('update', (e) => {
    onAnyMessage();
    try {
      const d = JSON.parse(e.data);
      if (typeof updatesHandleSSE === 'function') updatesHandleSSE(d);
    } catch (err) { /* ignore */ }
  });

  eventSource.addEventListener('screen', (e) => {
    onAnyMessage();
    try {
      updateScreen(JSON.parse(e.data));
    } catch (err) { /* ignore */ }
  });

  eventSource.addEventListener('pin', (e) => {
    onAnyMessage();
    try {
      const d = JSON.parse(e.data);
      updatePinPanel(d);
    } catch (err) { /* ignore */ }
  });

  eventSource.addEventListener('pairRequests', (e) => {
    onAnyMessage();
    try {
      const d = JSON.parse(e.data);
      updatePairRequests(d);
    } catch (err) { /* ignore */ }
  });

  eventSource.onerror = () => {
    stopSSE();
    // Distinguish a transient SSE glitch from a truly unreachable server.
    fetch('/api/status', { signal: AbortSignal.timeout(3000) })
      .then(r => {
        if (r.ok) {
          setSseReconnecting(true);
          setTimeout(startSSE, 2000);
        } else {
          setSseReconnecting(false);
          showOffline();
        }
      })
      .catch(() => {
        setSseReconnecting(false);
        showOffline();
      });
  };

  poll();
}

function stopSSE() {
  if (eventSource) { eventSource.close(); eventSource = null; }
}

function ensureSSE() {
  if (!eventSource) startSSE();
}

function onSseVisibilityChange() {
  if (document.hidden) {
    stopDriverPolling();
    pauseSSE();
  } else {
    resumeSSE();
    if (dashboardActive) startDriverPolling();
  }
}

function pauseSSE() {
  if (!eventSource) return;
  stopSSE();
  ssePausedWhileHidden = true;
}

function resumeSSE() {
  if (!ssePausedWhileHidden || isOffline) return;
  startSSE();
  if (typeof updatesFetch === 'function') updatesFetch();
}

document.addEventListener('visibilitychange', onSseVisibilityChange);

function updateStatus(d) {
  if (typeof updateShellStatus === 'function' && typeof d.listening === 'boolean') {
    updateShellStatus({ listening: d.listening });
  }
  if (d.backend) {
    updateBackendPanel(d.backend, d.backendAvailable);
  }
}

function updateSlotMeter(usedSlots, maxSlots) {
  const cap = maxSlots || 16;
  const used = Math.max(0, Math.min(cap, usedSlots || 0));
  if (typeof updateShellStatus === 'function') {
    updateShellStatus({ usedSlots: used, maxSlots: cap });
  }
  if (!dashboardActive) return;
  const label = used + ' / ' + cap;
  const countEl = document.getElementById('controller-count');
  patchText(countEl, label);
  const meterEl = document.getElementById('controller-slot-meter');
  const fillEl = document.getElementById('controller-slot-meter-fill');
  if (meterEl) {
    const usedStr = String(used);
    const capStr = String(cap);
    if (meterEl.getAttribute('aria-valuenow') !== usedStr) meterEl.setAttribute('aria-valuenow', usedStr);
    if (meterEl.getAttribute('aria-valuemax') !== capStr) meterEl.setAttribute('aria-valuemax', capStr);
    if (meterEl.getAttribute('aria-valuetext') !== label) meterEl.setAttribute('aria-valuetext', label);
  }
  if (fillEl) {
    const width = (cap > 0 ? (used / cap) * 100 : 0) + '%';
    if (fillEl.style.width !== width) fillEl.style.width = width;
  }
}

function updateConnections(d) {
  lastConnections = d;
  if (!d.connections || d.connections.length === 0) {
    updateSlotMeter(0, (d && d.maxControllers) || 16);
    if (!dashboardActive) return;
    const ctrlEl = document.getElementById('controller-list');
    if (ctrlEl) setHTML(ctrlEl, '<p class="hint">' + esc(t('controllers.empty')) + '</p>');
    return;
  }

  updateSlotMeter(d.totalControllers || 0, d.maxControllers || 16);
  if (!dashboardActive) return;

  const ctrlEl = document.getElementById('controller-list');
  if (!ctrlEl) return;

  const allCtrls = [];
  d.connections.forEach(c => {
    c.controllers.forEach(ctrl => {
      allCtrls.push({ ...ctrl, deviceName: c.deviceName, connectionId: c.connectionId,
                      connState: c.state || 'active' });
    });
  });
  if (allCtrls.length === 0) {
    setHTML(ctrlEl, '<p class="hint">' + esc(t('controllers.empty')) + '</p>');
    return;
  }

  // Relative timestamps ("5s ago") are patched in-place after setHTML so a
  // ticking clock never invalidates the memoized HTML and rebuilds the list.
  setHTML(ctrlEl, allCtrls.map(ctrl => {
    // pluggedIn is adapter truth (a virtual device exists now), not an
    // inference from the serial number.
    const ok = ctrl.pluggedIn;
    const ctrlLabel = ctrl.controllerTypeLabel || 'Xbox';
    // Server-resolved; deriving an asset path from the wire type drifts off the artwork.
    const ctrlArt = ctrl.catalogSlug || 'xbox360';
    const m = motionCopy(motionStateId(ctrl));
    const bat = batteryChip(ctrl);
    const tp = touchpadChip(ctrl);
    const lb = lightbarChip(ctrl);
    // Falls back to live/failed since the server only stamps live/detached
    // today (see ControllerState in types.h).
    const stateKey = ctrl.state || (ok ? 'live' : 'failed');
    const stateText = controllerStateLabel(stateKey);
    const ctrlHeading = t('controllers.controller-num', [ctrl.controllerIndex]);
    const serialLabel = t('controllers.serial');
    const backendChip = ctrl.backend
      ? ` <span class="meta-chip meta-chip-primary" title="${esc(t('controllers.backend.tip', [ctrl.backend]))}">${esc(ctrl.backend)}</span>`
      : '';
    // A pad on a stalling connection is about to die with it; tag the row
    // so it can't masquerade as a healthy duplicate.
    const staleTag = ctrl.connState === 'notResponding'
      ? ` <span class="device-state state-notResponding">${esc(deviceLinkStateLabel('notResponding'))}</span>`
      : '';
    return `
    <div class="ctrl-item">
      <div class="ctrl-row">
        <img class="ctrl-type-icon" src="img/icons/ctrl-${esc(ctrlArt)}.svg" alt="${esc(ctrlLabel)}" title="${esc(ctrlLabel)}">
        <div class="ctrl-info">
          <span class="ctrl-name"><span class="ctrl-dot ${controllerDotClass(ok, stateKey)}"></span>${esc(ctrlHeading)} · ${esc(ctrlLabel)}${backendChip}${staleTag}</span>
          <span class="ctrl-meta">${esc(ctrl.deviceName)} · ${esc(serialLabel)} ${ctrl.serialNo} · <span class="ctrl-state state-${esc(stateKey)}">${esc(stateText)}</span>${controllerNotes(ctrl)}</span>
          <span class="ctrl-meta ctrl-input-rate"></span>
          <span class="ctrl-meta ctrl-last-output"></span>
          <div class="ctrl-test-row">
            <button class="btn btn-save btn-test" type="button" data-act="test-controller" data-conn-id="${esc(ctrl.connectionId)}" data-idx="${ctrl.controllerIndex}" title="${esc(t('controllers.test.hint'))}">${esc(t('controllers.test'))}</button>
            <button class="btn btn-undo btn-compact" type="button" data-act="unplug-controller" data-conn-id="${esc(ctrl.connectionId)}" data-idx="${ctrl.controllerIndex}">${esc(t('controllers.unplug'))}</button>
            ${testChipsHtml(ctrl.connectionId, ctrl.controllerIndex)}
          </div>
        </div>
      </div>
      <div class="ctrl-chips">
        <span class="ctrl-battery ${bat.cls}" title="${esc(bat.title)}"><img class="ctrl-battery-icon" src="img/icons/${esc(bat.icon)}" alt="">${esc(bat.text)}</span>
        <span class="ctrl-motion ${m.cls}" title="${esc(m.title)}">${esc(m.text)}</span>
        <span class="ctrl-touchpad ${tp.cls}" title="${esc(tp.title)}">${esc(tp.text)}</span>
        <span class="ctrl-lightbar ${lb.cls}" title="${esc(lb.title)}">${lb.swatch ? `<span class="lightbar-swatch" data-swatch="${esc(lb.swatch)}"></span>` : ''}${esc(lb.text)}</span>
      </div>
    </div>`;
  }).join(''));

  const swatchNodes = ctrlEl.querySelectorAll('.lightbar-swatch[data-swatch]');
  for (let i = 0; i < swatchNodes.length; i++) {
    const color = swatchNodes[i].getAttribute('data-swatch') || '';
    if (/^#[0-9a-f]{6}$/i.test(color) && swatchNodes[i].style.backgroundColor !== color) {
      swatchNodes[i].style.backgroundColor = color;
    }
  }

  const rateNodes = ctrlEl.querySelectorAll('.ctrl-input-rate');
  for (let i = 0; i < allCtrls.length && i < rateNodes.length; i++) {
    patchText(rateNodes[i], controllerInputText(allCtrls[i]));
  }
  const outputNodes = ctrlEl.querySelectorAll('.ctrl-last-output');
  for (let i = 0; i < allCtrls.length && i < outputNodes.length; i++) {
    patchText(outputNodes[i], lastGameOutputText(allCtrls[i]));
  }
}

async function poll() {
  try {
    const r = await fetch('/api/status');
    const d = await r.json();
    updateStatus(d);
  } catch (e) {
    showOffline();
    return;
  }
  checkBackendStatus();
}

async function disconnectConn(connId, btn) {
  const restore = setButtonLoading(btn);
  try {
    const res = await api('/api/connections/' + encodeURIComponent(connId),
                          { method: 'DELETE' });
    if (!res.ok) {
      showDashError(apiErrorText(res, t('connections.err.disconnect')));
      restore();
      return;
    }
    hideDashError();
    // Don't restore() on success: the SSE `connections` tick removes the row,
    // and restoring would flash the label back first.
  } catch (e) {
    restore();
  }
}

function updatePinPanel(s) {
  lastPinState = s;
  if (!dashboardActive) return;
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
      setHTML(qrSvgBox, uri && typeof buildQrSvg === 'function'
        ? buildQrSvg(uri, t('pin.qr.alt'))
        : '');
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
    const anytimeOn = (typeof settingsSavedConfig === 'undefined') ||
      settingsSavedConfig.allowReversePairingWhenWindowClosed !== false;
    patchText(hint, t(anytimeOn ? 'pin.hint.closed-anytime' : 'pin.hint.closed'));
    return;
  }
  const secs = Math.max(0, parseInt(s && s.secondsRemaining, 10) || 0);
  const mm = Math.floor(secs / 60);
  const ss = (secs % 60).toString().padStart(2, '0');
  patchText(hint, t('pin.hint.active', [mm + ':' + ss]));
}

let knownPairRequestIds = new Set();

// One row per in-flight request; the operator compares the PIN against the
// device's screen and accepts/declines.
function updatePairRequests(list) {
  lastPairRequests = list;
  const section = document.getElementById('pair-request-section');
  const el = document.getElementById('pair-request-list');
  const reqs = Array.isArray(list) ? list : [];

  const live = document.getElementById('pair-request-live');
  const newlyArrived = reqs.filter(r => r && r.deviceId && !knownPairRequestIds.has(r.deviceId));
  knownPairRequestIds = new Set(reqs.filter(r => r && r.deviceId).map(r => r.deviceId));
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

  if (!dashboardActive || !section || !el) return;
  if (reqs.length === 0) {
    patchHidden(section, true);
    setHTML(el, '');
    return;
  }
  patchHidden(section, false);

  const acceptLabel = t('pairreq.accept');
  const denyLabel = t('pairreq.deny');
  // Keep ticking countdown text out of setHTML so rows and Accept/Deny buttons
  // are not destroyed and recreated every second.
  setHTML(el, reqs.map(r => `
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

function handlePairRequestClick(e) {
  const btn = e.target.closest('[data-act]');
  if (!btn) return;
  const id = btn.getAttribute('data-id') || '';
  if (btn.dataset.act === 'pair-deny') respondPairRequest(id, false, btn);
  else if (btn.dataset.act === 'pair-accept') respondPairRequest(id, true, btn);
}

async function respondPairRequest(deviceId, accept, btn) {
  const restore = setButtonLoading(btn, accept ? t('pairreq.accepting') : null);
  try {
    const res = await apiPost('/api/pair/respond', { deviceId, accept });
    // An expired/raced request returns HTTP 200 with ok:false; check both.
    if (!res.ok || (res.data && res.data.ok === false)) {
      showDashError(apiErrorText(res, accept ? t('pairreq.err.accept') : t('pairreq.err.deny')));
      restore();
      return;
    }
    hideDashError();
    // Leave the spinner; the SSE pairRequests tick drops this row within ~1s.
  } catch (e) {
    restore();
  }
}

// One row per paired device; its live session rides as a chip on the same row
// so one phone can't occupy multiple rows. Fed by the SSE devices +
// connections events; loadDevices() seeds the first paint.
let g_lastDevices = null;
let g_lastConnections = null;

function renderDeviceList() {
  const el = document.getElementById('device-list');
  if (!el) return;
  const devs = Array.isArray(g_lastDevices) ? g_lastDevices : [];
  if (devs.length === 0) {
    setHTML(el, '<p class="hint">' + esc(t('devices.empty')) + '</p>');
    return;
  }
  const conns = (g_lastConnections && Array.isArray(g_lastConnections.connections))
    ? g_lastConnections.connections : [];
  const forgetLb = t('devices.forget');
  const disconnectLb = t('connections.disconnect');
  setHTML(el, devs.map(d => {
    const conn = conns.find(c => c.deviceId === d.id) || null;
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
    // Disconnect only renders for a live session; Forget opens confirmation modal.
    const kickBtn = conn
      ? `<button class="btn btn-undo btn-compact" type="button" data-act="disconnect" data-conn-id="${esc(conn.connectionId)}"><img src="img/icons/power.svg" alt="" class="emoji-icon"><span>${esc(disconnectLb)}</span></button>`
      : '';
    // Explicit Mouse grant chip when protocol v5 session holds mouse control.
    const mouseChip = (conn && conn.mouseControlGranted === true)
      ? ` <span class="device-state state-mouse" title="${esc(t('devices.mouse.tip'))}">${esc(t('devices.mouse.badge'))}</span>`
      : '';
    const screenChip = (conn && conn.screenGranted === true)
      ? ` <span class="device-state state-screen">${esc(t('devices.screen.badge'))}</span>`
      : '';
    // What goes with it when the operator disconnects it, under the button that does.
    const endsHTML = (conn ? screenEndsWith(d.id) : [])
      .map((words) => `<p class="screen-detail device-ends">${esc(words)}</p>`).join('');
    // An in-range but older session still works; the chip says an app update
    // gets it the newest features (mirror of the app's satellite-update chip).
    const updateChip = (conn && conn.protocolVersion && conn.protocolCurrent &&
                        conn.protocolVersion < conn.protocolCurrent)
      ? ` <span class="device-state state-updateDish" title="${esc(t('devices.update-app.tip'))}">${esc(t('devices.update-app'))}</span>`
      : '';
    const role = d.role === 'admin' ? 'admin' : 'guest';
    const roleGroup =
      `<div class="device-role-group" role="group" aria-label="${esc(t('devices.role.label', [d.name]))}">` +
      `<button class="device-role-btn" type="button" data-act="set-role" data-id="${esc(d.id)}" data-role="admin" aria-pressed="${role === 'admin' ? 'true' : 'false'}">${esc(t('devices.role.admin'))}</button>` +
      `<button class="device-role-btn" type="button" data-act="set-role" data-id="${esc(d.id)}" data-role="guest" aria-pressed="${role === 'guest' ? 'true' : 'false'}">${esc(t('devices.role.guest'))}</button>` +
      `</div>`;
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

// First-paint seed before SSE connects, and refresh after unpair.
async function loadDevices() {
  try {
    const r = await fetch('/api/devices');
    if (!r.ok) return;
    g_lastDevices = await r.json();
    renderDeviceList();
  } catch (e) { /* ignore */ }
}

// Delegated handler keeps ids out of inline onclick= JS-string contexts;
// esc() is an HTML escaper, not a JS-string escaper.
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
  if (typeof showToast === 'function') showToast(t('settings.toast.saved'), 'ok');
  loadDevices();
}

async function removeDevice(id, btn) {
  // DELETE /api/devices/<id> unpairs and closes any live session.
  const restore = setButtonLoading(btn);
  try {
    const res = await api('/api/devices/' + encodeURIComponent(id), { method: 'DELETE' });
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

let backendGuideOpen = false;
let backendGuideAvailable = false;
// Latest /api/backend/status backends array; SSE status ticks carry only the
// singular backend object, so the per-backend guide reuses this snapshot.
let lastBackends = null;
let lastPrimaryBackend = null;

function updateBackendPanel(backend, backendActive, backends) {
  if (backend) lastPrimaryBackend = backend;
  if (backends !== undefined) lastBackends = backends;
  if (!dashboardActive) return;
  renderBackendAlert(lastPrimaryBackend);
  renderDriverBanner();
}

function driverBannerCoversPrimary() {
  if (!Array.isArray(lastBackends)) return false;
  return lastBackends.some(b => b && DRIVER_BANNER_BACKENDS.includes(b.id) && !b.available);
}

function renderBackendAlert(backend) {
  const alert = document.getElementById('backend-alert');
  if (!alert) return;

  const primaryUnavailable = !!backend && !!backend.supported && !backend.available;
  const anyUnavailable = primaryUnavailable ||
    (Array.isArray(lastBackends) && lastBackends.some(b => b && !b.available));

  if (!anyUnavailable) {
    backendGuideAvailable = false;
    alert.classList.remove('show');
    const guide = document.getElementById('backend-guide');
    patchHidden(guide, true);
    backendGuideOpen = false;
    const toggleBtn = document.getElementById('backend-guide-toggle');
    if (toggleBtn && toggleBtn.getAttribute('aria-expanded') !== 'false') {
      toggleBtn.setAttribute('aria-expanded', 'false');
    }
    return;
  }

  const target = primaryUnavailable
    ? backend
    : lastBackends.find(b => b && !b.available);
  const copy = target ? backendCopy(target.id) : {};
  const err = (copy.errors && target && copy.errors[target.errorCode]) || null;
  const extras = target ? secondaryBackendGuides(target) : [];
  backendGuideAvailable = !!err || extras.length > 0;
  populateBackendGuide(err, copy.icon, extras);

  // Deduplicate: when #driver-banner is already showing the error for this
  // host's drivers, suppress #backend-alert's duplicate red box (Setup Guide
  // is offered directly on #driver-banner instead).
  if (driverBannerCoversPrimary()) {
    alert.classList.remove('show');
    return;
  }

  if (primaryUnavailable) {
    alert.classList.add('show');
    const label = document.getElementById('backend-label');
    patchText(label, err ? err.title : t('backend.unavailable'));
  } else {
    alert.classList.remove('show');
  }
}

// Remediation entries for the OTHER unavailable backends on this host, so a
// Windows machine missing both drivers shows how to fix either one, not just
// the preferred one the singular status reports.
function secondaryBackendGuides(primary) {
  if (!Array.isArray(lastBackends)) return [];
  const out = [];
  for (const b of lastBackends) {
    if (!b || b.id === primary.id || b.available) continue;
    const copy = backendCopy(b.id);
    const err = (copy.errors && copy.errors[b.errorCode]) || null;
    if (err) out.push({ icon: copy.icon, ...err });
  }
  return out;
}

function guideTitleHtml(icon, title) {
  const img = icon ? `<img src="${esc(icon)}" alt="" class="emoji-icon"> ` : '';
  return img + esc(title);
}

function guideStepsHtml(err) {
  const copyLabel = esc(t('common.copy'));
  const copyAria = esc(t('backend.guide.copy-cmd.label'));
  return (err.steps || []).map(s => {
    let inner = esc(s.text);
    if (s.command) {
      inner += `<div class="guide-cmd-row">` +
               `<pre class="guide-cmd">${esc(s.command)}</pre>` +
               `<button class="btn btn-undo btn-copy" type="button" data-act="copy-guide-cmd" aria-label="${copyAria}">${copyLabel}</button>` +
               `</div>`;
    }
    if (s.url)     inner += ` <a href="${esc(s.url)}" target="_blank" rel="noopener">${esc(s.url)}</a>`;
    return `<li>${inner}</li>`;
  }).join('');
}

function handleBackendGuideClick(e) {
  const btn = e.target.closest('button[data-act="copy-guide-cmd"]');
  if (!btn) return;
  const row = btn.closest('.guide-cmd-row');
  const pre = row ? row.querySelector('.guide-cmd') : null;
  const cmd = pre ? pre.textContent.trim() : '';
  if (cmd) copyTextWithFeedback(cmd, t('backend.guide.cmd-copied'));
}

function populateBackendGuide(err, icon, extras) {
  const titleEl = document.getElementById('backend-guide-title');
  const bodyEl  = document.getElementById('backend-guide-body');
  const stepsEl = document.getElementById('backend-guide-steps');
  const extraEl = document.getElementById('backend-guide-extra');
  if (!titleEl || !bodyEl || !stepsEl) return;

  if (!err) {
    setHTML(titleEl, esc(t('backend.guide.none.title')));
    patchText(bodyEl, t('backend.guide.none.body'));
    setHTML(stepsEl, '');
  } else {
    setHTML(titleEl, guideTitleHtml(icon, err.title));
    patchText(bodyEl, err.body);
    setHTML(stepsEl, guideStepsHtml(err));
  }

  if (extraEl) {
    setHTML(extraEl, (extras || []).map(x =>
      `<h3 class="guide-title">${guideTitleHtml(x.icon, x.title)}</h3>` +
      `<p class="backend-guide-body">${esc(x.body)}</p>` +
      `<ol class="guide-steps">${guideStepsHtml(x)}</ol>`
    ).join(''));
  }
}

const DRIVER_BANNER_BACKENDS = ['vigem', 'hidmaestro', 'uinput', 'machid'];
const WINDOWS_DRIVER_BACKENDS = new Set(['vigem', 'hidmaestro']);
const DRIVER_CARRYING_UPDATE_STATES = [
  UPDATE_STATE_AVAILABLE, UPDATE_STATE_DOWNLOADING, UPDATE_STATE_VERIFYING,
  UPDATE_STATE_DOWNLOADED, UPDATE_STATE_INSTALLING,
];
const DRIVER_REPAIR_BLOCKED_STATES = [UPDATE_STATE_CHECKING, UPDATE_STATE_INSTALLING];
const DRIVER_BANNER_HANDLERS = new Map([
  ['install-driver', installHidmaestroDriver],
  ['repair',         updatesRepair],
  ['restart',        promptDriverRestart],
  ['guide',          openBackendGuide],
]);

let driverInstallBusy = false;
let driverInstallRequestActive = false;
let driverInstallError = '';
let driverInstallErrorCode = '';

function isRunningDriverBehind(runningVersion, stagedVersion) {
  if (!runningVersion || !stagedVersion) return false;
  const a = String(runningVersion).split('.');
  const b = String(stagedVersion).split('.');
  if (!/^\d+$/.test(a[0]) || !/^\d+$/.test(b[0])) return false;
  for (let i = 0; i < 3; i++) {
    const ai = (i < a.length && /^\d+$/.test(a[i])) ? parseInt(a[i], 10) : 0;
    const bi = (i < b.length && /^\d+$/.test(b[i])) ? parseInt(b[i], 10) : 0;
    if (ai !== bi) return ai < bi;
  }
  return false;
}

async function installBundledDriver(backendId) {
  if (driverInstallBusy) return;
  const hmBefore = Array.isArray(lastBackends)
    ? lastBackends.find(b => b && b.id === backendId)
    : null;
  const isUpdate = !!hmBefore && hmBefore.errorCode !== 'DRIVER_MISSING' &&
    (hmBefore.versionState === 'outdated' || !!hmBefore.upgradeRequired);
  driverInstallRequestActive = true;
  driverInstallBusy = true;
  driverInstallError = '';
  driverInstallErrorCode = '';
  renderDriverBanner();
  const r = await apiRequest('/api/backend/install-driver', jsonPostOptions({ id: backendId }));
  driverInstallRequestActive = false;
  driverInstallBusy = false;
  if (r.ok && r.data && r.data.ok !== false) {
    driverInstallError = '';
    driverInstallErrorCode = '';
    const ver = (r.data && (r.data.driverVersion || r.data.bundledVersion)) ||
      (hmBefore && hmBefore.bundledVersion) || '';
    await checkBackendStatus(true);
    if (typeof showToast === 'function') {
      let msg;
      if (r.data && r.data.restartPending) {
        msg = t('drivers.toast.restart-required', [ver]);
      } else if (r.data && r.data.installedBesideRunning) {
        msg = t('drivers.toast.updated-beside', [ver]);
      } else if (r.data && r.data.outcome === 'already_current') {
        msg = t('drivers.toast.already-current', [ver]);
      } else if (r.data && r.data.outcome === 'kept_newer') {
        msg = t('drivers.toast.kept-newer', [ver]);
      } else if (isUpdate || (r.data && r.data.outcome === 'upgraded')) {
        msg = t('drivers.toast.updated', [ver]);
      } else {
        msg = t('drivers.toast.installed', [ver]);
      }
      showToast(msg, 'ok');
    }
    return;
  }
  driverInstallError = (r.data && r.data.error) || t('common.err.network');
  driverInstallErrorCode = (r.data && r.data.code) || '';
  await checkBackendStatus(true);
}

function installHidmaestroDriver() {
  installBundledDriver('hidmaestro');
}

function driverDisplayName(id) {
  if (id === 'vigem') return t('drivers.name.vigem');
  if (id === 'hidmaestro') return t('drivers.name.hidmaestro');
  const copy = backendCopy(id);
  return (copy && copy.title) ? copy.title : id;
}

function driverShortName(id) {
  const copy = backendCopy(id);
  if (copy && copy.flowLabel) return copy.flowLabel;
  return driverDisplayName(id);
}

function driverRow(b) {
  const label = driverDisplayName(b.id) + (b.driverVersion ? ' ' + b.driverVersion : '');
  if (!b.available) {
    if (b.errorCode === 'HELPER_MISSING') {
      return { level: 'err', text: t('drivers.row.helper-missing', [label]) };
    }
    if (b.errorCode === 'BUS_OPEN_FAILED') {
      return { level: 'err', text: t('drivers.row.unresponsive', [label]) };
    }
    const copy = backendCopy(b.id);
    const err = copy && copy.errors && copy.errors[b.errorCode];
    if (err && err.title && !WINDOWS_DRIVER_BACKENDS.has(b.id)) {
      return { level: 'err', text: label + ' · ' + err.title };
    }
    return { level: 'err', text: t('drivers.row.missing', [driverDisplayName(b.id)]) };
  }
  if (b.restartPending) {
    return { level: 'warn', text: t('drivers.row.restart-pending', [label]) };
  }
  if (b.upgradeRequired) {
    return { level: 'warn', text: t('drivers.row.incompatible', [label, b.bundledVersion || '']) };
  }
  if ((b.versionState === 'current' || b.versionState === 'newer') &&
      isRunningDriverBehind(b.runningDriverVersion, b.driverVersion)) {
    return { level: 'warn', text: t('drivers.row.reconnect-controllers', [label, b.runningDriverVersion]) };
  }
  switch (b.versionState) {
    case 'outdated': return { level: 'warn', text: t('drivers.row.outdated', [label, b.bundledVersion || '']) };
    case 'newer':    return { level: 'ok',   text: t('drivers.row.newer',    [label, b.bundledVersion || '']) };
    case 'current':  return { level: 'ok',   text: t('drivers.row.current',  [label]) };
    default:         return { level: 'ok',   text: t('drivers.row.installed-unknown', [label]) };
  }
}

function renderDriverSummaryChip(rows, level) {
  const chip = document.getElementById('driver-summary-chip');
  const txt = document.getElementById('driver-summary-text');
  if (!chip || !txt) return;
  if (rows.length > 0 && level === 'ok') {
    const names = rows.map(b => driverShortName(b.id)).join(', ');
    patchText(txt, names ? t('dashboard.host.drivers-ready-with', [names])
                         : t('dashboard.host.drivers-ready'));
    patchHidden(chip, false);
    return;
  }
  patchHidden(chip, true);
}

function renderDriverBanner() {
  const banner = document.getElementById('driver-banner');
  if (!banner) return;
  const rows = Array.isArray(lastBackends)
    ? lastBackends.filter(b => b && DRIVER_BANNER_BACKENDS.includes(b.id))
    : [];
  if (rows.length === 0) {
    patchHidden(banner, true);
    renderDriverSummaryChip([], 'none');
    return;
  }

  const hm = rows.find(b => b.id === 'hidmaestro');
  if (hm && hm.available && (hm.versionState === 'current' || hm.versionState === 'newer') &&
      !hm.upgradeRequired) {
    driverInstallError = '';
    driverInstallErrorCode = '';
  }

  const items = rows.map(b => ({ ...driverRow(b), icon: backendCopy(b.id).icon }));
  const level = items.some(r => r.level === 'err') ? 'err'
              : items.some(r => r.level === 'warn') ? 'warn' : 'ok';
  const restartPending = rows.some(b => b.restartPending);
  const hasWindowsDrivers = rows.some(b => WINDOWS_DRIVER_BACKENDS.has(b.id));
  const hmReconnectRunning = !!hm && hm.available &&
    (hm.versionState === 'current' || hm.versionState === 'newer') &&
    isRunningDriverBehind(hm.runningDriverVersion, hm.driverVersion);

  renderDriverSummaryChip(rows, level);

  // Healthy drivers collapse out of the top attention stack into the quiet
  // Host Status summary chip so Dashboard stays calm.
  if (level === 'ok') {
    driverInstallError = '';
    driverInstallErrorCode = '';
    patchHidden(banner, true);
    return;
  }

  banner.classList.toggle('driver-warn', level === 'warn');
  banner.classList.toggle('driver-err', level === 'err');
  patchHidden(banner, false);

  const reconnectOnly = hmReconnectRunning && !restartPending &&
    !rows.some(b => !b.available || b.versionState === 'outdated' || !!b.upgradeRequired);
  const title = level === 'err' ? t('drivers.title.missing')
              : reconnectOnly ? t('drivers.title.reconnect')
              : t('drivers.title.attention');
  patchText(document.getElementById('driver-banner-title'), title);

  const list = document.getElementById('driver-list');
  if (list) {
    setHTML(list, items.map(r =>
      `<li class="driver-row-${r.level}"><span class="backend-dot backend-${r.level}"></span>` +
      `<img src="${esc(r.icon)}" alt="" class="emoji-icon">${esc(r.text)}</li>`
    ).join(''));
  }

  const detail = document.getElementById('driver-banner-detail');
  const acts = document.getElementById('driver-banner-actions');
  if (!detail || !acts) return;

  const upd = updatesState;
  const carries = hasWindowsDrivers && updateCarriesDrivers(upd);
  patchText(detail, driverBannerDetail(rows, hasWindowsDrivers, restartPending, carries, upd));
  updatesPatchActions(acts, driverBannerActions(rows, hasWindowsDrivers, restartPending, carries, upd));
}

function updateCarriesDrivers(upd) {
  if (!upd || !upd.info || upd.info.installMethod !== 'self') return false;
  const dismissedOffer = upd.state === UPDATE_STATE_AVAILABLE && !!upd.dismissed;
  return DRIVER_CARRYING_UPDATE_STATES.includes(upd.state) && !dismissedOffer;
}

function driverBannerDetail(rows, hasWindowsDrivers, restartPending, carries, upd) {
  const inline = updatesInlineTextFor(UPDATE_ORIGIN_DRIVERS);
  if (inline) return inline;
  const hm = rows.find(b => b.id === 'hidmaestro');
  const vigem = rows.find(b => b.id === 'vigem');
  const vigemNeedsAttention = !!vigem && (!vigem.available || vigem.versionState === 'outdated');
  const hmInstallable = !!hm &&
    (hm.errorCode === 'DRIVER_MISSING' || hm.versionState === 'outdated' || !!hm.upgradeRequired);
  const hmIsUpdate = !!hm && hm.errorCode !== 'DRIVER_MISSING' &&
    (hm.versionState === 'outdated' || !!hm.upgradeRequired);
  if (driverInstallBusy) {
    return hmIsUpdate ? t('drivers.detail.uac-prompt') : t('drivers.detail.uac-prompt-install');
  }
  if (driverInstallErrorCode === 'ELEVATION_DECLINED') return t('drivers.error.elevation-declined');
  if (driverInstallErrorCode === 'SIGNING_BLOCKED') return t('drivers.error.signing-blocked');
  if (driverInstallErrorCode === 'TIMEOUT') return t('drivers.error.timeout');
  if (driverInstallError) return t('drivers.error.install', [driverInstallError]);
  if (restartPending) {
    const restartDriverNames = rows
      .filter(b => b.restartPending)
      .map(b => driverDisplayName(b.id))
      .join(', ');
    return t('drivers.detail.restart', [restartDriverNames]);
  }
  const hmReconnectRunning = !!hm && hm.available &&
    (hm.versionState === 'current' || hm.versionState === 'newer') &&
    isRunningDriverBehind(hm.runningDriverVersion, hm.driverVersion);
  if (hm && hm.upgradeRequired) return t('drivers.detail.hm-update-required');
  if (hmReconnectRunning && !vigemNeedsAttention) {
    return t('drivers.detail.reconnect-controllers', [hm.driverVersion, hm.runningDriverVersion]);
  }
  if (carries) return t('drivers.detail.via-update', [upd.info.version]);
  if (!hasWindowsDrivers) {
    const failed = rows.find(b => !b.available);
    const copy = failed && backendCopy(failed.id);
    const err = copy && copy.errors && copy.errors[failed.errorCode];
    return (err && err.body) ? err.body : '';
  }
  if (hmInstallable && !vigemNeedsAttention) {
    return hmIsUpdate ? t('drivers.detail.hm-update') : t('drivers.detail.hm-install');
  }
  if (hmReconnectRunning) {
    return t('drivers.detail.reconnect-controllers', [hm.driverVersion, hm.runningDriverVersion]);
  }
  return t('drivers.detail.rerun');
}

function driverBannerActions(rows, hasWindowsDrivers, restartPending, carries, upd) {
  const hm = rows.find(b => b.id === 'hidmaestro');
  const vigem = rows.find(b => b.id === 'vigem');
  const vigemNeedsAttention = !!vigem && (!vigem.available || vigem.versionState === 'outdated');
  const hmHelperMissing = !!hm && hm.errorCode === 'HELPER_MISSING';
  const hmInstallable = !restartPending && !!hm &&
    (hm.errorCode === 'DRIVER_MISSING' || hm.versionState === 'outdated' || !!hm.upgradeRequired);
  const hmIsUpdate = !!hm && hm.errorCode !== 'DRIVER_MISSING' &&
    (hm.versionState === 'outdated' || !!hm.upgradeRequired);
  const dismissedInstall = carries && upd.state === UPDATE_STATE_DOWNLOADED && !!upd.dismissed;
  const actions = [];
  let hasPrimary = false;
  if (hmInstallable) {
    actions.push(driverInstallAction(hmIsUpdate));
    hasPrimary = true;
  }
  const needRepair = hasWindowsDrivers && !carries && !restartPending &&
    (vigemNeedsAttention || hmHelperMissing || !!driverInstallError ||
      (!hmInstallable && rows.some(b => !b.available || b.versionState === 'outdated')));
  if (needRepair) {
    actions.push(driverRepairAction(!hasPrimary));
    if (!hasPrimary) hasPrimary = true;
  }
  if (dismissedInstall && !restartPending) {
    actions.push(driverRestartAction(upd, !hasPrimary));
    if (!hasPrimary) hasPrimary = true;
  }
  if (backendGuideAvailable) actions.push(driverGuideAction());
  return actions;
}

function driverInstallAction(isUpdate) {
  const label = driverInstallBusy
    ? (isUpdate ? t('drivers.state.updating') : t('drivers.state.installing'))
    : (driverInstallError
        ? t('drivers.btn.retry')
        : (isUpdate ? t('drivers.btn.update-driver') : t('drivers.btn.install-driver')));
  return { act: 'install-driver', label, primary: true, busy: driverInstallBusy, disabled: driverInstallBusy };
}

function driverRepairAction(primary) {
  const upd = updatesState;
  const blocked = !!upd && DRIVER_REPAIR_BLOCKED_STATES.includes(upd.state);
  return {
    act: 'repair',
    label: t('drivers.btn.get-installer'),
    primary: !!primary,
    busy: updatesActionBusy(UPDATE_ORIGIN_DRIVERS, 'repair'),
    disabled: blocked || updatesActionsLocked(),
  };
}

function driverRestartAction(upd, primary) {
  const label = updatesIsReinstall(upd) ? t('updates.btn.restart-reinstall') : t('updates.btn.restart-install');
  return {
    act: 'restart',
    label,
    primary: !!primary,
    busy: updatesActionBusy(UPDATE_ORIGIN_DRIVERS, 'restart'),
    disabled: updatesActionsLocked(),
  };
}

function promptDriverRestart() {
  updatesRestartClicked(UPDATE_ORIGIN_DRIVERS);
}

function driverGuideAction() {
  return { act: 'guide', label: t('backend.guide.toggle'), primary: false, busy: false, disabled: false };
}

function handleDriverBannerClick(e) {
  const btn = e.target.closest('button[data-act]');
  if (!btn || btn.disabled) return;
  const handler = DRIVER_BANNER_HANDLERS.get(btn.dataset.act);
  if (handler) handler();
}

function openBackendGuide() {
  toggleBackendGuide();
  const guide = document.getElementById('backend-guide');
  if (guide && backendGuideOpen) {
    guide.scrollIntoView({ behavior: preferredScrollBehavior(), block: 'nearest' });
  }
}

async function checkBackendStatus(refresh) {
  try {
    const url = refresh ? '/api/backend/status?refresh=1' : '/api/backend/status';
    const r = await fetch(url);
    if (!r.ok) return;
    const d = await r.json();
    if (typeof d.driverInstallInFlight === 'boolean') {
      driverInstallBusy = driverInstallRequestActive || d.driverInstallInFlight;
    }
    updateBackendPanel(d, d.available, d.backends);
  } catch (e) { /* ignore */ }
}

function toggleBackendGuide() {
  backendGuideOpen = !backendGuideOpen;
  const guide = document.getElementById('backend-guide');
  const btn   = document.getElementById('backend-guide-toggle');
  if (guide) patchHidden(guide, !backendGuideOpen);
  if (btn) {
    btn.setAttribute('aria-expanded', backendGuideOpen ? 'true' : 'false');
    const label = esc(t('backend.guide.toggle'));
    btn.innerHTML = backendGuideOpen
      ? '<span>' + label + '</span> <img src="img/icons/chevron_down.svg" alt="" class="emoji-icon">'
      : '<span>' + label + '</span> <img src="img/icons/chevron_right.svg" alt="" class="emoji-icon">';
  }
}

if (typeof registerView === 'function') {
  registerView('view-dashboard', { enter: initDashboard, leave: leaveDashboard });
}
