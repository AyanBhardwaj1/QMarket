// Command palette: Ctrl+K (Cmd+K on a Mac) or "/" opens a searchable list of every page
// (read from the sidebar, so new pages appear without changes here), the saved portfolios
// and a few actions. The input is an ARIA combobox over a listbox: arrows move, Enter runs,
// Escape closes.

import { h, clear, openModal, uid } from './ui.js';
import { store } from './store.js';

/** Subsequence match with bonuses for word starts and runs; -1 when q is not a subsequence. */
export function fuzzyScore(q, text) {
  if (!q) return 0;
  const t = text.toLowerCase();
  let score = 0, ti = 0, run = 0;
  for (const ch of q.toLowerCase()) {
    if (ch === ' ') { run = 0; continue; }
    const at = t.indexOf(ch, ti);
    if (at < 0) return -1;
    const wordStart = at === 0 || /[\s\-/(]/.test(t[at - 1]);
    run = at === ti ? run + 1 : 0;
    score += 1 + (wordStart ? 4 : 0) + run * 2 - Math.min(3, at - ti) * 0.25;
    ti = at + 1;
  }
  return score - t.length * 0.01;
}

export function initPalette({ navigate, setTheme, effectiveTheme }) {
  let open = null;

  function commands() {
    const out = [];
    let group = null;  // links above the first group label have none
    for (const node of document.querySelectorAll('.sidebar .nav > *')) {
      if (node.classList.contains('nav-group-label')) { group = node.textContent.trim(); continue; }
      if (!node.classList.contains('nav-link')) continue;
      const label = (node.querySelector('span') || node).textContent.trim();
      const href = node.getAttribute('href');
      out.push({ kind: 'Page', label, hint: group, keywords: group || '', run: () => navigate(href) });
    }
    for (const p of store.portfolios) {
      const cur = p.id === store.activeId;
      out.push({ kind: 'Portfolio', label: p.name, hint: cur ? 'Active portfolio' : 'Make active', keywords: 'portfolio switch use', run: () => store.setActive(p.id), muted: cur });
    }
    const dark = effectiveTheme() === 'dark';
    out.push({ kind: 'Action', label: dark ? 'Switch to the light theme' : 'Switch to the dark theme', keywords: 'theme appearance mode', run: () => setTheme(dark ? 'light' : 'dark') });
    out.push({ kind: 'Action', label: 'Follow the system theme', keywords: 'theme appearance mode auto', run: () => setTheme('system') });
    out.push({ kind: 'Action', label: 'Import a price history (CSV)', keywords: 'data upload csv dataset', run: () => navigate('#/data') });
    out.push({ kind: 'Action', label: 'Start an Arena session', keywords: 'trade game market play', run: () => navigate('#/arena') });
    out.push({ kind: 'Action', label: 'Record a transaction', keywords: 'ledger buy sell deposit dividend trade', run: () => navigate('#/performance/ledger') });
    out.push({
      kind: 'Action', label: 'Download a backup of the workspace', keywords: 'backup export save archive tar',
      run: () => { const a = document.createElement('a'); a.href = '/api/backup'; a.download = ''; document.body.appendChild(a); a.click(); a.remove(); },
    });
    out.push({ kind: 'Action', label: 'Restore a backup', keywords: 'backup import restore archive tar', run: () => navigate('#/data/backup') });
    return out;
  }

  function show() {
    if (open) return;
    const all = commands();
    const listId = uid('pal');
    const input = h('input', {
      type: 'text', class: 'input palette-input', placeholder: 'Type a page, portfolio or action',
      role: 'combobox', 'aria-expanded': 'true', 'aria-controls': listId, 'aria-autocomplete': 'list', 'aria-label': 'Search pages, portfolios and actions',
      autocomplete: 'off', spellcheck: 'false',
    });
    const list = h('ul', { class: 'palette-list', id: listId, role: 'listbox', 'aria-label': 'Results' });
    const empty = h('p', { class: 'palette-empty muted', text: 'Nothing matches.', hidden: true });
    let items = [], active = 0;

    const run = (c) => { m.close(); setTimeout(() => c.run(), 0); };
    function setActive(i) {
      if (!items.length) { input.removeAttribute('aria-activedescendant'); return; }
      active = (i + items.length) % items.length;
      items.forEach((it, k) => it.el.setAttribute('aria-selected', String(k === active)));
      input.setAttribute('aria-activedescendant', items[active].el.id);
      items[active].el.scrollIntoView({ block: 'nearest' });
    }
    function filter() {
      const q = input.value.trim();
      const ranked = all.map((c, i) => ({ c, i, s: q ? Math.max(fuzzyScore(q, c.label), fuzzyScore(q, `${c.label} ${c.keywords || ''}`) - 2) : 0 }))
        .filter((x) => x.s >= 0)
        .sort((a, b) => (q ? b.s - a.s : 0) || a.i - b.i)
        .slice(0, 12);
      clear(list);
      items = ranked.map(({ c }, k) => {
        const el = h('li', { id: `${listId}-${k}`, role: 'option', class: ['palette-item', c.muted && 'muted'], 'aria-selected': 'false' },
          h('span', { class: 'palette-kind', text: c.kind }), h('span', { class: 'palette-label', text: c.label }), c.hint ? h('span', { class: 'palette-hint', text: c.hint }) : null);
        el.addEventListener('mousedown', (e) => e.preventDefault());  // keep focus in the input
        el.addEventListener('click', () => run(c));
        el.addEventListener('mousemove', () => { if (active !== k) setActive(k); });
        list.appendChild(el);
        return { el, c };
      });
      empty.hidden = items.length > 0;
      setActive(0);
    }
    input.addEventListener('input', filter);
    input.addEventListener('keydown', (e) => {
      if (e.key === 'ArrowDown') { e.preventDefault(); setActive(active + 1); }
      else if (e.key === 'ArrowUp') { e.preventDefault(); setActive(active - 1); }
      else if (e.key === 'Home' && !input.value) { e.preventDefault(); setActive(0); }
      else if (e.key === 'End' && !input.value) { e.preventDefault(); setActive(items.length - 1); }
      else if (e.key === 'Enter') { e.preventDefault(); if (items[active]) run(items[active].c); }
    });
    const m = openModal({
      title: 'Go to', label: 'Command palette',
      content: h('div', { class: 'palette' }, input, list, empty,
        h('p', { class: 'palette-foot muted' }, h('kbd', { text: '↑' }), ' ', h('kbd', { text: '↓' }), ' to move, ', h('kbd', { text: 'Enter' }), ' to open, ', h('kbd', { text: 'Esc' }), ' to close')),
      onClose: () => { open = null; },
    });
    m.dialog.classList.add('palette-dialog');
    open = m;
    filter();
    input.focus();
  }

  const typing = (el) => el && (el.isContentEditable || /^(input|textarea|select)$/i.test(el.tagName));
  document.addEventListener('keydown', (e) => {
    if (e.defaultPrevented) return;
    const k = e.key.toLowerCase();
    if ((k === 'k' && (e.ctrlKey || e.metaKey) && !e.altKey && !e.shiftKey) || (e.key === '/' && !e.ctrlKey && !e.metaKey && !e.altKey && !typing(e.target) && !document.querySelector('dialog[open]'))) {
      e.preventDefault();
      if (open) open.close(); else show();
    }
  });
  const btn = document.getElementById('palette-btn');
  if (btn) btn.addEventListener('click', show);
  return { show };
}
