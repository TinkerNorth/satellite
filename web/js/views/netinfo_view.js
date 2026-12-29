// SPDX-License-Identifier: LGPL-3.0-or-later
// Network and firewall information panel renderer.

import { apiGet } from '../client/http.js';
import { t } from '../client/i18n.js';
import { esc } from '../state/format.js';
import { firewallStatusView, netCategoryLabel } from '../state/settings_model.js';

export async function getNetInfo() {
  const res = await apiGet('/api/netinfo');
  return res.ok ? res.data : null;
}

export function netInfoRow(label, value) {
  return '<div class="stat"><span class="label">' + esc(label) +
         '</span><span class="value">' + esc(value) + '</span></div>';
}

export function netInfoStatusRow(label, value, toneClass) {
  const cls = toneClass ? ' ' + toneClass : '';
  return '<div class="stat"><span class="label">' + esc(label) +
         '</span><span class="value' + cls + '">' + esc(value) + '</span></div>';
}

export function renderNetInfoPanel(containerId, d) {
  const el = document.getElementById(containerId);
  if (!el || !d) return;
  const p = d.ports || {};
  const unknown = t('netinfo.unknown');
  const port = (v) => (v == null ? unknown : String(v));
  let html = '';
  html += netInfoRow(t('netinfo.ip'), d.lanIp || unknown);
  html += netInfoRow(t('netinfo.device'), d.device || unknown);
  html += netInfoRow(t('netinfo.category'), netCategoryLabel(d.category));
  if (d.firewall && d.firewall.supported) {
    const fwv = firewallStatusView(d.firewall.state);
    html += netInfoStatusRow(t('netinfo.firewall'), fwv.text, fwv.tone);
  }
  if (Array.isArray(d.interfaces)) {
    for (const f of d.interfaces) {
      const tag = f.physical ? '' : ' ' + t('netinfo.virtual');
      html += netInfoRow((f.name || unknown) + tag, f.ip || unknown);
    }
  }
  html += netInfoRow(t('netinfo.port.udp'), port(p.udp));
  html += netInfoRow(t('netinfo.port.screen'), port(p.screen));
  html += netInfoRow(t('netinfo.port.web'), port(p.web));
  html += netInfoRow(t('netinfo.port.client'), port(p.client));
  html += netInfoRow(t('netinfo.port.discovery'), port(p.discovery));
  html += netInfoRow(t('netinfo.port.mdns'), port(p.mdns));
  el.innerHTML = html;
}

export async function fetchNetInfo(containerId) {
  const d = await getNetInfo();
  if (d) renderNetInfoPanel(containerId, d);
}
