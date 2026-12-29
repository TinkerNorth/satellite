// SPDX-License-Identifier: LGPL-3.0-or-later
// Pure screen/sound capability merging, telemetry, places, and roster view-models.

import { t } from '../client/i18n.js';
import { screenNumber, screenSize } from './format.js';

export const SCREEN_STATES = {
  ready:       { mark: 'ring', tone: 'primary' },
  unsupported: { mark: 'ring', tone: 'muted' },
  unavailable: { mark: 'triangle', tone: 'warning' },
};

// These two are about the screen and the sound alike, in the same words.
export const SCREEN_LANE_REASONS = ['portInUse', 'notResponding'];

export const SCREEN_DISPLAY_STRATEGY_KEYS = {
  auto: 'settings.screen.display-strategy.auto',
  virtual_driver_encode: 'settings.screen.display-strategy.virtual-driver',
  virtual_capture: 'settings.screen.display-strategy.virtual-capture',
  physical_mirror: 'settings.screen.display-strategy.physical',
};

export const SCREEN_STRATEGY_REASON_KEYS = {
  vdisplayNotInstalled: 'settings.screen.display-strategy.reason.not-installed',
  vdisplayOsTooOld: 'settings.screen.display-strategy.reason.os-too-old',
  vdisplayDriverError: 'settings.screen.display-strategy.reason.driver-error',
  notOnThisSystem: 'settings.screen.display-strategy.reason.not-on-system',
  vdisplayUnsupportedOnOs: 'settings.screen.display-strategy.reason.not-on-system',
  noDisplay: 'settings.screen.reason.screen.noDisplay',
  noEncoder: 'settings.screen.reason.screen.noEncoder',
};

export const SCREEN_SOUND_STRATEGY_KEYS = {
  auto: 'settings.screen.sound-strategy.auto',
  virtual_sink: 'settings.screen.sound-strategy.virtual',
  loopback_shared: 'settings.screen.sound-strategy.shared',
};

export const SCREEN_VDRIVER_LABELS = {
  satellite: 'SatelliteVDisplay',
  sudovda: 'SudoVDA',
  mttvdd: 'MttVDD',
  kwin: 'KWin',
  mutter: 'Mutter',
  hyprland: 'Hyprland',
  sway: 'Sway',
  gamescope: 'gamescope',
  cgvirtualdisplay: 'CGVirtualDisplay',
};

export function mergeServerCapabilities(base, caps) {
  if (!caps || !caps.host) return base;
  const hs = caps.host.screen || {};
  const ha = caps.host.sound || {};
  const merged = Object.assign({}, base);
  if (typeof merged.displayStrategyConfigured !== 'string' && typeof hs.strategyConfigured === 'string') {
    merged.displayStrategyConfigured = hs.strategyConfigured;
  }
  if (typeof merged.displayStrategyActive !== 'string' && typeof hs.strategyActive === 'string') {
    merged.displayStrategyActive = hs.strategyActive;
  }
  if (!Array.isArray(merged.strategies) && Array.isArray(hs.strategies)) {
    merged.strategies = hs.strategies;
  }
  if (!merged.virtualDisplayDriver && hs.virtualDisplayDriver) {
    merged.virtualDisplayDriver = hs.virtualDisplayDriver;
  }
  if (typeof merged.matchClientMode !== 'boolean' && typeof hs.matchClientMode === 'boolean') {
    merged.matchClientMode = hs.matchClientMode;
  }
  if (typeof merged.refreshMultiplier !== 'string' && typeof hs.refreshMultiplier === 'string') {
    merged.refreshMultiplier = hs.refreshMultiplier;
  }
  if (typeof merged.blankPhysicalSupported !== 'boolean' && typeof hs.blankPhysicalSupported === 'boolean') {
    merged.blankPhysicalSupported = hs.blankPhysicalSupported;
  }
  if (typeof merged.blankPhysicalEnabled !== 'boolean' && typeof hs.blankPhysicalEnabled === 'boolean') {
    merged.blankPhysicalEnabled = hs.blankPhysicalEnabled;
  }
  if (typeof merged.hdrMode !== 'string' && typeof hs.hdrMode === 'string') {
    merged.hdrMode = hs.hdrMode;
  }
  if (typeof merged.hdr10Supported !== 'boolean' && typeof hs.hdr10Supported === 'boolean') {
    merged.hdr10Supported = hs.hdr10Supported;
  }
  if (!Array.isArray(merged.displays) && Array.isArray(hs.displays)) {
    merged.displays = hs.displays;
  }
  if (typeof merged.soundStrategyConfigured !== 'string' && typeof ha.strategyConfigured === 'string') {
    merged.soundStrategyConfigured = ha.strategyConfigured;
  }
  if (typeof merged.soundStrategyActive !== 'string' && typeof ha.strategyActive === 'string') {
    merged.soundStrategyActive = ha.strategyActive;
  }
  if (!Array.isArray(merged.soundStrategies) && Array.isArray(ha.strategies)) {
    merged.soundStrategies = ha.strategies;
  }
  if (typeof merged.soundPeriodMs !== 'number' && typeof ha.periodMs === 'number') {
    merged.soundPeriodMs = ha.periodMs;
  }
  return merged;
}

// What is on and where, one entry for each line that says it: the picture with the sound
// it carries, and a sound that plays somewhere else.
export function screenPlaces(s) {
  const places = [];
  if (!s) return places;
  const { video, audio } = s;
  if (video.on !== 'none') places.push({ what: 'screen', name: video.name, deviceId: video.deviceId });
  const together = audio.on === video.on && audio.deviceId === video.deviceId;
  if (audio.on !== 'none' && !together) {
    places.push({ what: 'sound', name: audio.name, deviceId: audio.deviceId });
  }
  return places;
}

// What ends with the session of a device: what it shows or plays, and what it sent to a TV.
export function screenEndsWith(s, deviceId) {
  return screenPlaces(s)
    .filter((place) => place.deviceId === deviceId)
    .map((place) => t('devices.disconnect.stops-' + place.what, [place.name]));
}

export function screenAppName(app) {
  return app.id === 'desktop' ? t('catalog.app.desktop.name') : app.name;
}

export function screenReasonText(s, line, code) {
  const key = SCREEN_LANE_REASONS.includes(code) ? code : line + '.' + code;
  return t('settings.screen.reason.' + key, [s ? s.portInSettings : 9880]);
}

export function screenHardware(s) {
  const display = s.source.width > 0 ? [screenSize(s.source), s.source.refreshHz + ' Hz'] : [];
  return [s.encoder].concat(display).filter(Boolean).join(' · ');
}

export function screenIsSoftwareEncoder(s) {
  return Boolean(s && (s.softwareEncoder === true || /\bsoftware\b/i.test(s.encoder || '')));
}

export function screenLines(s) {
  return [
    {
      line: 'screen',
      supported: s.supported,
      reason: s.reason,
      ready: screenHardware(s),
      canChooseScreen: s.canChooseScreen === true,
      software: screenIsSoftwareEncoder(s),
      fedoraStockMesa: s.fedoraStockMesa === true,
    },
    { line: 'sound', supported: s.soundSupported, reason: s.soundReason, ready: s.soundOutput },
  ];
}

// Not supported is about the PC as it is built. Not available can be put right.
export function screenLineState(entry) {
  if (!entry.reason) return 'ready';
  return entry.supported ? 'unavailable' : 'unsupported';
}

export function isVirtualDisplayStrategy(id) {
  return id === 'virtual_driver_encode' || id === 'virtual_capture';
}

export function screenDisplayStrategyLabel(id) {
  const key = SCREEN_DISPLAY_STRATEGY_KEYS[id];
  return key ? t(key) : '';
}

export function screenSoundStrategyLabel(id) {
  const key = SCREEN_SOUND_STRATEGY_KEYS[id];
  return key ? t(key) : '';
}

export function screenStrategyReasonText(code) {
  const key = SCREEN_STRATEGY_REASON_KEYS[code];
  return key ? t(key) : '';
}

export function screenDriverLabel(driver) {
  if (!driver || !driver.id || driver.id === 'none') return '';
  return SCREEN_VDRIVER_LABELS[driver.id] || driver.id;
}

// Those of the self-check steps that worked, in order.
export function screenCheckFigures(check) {
  const figures = [];
  if (check.source) {
    figures.push(t('settings.screen.figure.capture',
                   [check.source.width, check.source.height, check.source.refreshHz]));
  }
  if (typeof check.meanEncodeUs === 'number') {
    const encodeKey = screenIsSoftwareEncoder(check)
      ? 'settings.screen.figure.encode-software'
      : 'settings.screen.figure.encode';
    figures.push(t(encodeKey, [screenNumber(check.meanEncodeUs / 1000, 1)]));
  }
  if (check.sound) {
    figures.push(t('settings.screen.figure.sound', [screenNumber(check.sound.sampleRate / 1000, 0)]));
  }
  return figures;
}

function positiveNumber(v) {
  return (typeof v === 'number' && Number.isFinite(v) && v > 0) ? v : 0;
}

export function activeScreenViewer(s) {
  if (!s || !Array.isArray(s.viewers)) return null;
  return s.viewers.find((v) => v.video && s.video.on === 'device' && v.deviceId === s.video.deviceId) || null;
}

// Of the picture, and each left out until something measured it.
export function screenPictureFigures(s) {
  if (s.video.on === 'cast' && s.cast) {
    const f = s.cast.figures || {};
    const figures = [];
    if (typeof f.width === 'number' && typeof f.height === 'number' && f.width > 0 && f.height > 0) {
      figures.push(screenSize(f));
    } else if (s.cast.display && s.cast.display.width > 0 && s.cast.display.height > 0) {
      figures.push(screenSize(s.cast.display));
    }
    if (typeof f.sentFps === 'number') {
      figures.push(t('dashboard.screen.rate', [f.sentFps]));
    } else if (typeof f.framesPerSecond === 'number') {
      figures.push(t('dashboard.screen.rate', [Math.round(f.framesPerSecond)]));
    }
    const bps = typeof f.sentBitsPerSecond === 'number' ? f.sentBitsPerSecond : f.bitsPerSecond;
    if (typeof bps === 'number' && bps > 0) {
      const mbps = bps / 1000000;
      figures.push(t('dashboard.screen.bitrate', [screenNumber(mbps, mbps < 10 ? 1 : 0)]));
    }
    if (typeof f.lossPerMillion === 'number') {
      figures.push(t('dashboard.screen.loss', [screenNumber(f.lossPerMillion / 10000, 1)]));
    }
    return { text: figures.join(' · '), behind: f.behind === true };
  }
  const viewer = activeScreenViewer(s);
  if (!viewer) return { text: '', behind: false };
  const figures = [screenSize(viewer.video)];
  if (viewer.opened) {
    const mbps = viewer.sentBitsPerSecond / 1000000;
    figures.push(t('dashboard.screen.rate', [viewer.sentFps]));
    figures.push(t('dashboard.screen.bitrate', [screenNumber(mbps, mbps < 10 ? 1 : 0)]));
  }
  if (typeof viewer.lossPerMillion === 'number') {
    figures.push(t('dashboard.screen.loss', [screenNumber(viewer.lossPerMillion / 10000, 1)]));
  }
  return { text: figures.join(' · '), behind: viewer.behind === true };
}

// Active display strategy, HDR10 badge, encoder backend, and sound strategy for the live stream.
export function screenPipelineSummary(s) {
  const viewer = activeScreenViewer(s);
  const tel = viewer && viewer.telemetry ? viewer.telemetry : null;
  const strategy = (tel && tel.strategyActive) || (viewer && viewer.strategyActive) ||
    (s.video.on === 'cast' && s.cast ? s.displayStrategyActive : '');
  const hdr = (tel && tel.hdr) || (viewer && viewer.hdr) ||
    (viewer && viewer.video && viewer.video.hdr) || '';
  const soundStrategy = (tel && tel.soundStrategyActive) || (viewer && viewer.soundStrategyActive) ||
    (s.audio.on !== 'none' ? s.soundStrategyActive : '');
  if (!strategy && hdr !== 'hdr10' && !soundStrategy) return '';

  const parts = [];
  const stratLabel = screenDisplayStrategyLabel(strategy);
  if (stratLabel) parts.push(stratLabel);
  if (hdr === 'hdr10') parts.push(t('settings.screen.hdr.hdr10'));
  const virtHz = viewer && viewer.video ? positiveNumber(viewer.video.virtualRefreshHz) : 0;
  if (virtHz > 0) parts.push(virtHz + ' Hz');
  const encoder = (tel && tel.encoderName) || s.encoder || '';
  if (encoder) parts.push(encoder);
  if (s.audio.on !== 'none') {
    const soundLabel = screenSoundStrategyLabel(soundStrategy);
    if (soundLabel) parts.push(soundLabel);
  }
  return parts.join(' · ');
}

// Live per-stage latency readout using canonical stream.telemetry fields; unmeasured stages
// (zero or absent) are omitted rather than drawn as 0.
export function screenTelemetrySummary(s) {
  let captureUs = 0;
  let encodeUs = 0;
  let hostQueueUs = 0;
  let networkRttUs = 0;
  let clientDecodeUs = 0;
  let clientPipelineUs = 0;

  if (s.video.on === 'cast' && s.cast && s.cast.figures) {
    const f = s.cast.figures;
    captureUs = positiveNumber(f.captureUs);
    encodeUs = positiveNumber(f.encodeUs);
    hostQueueUs = positiveNumber(f.hostQueueUs);
    networkRttUs = positiveNumber(f.roundTripUs) ||
      (positiveNumber(f.roundTripMs) ? Math.round(f.roundTripMs * 1000) : 0);
    clientDecodeUs = positiveNumber(f.clientDecodeUs) ||
      (positiveNumber(f.decodeMs) ? Math.round(f.decodeMs * 1000) : 0);
    clientPipelineUs = positiveNumber(f.clientPipelineUs);
  } else {
    const viewer = activeScreenViewer(s);
    if (!viewer) return '';
    const tel = viewer.telemetry || {};
    captureUs = positiveNumber(tel.captureUs) || positiveNumber(viewer.captureUs);
    encodeUs = positiveNumber(tel.encodeUs) || positiveNumber(viewer.encodeUs);
    hostQueueUs = positiveNumber(tel.hostQueueUs) || positiveNumber(viewer.hostQueueUs);
    networkRttUs = positiveNumber(tel.networkRttUs) || positiveNumber(viewer.roundTripUs);
    clientDecodeUs = positiveNumber(tel.clientDecodeUs) || positiveNumber(viewer.clientDecodeUs);
    clientPipelineUs = positiveNumber(tel.clientPipelineUs) || positiveNumber(viewer.clientPipelineUs);
  }

  const stages = [];
  if (captureUs > 0) stages.push(t('dashboard.screen.stage.capture', [screenNumber(captureUs / 1000, 1)]));
  if (encodeUs > 0) stages.push(t('dashboard.screen.stage.encode', [screenNumber(encodeUs / 1000, 1)]));
  if (hostQueueUs > 0) stages.push(t('dashboard.screen.stage.queue', [screenNumber(hostQueueUs / 1000, 1)]));
  if (networkRttUs > 0) stages.push(t('dashboard.screen.stage.network', [screenNumber(networkRttUs / 1000, 1)]));
  if (clientDecodeUs > 0) stages.push(t('dashboard.screen.stage.decode', [screenNumber(clientDecodeUs / 1000, 1)]));

  const clientUs = clientPipelineUs > 0 ? clientPipelineUs : clientDecodeUs;
  const totalUs = captureUs + encodeUs + hostQueueUs + Math.round(networkRttUs / 2) + clientUs;
  if (totalUs > 0 && (clientPipelineUs > 0 || stages.length >= 2)) {
    stages.push(t('dashboard.screen.stage.total', [screenNumber(totalUs / 1000, 1)]));
  }
  return stages.join(' · ');
}

export function screenAudioRouteLabel(route) {
  switch (route) {
    case 'with_stream': return t('dashboard.screen.audio-route.with-stream');
    case 'device_only': return t('dashboard.screen.audio-route.device-only');
    case 'pc_only':     return t('dashboard.screen.audio-route.pc-only');
    case 'both':        return t('dashboard.screen.audio-route.both');
    case 'off':         return t('dashboard.screen.audio-route.off');
    default:            return route || '';
  }
}

export function screenDisplayLabel(s, displaySourceId) {
  if (!displaySourceId || displaySourceId === 'primary') {
    return t('settings.screen.physical-monitor.primary');
  }
  const displays = (s && s.multiStream && Array.isArray(s.multiStream.displays))
    ? s.multiStream.displays : [];
  const match = displays.find((d) => d && d.id === displaySourceId);
  if (match) return match.friendlyName || match.label || displaySourceId;
  return displaySourceId;
}

export function screenRosterDetailText(s, st) {
  const parts = [
    screenDisplayLabel(s, st.displaySourceId),
    screenAudioRouteLabel(st.audioRoute),
  ].filter(Boolean);
  if (st.video && st.video.width > 0) {
    parts.push(screenSize(st.video) + ' · ' + st.video.fps + ' fps');
  }
  return parts.join(' · ');
}

export function filterVideoCastDevices(s) {
  return Array.isArray(s && s.castDevices)
    ? s.castDevices.filter((d) => d && d.capabilityTier !== 'audio-only')
    : [];
}

export function shouldHideScreenSection(s, places, app, multiStreams, castList) {
  const screenAllowed = s.allowScreen !== false;
  const restoreUrgent = s.physicalMonitorsBlanked === true || s.blankConfirmPending === true;
  if (!screenAllowed && !restoreUrgent) return true;
  return (
    !app && places.length === 0 && multiStreams.length === 0 &&
    castList.length === 0 && s.castBlocked !== true && !s.castEnded &&
    !restoreUrgent
  );
}

export function computeActiveDisplaysSignature(displays) {
  return displays.map((d) =>
    [d.id, d.label, d.width, d.height, d.refreshHz, d.hdr10 ? 1 : 0, d.attachCount].join(':')).join('|');
}

export function computeRosterSignature(streams) {
  return streams.map((st) =>
    [st.streamId, st.transport || '', st.ownerRole || ''].join(':')).join('|');
}

export function computeCastTargetsSignature(castList) {
  return castList.map((d) =>
    String(d.id) + ':' + String(d.name) + ':' + ((d.nativeDish && d.nativeDish.online) ? '1' : '0')).join('|');
}
