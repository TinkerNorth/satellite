// SPDX-License-Identifier: LGPL-3.0-or-later
// Accessible modal stack with focus trapping, Escape handling, and inert shell locking.

const MODAL_FOCUSABLE = [
  'button:not([disabled])',
  'a[href]',
  'input:not([disabled])',
  'select:not([disabled])',
  'textarea:not([disabled])',
  '[tabindex]:not([tabindex="-1"])',
].join(', ');

const modalStack = [];
let activeModalState = null;
let keydownWired = false;

function syncActiveModalState() {
  activeModalState = modalStack.length > 0 ? modalStack[modalStack.length - 1] : null;
}

function modalFocusableNodes(modal) {
  return Array.from(modal.querySelectorAll(MODAL_FOCUSABLE))
    .filter((el) => el.offsetParent !== null);
}

export function getActiveModalState() {
  return activeModalState;
}

export function getModalStackLength() {
  return modalStack.length;
}

export function getTopModal() {
  return modalStack.length > 0 ? modalStack[modalStack.length - 1] : null;
}

function handleModalKeydown(e) {
  if (!activeModalState) return;
  const { modal, id, dismissible, onEscape } = activeModalState;
  if (e.key === 'Escape') {
    e.preventDefault();
    if (dismissible === false) {
      if (typeof onEscape === 'function') onEscape();
      return;
    }
    closeModal(id);
    return;
  }
  if (e.key !== 'Tab') return;
  const focusables = modalFocusableNodes(modal);
  if (focusables.length === 0) return;
  const first = focusables[0];
  const last = focusables[focusables.length - 1];
  if (e.shiftKey) {
    if (document.activeElement === first || !modal.contains(document.activeElement)) {
      e.preventDefault();
      last.focus();
    }
  } else if (document.activeElement === last || !modal.contains(document.activeElement)) {
    e.preventDefault();
    first.focus();
  }
}

export function setBackgroundInert(on) {
  const header = document.getElementById('app-shell-header');
  const main = document.getElementById('app-shell-main');
  if (header) header.inert = !!on;
  if (main) main.inert = !!on;
  if (document.body) document.body.classList.toggle('modal-open', !!on);
}

export function openModal(id, opts = {}) {
  const modal = document.getElementById(id);
  if (!modal) return;
  const existingIdx = modalStack.findIndex((entry) => entry.id === id);
  if (existingIdx >= 0) {
    const [existing] = modalStack.splice(existingIdx, 1);
    if (existing.onBackdropClick) modal.removeEventListener('click', existing.onBackdropClick);
  }
  const opener = (typeof HTMLElement !== 'undefined' && document.activeElement instanceof HTMLElement)
    ? document.activeElement
    : null;
  const dismissible = opts.dismissible !== false;
  modal.hidden = false;
  modal.style.zIndex = String(10000 + modalStack.length + 1);
  setBackgroundInert(true);
  const onBackdropClick = (e) => {
    if (e.target === modal && dismissible) closeModal(id);
  };
  modal.addEventListener('click', onBackdropClick);
  modalStack.push({
    id,
    modal,
    opener,
    dismissible,
    onEscape: typeof opts.onEscape === 'function' ? opts.onEscape : null,
    returnFocusSelector: typeof opts.returnFocusSelector === 'string' ? opts.returnFocusSelector : '',
    onClose: typeof opts.onClose === 'function' ? opts.onClose : null,
    onBackdropClick,
  });
  syncActiveModalState();
  const focusTarget = opts.initialFocusId ? document.getElementById(opts.initialFocusId) : null;
  if (focusTarget && typeof focusTarget.focus === 'function') {
    focusTarget.focus();
  } else {
    const focusables = modalFocusableNodes(modal);
    if (focusables.length > 0) focusables[0].focus();
  }
}

export function closeModal(id, skipCallback) {
  const modal = document.getElementById(id);
  if (modal) {
    modal.hidden = true;
    modal.style.zIndex = '';
  }
  const idx = modalStack.findIndex((entry) => entry.id === id);
  if (idx < 0) return;
  const [entry] = modalStack.splice(idx, 1);
  if (modal && entry.onBackdropClick) modal.removeEventListener('click', entry.onBackdropClick);
  syncActiveModalState();
  if (modalStack.length === 0) setBackgroundInert(false);
  if (!skipCallback && entry.onClose) entry.onClose();
  if (modalStack.length > 0) {
    const top = modalStack[modalStack.length - 1];
    const focusables = modalFocusableNodes(top.modal);
    if (focusables.length > 0) focusables[0].focus();
    return;
  }
  if (entry.opener && document.contains(entry.opener) && typeof entry.opener.focus === 'function') {
    entry.opener.focus();
  } else if (entry.returnFocusSelector) {
    const fallback = document.querySelector(entry.returnFocusSelector);
    if (fallback && typeof fallback.focus === 'function') fallback.focus();
  }
}

export function closeAllModals(skipCallback) {
  while (modalStack.length > 0) {
    closeModal(modalStack[modalStack.length - 1].id, skipCallback);
  }
}

export function initModalKeydown() {
  if (keydownWired || typeof document === 'undefined') return;
  keydownWired = true;
  document.addEventListener('keydown', handleModalKeydown);
}

export function resetModalStateForTest() {
  closeAllModals(true);
  modalStack.length = 0;
  activeModalState = null;
  keydownWired = false;
}
