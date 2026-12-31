// Applies the stored theme before the stylesheet paints, so the page never
// flashes the wrong colours. Loaded as a classic blocking script in <head>.
(function () {
  try {
    // prefs stores JSON ("dark", with the quotes); accept the bare form too.
    var t = localStorage.getItem('qmd.theme');
    try { t = JSON.parse(t); } catch (e) { /* bare value */ }
    if (t === 'light' || t === 'dark') document.documentElement.setAttribute('data-theme', t);
  } catch (e) { /* storage unavailable: follow the system setting */ }
})();
