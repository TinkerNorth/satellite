// SPDX-License-Identifier: LGPL-3.0-or-later
import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import { fileURLToPath } from 'node:url';

import { setCatalogsForTest } from '../../web/js/client/i18n.js';
import {
  esc,
  formatBytes,
  formatRelativeEpoch,
  agoText,
  screenNumber,
  screenSize,
  parseSafeRichText,
} from '../../web/js/state/format.js';
import { buildQrSvg, encodeQrMatrix, QR_MAX_BYTES } from '../../web/js/state/qr.js';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const enCatalog = JSON.parse(
  fs.readFileSync(path.resolve(__dirname, '..', '..', 'web', 'lang', 'en.json'), 'utf8'),
);

test('esc escapes all HTML special characters without DOM', () => {
  assert.equal(esc(`<div title="x" data-a='y'>&</div>`),
    '&lt;div title=&quot;x&quot; data-a=&#39;y&#39;&gt;&amp;&lt;/div&gt;');
  assert.equal(esc(null), '');
  assert.equal(esc(undefined), '');
  assert.equal(esc(0), '0');
});

test('formatBytes formats B, KB, MB, GB and rejects non-numbers', () => {
  assert.equal(formatBytes(null), '-');
  assert.equal(formatBytes(0), '0 B');
  assert.equal(formatBytes(512), '512 B');
  assert.equal(formatBytes(2048), '2.0 KB');
  assert.equal(formatBytes(5 * 1024 * 1024), '5.0 MB');
  assert.equal(formatBytes(2 * 1024 * 1024 * 1024), '2.00 GB');
});

test('formatRelativeEpoch and agoText use localized strings', () => {
  setCatalogsForTest({ locale: 'en', en: enCatalog });
  const now = 1_700_000_000_000;
  assert.equal(formatRelativeEpoch(0, now), 'never');
  assert.equal(formatRelativeEpoch(now / 1000 - 30, now), 'just now');
  assert.match(formatRelativeEpoch(now / 1000 - 180, now), /3/);
  assert.match(formatRelativeEpoch(now / 1000 - 7200, now), /2/);
  assert.match(formatRelativeEpoch(now / 1000 - 172800, now), /2/);

  assert.match(agoText(now - 12_000, now), /12/);
  assert.match(agoText(now - 300_000, now), /5/);
  assert.match(agoText(now - 7_200_000, now), /2/);
  assert.equal(screenSize({ width: 1920, height: 1080 }), '1920 × 1080');
  assert.equal(screenNumber(12.34, 1), '12.3');
});

test('parseSafeRichText parses allowlisted strong/TinkerNorth links and neutralizes XSS', () => {
  const tokens = parseSafeRichText(enCatalog['donate.other.star']);
  assert.equal(tokens.filter((tok) => tok.type === 'strong').length, 1);
  const links = tokens.filter((tok) => tok.type === 'link');
  assert.equal(links.length, 7);
  for (const link of links) {
    assert.ok(link.href.startsWith('https://github.com/TinkerNorth/'));
  }

  const malicious = parseSafeRichText(
    '<script>alert(1)</script><img src=x onerror=alert(2)>' +
    '<a href="javascript:alert(3)">bad</a>' +
    '<a href="https://evil.example/phish">phish</a>' +
    '<a href="https://github.com/TinkerNorth/../evil">traversal</a>' +
    '<strong>safe &amp; sound</strong>',
  );
  assert.equal(malicious.filter((tok) => tok.type === 'link').length, 0);
  assert.deepEqual(
    malicious.filter((tok) => tok.type === 'strong'),
    [{ type: 'strong', text: 'safe & sound' }],
  );
  assert.ok(malicious.some((tok) => tok.type === 'text' && tok.text.includes('<script>')));
});

test('encodeQrMatrix selects lowest-penalty mask among 8 masks and guards >271B overflow', () => {
  assert.equal(QR_MAX_BYTES, 271);
  assert.throws(() => encodeQrMatrix('x'.repeat(QR_MAX_BYTES + 1)), RangeError);
  const picked = encodeQrMatrix('dish://pair?host=192.168.1.10&port=9443&pin=4821');
  assert.ok(picked.mask >= 0 && picked.mask <= 7);
  assert.ok(picked.penalty <= picked.mask0Penalty);
  let sawNonZeroMask = false;
  for (const sample of ['dish://pair?pin=1234', '0'.repeat(40), 'UUUUUUUUUUUUUUUU', 'A'.repeat(120)]) {
    const res = encodeQrMatrix(sample);
    assert.ok(res.penalty <= res.mask0Penalty);
    if (res.mask !== 0 && res.penalty < res.mask0Penalty) sawNonZeroMask = true;
  }
  assert.equal(sawNonZeroMask, true, '8-mask selection must choose a non-0 mask when mask 0 scores worse');
});

test('buildQrSvg produces valid tokenized ISO 18004 SVG across payload lengths', () => {
  assert.equal(buildQrSvg(''), '');
  assert.equal(buildQrSvg(null), '');
  assert.equal(buildQrSvg('x'.repeat(400)), '');

  const shortSvg = buildQrSvg('dish://pair?pin=1234', 'Pairing QR');
  assert.match(shortSvg, /^<svg class="pin-qr-svg" role="img" aria-label="Pairing QR" viewBox="0 0 33 33"/);
  assert.ok(shortSvg.includes('fill="var(--dish-qr-quiet-zone)"'));
  assert.ok(shortSvg.includes('fill="var(--dish-qr-module)"'));
  assert.ok(!/#[0-9a-f]{3,6}/i.test(shortSvg), 'QR SVG must not emit raw hex colors');

  // Version 7+ exercises version information bits (>= 154 bytes).
  const longUri = 'dish://pair?host=192.168.1.10&port=9443&fp=' + 'ab'.repeat(32) +
    '&secret=' + 'cd'.repeat(24) + '&id=machine-id-0123456789abcdef';
  const longSvg = buildQrSvg(longUri, 'Long QR');
  assert.match(longSvg, /^<svg class="pin-qr-svg"/);
  assert.ok(longSvg.includes('<path d="M'));
  assert.equal(buildQrSvg(longUri, 'Long QR'), longSvg, 'QR SVG output must be deterministic');
});
