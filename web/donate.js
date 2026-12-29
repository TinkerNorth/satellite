const SAFE_RICH_URL_PREFIX = 'https://github.com/TinkerNorth/';

function parseSafeRichText(raw) {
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

function renderSafeRichText(el, raw) {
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

function initDonate() {
  if (typeof window.t !== 'function') return;
  const nodes = document.querySelectorAll('#view-donate [data-i18n-rich]');
  nodes.forEach(el => {
    const key = el.getAttribute('data-i18n-rich');
    if (key) renderSafeRichText(el, window.t(key));
  });
}

if (typeof registerView === 'function') {
  registerView('view-donate', { enter: initDonate });
}
