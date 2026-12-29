// SPDX-License-Identifier: LGPL-3.0-or-later
// Mechanical Round-4 web architecture, CSP, ES-module DAG, and payload guardrails.
import test from 'node:test';
import assert from 'node:assert/strict';
import fs from 'node:fs';
import path from 'node:path';
import zlib from 'node:zlib';
import { fileURLToPath } from 'node:url';

import { openAppPage } from '../web_dom_fixture.mjs';

const __dirname = path.dirname(fileURLToPath(import.meta.url));
const repoRoot = path.resolve(__dirname, '..', '..');
const webDir = path.join(repoRoot, 'web');

function walkJs(dir) {
  const out = [];
  for (const entry of fs.readdirSync(dir, { withFileTypes: true })) {
    const full = path.join(dir, entry.name);
    if (entry.isDirectory()) out.push(...walkJs(full));
    else if (entry.name.endsWith('.js')) out.push(full);
  }
  return out;
}

test('ERR-R4-W03: web/api/ does not exist and dead images are absent', () => {
  assert.equal(fs.existsSync(path.join(webDir, 'api')), false,
    'web/api/ must never exist (collides with /api/* under httplib)');
  for (const dead of ['img/ctrl-playstation.svg', 'img/ctrl-xbox.svg', 'img/dish-icon.png']) {
    assert.equal(fs.existsSync(path.join(webDir, dead)), false, `dead image ${dead} must be deleted`);
  }
  assert.equal(fs.existsSync(path.join(webDir, 'img/satellite-icon.png')), true,
    'satellite-icon.png must be kept for AppImage / AppStream');
});

test('Law A5 & A6: zero inline styles, zero globals, zero raw fetch leaks, <= 650 LOC, acyclic DAG', () => {
  const html = fs.readFileSync(path.join(webDir, 'index.html'), 'utf8');
  assert.equal(html.includes('style='), false, 'web/index.html must contain zero inline style=');
  assert.equal(html.includes('data-i18n-html'), false, 'web/index.html must contain zero data-i18n-html');
  assert.ok(html.includes('<script src="theme-init.js"></script>'), 'theme-init.js stays synchronous in head');
  assert.ok(html.includes('<script type="module" src="app.js"></script>'), 'app.js loads as ES module');

  const css = fs.readFileSync(path.join(webDir, 'style.css'), 'utf8');
  assert.match(css, /\[hidden\]\s*\{\s*display:\s*none\s*!important;\s*\}/);

  const donateSrc = fs.readFileSync(path.join(webDir, 'js', 'views', 'donate_view.js'), 'utf8');
  assert.equal(donateSrc.includes('innerHTML'), false, 'donate_view.js must never use innerHTML');

  const jsFiles = walkJs(webDir);
  assert.ok(jsFiles.length >= 25);

  const graph = new Map();
  for (const file of jsFiles) {
    const rel = path.relative(webDir, file).replace(/\\/g, '/');
    const src = fs.readFileSync(file, 'utf8');
    const loc = src.split(/\r?\n/).filter((l) => l.trim() && !l.trim().startsWith('//')).length;
    assert.ok(loc <= 650, `${rel} exceeds 650 LOC (${loc})`);
    assert.equal(src.includes('style='), false, `${rel} must not emit inline style=`);
    assert.equal(src.includes('.style.display'), false, `${rel} must use .hidden instead of .style.display`);
    assert.equal(src.includes('\u2014'), false, `${rel} must not contain em dashes`);
    if (rel !== 'theme-init.js') {
      assert.equal(/\bwindow\.[A-Za-z0-9_$]+\s*=/.test(src), false, `${rel} must not pollute window.*`);
    }
    if (rel !== 'js/client/http.js' && rel !== 'js/client/i18n.js') {
      assert.equal(/\bfetch\s*\(/.test(src), false, `${rel} must route HTTP through js/client/http.js`);
    }

    const deps = [];
    for (const m of src.matchAll(/^\s*import\s+[\s\S]*?\s+from\s+['"]([^'"]+)['"]/gm)) {
      const target = path.resolve(path.dirname(file), m[1]);
      assert.ok(fs.existsSync(target), `${rel} imports missing target ${m[1]}`);
      deps.push(target);
    }
    graph.set(path.resolve(file), deps);
  }

  // DFS cycle check across the entire ES module graph
  const state = new Map();
  function dfs(node, stack) {
    state.set(node, 1);
    for (const dep of graph.get(node) || []) {
      assert.notEqual(state.get(dep), 1, `circular ES module import detected: ${[...stack, dep].join(' -> ')}`);
      if (!state.get(dep)) dfs(dep, [...stack, dep]);
    }
    state.set(node, 2);
  }
  for (const node of graph.keys()) {
    if (!state.get(node)) dfs(node, [node]);
  }
});

test('core UI gzipped payload stays <= 120 KB and routes_admin.cpp enforces strict CSP + JS MIME', () => {
  const coreFiles = [
    path.join(webDir, 'index.html'),
    path.join(webDir, 'dish-tokens.css'),
    path.join(webDir, 'style.css'),
    ...walkJs(webDir),
  ];
  let totalGz = 0;
  for (const file of coreFiles) {
    totalGz += zlib.gzipSync(fs.readFileSync(file), { level: 9 }).length;
  }
  assert.ok(totalGz <= 122880, `core UI payload ${totalGz} B gz exceeds 122880 B (120 KB)`);

  const routesAdmin = fs.readFileSync(path.join(repoRoot, 'src', 'net', 'routes_admin.cpp'), 'utf8');
  assert.ok(routesAdmin.includes("style-src 'self';"), 'ADMIN_CSP must enforce style-src self without unsafe-inline');
  assert.equal(routesAdmin.includes('unsafe-inline'), false, 'ADMIN_CSP must not include unsafe-inline');
  assert.ok(
    routesAdmin.includes('set_file_extension_and_mimetype_mapping("js", "application/javascript; charset=utf-8")'),
    'routes_admin.cpp must explicitly map .js MIME type for ES modules under nosniff',
  );
});

test('P0 selector-injection fix: roster Map lookup safely handles quotes and brackets in streamId', async () => {
  const trickyId = 's"1]x';
  const page = await openAppPage({ at: '/dashboard' });
  page.hear({
    allowScreen: true, supported: true, soundSupported: true, reason: '', soundReason: '',
    soundOutput: 'Speakers', portInSettings: 9880, encoder: 'NVENC',
    source: { width: 1920, height: 1080, refreshHz: 60 },
    apps: [{ id: 'desktop', kind: 'desktop', name: 'Desktop', running: true }],
    lookedFor: [],
    app: { id: 'desktop', state: 'running' },
    video: { on: 'none' },
    audio: { on: 'none' },
    viewers: [],
    cast: null,
    multiStream: {
      panicMutedGuests: false,
      displays: [{ id: 'primary', label: 'Primary', width: 1920, height: 1080, refreshHz: 60, attachCount: 1 }],
      streams: [{
        streamId: trickyId,
        deviceName: 'Guest Pad',
        ownerRole: 'guest',
        transport: 'native_udp',
        displaySourceId: 'primary',
        audioRoute: 'with_stream',
        inputPolicy: 'view_only',
        video: { width: 1280, height: 720, fps: 60 },
      }],
    },
  });
  const roster = page.el('screen-roster');
  const detailEl = roster.querySelector('[data-roster-detail]');
  assert.ok(detailEl);
  assert.match(detailEl.textContent, /1280 × 720 · 60 fps/);
});
