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
    this.options = [];
    this.children = [];
    const classes = new Set((this.attributes.get('class') || '').split(/\s+/).filter(Boolean));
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
    this.children = elementsOf(this.markup);
  }
  get textContent() { return this.text || wordsOf(this.markup); }
  set textContent(text) {
    this.text = String(text);
    this.markup = '';
    this.children = [];
  }
  get firstElementChild() { return this.children[0] || null; }
  getAttribute(name) { return this.attributes.get(name) ?? null; }
  setAttribute(name, value) { this.attributes.set(name, String(value)); }
  removeAttribute(name) { this.attributes.delete(name); }
  matches(selector) {
    const sel = String(selector || '').trim();
    const m = sel.match(/^([a-z0-9]*)?(?:\.([a-zA-Z0-9_-]+))?(?:\[([a-z0-9-]+)(?:="([^"]*)")?\])?$/i);
    if (!m || !sel) return false;
    const [, tag, cls, attr, val] = m;
    if (tag && this.tagName !== tag.toUpperCase()) return false;
    if (cls && !this.classList.contains(cls)) return false;
    if (attr) {
      if (!this.attributes.has(attr)) return false;
      if (val !== undefined && this.attributes.get(attr) !== val) return false;
    }
    return true;
  }
  querySelectorAll(selector) {
    return this.children.filter((child) => child.matches(selector));
  }
  querySelector(selector) {
    return this.querySelectorAll(selector)[0] || null;
  }
  addEventListener(type, listener) {
    this.listeners.set(type, [...(this.listeners.get(type) || []), listener]);
  }
  removeEventListener(type, listener) {
    this.listeners.set(type, (this.listeners.get(type) || []).filter((fn) => fn !== listener));
  }
  focus() {}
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
  let currentSelect = null;
  for (const [, closeSlash, tag, rest] of html.matchAll(/<(\/?)([a-z][a-z0-9]*)((?:\s+[a-z0-9-]+(?:="[^"]*")?)*)\s*\/?>/g)) {
    if (closeSlash) {
      if (tag === 'select') currentSelect = null;
      continue;
    }
    const attributes = [...rest.matchAll(/([a-z0-9-]+)(?:="([^"]*)")?/g)]
      .map(([, name, value]) => [name, value ?? '']);
    const el = new PageElement(tag, attributes);
    elements.push(el);
    if (tag === 'select') currentSelect = el;
    else if (tag === 'option' && currentSelect) currentSelect.options.push(el);
  }
  return elements;
}

const json = (data, status = 200) => ({ ok: status < 400, status, json: async () => data });

// The page on one of its views. `answers` maps `METHOD path` to what the server replies.
async function openPage({ at, language = 'en', answers = {} }) {
  const elements = elementsOf(readWeb('index.html'));
  const byId = new Map(elements.map((el) => [el.getAttribute('id'), el]));
  const asked = [];
  const winListeners = new Map();
  const docListeners = new Map();
  const historyCalls = [];
  const ctx = {
    console, Intl, URLSearchParams, AbortSignal, queueMicrotask, setTimeout, clearTimeout,
    setInterval: () => 0,
    clearInterval: () => {},
    scrollTo: () => {},
    CustomEvent: class { constructor(type) { this.type = type; } },
    EventSource: class { addEventListener() {} close() {} },
    HTMLElement: PageElement,
    navigator: { language, languages: [language] },
    location: { pathname: at, search: '', hash: '' },
    history: {
      state: null,
      pushState(state, _title, url) {
        this.state = state;
        historyCalls.push({ op: 'pushState', state, url });
        if (typeof url === 'string') ctx.location.pathname = url.split('?')[0].split('#')[0];
      },
      replaceState(state, _title, url) {
        this.state = state;
        historyCalls.push({ op: 'replaceState', state, url });
        if (typeof url === 'string') ctx.location.pathname = url.split('?')[0].split('#')[0];
      },
      go(delta) { historyCalls.push({ op: 'go', delta }); },
    },
    localStorage: { getItem: () => null, setItem: () => {}, removeItem: () => {} },
    getComputedStyle: () => ({ getPropertyValue: () => '' }),
    addEventListener(type, fn) {
      winListeners.set(type, [...(winListeners.get(type) || []), fn]);
    },
    document: {
      hidden: false,
      readyState: 'complete',
      activeElement: null,
      documentElement: new PageElement('html', []),
      body: new PageElement('body', []),
      getElementById: (id) => byId.get(id) || null,
      querySelector: (selector) => {
        const idm = selector && selector.match(/^#([a-zA-Z0-9_-]+)$/);
        if (idm) return byId.get(idm[1]) || null;
        return null;
      },
      querySelectorAll: (selector) => {
        const attribute = selector.match(/^\[([a-z0-9-]+)\]$/);
        if (attribute) return elements.filter((el) => el.attributes.has(attribute[1]));
        if (selector === '.shell-tab') return elements.filter((el) => el.classList.contains('shell-tab'));
        return [];
      },
      contains: () => true,
      addEventListener(type, fn) {
        docListeners.set(type, [...(docListeners.get(type) || []), fn]);
      },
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
    ctx,
    historyCalls,
    el(id) {
      const element = byId.get(id);
      assert.ok(element, `the page has no #${id}`);
      return element;
    },
    says: (id) => page.el(id).textContent.trim(),
    hear(screen) { ctx.updateScreen(screen); },
    hearPin(pinState) { ctx.updatePinPanel(pinState); },
    hearDevices(devices, connections) {
      ctx.updateConnections({ connections });
      vm.runInContext('(d, c) => { g_lastDevices = d; g_lastConnections = { connections: c }; }',
        ctx)(devices, connections);
      ctx.renderDeviceList();
    },
    async fireWindow(type, event = {}) {
      for (const fn of winListeners.get(type) || []) await fn(event);
    },
    async fireDocument(type, event = {}) {
      for (const fn of docListeners.get(type) || []) await fn(event);
    },
    mayLeave: () => vm.runInContext('viewRegistry.get(activeViewId).canLeave()', ctx),
    activeView: () => vm.runInContext('activeViewId', ctx),
    goTo: (pathname) => { ctx.location.pathname = pathname; ctx.route(); },
    async type(id, value) {
      page.el(id).value = value;
      await page.el(id).fire('input');
    },
    async select(id, value) {
      page.el(id).value = value;
      await page.el(id).fire('change');
    },
    async toggle(id, checked) {
      page.el(id).checked = checked;
      await page.el(id).fire('change');
    },
    click: (id) => page.el(id).fire('click'),
  };
  if (typeof ctx.wireShellNav === 'function') ctx.wireShellNav();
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
  ['notOnThisSystem', false, "Satellite can't show this PC's screen on this system."],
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
  ['notOnThisSystem', false, "Satellite can't play this PC's sound on this system."],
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
    "This PC's graphics driver doesn't include hardware video encoding support. Install your " +
    "distribution's hardware video codec package, then check again. " +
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

async function testD95SettingsAndCapabilities() {
  const winScreen = screen({
    displayStrategyConfigured: 'auto',
    displayStrategyActive: 'virtual_capture',
    strategies: [
      { id: 'auto', supported: true, available: true, reason: null },
      { id: 'virtual_driver_encode', supported: true, available: false, reason: 'vdisplayNotInstalled' },
      { id: 'virtual_capture', supported: true, available: true, reason: null },
      { id: 'physical_mirror', supported: true, available: true, reason: null },
    ],
    virtualDisplayDriver: { id: 'sudovda', installed: true, version: '1.0', inDriverEncode: false, maxRefreshHz: 240 },
    matchClientMode: true,
    refreshMultiplier: '2x',
    blankPhysicalSupported: true,
    blankPhysicalEnabled: false,
    physicalMonitorsBlanked: false,
    blankConfirmPending: false,
    blankConfirmRemainingMs: 0,
    hdrMode: 'auto',
    hdr10Supported: true,
    physicalDisplayId: '',
    displays: [
      { id: 'disp:1', label: 'Display 1', friendlyName: 'LG ULTRAGEAR (DP-1)', width: 2560, height: 1440, refreshHz: 144, hdr10: true, primary: true, virtual: false },
      { id: 'disp:2', label: 'Display 2', friendlyName: 'DELL U2723QE (HDMI-1)', width: 3840, height: 2160, refreshHz: 60, hdr10: false, primary: false, virtual: false },
    ],
    soundStrategyConfigured: 'auto',
    soundStrategyActive: 'loopback_shared',
    soundStrategies: [
      { id: 'auto', supported: true, available: true, reason: null },
      { id: 'virtual_sink', supported: true, available: false, reason: 'soundVirtualUnavailable' },
      { id: 'loopback_shared', supported: true, available: true, reason: null },
    ],
    soundFallbackFromMuteGuard: true,
    soundPeriodMs: 5.0,
  });

  const page = await settings({
    answers: {
      'GET /api/version': { version: '2.5.0', platformId: 'windows' },
      'POST /api/config': { ok: true },
    },
  });
  page.hear(winScreen);

  assert.equal(page.says('settings-screenDisplayStrategy-active'),
    'Active: Virtual display (capture) · SudoVDA');
  assert.equal(page.says('settings-screenDisplayStrategy-note'),
    "Virtual display driver isn't installed.");
  const stratOpts = page.el('settings-screenDisplayStrategy').options;
  assert.equal(stratOpts.find((o) => o.value === 'virtual_driver_encode').disabled, true,
    'unavailable driver option is disabled');
  assert.equal(stratOpts.find((o) => o.value === 'virtual_capture').disabled, false);
  assert.equal(page.el('settings-screen-virtual-options').hidden, false);
  assert.equal(page.el('settings-screen-physical-row').hidden, true);
  assert.equal(page.el('settings-screen-blank-control').hidden, false);
  assert.equal(page.el('settings-screen-blank-macos-note').hidden, true);
  assert.equal(page.says('settings-screenHdrMode-status'), 'HDR10 ready');
  assert.equal(page.says('settings-screenSoundStrategy-status'), 'Active: Shared speakers · 5.0 ms');
  assert.equal(page.says('settings-screenSoundStrategy-note'),
    'This sound driver silences capture when muted, so Satellite switched to Shared speakers.');

  // Selecting each of the 7 D-95 host settings posts cleanly to POST /api/config.
  await page.select('settings-screenDisplayStrategy', 'physical_mirror');
  assert.ok(page.asked.includes('POST /api/config {"screenDisplayStrategy":"physical_mirror"}'));
  page.hear({ ...winScreen, displayStrategyConfigured: 'physical_mirror', displayStrategyActive: 'physical_mirror' });
  assert.equal(page.el('settings-screen-physical-row').hidden, false);
  assert.equal(page.el('settings-screen-virtual-options').hidden, true);
  assert.match(page.el('settings-screenPhysicalDisplayId').innerHTML, /LG ULTRAGEAR \(DP-1\)/);

  await page.select('settings-screenPhysicalDisplayId', 'disp:2');
  assert.ok(page.asked.includes('POST /api/config {"screenPhysicalDisplayId":"disp:2"}'));

  page.hear(winScreen);
  await page.toggle('settings-screenMatchClientMode', false);
  assert.ok(page.asked.includes('POST /api/config {"screenMatchClientMode":false}'));

  await page.select('settings-screenRefreshMultiplier', '4x');
  assert.ok(page.asked.includes('POST /api/config {"screenRefreshMultiplier":"4x"}'));

  await page.select('settings-screenHdrMode', 'sdr');
  assert.ok(page.asked.includes('POST /api/config {"screenHdrMode":"sdr"}'));

  await page.select('settings-screenSoundStrategy', 'loopback_shared');
  assert.ok(page.asked.includes('POST /api/config {"screenSoundStrategy":"loopback_shared"}'));

  // macOS honesty: blankPhysicalSupported === false hides the toggle and shows macOS note.
  const macPage = await settings({
    answers: { 'GET /api/version': { version: '2.5.0', platformId: 'macos' } },
  });
  macPage.hear({
    ...winScreen,
    displayStrategyActive: 'virtual_capture',
    strategies: [
      { id: 'auto', supported: true, available: true, reason: null },
      { id: 'virtual_driver_encode', supported: false, available: false, reason: 'notOnThisSystem' },
      { id: 'virtual_capture', supported: true, available: true, reason: null },
      { id: 'physical_mirror', supported: true, available: true, reason: null },
    ],
    virtualDisplayDriver: { id: 'cgvirtualdisplay', installed: true, inDriverEncode: false, maxRefreshHz: 120 },
    blankPhysicalSupported: false,
    hdr10Supported: false,
  });
  assert.equal(macPage.el('settings-screen-blank-control').hidden, true);
  assert.equal(macPage.el('settings-screen-blank-macos-note').hidden, false);
  assert.equal(macPage.says('settings-screenHdrMode-status'),
    "HDR10 isn't supported on this graphics hardware or compositor.");
  assert.equal(
    macPage.el('settings-screenHdrMode').options.find((o) => o.value === 'hdr10').disabled,
    true,
  );
}

async function testD95BlankingRollbackModalAndRestore() {
  const pendingState = screen({
    displayStrategyConfigured: 'auto',
    displayStrategyActive: 'virtual_driver_encode',
    virtualDisplayDriver: { id: 'satellite', installed: true, inDriverEncode: true, maxRefreshHz: 1000 },
    blankPhysicalSupported: true,
    blankPhysicalEnabled: true,
    physicalMonitorsBlanked: true,
    blankConfirmPending: true,
    blankConfirmRemainingMs: 14_200,
  });
  const confirmedState = { ...pendingState, blankConfirmPending: false, blankConfirmRemainingMs: 0 };
  const restoredState = {
    ...confirmedState,
    blankPhysicalEnabled: false,
    physicalMonitorsBlanked: false,
  };

  const page = await settings({
    answers: {
      'POST /api/config': { ok: true },
      'GET /api/screen': pendingState,
      'POST /api/screen/confirm-blank-monitors': confirmedState,
      'POST /api/screen/restore-displays': restoredState,
    },
  });
  page.hear({ ...pendingState, blankPhysicalEnabled: false, physicalMonitorsBlanked: false, blankConfirmPending: false });
  await page.toggle('settings-screenBlankPhysicalMonitors', true);
  assert.ok(page.asked.includes('POST /api/config {"screenBlankPhysicalMonitors":true}'));
  assert.equal(page.el('blank-confirm-modal').hidden, false);
  assert.equal(page.el('settings-screen-blank-confirm').hidden, false);
  assert.equal(page.says('blank-confirm-modal-body'),
    'Keep physical monitors blanked? Restoring automatically in 15 s.');

  await page.click('blank-confirm-keep');
  assert.ok(page.asked.includes('POST /api/screen/confirm-blank-monitors {}'));
  assert.equal(page.el('blank-confirm-modal').hidden, true);
  assert.equal(page.el('settings-screen-blank-confirm').hidden, true);
  assert.equal(page.el('settings-screen-restore-row').hidden, false);

  await page.click('settings-btnRestoreDisplays');
  assert.ok(page.asked.includes('POST /api/screen/restore-displays {}'));
  assert.equal(page.says('settings-screen-restore-status'), 'Physical displays restored.');
  assert.equal(page.el('settings-screen-restore-row').hidden, true);
}

async function testD95DashboardTelemetryAndRestore() {
  const viewerWithTelemetry = {
    ...FIGURES,
    video: { codec: 'hevc', width: 2560, height: 1440, fps: 120, hdr: 'hdr10', virtualRefreshHz: 240 },
    sentFps: 120,
    sentBitsPerSecond: 42_000_000,
    telemetry: {
      captureUs: 600,
      encodeUs: 1200,
      hostQueueUs: 200,
      networkRttUs: 600,
      clientDecodeUs: 1800,
      clientPipelineUs: 2400,
      fps: 120,
      bitrateBps: 42_000_000,
      lossPerMillion: 0,
      codec: 'hevc',
      hdr: 'hdr10',
      displayMode: 'virtual_driver_encode',
      strategyActive: 'virtual_driver_encode',
      soundStrategyActive: 'virtual_sink',
      encoderName: 'NVIDIA RTX 4090 (NVENC)',
      softwareEncoder: false,
    },
  };
  const live = screen({
    app: { id: 'steam', state: 'running' },
    video: PIXEL,
    audio: PIXEL,
    blankPhysicalSupported: true,
    blankPhysicalEnabled: true,
    physicalMonitorsBlanked: true,
    viewers: [viewerWithTelemetry],
  });
  const afterRestore = { ...live, blankPhysicalEnabled: false, physicalMonitorsBlanked: false };
  const page = await dashboard({
    answers: { 'POST /api/screen/restore-displays': afterRestore },
  });
  page.hear(live);

  assert.equal(page.el('screen-pipeline').hidden, false);
  assert.equal(page.says('screen-pipeline'),
    'Virtual display (in-driver) · HDR10 · 240 Hz · NVIDIA RTX 4090 (NVENC) · Virtual sound');
  assert.equal(page.el('screen-telemetry').hidden, false);
  assert.equal(page.says('screen-telemetry'),
    'Cap 0.6 ms · Enc 1.2 ms · Queue 0.2 ms · Net 0.6 ms · Dec 1.8 ms · Total 4.7 ms');
  assert.equal(page.el('screen-restore-displays').hidden, false);

  // Unmeasured (0) telemetry stages are omitted rather than drawn as 0.0 ms.
  page.hear({
    ...live,
    viewers: [{
      ...viewerWithTelemetry,
      telemetry: { ...viewerWithTelemetry.telemetry, captureUs: 0, hostQueueUs: 0, clientDecodeUs: 0, clientPipelineUs: 0 },
    }],
  });
  assert.equal(page.says('screen-telemetry'), 'Enc 1.2 ms · Net 0.6 ms · Total 1.5 ms');

  await page.click('screen-restore-displays');
  assert.ok(page.asked.includes('POST /api/screen/restore-displays {}'));
  assert.equal(page.el('screen-restore-displays').hidden, true);

  // Ticking telemetry figures patch in place with zero DOM rebuilds.
  page.hear(live);
  const beforeWrites = ['screen-pipeline', 'screen-telemetry', 'screen-figures']
    .reduce((sum, id) => sum + page.el(id).markupWrites, 0);
  for (let enc = 1100; enc <= 1500; enc += 100) {
    page.hear({
      ...live,
      viewers: [{
        ...viewerWithTelemetry,
        telemetry: { ...viewerWithTelemetry.telemetry, encodeUs: enc },
      }],
    });
  }
  const afterWrites = ['screen-pipeline', 'screen-telemetry', 'screen-figures']
    .reduce((sum, id) => sum + page.el(id).markupWrites, 0);
  assert.equal(afterWrites, beforeWrites, 'ticking telemetry does not rebuild DOM');
  assert.match(page.says('screen-telemetry'), /Enc 1\.5 ms/);
}

async function testD95AllSixLocalesAndCapabilitiesHydration() {
  for (const loc of ['en', 'bs', 'de', 'es', 'fr', 'pt-BR']) {
    const page = await settings({
      language: loc,
      answers: {
        'GET /api/screen': {
          ...screen(),
          // Omit strategies so refreshScreenOverview merges /api/server/capabilities.
        },
        'GET /api/server/capabilities': {
          host: {
            screen: {
              strategyConfigured: 'auto',
              strategyActive: 'virtual_capture',
              strategies: [
                { id: 'auto', supported: true, available: true, reason: null },
                { id: 'virtual_driver_encode', supported: false, available: false, reason: 'notOnThisSystem' },
                { id: 'virtual_capture', supported: true, available: true, reason: null },
                { id: 'physical_mirror', supported: true, available: true, reason: null },
              ],
              matchClientMode: true,
              refreshMultiplier: '2x',
              blankPhysicalSupported: true,
              blankPhysicalEnabled: false,
              hdrMode: 'auto',
              hdr10Supported: true,
            },
            sound: {
              strategyConfigured: 'auto',
              strategyActive: 'virtual_sink',
              strategies: [
                { id: 'auto', supported: true, available: true, reason: null },
                { id: 'virtual_sink', supported: true, available: true, reason: null },
                { id: 'loopback_shared', supported: true, available: true, reason: null },
              ],
              periodMs: 5.0,
            },
          },
        },
      },
    });
    assert.ok(page.says('settings-screenDisplayStrategy-active').length > 0, loc);
    assert.ok(page.says('settings-screenHdrMode-status').length > 0, loc);
    assert.ok(page.says('settings-screenSoundStrategy-status').length > 0, loc);
    assert.equal(
      page.el('settings-screenDisplayStrategy').options.find((o) => o.value === 'virtual_driver_encode').disabled,
      true,
      loc,
    );
  }
}

async function testAllowReversePairingWhenWindowClosedToggle() {
  // Absent in /api/status -> defaults to ON (checked=true).
  const pageDefault = await settings({ answers: { 'GET /api/status': {} } });
  const toggleDefault = pageDefault.el('settings-allowReversePairingWhenWindowClosed');
  assert.equal(toggleDefault.checked, true);

  // Turning it off posts allowReversePairingWhenWindowClosed=false to /api/config.
  toggleDefault.checked = false;
  await toggleDefault.fire('change');
  assert.ok(
    pageDefault.asked.some((req) =>
      req === 'POST /api/config {"allowReversePairingWhenWindowClosed":false}'),
    `expected POST /api/config false, got ${JSON.stringify(pageDefault.asked)}`,
  );

  // Explicit false in /api/status -> seeds unchecked, toggling back on posts true.
  const pageLocked = await settings({
    answers: { 'GET /api/status': { allowReversePairingWhenWindowClosed: false } },
  });
  const toggleLocked = pageLocked.el('settings-allowReversePairingWhenWindowClosed');
  assert.equal(toggleLocked.checked, false);
  toggleLocked.checked = true;
  await toggleLocked.fire('change');
  assert.ok(
    pageLocked.asked.some((req) =>
      req === 'POST /api/config {"allowReversePairingWhenWindowClosed":true}'),
    `expected POST /api/config true, got ${JSON.stringify(pageLocked.asked)}`,
  );
}

async function testPhase5ModalStackNavigationAndOffline() {
  // ERR-R4-W02: index.html has zero inline style= attributes, and views/modals toggle .hidden.
  assert.ok(!readWeb('index.html').includes('style='), 'index.html must contain zero inline style= attributes');

  // NAV-SAT-1: popstate closes top dismissible modal without navigating underneath.
  const page = await openPage({ at: '/dashboard' });
  assert.equal(page.el('view-dashboard').hidden, false);
  assert.equal(page.el('view-settings').hidden, true);
  for (const modalId of ['restart-modal', 'forget-device-modal', 'leave-guard-modal', 'blank-confirm-modal']) {
    assert.equal(page.el(modalId).hidden, true, `${modalId} starts hidden`);
  }
  page.ctx.openModal('restart-modal', { dismissible: true });
  assert.equal(page.el('restart-modal').hidden, false);
  page.ctx.closeModal('restart-modal');
  assert.equal(page.el('restart-modal').hidden, true);

  page.ctx.openModal('forget-device-modal', { dismissible: true });
  assert.equal(page.el('forget-device-modal').hidden, false);
  page.ctx.location.pathname = '/settings';
  await page.fireWindow('popstate', { state: { navIdx: 0 } });
  assert.equal(page.el('forget-device-modal').hidden, true);
  assert.equal(page.activeView(), 'view-dashboard', 'did not navigate underneath modal');

  // NAV-SAT-3: blank-confirm-modal stacks above an open modal, ignores backdrop/popstate close,
  // and Escape immediately triggers safe physical display restore.
  const restorePage = await openPage({
    at: '/dashboard',
    answers: {
      'POST /api/screen/restore-displays': screen({
        blankPhysicalEnabled: false, physicalMonitorsBlanked: false, blankConfirmPending: false,
      }),
    },
  });
  restorePage.ctx.openModal('forget-device-modal', { dismissible: true });
  restorePage.hear(screen({
    blankPhysicalSupported: true, blankPhysicalEnabled: true,
    physicalMonitorsBlanked: true, blankConfirmPending: true, blankConfirmRemainingMs: 12_000,
  }));
  assert.equal(restorePage.el('blank-confirm-modal').hidden, false);
  assert.ok(Number(restorePage.el('blank-confirm-modal').style.zIndex) >
    Number(restorePage.el('forget-device-modal').style.zIndex),
    'M-5: stacked modal receives strictly higher z-index');
  await restorePage.fireDocument('keydown', { key: 'Escape', preventDefault: () => {} });
  await settled();
  assert.ok(restorePage.asked.includes('POST /api/screen/restore-displays {}'));

  // M-5: /logs redirect preserves navIdx state, search query, and hash.
  const redirPage = await openPage({ at: '/dashboard' });
  redirPage.ctx.location.pathname = '/logs';
  redirPage.ctx.location.search = '?q=test';
  redirPage.ctx.location.hash = '#top';
  redirPage.ctx.route();
  const lastReplace = redirPage.historyCalls.filter((c) => c.op === 'replaceState').at(-1);
  assert.ok(lastReplace && lastReplace.url === '/diagnostics?q=test#top',
    'M-5: canonical redirect preserves search+hash');
  assert.equal(typeof lastReplace.state.navIdx, 'number',
    'M-5: canonical redirect preserves navIdx in history.state');

  // NAV-SAT-6: showOffline closes all open modals and clears inert on app shell.
  page.ctx.openModal('forget-device-modal', { dismissible: true });
  page.ctx.showOffline();
  assert.equal(page.el('forget-device-modal').hidden, true);
  assert.equal(page.el('view-offline').hidden, false);
  assert.equal(page.el('view-dashboard').hidden, true);
  assert.equal(page.el('app-shell-main').inert, false);

  // NAV-SAT-2: leave-guard Keep editing uses history.go(delta) rather than pushing a duplicate.
  const sPage = await openPage({
    at: '/dashboard',
    answers: { 'GET /api/status': { udpPort: 9876, screenPort: 9880, allowScreen: false } },
  });
  sPage.ctx.navigate('/settings');
  await settled();
  assert.equal(sPage.el('view-settings').hidden, false);
  assert.equal(sPage.el('view-dashboard').hidden, true);
  await sPage.type('settings-udpPort', '9999');
  assert.equal(sPage.mayLeave(), false);
  const pushesBefore = sPage.historyCalls.filter((c) => c.op === 'pushState').length;
  sPage.ctx.location.pathname = '/dashboard';
  await sPage.fireWindow('popstate', { state: { navIdx: 0 } });
  assert.equal(sPage.el('leave-guard-modal').hidden, false);
  await sPage.click('leave-modal-stay');
  assert.equal(sPage.el('leave-guard-modal').hidden, true);
  const pushesAfter = sPage.historyCalls.filter((c) => c.op === 'pushState').length;
  assert.equal(pushesAfter, pushesBefore, 'Keep editing must not pushState duplicate');
  assert.ok(sPage.historyCalls.some((c) => c.op === 'go' && c.delta === 1),
    'Keep editing uses history.go(delta)');
}

async function testPhase5WebCastRosterDisplaysRoleAndControllers() {
  // WEB-CAST-10: allowScreen === false hides #screen-section even when Cast devices exist.
  const page = await openPage({
    at: '/dashboard',
    answers: {
      'POST /api/paired/dev-1/role': { ok: true },
      'DELETE /api/connections/conn-1/controllers/0': { ok: true },
      'POST /api/screen/cast': { ok: true },
    },
  });
  page.hear(screen({
    allowScreen: false,
    castDevices: [{ id: 'cast:1', name: 'Living room TV', capabilityTier: 'video', nativeDish: { online: false } }],
  }));
  assert.equal(page.el('screen-section').hidden, true);

  // WEB-CAST-09: Active Screens strip, localized display/audio labels, Admin/Cast badges vs Guest select,
  // castBlocked & castEnded notices, populated castDevices with Native Dish badge, and 1 Hz in-place roster patching.
  const makeMultiState = (ownerFps = 60) => screen({
    allowScreen: true,
    app: { id: 'steam', state: 'running' },
    video: PIXEL,
    audio: PIXEL,
    castBlocked: true,
    castEnded: { name: 'Living room TV', reason: 'stopped' },
    castDevices: [
      { id: 'cast:1', name: 'Living room TV', capabilityTier: 'video',
        nativeDish: { online: true, name: 'Living room TV' } },
      { id: 'cast:2', name: 'Kitchen Speaker', capabilityTier: 'audio-only', nativeDish: null },
    ],
    multiStream: {
      panicMutedGuests: false,
      displays: [
        { id: 'primary', label: 'Primary screen', width: 2560, height: 1440, refreshHz: 144, hdr10: true, attachCount: 2 },
      ],
      streams: [
        { streamId: 1, deviceName: 'Owner Phone', ownerRole: 'admin', transport: 'native_udp',
          displaySourceId: 'primary', audioRoute: 'with_stream', inputPolicy: 'interactive',
          video: { width: 1920, height: 1080, fps: ownerFps } },
        { streamId: 2, deviceName: 'Guest Tablet', ownerRole: 'guest', transport: 'native_udp',
          displaySourceId: 'virtual:disp-1', audioRoute: 'device_only', inputPolicy: 'gamepad_only',
          video: { width: 1280, height: 720, fps: 60 } },
      ],
    },
  });
  page.hear(makeMultiState(60));
  assert.equal(page.el('screen-section').hidden, false);
  assert.equal(page.el('screen-active-displays').hidden, false);
  assert.match(page.says('screen-active-displays'), /Primary screen/);
  assert.match(page.says('screen-active-displays'), /HDR10/);
  assert.match(page.says('screen-active-displays'), /2 viewers/);
  assert.match(page.el('screen-roster').innerHTML, /Input permissions for Guest Tablet/);
  assert.ok(!page.el('screen-roster').innerHTML.includes('with_stream'), 'audioRoute localized');
  assert.ok(!page.el('screen-roster').innerHTML.includes('device_only'), 'audioRoute localized');
  assert.equal(page.el('screen-cast-controls').hidden, false);
  assert.match(page.el('screen-cast-target').innerHTML, /Living room TV/);
  assert.ok(!page.el('screen-cast-target').innerHTML.includes('Kitchen Speaker'),
    'audio-only Cast targets are filtered out');
  assert.equal(page.el('screen-cast-status-note').hidden, false);
  assert.match(page.says('screen-cast-status-note'), /Cast TVs is blocked/);
  assert.equal(page.says('screen-panic-mute'), 'Pause guest input');

  // Verify 1 Hz roster detail patching updates live FPS in-place via Map lookup with zero markupWrites.
  const ownerDetail = page.el('screen-roster').querySelector('[data-roster-detail="1"]');
  assert.ok(ownerDetail, 'roster detail element for stream 1 must exist');
  assert.match(ownerDetail.textContent, /1920 × 1080 · 60 fps/);
  const dWrites = page.el('screen-active-displays').markupWrites;
  const rWrites = page.el('screen-roster').markupWrites;
  page.hear(makeMultiState(120));
  page.hear(makeMultiState(120));
  assert.equal(page.el('screen-active-displays').markupWrites, dWrites);
  assert.equal(page.el('screen-roster').markupWrites, rWrites,
    '1 Hz roster FPS update must patch detail text in place without rebuilding markup');
  assert.match(ownerDetail.textContent, /1920 × 1080 · 120 fps/);

  // WEB-CAST-11 & WEB-CAST-12: Paired device Admin/Guest role pills + Controller Hz, Unplug, & CSSOM lightbar swatch.
  page.hearDevices(
    [{ id: 'dev-1', name: 'Pixel 9', role: 'guest', lastIP: '192.168.1.20', pairedAt: '2026-12-29' }],
    [{
      connectionId: 'conn-1', deviceId: 'dev-1', deviceName: 'Pixel 9', ip: '192.168.1.20',
      controllers: [{ controllerIndex: 0, serialNo: 1, pluggedIn: true, catalogSlug: 'xbox360',
        controllerTypeLabel: 'Xbox', backend: 'vigem', lightbarCapable: true, lightbar: '#3366ff',
        input: { frames: 240, rateHz: 120, lastAtMs: 500 } }],
    }],
  );
  assert.match(page.el('device-list').innerHTML, /data-act="set-role"/);
  assert.match(page.el('controller-list').innerHTML, /ctrl-input-rate/);
  assert.match(page.el('controller-list').innerHTML, /data-act="unplug-controller"/);
  assert.ok(!page.el('controller-list').innerHTML.includes('style='),
    'controller-list must not emit inline style= attributes');
  const swatchEl = page.el('controller-list').querySelector('.lightbar-swatch[data-swatch]');
  assert.ok(swatchEl, 'lightbar swatch rendered with data-swatch');
  assert.equal(swatchEl.style.backgroundColor, '#3366ff');
  assert.equal(page.ctx.controllerInputText({
    pluggedIn: true, input: { frames: 240, rateHz: 120, lastAtMs: 500 },
  }), 'Active · 120 Hz');
  assert.equal(page.ctx.controllerInputText({
    pluggedIn: true, input: { frames: 0, rateHz: 0, lastAtMs: 0 },
  }), 'Idle');

  // WEB-CAST-13: Inline SVG QR uses Dish tokens and pin-digits disables while windowOpen.
  page.hearPin({
    windowOpen: true, currentPin: '4821', previousPin: '', secondsRemaining: 95,
    pinDigits: 4, qrUri: 'dish://pair?host=192.168.1.10&port=9443&pin=4821',
  });
  assert.equal(page.el('pin-digits').disabled, true);
  assert.match(page.el('pin-qr-svg').innerHTML, /--dish-qr-quiet-zone/);
  assert.match(page.el('pin-qr-svg').innerHTML, /--dish-qr-module/);
  page.hearPin({ windowOpen: false, currentPin: '', previousPin: '', secondsRemaining: 0, pinDigits: 6 });
  assert.equal(page.el('pin-digits').disabled, false);
  assert.equal(page.el('pin-digits').value, '6');
}

async function testPhase5SettingsD99GamestreamHideAndRefreshLibrary() {
  const refreshed = screen({ apps: [{ id: 'desktop', kind: 'desktop', name: 'Desktop', running: true }] });
  const page = await settings({
    answers: {
      'GET /api/status': { allowMouseControl: false, allowKeyboardControl: false, gamestreamHost: false },
      'POST /api/config': { ok: true },
      'POST /api/gamestream/pin': { ok: true },
      'POST /api/screen/apps/refresh': refreshed,
    },
  });
  // D-99: unified keyboard & mouse toggle defaults OFF and posts both keys.
  assert.equal(page.el('settings-allowMouseControl').checked, false);
  await page.toggle('settings-allowMouseControl', true);
  assert.ok(page.asked.some((r) => r.includes('"allowKeyboardAndMouseControl":true') &&
    r.includes('"allowMouseControl":true') && r.includes('"allowKeyboardControl":true')));

  // WEB-CAST-14: gamestream PIN row hidden while gamestreamHost is OFF, visible when ON.
  assert.equal(page.el('settings-gamestream-pin-row').hidden, true);
  await page.toggle('settings-gamestreamHost', true);
  assert.equal(page.el('settings-gamestream-pin-row').hidden, false);

  // P0 BUG #1: #settings-gamestream-pin-submit works on direct /settings visits without visiting /dashboard.
  page.el('settings-gamestream-pin').value = '4821';
  await page.click('settings-gamestream-pin-submit');
  await settled();
  assert.ok(page.asked.includes('POST /api/gamestream/pin {"pin":"4821"}'),
    'GameStream PIN submit must work on direct /settings navigation');
  assert.equal(page.el('settings-gamestream-pin').value, '');
  assert.equal(page.el('settings-gamestream-pin-status').hidden, false);

  // DRIFT-055: Refresh library button calls POST /api/screen/apps/refresh.
  await page.click('settings-btnRefreshLibrary');
  await settled();
  assert.ok(page.asked.includes('POST /api/screen/apps/refresh {}'));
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
await testD95SettingsAndCapabilities();
await testD95BlankingRollbackModalAndRestore();
await testD95DashboardTelemetryAndRestore();
await testD95AllSixLocalesAndCapabilitiesHydration();
await testAllowReversePairingWhenWindowClosedToggle();
await testPhase5ModalStackNavigationAndOffline();
await testPhase5WebCastRosterDisplaysRoleAndControllers();
await testPhase5SettingsD99GamestreamHideAndRefreshLibrary();

console.log('test_web_screen_ui: ALL PASS');
