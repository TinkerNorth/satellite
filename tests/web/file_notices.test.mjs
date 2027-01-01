// SPDX-License-Identifier: LGPL-3.0-or-later
// js/views/file_notices_view.js: what the page says of Satellite's own files.

import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';

import { openAppPage, readWeb, webDir } from '../web_dom_fixture.mjs';
import { emitSseEvent } from '../../web/js/client/sse.js';

const PATH = 'C:\\Users\\me\\AppData\\Roaming\\satellite\\config.json';
const UNREAD = { trouble: 'settings-unread', lasts: true, path: PATH };
const FROM_COPY = { trouble: 'settings-from-copy', lasts: false, path: `${PATH}.damaged-1` };

const hear = (files) => emitSseEvent('status', { listening: true, files });
const banners = (app) => app.el('file-notices').children;
const wordsOf = (locale) => JSON.parse(readWeb(`lang/${locale}.json`));
const closeOf = (banner) => banner.children.find((el) => el.tagName === 'BUTTON');

test('nothing is said where nothing has happened, and by a Satellite that says nothing of it', async () => {
  const app = await openAppPage();
  hear([]);
  assert.equal(banners(app).length, 0);
  hear([UNREAD]);
  hear(undefined);
  assert.equal(banners(app).length, 1, 'what was said stays');
});

test('a file that cannot be read is said on every view, with its path, until it can be', async () => {
  const app = await openAppPage();
  hear([UNREAD]);
  const [banner] = banners(app);
  assert.ok(banner.textContent.includes(wordsOf('en')['files.settings-unread']));
  assert.ok(banner.textContent.includes(PATH));
  assert.equal(banner.getAttribute('role'), 'alert');
  assert.equal(closeOf(banner), undefined, 'nobody can put it away while it lasts');
  assert.equal(app.el('file-notices').parentNode, app.el('app-shell-main'));

  hear([UNREAD]);
  assert.equal(banners(app)[0], banner, 'the same banner, or it is read out every second');
  hear([]);
  assert.equal(banners(app).length, 0);
});

test('what has happened can be dismissed, and something new is said all the same', async () => {
  const app = await openAppPage();
  hear([FROM_COPY, UNREAD]);
  const [happened] = banners(app);
  assert.equal(happened.getAttribute('role'), 'status');
  assert.ok(happened.classList.contains('dash-notice-warn'));
  await closeOf(happened).fire('click');
  assert.equal(banners(app).length, 1);
  hear([FROM_COPY, UNREAD]);
  assert.equal(banners(app).length, 1, 'dismissed is dismissed');
  hear([{ ...FROM_COPY, path: `${PATH}.damaged-2` }]);
  assert.equal(banners(app).length, 1);
  assert.ok(banners(app)[0].textContent.includes('.damaged-2'));
});

test('every language of the page has words for every trouble', async () => {
  const troubles = Object.keys(wordsOf('en')).filter((key) => key.startsWith('files.'));
  assert.equal(troubles.length, 9);
  for (const file of fs.readdirSync(`${webDir}/lang`)) {
    const locale = file.replace('.json', '');
    const words = wordsOf(locale);
    const app = await openAppPage({ language: locale });
    for (const key of troubles) {
      hear([{ trouble: key.slice('files.'.length), lasts: true, path: PATH }]);
      assert.ok(words[key], `${locale} has no ${key}`);
      assert.ok(banners(app)[0].textContent.includes(words[key]), `${locale}: ${key}`);
    }
  }
});
