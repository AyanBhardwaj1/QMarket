// Small DOM helpers: an element builder, form fields with validation, tables,
// loading/error/empty states, toasts and modals. Text is always set through text
// nodes, never parsed as HTML, so server-provided strings are safe to pass in.

import { isAbort, errorMessage } from './api.js';

const SVGNS = 'http://www.w3.org/2000/svg';

/**
 * Build an element. `props` may hold: class, text, style (object), dataset (object),
 * on (object of event handlers), attrs (object), and any DOM property or attribute.
 * Children may be nodes, strings (inserted as text), numbers, arrays, null or false.
 */
export function h(tag, props, ...children) {
  const el = document.createElement(tag);
  if (props) applyProps(el, props);
  append(el, children);
  return el;
}

/** Build an SVG element (attributes only). */
export function svg(tag, attrs, ...children) {
  const el = document.createElementNS(SVGNS, tag);
  if (attrs) {
    for (const [k, v] of Object.entries(attrs)) {
      if (v === null || v === undefined || v === false) continue;
      if (k === 'class') el.setAttribute('class', Array.isArray(v) ? v.filter(Boolean).join(' ') : v);
      else if (k === 'text') el.textContent = v;
      else if (k === 'style' && typeof v === 'object') Object.assign(el.style, v);
      else if (k === 'on') for (const [ev, fn] of Object.entries(v)) el.addEventListener(ev, fn);
      else el.setAttribute(k, String(v));
    }
  }
  append(el, children);
  return el;
}

function applyProps(el, props) {
  for (const [k, v] of Object.entries(props)) {
    if (v === null || v === undefined) continue;
    switch (k) {
      case 'class':
        el.className = Array.isArray(v) ? v.filter(Boolean).join(' ') : v;
        break;
      case 'text': el.textContent = v; break;
      case 'style':
        if (typeof v === 'string') el.setAttribute('style', v); else Object.assign(el.style, v);
        break;
      case 'dataset': Object.assign(el.dataset, v); break;
      case 'on': for (const [ev, fn] of Object.entries(v)) if (fn) el.addEventListener(ev, fn); break;
      case 'attrs': for (const [a, av] of Object.entries(v)) if (av !== null && av !== undefined && av !== false) el.setAttribute(a, av === true ? '' : String(av)); break;
      case 'for': el.htmlFor = v; break;
      default:
        if (k.startsWith('aria-') || k.startsWith('data-') || k === 'role') el.setAttribute(k, String(v));
        else if (k in el) {
          try { el[k] = v; } catch { el.setAttribute(k, String(v)); }
        } else if (v !== false) el.setAttribute(k, v === true ? '' : String(v));
    }
  }
}

export function append(el, children) {
  for (const c of children.flat(Infinity)) {
    if (c === null || c === undefined || c === false || c === true) continue;
    el.appendChild(c instanceof Node ? c : document.createTextNode(String(c)));
  }
  return el;
}

export function clear(el) { while (el.firstChild) el.removeChild(el.firstChild); return el; }
export function replace(el, ...children) { clear(el); return append(el, children); }

let uidCounter = 0;
export const uid = (p = 'id') => `${p}-${++uidCounter}`;

/* ---------------- Icons ---------------- */
const ICONS = {
  check: 'M5 12.5l4.5 4.5L19 7.5',
  x: 'M6.5 6.5l11 11M17.5 6.5l-11 11',
  alert: 'M12 4l9 16H3L12 4zM12 10v4.5M12 17.3v.2',
  info: 'M12 21a9 9 0 100-18 9 9 0 000 18zM12 11v5.5M12 7.8v.2',
  minus: 'M6 12h12',
  plus: 'M12 6v12M6 12h12',
  trash: 'M5 7h14M10 7V5h4v2M7 7l1 12h8l1-12',
  upload: 'M12 16V5M7.5 9.5L12 5l4.5 4.5M5 19h14',
  download: 'M12 5v11M7.5 11.5L12 16l4.5-4.5M5 19h14',
  arrowRight: 'M5 12h14M13 6l6 6-6 6',
  arrowLeft: 'M19 12H5M11 6l-6 6 6 6',
  play: 'M8 5.5v13l10-6.5-10-6.5z',
  pause: 'M8.5 5.5v13M15.5 5.5v13',
  refresh: 'M19.5 8.5A8 8 0 104 13M19.5 4v4.5H15',
  keyboard: 'M3.5 7h17v10h-17zM7 10.5h.1M10.5 10.5h.1M14 10.5h.1M17 10.5h.1M8 14h8',
  flag: 'M6 20V4.5M6 5h11l-2 4 2 4H6',
  edit: 'M4 20h4l10.5-10.5-4-4L4 16v4zM13.5 6.5l4 4',
  stop: 'M7 7h10v10H7z',
  sparkle: 'M12 4l1.8 5.2L19 11l-5.2 1.8L12 18l-1.8-5.2L5 11l5.2-1.8L12 4z',
  beaker: 'M9 3.5h6M10 3.5v6l-5 9a1.5 1.5 0 001.3 2h11.4a1.5 1.5 0 001.3-2l-5-9v-6',
  file: 'M7 3.5h7l4 4v13H7zM14 3.5v4h4',
  wifiOff: 'M3 3l18 18M8.5 16.5a5 5 0 017 0M5 12.5a10 10 0 015-2.7M19 12.5a10 10 0 00-3-2M12 20v.1',
  chart: 'M4 19.5h16M6 16l4-5 3.5 3 5-7',
  ledger: 'M6 3.5h12v17H6zM9 8h6M9 12h6M9 16h3',
};
export function icon(name, cls) {
  const s = svg('svg', { viewBox: '0 0 24 24', 'aria-hidden': 'true', class: cls, focusable: 'false' });
  s.appendChild(svg('path', { d: ICONS[name] || ICONS.info }));
  return s;
}

/* ---------------- Status words, badges ---------------- */
/** Status with an icon and a word, never colour alone. kind: good | warn | bad | neutral. */
export function status(kind, word) {
  const ic = kind === 'good' ? 'check' : kind === 'bad' ? 'x' : kind === 'warn' ? 'alert' : 'info';
  return h('span', { class: `status status-${kind}` }, icon(ic), h('span', { text: word }));
}
export function syntheticBadge() {
  return h('span', {
    class: 'badge badge-synth',
    title: 'These prices come from a statistical model, not from a real market.',
  }, icon('beaker'), 'Synthetic demo data');
}
export function badge(text, cls = '') { return h('span', { class: `badge ${cls}`, text }); }
export function tag(text, muted) { return h('span', { class: ['tag', muted && 'tag-muted'], text }); }
export function means(...content) { return h('p', { class: 'means' }, ...content); }
export function callout(kind, title, ...body) {
  const ic = kind === 'warn' ? 'alert' : kind === 'bad' ? 'x' : kind === 'good' ? 'check' : 'info';
  return h('div', { class: `callout callout-${kind}`, role: kind === 'bad' ? 'alert' : null }, icon(ic),
    h('div', null, title ? h('div', { class: 'callout-title', text: title }) : null, ...body));
}

/** A headline number tile. */
export function stat({ label, value, sub, means: m, tone, plain, small, id }) {
  return h('div', { class: ['stat', tone && `tone-${tone}`, plain && 'stat-plain'], id },
    h('div', { class: 'stat-label', text: label }),
    h('div', { class: ['stat-value', small && 'small'], text: value }),
    sub ? h('div', { class: 'stat-sub' }, sub) : null,
    m ? h('div', { class: 'stat-means' }, m) : null);
}

export function card({ title, sub, actions, cls, id, body = [] } = {}) {
  const head = (title || actions) ? h('div', { class: 'card-head' },
    h('div', null, title ? h('h2', { class: 'card-title', text: title }) : null, sub ? h('p', { class: 'card-sub' }, sub) : null),
    actions ? h('div', { class: 'row' }, actions) : null) : null;
  return h('section', { class: ['card', cls], id }, head, ...body);
}

export function pageHead({ title, sub, meta = [], actions }) {
  return h('header', { class: 'page-head' },
    h('div', { class: 'page-head-text' },
      h('h1', { class: 'page-title', text: title, tabIndex: -1 }),
      sub ? h('p', { class: 'page-sub' }, sub) : null,
      meta.filter(Boolean).length ? h('div', { class: 'page-meta' }, meta) : null),
    actions ? h('div', { class: 'page-actions' }, actions) : null);
}

export function button(label, { kind = '', onClick, type = 'button', iconName, title, disabled, cls, attrs } = {}) {
  return h('button', {
    class: ['btn', kind && `btn-${kind}`, cls], type, title, disabled: !!disabled, attrs,
    on: onClick ? { click: onClick } : null,
  }, iconName ? icon(iconName) : null, label ? h('span', { text: label }) : null);
}

/** Set a button into a busy state while a promise runs. */
export async function busy(btn, fn) {
  const prev = btn.disabled;
  btn.disabled = true;
  const sp = h('span', { class: 'spinner', 'aria-hidden': 'true' });
  btn.prepend(sp);
  btn.setAttribute('aria-busy', 'true');
  try { return await fn(); } finally { sp.remove(); btn.disabled = prev; btn.removeAttribute('aria-busy'); }
}

/* ---------------- Form fields ---------------- */
function fieldShell({ id, label, hint, wide, labelExtra }) {
  const err = h('div', { class: 'field-error', id: id + '-err' }, icon('alert'), h('span'));
  const hintEl = hint ? h('div', { class: 'field-hint', id: id + '-hint' }, hint) : null;
  const lab = h('label', { class: 'field-label', for: id }, h('span', { text: label }), labelExtra || null);
  const el = h('div', { class: ['field', wide && 'field-wide'] });
  return { el, err, hintEl, lab };
}
function wireError(f, input, errEl) {
  f.setError = (msg) => {
    f.el.classList.toggle('invalid', !!msg);
    errEl.lastChild.textContent = msg || '';
    if (msg) input.setAttribute('aria-invalid', 'true'); else input.removeAttribute('aria-invalid');
    const ids = [f.hintId, msg ? errEl.id : null].filter(Boolean).join(' ');
    if (ids) input.setAttribute('aria-describedby', ids); else input.removeAttribute('aria-describedby');
  };
}

/**
 * Numeric input. With `percent: true` the user types percent and value() returns a fraction.
 * Returns { el, input, value(), set(v), validate(), setError(msg) }.
 */
export function numberField({ label, value, min, max, step = 'any', unit, hint, percent = false, integer = false,
  optional = false, wide = false, placeholder, onInput, id: givenId, describe }) {
  const id = givenId || uid('num');
  const s = fieldShell({ id, label, hint, wide });
  const input = h('input', {
    class: 'input', id, type: 'number', inputMode: integer ? 'numeric' : 'decimal', step: String(step), placeholder: placeholder || '',
    autocomplete: 'off',
  });
  if (min !== undefined) input.min = String(percent ? round(min * 100) : min);
  if (max !== undefined) input.max = String(percent ? round(max * 100) : max);
  const wrap = h('div', { class: ['input-wrap', unit && 'has-unit'] }, input, unit ? h('span', { class: 'input-unit', text: unit, 'aria-hidden': 'true' }) : null);
  append(s.el, [s.lab, wrap, s.hintEl, s.err]);
  const f = { el: s.el, input, hintId: s.hintEl ? s.hintEl.id : null, label };
  wireError(f, input, s.err);
  if (f.hintId) input.setAttribute('aria-describedby', f.hintId);
  f.raw = () => input.value.trim();
  f.value = () => {
    const r = f.raw();
    if (r === '') return null;
    const n = Number(r);
    if (!Number.isFinite(n)) return NaN;
    return percent ? n / 100 : n;
  };
  f.set = (v) => { input.value = v === null || v === undefined ? '' : String(percent ? round(v * 100) : v); };
  f.validate = () => {
    const v = f.value();
    let msg = null;
    const shown = (x) => (percent ? `${round(x * 100)}%` : String(x));
    if (v === null) { if (!optional) msg = `Enter ${describe || label.toLowerCase()}.`; }
    else if (Number.isNaN(v)) msg = `${label} must be a number.`;
    else if (integer && !Number.isInteger(percent ? v * 100 : v)) msg = `${label} must be a whole number.`;
    else if (min !== undefined && v < min - 1e-12) msg = `${label} must be at least ${shown(min)}.`;
    else if (max !== undefined && v > max + 1e-12) msg = `${label} must be at most ${shown(max)}.`;
    f.setError(msg);
    return msg;
  };
  input.addEventListener('input', () => { if (f.el.classList.contains('invalid')) f.validate(); onInput && onInput(f); });
  input.addEventListener('blur', () => { if (input.value !== '') f.validate(); });
  f.set(value);
  return f;
}
function round(x) { return Math.round(x * 1e8) / 1e8; }

export function textField({ label, value = '', hint, maxLength = 120, required = true, wide, placeholder, onInput, id: givenId, autocomplete = 'off' }) {
  const id = givenId || uid('txt');
  const s = fieldShell({ id, label, hint, wide });
  const input = h('input', { class: 'input', id, type: 'text', maxLength, placeholder: placeholder || '', autocomplete, spellcheck: false });
  append(s.el, [s.lab, input, s.hintEl, s.err]);
  const f = { el: s.el, input, hintId: s.hintEl ? s.hintEl.id : null, label };
  wireError(f, input, s.err);
  if (f.hintId) input.setAttribute('aria-describedby', f.hintId);
  f.value = () => input.value.trim();
  f.set = (v) => { input.value = v ?? ''; };
  f.validate = () => {
    const msg = required && !f.value() ? `Enter ${label.toLowerCase()}.` : null;
    f.setError(msg);
    return msg;
  };
  input.addEventListener('input', () => { if (f.el.classList.contains('invalid')) f.validate(); onInput && onInput(f); });
  f.set(value);
  return f;
}

/** options: [{value, label}] or [{group, options: [...]}] */
export function selectField({ label, options, value, hint, wide, onChange, id: givenId, small }) {
  const id = givenId || uid('sel');
  const s = fieldShell({ id, label, hint, wide });
  const sel = h('select', { class: ['select', small && 'select-sm'], id });
  const f = { el: s.el, input: sel, hintId: s.hintEl ? s.hintEl.id : null, label };
  f.setOptions = (opts, keep) => {
    const cur = keep ?? sel.value;
    clear(sel);
    for (const o of opts) {
      if (o.group) {
        const g = h('optgroup', { label: o.group });
        for (const oo of o.options) g.appendChild(h('option', { value: String(oo.value), text: oo.label, disabled: !!oo.disabled }));
        sel.appendChild(g);
      } else sel.appendChild(h('option', { value: String(o.value), text: o.label, disabled: !!o.disabled }));
    }
    if (cur !== undefined && cur !== null && [...sel.options].some((o) => o.value === String(cur))) sel.value = String(cur);
  };
  f.setOptions(options, value);
  append(s.el, [s.lab, sel, s.hintEl, s.err]);
  wireError(f, sel, s.err);
  if (f.hintId) sel.setAttribute('aria-describedby', f.hintId);
  f.value = () => sel.value;
  f.set = (v) => { sel.value = String(v); };
  f.validate = () => { f.setError(null); return null; };
  if (onChange) sel.addEventListener('change', () => onChange(sel.value, f));
  return f;
}

/** Segmented control backed by radio inputs. options: [{value, label, disabled, cls}] */
export function segmented({ label, options, value, onChange, small, full, cls, name, hideLabel }) {
  const nm = name || uid('seg');
  const legendId = uid('legend');
  const box = h('div', { class: ['seg', small && 'seg-sm', full && 'seg-full', cls], role: 'radiogroup', 'aria-labelledby': legendId });
  const inputs = [];
  for (const o of options) {
    const inp = h('input', { type: 'radio', name: nm, value: String(o.value), checked: String(o.value) === String(value), disabled: !!o.disabled });
    inputs.push(inp);
    box.appendChild(h('label', { title: o.title || null }, inp, h('span', { class: o.cls || null, text: o.label })));
  }
  const el = h('div', { class: 'field' },
    h('span', { class: ['field-label', hideLabel && 'visually-hidden'], id: legendId, text: label }), box);
  const f = { el, inputs, label };
  f.value = () => { const c = inputs.find((i) => i.checked); return c ? c.value : null; };
  f.set = (v) => { for (const i of inputs) i.checked = i.value === String(v); };
  f.setDisabled = (v, dis) => { const i = inputs.find((x) => x.value === String(v)); if (i) i.disabled = dis; };
  f.validate = () => null;
  box.addEventListener('change', () => onChange && onChange(f.value(), f));
  return f;
}

export function checkbox({ label, checked, hint, onChange, value }) {
  const inp = h('input', { type: 'checkbox', checked: !!checked, value: value ?? '' });
  const el = h('label', { class: 'check' }, inp, h('span', null, label, hint ? h('span', { class: 'check-hint', text: hint }) : null));
  if (onChange) inp.addEventListener('change', () => onChange(inp.checked));
  return { el, input: inp, value: () => inp.checked, set: (v) => { inp.checked = !!v; } };
}

export function toggleSwitch({ label, checked, hint, onChange }) {
  const inp = h('input', { type: 'checkbox', checked: !!checked, role: 'switch' });
  const el = h('label', { class: 'switch' }, inp, h('span', { class: 'track', 'aria-hidden': 'true' }),
    h('span', { class: 'switch-text' }, h('span', { text: label }), hint ? h('small', { text: hint }) : null));
  if (onChange) inp.addEventListener('change', () => onChange(inp.checked));
  return { el, input: inp, value: () => inp.checked, set: (v) => { inp.checked = !!v; } };
}

export function rangeField({ label, min, max, step, value, format = (v) => String(v), hint, onInput }) {
  const id = uid('rng');
  const out = h('output', { class: 'field-value', for: id, text: format(value) });
  const s = fieldShell({ id, label, hint, labelExtra: out });
  const input = h('input', { class: 'range', type: 'range', id, min: String(min), max: String(max), step: String(step), value: String(value) });
  append(s.el, [s.lab, input, s.hintEl]);
  input.addEventListener('input', () => { out.textContent = format(Number(input.value)); onInput && onInput(Number(input.value)); });
  return { el: s.el, input, value: () => Number(input.value), set: (v) => { input.value = String(v); out.textContent = format(Number(v)); }, validate: () => null };
}

/** Validate fields in order; focus the first invalid one. Returns true when all pass. */
export function validateAll(fields) {
  let first = null;
  for (const f of fields) {
    if (!f || !f.validate) continue;
    const msg = f.validate();
    if (msg && !first) first = f;
  }
  if (first && first.input) first.input.focus();
  return !first;
}

/** Toggle chips (multi-select). items: [{value, label, swatchCls}] */
export function chips({ label, items, selected = [], onChange, hideLabel }) {
  const set = new Set(selected.map(String));
  const lid = uid('chips');
  const box = h('div', { class: 'chips', role: 'group', 'aria-labelledby': lid });
  const btns = items.map((it) => {
    const b = h('button', { type: 'button', class: 'chip', 'aria-pressed': String(set.has(String(it.value))) },
      it.swatchCls ? h('span', { class: `swatch ${it.swatchCls}`, 'aria-hidden': 'true' }) : null, it.label);
    b.addEventListener('click', () => {
      const v = String(it.value);
      if (set.has(v)) set.delete(v); else set.add(v);
      b.setAttribute('aria-pressed', String(set.has(v)));
      onChange && onChange([...set]);
    });
    box.appendChild(b);
    return b;
  });
  const el = h('div', { class: 'field' }, h('span', { class: ['field-label', hideLabel && 'visually-hidden'], id: lid, text: label }), box);
  return {
    el, value: () => items.map((i) => String(i.value)).filter((v) => set.has(v)),
    set: (vals) => { set.clear(); vals.forEach((v) => set.add(String(v))); items.forEach((it, i) => btns[i].setAttribute('aria-pressed', String(set.has(String(it.value))))); },
  };
}

/* ---------------- Tables ---------------- */
/**
 * columns: [{ key, label, num: bool, format(v,row), render(row) -> Node|string, cls, title, sub(row) }]
 * opts: { rows, caption, rowKey, onRowClick, selectedKey, highlight(row), compact, empty, rowLabel(row) }
 */
/* A scroll container is a keyboard stop, and a named region, only while its content
   overflows it: tables that fit add no tab stops, and ones that scroll on a narrow
   screen can be scrolled with the arrow keys. */
const scrollWatch = typeof ResizeObserver === 'function' ? new ResizeObserver((entries) => {
  for (const { target: el } of entries) {
    if (!el.isConnected) { scrollWatch.unobserve(el); continue; }
    const over = el.scrollWidth > el.clientWidth + 1 || el.scrollHeight > el.clientHeight + 1;
    if (el.dataset.alwaysFocus) continue;
    if (over && !el.hasAttribute('tabindex')) {
      el.tabIndex = 0;
      el.setAttribute('role', 'region');
      el.setAttribute('aria-label', regionName(el));
    } else if (!over && el.hasAttribute('tabindex')) {
      el.removeAttribute('tabindex');
      el.removeAttribute('role');
      el.removeAttribute('aria-label');
    }
  }
}) : null;
// Landmark names must be unique: the caption, else the card's title, numbered if taken.
function regionName(el) {
  const cap = el.querySelector('caption');
  const card = el.closest('.card, section');
  const title = card && card.querySelector('.card-title, h2, h3');
  const base = (cap && cap.textContent.trim()) || (title && title.textContent.trim() ? `${title.textContent.trim()} table` : 'Table');
  const taken = new Set([...document.querySelectorAll('[role=region][aria-label]')].filter((x) => x !== el).map((x) => x.getAttribute('aria-label')));
  let name = base;
  for (let k = 2; taken.has(name); k++) name = `${base} ${k}`;
  return name;
}
/** Watch a scroll container so it is focusable exactly while it overflows. */
export function scrollable(el) {
  if (scrollWatch) { scrollWatch.observe(el); const t = el.firstElementChild; if (t) scrollWatch.observe(t); }
  return el;
}

export function table(columns, rows, opts = {}) {
  const thead = h('thead', null, h('tr', null, columns.map((c) =>
    h('th', { class: c.num ? 'num' : null, scope: 'col', title: c.title || null, text: c.label }))));
  const tbody = h('tbody');
  if (!rows.length) {
    tbody.appendChild(h('tr', null, h('td', { colSpan: columns.length, class: 'muted', text: opts.empty || 'Nothing to show yet.' })));
  }
  for (const row of rows) {
    const key = opts.rowKey ? opts.rowKey(row) : null;
    const tr = h('tr', {
      class: [opts.onRowClick && 'clickable', key !== null && key === opts.selectedKey && 'selected', opts.highlight && opts.highlight(row) && 'highlight'],
    });
    for (const c of columns) {
      let content;
      if (c.render) content = c.render(row);
      else {
        const v = row[c.key];
        content = c.format ? c.format(v, row) : (v === null || v === undefined ? '\u2014' : String(v));
      }
      const td = h('td', { class: [c.num && 'num', c.cls] }, content, c.sub ? h('span', { class: 'cell-sub' }, c.sub(row)) : null);
      tr.appendChild(td);
    }
    if (opts.onRowClick) {
      tr.tabIndex = 0;
      if (opts.rowLabel) tr.setAttribute('aria-label', opts.rowLabel(row));
      tr.addEventListener('click', (e) => { if (e.target.closest('button, a, input, select')) return; opts.onRowClick(row, tr); });
      tr.addEventListener('keydown', (e) => { if ((e.key === 'Enter' || e.key === ' ') && e.target === tr) { e.preventDefault(); opts.onRowClick(row, tr); } });
    }
    tbody.appendChild(tr);
  }
  const t = h('table', { class: ['table', opts.compact && 'table-compact', opts.cls] },
    opts.caption ? h('caption', { text: opts.caption }) : null, thead, tbody);
  const wrap = h('div', { class: 'table-wrap', tabIndex: opts.scrollFocus ? 0 : null }, t);
  if (opts.scrollFocus) wrap.dataset.alwaysFocus = '1';
  return scrollable(wrap);
}

/* ---------------- States ---------------- */
export function loadingState(msg = 'Loading', compact) {
  return h('div', { class: ['state', 'state-loading', compact && 'state-compact'], role: 'status' },
    h('span', { class: 'spinner', 'aria-hidden': 'true' }), h('p', { class: 'state-title', text: msg }));
}
export function errorState(err, onRetry, title = 'This could not be loaded') {
  return h('div', { class: 'state state-error', role: 'alert' }, icon('alert', 'state-icon'),
    h('p', { class: 'state-title', text: title }),
    h('p', { class: 'state-msg', text: errorMessage(err) }),
    onRetry ? button('Try again', { onClick: onRetry, iconName: 'refresh' }) : null);
}
export function emptyState({ title, message, action, iconName = 'chart', compact }) {
  return h('div', { class: ['state', compact && 'state-compact'] }, icon(iconName, 'state-icon'),
    h('p', { class: 'state-title', text: title }),
    message ? h('p', { class: 'state-msg' }, message) : null, action || null);
}

/**
 * A panel that loads data and renders it. Keeps the previous render visible (faded)
 * while a refresh runs, and cancels superseded requests.
 * opts: { load(signal) -> Promise, render(data, el), loadingText, errorTitle, isEmpty(data), empty: {...} }
 */
export function asyncPanel(opts) {
  const el = h('div', { class: 'async-panel' });
  const statusEl = opts.statusEl || null;
  let ctrl = null;
  let hasContent = false;
  let seq = 0;
  const panel = {
    el, data: null,
    async reload(extra) {
      const my = ++seq;
      if (ctrl) ctrl.abort();
      ctrl = new AbortController();
      const signal = ctrl.signal;
      if (hasContent) {
        el.classList.add('is-stale');
        el.setAttribute('aria-busy', 'true');
        if (statusEl) replace(statusEl, h('span', { class: 'spinner', 'aria-hidden': 'true' }), 'Updating');
      } else {
        replace(el, loadingState(opts.loadingText || 'Computing'));
      }
      try {
        const data = await opts.load(signal, extra);
        if (my !== seq) return;
        panel.data = data;
        el.classList.remove('is-stale');
        el.removeAttribute('aria-busy');
        if (statusEl) clear(statusEl);
        clear(el);
        if (opts.isEmpty && opts.isEmpty(data)) { el.appendChild(emptyState(opts.empty)); hasContent = false; return; }
        opts.render(data, el);
        hasContent = true;
      } catch (e) {
        if (isAbort(e) || my !== seq) return;
        el.classList.remove('is-stale');
        el.removeAttribute('aria-busy');
        if (statusEl) clear(statusEl);
        hasContent = false;
        replace(el, errorState(e, () => panel.reload(extra), opts.errorTitle));
        if (opts.onError) opts.onError(e);
      }
    },
    abort() { if (ctrl) ctrl.abort(); },
  };
  return panel;
}

/* ---------------- Toasts ---------------- */
export function toast(message, kind = 'info', timeout = 5000) {
  const host = document.getElementById('toasts');
  if (!host) return;
  const ic = kind === 'good' ? 'check' : kind === 'bad' ? 'x' : kind === 'warn' ? 'alert' : 'info';
  const close = h('button', { class: 'toast-close', type: 'button', 'aria-label': 'Dismiss' }, icon('x'));
  const t = h('div', { class: `toast toast-${kind}`, role: kind === 'bad' ? 'alert' : 'status' }, icon(ic), h('div', { class: 'toast-msg', text: message }), close);
  const remove = () => t.remove();
  close.addEventListener('click', remove);
  host.appendChild(t);
  while (host.children.length > 4) host.firstChild.remove();
  if (timeout) setTimeout(remove, timeout);
}

/* ---------------- Modal ---------------- */
/** Opens a <dialog>. Returns { close(), dialog, body }. */
export function openModal({ title, content, actions = [], wide, onClose, dismissible = true, label }) {
  const titleId = uid('dlg');
  const closeBtn = dismissible ? h('button', { class: 'icon-btn', type: 'button', 'aria-label': 'Close' }, icon('x')) : null;
  const body = h('div', { class: 'modal-body' }, content);
  const dlg = h('dialog', { class: ['modal', wide && 'wide'], 'aria-labelledby': titleId },
    h('div', { class: 'modal-inner' },
      h('div', { class: 'modal-head' }, h('h2', { class: 'modal-title', id: titleId, text: title }), closeBtn),
      body,
      actions.length ? h('div', { class: 'modal-foot' }, actions) : null));
  if (label) dlg.setAttribute('aria-label', label);
  let closed = false;
  const close = (result) => {
    if (closed) return;
    closed = true;
    if (dlg.open) dlg.close();
    dlg.remove();
    onClose && onClose(result);
  };
  if (closeBtn) closeBtn.addEventListener('click', () => close());
  dlg.addEventListener('cancel', (e) => { if (!dismissible) e.preventDefault(); else { e.preventDefault(); close(); } });
  document.body.appendChild(dlg);
  dlg.showModal();
  return { close, dialog: dlg, body };
}

/** Confirmation dialog. Resolves true when confirmed. */
export function confirmDialog({ title, message, confirmLabel = 'Confirm', danger }) {
  return new Promise((resolve) => {
    let result = false;
    const ok = button(confirmLabel, { kind: danger ? 'danger' : 'primary', onClick: () => { result = true; m.close(); } });
    const cancel = button('Cancel', { onClick: () => m.close() });
    const m = openModal({ title, content: h('p', { class: 'means', text: message }), actions: [cancel, ok], onClose: () => resolve(result) });
    ok.focus();
  });
}

/* ---------------- Misc ---------------- */
export function debounce(fn, ms = 250) {
  let t = null;
  const d = (...args) => { clearTimeout(t); t = setTimeout(() => fn(...args), ms); };
  d.cancel = () => clearTimeout(t);
  return d;
}

/** Tabs bound to hash sub-routes or callbacks. items: [{id, label, href}] */
export function tabs(items, activeId, onSelect) {
  const bar = h('div', { class: 'tabs', role: 'tablist' });
  for (const it of items) {
    const a = h(it.href ? 'a' : 'button', {
      class: 'tab', role: 'tab', 'aria-selected': String(it.id === activeId), href: it.href || null, type: it.href ? null : 'button',
      id: 'tab-' + it.id, text: it.label, tabIndex: it.id === activeId ? 0 : -1,
    });
    if (onSelect) a.addEventListener('click', (e) => { if (!it.href) { e.preventDefault(); onSelect(it.id); } });
    bar.appendChild(a);
  }
  bar.addEventListener('keydown', (e) => {
    if (e.key !== 'ArrowRight' && e.key !== 'ArrowLeft') return;
    const all = [...bar.querySelectorAll('.tab')];
    const i = all.indexOf(document.activeElement);
    if (i < 0) return;
    const n = all[(i + (e.key === 'ArrowRight' ? 1 : all.length - 1)) % all.length];
    n.focus();
    n.click();
  });
  return bar;
}

export function kv(rows) {
  return h('dl', { class: 'kv' }, rows.map(([k, v]) => [h('dt', { text: k }), h('dd', null, v)]));
}

export const prefs = {
  get(key, fallback) { try { const v = localStorage.getItem(key); return v === null ? fallback : JSON.parse(v); } catch { return fallback; } },
  set(key, value) { try { localStorage.setItem(key, JSON.stringify(value)); } catch { /* storage full or blocked */ } },
};
