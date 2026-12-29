// SPDX-License-Identifier: LGPL-3.0-or-later
// Composition root for Satellite's zero-bundler ES module admin web UI.

import { setLoadingHooks } from './js/client/http.js';
import { initI18n, applyStaticDOM } from './js/client/i18n.js';
import { configureSSE, wireSseVisibilityOnce } from './js/client/sse.js';
import {
  showLoading,
  hideLoading,
  initThemeSync,
  syncThemeColorMeta,
  updateShellStatus,
} from './js/views/dom.js';
import { initModalKeydown } from './js/views/modal.js';
import { wireShellNav, initRouterHistory, route } from './js/views/router.js';
import {
  showOffline,
  isOfflineMode,
  configureOfflineRestartHooks,
} from './js/views/offline_monitor.js';
import {
  initUpdatesView,
  updatesFetch,
  updatesRestartPending,
  updatesRestartCopyForOffline,
  updatesReloadIfRestarted,
} from './js/views/updates_view.js';
import {
  registerDashboardView,
  setSseReconnecting,
  pollDashboardStatus,
  handleDashboardVisibilityChange,
} from './js/views/dashboard_view.js';
import { registerSettingsView } from './js/views/settings_view.js';
import { registerDebugView } from './js/views/debug_view.js';
import { wireDiagnosticsListenersOnce } from './js/views/diagnostics_view.js';
import { registerLogsView } from './js/views/logs_view.js';
import { registerDonateView } from './js/views/donate_view.js';

export async function bootApp(opts = {}) {
  const i18nBoot = initI18n(opts.i18n);

  setLoadingHooks({ show: showLoading, hide: hideLoading });
  initThemeSync();
  initModalKeydown();

  configureOfflineRestartHooks({
    isRestartPending: updatesRestartPending,
    getRestartCopy: updatesRestartCopyForOffline,
    reloadIfRestarted: updatesReloadIfRestarted,
  });

  configureSSE({
    onReconnecting: setSseReconnecting,
    onOffline: showOffline,
    onResume: () => updatesFetch(),
    onStart: () => pollDashboardStatus(),
    onVisibilityChange: handleDashboardVisibilityChange,
    isOffline: isOfflineMode,
  });
  wireSseVisibilityOnce();

  registerDashboardView();
  registerSettingsView();
  registerDebugView();
  registerLogsView();
  registerDonateView();

  wireDiagnosticsListenersOnce();
  initRouterHistory();
  syncThemeColorMeta();
  wireShellNav();

  await i18nBoot;
  applyStaticDOM(document);
  updateShellStatus();
  initUpdatesView();
  route();
}

if (typeof document !== 'undefined' && !globalThis.__SATELLITE_TEST_NO_AUTOBOOT__) {
  if (document.readyState === 'loading') {
    document.addEventListener('DOMContentLoaded', () => { bootApp(); });
  } else {
    bootApp();
  }
}
