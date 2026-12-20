(function () {
  'use strict';
  try {
    const saved = localStorage.getItem('satellite-theme');
    if (saved === 'light' || saved === 'dark') {
      document.documentElement.setAttribute('data-theme', saved);
    }
  } catch (e) {}
})();
