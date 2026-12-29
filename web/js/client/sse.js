// SPDX-License-Identifier: LGPL-3.0-or-later
// EventSource lifecycle, visibility pause/resume, and typed pub/sub for /api/events.

import { apiRequest } from './http.js';

const SSE_EVENTS = ['status', 'connections', 'devices', 'update', 'screen', 'pin', 'pairRequests'];

let eventSource = null;
let ssePausedWhileHidden = false;
let reconnectTimer = null;
let visibilityWired = false;
const subscribers = new Map();
let hooks = {
  onReconnecting: null,
  onOffline: null,
  onResume: null,
  onStart: null,
  onVisibilityChange: null,
  isOffline: () => false,
};

export function configureSSE(nextHooks) {
  hooks = Object.assign(hooks, nextHooks || {});
}

export function onSseEvent(eventName, handler) {
  if (typeof handler !== 'function') return () => {};
  let set = subscribers.get(eventName);
  if (!set) {
    set = new Set();
    subscribers.set(eventName, set);
  }
  set.add(handler);
  return () => offSseEvent(eventName, handler);
}

export function offSseEvent(eventName, handler) {
  const set = subscribers.get(eventName);
  if (set) set.delete(handler);
}

export function emitSseEvent(eventName, payload) {
  const set = subscribers.get(eventName);
  if (!set) return;
  for (const fn of set) fn(payload);
}

function setReconnecting(on) {
  if (typeof hooks.onReconnecting === 'function') hooks.onReconnecting(!!on);
}

export function stopSSE() {
  if (reconnectTimer) {
    clearTimeout(reconnectTimer);
    reconnectTimer = null;
  }
  if (eventSource) {
    eventSource.close();
    eventSource = null;
  }
}

export function startSSE() {
  stopSSE();
  if (typeof document !== 'undefined' && document.hidden) {
    ssePausedWhileHidden = true;
    return;
  }
  ssePausedWhileHidden = false;
  if (typeof EventSource === 'undefined') return;
  eventSource = new EventSource('/api/events');

  const onAnyMessage = () => setReconnecting(false);

  for (const name of SSE_EVENTS) {
    eventSource.addEventListener(name, (e) => {
      onAnyMessage();
      try {
        emitSseEvent(name, JSON.parse(e.data));
      } catch (err) { /* ignore malformed frame */ }
    });
  }

  eventSource.onerror = () => {
    stopSSE();
    // Distinguish a transient SSE glitch from a truly unreachable server.
    apiRequest('/api/status', { timeoutMs: 3000 }).then((res) => {
      if (res.ok) {
        setReconnecting(true);
        reconnectTimer = setTimeout(() => {
          reconnectTimer = null;
          startSSE();
        }, 2000);
      } else {
        setReconnecting(false);
        if (typeof hooks.onOffline === 'function') hooks.onOffline();
      }
    });
  };

  if (typeof hooks.onStart === 'function') hooks.onStart();
}

export function ensureSSE() {
  if (!eventSource) startSSE();
}

export function pauseSSE() {
  if (!eventSource) return;
  stopSSE();
  ssePausedWhileHidden = true;
}

export function resumeSSE() {
  if (!ssePausedWhileHidden || (typeof hooks.isOffline === 'function' && hooks.isOffline())) return;
  startSSE();
  if (typeof hooks.onResume === 'function') hooks.onResume();
}

export function isSseActive() {
  return eventSource !== null;
}

function handleVisibilityChange() {
  if (typeof document === 'undefined') return;
  if (document.hidden) {
    pauseSSE();
  } else {
    resumeSSE();
  }
  if (typeof hooks.onVisibilityChange === 'function') {
    hooks.onVisibilityChange(document.hidden);
  }
}

export function wireSseVisibilityOnce() {
  if (visibilityWired || typeof document === 'undefined') return;
  visibilityWired = true;
  document.addEventListener('visibilitychange', handleVisibilityChange);
}

export function resetSseForTest() {
  stopSSE();
  ssePausedWhileHidden = false;
  visibilityWired = false;
  subscribers.clear();
  hooks = {
    onReconnecting: null,
    onOffline: null,
    onResume: null,
    onStart: null,
    onVisibilityChange: null,
    isOffline: () => false,
  };
}
