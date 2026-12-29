// SPDX-License-Identifier: LGPL-3.0-or-later
// SMIL inline SVG loaders with zero inline style attributes (CSP style-src 'self').

import { t } from '../client/i18n.js';
import { esc } from '../state/format.js';

function loaderLabel(key, fallback) {
  const raw = t(key);
  const text = (raw && raw !== key) ? raw : fallback;
  return esc(text);
}

export function spinnerSVG(size) {
  const s = (typeof size === 'number') ? size : 16;
  const label = loaderLabel('loader.loading', 'Loading');
  return (
    '<svg class="ldr-spinner" viewBox="0 0 64 64" width="' + s + '" height="' + s + '" aria-label="' + label + '" role="img">' +
      '<circle cx="32" cy="32" r="22" fill="none" stroke="currentColor" stroke-width="6" opacity="0.25"/>' +
      '<g class="ldr-spinner-orbit">' +
        '<circle cx="32" cy="32" r="22" fill="none" stroke="currentColor" stroke-width="6" stroke-linecap="round" stroke-dasharray="50 88">' +
          '<animateTransform attributeName="transform" type="rotate" from="0 32 32" to="360 32 32" dur="1.2s" repeatCount="indefinite"/>' +
        '</circle>' +
      '</g>' +
    '</svg>'
  );
}

export function dotsSVG(size) {
  const s = (typeof size === 'number') ? size : 16;
  const label = loaderLabel('loader.working', 'Working');
  let dots = '';
  [16, 32, 48].forEach((cx, i) => {
    const begin = (i * 0.18) + 's';
    dots +=
      '<circle cx="' + cx + '" cy="32" r="5" fill="currentColor">' +
        '<animate attributeName="opacity" values="0.25;1;0.25" dur="1.2s" begin="' + begin + '" repeatCount="indefinite"/>' +
        '<animate attributeName="r"       values="4;6;4"       dur="1.2s" begin="' + begin + '" repeatCount="indefinite"/>' +
      '</circle>';
  });
  return (
    '<svg class="ldr-dots" viewBox="0 0 64 64" width="' + s + '" height="' + s + '" aria-label="' + label + '" role="img">' +
      dots +
    '</svg>'
  );
}

export function barSVG(width) {
  const w = (typeof width === 'number') ? width : 240;
  const h = w * (16 / 240);
  const label = loaderLabel('loader.loading', 'Loading');
  return (
    '<svg class="ldr-bar" viewBox="0 0 240 16" width="' + w + '" height="' + h + '" preserveAspectRatio="none" aria-label="' + label + '" role="img">' +
      '<rect x="0"   y="4" width="240" height="8" rx="4" fill="currentColor" opacity="0.22"/>' +
      '<rect x="-80" y="4" width="80"  height="8" rx="4" fill="currentColor">' +
        '<animate attributeName="x" values="-80;240" dur="1.4s" repeatCount="indefinite"/>' +
      '</rect>' +
    '</svg>'
  );
}

export function buttonLoaderHTML(size, label) {
  const text = label ? '<span>' + esc(label) + '</span>' : '';
  return '<span class="btn-with-loader">' + spinnerSVG(size) + text + '</span>';
}
