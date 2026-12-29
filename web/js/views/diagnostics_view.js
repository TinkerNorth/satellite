// SPDX-License-Identifier: LGPL-3.0-or-later
// Diagnostics bundle download and pre-filled support mailto link.

import { api } from '../client/http.js';
import { t } from '../client/i18n.js';
import {
  REPORT_CATEGORIES,
  diagnosticsFileName,
  withReport,
  diagnosticsMailto,
} from '../state/diagnostics_model.js';
import { showToast } from './dom.js';

let listenersWired = false;

export function readReport() {
  const select = document.getElementById('debug-report-category');
  const text = document.getElementById('debug-report-text');
  const picked = select ? select.value : 'other';
  const category = REPORT_CATEGORIES.includes(picked) ? picked : 'other';
  return { category, text: text ? text.value.trim() : '', controller: null };
}

function diagnosticsDownload(bundle, fileName) {
  const blob = new Blob([JSON.stringify(bundle, null, 2)], { type: 'application/json' });
  const url = URL.createObjectURL(blob);
  const a = document.createElement('a');
  a.href = url;
  a.download = fileName;
  document.body.appendChild(a);
  a.click();
  a.remove();
  setTimeout(() => URL.revokeObjectURL(url), 1000);
}

export async function diagnosticsSave() {
  const status = document.getElementById('debug-report-status');
  const mail = document.getElementById('debug-report-mail');
  const res = await api('/api/diagnostics');
  if (!res.ok) {
    if (status) status.textContent = t('debug.report.failed');
    return;
  }
  const bundle = withReport(res.data, readReport());
  const fileName = diagnosticsFileName(bundle, new Date());
  diagnosticsDownload(bundle, fileName);
  const href = diagnosticsMailto(bundle, fileName);
  if (mail) mail.href = href;
  const savedMsg = t('debug.report.saved', [fileName]);
  if (status) status.textContent = savedMsg;
  showToast(savedMsg, 'ok');
}

export function wireDiagnosticsListenersOnce() {
  if (listenersWired) return;
  listenersWired = true;
  const reportBtn = document.getElementById('debug-btnReport');
  if (reportBtn) reportBtn.addEventListener('click', diagnosticsSave);
}

export function resetDiagnosticsViewForTest() {
  listenersWired = false;
}
