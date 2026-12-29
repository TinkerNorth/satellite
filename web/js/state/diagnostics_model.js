// SPDX-License-Identifier: LGPL-3.0-or-later
// Pure diagnostics report formatting and mailto URL construction.

import { t } from '../client/i18n.js';

export const DIAGNOSTICS_SUPPORT = 'support@tinkernorth.com';

// docs/diagnostics-bundle.md "The report"; core/diagnostics_bundle.h holds the
// same list and the dashboard contract test holds the two together.
export const REPORT_CATEGORIES = ['notRecognised', 'noFeedback', 'connection', 'audio', 'other', 'question'];

export function diagnosticsStamp(d) {
  const p = (n) => String(n).padStart(2, '0');
  return d.getFullYear() + p(d.getMonth() + 1) + p(d.getDate()) + '-' +
         p(d.getHours()) + p(d.getMinutes()) + p(d.getSeconds());
}

export function diagnosticsFileName(bundle, now) {
  return 'dish-diagnostics-' + bundle.app.name + '-' + diagnosticsStamp(now) + '.json';
}

export function diagnosticsDbLine(db) {
  const source = t('settings.controller-db.source.' + db.source);
  const last = db.lastCheckAt
    ? db.lastCheckAt + ' · ' + t('settings.controller-db.result.' + db.lastCheckResult)
    : t('settings.controller-db.never');
  return t('mail.summary.db', [db.bundledVersion, db.activeVersion, source, last]);
}

export function diagnosticsSummary(bundle) {
  const lines = [
    t('mail.summary.app', [bundle.app.name, bundle.app.version, bundle.app.flavor]),
    t('mail.summary.device', [bundle.device.os, bundle.device.arch]),
    diagnosticsDbLine(bundle.controllerDb),
    t('mail.summary.hosts', [bundle.hosts.length]),
  ];
  bundle.controllers.forEach((c) => {
    lines.push(t('mail.summary.controller', [c.host, c.ctrlIdx, c.type, c.backend || '-']));
  });
  return lines;
}

export function reportCategoryLabel(category) {
  return t('report.category.' + category);
}

// The report rides third, after the envelope's own two fields, so a reader
// opening the file sees the person's words first.
export function withReport(bundle, report) {
  return Object.assign({ bundle: bundle.bundle, createdAt: bundle.createdAt, report }, bundle);
}

export function diagnosticsMailto(bundle, fileName) {
  const report = bundle.report;
  const subject = t('mail.support-subject',
                    [reportCategoryLabel(report.category), bundle.app.version, bundle.device.os]);
  const words = report.text ? [report.text, ''] : [];
  const body = words
    .concat([t('mail.attach-instruction', [fileName]), ''])
    .concat(diagnosticsSummary(bundle))
    .concat(['', t('mail.attachment')])
    .join('\n');
  return 'mailto:' + DIAGNOSTICS_SUPPORT + '?subject=' + encodeURIComponent(subject) +
         '&body=' + encodeURIComponent(body);
}
