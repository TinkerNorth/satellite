// SPDX-License-Identifier: LGPL-3.0-or-later
// Pure Debug view metric table, rate calculations, and backend status labels.

import { t } from '../client/i18n.js';
import { formatBytes } from './format.js';
import { backendCopy } from './dashboard_model.js';

export function dashIfNull(v) {
  return (v === null || v === undefined) ? '-' : v;
}

export function count(v) {
  return (typeof v === 'number') ? v.toLocaleString() : '-';
}

export function countCls(v, cls) {
  if (typeof v !== 'number') return { text: '-', cls: '' };
  return { text: v.toLocaleString(), cls: v > 0 ? cls : 'debug-ok' };
}

export function usText(v) {
  return (typeof v === 'number') ? v.toLocaleString() + ' µs' : '-';
}

export function boolText(v) {
  if (typeof v !== 'boolean') return '-';
  return v ? t('debug.value.yes') : t('debug.value.no');
}

export function boolRow(v, goodWhenTrue) {
  if (typeof v !== 'boolean') return { text: '-', cls: '' };
  const good = goodWhenTrue ? v : !v;
  return { text: boolText(v), cls: good ? 'debug-ok' : 'debug-warn' };
}

export function loopCls(v) {
  if (typeof v !== 'number') return '';
  if (v > 1000) return 'debug-err';
  if (v > 500) return 'debug-warn';
  return 'debug-ok';
}

export function sub(d, group) {
  return (d && typeof d[group] === 'object' && d[group] !== null) ? d[group] : {};
}

export const DEBUG_GROUPS = [
  {
    title: 'debug.section.inbound',
    rows: [
      { id: 'rx-rate', k: 'debug.rx.rate', v: (d, r) => r.rxPps + ' pps' },
      { id: 'rx-total', k: 'debug.stats.packets-received', v: (d) => count(d.packets) },
      { id: 'rx-input', k: 'debug.rx.input', v: (d) => count(sub(d, 'rx').input) },
      { id: 'rx-heartbeat', k: 'debug.rx.heartbeat', v: (d) => count(sub(d, 'rx').heartbeat) },
      { id: 'rx-screen-heartbeat', k: 'debug.rx.screen-heartbeat',
        v: (d) => count(sub(d, 'rx').screenHeartbeat) },
      { id: 'rx-motion', k: 'debug.rx.motion', v: (d) => count(sub(d, 'rx').motion) },
      { id: 'rx-battery', k: 'debug.rx.battery', v: (d) => count(sub(d, 'rx').battery) },
      { id: 'rx-pointer', k: 'debug.rx.pointer', v: (d) => count(sub(d, 'rx').pointer) },
      { id: 'rx-mic', k: 'debug.rx.mic', v: (d) => count(sub(d, 'rx').micAudio) },
    ],
  },
  {
    title: 'debug.section.outbound',
    rows: [
      { id: 'tx-rate', k: 'debug.tx.rate', v: (d, r) => r.txPps + ' pps' },
      { id: 'tx-total', k: 'debug.tx.total', v: (d) => count(sub(d, 'tx').packets) },
      { id: 'tx-bytes', k: 'debug.tx.bytes', v: (d) => formatBytes(sub(d, 'tx').bytes) },
      { id: 'tx-ack', k: 'debug.tx.heartbeat-ack', v: (d) => count(sub(d, 'tx').heartbeatAck) },
      { id: 'tx-rumble', k: 'debug.tx.rumble', v: (d) => count(sub(d, 'tx').rumble) },
      { id: 'tx-lightbar', k: 'debug.tx.lightbar', v: (d) => count(sub(d, 'tx').lightbar) },
      { id: 'tx-trigger', k: 'debug.tx.trigger-effects',
        v: (d) => count(sub(d, 'tx').triggerEffects) },
      { id: 'tx-leds', k: 'debug.tx.player-leds', v: (d) => count(sub(d, 'tx').playerLeds) },
      { id: 'tx-speaker', k: 'debug.tx.speaker', v: (d) => count(sub(d, 'tx').speakerAudio) },
      { id: 'tx-haptic', k: 'debug.tx.haptic', v: (d) => count(sub(d, 'tx').hapticAudio) },
      { id: 'tx-micled', k: 'debug.tx.mic-led', v: (d) => count(sub(d, 'tx').micLed) },
      { id: 'tx-pointer-refused', k: 'debug.tx.pointer-refused',
        v: (d) => count(sub(d, 'tx').pointerRefused) },
      { id: 'tx-screen-state', k: 'debug.tx.screen-state',
        v: (d) => count(sub(d, 'tx').screenState) },
      { id: 'tx-close', k: 'debug.tx.session-close', v: (d) => count(sub(d, 'tx').sessionClose) },
    ],
  },
  {
    title: 'debug.section.latency',
    rows: [
      { id: 'last-loop', k: 'debug.stats.last-loop',
        v: (d) => ({ text: usText(d.lastLoopUs), cls: loopCls(d.lastLoopUs) }) },
      { id: 'peak-loop', k: 'debug.stats.max-loop',
        v: (d) => ({ text: usText(d.peakLoopUs), cls: loopCls(d.peakLoopUs) }) },
      { id: 'submit-ok', k: 'debug.stats.submitted-ok',
        v: (d) => ({ text: count(d.submitOk), cls: 'debug-ok' }) },
      { id: 'submit-fail', k: 'debug.stats.submit-errors',
        v: (d) => countCls(d.submitFail, 'debug-err') },
      { id: 'drop-rate', k: 'debug.stats.drop-rate', v: (d) => {
          const total = (d.submitOk || 0) + (d.submitFail || 0);
          const pct = total > 0 ? ((d.submitFail / total) * 100) : 0;
          return { text: pct.toFixed(2) + '%', cls: d.submitFail > 0 ? 'debug-err' : 'debug-ok' };
        } },
      { id: 'pointer-injected', k: 'debug.stats.pointer-injected',
        v: (d) => count(sub(d, 'pointer').injected) },
      { id: 'pointer-refused', k: 'debug.stats.pointer-refused',
        v: (d) => countCls(sub(d, 'pointer').refused, 'debug-err') },
    ],
  },
  {
    title: 'debug.section.audio',
    rows: [
      { id: 'au-mic-ok', k: 'debug.audio.mic-accepted',
        v: (d) => count(sub(d, 'audio').micAccepted) },
      { id: 'au-mic-dec', k: 'debug.audio.mic-decoded',
        v: (d) => count(sub(d, 'audio').micDecoded) },
      { id: 'au-mic-fec', k: 'debug.audio.mic-fec',
        v: (d) => countCls(sub(d, 'audio').micFecRecovered, 'debug-warn') },
      { id: 'au-mic-conceal', k: 'debug.audio.mic-concealed',
        v: (d) => countCls(sub(d, 'audio').micConcealed, 'debug-warn') },
      { id: 'au-mic-late', k: 'debug.audio.mic-late',
        v: (d) => countCls(sub(d, 'audio').micLate, 'debug-warn') },
      { id: 'au-mic-drop', k: 'debug.audio.mic-dropped',
        v: (d) => countCls(sub(d, 'audio').micDropped, 'debug-err') },
      { id: 'au-spk-sent', k: 'debug.audio.speaker-sent',
        v: (d) => count(sub(d, 'audio').speakerSent) },
      { id: 'au-spk-silence', k: 'debug.audio.speaker-silence',
        v: (d) => count(sub(d, 'audio').speakerSilenceSuppressed) },
      { id: 'au-spk-encfail', k: 'debug.audio.speaker-encode-fail',
        v: (d) => countCls(sub(d, 'audio').speakerEncodeFailed, 'debug-err') },
      { id: 'au-spk-lock', k: 'debug.audio.speaker-contended',
        v: (d) => countCls(sub(d, 'audio').speakerLockContended, 'debug-warn') },
      { id: 'au-hap-sent', k: 'debug.audio.haptic-sent',
        v: (d) => count(sub(d, 'audio').hapticSent) },
      { id: 'au-hap-reduced', k: 'debug.audio.haptic-reduced',
        v: (d) => count(sub(d, 'audio').hapticReducedToRumble) },
      { id: 'au-hap-silence', k: 'debug.audio.haptic-silence',
        v: (d) => count(sub(d, 'audio').hapticSilenceSuppressed) },
      { id: 'au-hap-encfail', k: 'debug.audio.haptic-encode-fail',
        v: (d) => countCls(sub(d, 'audio').hapticEncodeFailed, 'debug-err') },
      { id: 'au-hap-lock', k: 'debug.audio.haptic-contended',
        v: (d) => countCls(sub(d, 'audio').hapticLockContended, 'debug-warn') },
    ],
  },
  {
    title: 'debug.section.rejected',
    rows: [
      { id: 'rj-decrypt', k: 'debug.stats.decrypt-failures',
        v: (d) => countCls(d.decryptFail, 'debug-err') },
      { id: 'rj-replay', k: 'debug.stats.replay-drops',
        v: (d) => countCls(d.replayDrop, 'debug-warn') },
      { id: 'rj-malformed', k: 'debug.rx.malformed',
        v: (d) => countCls(sub(d, 'rx').malformed, 'debug-err') },
      { id: 'rj-unknown-type', k: 'debug.rx.unknown-type',
        v: (d) => countCls(sub(d, 'rx').unknownType, 'debug-warn') },
      { id: 'rj-runt', k: 'debug.rx.runt', v: (d) => countCls(sub(d, 'rx').runt, 'debug-warn') },
      { id: 'rj-token', k: 'debug.rx.unknown-token',
        v: (d) => countCls(sub(d, 'rx').unknownToken, 'debug-warn') },
      { id: 'rj-tx-route', k: 'debug.tx.unroutable',
        v: (d) => countCls(sub(d, 'tx').unroutable, 'debug-warn') },
      { id: 'rj-tx-encrypt', k: 'debug.tx.encrypt-failed',
        v: (d) => countCls(sub(d, 'tx').encryptFailed, 'debug-err') },
      { id: 'rj-tx-oversize', k: 'debug.tx.oversize',
        v: (d) => countCls(sub(d, 'tx').oversize, 'debug-err') },
      { id: 'rj-tx-send', k: 'debug.tx.send-failed',
        v: (d) => countCls(sub(d, 'tx').sendFailed, 'debug-err') },
      { id: 'rj-auth-pair', k: 'debug.auth.not-paired',
        v: (d) => countCls(sub(d, 'auth').notPaired, 'debug-warn') },
      { id: 'rj-auth-proof', k: 'debug.auth.bad-proof',
        v: (d) => countCls(sub(d, 'auth').badProof, 'debug-err') },
      { id: 'rj-reaped', k: 'debug.sessions-reaped',
        v: (d) => countCls(d.sessionsReaped, 'debug-warn') },
    ],
  },
  {
    title: 'debug.section.host',
    rows: [
      { id: 'h-sender', k: 'debug.stats.sender-ip',
        v: (d) => d.senderIP || t('debug.sender.none') },
      { id: 'h-udp', k: 'debug.stats.udp-port', v: (d) => dashIfNull(d.udpPort) },
      { id: 'h-http', k: 'debug.stats.http-port',
        v: (d, r) => dashIfNull(d.webPort || (r && r.locationPort) || null) },
      { id: 'h-client-api', k: 'debug.host.client-api',
        v: (d) => boolRow(d.clientApiListening, true) },
      { id: 'h-mdns', k: 'debug.host.mdns', v: (d) => boolRow(d.mdnsResponderActive, true) },
      { id: 'h-uiaccess', k: 'debug.host.ui-access', v: (d) => boolText(d.uiAccess) },
      { id: 'h-conns', k: 'debug.host.connections', v: (d) => count(d.connections) },
      { id: 'h-ctrls', k: 'debug.host.controllers', v: (d) => {
          if (typeof d.controllers !== 'number') return '-';
          return d.controllers + ' / ' + (d.maxControllers || 16);
        } },
    ],
  },
];

export function debugRates(prevSnap, prevTime, d, now, locationPort = null) {
  const r = { rxPps: 0, txPps: 0, submitPps: 0, eventPps: 0, locationPort };
  if (!prevSnap || !prevTime) return r;
  const dt = (now - prevTime) / 1000;
  if (dt <= 0) return r;
  const per = (a, b) => Math.max(0, Math.round(((a || 0) - (b || 0)) / dt));
  r.rxPps = per(d.packets, prevSnap.packets);
  r.submitPps = per(d.submitOk, prevSnap.submitOk);
  const tx = sub(d, 'tx');
  const ptx = sub(prevSnap, 'tx');
  r.txPps = per(tx.packets, ptx.packets);
  const events = (o) => (o.packets || 0) - (o.heartbeatAck || 0) - (o.sessionClose || 0);
  r.eventPps = per(events(tx), events(ptx));
  return r;
}

export function backendStateFor(d) {
  const be = d.backend;
  if (be && be.supported && !be.available) return 'error';
  if (d.backendAvailable) return 'active';
  return 'idle';
}

export function backendDisplayName(b) {
  const copy = backendCopy(b.id);
  if (copy && copy.title) return copy.title;
  return b.displayName || b.id || '-';
}

export function backendStatusChip(b) {
  const copy = backendCopy(b.id);
  if (b.available) {
    return { text: (copy && copy.statusUnknown) || t('debug.status.active'), cls: 'debug-ok' };
  }
  const err = copy && copy.errors && copy.errors[b.errorCode];
  return {
    text: err ? err.title : (b.errorCode || t('debug.status.unavailable')),
    cls: 'debug-err',
  };
}
