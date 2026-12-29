// SPDX-License-Identifier: LGPL-3.0-or-later
// Support Dish view with safe DOM construction (zero innerHTML from locale JSON).

import { t } from '../client/i18n.js';
import { parseSafeRichText } from '../state/format.js';
import { registerView } from './router.js';

export function renderSafeRichText(el, raw) {
  const frag = document.createDocumentFragment();
  for (const tok of parseSafeRichText(raw)) {
    if (tok.type === 'strong') {
      const strong = document.createElement('strong');
      strong.textContent = tok.text;
      frag.appendChild(strong);
    } else if (tok.type === 'link') {
      const a = document.createElement('a');
      a.href = tok.href;
      a.rel = 'noopener noreferrer';
      a.target = '_blank';
      a.textContent = tok.text;
      frag.appendChild(a);
    } else {
      frag.appendChild(document.createTextNode(tok.text));
    }
  }
  el.textContent = '';
  el.appendChild(frag);
}

export function initDonate() {
  const nodes = document.querySelectorAll('#view-donate [data-i18n-rich]');
  nodes.forEach((el) => {
    const key = el.getAttribute('data-i18n-rich');
    if (key) renderSafeRichText(el, t(key));
  });
}

export function registerDonateView() {
  registerView('view-donate', { enter: initDonate });
}
