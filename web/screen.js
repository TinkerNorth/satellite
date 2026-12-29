// The PC's screen and sound on the operator's page: the Settings card "Screen and sound"
// and the Dashboard's Screen section. Both draw the one state the server pushes each
// second (the `screen` event, which is GET /api/screen). It says what it means by codes,
// and every word is looked up by them.

let lastScreen = null;
let screenHostPlatform = '';
let blankConfirmDeadlineMs = 0;
let blankConfirmTimer = null;
let lastBlankConfirmPending = false;
let blankConfirmListenersWired = false;
let multiStreamListenersWired = false;
let lastRosterSignature = '';
let lastCastTargetsSignature = '';
let lastActiveDisplaysSignature = '';

function setScreenHostPlatform(platformId) {
  screenHostPlatform = platformId || '';
  renderScreenCard();
}

function updateScreen(s) {
  lastScreen = s;
  syncBlankConfirmUI(s);
  renderScreenCard();
  renderScreenSection();
  settingsRenderPortStops();
  scheduleDeviceListRender();
}

function mergeServerCapabilities(base, caps) {
  if (!caps || !caps.host) return base;
  const hs = caps.host.screen || {};
  const ha = caps.host.sound || {};
  const merged = Object.assign({}, base);
  if (typeof merged.displayStrategyConfigured !== 'string' && typeof hs.strategyConfigured === 'string') {
    merged.displayStrategyConfigured = hs.strategyConfigured;
  }
  if (typeof merged.displayStrategyActive !== 'string' && typeof hs.strategyActive === 'string') {
    merged.displayStrategyActive = hs.strategyActive;
  }
  if (!Array.isArray(merged.strategies) && Array.isArray(hs.strategies)) {
    merged.strategies = hs.strategies;
  }
  if (!merged.virtualDisplayDriver && hs.virtualDisplayDriver) {
    merged.virtualDisplayDriver = hs.virtualDisplayDriver;
  }
  if (typeof merged.matchClientMode !== 'boolean' && typeof hs.matchClientMode === 'boolean') {
    merged.matchClientMode = hs.matchClientMode;
  }
  if (typeof merged.refreshMultiplier !== 'string' && typeof hs.refreshMultiplier === 'string') {
    merged.refreshMultiplier = hs.refreshMultiplier;
  }
  if (typeof merged.blankPhysicalSupported !== 'boolean' && typeof hs.blankPhysicalSupported === 'boolean') {
    merged.blankPhysicalSupported = hs.blankPhysicalSupported;
  }
  if (typeof merged.blankPhysicalEnabled !== 'boolean' && typeof hs.blankPhysicalEnabled === 'boolean') {
    merged.blankPhysicalEnabled = hs.blankPhysicalEnabled;
  }
  if (typeof merged.hdrMode !== 'string' && typeof hs.hdrMode === 'string') {
    merged.hdrMode = hs.hdrMode;
  }
  if (typeof merged.hdr10Supported !== 'boolean' && typeof hs.hdr10Supported === 'boolean') {
    merged.hdr10Supported = hs.hdr10Supported;
  }
  if (!Array.isArray(merged.displays) && Array.isArray(hs.displays)) {
    merged.displays = hs.displays;
  }
  if (typeof merged.soundStrategyConfigured !== 'string' && typeof ha.strategyConfigured === 'string') {
    merged.soundStrategyConfigured = ha.strategyConfigured;
  }
  if (typeof merged.soundStrategyActive !== 'string' && typeof ha.strategyActive === 'string') {
    merged.soundStrategyActive = ha.strategyActive;
  }
  if (!Array.isArray(merged.soundStrategies) && Array.isArray(ha.strategies)) {
    merged.soundStrategies = ha.strategies;
  }
  if (typeof merged.soundPeriodMs !== 'number' && typeof ha.periodMs === 'number') {
    merged.soundPeriodMs = ha.periodMs;
  }
  return merged;
}

async function refreshScreenOverview() {
  const res = await apiRequest('/api/screen');
  if (res.ok && res.data && typeof res.data.supported === 'boolean') {
    let data = res.data;
    if (!Array.isArray(data.strategies)) {
      const caps = await apiRequest('/api/server/capabilities');
      if (caps.ok && caps.data && caps.data.host) {
        data = mergeServerCapabilities(data, caps.data);
      }
    }
    updateScreen(data);
    return data;
  }
  return null;
}

// What is on and where, one entry for each line that says it: the picture with the sound
// it carries, and a sound that plays somewhere else.
function screenPlaces(s) {
  const places = [];
  if (!s) return places;
  const { video, audio } = s;
  if (video.on !== 'none') places.push({ what: 'screen', name: video.name, deviceId: video.deviceId });
  const together = audio.on === video.on && audio.deviceId === video.deviceId;
  if (audio.on !== 'none' && !together) {
    places.push({ what: 'sound', name: audio.name, deviceId: audio.deviceId });
  }
  return places;
}

// What ends with the session of a device: what it shows or plays, and what it sent to a TV.
function screenEndsWith(deviceId) {
  return screenPlaces(lastScreen)
    .filter((place) => place.deviceId === deviceId)
    .map((place) => t('devices.disconnect.stops-' + place.what, [place.name]));
}

function screenNumber(value, digits) {
  return value.toLocaleString(window.i18n.locale(),
                              { minimumFractionDigits: digits, maximumFractionDigits: digits });
}

function screenSize(size) { return size.width + ' × ' + size.height; }

function screenAppName(app) {
  return app.id === 'desktop' ? t('catalog.app.desktop.name') : app.name;
}

// ── A status: its mark, its words and their tone, always together ──────────────

const STATUS_MARKS = {
  dot: '<circle cx="6" cy="6" r="4"/>',
  ring: '<path fill-rule="evenodd" d="M6 2 a4 4 0 1 0 0 8 a4 4 0 1 0 0 -8 z M6 3.5 a2.5 2.5 0 1 1 0 5 a2.5 2.5 0 1 1 0 -5 z"/>',
  triangle: '<path fill-rule="evenodd" d="M6 1.2 L11 10.4 H1 Z M5.35 4.4 V7.3 H6.65 V4.4 Z M6 7.95 a0.75 0.75 0 1 0 0 1.5 a0.75 0.75 0 1 0 0 -1.5 z"/>',
  cross: '<path fill-rule="evenodd" d="M6 1 a5 5 0 1 0 0 10 a5 5 0 1 0 0 -10 z M6 5.01 L7.505 3.505 L8.495 4.495 L6.99 6 L8.495 7.505 L7.505 8.495 L6 6.99 L4.495 8.495 L3.505 7.505 L5.01 6 L3.505 4.495 L4.495 3.505 Z"/>',
};

function statusLineHTML(mark, tone, words) {
  return '<span class="status-line tone-' + tone + '">' +
    '<svg class="status-mark" viewBox="0 0 12 12" aria-hidden="true">' + STATUS_MARKS[mark] + '</svg>' +
    esc(words) + '</span>';
}

// ── Settings: the card ─────────────────────────────────────────────────────────

const SCREEN_STATES = {
  ready:       { mark: 'ring', tone: 'primary' },
  unsupported: { mark: 'ring', tone: 'muted' },
  unavailable: { mark: 'triangle', tone: 'warning' },
};

// These two are about the screen and the sound alike, in the same words.
const SCREEN_LANE_REASONS = ['portInUse', 'notResponding'];

function screenReasonText(line, code) {
  const key = SCREEN_LANE_REASONS.includes(code) ? code : line + '.' + code;
  return t('settings.screen.reason.' + key, [lastScreen.portInSettings]);
}

function screenHardware(s) {
  const display = s.source.width > 0 ? [screenSize(s.source), s.source.refreshHz + ' Hz'] : [];
  return [s.encoder].concat(display).filter(Boolean).join(' · ');
}

function screenIsSoftwareEncoder(s) {
  return Boolean(s && (s.softwareEncoder === true || /\bsoftware\b/i.test(s.encoder || '')));
}

function screenLines(s) {
  return [
    {
      line: 'screen',
      supported: s.supported,
      reason: s.reason,
      ready: screenHardware(s),
      canChooseScreen: s.canChooseScreen === true,
      software: screenIsSoftwareEncoder(s),
      fedoraStockMesa: s.fedoraStockMesa === true,
    },
    { line: 'sound', supported: s.soundSupported, reason: s.soundReason, ready: s.soundOutput },
  ];
}

// Not supported is about the PC as it is built. Not available can be put right.
function screenLineState(entry) {
  if (!entry.reason) return 'ready';
  return entry.supported ? 'unavailable' : 'unsupported';
}

function chooseScreenButtonHTML() {
  return '<button class="btn btn-undo btn-compact" type="button" data-act="choose-screen">' +
    esc(t('settings.screen.choose-screen')) + '</button>';
}

function screenLineDetail(entry) {
  if (!entry.reason) {
    let html = entry.ready ? '<p class="screen-figures">' + esc(entry.ready) + '</p>' : '';
    if (entry.line === 'screen' && entry.software) {
      const noteKey = entry.fedoraStockMesa
        ? 'settings.screen.software-note.fedora-mesa'
        : 'settings.screen.software-note';
      html += '<p class="screen-detail">' + esc(t(noteKey)) + '</p>';
    }
    if (entry.line === 'screen' && entry.canChooseScreen) html += chooseScreenButtonHTML();
    return html;
  }
  if (entry.line === 'screen' && entry.reason === 'notPermitted' && entry.canChooseScreen) {
    return '<p class="screen-detail">' +
      esc(t('settings.screen.reason.screen.notPermitted.wayland')) + '</p>' +
      chooseScreenButtonHTML();
  }
  const words = '<p class="screen-detail">' + esc(screenReasonText(entry.line, entry.reason)) + '</p>';
  if (entry.reason !== 'notPermitted') return words;
  return words + '<button class="btn btn-undo btn-compact" type="button" data-act="open-system-settings">' +
    esc(t('settings.screen.open-settings')) + '</button>';
}

function screenLineHTML(entry) {
  const state = screenLineState(entry);
  const look = SCREEN_STATES[state];
  return '<div class="screen-line"><div class="screen-line-head">' +
    '<span>' + esc(t('settings.screen.line.' + entry.line)) + '</span>' +
    statusLineHTML(look.mark, look.tone, t('settings.screen.state.' + state)) +
    '</div>' + screenLineDetail(entry) + '</div>';
}

function screenAppsHTML(s) {
  const desktop = { name: t('catalog.app.desktop.name'), found: true };
  return [desktop].concat(s.lookedFor)
    .map((app) => netInfoRow(app.name, t('settings.screen.app.' + (app.found ? 'found' : 'not-found'))))
    .join('');
}

// The tray has the same switch, so it follows the state; not while its own change is on
// the way, which an older state would undo.
function renderScreenSwitch(s) {
  const el = document.getElementById('settings-allowScreen');
  if (!el || el.getAttribute('aria-busy') === 'true') return;
  const allowed = s.supported && s.allowScreen;
  el.disabled = !s.supported;
  el.checked = allowed;
  settingsSavedConfig.allowScreen = allowed;
}

function renderScreenCheckButton() {
  const btn = document.getElementById('settings-btnScreenCheck');
  if (!btn || !lastScreen) return;
  btn.disabled = screenCheckRunning || !lastScreen.supported || lastScreen.reason === 'notResponding';
  patchText(btn, t(screenCheckRunning ? 'settings.screen.checking' : 'settings.screen.check'));
}

// ── Settings: D-95 strategies, virtual display, HDR, sound & blanking safety ──

const SCREEN_DISPLAY_STRATEGY_KEYS = {
  auto: 'settings.screen.display-strategy.auto',
  virtual_driver_encode: 'settings.screen.display-strategy.virtual-driver',
  virtual_capture: 'settings.screen.display-strategy.virtual-capture',
  physical_mirror: 'settings.screen.display-strategy.physical',
};

const SCREEN_STRATEGY_REASON_KEYS = {
  vdisplayNotInstalled: 'settings.screen.display-strategy.reason.not-installed',
  vdisplayOsTooOld: 'settings.screen.display-strategy.reason.os-too-old',
  vdisplayDriverError: 'settings.screen.display-strategy.reason.driver-error',
  notOnThisSystem: 'settings.screen.display-strategy.reason.not-on-system',
  vdisplayUnsupportedOnOs: 'settings.screen.display-strategy.reason.not-on-system',
  noDisplay: 'settings.screen.reason.screen.noDisplay',
  noEncoder: 'settings.screen.reason.screen.noEncoder',
};

const SCREEN_SOUND_STRATEGY_KEYS = {
  auto: 'settings.screen.sound-strategy.auto',
  virtual_sink: 'settings.screen.sound-strategy.virtual',
  loopback_shared: 'settings.screen.sound-strategy.shared',
};

const SCREEN_VDRIVER_LABELS = {
  satellite: 'SatelliteVDisplay',
  sudovda: 'SudoVDA',
  mttvdd: 'MttVDD',
  kwin: 'KWin',
  mutter: 'Mutter',
  hyprland: 'Hyprland',
  sway: 'Sway',
  gamescope: 'gamescope',
  cgvirtualdisplay: 'CGVirtualDisplay',
};

function isVirtualDisplayStrategy(id) {
  return id === 'virtual_driver_encode' || id === 'virtual_capture';
}

function screenDisplayStrategyLabel(id) {
  const key = SCREEN_DISPLAY_STRATEGY_KEYS[id];
  return key ? t(key) : '';
}

function screenSoundStrategyLabel(id) {
  const key = SCREEN_SOUND_STRATEGY_KEYS[id];
  return key ? t(key) : '';
}

function screenStrategyReasonText(code) {
  const key = SCREEN_STRATEGY_REASON_KEYS[code];
  return key ? t(key) : '';
}

function screenDriverLabel(driver) {
  if (!driver || !driver.id || driver.id === 'none') return '';
  return SCREEN_VDRIVER_LABELS[driver.id] || driver.id;
}

function syncSelectOptionAvailability(sel, entries, selectedValue) {
  if (!sel || !sel.options || !Array.isArray(entries)) return;
  for (let i = 0; i < sel.options.length; i++) {
    const opt = sel.options[i];
    const match = entries.find((entry) => entry && entry.id === opt.value);
    if (!match) continue;
    opt.disabled = match.supported === false ||
      (match.available === false && selectedValue !== match.id);
  }
}

function screenPhysicalDisplayOptionsHTML(displays) {
  let html = '<option value="">' + esc(t('settings.screen.physical-monitor.primary')) + '</option>';
  if (!Array.isArray(displays)) return html;
  for (const d of displays) {
    if (!d || d.virtual === true || !d.id) continue;
    const parts = [d.friendlyName || d.label || d.id];
    if (d.width > 0 && d.height > 0) parts.push(screenSize(d));
    if (d.refreshHz > 0) parts.push(d.refreshHz + ' Hz');
    if (d.hdr10 === true) parts.push(t('settings.screen.hdr.hdr10'));
    if (d.primary === true) parts.push(t('settings.screen.physical-monitor.primary'));
    html += '<option value="' + esc(d.id) + '">' + esc(parts.join(' · ')) + '</option>';
  }
  return html;
}

function renderBlankConfirmCountdownText() {
  const remainingMs = Math.max(0, blankConfirmDeadlineMs - Date.now());
  const secs = String(Math.max(1, Math.ceil(remainingMs / 1000)));
  const msg = t('settings.screen.blank-physical.confirm-body', [secs]);
  setText('blank-confirm-modal-body', msg);
  setText('settings-screen-blank-confirm-body', msg);
  return remainingMs;
}

function stopBlankConfirmTimer() {
  if (blankConfirmTimer) {
    clearInterval(blankConfirmTimer);
    blankConfirmTimer = null;
  }
}

function wireBlankConfirmButtonsOnce() {
  if (blankConfirmListenersWired) return;
  blankConfirmListenersWired = true;
  const bind = (id, handler) => {
    const el = document.getElementById(id);
    if (el) el.addEventListener('click', handler);
  };
  bind('blank-confirm-keep', confirmBlankMonitors);
  bind('settings-screen-blank-keep', confirmBlankMonitors);
  bind('blank-confirm-restore', restorePhysicalDisplays);
  bind('settings-screen-blank-restore', restorePhysicalDisplays);
  bind('settings-btnRestoreDisplays', restorePhysicalDisplays);
}

function syncBlankConfirmUI(s) {
  wireBlankConfirmButtonsOnce();
  const pending = Boolean(s && s.blankConfirmPending === true);
  const banner = document.getElementById('settings-screen-blank-confirm');
  if (pending) {
    const remainingMs = (typeof s.blankConfirmRemainingMs === 'number' && s.blankConfirmRemainingMs > 0)
      ? s.blankConfirmRemainingMs
      : 15000;
    blankConfirmDeadlineMs = Date.now() + remainingMs;
    renderBlankConfirmCountdownText();
    if (banner) banner.hidden = false;
    if (!lastBlankConfirmPending && typeof openModal === 'function') {
      openModal('blank-confirm-modal', {
        initialFocusId: 'blank-confirm-restore',
        dismissible: false,
        onEscape: restorePhysicalDisplays,
      });
    }
    if (!blankConfirmTimer) {
      blankConfirmTimer = setInterval(() => {
        const left = renderBlankConfirmCountdownText();
        if (left <= 0) {
          stopBlankConfirmTimer();
          refreshScreenOverview();
        }
      }, 1000);
    }
  } else {
    stopBlankConfirmTimer();
    if (banner) banner.hidden = true;
    if (typeof activeModalState !== 'undefined' &&
        activeModalState && activeModalState.id === 'blank-confirm-modal' &&
        typeof closeModal === 'function') {
      closeModal('blank-confirm-modal', true);
    }
  }
  lastBlankConfirmPending = pending;
}

async function confirmBlankMonitors() {
  const res = await apiPostQuiet('/api/screen/confirm-blank-monitors', {}, 5000);
  if (!res.ok) {
    if (typeof showToast === 'function') {
      showToast((res.data && res.data.error) || t('settings.toast.failed'), 'error');
    }
    return;
  }
  if (res.data && typeof res.data.supported === 'boolean') updateScreen(res.data);
  if (typeof showToast === 'function') showToast(t('settings.toast.saved'), 'ok');
}

async function restorePhysicalDisplays() {
  const res = await apiPostQuiet('/api/screen/restore-displays', {}, 5000);
  if (!res.ok) {
    if (typeof showToast === 'function') {
      showToast((res.data && res.data.error) || t('settings.toast.failed'), 'error');
    }
    return;
  }
  if (typeof settingsSavedConfig !== 'undefined') {
    settingsSavedConfig.screenBlankPhysicalMonitors = false;
  }
  if (res.data && typeof res.data.supported === 'boolean') updateScreen(res.data);
  setText('settings-screen-restore-status', t('dashboard.screen.displays-restored'));
  if (typeof showToast === 'function') showToast(t('dashboard.screen.displays-restored'), 'ok');
}

function renderScreenStrategies(s) {
  const container = document.getElementById('settings-screen-strategies');
  if (!container) return;
  const supported = s.supported !== false;
  container.classList.toggle('is-dimmed', !supported);

  const configured = s.displayStrategyConfigured ||
    (typeof settingsSavedConfig !== 'undefined' && settingsSavedConfig.screenDisplayStrategy) ||
    'auto';
  const active = s.displayStrategyActive || '';

  const stratSel = document.getElementById('settings-screenDisplayStrategy');
  if (stratSel) {
    stratSel.disabled = !supported;
    if (stratSel.getAttribute('aria-busy') !== 'true') {
      stratSel.value = configured;
      if (typeof settingsSavedConfig !== 'undefined') {
        settingsSavedConfig.screenDisplayStrategy = configured;
      }
    }
    syncSelectOptionAvailability(stratSel, s.strategies, stratSel.value);
  }

  const activeLabel = screenDisplayStrategyLabel(active);
  const driverLabel = isVirtualDisplayStrategy(active) ? screenDriverLabel(s.virtualDisplayDriver) : '';
  const activeSummary = activeLabel
    ? t('settings.screen.display-strategy.active',
        [[activeLabel, driverLabel].filter(Boolean).join(' · ')])
    : '';
  setScreenRow('settings-screenDisplayStrategy-active', activeSummary);

  let stratNote = '';
  if (Array.isArray(s.strategies)) {
    const selectedEntry = s.strategies.find((entry) => entry && entry.id === configured);
    if (selectedEntry && selectedEntry.reason) {
      stratNote = screenStrategyReasonText(selectedEntry.reason);
    } else if (configured === 'auto') {
      const inDriver = s.strategies.find((entry) => entry && entry.id === 'virtual_driver_encode');
      if (inDriver && inDriver.supported === true && inDriver.available === false && inDriver.reason) {
        stratNote = screenStrategyReasonText(inDriver.reason);
      }
    }
  }
  setScreenRow('settings-screenDisplayStrategy-note', stratNote);

  const showPhysical = configured === 'physical_mirror' || active === 'physical_mirror';
  const physRow = document.getElementById('settings-screen-physical-row');
  if (physRow) physRow.hidden = !showPhysical;
  const physSel = document.getElementById('settings-screenPhysicalDisplayId');
  if (physSel) {
    physSel.disabled = !supported;
    setHTML(physSel, screenPhysicalDisplayOptionsHTML(s.displays));
    if (physSel.getAttribute('aria-busy') !== 'true') {
      const chosenId = typeof s.physicalDisplayId === 'string'
        ? s.physicalDisplayId
        : ((typeof settingsSavedConfig !== 'undefined' && settingsSavedConfig.screenPhysicalDisplayId) || '');
      physSel.value = chosenId;
      if (typeof settingsSavedConfig !== 'undefined') {
        settingsSavedConfig.screenPhysicalDisplayId = chosenId;
      }
    }
  }

  const showVirtual = isVirtualDisplayStrategy(configured) || isVirtualDisplayStrategy(active);
  const virtGroup = document.getElementById('settings-screen-virtual-options');
  if (virtGroup) virtGroup.hidden = !showVirtual;

  const matchEl = document.getElementById('settings-screenMatchClientMode');
  if (matchEl) {
    matchEl.disabled = !supported;
    if (matchEl.getAttribute('aria-busy') !== 'true') {
      const matchVal = typeof s.matchClientMode === 'boolean'
        ? s.matchClientMode
        : (typeof settingsSavedConfig === 'undefined' || settingsSavedConfig.screenMatchClientMode !== false);
      matchEl.checked = matchVal;
      if (typeof settingsSavedConfig !== 'undefined') {
        settingsSavedConfig.screenMatchClientMode = matchVal;
      }
    }
  }

  const multSel = document.getElementById('settings-screenRefreshMultiplier');
  if (multSel) {
    multSel.disabled = !supported;
    if (multSel.getAttribute('aria-busy') !== 'true') {
      const multVal = s.refreshMultiplier ||
        (typeof settingsSavedConfig !== 'undefined' && settingsSavedConfig.screenRefreshMultiplier) ||
        '2x';
      multSel.value = multVal;
      if (typeof settingsSavedConfig !== 'undefined') {
        settingsSavedConfig.screenRefreshMultiplier = multVal;
      }
    }
  }

  const blankControl = document.getElementById('settings-screen-blank-control');
  const blankMacNote = document.getElementById('settings-screen-blank-macos-note');
  const blankSupported = s.blankPhysicalSupported === true;
  const isMac = screenHostPlatform === 'macos' ||
    Boolean(s.virtualDisplayDriver && s.virtualDisplayDriver.id === 'cgvirtualdisplay');
  if (blankControl) blankControl.hidden = !blankSupported;
  if (blankMacNote) blankMacNote.hidden = blankSupported || s.blankPhysicalSupported !== false || !isMac;

  const blankEl = document.getElementById('settings-screenBlankPhysicalMonitors');
  if (blankEl) {
    blankEl.disabled = !supported || !blankSupported;
    if (blankEl.getAttribute('aria-busy') !== 'true') {
      const blankVal = s.blankPhysicalEnabled === true;
      blankEl.checked = blankVal;
      if (typeof settingsSavedConfig !== 'undefined') {
        settingsSavedConfig.screenBlankPhysicalMonitors = blankVal;
      }
    }
  }

  const restoreRow = document.getElementById('settings-screen-restore-row');
  if (restoreRow) {
    restoreRow.hidden = !(s.blankPhysicalEnabled === true ||
      s.physicalMonitorsBlanked === true ||
      s.blankConfirmPending === true);
  }

  const hdrSel = document.getElementById('settings-screenHdrMode');
  if (hdrSel) {
    hdrSel.disabled = !supported;
    if (hdrSel.getAttribute('aria-busy') !== 'true') {
      const hdrVal = s.hdrMode ||
        (typeof settingsSavedConfig !== 'undefined' && settingsSavedConfig.screenHdrMode) ||
        'auto';
      hdrSel.value = hdrVal;
      if (typeof settingsSavedConfig !== 'undefined') {
        settingsSavedConfig.screenHdrMode = hdrVal;
      }
    }
    if (hdrSel.options && typeof s.hdr10Supported === 'boolean') {
      for (let i = 0; i < hdrSel.options.length; i++) {
        const opt = hdrSel.options[i];
        if (opt.value === 'hdr10') {
          opt.disabled = !s.hdr10Supported && hdrSel.value !== 'hdr10';
        }
      }
    }
  }
  const hdrStatus = typeof s.hdr10Supported === 'boolean'
    ? t(s.hdr10Supported ? 'settings.screen.hdr.ready' : 'settings.screen.hdr.unavailable')
    : '';
  setScreenRow('settings-screenHdrMode-status', hdrStatus);

  const soundSel = document.getElementById('settings-screenSoundStrategy');
  if (soundSel) {
    soundSel.disabled = s.soundSupported === false;
    if (soundSel.getAttribute('aria-busy') !== 'true') {
      const soundVal = s.soundStrategyConfigured ||
        (typeof settingsSavedConfig !== 'undefined' && settingsSavedConfig.screenSoundStrategy) ||
        'auto';
      soundSel.value = soundVal;
      if (typeof settingsSavedConfig !== 'undefined') {
        settingsSavedConfig.screenSoundStrategy = soundVal;
      }
    }
    syncSelectOptionAvailability(soundSel, s.soundStrategies, soundSel.value);
  }

  const activeSoundLabel = screenSoundStrategyLabel(s.soundStrategyActive);
  let soundStatus = '';
  if (activeSoundLabel) {
    const period = (typeof s.soundPeriodMs === 'number' && s.soundPeriodMs > 0)
      ? screenNumber(s.soundPeriodMs, 1) + ' ms'
      : '';
    soundStatus = t('settings.screen.display-strategy.active',
                    [[activeSoundLabel, period].filter(Boolean).join(' · ')]);
  }
  setScreenRow('settings-screenSoundStrategy-status', soundStatus);
  setScreenRow('settings-screenSoundStrategy-note',
               s.soundFallbackFromMuteGuard === true
                 ? t('settings.screen.sound-strategy.mute-guard-note')
                 : '');
}

function renderScreenCard() {
  const s = lastScreen;
  if (!s || activeViewId !== 'view-settings') return;
  renderScreenSwitch(s);
  setText('settings-screen-hint',
          s.supported ? t('settings.screen.hint') : screenReasonText('screen', s.reason));
  renderScreenStrategies(s);
  setHTML(document.getElementById('settings-screen-apps'), screenAppsHTML(s));
  setHTML(document.getElementById('settings-screen-lines'), screenLines(s).map(screenLineHTML).join(''));
  renderScreenCheckButton();
}

async function handleScreenLineClick(e) {
  const btn = e.target.closest('[data-act="open-system-settings"], [data-act="choose-screen"]');
  if (!btn) return;
  if (btn.dataset.act === 'choose-screen') {
    const res = await apiPostQuiet('/api/screen/choose-screen', {}, 70000);
    if (res.ok) updateScreen(res.data);
    else showToast(res.data.error, 'error');
    return;
  }
  const res = await apiPostQuiet('/api/screen/open-system-settings', {}, 5000);
  if (!res.ok) showToast(res.data.error, 'error');
}

// ── Settings: Check now ────────────────────────────────────────────────────────

const SCREEN_CHECK_TIMEOUT_MS = 20000; // Satellite's own answer comes within 12 s

let screenCheckRunning = false;

// Those of the steps that worked, in the order of the steps.
function screenCheckFigures(check) {
  const figures = [];
  if (check.source) {
    figures.push(t('settings.screen.figure.capture',
                   [check.source.width, check.source.height, check.source.refreshHz]));
  }
  if (typeof check.meanEncodeUs === 'number') {
    const encodeKey = screenIsSoftwareEncoder(check)
      ? 'settings.screen.figure.encode-software'
      : 'settings.screen.figure.encode';
    figures.push(t(encodeKey, [screenNumber(check.meanEncodeUs / 1000, 1)]));
  }
  if (check.sound) {
    figures.push(t('settings.screen.figure.sound', [screenNumber(check.sound.sampleRate / 1000, 0)]));
  }
  return figures;
}

function screenCheckHTML(check) {
  const line = check.failedStep === 'sound' ? 'sound' : 'screen';
  const outcome = check.ok
    ? statusLineHTML('dot', 'success', t('settings.screen.passed'))
    : statusLineHTML('cross', 'error', t('settings.screen.failed.' + check.failedStep)) +
      '<p class="screen-detail">' + esc(screenReasonText(line, check.reason)) + '</p>';
  return outcome + screenCheckFigures(check)
    .map((figure) => '<p class="screen-figures">' + esc(figure) + '</p>').join('');
}

function setScreenCheckResult(html) {
  setHTML(document.getElementById('settings-screen-result'), html);
}

async function checkScreen() {
  screenCheckRunning = true;
  setScreenCheckResult('');
  renderScreenCheckButton();
  const res = await apiPostQuiet('/api/screen/selftest', {}, SCREEN_CHECK_TIMEOUT_MS);
  screenCheckRunning = false;
  renderScreenCheckButton();
  if (activeViewId !== 'view-settings') return;
  if (res.ok) setScreenCheckResult(screenCheckHTML(res.data));
  else showToast(res.data.error, 'error');
}

// ── Dashboard: the section ─────────────────────────────────────────────────────

// Of the picture, and each left out until something measured it.
function screenPictureFigures(s) {
  if (s.video.on === 'cast' && s.cast) {
    const f = s.cast.figures || {};
    const figures = [];
    if (typeof f.width === 'number' && typeof f.height === 'number' && f.width > 0 && f.height > 0) {
      figures.push(screenSize(f));
    } else if (s.cast.display && s.cast.display.width > 0 && s.cast.display.height > 0) {
      figures.push(screenSize(s.cast.display));
    }
    if (typeof f.sentFps === 'number') {
      figures.push(t('dashboard.screen.rate', [f.sentFps]));
    } else if (typeof f.framesPerSecond === 'number') {
      figures.push(t('dashboard.screen.rate', [Math.round(f.framesPerSecond)]));
    }
    const bps = typeof f.sentBitsPerSecond === 'number' ? f.sentBitsPerSecond : f.bitsPerSecond;
    if (typeof bps === 'number' && bps > 0) {
      const mbps = bps / 1000000;
      figures.push(t('dashboard.screen.bitrate', [screenNumber(mbps, mbps < 10 ? 1 : 0)]));
    }
    if (typeof f.lossPerMillion === 'number') {
      figures.push(t('dashboard.screen.loss', [screenNumber(f.lossPerMillion / 10000, 1)]));
    }
    return { text: figures.join(' · '), behind: f.behind === true };
  }
  const viewer = s.viewers.find((v) => v.video && s.video.on === 'device' && v.deviceId === s.video.deviceId);
  if (!viewer) return { text: '', behind: false };
  const figures = [screenSize(viewer.video)];
  if (viewer.opened) {
    const mbps = viewer.sentBitsPerSecond / 1000000;
    figures.push(t('dashboard.screen.rate', [viewer.sentFps]));
    figures.push(t('dashboard.screen.bitrate', [screenNumber(mbps, mbps < 10 ? 1 : 0)]));
  }
  if (typeof viewer.lossPerMillion === 'number') {
    figures.push(t('dashboard.screen.loss', [screenNumber(viewer.lossPerMillion / 10000, 1)]));
  }
  return { text: figures.join(' · '), behind: viewer.behind === true };
}

function positiveNumber(v) {
  return (typeof v === 'number' && Number.isFinite(v) && v > 0) ? v : 0;
}

function activeScreenViewer(s) {
  if (!s || !Array.isArray(s.viewers)) return null;
  return s.viewers.find((v) => v.video && s.video.on === 'device' && v.deviceId === s.video.deviceId) || null;
}

// Active display strategy, HDR10 badge, encoder backend, and sound strategy for the live stream.
function screenPipelineSummary(s) {
  const viewer = activeScreenViewer(s);
  const tel = viewer && viewer.telemetry ? viewer.telemetry : null;
  const strategy = (tel && tel.strategyActive) || (viewer && viewer.strategyActive) ||
    (s.video.on === 'cast' && s.cast ? s.displayStrategyActive : '');
  const hdr = (tel && tel.hdr) || (viewer && viewer.hdr) ||
    (viewer && viewer.video && viewer.video.hdr) || '';
  const soundStrategy = (tel && tel.soundStrategyActive) || (viewer && viewer.soundStrategyActive) ||
    (s.audio.on !== 'none' ? s.soundStrategyActive : '');
  if (!strategy && hdr !== 'hdr10' && !soundStrategy) return '';

  const parts = [];
  const stratLabel = screenDisplayStrategyLabel(strategy);
  if (stratLabel) parts.push(stratLabel);
  if (hdr === 'hdr10') parts.push(t('settings.screen.hdr.hdr10'));
  const virtHz = viewer && viewer.video ? positiveNumber(viewer.video.virtualRefreshHz) : 0;
  if (virtHz > 0) parts.push(virtHz + ' Hz');
  const encoder = (tel && tel.encoderName) || s.encoder || '';
  if (encoder) parts.push(encoder);
  if (s.audio.on !== 'none') {
    const soundLabel = screenSoundStrategyLabel(soundStrategy);
    if (soundLabel) parts.push(soundLabel);
  }
  return parts.join(' · ');
}

// Live per-stage latency readout using canonical stream.telemetry fields; unmeasured stages
// (zero or absent) are omitted rather than drawn as 0.
function screenTelemetrySummary(s) {
  let captureUs = 0;
  let encodeUs = 0;
  let hostQueueUs = 0;
  let networkRttUs = 0;
  let clientDecodeUs = 0;
  let clientPipelineUs = 0;

  if (s.video.on === 'cast' && s.cast && s.cast.figures) {
    const f = s.cast.figures;
    captureUs = positiveNumber(f.captureUs);
    encodeUs = positiveNumber(f.encodeUs);
    hostQueueUs = positiveNumber(f.hostQueueUs);
    networkRttUs = positiveNumber(f.roundTripUs) ||
      (positiveNumber(f.roundTripMs) ? Math.round(f.roundTripMs * 1000) : 0);
    clientDecodeUs = positiveNumber(f.clientDecodeUs) ||
      (positiveNumber(f.decodeMs) ? Math.round(f.decodeMs * 1000) : 0);
    clientPipelineUs = positiveNumber(f.clientPipelineUs);
  } else {
    const viewer = activeScreenViewer(s);
    if (!viewer) return '';
    const tel = viewer.telemetry || {};
    captureUs = positiveNumber(tel.captureUs) || positiveNumber(viewer.captureUs);
    encodeUs = positiveNumber(tel.encodeUs) || positiveNumber(viewer.encodeUs);
    hostQueueUs = positiveNumber(tel.hostQueueUs) || positiveNumber(viewer.hostQueueUs);
    networkRttUs = positiveNumber(tel.networkRttUs) || positiveNumber(viewer.roundTripUs);
    clientDecodeUs = positiveNumber(tel.clientDecodeUs) || positiveNumber(viewer.clientDecodeUs);
    clientPipelineUs = positiveNumber(tel.clientPipelineUs) || positiveNumber(viewer.clientPipelineUs);
  }

  const stages = [];
  if (captureUs > 0) stages.push(t('dashboard.screen.stage.capture', [screenNumber(captureUs / 1000, 1)]));
  if (encodeUs > 0) stages.push(t('dashboard.screen.stage.encode', [screenNumber(encodeUs / 1000, 1)]));
  if (hostQueueUs > 0) stages.push(t('dashboard.screen.stage.queue', [screenNumber(hostQueueUs / 1000, 1)]));
  if (networkRttUs > 0) stages.push(t('dashboard.screen.stage.network', [screenNumber(networkRttUs / 1000, 1)]));
  if (clientDecodeUs > 0) stages.push(t('dashboard.screen.stage.decode', [screenNumber(clientDecodeUs / 1000, 1)]));

  const clientUs = clientPipelineUs > 0 ? clientPipelineUs : clientDecodeUs;
  const totalUs = captureUs + encodeUs + hostQueueUs + Math.round(networkRttUs / 2) + clientUs;
  if (totalUs > 0 && (clientPipelineUs > 0 || stages.length >= 2)) {
    stages.push(t('dashboard.screen.stage.total', [screenNumber(totalUs / 1000, 1)]));
  }
  return stages.join(' · ');
}

function setScreenRow(id, text) {
  const el = document.getElementById(id);
  if (!el) return;
  patchText(el, text);
  el.hidden = !text;
}

function renderScreenSection() {
  const s = lastScreen;
  const section = document.getElementById('screen-section');
  if (!s || !section || !dashboardActive) return;
  wireMultiStreamControlsOnce();
  const places = screenPlaces(s);
  const picture = places.find((place) => place.what === 'screen');
  const sound = places.find((place) => place.what === 'sound');
  const app = s.app && s.apps.find((listed) => listed.id === s.app.id);
  const figures = screenPictureFigures(s);
  const multiStreams = (s.multiStream && Array.isArray(s.multiStream.streams))
    ? s.multiStream.streams
    : [];
  const castList = Array.isArray(s.castDevices)
    ? s.castDevices.filter((d) => d && d.capabilityTier !== 'audio-only')
    : [];
  const showRestore = s.physicalMonitorsBlanked === true || s.blankConfirmPending === true ||
    (s.blankPhysicalSupported === true && s.blankPhysicalEnabled === true);
  // WEB-CAST-10: hide #screen-section when allowScreen is off (even if Cast TVs exist),
  // except when physical monitor restore escape hatch is active.
  const screenAllowed = s.allowScreen !== false;
  section.hidden = (
    (!screenAllowed && s.physicalMonitorsBlanked !== true && s.blankConfirmPending !== true) ||
    (!app && places.length === 0 && multiStreams.length === 0 &&
      castList.length === 0 && s.castBlocked !== true && !s.castEnded &&
      s.physicalMonitorsBlanked !== true && s.blankConfirmPending !== true)
  );
  document.getElementById('screen-stop').hidden = places.length === 0 && multiStreams.length === 0;
  const restoreBtn = document.getElementById('screen-restore-displays');
  if (restoreBtn) restoreBtn.hidden = !showRestore;
  document.getElementById('screen-dot').hidden = places.length === 0 && multiStreams.length === 0;
  setScreenRow('screen-app', app ? screenAppName(app) : '');
  setScreenRow('screen-place', picture ? picture.name : '');
  setScreenRow('screen-sound', sound ? t('dashboard.screen.sound-on', [sound.name]) : '');
  setScreenRow('screen-pipeline', screenPipelineSummary(s));
  setScreenRow('screen-figures', figures.text);
  setScreenRow('screen-telemetry', screenTelemetrySummary(s));
  document.getElementById('screen-behind').hidden = !figures.behind;
  renderActiveDisplaysStrip(s);
  renderMultiStreamRoster(s, multiStreams);
  renderCastControls(s, castList);
}

function screenAudioRouteLabel(route) {
  switch (route) {
    case 'with_stream': return t('dashboard.screen.audio-route.with-stream');
    case 'device_only': return t('dashboard.screen.audio-route.device-only');
    case 'pc_only':     return t('dashboard.screen.audio-route.pc-only');
    case 'both':        return t('dashboard.screen.audio-route.both');
    case 'off':         return t('dashboard.screen.audio-route.off');
    default:            return route || '';
  }
}

function screenDisplayLabel(s, displaySourceId) {
  if (!displaySourceId || displaySourceId === 'primary') {
    return t('settings.screen.physical-monitor.primary');
  }
  const displays = (s && s.multiStream && Array.isArray(s.multiStream.displays))
    ? s.multiStream.displays : [];
  const match = displays.find((d) => d && d.id === displaySourceId);
  if (match) return match.friendlyName || match.label || displaySourceId;
  return displaySourceId;
}

function renderActiveDisplaysStrip(s) {
  const strip = document.getElementById('screen-active-displays');
  if (!strip) return;
  const displays = (s && s.multiStream && Array.isArray(s.multiStream.displays))
    ? s.multiStream.displays.filter((d) => d && d.attachCount > 0)
    : [];
  strip.hidden = displays.length === 0;
  if (displays.length === 0) {
    if (lastActiveDisplaysSignature !== '') {
      lastActiveDisplaysSignature = '';
      setHTML(strip, '');
    }
    return;
  }
  const sig = displays.map((d) =>
    [d.id, d.label, d.width, d.height, d.refreshHz, d.hdr10 ? 1 : 0, d.attachCount].join(':')).join('|');
  if (sig === lastActiveDisplaysSignature) return;
  lastActiveDisplaysSignature = sig;
  setHTML(strip, displays.map((d) => {
    const label = d.friendlyName || d.label || d.id;
    const viewers = d.attachCount === 1
      ? t('dashboard.screen.viewers.one')
      : t('dashboard.screen.viewers.many', [String(d.attachCount)]);
    const res = d.width > 0 && d.height > 0 ? (screenSize(d) + ' · ' + d.refreshHz + ' Hz') : '';
    const hdr = d.hdr10 ? t('settings.screen.hdr.hdr10') : '';
    const text = [label, res, hdr, viewers].filter(Boolean).join(' · ');
    return '<span class="screen-display-chip">' + esc(text) + '</span>';
  }).join(''));
}

function wireMultiStreamControlsOnce() {
  if (multiStreamListenersWired) return;
  multiStreamListenersWired = true;
  const panicBtn = document.getElementById('screen-panic-mute');
  if (panicBtn) {
    panicBtn.addEventListener('click', async () => {
      const muted = !(lastScreen && lastScreen.multiStream &&
                      lastScreen.multiStream.panicMutedGuests === true);
      const res = await apiPostQuiet('/api/screen/roster/panic-mute', { muted }, 5000);
      if (res.ok && res.data && typeof res.data.supported === 'boolean') updateScreen(res.data);
      else if (!res.ok && typeof showToast === 'function') showToast(res.data.error || t('settings.toast.failed'), 'error');
    });
  }
  const roster = document.getElementById('screen-roster');
  if (roster) {
    roster.addEventListener('change', async (e) => {
      const sel = e.target.closest('select[data-stream-policy]');
      if (!sel) return;
      const sid = sel.dataset.streamPolicy;
      const res = await apiPostQuiet('/api/screen/streams/' + encodeURIComponent(sid) + '/input-policy',
                                     { inputPolicy: sel.value }, 5000);
      if (res.ok && res.data && typeof res.data.supported === 'boolean') updateScreen(res.data);
      else if (!res.ok && typeof showToast === 'function') showToast(res.data.error || t('settings.toast.failed'), 'error');
    });
    roster.addEventListener('click', async (e) => {
      const btn = e.target.closest('button[data-stream-stop]');
      if (!btn) return;
      const sid = btn.dataset.streamStop;
      const res = await api('/api/screen/streams/' + encodeURIComponent(sid), { method: 'DELETE' });
      if (res.ok && res.data && typeof res.data.supported === 'boolean') updateScreen(res.data);
      else if (!res.ok && typeof showToast === 'function') showToast(res.data.error || t('settings.toast.failed'), 'error');
    });
  }
  const castBtn = document.getElementById('screen-cast-start');
  if (castBtn) {
    castBtn.addEventListener('click', async () => {
      const targetSel = document.getElementById('screen-cast-target');
      const overlaySel = document.getElementById('screen-cast-overlay');
      const target = targetSel ? targetSel.value : '';
      if (!target) return;
      const overlay = overlaySel ? overlaySel.value : 'off';
      const res = await apiPostQuiet('/api/screen/cast', { target, sound: true, overlay }, 8000);
      if (res.ok && res.data && typeof res.data.supported === 'boolean') updateScreen(res.data);
      else if (!res.ok && typeof showToast === 'function') showToast(res.data.error || t('settings.toast.failed'), 'error');
    });
  }
  const overlaySel = document.getElementById('screen-cast-overlay');
  if (overlaySel) {
    overlaySel.addEventListener('change', async () => {
      const res = await apiPostQuiet('/api/screen/overlay', { overlay: overlaySel.value }, 5000);
      if (!res.ok && typeof showToast === 'function') showToast(res.data.error || t('settings.toast.failed'), 'error');
    });
  }
  const gsPinBtn = document.getElementById('settings-gamestream-pin-submit');
  if (gsPinBtn) {
    gsPinBtn.addEventListener('click', async () => {
      const input = document.getElementById('settings-gamestream-pin');
      const pin = input ? input.value.trim() : '';
      if (!pin) return;
      const res = await apiPostQuiet('/api/gamestream/pin', { pin }, 5000);
      if (res.ok) {
        if (input) input.value = '';
        setScreenRow('settings-gamestream-pin-status', t('settings.gamestream.pin.accepted'));
      } else {
        setScreenRow('settings-gamestream-pin-status',
                     (res.data && res.data.error) || t('settings.gamestream.pin.failed'));
      }
    });
  }
}

function renderMultiStreamRoster(s, streams) {
  const roster = document.getElementById('screen-roster');
  const panicBtn = document.getElementById('screen-panic-mute');
  if (panicBtn) {
    const hasGuests = streams.some((st) => st && st.ownerRole === 'guest');
    panicBtn.hidden = !hasGuests;
    const isMuted = Boolean(s.multiStream && s.multiStream.panicMutedGuests === true);
    patchText(panicBtn, t(isMuted ? 'dashboard.screen.panic-unmute' : 'dashboard.screen.panic-mute'));
  }
  if (!roster) return;
  roster.hidden = streams.length === 0;
  if (streams.length === 0) {
    if (lastRosterSignature !== '') {
      lastRosterSignature = '';
      setHTML(roster, '');
    }
    return;
  }
  // Keyed structural signature: rebuild markup ONLY when stream list membership changes;
  // steady-state 1 Hz ticks patch textContent in place with zero markupWrites.
  const sig = streams.map((st) =>
    [st.streamId, st.transport || '', st.ownerRole || ''].join(':')).join('|');
  if (sig !== lastRosterSignature) {
    lastRosterSignature = sig;
    const html = streams.map((st) => {
      const sid = esc(String(st.streamId));
      const owner = esc(st.deviceName || st.deviceId || st.transport || '');
      const policy = st.inputPolicy || 'view_only';
      const isEditableGuest = st.ownerRole === 'guest' && st.transport !== 'cast';
      const policyAria = esc(t('dashboard.screen.input.aria', [st.deviceName || st.deviceId || '']));
      const policyControl = isEditableGuest
        ? '<select class="form-input" data-stream-policy="' + sid + '" aria-label="' + policyAria + '">' +
            '<option value="interactive"' + (policy === 'interactive' ? ' selected' : '') + '>' + esc(t('dashboard.screen.input.interactive')) + '</option>' +
            '<option value="gamepad_only"' + (policy === 'gamepad_only' ? ' selected' : '') + '>' + esc(t('dashboard.screen.input.gamepad-only')) + '</option>' +
            '<option value="view_only"' + (policy === 'view_only' ? ' selected' : '') + '>' + esc(t('dashboard.screen.input.view-only')) + '</option>' +
          '</select>'
        : '<span class="screen-roster-badge" data-roster-badge="' + sid + '">' +
            esc(st.transport === 'cast'
              ? t('dashboard.screen.input.view-only')
              : t('dashboard.screen.role.admin')) +
          '</span>';
      return '<div class="screen-roster-row" data-stream-id="' + sid + '">' +
        '<div class="screen-roster-meta">' +
          '<span class="screen-roster-name" data-roster-name="' + sid + '">' + owner + '</span>' +
          '<span class="screen-detail" data-roster-detail="' + sid + '"></span>' +
        '</div>' +
        '<div class="screen-roster-actions">' +
          policyControl +
          '<button class="btn btn-undo btn-compact" type="button" data-stream-stop="' + sid + '">' + esc(t('dashboard.screen.stop')) + '</button>' +
        '</div>' +
      '</div>';
    }).join('');
    setHTML(roster, html);
  }
  for (const st of streams) {
    const sid = String(st.streamId);
    const detailEl = roster.querySelector('[data-roster-detail="' + sid + '"]');
    if (detailEl) {
      const parts = [
        screenDisplayLabel(s, st.displaySourceId),
        screenAudioRouteLabel(st.audioRoute),
      ].filter(Boolean);
      if (st.video && st.video.width > 0) parts.push(screenSize(st.video) + ' · ' + st.video.fps + ' fps');
      patchText(detailEl, parts.join(' · '));
    }
    const sel = roster.querySelector('select[data-stream-policy="' + sid + '"]');
    if (sel && st.inputPolicy && sel.value !== st.inputPolicy) {
      sel.value = st.inputPolicy;
    }
  }
}

function renderCastControls(s, castList) {
  const wrap = document.getElementById('screen-cast-controls');
  if (!wrap) return;
  const castActive = Boolean(s && s.video && s.video.on === 'cast');
  const castBlocked = Boolean(s && s.castBlocked === true);
  const castEnded = s && s.castEnded ? s.castEnded : null;
  wrap.hidden = castList.length === 0 && !castActive && !castBlocked && !castEnded;
  let statusNote = '';
  if (castBlocked) {
    statusNote = t('dashboard.screen.cast.blocked');
  } else if (castEnded && castEnded.name) {
    statusNote = t('dashboard.screen.cast.ended', [castEnded.name]);
  }
  setScreenRow('screen-cast-status-note', statusNote);
  const overlayRow = document.getElementById('screen-cast-overlay-row');
  if (overlayRow) overlayRow.hidden = !castActive;
  const sel = document.getElementById('screen-cast-target');
  if (!sel) return;
  const sig = castList.map((d) => String(d.id) + ':' + String(d.name)).join('|');
  if (sig !== lastCastTargetsSignature) {
    lastCastTargetsSignature = sig;
    const html = castList.map((d) => {
      const suffix = (d.nativeDish && d.nativeDish.online)
        ? ' · ' + t('dashboard.screen.cast.native-available')
        : '';
      return '<option value="' + esc(d.id) + '">' + esc((d.name || d.id) + suffix) + '</option>';
    }).join('');
    setHTML(sel, html);
  }
  const chosen = castList.find((d) => d.id === sel.value);
  const nativeHint = (chosen && chosen.nativeDish)
    ? t('dashboard.screen.cast.native-hint', [chosen.nativeDish.name || chosen.name])
    : '';
  setScreenRow('screen-cast-native-hint', nativeHint);
}

async function stopScreen() {
  const btn = document.getElementById('screen-stop');
  const restore = setButtonLoading(btn);
  const res = await api('/api/screen/stop', { method: 'POST' });
  restore();
  if (!res.ok) {
    showDashError(res.data.error);
    return;
  }
  hideDashError();
  updateScreen(res.data);
}
