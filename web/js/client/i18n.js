// SPDX-License-Identifier: LGPL-3.0-or-later
// Browser-side i18n client for the Satellite admin UI.
//
// Loads JSON catalogs from /lang/<locale>.json concurrently (en fallback +
// active locale via Promise.all) and exposes synchronous `t(key, params)`
// lookups with Android-style (%1$s / %1$d / %%) and {name} interpolation.

export const SHIPPED_LOCALES = ['en', 'bs', 'de', 'es', 'fr', 'pt-BR'];
export const FALLBACK_LOCALE = 'en';

let catalog = {};
let fallback = {};
let activeLocale = FALLBACK_LOCALE;
let isReady = false;
let bootPromise = null;
let readyDeferred = null;
let readyResolve = null;

function ensureReadyDeferred() {
  if (!readyDeferred) {
    readyDeferred = new Promise((resolve) => {
      readyResolve = resolve;
    });
  }
  return readyDeferred;
}

function resolveReadyDeferred() {
  if (readyResolve) {
    const resolve = readyResolve;
    readyResolve = null;
    resolve();
  }
}

// Resolve a candidate BCP-47 tag onto a shipped locale, or null.
export function matchShipped(tag) {
  if (!tag) return null;
  if (SHIPPED_LOCALES.indexOf(tag) !== -1) return tag;
  const lang = String(tag).split('-')[0].toLowerCase();
  for (let i = 0; i < SHIPPED_LOCALES.length; i++) {
    const cand = SHIPPED_LOCALES[i];
    if (cand === lang) return cand;
    if (cand.toLowerCase().split('-')[0] === lang) return cand;
  }
  return null;
}

export function detectLocale(search, nav) {
  const query = search !== undefined
    ? search
    : (typeof location !== 'undefined' ? location.search : '');
  try {
    const qs = new URLSearchParams(query || '');
    const forced = qs.get('lang');
    if (forced) {
      const m = matchShipped(forced);
      if (m) return m;
    }
  } catch (e) { /* ignore */ }

  const navigatorObj = nav !== undefined
    ? nav
    : (typeof navigator !== 'undefined' ? navigator : null);
  const candidates = [];
  if (navigatorObj && Array.isArray(navigatorObj.languages)) {
    for (const l of navigatorObj.languages) candidates.push(l);
  }
  if (navigatorObj && navigatorObj.language) candidates.push(navigatorObj.language);
  for (const c of candidates) {
    const m = matchShipped(c);
    if (m) return m;
  }
  return FALLBACK_LOCALE;
}

async function loadCatalog(locale) {
  try {
    const r = await fetch('/lang/' + locale + '.json', { cache: 'no-cache' });
    if (!r.ok) return {};
    return await r.json();
  } catch (e) {
    return {};
  }
}

// Interpolate Android-style (%1$s / %1$d / %%) and {name} placeholders.
export function interpolate(str, params) {
  if (!params) return str.replace(/%%/g, '%');
  let out = str;
  out = out.replace(/\{(\w+)\}/g, (_, k) => (k in params ? String(params[k]) : '{' + k + '}'));
  out = out.replace(/%(\d+)\$[sd]/g, (_, idx) => {
    const i = parseInt(idx, 10);
    if (Array.isArray(params)) {
      return (i - 1 < params.length) ? String(params[i - 1]) : '';
    }
    if (params && (i in params)) return String(params[i]);
    return '';
  });
  return out.replace(/%%/g, '%');
}

export function t(key, params) {
  let s = null;
  if (catalog && key in catalog) s = catalog[key];
  else if (fallback && key in fallback) s = fallback[key];
  if (s === null || s === undefined) return key;
  return interpolate(s, params);
}

export function getLocale() {
  return activeLocale;
}

export function applyStaticDOM(root) {
  const scope = root || (typeof document !== 'undefined' ? document : null);
  if (!scope) return;
  const textNodes = scope.querySelectorAll('[data-i18n]');
  for (let i = 0; i < textNodes.length; i++) {
    const el = textNodes[i];
    const key = el.getAttribute('data-i18n');
    if (!key) continue;
    el.textContent = t(key);
  }
  const attrNodes = scope.querySelectorAll('[data-i18n-attr]');
  for (let i = 0; i < attrNodes.length; i++) {
    const el = attrNodes[i];
    const spec = el.getAttribute('data-i18n-attr');
    if (!spec) continue;
    const pairs = spec.split(',');
    for (let j = 0; j < pairs.length; j++) {
      const pair = pairs[j].trim();
      if (!pair) continue;
      const colon = pair.indexOf(':');
      if (colon < 0) continue;
      const attr = pair.slice(0, colon).trim();
      const key = pair.slice(colon + 1).trim();
      if (!attr || !key) continue;
      el.setAttribute(attr, t(key));
    }
  }
}

export function initI18n(opts = {}) {
  if (bootPromise && !opts.force) return bootPromise;
  isReady = false;
  let currentPromise;
  currentPromise = (async () => {
    try {
      const nextLocale = detectLocale(opts.search, opts.navigator);
      let nextFallback = {};
      let nextCatalog = {};
      if (nextLocale === FALLBACK_LOCALE) {
        nextFallback = await loadCatalog(FALLBACK_LOCALE);
        nextCatalog = nextFallback;
      } else {
        // Load English fallback and requested locale concurrently so non-English
        // first paint pays one round-trip instead of two.
        const [fb, loaded] = await Promise.all([
          loadCatalog(FALLBACK_LOCALE),
          loadCatalog(nextLocale),
        ]);
        nextFallback = fb;
        nextCatalog = (loaded && Object.keys(loaded).length > 0) ? loaded : nextFallback;
      }
      if (bootPromise !== currentPromise) return;
      activeLocale = nextLocale;
      fallback = nextFallback;
      catalog = nextCatalog;
      if (typeof document !== 'undefined' && document.documentElement) {
        document.documentElement.setAttribute('lang', activeLocale);
      }
      isReady = true;
      if (typeof document !== 'undefined') {
        if (document.readyState !== 'loading') applyStaticDOM(document);
        try { document.dispatchEvent(new CustomEvent('i18n:ready')); } catch (e) {}
      }
    } finally {
      if (bootPromise === currentPromise) {
        isReady = true;
        resolveReadyDeferred();
      }
    }
  })();
  bootPromise = currentPromise;
  return bootPromise;
}

export function ready() {
  if (bootPromise) return bootPromise;
  if (isReady) return Promise.resolve();
  return ensureReadyDeferred();
}

export function isI18nReady() {
  return isReady;
}

export function setCatalogsForTest({ locale = FALLBACK_LOCALE, active = {}, en = {} } = {}) {
  activeLocale = locale;
  fallback = en;
  catalog = active && Object.keys(active).length > 0 ? active : en;
  isReady = true;
  bootPromise = Promise.resolve();
  resolveReadyDeferred();
}

export function resetI18nForTest() {
  catalog = {};
  fallback = {};
  activeLocale = FALLBACK_LOCALE;
  isReady = false;
  bootPromise = null;
  readyDeferred = null;
  readyResolve = null;
}
