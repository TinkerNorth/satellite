// SPDX-License-Identifier: LGPL-3.0-or-later
// What has become of Satellite's own files, above every view. Each stays until the file can be had
// again, or until it is dismissed where it has happened and nothing will change it.

import { t } from '../client/i18n.js';

const dismissed = new Set();
let shown = '';

const keyOf = (notice) => notice.trouble + ' ' + notice.path;

function span(className, text) {
  const el = document.createElement('span');
  el.className = className;
  el.textContent = text;
  return el;
}

function bannerFor({ notice, text }, files) {
  const banner = document.createElement('div');
  banner.className = 'dash-notice show' + (notice.lasts ? '' : ' dash-notice-warn');
  banner.setAttribute('role', notice.lasts ? 'alert' : 'status');
  banner.appendChild(span('dash-notice-text', text));
  if (!notice.lasts) {
    const close = document.createElement('button');
    close.className = 'dash-notice-close';
    close.type = 'button';
    close.textContent = '\u00d7';
    close.setAttribute('aria-label', t('connections.notice.dismiss'));
    close.addEventListener('click', () => {
      dismissed.add(keyOf(notice));
      renderFileNotices(files);
    });
    banner.appendChild(close);
  }
  banner.appendChild(span('dash-notice-path', notice.path));
  return banner;
}

export function renderFileNotices(files) {
  const host = document.getElementById('file-notices');
  if (!host || !Array.isArray(files)) return;
  const due = files
    .filter((notice) => !dismissed.has(keyOf(notice)))
    .map((notice) => ({ notice, text: t('files.' + notice.trouble) }));
  // The status comes every second, and a banner that is made again is read out again.
  const next = JSON.stringify(due);
  if (next === shown) return;
  shown = next;
  host.replaceChildren(...due.map((one) => bannerFor(one, files)));
}

export function resetFileNoticesForTest() {
  dismissed.clear();
  shown = '';
}
