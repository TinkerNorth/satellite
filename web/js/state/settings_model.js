// SPDX-License-Identifier: LGPL-3.0-or-later
// Pure settings defaults, port validation, status hydration, and network labels.

import { t } from '../client/i18n.js';

export const MIN_PORT = 1024;
export const MAX_PORT = 65535;

export const SETTINGS_AUDIO_KEYS = [
  'controllerAudioMic', 'controllerAudioSpeaker', 'controllerAudioHaptics',
  'controllerAudioKeepDefaultDevice',
];

// Consent switches: absent key reads as OFF so an older server is never shown
// as opted in.
export const SETTINGS_OPTIN_KEYS = [
  'crashReporting', 'allowScreen', 'allowClipboardSync', 'allowRemoteSleep', 'gamestreamHost',
];

export const SETTINGS_PORTS = {
  udpPort: 'settings.udp-port.error',
  screenPort: 'settings.screen-port.error',
};

export function createDefaultSettingsConfig() {
  return {
    udpPort: 9876, screenPort: 9880, allowScreen: false, autoStart: false, allowMouseControl: false,
    allowKeyboardControl: false, allowClipboardSync: false, allowRemoteSleep: false,
    discoverLocalGames: true, sessionMode: 'auto', onGameExit: 'desktop',
    gamestreamHost: false, gamestreamHttpPort: 47989, gamestreamAllowDoubleRefresh: true,
    discoveryBroadcast: true, allowReversePairingWhenWindowClosed: true,
    screenDisplayStrategy: 'auto', screenMatchClientMode: true, screenRefreshMultiplier: '2x',
    screenBlankPhysicalMonitors: false, screenHdrMode: 'auto', screenPhysicalDisplayId: '',
    screenSoundStrategy: 'auto',
    controllerAudio: true, controllerAudioMic: true, controllerAudioSpeaker: true,
    controllerAudioHaptics: true, controllerAudioKeepDefaultDevice: true,
    crashReporting: false,
  };
}

export function parseValidPort(raw) {
  const port = Number(raw);
  return Number.isInteger(port) && port >= MIN_PORT && port <= MAX_PORT ? port : null;
}

export function isPortValueDirty(raw, savedPort) {
  return String(raw).trim() !== String(savedPort);
}

export function portRefusalMessage(key, reason, asked, kept) {
  return reason === 'outOfRange'
    ? t(SETTINGS_PORTS[key])
    : t('settings.port.refused.' + reason, [asked, kept]);
}

export function applyStatusToSettingsConfig(cfg, d) {
  const next = Object.assign({}, cfg);
  if (!d || typeof d !== 'object') return next;
  Object.keys(SETTINGS_PORTS).forEach((key) => {
    if (typeof d[key] === 'number') next[key] = d[key];
  });
  next.autoStart = d.autoStart;
  const allowKm = d.allowMouseControl === true || d.allowKeyboardControl === true;
  next.allowMouseControl = allowKm;
  next.allowKeyboardControl = allowKm;
  if (typeof d.screenDisplayStrategy === 'string') next.screenDisplayStrategy = d.screenDisplayStrategy;
  if (typeof d.screenMatchClientMode === 'boolean') next.screenMatchClientMode = d.screenMatchClientMode;
  if (typeof d.screenRefreshMultiplier === 'string') next.screenRefreshMultiplier = d.screenRefreshMultiplier;
  if (typeof d.screenBlankPhysicalMonitors === 'boolean') {
    next.screenBlankPhysicalMonitors = d.screenBlankPhysicalMonitors;
  }
  if (typeof d.screenHdrMode === 'string') next.screenHdrMode = d.screenHdrMode;
  if (typeof d.screenPhysicalDisplayId === 'string') next.screenPhysicalDisplayId = d.screenPhysicalDisplayId;
  if (typeof d.screenSoundStrategy === 'string') next.screenSoundStrategy = d.screenSoundStrategy;
  if (typeof d.sessionMode === 'string') next.sessionMode = d.sessionMode;
  if (typeof d.onGameExit === 'string') next.onGameExit = d.onGameExit;
  next.discoverLocalGames = d.discoverLocalGames !== false;
  next.gamestreamAllowDoubleRefresh = d.gamestreamAllowDoubleRefresh !== false;
  next.discoveryBroadcast = d.discoveryBroadcastEnabled !== false;
  next.allowReversePairingWhenWindowClosed = d.allowReversePairingWhenWindowClosed !== false;
  next.controllerAudio = d.controllerAudio !== false;
  SETTINGS_AUDIO_KEYS.forEach((k) => { next[k] = d[k] !== false; });
  SETTINGS_OPTIN_KEYS.forEach((k) => { next[k] = d[k] === true; });
  return next;
}

export function controllerDbLastText(s) {
  if (s.checking) return t('settings.controller-db.checking');
  if (!s.lastCheckAt) return t('settings.controller-db.never');
  const when = new Date(s.lastCheckAt).toLocaleString();
  return when + ' · ' + t('settings.controller-db.result.' + s.lastCheckResult);
}

export function isControllerDbCheckDisabled(s) {
  return s.enabled !== true || s.checking === true;
}

export function firewallStatusView(state) {
  if (state === 'configured') return { text: t('netinfo.fw.ok'), tone: 'tone-success' };
  if (state === 'wrong-profile') return { text: t('netinfo.fw.blocked'), tone: 'tone-warning' };
  if (state === 'missing') return { text: t('netinfo.fw.missing'), tone: 'tone-warning' };
  return { text: t('netinfo.unknown'), tone: '' };
}

export function netCategoryLabel(cat) {
  if (cat === 'private') return t('netinfo.cat.private');
  if (cat === 'domain') return t('netinfo.cat.domain');
  if (cat === 'public') return t('netinfo.cat.public');
  return t('netinfo.unknown');
}
