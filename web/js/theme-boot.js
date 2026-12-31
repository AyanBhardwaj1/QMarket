// Applies the stored theme before the stylesheet paints, so the page never
// flashes the wrong colours. Loaded as a classic blocking script in <head>.
(function () {
  try {
    var t = localStorage.getItem('qmd.theme');
    if (t === 'light' || t === 'dark') document.documentElement.setAttribute('data-theme', t);
  } catch (e) { /* storage unavailable: follow the system setting */ }
})();
