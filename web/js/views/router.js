// SPDX-License-Identifier: LGPL-3.0-or-later
// Persistent 4-tab SPA router, view lifecycle registry, and popstate leave-guard.

import { preferredScrollBehavior } from './dom.js';
import { openModal, closeModal, getModalStackLength, getTopModal } from './modal.js';

export const ALL_VIEWS = [
  'view-offline',
  'view-dashboard',
  'view-settings',
  'view-debug',
  'view-diagnostics',
  'view-donate',
];

export const TAB_VIEW_MAP = {
  'view-dashboard': 'tab-dashboard',
  'view-settings': 'tab-settings',
  'view-debug': 'tab-debug',
  'view-diagnostics': 'tab-diagnostics',
};

const viewRegistry = new Map();
let activeViewId = null;
let pendingLeaveAction = null;
let currentNavIdx = 0;
let isHistoryReverting = false;
let shellNavWired = false;
let popstateWired = false;

export function registerView(id, hooks) {
  viewRegistry.set(id, Object.assign({ enter: null, leave: null, canLeave: null, discard: null }, hooks || {}));
}

export function getViewHooks(id) {
  return viewRegistry.get(id) || null;
}

export function getActiveViewId() {
  return activeViewId;
}

export function getCurrentNavIdx() {
  return currentNavIdx;
}

export function canLeaveActiveView() {
  if (!activeViewId) return true;
  const hooks = viewRegistry.get(activeViewId);
  return !hooks || typeof hooks.canLeave !== 'function' || hooks.canLeave();
}

function updateShellChrome(viewId) {
  const header = document.getElementById('app-shell-header');
  if (header) header.hidden = (viewId === 'view-offline');

  const activeTabId = TAB_VIEW_MAP[viewId] || null;
  const tabs = document.querySelectorAll('.shell-tabs [role="tab"]');
  tabs.forEach((tab, idx) => {
    const selected = tab.id === activeTabId;
    tab.setAttribute('aria-selected', selected ? 'true' : 'false');
    tab.setAttribute('tabindex', selected || (!activeTabId && idx === 0) ? '0' : '-1');
  });

  const support = document.getElementById('nav-support');
  if (support) {
    const isSupport = viewId === 'view-donate';
    support.classList.toggle('is-active', isSupport);
    if (isSupport) support.setAttribute('aria-current', 'page');
    else support.removeAttribute('aria-current');
  }
}

export function showView(id) {
  if (activeViewId && activeViewId !== id) {
    const prevHooks = viewRegistry.get(activeViewId);
    if (prevHooks && typeof prevHooks.leave === 'function') prevHooks.leave();
  }
  ALL_VIEWS.forEach((v) => {
    const el = document.getElementById(v);
    if (el) el.hidden = v !== id;
  });
  activeViewId = id;
  updateShellChrome(id);
}

export function checkCanLeaveActiveView(proceed, onStay) {
  if (!activeViewId) {
    proceed();
    return;
  }
  const hooks = viewRegistry.get(activeViewId);
  if (!hooks || typeof hooks.canLeave !== 'function' || hooks.canLeave()) {
    proceed();
    return;
  }
  pendingLeaveAction = () => {
    if (typeof hooks.discard === 'function') hooks.discard();
    proceed();
  };
  openModal('leave-guard-modal', {
    initialFocusId: 'leave-modal-stay',
    onClose: () => {
      pendingLeaveAction = null;
      if (typeof onStay === 'function') onStay();
    },
  });
}

export function navigate(path, onProceed) {
  const targetUrl = String(path || '/dashboard');
  const currentUrl = location.pathname + (location.search || '') + (location.hash || '');
  if (targetUrl === location.pathname || targetUrl === currentUrl) {
    if (location.pathname === '/dashboard') {
      const sec = document.getElementById('pair-request-section');
      if (sec && !sec.hidden) {
        sec.scrollIntoView({ behavior: preferredScrollBehavior(), block: 'start' });
      }
    }
    if (typeof onProceed === 'function') onProceed();
    return;
  }
  checkCanLeaveActiveView(() => {
    currentNavIdx += 1;
    history.pushState({ navIdx: currentNavIdx }, '', targetUrl);
    route();
    if (typeof scrollTo === 'function') scrollTo(0, 0);
    if (typeof onProceed === 'function') onProceed();
  });
}

function enterView(id) {
  showView(id);
  const hooks = viewRegistry.get(id);
  if (hooks && typeof hooks.enter === 'function') hooks.enter();
}

export function route() {
  const path = location.pathname;
  const suffix = (location.search || '') + (location.hash || '');

  if (path === '/settings') {
    enterView('view-settings');
  } else if (path === '/debug') {
    enterView('view-debug');
  } else if (path === '/diagnostics' || path === '/logs') {
    if (path === '/logs') {
      history.replaceState({ navIdx: currentNavIdx }, '', '/diagnostics' + suffix);
    }
    enterView('view-diagnostics');
  } else if (path === '/support' || path === '/donate') {
    if (path === '/donate') {
      history.replaceState({ navIdx: currentNavIdx }, '', '/support' + suffix);
    }
    enterView('view-donate');
  } else {
    if (path !== '/dashboard') {
      history.replaceState({ navIdx: currentNavIdx }, '', '/dashboard' + suffix);
    }
    enterView('view-dashboard');
  }
}

export function wireShellNav() {
  if (shellNavWired) return;
  shellNavWired = true;
  const tablist = document.querySelector('.shell-tabs');
  if (tablist) {
    const tabs = Array.from(tablist.querySelectorAll('[role="tab"]'));
    tabs.forEach((tab) => {
      tab.addEventListener('click', () => {
        const dest = tab.getAttribute('data-route') || '/dashboard';
        navigate(dest);
      });
    });
    tablist.addEventListener('keydown', (e) => {
      const curIdx = tabs.indexOf(document.activeElement);
      if (curIdx < 0) return;
      if (e.key === 'Enter' || e.key === ' ') {
        e.preventDefault();
        const target = tabs[curIdx];
        const dest = target.getAttribute('data-route') || '/dashboard';
        navigate(dest, () => target.focus());
        return;
      }
      let nextIdx = -1;
      if (e.key === 'ArrowRight') nextIdx = (curIdx + 1) % tabs.length;
      else if (e.key === 'ArrowLeft') nextIdx = (curIdx - 1 + tabs.length) % tabs.length;
      else if (e.key === 'Home') nextIdx = 0;
      else if (e.key === 'End') nextIdx = tabs.length - 1;
      if (nextIdx < 0) return;
      e.preventDefault();
      tabs.forEach((tab, idx) => tab.setAttribute('tabindex', idx === nextIdx ? '0' : '-1'));
      tabs[nextIdx].focus();
    });
  }

  document.addEventListener('click', (e) => {
    if (e.defaultPrevented || e.button !== 0 || e.metaKey || e.ctrlKey || e.shiftKey || e.altKey) {
      return;
    }
    const link = e.target && typeof e.target.closest === 'function'
      ? e.target.closest('a[data-nav]')
      : null;
    if (!link) return;
    const dest = link.getAttribute('data-nav');
    if (!dest) return;
    e.preventDefault();
    navigate(dest);
  });

  const stayBtn = document.getElementById('leave-modal-stay');
  const discardBtn = document.getElementById('leave-modal-discard');
  if (stayBtn) stayBtn.addEventListener('click', () => closeModal('leave-guard-modal'));
  if (discardBtn) {
    discardBtn.addEventListener('click', () => {
      const action = pendingLeaveAction;
      pendingLeaveAction = null;
      closeModal('leave-guard-modal', true);
      if (action) action();
    });
  }
}

export function handlePopstate(e) {
  if (isHistoryReverting) {
    isHistoryReverting = false;
    return;
  }
  const targetIdx = (e && e.state && typeof e.state.navIdx === 'number') ? e.state.navIdx : 0;
  const revertHistory = () => {
    if (currentNavIdx !== targetIdx && typeof history.go === 'function') {
      isHistoryReverting = true;
      history.go(currentNavIdx - targetIdx);
    }
  };
  if (getModalStackLength() > 0) {
    const top = getTopModal();
    if (top && top.dismissible !== false) closeModal(top.id);
    revertHistory();
    return;
  }
  checkCanLeaveActiveView(
    () => {
      currentNavIdx = targetIdx;
      route();
      if (typeof scrollTo === 'function') scrollTo(0, 0);
    },
    revertHistory
  );
}

export function initRouterHistory() {
  if (!history.state || typeof history.state.navIdx !== 'number') {
    const loc = location.pathname + (location.search || '') + (location.hash || '');
    history.replaceState({ navIdx: 0 }, '', loc);
    currentNavIdx = 0;
  } else {
    currentNavIdx = history.state.navIdx;
  }
  if (!popstateWired && typeof addEventListener === 'function') {
    popstateWired = true;
    addEventListener('popstate', handlePopstate);
  }
}

export function resetRouterForTest() {
  viewRegistry.clear();
  activeViewId = null;
  pendingLeaveAction = null;
  currentNavIdx = 0;
  isHistoryReverting = false;
  shellNavWired = false;
  popstateWired = false;
}
