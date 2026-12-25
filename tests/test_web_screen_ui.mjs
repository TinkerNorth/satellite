// SPDX-License-Identifier: LGPL-3.0-or-later

// What the operator reads of the PC's screen and sound: the Settings card, the screen
// port's field, the Dashboard's Screen section and the lines on a paired device. The real
// scripts run against the ids of the real page and the real catalogs, fed with what the
// server sends, so an id the page lacks or a word that differs from the design fails here.
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import vm from 'node:vm';
import { fileURLToPath } from 'node:url';

const webDir = path.resolve(path.dirname(fileURLToPath(import.meta.url)), '..', 'web');
const readWeb = (file) => fs.readFileSync(path.join(webDir, file), 'utf8');

const SCRIPTS = ['i18n.js', 'common.js', 'loaders.js', 'updates.js', 'dashboard.js', 'screen.js',
  'settings.js'];

// ---- a page small enough to read ----------------------------------------------

class PageElement {
  constructor(tag, attributes) {
    this.tagName = tag.toUpperCase();
    this.attributes = new Map(attributes);
    this.hidden = this.attributes.has('hidden');
    this.disabled = this.attributes.has('disabled');
    this.checked = this.attributes.has('checked');
    this.value = this.attributes.get('value') || '';
    this.style = {};
    this.dataset = {};
    this.listeners = new Map();
    this.markup = '';
    this.markupWrites = 0;
    this.text = '';
    const classes = new Set((this.attributes.get('class') || '').split(' '));
    this.classList = {
      add: (...names) => names.forEach((name) => classes.add(name)),
      remove: (...names) => names.forEach((name) => classes.delete(name)),
      contains: (name) => classes.has(name),
      toggle: (name, on) => (on ? classes.add(name) : classes.delete(name)),
    };
  }
  get value() { return this.typed; }
  set value(value) { this.typed = String(value); }
  get innerHTML() { return this.markup; }
  set innerHTML(markup) {
    this.markupWrites++;
    this.markup = String(markup);
    this.text = '';
  }
  get textContent() { return this.text || wordsOf(this.markup); }
  set textContent(text) {
    this.text = String(text);
    this.markup = '';
  }
  get firstElementChild() { return null; }
  getAttribute(name) { return this.attributes.get(name) ?? null; }
  setAttribute(name, value) { this.attributes.set(name, String(value)); }
  removeAttribute(name) { this.attributes.delete(name); }
  querySelectorAll() { return []; }
  addEventListener(type, listener) {
    this.listeners.set(type, [...(this.listeners.get(type) || []), listener]);
  }
  async fire(type, event = {}) {
    for (const listener of this.listeners.get(type) || []) await listener(event);
  }
  // A click on a button inside this element's own markup.
  async clickInside(act) {
    assert.ok(this.markup.includes(`data-act="${act}"`), `no ${act} to click`);
    const button = new PageElement('button', []);
    button.dataset.act = act;
    button.closest = () => button;
    await this.fire('click', { target: button });
  }
}

function wordsOf(markup) {
  return markup.replace(/<[^>]*>/g, ' ').replace(/&#39;/g, "'").replace(/&quot;/g, '"')
    .replace(/&lt;/g, '<').replace(/&gt;/g, '>').replace(/&amp;/g, '&')
    .replace(/\s+/g, ' ').trim();
}

function elementsOf(html) {
  const elements = [];
  for (const [, tag, rest] of html.matchAll(/<([a-z][a-z0-9]*)((?:\s+[a-z0-9-]+(?:="[^"]*")?)*)\s*\/?>/g)) {
    const attributes = [...rest.matchAll(/([a-z0-9-]+)(?:="([^"]*)")?/g)]
      .map(([, name, value]) => [name, value ?? '']);
    elements.push(new PageElement(tag, attributes));
  }
  return elements;
}

const json = (data, status = 200) => ({ ok: status < 400, status, json: async () => data });

// The page on one of its views. `answers` maps `METHOD path` to what the server replies.
async function openPage({ at, language = 'en', answers = {} }) {
  const elements = elementsOf(readWeb('index.html'));
  const byId = new Map(elements.map((el) => [el.getAttribute('id'), el]));
  const asked = [];
  const ctx = {
    console, Intl, URLSearchParams, AbortSignal, queueMicrotask, setTimeout, clearTimeout,
    setInterval: () => 0,
    clearInterval: () => {},
    CustomEvent: class { constructor(type) { this.type = type; } },
    EventSource: class { addEventListener() {} close() {} },
    HTMLElement: PageElement,
    navigator: { language, languages: [language] },
    location: { pathname: at, search: '' },
    history: { pushState: () => {}, replaceState: () => {} },
    localStorage: { getItem: () => null, setItem: () => {}, removeItem: () => {} },
    getComputedStyle: () => ({ getPropertyValue: () => '' }),
    addEventListener: () => {},
    document: {
      hidden: false,
      readyState: 'complete',
      activeElement: null,
      documentElement: new PageElement('html', []),
      body: new PageElement('body', []),
      getElementById: (id) => byId.get(id) || null,
      querySelector: () => null,
      querySelectorAll: (selector) => {
        const attribute = selector.match(/^\[([a-z0-9-]+)\]$/);
        return attribute ? elements.filter((el) => el.attributes.has(attribute[1])) : [];
      },
      contains: () => true,
      addEventListener: () => {},
      dispatchEvent: () => {},
    },
    async fetch(url, options = {}) {
      if (url.startsWith('/lang/')) return json(JSON.parse(readWeb(url.slice(1))));
      const request = (options.method || 'GET') + ' ' + url;
      asked.push(options.body ? request + ' ' + options.body : request);
      const answer = answers[request];
      if (typeof answer === 'function') return answer(JSON.parse(options.body || '{}'));
      return answer === undefined ? json({}) : json(answer);
    },
  };
  ctx.window = ctx;
  vm.createContext(ctx);
  for (const script of SCRIPTS) vm.runInContext(readWeb(script), ctx, { filename: script });
  await ctx.i18n.ready();
  ctx.i18n.apply();
  const page = {
    asked,
    el(id) {
      const element = byId.get(id);
      assert.ok(element, `the page has no #${id}`);
      return element;
    },
    says: (id) => page.el(id).textContent.trim(),
    hear(screen) { ctx.updateScreen(screen); },
    hearDevices(devices, connections) {
      ctx.updateConnections({ connections });
      vm.runInContext('(d, c) => { g_lastDevices = d; g_lastConnections = { connections: c }; }',
        ctx)(devices, connections);
      ctx.renderDeviceList();
    },
    mayLeave: () => vm.runInContext('viewRegistry.get(activeViewId).canLeave()', ctx),
    goTo: (pathname) => { ctx.location.pathname = pathname; ctx.route(); },
    async type(id, value) {
      page.el(id).value = value;
      await page.el(id).fire('input');
    },
    click: (id) => page.el(id).fire('click'),
  };
  ctx.route();
  await settled();
  return page;
}

const settled = () => new Promise((resolve) => setTimeout(resolve, 0));

// ---- what the server says -----------------------------------------------------

const NOWHERE = { on: 'none' };
const PIXEL = { on: 'device', name: 'Pixel 9', deviceId: 'pixel' };
const TV = { on: 'cast', name: 'Living room TV', deviceId: 'pixel' };
const TABLET = { on: 'device', name: 'Tablet', deviceId: 'tablet' };

const FIGURES = {
  deviceId: 'pixel', name: 'Pixel 9', opened: true, video: { width: 1920, height: 1080, fps: 60 },
  sentFps: 38, sentBitsPerSecond: 11_200_000, lossPerMillion: 0, behind: false,
};

function screen(changes = {}) {
  return {
    allowScreen: true, supported: true, soundSupported: true, reason: '', soundReason: '',
    soundOutput: 'MacBook Pro Speakers', portInSettings: 9880, encoder: 'Apple M3 Pro',
    source: { width: 2560, height: 1440, refreshHz: 60 },
    apps: [{ id: 'desktop', kind: 'desktop', name: 'Desktop', running: true },
      { id: 'steam', kind: 'steamBigPicture', name: 'Steam Big Picture', running: true }],
    lookedFor: [{ kind: 'steamBigPicture', name: 'Steam Big Picture', found: true },
      { kind: 'playnite', name: 'Playnite', found: false }],
    app: null, video: NOWHERE, audio: NOWHERE, viewers: [], cast: null, ...changes,
  };
}

const playing = (video, audio, viewers = [], app = { id: 'steam', state: 'running' }) =>
  screen({ app, video, audio, viewers });

const LINES = 'settings-screen-lines';
const RESULT = 'settings-screen-result';
const CHECK = 'settings-btnScreenCheck';

// ---- the Settings card ----------------------------------------------------------

const settings = (options = {}) => openPage({
  at: '/settings',
  ...options,
  answers: {
    'GET /api/status': { udpPort: 9876, screenPort: 9880, allowScreen: false },
    ...options.answers,
  },
});

async function testReady() {
  const page = await settings();
  page.hear(screen());
  assert.equal(page.says(LINES),
    'Screen Ready Apple M3 Pro · 2560 × 1440 · 60 Hz Sound Ready MacBook Pro Speakers');
  assert.equal(page.says('settings-screen-apps'),
    'Desktop Found Steam Big Picture Found Playnite Not found');
  assert.equal(page.says('settings-screen-hint'),
    "Paired devices can see this PC's screen, hear its sound and start the apps listed here.");
  assert.equal(page.el('settings-allowScreen').disabled, false);
  assert.equal(page.el('settings-allowScreen').checked, true, 'the switch follows the tray');
  assert.equal(page.el(CHECK).disabled, false);
}

// The design's table, a row each.
const PORT = 'Another program uses 9880, the screen port. Close it, or choose another port in ' +
  'Network & Startup.';
const STUCK = "This PC stopped responding to Satellite. Restart Satellite, or this PC if that " +
  "doesn't help.";
const SCREEN_REASONS = [
  ['notOnThisSystem', false, "Satellite can't show this PC's screen on Linux yet."],
  ['noEncoder', false, 'This PC has no graphics hardware that can encode its screen.'],
  ['portInUse', true, PORT],
  ['notResponding', true, STUCK],
  ['noDisplay', true, 'No display is on. Turn on a display, or connect one.'],
  ['notPermitted', true, "Satellite needs permission to record this Mac's screen. Open System " +
    'Settings'],
  ['graphicsFailed', true, "The graphics hardware didn't start. Update its driver, then check " +
    'again.'],
];
const SOUND_REASONS = [
  ['notOnThisSystem', false, "Satellite can't play this PC's sound on Linux yet."],
  ['portInUse', true, PORT],
  ['notResponding', true, STUCK],
  ['noOutput', true, 'This PC has no sound output. Connect speakers or headphones, or turn an ' +
    'output on.'],
  ['notPermitted', true, "Satellite needs permission to record this Mac's sound. Open System " +
    'Settings'],
  ['captureFailed', true, "The sound couldn't be captured. Check again."],
];

async function testEveryReasonHasItsWords() {
  const page = await settings();
  const kind = (supported) => (supported ? 'Not available' : 'Not supported');
  for (const [reason, supported, words] of SCREEN_REASONS) {
    page.hear(screen({ reason, supported }));
    assert.equal(page.says(LINES),
      `Screen ${kind(supported)} ${words} Sound Ready MacBook Pro Speakers`);
    // Allowing is the owner's decision, whatever the hardware does today.
    assert.equal(page.el('settings-allowScreen').disabled, !supported, reason);
    assert.equal(page.el('settings-allowScreen').checked, supported, reason);
    assert.equal(page.el(CHECK).disabled, !supported || reason === 'notResponding', reason);
    if (!supported) assert.equal(page.says('settings-screen-hint'), words);
  }
  for (const [soundReason, soundSupported, words] of SOUND_REASONS) {
    page.hear(screen({ soundReason, soundSupported }));
    assert.equal(page.says(LINES),
      `Screen Ready Apple M3 Pro · 2560 × 1440 · 60 Hz Sound ${kind(soundSupported)} ${words}`);
    assert.equal(page.el('settings-allowScreen').disabled, false,
      'the sound never disables the screen');
  }
  page.hear(screen());
  assert.match(page.says('settings-screen-hint'), /^Paired devices can see/,
    'the sentence is back when the PC can');
}

async function testOpenSystemSettings() {
  const page = await settings();
  page.hear(screen({ reason: 'notPermitted' }));
  await page.el(LINES).clickInside('open-system-settings');
  assert.ok(page.asked.includes('POST /api/screen/open-system-settings {}'));
}

async function testLinuxChooseScreenAndSoftwareNotes() {
  const afterGrant = screen({
    encoder: 'Software encoding (OpenH264)',
    softwareEncoder: true,
    fedoraStockMesa: true,
    canChooseScreen: true,
  });
  const page = await settings({ answers: { 'POST /api/screen/choose-screen': afterGrant } });
  page.hear(screen({ reason: 'notPermitted', canChooseScreen: true }));
  assert.equal(page.says(LINES),
    "Screen Not available Satellite needs permission to capture this PC's screen. Choose screen " +
    'Sound Ready MacBook Pro Speakers');
  await page.el(LINES).clickInside('choose-screen');
  assert.ok(page.asked.includes('POST /api/screen/choose-screen {}'));
  assert.equal(page.says(LINES),
    'Screen Ready Software encoding (OpenH264) · 2560 × 1440 · 60 Hz Using software encoding. ' +
    "This PC's graphics driver doesn't include hardware encoding codecs. Install your " +
    'distribution\'s hardware codec package or a driver with Vulkan Video, then check again. ' +
    'Choose screen Sound Ready MacBook Pro Speakers');

  page.hear(screen({ encoder: 'Windows MFT (software)', softwareEncoder: true }));
  assert.equal(page.says(LINES),
    'Screen Ready Windows MFT (software) · 2560 × 1440 · 60 Hz Using software encoding because ' +
    'no hardware encoder was found. CPU use is higher and frame rate may be lower. Sound Ready ' +
    'MacBook Pro Speakers');

  const swCheck = await checkResult({ ...WORKED, encoder: 'OpenH264 (software)',
    softwareEncoder: true, meanEncodeUs: 9840 });
  assert.equal(swCheck.says(RESULT),
    'Everything worked Capture 2560 × 1440 at 60 Hz Encode 9.8 ms (software) Sound 48 kHz stereo');
}

async function testTheSwitchIsNotMovedWhileItIsSaved() {
  let reply;
  const page = await settings({
    answers: { 'POST /api/config': () => new Promise((resolve) => { reply = resolve; }) },
  });
  page.hear(screen({ allowScreen: false }));
  page.el('settings-allowScreen').checked = true;
  const saved = page.el('settings-allowScreen').fire('change');
  page.hear(screen({ allowScreen: false }));
  assert.equal(page.el('settings-allowScreen').checked, true, 'an older state does not undo it');
  reply(json({ ok: true }));
  await saved;
  await settled();
  page.hear(screen({ allowScreen: true }));
  assert.equal(page.el('settings-allowScreen').disabled, false);
  assert.ok(page.asked.includes('POST /api/config {"allowScreen":true}'));
}

const WORKED = {
  ok: true, source: { width: 2560, height: 1440, refreshHz: 60 }, meanEncodeUs: 4120,
  sound: { sampleRate: 48000, channels: 2 },
};

async function checkResult(answer, state = screen({ allowScreen: false })) {
  const page = await settings({ answers: { 'POST /api/screen/selftest': answer } });
  page.hear(state);
  await page.click(CHECK);
  await settled();
  return page;
}

async function testTheCheck() {
  const figures = 'Capture 2560 × 1440 at 60 Hz Encode 4.1 ms Sound 48 kHz stereo';
  const { sound, ...pictureOnly } = WORKED;
  const { meanEncodeUs, ...captureOnly } = pictureOnly;
  const failed = (step, reason, rest) => ({ ...rest, ok: false, failedStep: step, reason });

  const page = await checkResult(WORKED);
  assert.equal(page.says(RESULT), 'Everything worked ' + figures, 'also with the switch off');
  assert.equal(page.says(CHECK), 'Check now');
  assert.equal(page.el(RESULT).getAttribute('role'), 'status');

  const rows = [
    [failed('capture', 'noDisplay', {}),
      'Capture failed. No display is on. Turn on a display, or connect one.'],
    [failed('encode', 'graphicsFailed', captureOnly), "Encoding failed. The graphics hardware " +
      "didn't start. Update its driver, then check again. Capture 2560 × 1440 at 60 Hz"],
    [failed('sound', 'noOutput', pictureOnly), 'Sound failed. This PC has no sound output. ' +
      'Connect speakers or headphones, or turn an output on. Capture 2560 × 1440 at 60 Hz ' +
      'Encode 4.1 ms'],
    [failed('send', 'portInUse', WORKED), `Sending failed. ${PORT} ${figures}`],
    [failed('encode', 'notResponding', {}), `Encoding failed. ${STUCK}`],
  ];
  for (const [answer, words] of rows) assert.equal((await checkResult(answer)).says(RESULT), words);
}

async function testTheCheckWhileItRuns() {
  let reply;
  const page = await settings({
    answers: { 'POST /api/screen/selftest': () => new Promise((resolve) => { reply = resolve; }) },
  });
  page.hear(screen());
  for (const time of ['first', 'second']) {
    const check = page.click(CHECK);
    page.hear(screen());
    assert.equal(page.says(CHECK), 'Checking…', time);
    assert.equal(page.el(CHECK).disabled, true, time);
    assert.equal(page.says(RESULT), '', 'no older result beside a check that runs');
    reply(json(WORKED));
    await check;
    assert.equal(page.el(CHECK).disabled, false, time);
    page.hear(screen());
    assert.match(page.says(RESULT), /^Everything worked/, 'it stays');
  }
  page.goTo('/dashboard');
  assert.equal(page.says(RESULT), '', 'until the page is left');
}

// ---- the ports --------------------------------------------------------------------

async function testARefusedPortIsNeverKept() {
  const replies = {
    ownPort: 'Satellite already uses 9876. Keeping 9880.',
    otherProgram: 'Another program uses 9890. Keeping 9880.',
    outOfRange: 'The screen port must be a whole number between 1024 and 65535.',
  };
  for (const [reason, words] of Object.entries(replies)) {
    const asked = reason === 'ownPort' ? 9876 : 9890;
    const page = await settings({
      answers: {
        'POST /api/config': { screenPort: 9880, screenPortRejected: true, screenPortReason: reason },
      },
    });
    await page.type('settings-screenPort', String(asked));
    await page.click('settings-screenPort-save');
    assert.equal(page.says('settings-screenPort-error'), words);
    assert.equal(page.el('settings-screenPort').value, '9880');
    assert.equal(page.says('settings-screenPort-status'), '');
    assert.equal(page.el('settings-screenPort-save').disabled, true);
    await page.type('settings-screenPort', '9891');
    assert.equal(page.says('settings-screenPort-error'), '', 'until the next edit');
  }

  const page = await settings();
  for (const typed of ['80', '9880.5', '', '70000']) {
    await page.type('settings-screenPort', typed);
    assert.equal(page.el('settings-screenPort').getAttribute('aria-invalid'), 'true', typed);
    await page.click('settings-screenPort-save');
    assert.equal(page.says('settings-screenPort-error'), replies.outOfRange, typed);
    assert.equal(page.el('settings-screenPort').value, '9880', typed);
    assert.equal(page.el('settings-screenPort').getAttribute('aria-invalid'), 'false', typed);
  }
  assert.ok(!page.asked.some((request) => request.startsWith('POST')), 'nothing was asked');
}

async function testEachPortHasASaveOfItsOwn() {
  const page = await settings({
    answers: { 'POST /api/config': (body) => json({ udpPort: 9876, screenPort: 9880, ...body }) },
  });
  assert.equal(page.mayLeave(), true);
  await page.type('settings-screenPort', '9890');
  assert.equal(page.el('settings-screenPort-save').disabled, false);
  assert.equal(page.el('settings-udpPort-save').disabled, true);
  assert.equal(page.el('settings-udpPort-undo').disabled, true);
  assert.equal(page.mayLeave(), false);
  await page.click('settings-screenPort-undo');
  assert.equal(page.el('settings-screenPort').value, '9880');
  assert.equal(page.mayLeave(), true);

  await page.type('settings-udpPort', '9900');
  await page.type('settings-screenPort', '9890');
  await page.click('settings-screenPort-save');
  assert.ok(page.asked.includes('POST /api/config {"screenPort":9890}'), 'the one port alone');
  assert.equal(page.says('settings-screenPort-status'), 'Ports saved.');
  assert.equal(page.el('settings-udpPort').value, '9900', 'the other edit stays');
  assert.equal(page.mayLeave(), false);
}

async function testSavingSaysWhatItStops() {
  const page = await settings();
  const line = 'settings-screenPort-stops';
  page.hear(playing(PIXEL, PIXEL));
  assert.equal(page.says(line), '', 'nothing to save');
  await page.type('settings-screenPort', '9890');
  assert.equal(page.says(line), 'Saving stops the screen on Pixel 9.');
  page.hear(playing(NOWHERE, PIXEL));
  assert.equal(page.says(line), 'Saving stops the sound on Pixel 9.');
  page.hear(playing(TV, PIXEL));
  assert.equal(page.says(line),
    'Saving stops the screen on Living room TV. Saving stops the sound on Pixel 9.');
  page.hear(screen());
  assert.equal(page.says(line), '');
  page.hear(playing(PIXEL, PIXEL));
  await page.click('settings-screenPort-undo');
  assert.equal(page.says(line), '');
}

// ---- the Dashboard ------------------------------------------------------------------

const dashboard = (options = {}) => openPage({ at: '/dashboard', ...options });

function sectionSays(page) {
  if (page.el('screen-section').hidden) return null;
  return ['screen-app', 'screen-place', 'screen-sound', 'screen-figures', 'screen-behind']
    .filter((id) => !page.el(id).hidden).map((id) => page.says(id));
}

async function testTheSection() {
  const page = await dashboard();
  page.hear(screen());
  assert.equal(sectionSays(page), null, 'absent while nothing is in use');

  const app = 'Steam Big Picture';
  const figures = '1920 × 1080 · 38 fps · 11 Mbps · 0.0% loss';
  page.hear(playing(PIXEL, PIXEL, [FIGURES]));
  assert.deepEqual(sectionSays(page), [app, 'Pixel 9', figures]);
  assert.equal(page.el('screen-stop').hidden, false);

  page.hear(playing(PIXEL, PIXEL, [{ ...FIGURES, behind: true, lossPerMillion: 12_400 }]));
  assert.deepEqual(sectionSays(page), [app, 'Pixel 9', '1920 × 1080 · 38 fps · 11 Mbps · 1.2% loss',
    "The device can't keep up, so fewer frames are sent."]);

  // A figure nobody measured is left out, never drawn as 0.
  const { lossPerMillion, ...unmeasured } = FIGURES;
  page.hear(playing(PIXEL, PIXEL, [unmeasured]));
  assert.deepEqual(sectionSays(page), [app, 'Pixel 9', '1920 × 1080 · 38 fps · 11 Mbps']);
  page.hear(playing(PIXEL, PIXEL, [{ ...unmeasured, opened: false, sentFps: 0 }]));
  assert.deepEqual(sectionSays(page), [app, 'Pixel 9', '1920 × 1080']);
  page.hear(playing(PIXEL, PIXEL, [{ ...FIGURES, sentFps: 1, sentBitsPerSecond: 340_000 }]));
  assert.deepEqual(sectionSays(page), [app, 'Pixel 9', '1920 × 1080 · 1 fps · 0.3 Mbps · 0.0% loss']);

  const soundOnly = { deviceId: 'pixel', name: 'Pixel 9', opened: true, sentFps: 0, behind: false };
  page.hear(playing(TV, TV));
  assert.deepEqual(sectionSays(page), [app, 'Living room TV']);
  page.hear(screen({
    app: { id: 'steam', state: 'running' },
    video: TV,
    audio: TV,
    cast: {
      id: 'cast:1', kind: 'cast', name: 'Living room TV', model: 'Chromecast', state: 'showing',
      display: { width: 1920, height: 1080 },
      figures: { sentFps: 60, sentBitsPerSecond: 8_500_000, behind: false },
    },
  }));
  assert.deepEqual(sectionSays(page), [app, 'Living room TV', '1920 × 1080 · 60 fps · 8.5 Mbps']);
  page.hear(screen({
    app: { id: 'steam', state: 'running' },
    video: TV,
    audio: TV,
    cast: {
      id: 'cast:1', kind: 'cast', name: 'Living room TV', model: 'Chromecast', state: 'showing',
      figures: { width: 1920, height: 1080, sentFps: 45, sentBitsPerSecond: 6_200_000,
        lossPerMillion: 5_000, behind: true },
    },
  }));
  assert.deepEqual(sectionSays(page), [app, 'Living room TV',
    '1920 × 1080 · 45 fps · 6.2 Mbps · 0.5% loss',
    "The device can't keep up, so fewer frames are sent."]);
  page.hear(playing(TV, PIXEL, [soundOnly]));
  assert.deepEqual(sectionSays(page), [app, 'Living room TV', 'Sound on Pixel 9']);
  page.hear(playing(NOWHERE, PIXEL, [soundOnly]));
  assert.deepEqual(sectionSays(page), [app, 'Sound on Pixel 9']);

  page.hear(playing(NOWHERE, NOWHERE));
  assert.deepEqual(sectionSays(page), [app], 'the app runs on when nothing shows it');
  assert.equal(page.el('screen-stop').hidden, true, 'and there is nothing to stop');
}

async function testStop() {
  const page = await dashboard({ answers: { 'POST /api/screen/stop': playing(NOWHERE, NOWHERE) } });
  page.hear(playing(PIXEL, PIXEL, [FIGURES]));
  await page.click('screen-stop');
  assert.ok(page.asked.some((request) => request.startsWith('POST /api/screen/stop')));
  assert.deepEqual(sectionSays(page), ['Steam Big Picture'], 'the answer is shown at once');
}

async function testOtherLanguages() {
  const state = playing(PIXEL, TABLET, [{ ...FIGURES, sentBitsPerSecond: 340_000 }],
    { id: 'desktop', state: 'running' });
  const german = await dashboard({ language: 'de' });
  german.hear(state);
  assert.deepEqual(sectionSays(german),
    ['Desktop', 'Pixel 9', 'Ton auf Tablet', '1920 × 1080 · 38 fps · 0,3 Mbit/s · 0,0 % Verlust']);
  const spanish = await dashboard({ language: 'es' });
  spanish.hear(state);
  assert.equal(spanish.says('screen-app'), 'Escritorio');
}

async function testAPairedDevice() {
  const page = await dashboard();
  const device = { id: 'pixel', name: 'Pixel 9', state: 'active', lastIP: '10.0.0.2' };
  const session = { connectionId: 'c1', deviceId: 'pixel', senderIP: '10.0.0.2', controllers: [] };
  const listed = () => {
    page.hearDevices([device], [session]);
    return wordsOf(page.el('device-list').innerHTML);
  };
  page.hear(screen());
  assert.doesNotMatch(listed(), /Screen|Also stops/);
  session.screenGranted = true;
  assert.match(listed(), /^Pixel 9 Online Screen /);

  page.hear(playing(TV, TV));
  assert.match(listed(), /Also stops the screen on Living room TV\.$/);
  page.hear(playing(TV, PIXEL));
  assert.match(listed(),
    /Also stops the screen on Living room TV\. Also stops the sound on Pixel 9\.$/);
  page.hear(playing(TABLET, TABLET));
  assert.doesNotMatch(listed(), /Also stops/, 'another device has them');
}

async function testASecondIsNotARebuild() {
  const page = await dashboard();
  page.hear(playing(PIXEL, PIXEL, [FIGURES]));
  const writes = () => ['screen-app', 'screen-figures', 'device-list']
    .reduce((sum, id) => sum + page.el(id).markupWrites, 0);
  const before = writes();
  for (let fps = 30; fps < 40; fps++) {
    page.hear(playing(PIXEL, PIXEL, [{ ...FIGURES, sentFps: fps }]));
  }
  await settled();
  assert.equal(writes(), before, 'ticking figures are patched in place');
  assert.match(page.says('screen-figures'), /39 fps/);
}

await testReady();
await testEveryReasonHasItsWords();
await testOpenSystemSettings();
await testLinuxChooseScreenAndSoftwareNotes();
await testTheSwitchIsNotMovedWhileItIsSaved();
await testTheCheck();
await testTheCheckWhileItRuns();
await testARefusedPortIsNeverKept();
await testEachPortHasASaveOfItsOwn();
await testSavingSaysWhatItStops();
await testTheSection();
await testStop();
await testOtherLanguages();
await testAPairedDevice();
await testASecondIsNotARebuild();

console.log('test_web_screen_ui: ALL PASS');
