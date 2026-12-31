// QMarket Desk application shell: theme, navigation, the portfolio selector and the
// hash router that mounts one view module at a time.

import { get, errorMessage } from './api.js';
import { h, clear, replace, errorState, loadingState, toast, prefs, segmented, uid } from './ui.js';
import { store } from './store.js';
import * as F from './fmt.js';
import { initPalette } from './palette.js';

const ROUTES = {
  '': { title: 'Overview', load: () => import('./views/overview.js') },
  data: { title: 'Data and portfolios', load: () => import('./views/data.js') },
  performance: { title: 'Performance', load: () => import('./views/performance.js') },
  risk: { title: 'Portfolio risk', load: () => import('./views/risk.js') },
  regimes: { title: 'Market regimes', load: () => import('./views/regimes.js') },
  optimize: { title: 'Optimiser', load: () => import('./views/optimize.js') },
  plan: { title: 'Goal planner', load: () => import('./views/plan.js') },
  options: { title: 'Options lab', load: () => import('./views/options.js') },
  pairs: { title: 'Pairs scanner', load: () => import('./views/pairs.js') },
  lab: { title: 'Strategy lab', load: () => import('./views/lab.js') },
  execution: { title: 'Execution planner', load: () => import('./views/execution.js') },
  arena: { title: 'Arena', load: () => import('./views/arena.js') },
  methods: { title: 'Methods', load: () => import('./views/methods.js') },
};

const main = document.getElementById('main');
const docEl = document.documentElement;

/* ---------------- Theme ---------------- */
const media = window.matchMedia('(prefers-color-scheme: dark)');
function themePref() { const t = prefs.get('qmd.theme', 'system'); return t === 'light' || t === 'dark' ? t : 'system'; }
function effectiveTheme() { const p = themePref(); return p === 'system' ? (media.matches ? 'dark' : 'light') : p; }
let themeSeg = null;
function applyTheme() {
  const p = themePref();
  if (p === 'system') docEl.removeAttribute('data-theme'); else docEl.setAttribute('data-theme', p);
  const eff = effectiveTheme();
  docEl.classList.toggle('is-dark', eff === 'dark');
  const btn = document.getElementById('theme-toggle');
  if (btn) btn.setAttribute('aria-label', eff === 'dark' ? 'Switch to light theme' : 'Switch to dark theme');
  if (themeSeg) themeSeg.set(p);
  window.dispatchEvent(new CustomEvent('qmd:theme', { detail: eff }));
}
function setTheme(p) {
  if (p === 'system') { try { localStorage.removeItem('qmd.theme'); } catch { /* ignore */ } } else prefs.set('qmd.theme', p);
  applyTheme();
}
media.addEventListener('change', () => { if (themePref() === 'system') applyTheme(); });
document.getElementById('theme-toggle').addEventListener('click', () => setTheme(effectiveTheme() === 'dark' ? 'light' : 'dark'));
themeSeg = segmented({
  label: 'Theme', hideLabel: true, small: true, value: themePref(),
  options: [{ value: 'system', label: 'System' }, { value: 'light', label: 'Light' }, { value: 'dark', label: 'Dark' }],
  onChange: (v) => setTheme(v),
});
const segBox = themeSeg.el.querySelector('.seg');
segBox.setAttribute('aria-labelledby', 'theme-pick-label');
document.getElementById('theme-seg').replaceWith(segBox);
applyTheme();

/* ---------------- Mobile navigation ---------------- */
const scrim = document.querySelector('.nav-scrim');
const menuBtn = document.querySelector('[data-action="open-nav"]');
function openNav() {
  document.body.classList.add('nav-open');
  scrim.hidden = false;
  menuBtn.setAttribute('aria-expanded', 'true');
  const first = document.querySelector('.sidebar .nav-link');
  if (first) first.focus();
}
function closeNav(focusBack) {
  if (!document.body.classList.contains('nav-open')) return;
  document.body.classList.remove('nav-open');
  scrim.hidden = true;
  menuBtn.setAttribute('aria-expanded', 'false');
  if (focusBack) menuBtn.focus();
}
menuBtn.addEventListener('click', openNav);
document.querySelectorAll('[data-action="close-nav"]').forEach((el) => el.addEventListener('click', () => closeNav(true)));
document.addEventListener('keydown', (e) => { if (e.key === 'Escape' && document.body.classList.contains('nav-open')) closeNav(true); });

/* ---------------- Workspace bar ---------------- */
const wsHost = document.getElementById('workspace');
function renderWorkspace() {
  clear(wsHost);
  const id = uid('ws');
  const sel = h('select', { class: 'select', id, 'aria-describedby': id + '-v' });
  if (!store.portfolios.length) {
    sel.appendChild(h('option', { value: '', text: 'No portfolios yet' }));
    sel.disabled = true;
  }
  for (const p of store.portfolios) sel.appendChild(h('option', { value: p.id, text: p.name }));
  if (store.activeId) sel.value = store.activeId;
  sel.addEventListener('change', () => store.setActive(sel.value));
  const p = store.active();
  wsHost.append(
    h('label', { for: id, text: 'Portfolio' }),
    sel,
    h('span', { class: 'ws-value', id: id + '-v', text: p && typeof p.value === 'number' ? `Value ${F.money(p.value)}` : '' }));
}
store.addEventListener('portfolios', renderWorkspace);
store.addEventListener('active', () => { renderWorkspace(); if (current && current.mod && current.mod.portfolioAware) remount(); });

/* ---------------- Server status ---------------- */
const statusEl = document.getElementById('server-status');
async function checkHealth() {
  try {
    const hl = await get('/api/health');
    store.health = hl;
    statusEl.className = 'server-status ok';
    replace(statusEl, h('span', { class: 'dot', 'aria-hidden': 'true' }), `Local server v${hl.version || '?'}`,
      hl.data_dir ? h('span', { class: 'status-path', title: hl.data_dir, text: `Workspace ${hl.data_dir}` }) : null);
    return true;
  } catch (e) {
    statusEl.className = 'server-status down';
    replace(statusEl, h('span', { class: 'dot', 'aria-hidden': 'true' }), 'Server not reachable');
    return false;
  }
}

/* ---------------- Router ---------------- */
let current = null;
let navSeq = 0;

function parseHash() {
  const raw = (location.hash || '#/').replace(/^#\/?/, '');
  const [path] = raw.split('?');
  const parts = path.split('/').filter(Boolean).map(decodeURIComponent);
  const name = parts[0] || '';
  return { name: ROUTES[name] ? name : null, params: parts.slice(1), raw: name };
}

function setNav(name) {
  document.querySelectorAll('.nav-link').forEach((a) => {
    if (a.dataset.route === name) a.setAttribute('aria-current', 'page'); else a.removeAttribute('aria-current');
  });
}

function unmountCurrent() {
  if (!current) return;
  try { if (current.mod && current.mod.unmount) current.mod.unmount(); } catch (e) { console.error(e); }
  current.ctrl.abort();
  current = null;
}

async function route(focus) {
  const my = ++navSeq;
  const { name, params, raw } = parseHash();
  closeNav(false);
  unmountCurrent();
  const page = h('div', { class: 'page' });
  replace(main, page);
  if (name === null) {
    setNav(null);
    document.title = 'Page not found · QMarket Desk';
    page.appendChild(h('div', { class: 'state' },
      h('p', { class: 'state-title', text: 'This page does not exist' }),
      h('p', { class: 'state-msg', text: `There is no page called "${raw}".` }),
      h('a', { class: 'btn', href: '#/', text: 'Go to the overview' })));
    return;
  }
  const r = ROUTES[name];
  setNav(name);
  document.title = `${r.title} · QMarket Desk`;
  let mod;
  try {
    mod = await r.load();
  } catch (e) {
    if (my !== navSeq) return;
    page.appendChild(errorState(e, () => route(true), 'This page could not be loaded'));
    return;
  }
  if (my !== navSeq) return;
  const ctrl = new AbortController();
  current = { mod, ctrl, name };
  const ctx = {
    store, params, signal: ctrl.signal, toast,
    navigate: (hash) => { if (location.hash === hash) route(true); else location.hash = hash; },
    setTitle: (t) => { document.title = `${t} · QMarket Desk`; },
  };
  try {
    await mod.mount(page, ctx);
  } catch (e) {
    console.error(e);
    if (my !== navSeq) return;
    replace(page, errorState(e, () => route(true), 'This page hit a problem'));
  }
  if (focus && my === navSeq) {
    const t = page.querySelector('.page-title');
    if (t) t.focus({ preventScroll: true });
    window.scrollTo(0, 0);
  }
}
function remount() { route(false); }

window.addEventListener('hashchange', () => route(true));

/* ---------------- Command palette (Ctrl+K) ---------------- */
initPalette({
  navigate: (hash) => { if (location.hash === hash || (hash === '#/' && !location.hash)) route(true); else location.hash = hash; },
  setTheme,
  effectiveTheme,
});

/* ---------------- Boot ---------------- */
async function boot() {
  const page = h('div', { class: 'page' }, loadingState('Starting QMarket Desk'));
  replace(main, page);
  const ok = await checkHealth();
  try {
    await store.init();
  } catch (e) {
    replace(page, h('div', { class: 'state state-error', role: 'alert' },
      h('p', { class: 'state-title', text: ok ? 'The workspace could not be opened' : 'Cannot reach the QMarket Desk server' }),
      ok ? h('p', { class: 'state-msg', text: errorMessage(e) }) : null,
      h('p', { class: 'state-msg', text: ok ? 'Check the terminal window where QMarket Desk is running for details, then try again.' : 'Start the program with ./qmarket_desk and keep its terminal window open, then try again.' }),
      h('button', { class: 'btn btn-primary', type: 'button', text: 'Try again', on: { click: boot } })));
    return;
  }
  renderWorkspace();
  route(false);
}
setInterval(checkHealth, 30000);
boot();
