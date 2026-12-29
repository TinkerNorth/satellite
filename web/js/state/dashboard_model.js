// SPDX-License-Identifier: LGPL-3.0-or-later
// Pure dashboard, controller chip, pairing, and driver-banner view-models.

import { t } from '../client/i18n.js';
import { agoText } from './format.js';
import {
  UPDATE_STATE_AVAILABLE,
  UPDATE_STATE_CHECKING,
  UPDATE_STATE_DOWNLOADED,
  UPDATE_STATE_DOWNLOADING,
  UPDATE_STATE_INSTALLING,
  UPDATE_STATE_VERIFYING,
  updatesIsReinstall,
} from './updates_model.js';

export const DEVICE_LINK_STATE_ICON = {
  paired:        'dish.svg',
  linking:       'dish-scanning-animated.svg',
  active:        'dish-receiving-animated.svg',
  notResponding: 'dish-off.svg',
};

// Virtual controller types that carry a touchpad surface (HIDMaestro and
// uinput route DualSense touch; the PlayStation family is the DualShock 4).
export const TOUCHPAD_SURFACE_TYPES = new Set(['playstation', 'dualsense', 'dualsenseedge']);

// The Test button's lanes, in the order the server plans them; each is shown
// only when the controller's client claimed its cap (caps in /api/connections).
export const TEST_LANES = [
  { lane: 'rumble', cap: 'rumble' },
  { lane: 'lightbar', cap: 'lightbar' },
  { lane: 'playerLeds', cap: 'playerLeds' },
  { lane: 'triggerEffects', cap: 'triggerEffects' },
];

export const DRIVER_BANNER_BACKENDS = ['vigem', 'hidmaestro', 'uinput', 'machid'];
export const WINDOWS_DRIVER_BACKENDS = new Set(['vigem', 'hidmaestro']);
export const DRIVER_CARRYING_UPDATE_STATES = [
  UPDATE_STATE_AVAILABLE, UPDATE_STATE_DOWNLOADING, UPDATE_STATE_VERIFYING,
  UPDATE_STATE_DOWNLOADED, UPDATE_STATE_INSTALLING,
];
export const DRIVER_REPAIR_BLOCKED_STATES = [UPDATE_STATE_CHECKING, UPDATE_STATE_INSTALLING];

export function deviceLinkStateLabel(key) {
  switch (key) {
    case 'linking':       return t('device.state.connecting');
    case 'active':        return t('device.state.online');
    case 'notResponding': return t('device.state.notresponding');
    case 'paired':
    default:              return t('device.state.paired');
  }
}

export function controllerStateLabel(key) {
  switch (key) {
    case 'source':       return t('controller.state.detected');
    case 'registering':
    case 'allocating':   return t('controller.state.mounting');
    case 'detached':     return t('controller.state.unmounting');
    case 'failed':       return t('controller.state.blocked');
    case 'disabled':     return t('controller.state.disabled');
    case 'live':
    case 'quiet':
    default:             return t('controller.state.mounted');
  }
}

export function controllerNoteLabel(part) {
  switch (part) {
    case 'hid':    return t('controller.note.hid-disabled');
    case 'xinput': return t('controller.note.xinput-disabled');
    case 'audio':  return t('controller.note.audio-disabled');
    default:       return '';
  }
}

export function controllerDotClass(ok, stateKey) {
  if (stateKey === 'disabled') return 'warn';
  return ok ? 'ok' : 'err';
}

export function laneLabel(lane) {
  return t('controllers.lane.' + lane);
}

export function lastGameOutputText(ctrl, nowMs = Date.now()) {
  const o = ctrl.lastGameOutput;
  if (!o || !o.kind) return t('controllers.last-from-game.none');
  return t('controllers.last-from-game', [laneLabel(o.kind), agoText(o.atMs, nowMs)]);
}

export function controllerInputText(ctrl) {
  const inp = ctrl && ctrl.input;
  if (inp && typeof inp.rateHz === 'number' && inp.rateHz > 0) {
    return t('controllers.input.active', [String(Math.round(inp.rateHz))]);
  }
  return t('controllers.input.idle');
}

export function apiErrorText(res, fallback) {
  if (res && res.status === 0) return fallback + ': ' + t('connections.err.server-unreachable') + '.';
  const detail = (res && res.data && res.data.error) ? res.data.error : null;
  return detail ? fallback + ': ' + detail + '.' : fallback + '.';
}

export function backendCopy(backendId) {
  if (backendId === 'vigem') {
    return {
      icon: 'img/icons/driver-kernel.svg',
      title: t('backend.vigem.title'),
      pipelineLabel: t('backend.vigem.pipeline-label'),
      flowLabel: t('backend.vigem.flow-label'),
      statusActive: t('backend.vigem.status.active'),
      statusIdle: t('backend.vigem.status.idle'),
      statusUnknown: t('backend.vigem.status.unknown'),
      errors: {
        DRIVER_MISSING: {
          title: t('backend.vigem.err.driver-missing.title'),
          body: t('backend.vigem.err.driver-missing.body'),
          steps: [
            { text: t('backend.vigem.err.driver-missing.step1'), url: 'https://github.com/TinkerNorth/satellite/releases/latest' },
            { text: t('backend.vigem.err.driver-missing.step2') },
            { text: t('backend.vigem.err.driver-missing.step3') },
            { text: t('backend.vigem.err.driver-missing.step4') },
          ],
        },
        BUS_OPEN_FAILED: {
          title: t('backend.vigem.err.bus-open-failed.title'),
          body: t('backend.vigem.err.bus-open-failed.body'),
          steps: [
            { text: t('backend.vigem.err.bus-open-failed.step1') },
            { text: t('backend.vigem.err.bus-open-failed.step2'), url: 'https://github.com/TinkerNorth/satellite/releases/latest' },
          ],
        },
      },
    };
  }
  if (backendId === 'hidmaestro') {
    return {
      icon: 'img/icons/driver-user.svg',
      title: t('backend.hidmaestro.title'),
      pipelineLabel: t('backend.hidmaestro.pipeline-label'),
      flowLabel: t('backend.hidmaestro.flow-label'),
      statusActive: t('backend.hidmaestro.status.active'),
      statusIdle: t('backend.hidmaestro.status.idle'),
      statusUnknown: t('backend.hidmaestro.status.unknown'),
      errors: {
        DRIVER_MISSING: {
          title: t('backend.hidmaestro.err.driver-missing.title'),
          body: t('backend.hidmaestro.err.driver-missing.body'),
          steps: [
            { text: t('backend.hidmaestro.err.driver-missing.step1'), url: 'https://github.com/TinkerNorth/satellite/releases/latest' },
            { text: t('backend.hidmaestro.err.driver-missing.step2') },
            { text: t('backend.hidmaestro.err.driver-missing.step3') },
          ],
        },
        HELPER_MISSING: {
          title: t('backend.hidmaestro.err.helper-missing.title'),
          body: t('backend.hidmaestro.err.helper-missing.body'),
          steps: [
            { text: t('backend.hidmaestro.err.helper-missing.step1'), url: 'https://github.com/TinkerNorth/satellite/releases/latest' },
            { text: t('backend.hidmaestro.err.helper-missing.step2') },
          ],
        },
      },
    };
  }
  if (backendId === 'machid') {
    return {
      icon: 'img/icons/driver-user.svg',
      title: t('backend.machid.title'),
      pipelineLabel: t('backend.machid.pipeline-label'),
      flowLabel: t('backend.machid.flow-label'),
      statusActive: t('backend.machid.status.active'),
      statusIdle: t('backend.machid.status.idle'),
      statusUnknown: t('backend.machid.status.unknown'),
      errors: {},
    };
  }
  if (backendId === 'uinput') {
    return {
      icon: 'img/icons/driver-kernel.svg',
      title: t('backend.uinput.title'),
      pipelineLabel: t('backend.uinput.pipeline-label'),
      flowLabel: t('backend.uinput.flow-label'),
      statusActive: t('backend.uinput.status.active'),
      statusIdle: t('backend.uinput.status.idle'),
      statusUnknown: t('backend.uinput.status.unknown'),
      errors: {
        DEVICE_MISSING: {
          title: t('backend.uinput.err.device-missing.title'),
          body: t('backend.uinput.err.device-missing.body'),
          steps: [
            { text: t('backend.uinput.err.device-missing.step1'), command: 'sudo modprobe uinput' },
            { text: t('backend.uinput.err.device-missing.step2'), command: 'echo uinput | sudo tee /etc/modules-load.d/satellite.conf' },
            { text: t('backend.uinput.err.device-missing.step3') },
          ],
        },
        PERMISSION_DENIED: {
          title: t('backend.uinput.err.permission-denied.title'),
          body: t('backend.uinput.err.permission-denied.body'),
          steps: [
            { text: t('backend.uinput.err.permission-denied.step1'), command: "echo 'KERNEL==\"uinput\", GROUP=\"input\", MODE=\"0660\"' | sudo tee /etc/udev/rules.d/70-satellite-uinput.rules" },
            { text: t('backend.uinput.err.permission-denied.step2'), command: 'sudo udevadm control --reload-rules && sudo udevadm trigger' },
            { text: t('backend.uinput.err.permission-denied.step3'), command: 'sudo usermod -aG input "$USER"' },
            { text: t('backend.uinput.err.permission-denied.step4') },
          ],
        },
      },
    };
  }
  return {};
}

export function motionCopy(id) {
  switch (id) {
    case 'ready':
      return { cls: 'motion-ready', text: t('motion.ready.text'), title: t('motion.ready.title') };
    case 'on':
      return { cls: 'motion-on', text: t('motion.on.text'), title: t('motion.on.title') };
    case 'nosink':
      return { cls: 'motion-nosink', text: t('motion.nosink.text'), title: t('motion.nosink.title') };
    case 'na':
    default:
      return { cls: 'motion-na', text: t('motion.na.text'), title: t('motion.na.title') };
  }
}

export function motionStateId(ctrl) {
  if (!ctrl.motionCapable) return 'na';
  if (!ctrl.motionActive) return 'ready';
  return ctrl.motionSink ? 'on' : 'nosink';
}

export function batteryIconFile(b, lvl) {
  if (b.status === 'charging') return 'battery-charging-animated.svg';
  if (b.status === 'wired')    return 'battery-charging.svg';
  if (b.status === 'full')     return 'battery-full.svg';
  if (lvl === null)            return 'battery.svg';
  if (lvl <= 0)                return 'battery-empty.svg';
  if (lvl >= 90)               return 'battery-full.svg';
  if (lvl >= 60)               return 'battery-high.svg';
  if (lvl >= 35)               return 'battery-mid.svg';
  if (lvl >= 15)               return 'battery-low.svg';
  return 'battery-critical.svg';
}

export function batteryChip(ctrl) {
  const b = ctrl.battery;
  if (!b) {
    return {
      cls: 'battery-na',
      text: t('battery.na.text'),
      title: t('battery.na.title'),
      icon: 'battery.svg',
    };
  }
  const lvl = (typeof b.level === 'number') ? b.level : null;
  const pct = (lvl === null) ? '-' : lvl + '%';

  let cls = 'battery-ok';
  if (b.status === 'charging') {
    cls = 'battery-charging';
  } else if (lvl !== null && lvl < 10) {
    cls = 'battery-crit';
  } else if (lvl !== null && lvl < 20) {
    cls = 'battery-low';
  }

  let text;
  let title;
  switch (b.status) {
    case 'charging':
      text = t('battery.charging.text', [pct]);
      title = t('battery.charging.title', [pct]);
      break;
    case 'full':
      text = t('battery.full.text', [lvl === null ? t('battery.full.label') : pct]);
      title = t('battery.full.title');
      break;
    case 'wired':
      text = (lvl === null) ? t('battery.wired.ac.text') : t('battery.wired.text', [pct]);
      title = t('battery.wired.title');
      break;
    case 'discharging':
      text = t('battery.discharging.text', [pct]);
      title = t('battery.discharging.title', [pct]);
      break;
    default:
      text = t('battery.unknown.text', [pct]);
      title = t('battery.unknown.title', [pct]);
  }
  return { cls, text, title, icon: batteryIconFile(b, lvl) };
}

export function touchpadChip(ctrl) {
  const mode = ctrl.touchpadMode || 'ds4';
  if (mode === 'off') {
    return { cls: 'touchpad-off', text: t('touchpad.off.text'), title: t('touchpad.off.title') };
  }
  if (mode === 'ds4' && !TOUCHPAD_SURFACE_TYPES.has(ctrl.controllerType || 'xbox')) {
    return { cls: 'touchpad-nosurface', text: t('touchpad.nosurface.text'), title: t('touchpad.nosurface.title') };
  }
  const dest = (mode === 'mouse') ? t('touchpad.dest.mouse') : t('touchpad.dest.pad');
  const destLabel = (mode === 'mouse') ? t('touchpad.dest.mouse-long') : t('touchpad.dest.pad-long');
  if (!ctrl.touchpadActive) {
    return {
      cls: 'touchpad-ready',
      text: t('touchpad.ready.text', [dest]),
      title: t('touchpad.ready.title', [destLabel]),
    };
  }
  return {
    cls: 'touchpad-on',
    text: t('touchpad.on.text', [dest]),
    title: t('touchpad.on.title', [destLabel]),
  };
}

export function lightbarChip(ctrl) {
  if (!ctrl.lightbarCapable) {
    return {
      cls: 'lightbar-na',
      text: t('lightbar.na.text'),
      swatch: null,
      title: t('lightbar.na.title'),
    };
  }
  const raw = (typeof ctrl.lightbar === 'string') ? ctrl.lightbar : null;
  const colour = (raw && /^#[0-9a-f]{6}$/i.test(raw)) ? raw : null;
  if (!colour) {
    return {
      cls: 'lightbar-ready',
      text: t('lightbar.ready.text'),
      swatch: null,
      title: t('lightbar.ready.title'),
    };
  }
  return {
    cls: 'lightbar-on',
    text: t('lightbar.on.text'),
    swatch: colour,
    title: t('lightbar.on.title', [colour.toUpperCase()]),
  };
}

export function isRunningDriverBehind(runningVersion, stagedVersion) {
  if (!runningVersion || !stagedVersion) return false;
  const a = String(runningVersion).split('.');
  const b = String(stagedVersion).split('.');
  if (!/^\d+$/.test(a[0]) || !/^\d+$/.test(b[0])) return false;
  for (let i = 0; i < 3; i++) {
    const ai = (i < a.length && /^\d+$/.test(a[i])) ? parseInt(a[i], 10) : 0;
    const bi = (i < b.length && /^\d+$/.test(b[i])) ? parseInt(b[i], 10) : 0;
    if (ai !== bi) return ai < bi;
  }
  return false;
}

export function driverDisplayName(id) {
  if (id === 'vigem') return t('drivers.name.vigem');
  if (id === 'hidmaestro') return t('drivers.name.hidmaestro');
  const copy = backendCopy(id);
  return (copy && copy.title) ? copy.title : id;
}

export function driverShortName(id) {
  const copy = backendCopy(id);
  if (copy && copy.flowLabel) return copy.flowLabel;
  return driverDisplayName(id);
}

export function driverRow(b) {
  const label = driverDisplayName(b.id) + (b.driverVersion ? ' ' + b.driverVersion : '');
  if (!b.available) {
    if (b.errorCode === 'HELPER_MISSING') {
      return { level: 'err', text: t('drivers.row.helper-missing', [label]) };
    }
    if (b.errorCode === 'BUS_OPEN_FAILED') {
      return { level: 'err', text: t('drivers.row.unresponsive', [label]) };
    }
    const copy = backendCopy(b.id);
    const err = copy && copy.errors && copy.errors[b.errorCode];
    if (err && err.title && !WINDOWS_DRIVER_BACKENDS.has(b.id)) {
      return { level: 'err', text: label + ' · ' + err.title };
    }
    return { level: 'err', text: t('drivers.row.missing', [driverDisplayName(b.id)]) };
  }
  if (b.restartPending) {
    return { level: 'warn', text: t('drivers.row.restart-pending', [label]) };
  }
  if (b.upgradeRequired) {
    return { level: 'warn', text: t('drivers.row.incompatible', [label, b.bundledVersion || '']) };
  }
  if ((b.versionState === 'current' || b.versionState === 'newer') &&
      isRunningDriverBehind(b.runningDriverVersion, b.driverVersion)) {
    return { level: 'warn', text: t('drivers.row.reconnect-controllers', [label, b.runningDriverVersion]) };
  }
  switch (b.versionState) {
    case 'outdated': return { level: 'warn', text: t('drivers.row.outdated', [label, b.bundledVersion || '']) };
    case 'newer':    return { level: 'ok',   text: t('drivers.row.newer',    [label, b.bundledVersion || '']) };
    case 'current':  return { level: 'ok',   text: t('drivers.row.current',  [label]) };
    default:         return { level: 'ok',   text: t('drivers.row.installed-unknown', [label]) };
  }
}

export function updateCarriesDrivers(upd) {
  if (!upd || !upd.info || upd.info.installMethod !== 'self') return false;
  const dismissedOffer = upd.state === UPDATE_STATE_AVAILABLE && !!upd.dismissed;
  return DRIVER_CARRYING_UPDATE_STATES.includes(upd.state) && !dismissedOffer;
}

export function driverBannerDetail(rows, hasWindowsDrivers, restartPending, carries, upd, ui) {
  if (ui.inlineText) return ui.inlineText;
  const hm = rows.find((b) => b.id === 'hidmaestro');
  const vigem = rows.find((b) => b.id === 'vigem');
  const vigemNeedsAttention = !!vigem && (!vigem.available || vigem.versionState === 'outdated');
  const hmInstallable = !!hm &&
    (hm.errorCode === 'DRIVER_MISSING' || hm.versionState === 'outdated' || !!hm.upgradeRequired);
  const hmIsUpdate = !!hm && hm.errorCode !== 'DRIVER_MISSING' &&
    (hm.versionState === 'outdated' || !!hm.upgradeRequired);
  if (ui.driverInstallBusy) {
    return hmIsUpdate ? t('drivers.detail.uac-prompt') : t('drivers.detail.uac-prompt-install');
  }
  if (ui.driverInstallErrorCode === 'ELEVATION_DECLINED') return t('drivers.error.elevation-declined');
  if (ui.driverInstallErrorCode === 'SIGNING_BLOCKED') return t('drivers.error.signing-blocked');
  if (ui.driverInstallErrorCode === 'TIMEOUT') return t('drivers.error.timeout');
  if (ui.driverInstallError) return t('drivers.error.install', [ui.driverInstallError]);
  if (restartPending) {
    const restartDriverNames = rows
      .filter((b) => b.restartPending)
      .map((b) => driverDisplayName(b.id))
      .join(', ');
    return t('drivers.detail.restart', [restartDriverNames]);
  }
  const hmReconnectRunning = !!hm && hm.available &&
    (hm.versionState === 'current' || hm.versionState === 'newer') &&
    isRunningDriverBehind(hm.runningDriverVersion, hm.driverVersion);
  if (hm && hm.upgradeRequired) return t('drivers.detail.hm-update-required');
  if (hmReconnectRunning && !vigemNeedsAttention) {
    return t('drivers.detail.reconnect-controllers', [hm.driverVersion, hm.runningDriverVersion]);
  }
  if (carries) return t('drivers.detail.via-update', [upd.info.version]);
  if (!hasWindowsDrivers) {
    const failed = rows.find((b) => !b.available);
    const copy = failed && backendCopy(failed.id);
    const err = copy && copy.errors && copy.errors[failed.errorCode];
    return (err && err.body) ? err.body : '';
  }
  if (hmInstallable && !vigemNeedsAttention) {
    return hmIsUpdate ? t('drivers.detail.hm-update') : t('drivers.detail.hm-install');
  }
  if (hmReconnectRunning) {
    return t('drivers.detail.reconnect-controllers', [hm.driverVersion, hm.runningDriverVersion]);
  }
  return t('drivers.detail.rerun');
}

export function driverBannerActions(rows, hasWindowsDrivers, restartPending, carries, upd, ui) {
  const hm = rows.find((b) => b.id === 'hidmaestro');
  const vigem = rows.find((b) => b.id === 'vigem');
  const vigemNeedsAttention = !!vigem && (!vigem.available || vigem.versionState === 'outdated');
  const hmHelperMissing = !!hm && hm.errorCode === 'HELPER_MISSING';
  const hmInstallable = !restartPending && !!hm &&
    (hm.errorCode === 'DRIVER_MISSING' || hm.versionState === 'outdated' || !!hm.upgradeRequired);
  const hmIsUpdate = !!hm && hm.errorCode !== 'DRIVER_MISSING' &&
    (hm.versionState === 'outdated' || !!hm.upgradeRequired);
  const dismissedInstall = carries && upd.state === UPDATE_STATE_DOWNLOADED && !!upd.dismissed;
  const actions = [];
  let hasPrimary = false;
  if (hmInstallable) {
    actions.push(driverInstallAction(hmIsUpdate, ui));
    hasPrimary = true;
  }
  const needRepair = hasWindowsDrivers && !carries && !restartPending &&
    (vigemNeedsAttention || hmHelperMissing || !!ui.driverInstallError ||
      (!hmInstallable && rows.some((b) => !b.available || b.versionState === 'outdated')));
  if (needRepair) {
    actions.push(driverRepairAction(!hasPrimary, upd, ui));
    if (!hasPrimary) hasPrimary = true;
  }
  if (dismissedInstall && !restartPending) {
    actions.push(driverRestartAction(upd, !hasPrimary, ui));
    if (!hasPrimary) hasPrimary = true;
  }
  if (ui.backendGuideAvailable) actions.push(driverGuideAction());
  return actions;
}

export function driverInstallAction(isUpdate, ui) {
  const label = ui.driverInstallBusy
    ? (isUpdate ? t('drivers.state.updating') : t('drivers.state.installing'))
    : (ui.driverInstallError
        ? t('drivers.btn.retry')
        : (isUpdate ? t('drivers.btn.update-driver') : t('drivers.btn.install-driver')));
  return {
    act: 'install-driver',
    label,
    primary: true,
    busy: !!ui.driverInstallBusy,
    disabled: !!ui.driverInstallBusy,
  };
}

export function driverRepairAction(primary, upd, ui) {
  const blocked = !!upd && DRIVER_REPAIR_BLOCKED_STATES.includes(upd.state);
  return {
    act: 'repair',
    label: t('drivers.btn.get-installer'),
    primary: !!primary,
    busy: !!ui.repairBusy,
    disabled: blocked || !!ui.actionsLocked,
  };
}

export function driverRestartAction(upd, primary, ui) {
  const label = updatesIsReinstall(upd)
    ? t('updates.btn.restart-reinstall')
    : t('updates.btn.restart-install');
  return {
    act: 'restart',
    label,
    primary: !!primary,
    busy: !!ui.restartBusy,
    disabled: !!ui.actionsLocked,
  };
}

export function driverGuideAction() {
  return { act: 'guide', label: t('backend.guide.toggle'), primary: false, busy: false, disabled: false };
}
