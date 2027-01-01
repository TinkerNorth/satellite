// SPDX-License-Identifier: LGPL-3.0-or-later
// Shared minimal DOM test fixture for Satellite's native ES module web UI tests.
// Replaces the old dual node:vm sandboxes with direct ES module imports.

import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

globalThis.__SATELLITE_TEST_NO_AUTOBOOT__ = true;

const __dirname = path.dirname(fileURLToPath(import.meta.url));
export const webDir = path.resolve(__dirname, '..', 'web');

export function readWeb(file) {
  return fs.readFileSync(path.join(webDir, file), 'utf8');
}

export function jsonResponse(data, status = 200) {
  return { ok: status < 400, status, json: async () => data };
}

function decodeEntities(text) {
  return String(text || '')
    .replace(/&#39;/g, "'")
    .replace(/&quot;/g, '"')
    .replace(/&lt;/g, '<')
    .replace(/&gt;/g, '>')
    .replace(/&amp;/g, '&');
}

export function wordsOf(markup) {
  return decodeEntities(String(markup || '').replace(/<[^>]*>/g, ' '))
    .replace(/\s+/g, ' ')
    .trim();
}

function camelToDataAttr(prop) {
  return 'data-' + String(prop).replace(/[A-Z]/g, (ch) => '-' + ch.toLowerCase());
}

const VOID_TAGS = new Set([
  'area', 'base', 'br', 'col', 'embed', 'hr', 'img', 'input', 'link', 'meta', 'param', 'source',
  'track', 'wbr', 'circle', 'rect', 'path', 'animate', 'animatetransform',
]);

function matchesSimple(el, sel) {
  if (!el || el.nodeType !== 1) return false;
  let rest = sel.trim();
  if (!rest) return false;

  // Handle :not([attr]) and :not([attr="val"])
  const notMatches = [];
  rest = rest.replace(/:not\(([^)]+)\)/g, (_, inner) => {
    notMatches.push(inner.trim());
    return '';
  });
  for (const neg of notMatches) {
    if (matchesSimple(el, neg)) return false;
  }

  // Extract attribute selectors
  const attrs = [];
  rest = rest.replace(/\[([a-zA-Z0-9_-]+)(?:="([^"]*)")?\]/g, (_, name, val) => {
    attrs.push([name, val]);
    return '';
  });

  // Extract id selector
  let wantId = null;
  rest = rest.replace(/#([a-zA-Z0-9_-]+)/g, (_, id) => {
    wantId = id;
    return '';
  });

  // Extract class selectors
  const wantClasses = [];
  rest = rest.replace(/\.([a-zA-Z0-9_-]+)/g, (_, cls) => {
    wantClasses.push(cls);
    return '';
  });

  const wantTag = rest.trim().toUpperCase();
  if (wantTag && wantTag !== '*' && el.tagName !== wantTag) return false;
  if (wantId !== null && el.id !== wantId) return false;
  for (const cls of wantClasses) {
    if (!el.classList.contains(cls)) return false;
  }
  for (const [name, val] of attrs) {
    if (!el.attributes.has(name)) return false;
    if (val !== undefined && el.attributes.get(name) !== val) return false;
  }
  return true;
}

function matchesSelector(el, selector) {
  const groups = String(selector || '').split(',').map((s) => s.trim()).filter(Boolean);
  for (const group of groups) {
    const parts = group.split(/\s+/).filter(Boolean);
    if (parts.length === 0) continue;
    if (!matchesSimple(el, parts[parts.length - 1])) continue;
    if (parts.length === 1) return true;
    let cur = el.parentNode;
    let idx = parts.length - 2;
    while (cur && idx >= 0) {
      if (matchesSimple(cur, parts[idx])) idx--;
      cur = cur.parentNode;
    }
    if (idx < 0) return true;
  }
  return false;
}

export class FakeTextNode {
  constructor(text) {
    this.nodeType = 3;
    this.textContent = String(text);
    this.parentNode = null;
  }
  cloneNode() {
    return new FakeTextNode(this.textContent);
  }
}

export class FakeElement {
  constructor(tag, attributes = []) {
    this.nodeType = 1;
    this.tagName = String(tag).toUpperCase();
    this.attributes = new Map(attributes);
    this.hidden = this.attributes.has('hidden');
    this.disabled = this.attributes.has('disabled');
    this.checked = this.attributes.has('checked');
    this.inert = false;
    this.typed = this.attributes.get('value') || '';
    this.style = {};
    this.listeners = new Map();
    this.markup = '';
    this.markupWrites = 0;
    this.text = '';
    this.options = [];
    this.children = [];
    this.childNodes = [];
    this.parentNode = null;
    this.scrollTop = 0;
    this.scrollHeight = 100;
    this.href = this.attributes.get('href') || '';
    this.src = this.attributes.get('src') || '';
    this.title = this.attributes.get('title') || '';
    this.type = this.attributes.get('type') || '';

    const classes = new Set((this.attributes.get('class') || '').split(/\s+/).filter(Boolean));
    this._classes = classes;
    this.classList = {
      add: (...names) => names.forEach((name) => { if (name) classes.add(name); }),
      remove: (...names) => names.forEach((name) => classes.delete(name)),
      contains: (name) => classes.has(name),
      toggle: (name, on) => {
        const next = on === undefined ? !classes.has(name) : Boolean(on);
        if (next) classes.add(name);
        else classes.delete(name);
        return next;
      },
    };
    this.dataset = new Proxy({}, {
      get: (_, prop) => {
        const val = this.attributes.get(camelToDataAttr(prop));
        return val === undefined ? undefined : val;
      },
      set: (_, prop, val) => {
        this.attributes.set(camelToDataAttr(prop), String(val));
        return true;
      },
      deleteProperty: (_, prop) => {
        this.attributes.delete(camelToDataAttr(prop));
        return true;
      },
    });
    if (this.tagName === 'TEMPLATE') {
      this.content = new FakeElement('#document-fragment');
    }
  }

  get id() { return this.attributes.get('id') || ''; }
  set id(v) { this.attributes.set('id', String(v)); }

  get className() { return Array.from(this._classes).join(' '); }
  set className(v) {
    this._classes.clear();
    for (const c of String(v || '').split(/\s+/).filter(Boolean)) this._classes.add(c);
    this.attributes.set('class', this.className);
  }

  get offsetParent() { return this.hidden ? null : {}; }

  get value() { return this.typed; }
  set value(value) { this.typed = String(value); }

  get innerHTMLWrites() { return this.markupWrites; }
  set innerHTMLWrites(v) { this.markupWrites = v; }

  get innerHTML() { return this.markup; }
  set innerHTML(markup) {
    this.markupWrites++;
    this.markup = String(markup);
    this.text = '';
    this.children = [];
    this.childNodes = [];
    this.options = [];
    const parsed = parseTree(this.markup);
    for (const child of parsed.topLevel) {
      child.parentNode = this;
      this.children.push(child);
      this.childNodes.push(child);
    }
    if (this.tagName === 'SELECT') {
      this.options = parsed.all.filter((n) => n.tagName === 'OPTION');
    }
  }

  get textContent() {
    if (this.text) return this.text;
    if (this.markup) return wordsOf(this.markup);
    if (this.childNodes.length > 0) {
      return this.childNodes.map((n) => n.textContent || '').join('');
    }
    return '';
  }
  set textContent(text) {
    this.text = String(text);
    this.markup = '';
    this.children = [];
    this.childNodes = [];
  }

  get childElementCount() { return this.children.length; }
  get firstElementChild() { return this.children[0] || null; }

  appendChild(node) {
    if (!node) return node;
    if (node.isFragment) {
      for (const c of node.childNodes) this.appendChild(c);
      node.children = [];
      node.childNodes = [];
      return node;
    }
    node.parentNode = this;
    this.childNodes.push(node);
    if (node.nodeType === 1) this.children.push(node);
    return node;
  }

  removeChild(node) {
    const idx = this.children.indexOf(node);
    if (idx >= 0) this.children.splice(idx, 1);
    const nidx = this.childNodes.indexOf(node);
    if (nidx >= 0) this.childNodes.splice(nidx, 1);
    if (node) node.parentNode = null;
    return node;
  }

  replaceChildren(...nodes) {
    this.children = [];
    this.childNodes = [];
    this.text = '';
    this.markup = '';
    for (const n of nodes) this.appendChild(n);
  }

  remove() {
    if (this.parentNode && typeof this.parentNode.removeChild === 'function') {
      this.parentNode.removeChild(this);
    }
  }

  cloneNode(deep = false) {
    const copy = new FakeElement(this.tagName.toLowerCase(), Array.from(this.attributes.entries()));
    copy.hidden = this.hidden;
    copy.disabled = this.disabled;
    copy.checked = this.checked;
    copy.typed = this.typed;
    copy.text = this.text;
    copy.markup = this.markup;
    if (deep) {
      for (const child of this.childNodes) {
        copy.appendChild(child.cloneNode(true));
      }
    }
    return copy;
  }

  getAttribute(name) {
    if (name === 'class') return this.className || null;
    return this.attributes.get(name) ?? null;
  }
  setAttribute(name, value) {
    const str = String(value);
    this.attributes.set(name, str);
    if (name === 'hidden') this.hidden = true;
    else if (name === 'class') this.className = str;
    else if (name === 'src') this.src = str;
    else if (name === 'href') this.href = str;
  }
  removeAttribute(name) {
    this.attributes.delete(name);
    if (name === 'hidden') this.hidden = false;
  }
  hasAttribute(name) {
    return this.attributes.has(name);
  }

  matches(selector) {
    return matchesSelector(this, selector);
  }

  closest(selector) {
    let cur = this;
    while (cur) {
      if (cur.nodeType === 1 && cur.matches(selector)) return cur;
      cur = cur.parentNode;
    }
    return null;
  }

  contains(other) {
    let cur = other;
    while (cur) {
      if (cur === this) return true;
      cur = cur.parentNode;
    }
    return false;
  }

  _collectDescendants(out) {
    for (const child of this.children) {
      out.push(child);
      child._collectDescendants(out);
    }
  }

  querySelectorAll(selector) {
    const all = [];
    this._collectDescendants(all);
    return all.filter((el) => el.matches(selector));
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
  dispatchEvent(typeOrEvent) {
    const type = typeof typeOrEvent === 'string' ? typeOrEvent : typeOrEvent.type;
    const ev = typeof typeOrEvent === 'string' ? { type, target: this, currentTarget: this } : typeOrEvent;
    for (const listener of this.listeners.get(type) || []) listener(ev);
  }
  focus() {
    if (typeof document !== 'undefined') document.activeElement = this;
  }
  click() {
    this.dispatchEvent('click');
  }
  scrollIntoView() {}

  async fire(type, event = {}) {
    const ev = Object.assign({ type, target: this, currentTarget: this, preventDefault: () => {} }, event);
    for (const listener of this.listeners.get(type) || []) await listener(ev);
  }

  async clickInside(act) {
    assert.ok(this.markup.includes(`data-act="${act}"`), `no ${act} to click`);
    const button = new FakeElement('button', [['data-act', act]]);
    button.parentNode = this;
    await this.fire('click', { target: button });
  }
}

function parseTree(html) {
  const all = [];
  const topLevel = [];
  const stack = [];
  const tokenRe = /<(\/?)([a-z][a-z0-9-]*)((?:\s+[a-z0-9:-]+(?:="[^"]*")?)*)\s*(\/?)>/gi;
  for (const m of String(html || '').matchAll(tokenRe)) {
    const [, closeSlash, rawTag, rest, selfClose] = m;
    const tag = rawTag.toLowerCase();
    if (closeSlash) {
      for (let i = stack.length - 1; i >= 0; i--) {
        if (stack[i].tagName === tag.toUpperCase()) {
          stack.length = i;
          break;
        }
      }
      continue;
    }
    const attributes = [...rest.matchAll(/([a-z0-9:-]+)(?:="([^"]*)")?/gi)]
      .map(([, name, value]) => [name, value === undefined ? '' : decodeEntities(value)]);
    const el = new FakeElement(tag, attributes);
    all.push(el);
    const parent = stack.length > 0 ? stack[stack.length - 1] : null;
    if (parent) {
      if (parent.tagName === 'TEMPLATE') {
        parent.content.appendChild(el);
      } else {
        parent.appendChild(el);
        if (tag === 'option' && parent.tagName === 'SELECT') parent.options.push(el);
      }
    } else {
      topLevel.push(el);
    }
    if (!selfClose && !VOID_TAGS.has(tag)) {
      stack.push(el);
    }
  }
  return { all, topLevel };
}

import { resetI18nForTest } from '../web/js/client/i18n.js';
import { resetSseForTest } from '../web/js/client/sse.js';
import { resetDomStateForTest } from '../web/js/views/dom.js';
import { resetModalStateForTest } from '../web/js/views/modal.js';
import { resetRouterForTest } from '../web/js/views/router.js';
import { resetOfflineMonitorForTest } from '../web/js/views/offline_monitor.js';
import { resetUpdatesViewForTest } from '../web/js/views/updates_view.js';
import { resetDriverBannerForTest } from '../web/js/views/driver_banner_view.js';
import { resetControllersViewForTest } from '../web/js/views/controllers_view.js';
import { resetPairingViewForTest } from '../web/js/views/pairing_view.js';
import { resetDevicesViewForTest } from '../web/js/views/devices_view.js';
import { resetScreenViewForTest } from '../web/js/views/screen_view.js';
import { resetScreenSettingsViewForTest } from '../web/js/views/screen_settings_view.js';
import { resetDashboardViewForTest } from '../web/js/views/dashboard_view.js';
import { resetSettingsViewForTest } from '../web/js/views/settings_view.js';
import { resetDebugViewForTest } from '../web/js/views/debug_view.js';
import { resetDiagnosticsViewForTest } from '../web/js/views/diagnostics_view.js';
import { resetLogsViewForTest } from '../web/js/views/logs_view.js';
import { bootApp } from '../web/app.js';
import { resetFileNoticesForTest } from '../web/js/views/file_notices_view.js';
import { updateScreen } from '../web/js/views/screen_view.js';
import { updatePinPanel } from '../web/js/views/pairing_view.js';
import { updateConnections } from '../web/js/views/controllers_view.js';
import { setDevicesData, setConnectionsData, renderDeviceList } from '../web/js/views/devices_view.js';
import { getActiveViewId, canLeaveActiveView, route } from '../web/js/views/router.js';

export function resetAllWebState() {
  resetI18nForTest();
  resetSseForTest();
  resetDomStateForTest();
  resetModalStateForTest();
  resetRouterForTest();
  resetOfflineMonitorForTest();
  resetUpdatesViewForTest();
  resetDriverBannerForTest();
  resetControllersViewForTest();
  resetPairingViewForTest();
  resetDevicesViewForTest();
  resetScreenViewForTest();
  resetScreenSettingsViewForTest();
  resetDashboardViewForTest();
  resetSettingsViewForTest();
  resetDebugViewForTest();
  resetDiagnosticsViewForTest();
  resetLogsViewForTest();
  resetFileNoticesForTest();
}

const realSetInterval = globalThis.setInterval;
const realClearInterval = globalThis.clearInterval;

export function installDomEnvironment({
  html = readWeb('index.html'),
  at = '/dashboard',
  language = 'en',
  answers = {},
  fetchImpl = null,
  controlledIntervals = false,
} = {}) {
  resetAllWebState();

  const parsed = html ? parseTree(html) : { all: [], topLevel: [] };
  const byId = new Map();
  for (const el of parsed.all) {
    const id = el.getAttribute('id');
    if (id) byId.set(id, el);
  }

  let createElementCalls = 0;
  const asked = [];
  const winListeners = new Map();
  const docListeners = new Map();
  const historyCalls = [];
  const intervals = new Map();
  let nextIntervalId = 1;

  const rootEl = new FakeElement('html');
  const bodyEl = new FakeElement('body');
  for (const top of parsed.topLevel) {
    if (top.tagName !== 'HTML' && top.tagName !== 'HEAD' && top.tagName !== 'BODY') {
      bodyEl.appendChild(top);
    }
  }

  const locationObj = { pathname: at, search: '', hash: '', port: '', reload: () => {} };
  const historyObj = {
    state: null,
    pushState(state, _title, url) {
      this.state = state;
      historyCalls.push({ op: 'pushState', state, url });
      if (typeof url === 'string') locationObj.pathname = url.split('?')[0].split('#')[0];
    },
    replaceState(state, _title, url) {
      this.state = state;
      historyCalls.push({ op: 'replaceState', state, url });
      if (typeof url === 'string') locationObj.pathname = url.split('?')[0].split('#')[0];
    },
    go(delta) {
      historyCalls.push({ op: 'go', delta });
    },
  };

  const documentObj = {
    hidden: false,
    readyState: 'complete',
    activeElement: null,
    documentElement: rootEl,
    body: bodyEl,
    createElement(tag) {
      createElementCalls++;
      return new FakeElement(tag);
    },
    createTextNode(text) {
      return new FakeTextNode(text);
    },
    createDocumentFragment() {
      return {
        isFragment: true,
        children: [],
        childNodes: [],
        appendChild(n) {
          this.childNodes.push(n);
          if (n && n.nodeType === 1) this.children.push(n);
          return n;
        },
      };
    },
    getElementById(id) {
      return byId.get(id) || null;
    },
    querySelector(selector) {
      return this.querySelectorAll(selector)[0] || null;
    },
    querySelectorAll(selector) {
      return parsed.all.filter((el) => el.matches(selector));
    },
    contains: () => true,
    addEventListener(type, fn) {
      docListeners.set(type, [...(docListeners.get(type) || []), fn]);
    },
    removeEventListener(type, fn) {
      docListeners.set(type, (docListeners.get(type) || []).filter((f) => f !== fn));
    },
    dispatchEvent(typeOrEvent) {
      const type = typeof typeOrEvent === 'string' ? typeOrEvent : typeOrEvent.type;
      const ev = typeof typeOrEvent === 'string' ? { type } : typeOrEvent;
      for (const fn of docListeners.get(type) || []) fn(ev);
    },
  };

  const storageMap = new Map();
  const makeStorage = () => ({
    getItem: (k) => (storageMap.has(k) ? storageMap.get(k) : null),
    setItem: (k, v) => { storageMap.set(k, String(v)); },
    removeItem: (k) => { storageMap.delete(k); },
  });

  const defaultFetch = async (url, options = {}) => {
    if (url.startsWith('/lang/')) return jsonResponse(JSON.parse(readWeb(url.slice(1))));
    const request = (options.method || 'GET') + ' ' + url;
    asked.push(options.body ? request + ' ' + options.body : request);
    const answer = answers[request];
    if (typeof answer === 'function') return answer(JSON.parse(options.body || '{}'));
    return answer === undefined ? jsonResponse({}) : jsonResponse(answer);
  };

  globalThis.document = documentObj;
  globalThis.window = globalThis;
  globalThis.location = locationObj;
  globalThis.history = historyObj;
  Object.defineProperty(globalThis, 'navigator', {
    value: { language, languages: [language], clipboard: { writeText: async () => {} } },
    configurable: true,
    writable: true,
  });
  globalThis.localStorage = makeStorage();
  globalThis.sessionStorage = makeStorage();
  globalThis.getComputedStyle = () => ({ getPropertyValue: () => '' });
  globalThis.HTMLElement = FakeElement;
  globalThis.EventSource = class FakeEventSource {
    addEventListener() {}
    close() {}
  };
  globalThis.CustomEvent = class CustomEvent {
    constructor(type) { this.type = type; }
  };
  globalThis.scrollTo = () => {};
  globalThis.addEventListener = (type, fn) => {
    winListeners.set(type, [...(winListeners.get(type) || []), fn]);
  };
  globalThis.removeEventListener = (type, fn) => {
    winListeners.set(type, (winListeners.get(type) || []).filter((f) => f !== fn));
  };
  globalThis.fetch = fetchImpl || defaultFetch;

  if (controlledIntervals) {
    globalThis.setInterval = (fn, ms) => {
      const id = nextIntervalId++;
      intervals.set(id, { fn, ms });
      return id;
    };
    globalThis.clearInterval = (id) => {
      intervals.delete(id);
    };
  } else {
    globalThis.setInterval = () => 0;
    globalThis.clearInterval = () => {};
  }

  return {
    byId,
    elements: parsed.all,
    asked,
    historyCalls,
    intervals,
    document: documentObj,
    location: locationObj,
    history: historyObj,
    el(id) {
      const element = byId.get(id);
      assert.ok(element, `the page has no #${id}`);
      return element;
    },
    says(id) {
      return this.el(id).textContent.trim();
    },
    async fireWindow(type, event = {}) {
      for (const fn of winListeners.get(type) || []) await fn(event);
    },
    async fireDocument(type, event = {}) {
      for (const fn of docListeners.get(type) || []) await fn(event);
    },
    getCreateElementCalls: () => createElementCalls,
    resetCreateElementCalls: () => { createElementCalls = 0; },
    restoreTimers() {
      globalThis.setInterval = realSetInterval;
      globalThis.clearInterval = realClearInterval;
    },
  };
}

export const settled = () => new Promise((resolve) => setTimeout(resolve, 0));

export async function openAppPage({ at = '/dashboard', language = 'en', answers = {} } = {}) {
  const env = installDomEnvironment({ at, language, answers });
  await bootApp({ i18n: { force: true } });
  await settled();
  return {
    ...env,
    hear(screenState) { updateScreen(screenState); },
    hearPin(pinState) { updatePinPanel(pinState); },
    hearDevices(devices, connections) {
      const connObj = { connections };
      setDevicesData(devices);
      setConnectionsData(connObj);
      updateConnections(connObj);
      renderDeviceList();
    },
    mayLeave: () => canLeaveActiveView(),
    activeView: () => getActiveViewId(),
    goTo: (pathname) => {
      env.location.pathname = pathname;
      route();
    },
    async type(id, value) {
      env.el(id).value = value;
      await env.el(id).fire('input');
    },
    async select(id, value) {
      env.el(id).value = value;
      await env.el(id).fire('change');
    },
    async toggle(id, checked) {
      env.el(id).checked = checked;
      await env.el(id).fire('change');
    },
    click: (id) => env.el(id).fire('click'),
  };
}
