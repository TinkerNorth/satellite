// SPDX-License-Identifier: LGPL-3.0-or-later
// Pure formatting, HTML escaping, and allowlisted rich-text parsing helpers.

import { t, getLocale } from '../client/i18n.js';

const ESC_HTML_MAP = {
  '&': '&amp;',
  '<': '&lt;',
  '>': '&gt;',
  '"': '&quot;',
  "'": '&#39;',
};

export function esc(s) {
  if (s === null || s === undefined) return '';
  return String(s).replace(/[&<>"']/g, (ch) => ESC_HTML_MAP[ch]);
}

export function formatBytes(n) {
  if (typeof n !== 'number' || !Number.isFinite(n)) return '-';
  if (n < 1024) return n + ' B';
  if (n < 1024 * 1024) return (n / 1024).toFixed(1) + ' KB';
  if (n < 1024 * 1024 * 1024) return (n / (1024 * 1024)).toFixed(1) + ' MB';
  return (n / (1024 * 1024 * 1024)).toFixed(2) + ' GB';
}

export function formatRelativeEpoch(epoch, nowMs = Date.now()) {
  if (!epoch) return t('settings.updates.never');
  const ageSec = Math.max(0, Math.floor(nowMs / 1000 - epoch));
  if (ageSec < 60) return t('updates.time.just-now');
  if (ageSec < 3600) return t('updates.time.minutes-ago', [Math.floor(ageSec / 60)]);
  if (ageSec < 86400) return t('updates.time.hours-ago', [Math.floor(ageSec / 3600)]);
  return t('updates.time.days-ago', [Math.floor(ageSec / 86400)]);
}

export function agoText(atMs, nowMs = Date.now()) {
  const s = Math.max(0, Math.round((nowMs - atMs) / 1000));
  if (s < 60) return t('controllers.ago.seconds', [s]);
  const m = Math.round(s / 60);
  if (m < 60) return t('controllers.ago.minutes', [m]);
  return t('controllers.ago.hours', [Math.round(m / 60)]);
}

export function screenNumber(value, digits) {
  return value.toLocaleString(getLocale(), {
    minimumFractionDigits: digits,
    maximumFractionDigits: digits,
  });
}

export function screenSize(size) {
  return size.width + ' × ' + size.height;
}

const SAFE_RICH_URL_PREFIX = 'https://github.com/TinkerNorth/';

// Allowlisted token parser for Support page strings: accepts ONLY <strong>
// and https://github.com/TinkerNorth/* <a> links; everything else stays text.
export function parseSafeRichText(raw) {
  const input = String(raw || '');
  const tokens = [];
  const pattern = /<strong>([^<]*)<\/strong>|<a\s+href="(https:\/\/github\.com\/TinkerNorth\/[A-Za-z0-9._/-]+)"(?:\s+(?:rel="noopener noreferrer"|target="_blank"))*\s*>([^<]*)<\/a>/g;
  let last = 0;
  let m;
  while ((m = pattern.exec(input)) !== null) {
    if (m.index > last) tokens.push({ type: 'text', text: input.slice(last, m.index) });
    if (m[1] !== undefined) {
      tokens.push({ type: 'strong', text: m[1] });
    } else if (m[2] && m[2].startsWith(SAFE_RICH_URL_PREFIX)) {
      tokens.push({ type: 'link', href: m[2], text: m[3] || '' });
    }
    last = pattern.lastIndex;
  }
  if (last < input.length) tokens.push({ type: 'text', text: input.slice(last) });
  return tokens;
}
