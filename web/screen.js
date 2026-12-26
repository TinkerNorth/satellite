// The PC's screen and sound on the operator's page: the Settings card "Screen and sound"
// and the Dashboard's Screen section. Both draw the one state the server pushes each
// second (the `screen` event, which is GET /api/screen). It says what it means by codes,
// and every word is looked up by them.

let lastScreen = null;

function updateScreen(s) {
  lastScreen = s;
  renderScreenCard();
  renderScreenSection();
  settingsRenderPortStops();
  scheduleDeviceListRender();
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

function renderScreenCard() {
  const s = lastScreen;
  if (!s || activeViewId !== 'view-settings') return;
  renderScreenSwitch(s);
  setText('settings-screen-hint',
          s.supported ? t('settings.screen.hint') : screenReasonText('screen', s.reason));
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
  const places = screenPlaces(s);
  const picture = places.find((place) => place.what === 'screen');
  const sound = places.find((place) => place.what === 'sound');
  const app = s.app && s.apps.find((listed) => listed.id === s.app.id);
  const figures = screenPictureFigures(s);
  section.hidden = !app && places.length === 0;
  document.getElementById('screen-stop').hidden = places.length === 0;
  document.getElementById('screen-dot').hidden = places.length === 0;
  setScreenRow('screen-app', app ? screenAppName(app) : '');
  setScreenRow('screen-place', picture ? picture.name : '');
  setScreenRow('screen-sound', sound ? t('dashboard.screen.sound-on', [sound.name]) : '');
  setScreenRow('screen-figures', figures.text);
  document.getElementById('screen-behind').hidden = !figures.behind;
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
