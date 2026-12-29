let settingsSavedConfig = {
  udpPort: 9876, screenPort: 9880, allowScreen: false, autoStart: false, allowMouseControl: false,
  allowKeyboardControl: false, allowClipboardSync: false, allowRemoteSleep: false,
  discoverLocalGames: true, sessionMode: 'auto', onGameExit: 'desktop',
  gamestreamHost: false, gamestreamHttpPort: 47989, gamestreamAllowDoubleRefresh: true,
  discoveryBroadcast: true, allowReversePairingWhenWindowClosed: true,
  screenDisplayStrategy: 'auto', screenMatchClientMode: true, screenRefreshMultiplier: '2x',
  screenBlankPhysicalMonitors: false, screenHdrMode: 'auto', screenPhysicalDisplayId: '',
  screenSoundStrategy: 'auto',
  controllerAudio: true, controllerAudioMic: true, controllerAudioSpeaker: true,
  controllerAudioHaptics: true, controllerAudioKeepDefaultDevice: true,
  crashReporting: false,
};

// The audio sub-switches, which all follow one pattern: DOM id, saved-config
// key and POST key are the same string.
const SETTINGS_AUDIO_KEYS = [
  'controllerAudioMic', 'controllerAudioSpeaker', 'controllerAudioHaptics',
  'controllerAudioKeepDefaultDevice',
];

// Same DOM-id/config-key/POST-key convention as the audio switches, but NOT
// gated by the controller-audio master switch, and with the opposite default:
// an absent key reads as OFF. These are consent switches, so a server that
// predates them, or one that never answered, must not be shown as opted in.
const SETTINGS_OPTIN_KEYS = [
  'crashReporting', 'allowScreen', 'allowClipboardSync', 'allowRemoteSleep', 'gamestreamHost',
];

// The ports, each with a Save and an Undo of its own: DOM id, saved-config key and
// POST key are the same string, and the reply says why it refused one in
// `<key>Reason`. The words are for one that is no port or out of range.
const SETTINGS_PORTS = {
  udpPort: 'settings.udp-port.error',
  screenPort: 'settings.screen-port.error',
};
const MIN_PORT = 1024;
const MAX_PORT = 65535;

let settingsListenersWired = false;

function settingsOptInEl(key) { return document.getElementById('settings-' + key); }

function settingsAudioEl(key) { return document.getElementById('settings-' + key); }

function settingsApplyGamestreamSubState() {
  const hostToggle = document.getElementById('settings-gamestreamHost');
  const show = Boolean(hostToggle && hostToggle.checked);
  const pinRow = document.getElementById('settings-gamestream-pin-row');
  const dblRow = document.getElementById('settings-gamestream-double-refresh-row');
  if (pinRow) pinRow.hidden = !show;
  if (dblRow) dblRow.hidden = !show;
}

function settingsApplyAudioSubState() {
  const master = document.getElementById('settings-controllerAudio');
  const sub = document.getElementById('settings-audio-sub');
  if (!master || !sub) return;
  const off = !master.checked;
  sub.classList.toggle('is-dimmed', off);
}

function settingsPortEl(key, part) {
  return document.getElementById('settings-' + key + (part ? '-' + part : ''));
}

function settingsPortDirty(key) {
  const el = settingsPortEl(key);
  return !!el && el.value.trim() !== String(settingsSavedConfig[key]);
}

function settingsAnyPortDirty() { return Object.keys(SETTINGS_PORTS).some(settingsPortDirty); }

// The number in the field, or null for what is no port.
function settingsPortTyped(key) {
  const port = Number(settingsPortEl(key).value);
  return Number.isInteger(port) && port >= MIN_PORT && port <= MAX_PORT ? port : null;
}

function settingsRenderPort(key) {
  const input = settingsPortEl(key);
  if (!input) return;
  const dirty = settingsPortDirty(key);
  settingsPortEl(key, 'save').disabled = !dirty;
  settingsPortEl(key, 'undo').disabled = !dirty;
  input.setAttribute('aria-invalid', settingsPortTyped(key) === null ? 'true' : 'false');
  settingsRenderPortStops();
}

// Another screen port ends the picture and the sound, which Save says beforehand.
function settingsRenderPortStops() {
  const places = settingsPortDirty('screenPort') ? screenPlaces(lastScreen) : [];
  setText('settings-screenPort-stops',
          places.map((place) => t('settings.screen-port.stops-' + place.what, [place.name])).join(' '));
}

function settingsClearPortWords(key) {
  settingsSetPortError(key, '');
  settingsSetPortStatus(key, '', false);
}

function settingsPortEdited(key) {
  settingsClearPortWords(key);
  settingsRenderPort(key);
}

function settingsShowSavedPort(key) {
  const el = settingsPortEl(key);
  if (el) el.value = settingsSavedConfig[key];
  settingsRenderPort(key);
}

function settingsUndoPort(key) {
  settingsClearPortWords(key);
  settingsShowSavedPort(key);
}

function settingsSetPortError(key, msg) {
  const el = settingsPortEl(key, 'error');
  if (el) el.textContent = msg;
}

function settingsSetPortStatus(key, msg, ok) {
  const el = settingsPortEl(key, 'status');
  if (!el) return;
  el.textContent = msg;
  el.classList.toggle('ok', ok);
}

// A refused port is never kept: the field shows the one in use, and the line under it why.
function settingsRefusePort(key, reason, asked) {
  settingsShowSavedPort(key);
  settingsSetPortError(key, reason === 'outOfRange'
    ? t(SETTINGS_PORTS[key])
    : t('settings.port.refused.' + reason, [asked, settingsSavedConfig[key]]));
}

async function settingsSaveImmediateToggle(el, savedKey, postKey, opts = {}) {
  if (!el) return;
  const nextVal = !!el.checked;
  el.disabled = true;
  el.setAttribute('aria-busy', 'true');
  const payload = {};
  payload[postKey] = nextVal;
  const res = await apiPostQuiet('/api/config', payload, 5000);
  el.disabled = false;
  el.removeAttribute('aria-busy');

  if (!res.ok) {
    el.checked = !!settingsSavedConfig[savedKey];
    if (opts.onChange) opts.onChange();
    if (typeof showToast === 'function') {
      showToast(res.status === 0 ? t('settings.save.unreachable') : t('settings.toast.failed'), 'error');
    }
    return;
  }

  settingsSavedConfig[savedKey] = nextVal;
  if (opts.onChange) opts.onChange();
  if (typeof showToast === 'function') showToast(t('settings.toast.saved'), 'ok');

  if (opts.refreshCrashStatus) {
    await settingsRefreshCrashStatus();
  }
  if (opts.refreshScreen && typeof refreshScreenOverview === 'function') {
    await refreshScreenOverview();
  }
}

async function settingsSaveImmediateSelect(el, savedKey, postKey) {
  if (!el) return;
  const nextVal = el.value;
  el.disabled = true;
  el.setAttribute('aria-busy', 'true');
  const payload = {};
  payload[postKey] = nextVal;
  const res = await apiPostQuiet('/api/config', payload, 5000);
  el.disabled = false;
  el.removeAttribute('aria-busy');

  const rejected = Boolean(res.data && res.data[postKey + 'Rejected']);
  if (!res.ok || rejected) {
    el.value = settingsSavedConfig[savedKey];
    if (typeof showToast === 'function') {
      showToast(res.status === 0 ? t('settings.save.unreachable') : t('settings.toast.failed'), 'error');
    }
    return;
  }

  settingsSavedConfig[savedKey] = nextVal;
  if (typeof showToast === 'function') showToast(t('settings.toast.saved'), 'ok');
  if (typeof refreshScreenOverview === 'function') await refreshScreenOverview();
}

async function settingsRefreshCrashStatus() {
  try {
    const r = await fetch('/api/status');
    if (!r.ok) return;
    const d = await r.json();
    settingsSavedConfig.crashReporting = d.crashReporting === true;
    const el = settingsOptInEl('crashReporting');
    if (el) el.checked = settingsSavedConfig.crashReporting;
    settingsRenderCrashReportingHint(d.crashReportingActive === true,
                                     settingsSavedConfig.crashReporting === true);
  } catch (e) { /* ignore */ }
}

async function settingsSavePort(key) {
  settingsClearPortWords(key);

  // The server takes nothing but a number, and an empty field is none.
  const asked = settingsPortTyped(key);
  if (asked === null) {
    settingsRefusePort(key, 'outOfRange', asked);
    return;
  }

  const res = await apiPost('/api/config', { [key]: asked });

  // Only commit saved-state when the server confirmed the write, else a
  // failed POST would clear the dirty flag and look like a success.
  if (!res.ok) {
    settingsSetPortStatus(key,
      res.status === 0
        ? t('settings.save.unreachable')
        : t('settings.save.failed', [(res.data && res.data.error) || t('settings.save.server-error')]),
      false);
    return;
  }

  // The server owns what it accepts, so re-seed the field from its echoed
  // port rather than assuming our request stuck verbatim.
  const reply = res.data || {};
  settingsSavedConfig[key] = typeof reply[key] === 'number' ? reply[key] : asked;
  if (reply[key + 'Rejected']) {
    settingsRefusePort(key, reply[key + 'Reason'], asked);
    return;
  }
  settingsShowSavedPort(key);
  settingsSetPortStatus(key, t('settings.port.saved'), true);
  if (typeof showToast === 'function') showToast(t('settings.port.saved'), 'ok');
  initNetworkSettings();
}

// Inactive means the responder couldn't bind 5353, so discovery falls back to
// the legacy beacon; flag it with the warning colour.
function settingsRenderMdnsStatus(active) {
  const el = document.getElementById('settings-mdns-status');
  if (!el) return;
  el.textContent = active ? t('settings.mdns.active') : t('settings.mdns.inactive');
  el.classList.toggle('tone-success', !!active);
  el.classList.toggle('tone-warning', !active);
}

function wireSettingsListenersOnce() {
  if (settingsListenersWired) return;
  settingsListenersWired = true;

  const themeSel = document.getElementById('settings-theme');
  if (themeSel) {
    themeSel.addEventListener('change', () => {
      if (typeof setDishTheme === 'function') setDishTheme(themeSel.value);
      if (typeof showToast === 'function') showToast(t('settings.toast.theme'), 'ok');
    });
  }

  Object.keys(SETTINGS_PORTS).forEach((key) => {
    settingsPortEl(key).addEventListener('input', () => settingsPortEdited(key));
    settingsPortEl(key, 'save').addEventListener('click', () => settingsSavePort(key));
    settingsPortEl(key, 'undo').addEventListener('click', () => settingsUndoPort(key));
  });

  document.getElementById('settings-btnScreenCheck').addEventListener('click', checkScreen);
  document.getElementById('settings-screen-lines').addEventListener('click', handleScreenLineClick);

  [
    'screenDisplayStrategy',
    'screenPhysicalDisplayId',
    'screenRefreshMultiplier',
    'screenHdrMode',
    'screenSoundStrategy',
    'sessionMode',
    'onGameExit',
  ].forEach((k) => {
    const sel = document.getElementById('settings-' + k);
    if (sel) sel.addEventListener('change', () => settingsSaveImmediateSelect(sel, k, k));
  });

  const discoverGamesEl = document.getElementById('settings-discoverLocalGames');
  if (discoverGamesEl) {
    discoverGamesEl.addEventListener('change', () =>
      settingsSaveImmediateToggle(discoverGamesEl, 'discoverLocalGames', 'discoverLocalGames', {
        refreshScreen: true,
      }));
  }

  const gsDoubleEl = document.getElementById('settings-gamestreamAllowDoubleRefresh');
  if (gsDoubleEl) {
    gsDoubleEl.addEventListener('change', () =>
      settingsSaveImmediateToggle(
        gsDoubleEl, 'gamestreamAllowDoubleRefresh', 'gamestreamAllowDoubleRefresh'));
  }

  const matchClientEl = document.getElementById('settings-screenMatchClientMode');
  if (matchClientEl) {
    matchClientEl.addEventListener('change', () =>
      settingsSaveImmediateToggle(matchClientEl, 'screenMatchClientMode', 'screenMatchClientMode', {
        refreshScreen: true,
      }));
  }

  const blankMonitorsEl = document.getElementById('settings-screenBlankPhysicalMonitors');
  if (blankMonitorsEl) {
    blankMonitorsEl.addEventListener('change', () =>
      settingsSaveImmediateToggle(
        blankMonitorsEl, 'screenBlankPhysicalMonitors', 'screenBlankPhysicalMonitors', {
          refreshScreen: true,
        }));
  }

  if (typeof wireBlankConfirmButtonsOnce === 'function') wireBlankConfirmButtonsOnce();

  const cdbToggle = document.getElementById('settings-controllerDbUpdates');
  if (cdbToggle) cdbToggle.addEventListener('change', controllerDbToggle);

  const cdbCheck = document.getElementById('settings-btnCdbCheck');
  if (cdbCheck) cdbCheck.addEventListener('click', controllerDbCheck);

  const auto = document.getElementById('settings-autoStart');
  if (auto) {
    auto.addEventListener('change', () =>
      settingsSaveImmediateToggle(auto, 'autoStart', 'autoStart'));
  }

  const mouse = document.getElementById('settings-allowMouseControl');
  if (mouse) {
    mouse.addEventListener('change', async () => {
      const nextVal = !!mouse.checked;
      mouse.disabled = true;
      mouse.setAttribute('aria-busy', 'true');
      const res = await apiPostQuiet('/api/config', {
        allowKeyboardAndMouseControl: nextVal,
        allowMouseControl: nextVal,
        allowKeyboardControl: nextVal,
      }, 5000);
      mouse.disabled = false;
      mouse.removeAttribute('aria-busy');
      if (!res.ok) {
        mouse.checked = !!(settingsSavedConfig.allowMouseControl || settingsSavedConfig.allowKeyboardControl);
        if (typeof showToast === 'function') {
          showToast(res.status === 0 ? t('settings.save.unreachable') : t('settings.toast.failed'), 'error');
        }
        return;
      }
      settingsSavedConfig.allowMouseControl = nextVal;
      settingsSavedConfig.allowKeyboardControl = nextVal;
      if (typeof showToast === 'function') showToast(t('settings.toast.saved'), 'ok');
    });
  }

  const broadcast = document.getElementById('settings-discoveryBroadcast');
  if (broadcast) {
    broadcast.addEventListener('change', () =>
      settingsSaveImmediateToggle(broadcast, 'discoveryBroadcast', 'discoveryBroadcastEnabled'));
  }

  const allowAnytimePair = document.getElementById('settings-allowReversePairingWhenWindowClosed');
  if (allowAnytimePair) {
    allowAnytimePair.addEventListener('change', () =>
      settingsSaveImmediateToggle(allowAnytimePair, 'allowReversePairingWhenWindowClosed',
        'allowReversePairingWhenWindowClosed'));
  }

  const audio = document.getElementById('settings-controllerAudio');
  if (audio) {
    audio.addEventListener('change', () => {
      settingsApplyAudioSubState();
      settingsSaveImmediateToggle(audio, 'controllerAudio', 'controllerAudio', {
        onChange: settingsApplyAudioSubState,
      });
    });
  }

  SETTINGS_AUDIO_KEYS.forEach((k) => {
    const el = settingsAudioEl(k);
    if (el) {
      el.addEventListener('change', () => settingsSaveImmediateToggle(el, k, k));
    }
  });

  const refreshLibBtn = document.getElementById('settings-btnRefreshLibrary');
  if (refreshLibBtn) {
    refreshLibBtn.addEventListener('click', async () => {
      refreshLibBtn.disabled = true;
      const res = await apiPostQuiet('/api/screen/apps/refresh', {}, 8000);
      refreshLibBtn.disabled = false;
      if (res.ok && res.data && typeof res.data.supported === 'boolean') {
        updateScreen(res.data);
        if (typeof showToast === 'function') showToast(t('settings.screen.refresh-library.done'), 'ok');
      } else if (!res.ok && typeof showToast === 'function') {
        showToast((res.data && res.data.error) || t('settings.toast.failed'), 'error');
      }
    });
  }

  SETTINGS_OPTIN_KEYS.forEach((k) => {
    const el = settingsOptInEl(k);
    if (el) {
      el.addEventListener('change', () => {
        if (k === 'gamestreamHost') settingsApplyGamestreamSubState();
        settingsSaveImmediateToggle(el, k, k, {
          refreshCrashStatus: k === 'crashReporting',
          onChange: k === 'gamestreamHost' ? settingsApplyGamestreamSubState : undefined,
        });
      });
    }
  });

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

  const ifaceSel = document.getElementById('settings-interface');
  if (ifaceSel) ifaceSel.addEventListener('change', settingsInterfaceChange);

  window.addEventListener('beforeunload', (e) => {
    if (typeof activeViewId !== 'undefined' && activeViewId === 'view-settings' && settingsAnyPortDirty()) {
      e.preventDefault();
      e.returnValue = '';
    }
  });
}

async function initSettings() {
  wireSettingsListenersOnce();
  controllerDbRefresh();
  // Re-seed the updates form from the next snapshot in case prefs changed in
  // another tab while we were on /dashboard.
  if (typeof updatesResetForm === 'function') updatesResetForm();
  if (typeof ensureSSE === 'function') ensureSSE();

  const themeSel = document.getElementById('settings-theme');
  if (themeSel && typeof getDishTheme === 'function') {
    themeSel.value = getDishTheme();
  }

  try {
    const r = await fetch('/api/status');
    const d = await r.json();
    Object.keys(SETTINGS_PORTS).forEach((key) => {
      if (typeof d[key] === 'number') settingsSavedConfig[key] = d[key];
    });
    settingsSavedConfig.autoStart = d.autoStart;
    // D-99 unified off-by-default keyboard & mouse control (accepts legacy separate keys).
    const allowKm = d.allowMouseControl === true || d.allowKeyboardControl === true;
    settingsSavedConfig.allowMouseControl = allowKm;
    settingsSavedConfig.allowKeyboardControl = allowKm;
    if (typeof d.screenDisplayStrategy === 'string') {
      settingsSavedConfig.screenDisplayStrategy = d.screenDisplayStrategy;
    }
    if (typeof d.screenMatchClientMode === 'boolean') {
      settingsSavedConfig.screenMatchClientMode = d.screenMatchClientMode;
    }
    if (typeof d.screenRefreshMultiplier === 'string') {
      settingsSavedConfig.screenRefreshMultiplier = d.screenRefreshMultiplier;
    }
    if (typeof d.screenBlankPhysicalMonitors === 'boolean') {
      settingsSavedConfig.screenBlankPhysicalMonitors = d.screenBlankPhysicalMonitors;
    }
    if (typeof d.screenHdrMode === 'string') {
      settingsSavedConfig.screenHdrMode = d.screenHdrMode;
    }
    if (typeof d.screenPhysicalDisplayId === 'string') {
      settingsSavedConfig.screenPhysicalDisplayId = d.screenPhysicalDisplayId;
    }
    if (typeof d.screenSoundStrategy === 'string') {
      settingsSavedConfig.screenSoundStrategy = d.screenSoundStrategy;
    }
    if (typeof d.sessionMode === 'string') settingsSavedConfig.sessionMode = d.sessionMode;
    if (typeof d.onGameExit === 'string') settingsSavedConfig.onGameExit = d.onGameExit;
    settingsSavedConfig.discoverLocalGames = d.discoverLocalGames !== false;
    settingsSavedConfig.gamestreamAllowDoubleRefresh = d.gamestreamAllowDoubleRefresh !== false;
    const discoverEl = document.getElementById('settings-discoverLocalGames');
    if (discoverEl) discoverEl.checked = settingsSavedConfig.discoverLocalGames;
    const smEl = document.getElementById('settings-sessionMode');
    if (smEl) smEl.value = settingsSavedConfig.sessionMode;
    const ogeEl = document.getElementById('settings-onGameExit');
    if (ogeEl) ogeEl.value = settingsSavedConfig.onGameExit;
    const gsDblEl = document.getElementById('settings-gamestreamAllowDoubleRefresh');
    if (gsDblEl) gsDblEl.checked = settingsSavedConfig.gamestreamAllowDoubleRefresh;
    // Absent key (pre-1.6 server) defaults to on, matching the config default.
    settingsSavedConfig.discoveryBroadcast = d.discoveryBroadcastEnabled !== false;
    settingsSavedConfig.allowReversePairingWhenWindowClosed =
      d.allowReversePairingWhenWindowClosed !== false;
    // Same rule for a server that predates controller audio: absent is on.
    settingsSavedConfig.controllerAudio = d.controllerAudio !== false;
    SETTINGS_AUDIO_KEYS.forEach((k) => { settingsSavedConfig[k] = d[k] !== false; });
    // `=== true`, not `!== false`: consent defaults to off when the server
    // says nothing, which is the reverse of every switch above.
    SETTINGS_OPTIN_KEYS.forEach((k) => { settingsSavedConfig[k] = d[k] === true; });

    const autoEl = document.getElementById('settings-autoStart');
    if (autoEl) autoEl.checked = d.autoStart;
    const mouseEl = document.getElementById('settings-allowMouseControl');
    if (mouseEl) mouseEl.checked = settingsSavedConfig.allowMouseControl;
    const broadcastEl = document.getElementById('settings-discoveryBroadcast');
    if (broadcastEl) broadcastEl.checked = settingsSavedConfig.discoveryBroadcast;
    const allowAnytimePairEl =
      document.getElementById('settings-allowReversePairingWhenWindowClosed');
    if (allowAnytimePairEl) {
      allowAnytimePairEl.checked = settingsSavedConfig.allowReversePairingWhenWindowClosed;
    }
    const audioEl = document.getElementById('settings-controllerAudio');
    if (audioEl) audioEl.checked = settingsSavedConfig.controllerAudio;
    SETTINGS_AUDIO_KEYS.forEach((k) => {
      const el = settingsAudioEl(k);
      if (el) el.checked = settingsSavedConfig[k];
    });
    SETTINGS_OPTIN_KEYS.forEach((k) => {
      const el = settingsOptInEl(k);
      if (el) el.checked = settingsSavedConfig[k];
    });
    settingsApplyAudioSubState();
    settingsApplyGamestreamSubState();
    settingsRenderCrashReportingHint(d.crashReportingActive === true,
                                     settingsSavedConfig.crashReporting === true);
    settingsRenderMdnsStatus(d.mdnsResponderActive === true);
  } catch (e) { /* ignore */ }

  Object.keys(SETTINGS_PORTS).forEach(settingsUndoPort);
  if (!lastScreen && typeof refreshScreenOverview === 'function') {
    await refreshScreenOverview();
  }
  renderScreenCard();

  // "Start with Windows" reads odd on Mac/Linux, so adapt the label per OS.
  try {
    const vr = await fetch('/api/version');
    if (vr.ok) {
      const v = await vr.json();
      if (typeof setScreenHostPlatform === 'function') setScreenHostPlatform(v.platformId || '');
      const lbl = document.getElementById('settings-autoStart-label');
      if (lbl) {
        switch (v.platformId) {
          case 'macos':           lbl.textContent = t('settings.autostart.login'); break;
          case 'linux-appimage':
          case 'linux-deb':
          case 'linux-portable':  lbl.textContent = t('settings.autostart.login'); break;
          default:                lbl.textContent = t('settings.autostart.windows');
        }
      }
    }
  } catch (e) { /* ignore */ }

  if (typeof updatesFetch === 'function') updatesFetch();

  initNetworkSettings();
}

async function initNetworkSettings() {
  const d = await getNetInfo();
  if (!d) return;
  settingsRenderInterfaceOptions(d);
  settingsRenderNetWarning(d);
}

function settingsRenderInterfaceOptions(d) {
  const sel = document.getElementById('settings-interface');
  if (!sel) return;
  let html = '<option value="">' + esc(t('netinfo.interface.auto')) + '</option>';
  if (Array.isArray(d.interfaces)) {
    for (const f of d.interfaces) {
      const tag = f.physical ? '' : ' ' + t('netinfo.virtual');
      const label = (f.name || '') + ': ' + (f.ip || '') + tag;
      html += '<option value="' + esc(f.name) + '">' + esc(label) + '</option>';
    }
  }
  sel.innerHTML = html;
  sel.value = d.selected || '';
}

function settingsRenderNetWarning(d) {
  const el = document.getElementById('settings-net-warning');
  if (!el) return;
  if (d.category === 'public' && !d.allowPublic) {
    el.innerHTML = '<span>' + esc(t('netinfo.public.warn')) + ' </span>' +
      '<button class="btn btn-save btn-compact" id="settings-allow-public" type="button">' +
      esc(t('netinfo.public.allow')) + '</button> ' +
      '<span id="settings-allow-public-status"></span>';
    el.classList.add('show');
    const btn = document.getElementById('settings-allow-public');
    if (btn) btn.addEventListener('click', settingsAllowPublic);
    return;
  }
  const fwState = d.firewall && d.firewall.supported ? d.firewall.state : '';
  if (fwState === 'missing' || fwState === 'wrong-profile') {
    el.innerHTML = '<span>' + esc(t('netinfo.firewall.warn')) + '</span>';
    el.classList.add('show');
    return;
  }
  el.classList.remove('show');
  el.innerHTML = '';
}

async function settingsAllowPublic() {
  const status = document.getElementById('settings-allow-public-status');
  if (status) status.textContent = t('netinfo.public.allowing');
  const res = await apiPost('/api/network/allow-public', {});
  if (res.ok && res.data && res.data.ok) {
    if (status) status.textContent = t('netinfo.public.allowed');
    initNetworkSettings();
  } else {
    if (status) status.textContent = t('netinfo.public.cancelled');
  }
}

async function settingsInterfaceChange() {
  const sel = document.getElementById('settings-interface');
  if (!sel) return;
  const res = await apiPostQuiet('/api/config', { networkInterface: sel.value }, 5000);
  const note = document.getElementById('settings-interface-note');
  if (note) note.textContent = res.ok ? t('netinfo.restart-note') : t('settings.save.unreachable');
  if (typeof showToast === 'function') {
    showToast(res.ok ? t('settings.toast.saved') : t('settings.save.unreachable'), res.ok ? 'ok' : 'error');
  }
  initNetworkSettings();
}

// A build with no DSN compiled in cannot transmit no matter what the switch
// says, and the UI must not imply otherwise. This is the honest-label rule:
// say "on, and sending" only when the server confirms it actually armed.
function settingsRenderCrashReportingHint(active, wanted) {
  const el = document.getElementById('settings-crashReporting-status');
  if (!el) return;
  if (!wanted) { el.textContent = t('settings.crash.status.off'); return; }
  el.textContent = active ? t('settings.crash.status.on')
                          : t('settings.crash.status.unavailable');
}

if (typeof registerView === 'function') {
  registerView('view-settings', {
    enter: initSettings,
    leave: () => {
      setScreenCheckResult('');
      setText('settings-screen-restore-status', '');
    },
    canLeave: () => !settingsAnyPortDirty(),
    discard: () => Object.keys(SETTINGS_PORTS).forEach(settingsUndoPort),
  });
}

// The controller database block beside the update check: version and source,
// the last check's time and result, its own switch and "Check now".
const CONTROLLER_DB_POLL_MS = 1000;
const CONTROLLER_DB_POLL_LIMIT = 30;

function controllerDbLastText(s) {
  if (s.checking) return t('settings.controller-db.checking');
  if (!s.lastCheckAt) return t('settings.controller-db.never');
  const when = new Date(s.lastCheckAt).toLocaleString();
  return when + ' · ' + t('settings.controller-db.result.' + s.lastCheckResult);
}

function controllerDbRender(s) {
  const version = document.getElementById('settings-cdb-version');
  const last = document.getElementById('settings-cdb-last');
  const toggle = document.getElementById('settings-controllerDbUpdates');
  const check = document.getElementById('settings-btnCdbCheck');
  const source = t('settings.controller-db.source.' + s.source);
  if (version) version.textContent = t('settings.controller-db.version-value', [s.activeVersion, source]);
  if (last) last.textContent = controllerDbLastText(s);
  if (toggle) toggle.checked = s.enabled === true;
  // Off means no request leaves the host, "Check now" included.
  if (check) check.disabled = s.enabled !== true || s.checking === true;
}

async function controllerDbRefresh() {
  const res = await apiRequest('/api/controller-db/status');
  if (res.ok) controllerDbRender(res.data);
  return res;
}

async function controllerDbToggle() {
  const toggle = document.getElementById('settings-controllerDbUpdates');
  const res = await apiPostQuiet('/api/config', { controllerDbUpdates: toggle.checked }, 5000);
  if (typeof showToast === 'function') {
    showToast(res.ok ? t('settings.toast.saved') : t('settings.toast.failed'), res.ok ? 'ok' : 'error');
  }
  controllerDbRefresh();
}

// The check runs on Satellite's worker; poll until it settles.
async function controllerDbCheck() {
  const before = await apiRequest('/api/controller-db/status');
  const startedAt = before.ok ? before.data.lastCheckAt : null;
  await apiPostQuiet('/api/controller-db/check', {}, 5000);
  for (let i = 0; i < CONTROLLER_DB_POLL_LIMIT; i++) {
    await new Promise((resolve) => setTimeout(resolve, CONTROLLER_DB_POLL_MS));
    const res = await controllerDbRefresh();
    const settled = res.ok && !res.data.checking && res.data.lastCheckAt !== startedAt;
    if (settled) return;
  }
}
