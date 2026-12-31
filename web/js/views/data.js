// Data and portfolios: datasets, CSV import, a price preview, and the portfolio editor.

import { post, put, del, errorMessage } from '../api.js';
import {
  h, clear, replace, pageHead, card, button, icon, table, status, callout, stat, busy, toast,
  numberField, textField, selectField, chips, segmented, validateAll, confirmDialog, loadingState, errorState,
  emptyState, syntheticBadge, badge, uid,
} from '../ui.js';
import { lineChart } from '../charts.js';
import { lastPrices, ASSET_CLASS_LABELS } from '../store.js';
import * as F from '../fmt.js';
import { sectionHead } from './common.js';
import { backupSection } from './backup.js';

const MAX_FILE_MB = 25;
let cleanup = [];

export function unmount() { cleanup.forEach((f) => f()); cleanup = []; }

export async function mount(page, ctx) {
  const { store } = ctx;
  page.appendChild(pageHead({
    title: 'Data and portfolios',
    sub: 'The price histories you can analyse and the portfolios built from them. Everything is saved in your local workspace folder.',
  }));

  const pfSection = h('section', { class: 'section', id: 'portfolios', style: { marginTop: 0 } });
  const dsSection = h('section', { class: 'section', id: 'datasets' });
  const importSection = h('section', { class: 'section', id: 'import' });
  page.append(pfSection, dsSection, importSection, backupSection());

  const editor = portfolioEditor(ctx);
  pfSection.append(sectionHead('Portfolios', 'Holdings are share counts priced at the latest close of their dataset. The active portfolio is used across the app.'), editor.el);

  const preview = datasetPreview(ctx);
  const dsTable = h('div');
  dsSection.append(sectionHead('Datasets', 'Each dataset is a set of daily closing prices on shared dates.'),
    h('div', { class: 'stack' }, card({ body: [dsTable] }), preview.el));

  function renderDatasets() {
    replace(dsTable, table([
      {
        key: 'name', label: 'Name', render: (d) => h('div', null, h('div', { style: { fontWeight: 600 }, text: d.name }),
          d.synthetic ? h('div', { class: 'mt-8' }, syntheticBadge()) : null),
      },
      { key: 'symbols', label: 'Symbols', num: true, format: (v) => F.int((v || []).length) },
      { key: 'start', label: 'Range', render: (d) => `${F.date(d.start)} to ${F.date(d.end)}`, cls: 'nowrap' },
      { key: 'n_obs', label: 'Days', num: true, format: F.int },
      { key: 'source', label: 'Source', format: (v) => (v === 'demo' ? 'Built in' : 'Imported') },
      {
        key: 'id', label: 'Actions', render: (d) => h('div', { class: 'row', style: { flexWrap: 'nowrap' } },
          button('Preview', { cls: 'row-btn', onClick: () => { preview.show(d.id); preview.el.scrollIntoView({ behavior: 'smooth', block: 'start' }); } }),
          d.id !== 'demo' ? button('Delete', {
            cls: 'row-btn', kind: 'danger', attrs: { 'aria-label': `Delete dataset ${d.name}` },
            onClick: async (e) => {
              const ok = await confirmDialog({ title: 'Delete this dataset?', message: `"${d.name}" will be removed from your workspace. Portfolios that use it must be deleted first.`, confirmLabel: 'Delete dataset', danger: true });
              if (!ok) return;
              await busy(e.currentTarget, async () => {
                try {
                  await del('/api/datasets/' + encodeURIComponent(d.id));
                  store.forgetDataset(d.id);
                  await store.refreshDatasets();
                  toast(`Deleted "${d.name}".`, 'good');
                } catch (err) { toast(errorMessage(err), 'bad', 8000); }
              });
            },
          }) : null),
      },
    ], store.datasets, { empty: 'No datasets yet. Import a CSV file below.' }));
  }
  renderDatasets();
  const onDs = () => { renderDatasets(); preview.refreshList(); editor.refreshDatasets(); };
  store.addEventListener('datasets', onDs);
  cleanup.push(() => store.removeEventListener('datasets', onDs));

  importSection.append(sectionHead('Import prices from a CSV file', 'Exports from brokers and data sites work as they are. Nothing leaves this computer.'),
    importer(ctx, (dsId) => { preview.show(dsId); editor.newFor(dsId); pfSection.scrollIntoView({ behavior: 'smooth' }); }));

  preview.show(store.activeDatasetId());
  if (ctx.params[0] === 'new') editor.newFor(store.activeDatasetId());
  if (ctx.params[0] === 'backup') anchorTo(page, page.querySelector('#backup'));
}

// Keeps a deep-linked section in view while the content above it loads, for
// up to two seconds or until the user scrolls, clicks or types.
function anchorTo(page, el) {
  if (!el) return;
  const go = () => el.scrollIntoView({ block: 'start' });
  const ro = new ResizeObserver(go);
  const kinds = ['wheel', 'touchstart', 'keydown', 'pointerdown'];
  const stop = () => { ro.disconnect(); kinds.forEach((k) => removeEventListener(k, stop, true)); };
  kinds.forEach((k) => addEventListener(k, stop, { capture: true, passive: true }));
  ro.observe(page);
  setTimeout(stop, 2000);
  cleanup.push(stop);
  requestAnimationFrame(go);
}

/* ------------------------------------------------------------------ portfolio editor */
function portfolioEditor(ctx) {
  const { store } = ctx;
  const listEl = h('div', { class: 'stack', style: { gap: '8px' } });
  const formHost = h('div');
  const el = h('div', { class: 'grid cols-side' },
    h('div', { class: 'stack' }, listEl, button('New portfolio', { iconName: 'plus', onClick: () => edit(null) })),
    formHost);
  let editingId = store.activeId;

  function renderList() {
    clear(listEl);
    if (!store.portfolios.length) {
      listEl.appendChild(h('p', { class: 'means', text: 'No saved portfolios yet.' }));
      return;
    }
    for (const p of store.portfolios) {
      const ds = store.dataset(p.dataset);
      const item = h('button', { class: 'list-item', type: 'button', 'aria-current': String(p.id === editingId) },
        h('span', { class: 'li-main' }, h('span', { class: 'li-title', text: p.name }),
          h('span', { class: 'li-sub', text: `${ds ? ds.name : p.dataset} · ${F.plural((p.holdings || []).length, 'holding')}${(p.transactions || []).length ? ' · ledger' : ''}${p.id === store.activeId ? ' · active' : ''}` })),
        h('span', { class: 'li-side', text: F.money(p.value) }));
      item.addEventListener('click', () => edit(p.id));
      listEl.appendChild(item);
    }
  }

  async function edit(id, datasetId) {
    editingId = id;
    renderList();
    const p = id ? store.portfolio(id) : null;
    const dsId = p ? p.dataset : (datasetId || store.activeDatasetId());
    replace(formHost, card({ body: [loadingState('Loading prices', true)] }));
    let ds;
    try { ds = await store.loadDataset(dsId, ctx.signal); } catch (e) {
      replace(formHost, card({ body: [errorState(e, () => edit(id, datasetId))] }));
      return;
    }
    if (editingId !== id) return;
    replace(formHost, p && (p.transactions || []).length ? ledgerForm(p, ds) : buildForm(p, ds));
  }

  /** A portfolio with a transaction ledger: holdings and cash come from replaying it, so they are read-only here. */
  function ledgerForm(p, ds) {
    const prices = lastPrices(ds);
    const nameF = textField({ label: 'Name', value: p.name, maxLength: 80 });
    const dsF = selectField({
      label: 'Priced from dataset', value: ds.id,
      options: store.datasets.map((d) => ({ value: d.id, label: d.name })),
      hint: 'The ledger is replayed on this dataset\'s calendar and prices.',
    });
    const formErr = h('div');
    const rows = (p.holdings || []).map((hd) => ({ ...hd, price: prices[hd.symbol], value: prices[hd.symbol] ? hd.shares * prices[hd.symbol] : null }));
    const saveBtn = button('Save changes', { kind: 'primary', type: 'submit' });
    const activeBtn = p.id !== store.activeId ? button('Make active', { onClick: () => { store.setActive(p.id); renderList(); activeBtn.remove(); toast(`"${p.name}" is now the active portfolio.`, 'good'); } }) : null;
    const delBtn = button('Delete', {
      kind: 'danger', iconName: 'trash',
      onClick: async () => {
        const ok = await confirmDialog({ title: 'Delete this portfolio?', message: `"${p.name}" and its ledger of ${F.plural(p.transactions.length, 'transaction')} will be removed from your workspace. This cannot be undone.`, confirmLabel: 'Delete portfolio', danger: true });
        if (!ok) return;
        try {
          await del('/api/portfolios/' + encodeURIComponent(p.id));
          await store.refreshPortfolios();
          toast(`Deleted "${p.name}".`, 'good');
          edit(store.activeId);
        } catch (e) { toast(errorMessage(e), 'bad', 8000); }
      },
    });
    const ledgerLink = h('a', { href: '#/performance/ledger', text: 'Open the ledger on the Performance page' });
    ledgerLink.addEventListener('click', () => { if (p.id !== store.activeId) store.setActive(p.id); });
    const form = h('form', { class: 'card', novalidate: true, 'aria-labelledby': 'pf-title' },
      h('div', { class: 'card-head' }, h('div', null,
        h('h2', { class: 'card-title', id: 'pf-title', text: 'Edit portfolio' }),
        h('p', { class: 'card-sub', text: `Last saved ${F.dateTime(p.updated_at)}` }),
        ds.synthetic ? h('div', { class: 'mt-8' }, syntheticBadge()) : null)),
      h('div', { class: 'form-grid two' }, nameF.el, dsF.el),
      h('div', { class: 'mt-16' }, callout('info', 'Holdings come from the transaction ledger',
        h('p', null, `This portfolio keeps a ledger of ${F.plural(p.transactions.length, 'transaction')}. Its holdings and cash are what replaying it leaves, so they change only through the ledger. `, ledgerLink, '.'))),
      h('div', { class: 'mt-16' }, table([
        { key: 'symbol', label: 'Symbol', cls: 'nowrap', render: (r) => h('b', { text: r.symbol }) },
        { key: 'shares', label: 'Shares', num: true, render: (r) => F.numFlex(r.shares, 4) },
        { key: 'price', label: 'Last close', num: true, render: (r) => F.price(r.price) },
        { key: 'value', label: 'Value', num: true, render: (r) => F.money(r.value) },
      ], rows, { compact: true, caption: 'Holdings, read-only', empty: 'No shares held: the ledger has sold everything.' })),
      h('div', { class: 'mt-16 inset' }, h('div', { class: 'row-between' },
        h('div', null, h('div', { class: 'stat-label', text: 'Total value' }), h('div', { class: 'stat-value', text: F.money(p.value) })),
        h('div', { class: 'fine', style: { textAlign: 'right' } }, `Cash ${F.money(p.cash)}`, h('br'), `Prices as of ${F.date(ds.dates[ds.dates.length - 1])}`))),
      formErr,
      h('div', { class: 'form-actions' }, saveBtn, activeBtn, h('span', { style: { flex: 1 } }), delBtn));
    form.addEventListener('submit', async (e) => {
      e.preventDefault();
      clear(formErr);
      if (!validateAll([nameF])) return;
      await busy(saveBtn, async () => {
        try {
          const saved = await put('/api/portfolios/' + encodeURIComponent(p.id), { name: nameF.value(), dataset: dsF.value() });
          await store.refreshPortfolios();
          toast(`Saved "${saved.name}".`, 'good');
          edit(saved.id);
        } catch (err) {
          formErr.appendChild(h('div', { class: 'mt-16' }, callout('bad', 'The portfolio was not saved', h('p', { text: errorMessage(err) }))));
        }
      });
    });
    return form;
  }

  function buildForm(p, ds0) {
    let ds = ds0;
    let prices = lastPrices(ds);
    const isNew = !p;
    const nameF = textField({ label: 'Name', value: p ? p.name : 'My portfolio', maxLength: 80 });
    const dsF = selectField({
      label: 'Priced from dataset', value: ds.id,
      options: store.datasets.map((d) => ({ value: d.id, label: d.name })),
      hint: 'Holdings use this dataset\'s symbols and latest prices.',
    });
    const cashF = numberField({ label: 'Cash', value: p ? p.cash : 0, min: 0, hint: 'Held at zero return and zero risk.', onInput: updateTotals });
    const rowsEl = h('div', { class: 'stack', style: { gap: '10px' } });
    const totalsEl = h('div', { class: 'inset' });
    const formErr = h('div');
    const rows = [];

    function symbolOptions() {
      return ds.assets.map((a) => ({ value: a.symbol, label: `${a.symbol} · ${a.name}` }));
    }
    function addRow(sym, shares) {
      const used = new Set(rows.map((r) => r.sym.value()));
      const first = sym || (ds.assets.find((a) => !used.has(a.symbol)) || ds.assets[0] || {}).symbol;
      const symF = selectField({ label: 'Symbol', options: symbolOptions(), value: first, onChange: updateTotals });
      symF.el.querySelector('.field-label').classList.add('visually-hidden');
      const shF = numberField({ label: 'Shares', value: shares ?? 10, min: 0, onInput: updateTotals });
      shF.el.querySelector('.field-label').classList.add('visually-hidden');
      const valEl = h('div', { class: 'holding-value' });
      const rm = h('button', { class: 'icon-btn', type: 'button', 'aria-label': 'Remove this holding' }, icon('trash'));
      const rowEl = h('div', { class: 'holding-row' }, symF.el, shF.el, valEl, rm);
      const row = { sym: symF, shares: shF, valEl, el: rowEl };
      rm.addEventListener('click', () => {
        rows.splice(rows.indexOf(row), 1);
        rowEl.remove();
        updateTotals();
        const next = rowsEl.querySelector('select');
        if (next) next.focus();
      });
      symF.input.addEventListener('change', () => rm.setAttribute('aria-label', `Remove ${symF.value()}`));
      rm.setAttribute('aria-label', `Remove ${first}`);
      rows.push(row);
      rowsEl.appendChild(rowEl);
      updateTotals();
      return row;
    }
    function updateTotals() {
      let total = 0;
      const vals = rows.map((r) => {
        const n = r.shares.value();
        const px = prices[r.sym.value()];
        const v = typeof n === 'number' && Number.isFinite(n) && px ? n * px : 0;
        total += v;
        return { r, v, px };
      });
      const cash = cashF.value();
      const cashV = typeof cash === 'number' && Number.isFinite(cash) && cash > 0 ? cash : 0;
      const grand = total + cashV;
      for (const { r, v, px } of vals) {
        replace(r.valEl, h('b', { text: F.money(v) }), h('small', { text: px ? `${F.price(px)} each · ${grand ? F.pct(v / grand) : F.NA}` : 'No price' }));
      }
      replace(totalsEl, h('div', { class: 'row-between' },
        h('div', null, h('div', { class: 'stat-label', text: 'Total value' }), h('div', { class: 'stat-value', text: F.money(grand) })),
        h('div', { class: 'fine', style: { textAlign: 'right' } },
          `${F.plural(rows.length, 'holding')} · cash ${grand ? F.pct(cashV / grand) : F.NA}`, h('br'),
          `Prices as of ${F.date(ds.dates[ds.dates.length - 1])}`)));
    }
    dsF.input.addEventListener('change', async () => {
      const id = dsF.value();
      try {
        dsF.input.disabled = true;
        ds = await store.loadDataset(id, ctx.signal);
        prices = lastPrices(ds);
      } catch (e) { toast(errorMessage(e), 'bad'); dsF.set(ds.id); return; } finally { dsF.input.disabled = false; }
      const syms = new Set(ds.assets.map((a) => a.symbol));
      let dropped = 0;
      for (const r of [...rows]) {
        const keep = syms.has(r.sym.value());
        const sh = r.shares.value();
        if (!keep) { dropped++; rows.splice(rows.indexOf(r), 1); r.el.remove(); continue; }
        const cur = r.sym.value();
        r.sym.setOptions(symbolOptions(), cur);
        r.shares.set(sh);
      }
      if (!rows.length) addRow();
      if (dropped) toast(`${F.plural(dropped, 'holding')} removed because the symbol is not in "${ds.name}".`, 'warn');
      synthEl.hidden = !ds.synthetic;
      updateTotals();
    });

    (p ? p.holdings : defaultHoldings(ds)).forEach((hd) => addRow(hd.symbol, hd.shares));
    if (!rows.length) addRow();

    const saveBtn = button(isNew ? 'Create portfolio' : 'Save changes', { kind: 'primary', type: 'submit' });
    const activeBtn = !isNew && p.id !== store.activeId ? button('Make active', { onClick: () => { store.setActive(p.id); renderList(); activeBtn.remove(); toast(`"${p.name}" is now the active portfolio.`, 'good'); } }) : null;
    const delBtn = !isNew ? button('Delete', {
      kind: 'danger', iconName: 'trash',
      onClick: async () => {
        const ok = await confirmDialog({ title: 'Delete this portfolio?', message: `"${p.name}" will be removed from your workspace. This cannot be undone.`, confirmLabel: 'Delete portfolio', danger: true });
        if (!ok) return;
        try {
          await del('/api/portfolios/' + encodeURIComponent(p.id));
          await store.refreshPortfolios();
          toast(`Deleted "${p.name}".`, 'good');
          edit(store.activeId);
        } catch (e) { toast(errorMessage(e), 'bad', 8000); }
      },
    }) : null;
    const synthEl = h('div', { class: 'mt-8' }, syntheticBadge());
    synthEl.hidden = !ds.synthetic;

    const form = h('form', { class: 'card', novalidate: true, 'aria-labelledby': 'pf-title' },
      h('div', { class: 'card-head' }, h('div', null,
        h('h2', { class: 'card-title', id: 'pf-title', text: isNew ? 'New portfolio' : 'Edit portfolio' }),
        h('p', { class: 'card-sub', text: isNew ? 'Pick a dataset, then add holdings as share counts.' : `Last saved ${F.dateTime(p.updated_at)}` }),
        synthEl)),
      h('div', { class: 'form-grid two' }, nameF.el, dsF.el),
      h('div', { class: 'mt-16' },
        h('div', { class: 'holding-head', 'aria-hidden': 'true' }, h('span', { text: 'Symbol' }), h('span', { text: 'Shares' }), h('span', { text: 'Value' }), h('span')),
        h('div', { class: 'mt-8' }, rowsEl),
        h('div', { class: 'mt-12' }, button('Add holding', { iconName: 'plus', onClick: () => { const r = addRow(); r.sym.input.focus(); } }))),
      h('div', { class: 'form-grid two mt-16' }, cashF.el),
      h('div', { class: 'mt-16' }, totalsEl),
      formErr,
      h('div', { class: 'form-actions' }, saveBtn, activeBtn, h('span', { style: { flex: 1 } }), delBtn));

    form.addEventListener('submit', async (e) => {
      e.preventDefault();
      clear(formErr);
      const fields = [nameF, cashF, ...rows.map((r) => r.shares)];
      if (!validateAll(fields)) return;
      const seen = new Map();
      for (const r of rows) {
        const s = r.sym.value();
        if (seen.has(s)) { r.sym.setError(`${s} appears twice. Combine the rows.`); r.sym.input.focus(); return; }
        r.sym.setError(null);
        seen.set(s, true);
      }
      const holdings = rows.map((r) => ({ symbol: r.sym.value(), shares: r.shares.value() })).filter((x) => x.shares > 0);
      const cash = cashF.value() || 0;
      if (!holdings.length && cash <= 0) {
        formErr.appendChild(h('div', { class: 'mt-16' }, callout('bad', 'Nothing to save', h('p', { text: 'Add at least one holding with shares, or some cash.' }))));
        return;
      }
      const body = { name: nameF.value(), dataset: ds.id, holdings, cash };
      await busy(saveBtn, async () => {
        try {
          const saved = isNew ? await post('/api/portfolios', body) : await put('/api/portfolios/' + encodeURIComponent(p.id), body);
          await store.refreshPortfolios();
          editingId = saved.id;
          if (isNew) store.setActive(saved.id);
          toast(isNew ? `Created "${saved.name}" and made it the active portfolio.` : `Saved "${saved.name}".`, 'good');
          edit(saved.id);
        } catch (err) {
          formErr.appendChild(h('div', { class: 'mt-16' }, callout('bad', 'The portfolio was not saved', h('p', { text: errorMessage(err) }))));
        }
      });
    });
    return form;
  }

  function defaultHoldings(ds) {
    const eq = ds.assets.find((a) => a.asset_class === 'equity') || ds.assets[0];
    const bd = ds.assets.find((a) => a.asset_class === 'bond');
    return [eq, bd].filter(Boolean).map((a) => ({ symbol: a.symbol, shares: 100 }));
  }

  const onPf = () => renderList();
  store.addEventListener('portfolios', onPf);
  store.addEventListener('active', onPf);
  cleanup.push(() => { store.removeEventListener('portfolios', onPf); store.removeEventListener('active', onPf); });
  renderList();
  edit(editingId && store.portfolio(editingId) ? editingId : null);

  return {
    el,
    newFor(dsId) { edit(null, dsId); },
    refreshDatasets() { /* the form reads the list when opened */ },
  };
}

/* ------------------------------------------------------------------ dataset preview */
function datasetPreview(ctx) {
  const { store } = ctx;
  const dsSel = selectField({ label: 'Dataset', options: [], onChange: (v) => show(v) });
  dsSel.el.classList.add('grow');
  const rangeSeg = segmented({
    label: 'Period', value: '1260', small: true,
    options: [{ value: '252', label: '1Y' }, { value: '756', label: '3Y' }, { value: '1260', label: '5Y' }, { value: '0', label: 'All' }],
    onChange: () => draw(),
  });
  const chipsHost = h('div');
  const chartHost = h('div');
  const assetsHost = h('div');
  const badgeHost = h('div', { class: 'row' });
  const el = card({
    title: 'Preview', sub: 'Prices rebased to 100 at the start of the period, so different price levels compare directly.',
    body: [badgeHost, h('div', { class: 'controls mt-12' }, dsSel.el, rangeSeg.el), h('div', { class: 'mt-12' }, chipsHost), h('div', { class: 'mt-16' }, chartHost), h('div', { class: 'mt-16' }, assetsHost)],
  });
  let ds = null;
  let selected = [];
  const slots = new Map();
  function slotFor(sym) {
    if (slots.has(sym)) return slots.get(sym);
    const used = new Set(slots.values());
    const cls = ['c-s1', 'c-s2'].find((c) => !used.has(c)) || 'c-other';
    slots.set(sym, cls);
    return cls;
  }
  function refreshList() {
    dsSel.setOptions(store.datasets.map((d) => ({ value: d.id, label: d.name })), ds ? ds.id : undefined);
  }
  async function show(id) {
    if (!id) { replace(chartHost, emptyState({ title: 'No datasets', message: 'Import a CSV file to get started.' })); return; }
    refreshList();
    dsSel.set(id);
    replace(chartHost, loadingState('Loading prices', true));
    clear(assetsHost);
    try { ds = await store.loadDataset(id, ctx.signal); } catch (e) { replace(chartHost, errorState(e, () => show(id))); return; }
    replace(badgeHost, ds.synthetic ? syntheticBadge() : badge('Imported data'));
    const syms = ds.assets.map((a) => a.symbol);
    const pick = [syms.find((s) => /TECH/.test(s)) || syms[0], ds.assets.find((a) => a.asset_class === 'bond')?.symbol || syms[1], ds.assets.find((a) => a.asset_class === 'commodity')?.symbol || syms[2]].filter(Boolean);
    selected = [...new Set(pick)];
    slots.clear();
    selected.forEach(slotFor);
    const ch = chips({
      label: 'Symbols to show', items: syms.map((s) => ({ value: s, label: s })), selected,
      onChange: (vals) => {
        for (const s of [...slots.keys()]) if (!vals.includes(s)) slots.delete(s);
        selected = vals; selected.forEach(slotFor); draw();
      },
    });
    replace(chipsHost, ch.el);
    draw();
  }
  function draw() {
    if (!ds) return;
    const n = ds.dates.length;
    const lb = Number(rangeSeg.value());
    const start = lb && lb < n ? n - lb : 0;
    const dates = ds.dates.slice(start);
    clear(chartHost);
    if (!selected.length) {
      chartHost.appendChild(h('div', { class: 'chart-empty', style: { height: '280px' }, text: 'Choose at least one symbol to plot.' }));
    } else {
      const series = selected.map((s) => {
        const arr = ds.prices[s].slice(start);
        const base = arr.find((v) => v > 0) || 1;
        return { name: s, y: arr.map((v) => (v / base) * 100), cls: slotFor(s), thin: slotFor(s) === 'c-other' };
      });
      lineChart(chartHost, {
        xType: 'date', x: dates, series, height: 300, yFormat: (v) => F.num(v, 0), tipX: F.date,
        ariaLabel: `Rebased prices of ${selected.join(', ')}`,
        hlines: [{ y: 100, label: 'Start = 100' }], toggle: false,
      });
    }
    const rows = ds.assets.map((a) => {
      const arr = ds.prices[a.symbol];
      const first = arr[start], last = arr[n - 1];
      return { ...a, last, change: first ? last / first - 1 : null };
    });
    replace(assetsHost, table([
      { key: 'symbol', label: 'Symbol', render: (r) => h('b', { text: r.symbol }) },
      { key: 'name', label: 'Name' },
      { key: 'asset_class', label: 'Class', format: (v) => ASSET_CLASS_LABELS[v] || v || F.NA },
      { key: 'sector', label: 'Sector', format: (v) => v || F.NA },
      { key: 'last', label: 'Last price', num: true, format: (v) => F.price(v) },
      { key: 'change', label: 'Change over period', num: true, render: (r) => h('span', { class: r.change >= 0 ? 'pos' : 'neg', text: F.signedPct(r.change) }) },
    ], rows, { compact: true }));
  }
  return { el, show, refreshList };
}

/* ------------------------------------------------------------------ CSV import */
function sniff(text) {
  const t = text.replace(/^\ufeff/, '');
  const lines = t.split(/\r?\n/).filter((l) => l.trim());
  if (!lines.length) return null;
  const first = lines[0];
  const sep = [';', '\t', ','].map((s) => [s, first.split(s).length]).sort((a, b) => b[1] - a[1])[0][0];
  const head = first.split(sep).map((c) => c.trim().replace(/^"|"$/g, ''));
  const low = head.map((c) => c.toLowerCase());
  const rows = lines.length - 1;
  if (low.includes('open') && low.includes('high') && low.includes('close')) return { layout: 'ohlcv', rows, symbols: [], head };
  const si = low.findIndex((c) => c === 'symbol' || c === 'ticker');
  if (si >= 0) {
    const syms = new Set();
    for (let i = 1; i < Math.min(lines.length, 200000); i++) { const c = lines[i].split(sep)[si]; if (c) syms.add(c.trim().replace(/^"|"$/g, '')); }
    return { layout: 'long', rows, symbols: [...syms], head };
  }
  if (low[0] && low[0].includes('date')) return { layout: 'wide', rows, symbols: head.slice(1).filter(Boolean), head };
  return { layout: 'unknown', rows, symbols: [], head };
}

function importer(ctx, onImported) {
  const { store } = ctx;
  const fileInput = h('input', { type: 'file', accept: '.csv,.txt,.tsv,text/csv', class: 'visually-hidden', id: uid('file') });
  const fileLabel = h('label', { class: 'btn', for: fileInput.id }, icon('upload'), h('span', { text: 'Choose a CSV file' }));
  const fileInfo = h('div', { class: 'fine', 'aria-live': 'polite' });
  const zone = h('div', { class: 'dropzone' }, icon('file'),
    h('div', { class: 'dz-title', text: 'Drop a CSV file here' }),
    h('div', { class: 'fine', text: 'or' }), fileLabel, fileInput, fileInfo);
  const nameF = textField({ label: 'Dataset name', value: '', placeholder: 'For example, My ETFs', maxLength: 80 });
  const symF = textField({ label: 'Symbol', value: '', hint: 'Used for single-asset files with Open, High, Low, Close columns.', required: false, maxLength: 24 });
  const classF = selectField({
    label: 'Asset class', value: 'other',
    options: Object.entries(ASSET_CLASS_LABELS).map(([value, label]) => ({ value, label })),
    hint: 'Applied to every symbol in the file. Used by stress scenarios.',
  });
  symF.el.hidden = true;
  const detectEl = h('div');
  const reportEl = h('div', { 'aria-live': 'polite' });
  const importBtn = button('Import', { kind: 'primary', type: 'submit', disabled: true });
  let text = null;
  let info = null;

  function setFile(file) {
    clear(reportEl);
    clear(detectEl);
    text = null; info = null; importBtn.disabled = true;
    if (!file) return;
    if (file.size > MAX_FILE_MB * 1024 * 1024) {
      replace(fileInfo, status('bad', `${file.name} is ${F.num(file.size / 1048576, 1)} MB. Files up to ${MAX_FILE_MB} MB can be imported.`));
      return;
    }
    replace(fileInfo, h('span', { class: 'file-name', text: file.name }), ` · ${F.num(file.size / 1024, 0)} KB`);
    const reader = new FileReader();
    reader.onload = () => {
      text = String(reader.result || '');
      info = sniff(text);
      const base = file.name.replace(/\.[^.]+$/, '');
      if (!nameF.value()) nameF.set(base);
      if (!info || info.layout === 'unknown') {
        replace(detectEl, callout('warn', 'Layout not recognised', h('p', { text: 'The first row should be a header: Date followed by symbols, or Date, Symbol, Close, or Date, Open, High, Low, Close.' })));
      } else {
        const what = info.layout === 'wide' ? `Wide layout with ${F.plural(info.symbols.length, 'symbol')} (${info.symbols.slice(0, 6).join(', ')}${info.symbols.length > 6 ? ', …' : ''})`
          : info.layout === 'long' ? `Long layout with ${F.plural(info.symbols.length, 'symbol')} (${info.symbols.slice(0, 6).join(', ')}${info.symbols.length > 6 ? ', …' : ''})`
            : 'Single-asset price history (Open, High, Low, Close)';
        replace(detectEl, callout('info', 'Ready to import', h('p', { text: `${what}, ${F.plural(info.rows, 'data row')}. The server checks every row.` })));
        symF.el.hidden = info.layout !== 'ohlcv';
        if (info.layout === 'ohlcv' && !symF.value()) symF.set(base.toUpperCase().replace(/[^A-Z0-9.-]/g, '').slice(0, 12));
      }
      importBtn.disabled = false;
    };
    reader.onerror = () => replace(fileInfo, status('bad', 'The file could not be read.'));
    reader.readAsText(file);
  }
  fileInput.addEventListener('change', () => setFile(fileInput.files[0]));
  zone.addEventListener('dragover', (e) => { e.preventDefault(); zone.classList.add('drag'); });
  zone.addEventListener('dragleave', () => zone.classList.remove('drag'));
  zone.addEventListener('drop', (e) => { e.preventDefault(); zone.classList.remove('drag'); if (e.dataTransfer.files[0]) setFile(e.dataTransfer.files[0]); });

  const form = h('form', { class: 'card', novalidate: true },
    h('div', { class: 'grid cols-2' },
      h('div', { class: 'stack' }, zone, detectEl),
      h('div', { class: 'stack' },
        h('div', { class: 'form-grid one' }, nameF.el, symF.el, classF.el),
        h('details', { class: 'advanced' }, h('summary', { text: 'Accepted layouts' }),
          h('div', { class: 'stack', style: { gap: '10px' } },
            layoutHelp('Wide', 'date,SPY,TLT,GLD\n2024-01-02,472.65,98.11,190.20'),
            layoutHelp('Long', 'date,symbol,close\n2024-01-02,SPY,472.65\n2024-01-02,TLT,98.11'),
            layoutHelp('One asset (OHLCV)', 'Date,Open,High,Low,Close,Adj Close,Volume\n2024-01-02,470.1,473.5,469.8,472.6,470.9,8123400'),
            h('p', { class: 'fine', text: 'Commas, semicolons or tabs. Dates as YYYY-MM-DD, YYYY/MM/DD, MM/DD/YYYY or DD.MM.YYYY. At least 60 shared dates are needed.' }))),
        h('div', { class: 'form-actions' }, importBtn))),
    reportEl);

  form.addEventListener('submit', async (e) => {
    e.preventDefault();
    if (!text) return;
    if (!validateAll([nameF])) return;
    if (info && info.layout === 'ohlcv' && !symF.value()) { symF.setError('Enter the symbol for this price history.'); symF.input.focus(); return; }
    const body = { name: nameF.value(), csv: text };
    if (symF.value()) body.symbol = symF.value();
    const cls = classF.value();
    if (cls && cls !== 'other') {
      const syms = info && info.layout === 'ohlcv' ? [symF.value() || nameF.value()] : (info ? info.symbols : []);
      if (syms.length) body.asset_classes = Object.fromEntries(syms.map((s) => [s, cls]));
    }
    clear(reportEl);
    await busy(importBtn, async () => {
      try {
        const res = await post('/api/datasets/import', body);
        await store.refreshDatasets();
        renderReport(res);
        toast(`Imported "${res.dataset.name}".`, 'good');
      } catch (err) {
        replace(reportEl, h('div', { class: 'mt-16' }, callout('bad', 'The file was not imported', h('p', { text: errorMessage(err) }))));
      }
    });
  });

  function renderReport(res) {
    const r = res.report || {};
    const d = res.dataset || {};
    const dropped = r.dropped || [];
    const warnings = r.warnings || [];
    replace(reportEl, h('div', { class: 'mt-24 stack' },
      callout('good', `Imported "${d.name}"`, h('p', { text: `${F.plural((d.symbols || []).length, 'symbol')} from ${F.date(d.start)} to ${F.date(d.end)}, ${F.int(d.n_obs)} aligned days.` })),
      h('div', { class: 'stats stats-tight' },
        stat({ label: 'Rows read', value: F.int(r.rows_read), plain: true }),
        stat({ label: 'Rows used', value: F.int(r.rows_used), plain: true, means: 'Dates present for every symbol.' }),
        stat({ label: 'Rows dropped', value: F.int(Math.max(dropped.length, (r.rows_read || 0) - (r.rows_used || 0))), plain: true, means: 'Missing or non-positive prices, or dates not shared by all symbols.' })),
      warnings.length ? h('div', { class: 'stack', style: { gap: '6px' } }, h('h3', { class: 'card-title', text: 'Warnings' }),
        ...warnings.map((w) => h('div', null, status('warn', 'Check'), ' ', h('span', { text: w })))) : h('div', null, status('good', 'No suspicious jumps found')),
      dropped.length ? h('div', null, h('h3', { class: 'card-title', text: `Dropped rows${dropped.length >= 20 ? ' (first 20)' : ''}`, style: { marginBottom: '8px' } }),
        table([{ key: 'row', label: 'Row', num: true, format: F.int }, { key: 'reason', label: 'Reason' }], dropped, { compact: true })) : null,
      h('div', { class: 'row' }, button('Create a portfolio from it', { kind: 'primary', onClick: () => onImported(d.id) }))));
  }
  return form;
}

function layoutHelp(title, sample) {
  return h('div', null, h('div', { class: 'field-label', text: title }), h('pre', { class: 'inset mono', style: { margin: '4px 0 0', overflowX: 'auto', fontSize: '13px' }, text: sample }));
}
